#include "profile.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <stdexcept>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/task_info.h>
#else
#if !defined(_WIN32)
#include <fstream>
#endif
#endif

#include "axtui/metrics.hpp"
#include "sample.hpp"

namespace terminal_activity {
namespace {

using Clock = std::chrono::steady_clock;

struct WorkCounter {
  uint64_t calls = 0, nanoseconds = 0, max_nanoseconds = 0;

  void record(uint64_t ns) {
    ++calls;
    nanoseconds += ns;
    max_nanoseconds = std::max(max_nanoseconds, ns);
  }
};

struct Resources {
  double self_cpu = 0, child_cpu = 0;
  uint64_t rss = 0, footprint = 0;
};

#ifndef _WIN32
double timeval_seconds(const timeval& t) { return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_usec) / 1e6; }
#endif

Resources resources() {
  Resources out;
#ifdef _WIN32
  FILETIME created{}, exited{}, kernel{}, user{};
  if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
    const uint64_t ticks = (static_cast<uint64_t>(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime;
    const uint64_t uticks = (static_cast<uint64_t>(user.dwHighDateTime) << 32) | user.dwLowDateTime;
    out.self_cpu = static_cast<double>(ticks + uticks) / 1e7;
  }
  PROCESS_MEMORY_COUNTERS memory{};
  if (GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof memory)) {
    out.rss = memory.WorkingSetSize;
    out.footprint = memory.WorkingSetSize;
  }
#else
  rusage self{}, children{};
  if (getrusage(RUSAGE_SELF, &self) == 0) out.self_cpu = timeval_seconds(self.ru_utime) + timeval_seconds(self.ru_stime);
  if (getrusage(RUSAGE_CHILDREN, &children) == 0)
    out.child_cpu = timeval_seconds(children.ru_utime) + timeval_seconds(children.ru_stime);
#ifdef __APPLE__
  mach_task_basic_info_data_t basic{};
  mach_msg_type_number_t basic_count = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&basic), &basic_count) == KERN_SUCCESS)
    out.rss = basic.resident_size;
  task_vm_info_data_t vm{};
  mach_msg_type_number_t vm_count = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vm), &vm_count) == KERN_SUCCESS)
    out.footprint = vm.phys_footprint ? vm.phys_footprint : out.rss;
#else
  std::ifstream statm("/proc/self/statm");
  uint64_t pages = 0, resident = 0;
  if (statm >> pages >> resident) {
    const long page_size = sysconf(_SC_PAGESIZE);
    if (page_size > 0) out.rss = resident * static_cast<uint64_t>(page_size);
  }
  out.footprint = out.rss;
#endif
#endif
  return out;
}

uint64_t ns_from_seconds(double seconds) {
  if (!(seconds > 0)) return 0;
  return static_cast<uint64_t>(seconds * 1e9);
}

double ms_from_ns(uint64_t ns) { return static_cast<double>(ns) / 1e6; }

}  // namespace

struct Profiler::Impl {
  std::atomic<bool> active{false};
  std::mutex mu;
  std::FILE* file = nullptr;
  Clock::time_point started, previous_at;
  Resources previous_resources;
  struct Window {
    WorkCounter fast;
    std::array<WorkCounter, 3> slow;
    WorkCounter processes, interfaces, sensors, sockets, nettop;
  };
  std::mutex counter_mu;
  Window counters;
  bool failed = false;

  Window take_window() {
    // Transfer counts and durations together without holding up samplers during file I/O.
    std::lock_guard lock(counter_mu);
    return std::exchange(counters, Window{});
  }

  static std::FILE* open_file(const std::string& path) {
#ifdef _WIN32
    const int size = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (size <= 0) return nullptr;
    std::wstring wide(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wide.data(), size);
    return _wfopen(wide.c_str(), L"wb");
#else
    return std::fopen(path.c_str(), "wb");
#endif
  }

