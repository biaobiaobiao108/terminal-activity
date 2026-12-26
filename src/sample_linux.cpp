#include "sample.hpp"
#include "format.hpp"
#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <linux/perf_event.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <climits>
#include <cstddef>
#include <cstring>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <stdexcept>
#include <unordered_map>
#include <string_view>
#include <utility>

namespace terminal_activity {
namespace {
namespace fs = std::filesystem;

struct LinuxDirent64 {
  uint64_t d_ino;
  int64_t d_off;
  unsigned short d_reclen;
  unsigned char d_type;
};
constexpr size_t kDirentName = offsetof(LinuxDirent64, d_type) + 1;

int read_dir_entries(int fd, char* buffer, size_t size) {
  for (;;) {
    const long n = syscall(SYS_getdents64, fd, buffer, size);
    if (n < 0 && errno == EINTR) continue;
    return n > INT_MAX ? -1 : static_cast<int>(n);
  }
}

// Walk a procfs directory with getdents64 and reuse one buffer. Callback
// returns false to stop early. Returns false when stopped.
template <class F>
bool each_dir_entry(int fd, const std::atomic<bool>* stop, F&& visit) {
  char buffer[16384];
  for (;;) {
    const int n = read_dir_entries(fd, buffer, sizeof buffer);
    if (n <= 0) return true;
    for (int pos = 0; pos < n;) {
      if (n - pos < static_cast<int>(kDirentName)) return false;
      const auto* entry = reinterpret_cast<const LinuxDirent64*>(buffer + pos);
      if (entry->d_reclen < kDirentName + 1 || entry->d_reclen > n - pos) return false;
      const char* name = buffer + pos + kDirentName;
      const size_t limit = entry->d_reclen - kDirentName;
      const size_t length = strnlen(name, limit);
      if (length == limit) return false;
      pos += entry->d_reclen;
      if (stop && stop->load()) return false;
      if (!visit(name, length)) return true;
    }
  }
}

bool parse_pid(const char* text, size_t length, int& pid) {
  if (!length) return false;
  const auto result = std::from_chars(text, text + length, pid);
  return result.ec == std::errc{} && result.ptr == text + length && pid > 0;
}

std::string_view token(std::string_view& row) {
  const auto start = row.find_first_not_of(" \t");
  if (start == row.npos) return {};
  row.remove_prefix(start);
  const auto end = row.find_first_of(" \t");
  const auto word = row.substr(0, end);
  row.remove_prefix(word.size());
  return word;
}
bool read_all(const fs::path& path, std::string& out) {
  out.clear();
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  char buf[8192];
  ssize_t n;
  while ((n = ::read(fd, buf, sizeof buf)) > 0) out.append(buf, static_cast<size_t>(n));
  ::close(fd);
  return n == 0;
}
bool read_at(int dirfd, const char* name, std::string& out) {
  out.clear();
  const int fd = openat(dirfd, name, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  char buf[4096];
  ssize_t n;
  while ((n = ::read(fd, buf, sizeof buf)) > 0) out.append(buf, static_cast<size_t>(n));
  const bool ok = n == 0;
  ::close(fd);
  return ok;
}
std::string line(const fs::path& path) {
  static thread_local std::string buf;
  if (!read_all(path, buf)) return {};
  const size_t nl = buf.find('\n');
  return buf.substr(0, nl == std::string::npos ? buf.size() : nl);
}
uint64_t number(std::string_view s, int base = 10) {
  uint64_t n = 0;
  std::from_chars(s.data(), s.data() + s.size(), n, base);
  return n;
}
template <size_t N>
std::array<uint64_t, N> fields(const char* path, const std::string_view (&keys)[N]) {
  std::array<uint64_t, N> values{};
  static thread_local std::string buf;
  if (!read_all(path, buf)) return values;
  std::string_view rest_all(buf);
  while (!rest_all.empty()) {
    const size_t nl = rest_all.find('\n');
    std::string_view row = rest_all.substr(0, nl);
    rest_all.remove_prefix(nl == std::string_view::npos ? rest_all.size() : nl + 1);
    std::string_view rest(row);
    const auto key = token(rest);
    for (size_t i = 0; i < N; ++i)
      if (key == keys[i]) values[i] = number(token(rest));
  }
  return values;
}
Temperatures sensors(const std::atomic<bool>* stop) {
  struct SensorFile { fs::path input; std::string label; bool graphics; };
  static thread_local std::vector<SensorFile> files;
  if (files.empty()) {
    std::error_code ec;
    for (auto& dir : fs::directory_iterator("/sys/class/hwmon", ec)) {
      auto name = line(dir.path() / "name");
      bool graphics = name == "amdgpu" || name == "nouveau" || name == "i915";
      if (!graphics && name != "coretemp" && name != "k10temp" && name != "cpu_thermal") continue;
      for (auto& file : fs::directory_iterator(dir.path(), ec)) {
        auto key = file.path().filename().string();
        if (key.starts_with("temp") && key.ends_with("_input"))
          files.push_back({file.path(), line(dir.path() / (key.substr(0, key.size() - 6) + "_label")), graphics});
      }
    }
  }
  std::vector<double> cpu, gpu;
  std::vector<std::pair<std::string, double>> cpu_readings, gpu_readings;
  for (const auto& f : files) (f.graphics ? gpu_readings : cpu_readings).emplace_back(f.label, number(line(f.input)) / 1000.);
  auto pick = [](const std::vector<std::pair<std::string, double>>& values, std::initializer_list<const char*> preferred) {
    std::vector<double> chosen;
    for (const auto& [label, value] : values)
      for (const char* name : preferred)
        if (label.starts_with(name)) chosen.push_back(value);
    if (!chosen.empty()) return chosen;
    if (values.size() == 1) return std::vector<double>{values.front().second};
    std::vector<double> all;
    for (const auto& [label, value] : values) all.push_back(value);
    return all;
  };
  cpu = pick(cpu_readings, {"Package id", "Tctl"});
  gpu = pick(gpu_readings, {"edge"});
  (void)stop;
  return {mean_temperatures(cpu, false), mean_temperatures(gpu, false)};
}
struct Counters {
  bool seen = false;
  int cycles = -1, instructions = -1;
  uint64_t started = 0;
  double cooldown_until = 0;
  int sightings = 0;
  ~Counters() {
    if (instructions >= 0) close(instructions);
    if (cycles >= 0) close(cycles);
  }
  size_t descriptors() const { return (cycles >= 0) + (instructions >= 0); }
  void collect(Process& p, size_t& available, double now) {
    const bool failed = cycles < 0 && instructions < 0;
    if (failed && now < cooldown_until) return;
    const bool retry = failed && cooldown_until > 0 && now >= cooldown_until;
    if (started != p.started || retry) {
      if (cycles >= 0 || instructions >= 0) sightings = 0;  // a fresh identity starts over
      if (retry) sightings = 0;
      available += descriptors();
      if (instructions >= 0) close(instructions);
      if (cycles >= 0) close(cycles);
      cycles = instructions = -1;
      cooldown_until = 0;
      if (!available) return;
      // One failed identity probe costs two syscalls; only open for a process
      // seen twice, so short-lived and unperfable processes stay cheap.
      if (++sightings < 2) return;
      perf_event_attr attr{};
      attr.size = sizeof attr;
      attr.type = PERF_TYPE_HARDWARE;
      attr.exclude_kernel = attr.exclude_hv = 1;
      attr.config = PERF_COUNT_HW_CPU_CYCLES;
      sampling_metrics().perf_opens.fetch_add(1, std::memory_order_relaxed);
      cycles = syscall(SYS_perf_event_open, &attr, p.pid, -1, -1, PERF_FLAG_FD_CLOEXEC);
      attr.config = PERF_COUNT_HW_INSTRUCTIONS;
      if (cycles >= 0 && available >= 2) {
        sampling_metrics().perf_opens.fetch_add(1, std::memory_order_relaxed);
        instructions = syscall(SYS_perf_event_open, &attr, p.pid, -1, cycles, PERF_FLAG_FD_CLOEXEC);
      }
      available -= descriptors();
      // Only pin the identity once a counter opened; a failed open retries
      // after the cooldown instead of on every sample.
      if (cycles >= 0 || instructions >= 0) started = p.started;
      else cooldown_until = now + 60;
    }
    uint64_t value;
    if (cycles >= 0 && read(cycles, &value, sizeof value) == sizeof value) p.cycles = value;
    if (instructions >= 0 && read(instructions, &value, sizeof value) == sizeof value) p.instructions = value;
  }
};
std::string endpoint(std::string_view token) {
  auto colon = token.find(':');
  if (colon != 8 && colon != 32) return {};
  uint32_t addr[4]{};
  for (size_t i = 0; i < colon / 8; ++i) addr[i] = number(token.substr(i * 8, 8), 16);
  char buf[INET6_ADDRSTRLEN]{};
  if (!inet_ntop(colon == 8 ? AF_INET : AF_INET6, addr, buf, sizeof buf)) return {};
  return (colon == 8 ? std::string(buf) : "[" + std::string(buf) + "]") + ":" +
         std::to_string(number(token.substr(colon + 1), 16));
}
bool parse_process_stat(std::string_view stat, Process& p) {
  auto end = stat.rfind(')');
  if (end == std::string::npos) return false;
  const auto begin = stat.find('(');
  if (begin >= end) return false;
  p.name = sanitize_name(stat.substr(begin + 1, end - begin - 1));
  std::string_view rest = stat;
  rest.remove_prefix(end + 1);
  uint64_t user = 0, system = 0, rss = 0;
  for (int field = 3; field <= 24; ++field) {
    const auto word = token(rest);
    if (word.empty()) return false;
    auto parse = [&](auto& value) {
      const auto result = std::from_chars(word.data(), word.data() + word.size(), value);
      return result.ec == std::errc{} && result.ptr == word.data() + word.size();
    };
    if ((field == 4 && !parse(p.ppid)) || (field == 14 && !parse(user)) ||
        (field == 15 && !parse(system)) || (field == 22 && !parse(p.started)) ||
        (field == 24 && !parse(rss))) return false;
  }
  static const auto hz = sysconf(_SC_CLK_TCK), page = sysconf(_SC_PAGESIZE);
  if (hz <= 0 || page <= 0) return false;
  p.cpu_ns = (user + system) / hz * 1000000000ULL + (user + system) % hz * 1000000000ULL / hz;
  p.footprint = p.resident = rss * page;
  p.has_cpu = p.has_memory = true;
  return true;
}

bool read_process_stat_at(int dirfd, Process& p) {
  static thread_local std::string stat;
  return read_at(dirfd, "stat", stat) && parse_process_stat(stat, p);
}

bool read_process_stat(const fs::path& dir, Process& p) {
  const int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) return false;
  const bool ok = read_process_stat_at(fd, p);
  close(fd);
  return ok;
}

void read_io_at(int dirfd, Process& p) {
  static thread_local std::string buf;
  if (!read_at(dirfd, "io", buf)) return;
  std::string_view rest_all(buf);
  bool read = false, written = false;
  while (!rest_all.empty()) {
    const size_t nl = rest_all.find('\n');
    std::string_view line(rest_all.substr(0, nl));
    rest_all.remove_prefix(nl == std::string_view::npos ? rest_all.size() : nl + 1);
    if (line.starts_with("read_bytes: ")) {
      p.disk_read = number(line.substr(12));
      read = true;
    } else if (line.starts_with("write_bytes: ")) {
      p.disk_written = number(line.substr(13));
      written = true;
    }
    if (read && written) {
      p.has_disk = true;
      return;
    }
  }
}

void processes(Snapshot& s, const std::atomic<bool>* stop) {
  sampling_metrics().process_batches.fetch_add(1, std::memory_order_relaxed);
  static thread_local std::unordered_map<int, Counters> perf;
  // Reserve descriptors for procfs, the terminal and screenshot output.
  rlimit limit{};
  constexpr size_t kMaxPerfDescriptors = 512;
  const size_t budget = getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_cur > 64
                            ? std::min(static_cast<size_t>(limit.rlim_cur - 64), kMaxPerfDescriptors) : 0;
  size_t used = 0;
  s.processes.reserve(perf.size());
  for (auto& [pid, counters] : perf) {
    counters.seen = false;
    used += counters.descriptors();
  }
  size_t available = budget > used ? budget - used : 0;
  const int proc = open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (proc < 0) return;
  each_dir_entry(proc, stop, [&](const char* name, size_t length) {
    int pid = 0;
    if (!parse_pid(name, length, pid)) return true;
    const int dir = openat(proc, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) return true;
    Process p;
    p.pid = pid;
    if (read_process_stat_at(dir, p)) {
      read_io_at(dir, p);
      if (available || perf.contains(p.pid)) {
        auto& counters = perf[p.pid];
        counters.seen = true;
        counters.collect(p, available, s.at);
      }
      s.processes.push_back(std::move(p));
    }
    close(dir);
    return true;
  });
  close(proc);
  std::erase_if(perf, [](const auto& pair) { return !pair.second.seen; });
}

}

ConnectionSample sample_connections(const std::atomic<bool>* stop) {
  SamplingMetrics& metrics = sampling_metrics();
  metrics.connection_polls.fetch_add(1, std::memory_order_relaxed);
  ConnectionSample out;
  static thread_local std::unordered_map<uint64_t, ProcessId> owners;
  static thread_local std::unordered_map<ProcessId, std::string, ProcessIdHash> names;
  static thread_local std::unordered_map<ProcessId, int, ProcessIdHash> sockets;
  owners.clear();
  names.clear();
  sockets.clear();
  uint64_t fd_entries = 0, net_reads = 0;
  const int proc = open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (proc >= 0) {
    each_dir_entry(proc, stop, [&](const char* entry, size_t length) {
      int pid = 0;
      if (!parse_pid(entry, length, pid)) return true;
      const int dir = openat(proc, entry, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
      if (dir < 0) return true;
      Process p;
      p.pid = pid;
      if (!read_process_stat_at(dir, p)) {
        close(dir);
        return true;
      }
      const ProcessId id{pid, p.started};
      names.emplace(id, p.name);
      sockets.try_emplace(id, 0);
      const int fds = openat(dir, "fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
      close(dir);
      if (fds >= 0) {
        each_dir_entry(fds, stop, [&](const char* fd_name, size_t) {
          if (fd_name[0] == '.') return true;
          ++fd_entries;
          char buffer[64];  // socket:[<uint64 inode>]
          const auto n = readlinkat(fds, fd_name, buffer, sizeof buffer);
          if (n <= 9 || n == static_cast<ssize_t>(sizeof buffer)) return true;
          std::string_view link(buffer, static_cast<size_t>(n));
          if (link.starts_with("socket:[") && link.back() == ']')
            owners.emplace(number(link.substr(8, link.size() - 9)), id);
          return true;
        });
        close(fds);
      }
      return true;
    });
  }
  static thread_local std::string table;
  static constexpr std::string_view protocols[] = {"tcp", "tcp6", "udp", "udp6"};
  for (const std::string_view proto : protocols) {
    if ((stop && stop->load()) || proc < 0) break;
    const std::string path = "net/" + std::string(proto);
    ++net_reads;
    if (!read_at(proc, path.c_str(), table)) continue;
    std::string_view rows(table);
    bool header = true;
    while (!rows.empty()) {
      const size_t nl = rows.find('\n');
      std::string_view row = rows.substr(0, nl);
      rows.remove_prefix(nl == std::string_view::npos ? rows.size() : nl + 1);
      if (header) { header = false; continue; }
      std::string_view rest(row);
      token(rest);
      const auto local = token(rest), remote = token(rest), state = token(rest);
      for (int i = 0; i < 5; ++i) token(rest);
      const auto inode = token(rest);
      if (inode.empty()) continue;
      Connection c;
      c.protocol = proto.size() == 3 ? std::string(proto) + "4" : std::string(proto);
      c.local = endpoint(local);
      if (number(remote.substr(remote.find(':') + 1), 16)) c.remote = endpoint(remote);
      if (proto.starts_with("tcp")) {
        constexpr const char* states[] = {"",          "ESTABLISHED", "SYN_SENT",    "SYN_RECEIVED", "FIN_WAIT1",
                                          "FIN_WAIT2", "TIME_WAIT",   "CLOSED",      "CLOSE_WAIT",   "LAST_ACK",
                                          "LISTEN",    "CLOSING",     "NEW_SYN_RECV"};
        auto id = number(state, 16);
        if (id < 13) c.state = states[id];
      }
      if (auto it = owners.find(number(inode)); it != owners.end()) {
        c.pid = it->second.pid;
        if (const auto name = names.find(it->second); name != names.end()) c.process = name->second;
        ++sockets[it->second];
      }
      out.connections.push_back(std::move(c));
    }
  }
  out.sockets.reserve(sockets.size());
  for (const auto& [id, count] : sockets) out.sockets.push_back({id, count});
  metrics.proc_fd_entries.fetch_add(fd_entries, std::memory_order_relaxed);
  metrics.proc_net_reads.fetch_add(net_reads, std::memory_order_relaxed);
  if (proc >= 0) close(proc);
  out.at = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
  return out;
}

ProcessNetSample sample_process_network(const std::atomic<bool>*) {
  sampling_metrics().process_network_polls.fetch_add(1, std::memory_order_relaxed);
  return {};
}

Temperatures sample_temperatures(const std::atomic<bool>* stop) {
  sampling_metrics().temperature_polls.fetch_add(1, std::memory_order_relaxed);
  return sensors(stop);
}
std::string terminate_process(ProcessId target) {
  if (target.pid <= 1 || !target.started || target.pid == getpid()) return "Cannot terminate this process";
  // Bind the signal to this process even if the PID is recycled after reading stat.
  const int fd = syscall(SYS_pidfd_open, target.pid, 0);
  if (fd < 0) return std::strerror(errno);
  Process current;
  std::string error;
  if (!read_process_stat(fs::path("/proc") / std::to_string(target.pid), current) || current.started != target.started)
    error = "Process exited or identity changed";
  else if (syscall(SYS_pidfd_send_signal, fd, SIGTERM, nullptr, 0) != 0)
    error = std::strerror(errno);
  close(fd);
  return error;
}

Snapshot sample_fast(bool network, const std::atomic<bool>* stop) {
  sampling_metrics().fast_calls.fetch_add(1, std::memory_order_relaxed);
  Snapshot s;
  s.network_enabled = network;
  s.at = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
  s.load1 = -1;
  {
    static thread_local std::string buf;
    if (read_all("/proc/loadavg", buf)) {
      char* end = nullptr;
      const double value = std::strtod(buf.c_str(), &end);
      if (end != buf.c_str()) s.load1 = value;
    }
  }
  s.uptime_s = number(line("/proc/uptime"));
  static const std::string model = [] {
    static thread_local std::string buf;
    if (!read_all("/proc/cpuinfo", buf)) return std::string("Linux");
    std::string_view rest_all(buf);
    while (!rest_all.empty()) {
      const size_t nl = rest_all.find('\n');
      std::string_view row = rest_all.substr(0, nl);
      rest_all.remove_prefix(nl == std::string_view::npos ? rest_all.size() : nl + 1);
      if (row.starts_with("model name") || row.starts_with("Hardware")) {
        const size_t colon = row.find(':');
        return colon == std::string_view::npos ? std::string("Linux") : sanitize_name(row.substr(colon + 2));
      }
    }
    return std::string("Linux");
  }();
  s.cpu_model = model;
  {
    static thread_local std::string stat;
    if (read_all("/proc/stat", stat)) {
      std::string_view rest_all(stat);
      while (!rest_all.empty()) {
        const size_t nl = rest_all.find('\n');
        std::string_view row = rest_all.substr(0, nl);
        rest_all.remove_prefix(nl == std::string_view::npos ? rest_all.size() : nl + 1);
        std::string_view rest(row);
        const auto key = token(rest);
        if (key == "btime") {
          s.boot_time = number(token(rest));
          continue;
        }
        if (!key.starts_with("cpu") || key == "cpu") continue;
        auto w0 = token(rest), w1 = token(rest), w2 = token(rest), w3 = token(rest),
             w4 = token(rest), w5 = token(rest), w6 = token(rest), w7 = token(rest);
        if (w0.empty() || w1.empty() || w2.empty() || w3.empty() || w4.empty() || w5.empty() || w6.empty() || w7.empty()) continue;
        const uint64_t u = number(w0), n = number(w1), k = number(w2), idle = number(w3),
                       wait = number(w4), irq = number(w5), soft = number(w6), steal = number(w7);
        s.cores.push_back({uint32_t(u), uint32_t(k + irq + soft + steal), uint32_t(idle + wait), uint32_t(n)});
      }
    }
  }
  s.logical_cpus = s.cores.size();
  constexpr std::string_view mem_keys[] = {"MemTotal:", "MemAvailable:", "MemFree:", "Cached:", "SwapTotal:", "SwapFree:"};
  constexpr std::string_view vm_keys[] = {"pgfault", "pgpgin", "pgpgout"};
  const auto [total, available, free, cached, swap, unused] = fields("/proc/meminfo", mem_keys);
  const auto [faults, in_pages, out_pages] = fields("/proc/vmstat", vm_keys);
  auto& m = s.memory;
  m.total = total * 1024;
  m.used = m.total - std::min(m.total, available * 1024);
  m.free = free * 1024;
  m.cached = cached * 1024;
  m.swap_total = swap * 1024;
  const uint64_t swap_free = std::min(m.swap_total, unused * 1024);
  m.swap_used = m.swap_total - swap_free;
  m.faults = faults;
  static const auto page = sysconf(_SC_PAGESIZE);
  m.pageins = in_pages * 1024 / page;
  m.pageouts = out_pages * 1024 / page;
  {
    static thread_local std::string dev;
    static thread_local std::unordered_map<std::string, std::pair<bool, bool>> iface_flags;
    static thread_local double flags_at = -1;
    if (flags_at < 0 || s.at < flags_at || s.at - flags_at >= 30) {
      iface_flags.clear();
      flags_at = s.at;
    }
    if (read_all("/proc/net/dev", dev)) {
      std::string_view rest_all(dev);
      bool header = true;
      while (!rest_all.empty()) {
        const size_t nl = rest_all.find('\n');
        std::string_view row = rest_all.substr(0, nl);
        rest_all.remove_prefix(nl == std::string_view::npos ? rest_all.size() : nl + 1);
        if (header) { header = false; continue; }
        const size_t pos = row.find(':');
        if (pos == std::string_view::npos) continue;
        Interface iface;
        std::string_view name_rest(row.substr(0, pos));
        iface.name = sanitize_name(token(name_rest));
        std::string_view rest(row.substr(pos + 1));
        iface.in_bytes = number(token(rest));
        for (int i = 0; i < 7; ++i) token(rest);
        auto out_word = token(rest);
        if (out_word.empty() && iface.in_bytes == 0) {
          // Malformed short row: same skip as the streaming version.
          continue;
        }
        iface.out_bytes = number(out_word);
        auto it = iface_flags.find(iface.name);
        if (it == iface_flags.end()) {
          auto flags = line("/sys/class/net/" + iface.name + "/flags");
          auto bits = flags.size() > 2 ? number(flags.substr(2), 16) : 0;
          it = iface_flags.emplace(iface.name, std::pair{static_cast<bool>(bits & 1), static_cast<bool>(bits & 8)}).first;
        }
        iface.up = it->second.first;
        iface.loopback = it->second.second;
        s.interfaces.push_back(std::move(iface));
      }
    }
  }
  if (!m.total || s.cores.empty()) throw std::runtime_error("cannot read CPU or memory from /proc");
  processes(s, stop);
  return s;
}

Snapshot sample(bool network, const std::atomic<bool>* stop, bool detail) {
  Snapshot s = sample_fast(network, stop);
  if (!detail) return s;
  s.temperatures = sample_temperatures(stop);
  if (network) {
    ConnectionSample connections = sample_connections(stop);
    std::unordered_map<ProcessId, int, ProcessIdHash> sockets;
    sockets.reserve(connections.sockets.size());
    for (const ProcessSocketCount& count : connections.sockets) sockets.emplace(count.id, count.sockets);
    for (Process& p : s.processes) {
      if (const auto it = sockets.find(ProcessId{p.pid, p.started}); it != sockets.end()) p.sockets = it->second;
    }
    s.connections = std::move(connections.connections);
  }
  return s;
}
}