  void write_locked(bool force) {
    if (!file || failed) return;
    const auto now = Clock::now();
    const double window = std::chrono::duration<double>(now - previous_at).count();
    if (!force && window < 5.0) return;
    const Resources current_resources = resources();
    const double self_ms = std::max(0.0, current_resources.self_cpu - previous_resources.self_cpu) * 1e3;
    const double child_ms = std::max(0.0, current_resources.child_cpu - previous_resources.child_cpu) * 1e3;
    const Window work = take_window();
    const auto& slow = work.slow;
    const axtui::ActivityMetrics ui = axtui::take_metrics();
    const SamplingMetrics& platform = sampling_metrics();
    const auto load = [](const std::atomic<uint64_t>& value) { return value.load(std::memory_order_relaxed); };
    const double elapsed = std::chrono::duration<double>(now - started).count();
    const int written = std::fprintf(
        file,
        "{\"t\":%.3f,\"window_s\":%.3f,"
        "\"fast\":{\"calls\":%llu,\"wall_ms\":%.3f,\"max_ms\":%.3f},"
        "\"slow\":{\"temperatures\":[%llu,%.3f],\"connections\":[%llu,%.3f],\"process_network\":[%llu,%.3f]},"
        "\"slow_max_ms\":{\"temperatures\":%.3f,\"connections\":%.3f,\"process_network\":%.3f},"
        "\"platform_ms\":{\"processes\":%.3f,\"interfaces\":%.3f,\"sensors\":%.3f,\"sockets\":%.3f,\"nettop\":%.3f},"
        "\"cpu\":{\"self_ms\":%.3f,\"children_ms\":%.3f},"
        "\"memory\":{\"rss_bytes\":%llu,\"footprint_bytes\":%llu},"
        "\"platform\":{\"fast_calls\":%llu,\"temperature_polls\":%llu,\"connection_polls\":%llu,"
        "\"process_network_polls\":%llu,\"process_batches\":%llu,\"process_metadata_reads\":%llu,"
        "\"process_metadata_cache_hits\":%llu,\"nettop_starts\":%llu,\"proc_fd_entries\":%llu,"
        "\"proc_net_reads\":%llu,\"perf_opens\":%llu,\"windows_process_opens\":%llu,"
        "\"windows_interface_queries\":%llu,\"windows_interface_updates\":%llu,\"windows_connection_queries\":%llu},"
        "\"dashboard\":{\"frames\":%llu,\"build_ms\":%.3f,\"layout_ms\":%.3f,\"regions_ms\":%.3f,"
        "\"clear_ms\":%.3f,\"paint_ms\":%.3f,\"full_frames\":%llu,\"peak_paint_ms\":%.3f},"
        "\"present\":{\"frames\":%llu,\"compare_ms\":%.3f,\"compress_ms\":%.3f,\"write_ms\":%.3f,"
        "\"bytes\":%llu,\"images\":%llu,\"peak_ms\":%.3f,\"compression_bytes\":%llu,"
        "\"peak_tile_cache_bytes\":%llu,\"retries\":%llu}}\n",
        elapsed, window, static_cast<unsigned long long>(work.fast.calls),
        ms_from_ns(work.fast.nanoseconds), ms_from_ns(work.fast.max_nanoseconds), static_cast<unsigned long long>(slow[0].calls),
        ms_from_ns(slow[0].nanoseconds), static_cast<unsigned long long>(slow[1].calls), ms_from_ns(slow[1].nanoseconds),
        static_cast<unsigned long long>(slow[2].calls), ms_from_ns(slow[2].nanoseconds),
        ms_from_ns(slow[0].max_nanoseconds), ms_from_ns(slow[1].max_nanoseconds), ms_from_ns(slow[2].max_nanoseconds),
        ms_from_ns(work.processes.nanoseconds), ms_from_ns(work.interfaces.nanoseconds), ms_from_ns(work.sensors.nanoseconds),
        ms_from_ns(work.sockets.nanoseconds), ms_from_ns(work.nettop.nanoseconds), self_ms, child_ms,
        static_cast<unsigned long long>(current_resources.rss), static_cast<unsigned long long>(current_resources.footprint),
        static_cast<unsigned long long>(load(platform.fast_calls)),
        static_cast<unsigned long long>(load(platform.temperature_polls)),
        static_cast<unsigned long long>(load(platform.connection_polls)),
        static_cast<unsigned long long>(load(platform.process_network_polls)),
        static_cast<unsigned long long>(load(platform.process_batches)),
        static_cast<unsigned long long>(load(platform.process_metadata_reads)),
        static_cast<unsigned long long>(load(platform.process_metadata_cache_hits)),
        static_cast<unsigned long long>(load(platform.nettop_starts)),
        static_cast<unsigned long long>(load(platform.proc_fd_entries)),
        static_cast<unsigned long long>(load(platform.proc_net_reads)),
        static_cast<unsigned long long>(load(platform.perf_opens)),
        static_cast<unsigned long long>(load(platform.windows_process_opens)),
        static_cast<unsigned long long>(load(platform.windows_interface_queries)),
        static_cast<unsigned long long>(load(platform.windows_interface_updates)),
        static_cast<unsigned long long>(load(platform.windows_connection_queries)),
        static_cast<unsigned long long>(ui.frames), ms_from_ns(ui.build_ns), ms_from_ns(ui.layout_ns),
        ms_from_ns(ui.regions_ns), ms_from_ns(ui.clear_ns), ms_from_ns(ui.paint_ns),
        static_cast<unsigned long long>(ui.full_frames), ms_from_ns(ui.peak_paint_ns),
        static_cast<unsigned long long>(ui.presented_frames), ms_from_ns(ui.compared_ns),
        ms_from_ns(ui.compressed_ns), ms_from_ns(ui.write_ns), static_cast<unsigned long long>(ui.bytes),
        static_cast<unsigned long long>(ui.images), ms_from_ns(ui.peak_present_ns),
        static_cast<unsigned long long>(ui.compression_bytes), static_cast<unsigned long long>(ui.peak_cache_bytes),
        static_cast<unsigned long long>(ui.retries));
    if (written < 0 || std::fflush(file) != 0 || std::ferror(file)) {
      failed = true;
      active = false;
    }
    previous_at = now;
    previous_resources = current_resources;
  }

  bool close_locked() {
    if (!file) return true;
    write_locked(true);
    const bool closed = std::fclose(file) == 0;
    file = nullptr;
    active = false;
    axtui::set_metrics_enabled(false);
    return closed && !failed;
  }
};

Profiler::Profiler() : impl_(std::make_unique<Impl>()) {}
Profiler::~Profiler() { close(); }

Profiler& Profiler::instance() {
  static Profiler profiler;
  return profiler;
}

bool Profiler::active() const { return impl_->active.load(std::memory_order_acquire); }

bool Profiler::open(const std::string& path) {
  std::lock_guard lock(impl_->mu);
  if (!impl_->close_locked()) return false;
  std::FILE* file = Impl::open_file(path);
  if (!file) return false;
  impl_->file = file;
  impl_->failed = false;
  impl_->take_window();
  reset_sampling_metrics();
  impl_->started = impl_->previous_at = Clock::now();
  impl_->previous_resources = resources();
  (void)axtui::take_metrics();
  impl_->active = true;
  axtui::set_metrics_enabled(true);
  return true;
}

bool Profiler::close() {
  std::lock_guard lock(impl_->mu);
  return impl_->close_locked();
}

void Profiler::record_fast_sample(double seconds) {
  if (!active()) return;
  std::lock_guard lock(impl_->counter_mu);
  impl_->counters.fast.record(ns_from_seconds(seconds));
}

void Profiler::record_platform(std::string_view domain, double seconds) {
  if (!active()) return;
  std::lock_guard lock(impl_->counter_mu);
  auto& w = impl_->counters;
  const auto ns = ns_from_seconds(seconds);
  if (domain == "processes") w.processes.record(ns);
  else if (domain == "interfaces") w.interfaces.record(ns);
  else if (domain == "sensors") w.sensors.record(ns);
  else if (domain == "sockets") w.sockets.record(ns);
  else if (domain == "nettop") w.nettop.record(ns);
}

void Profiler::record_slow(std::string_view domain, double seconds) {
  if (!active()) return;
  const size_t index = domain == "temperatures" ? 0 : domain == "connections" ? 1 : domain == "process_network" ? 2 : 3;
  std::lock_guard lock(impl_->counter_mu);
  if (index < impl_->counters.slow.size()) impl_->counters.slow[index].record(ns_from_seconds(seconds));
}

void Profiler::maybe_write(bool force) {
  if (!active()) return;
  std::lock_guard lock(impl_->mu);
  impl_->write_locked(force);
  if (impl_->failed) throw std::runtime_error("could not write profile");
}

}
