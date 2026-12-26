// Optional micro-benchmarks (KPOP_BUILD_BENCH=ON).
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <numeric>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "axtui/canvas.hpp"
#include "axtui/metrics.hpp"
#include "axtui/presenter.hpp"
#include "axtui/test.hpp"
#include "axtui/tile_pixels.hpp"
#include "dashboard.hpp"
#include "model.hpp"
#include "sample.hpp"

using namespace terminal_activity;
using Clock = std::chrono::steady_clock;

static double elapsed_ms(Clock::time_point a, Clock::time_point b) {
  return std::chrono::duration<double, std::milli>(b - a).count();
}

static double thread_ms() {
#ifdef _WIN32
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) return 0;
  const uint64_t k = (static_cast<uint64_t>(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime;
  const uint64_t u = (static_cast<uint64_t>(user.dwHighDateTime) << 32) | user.dwLowDateTime;
  return static_cast<double>(k + u) / 1e4;
#elif defined(CLOCK_THREAD_CPUTIME_ID)
  timespec ts{};
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return 0;
  return static_cast<double>(ts.tv_sec) * 1e3 + static_cast<double>(ts.tv_nsec) / 1e6;
#else
  return static_cast<double>(std::clock()) * 1e3 / CLOCKS_PER_SEC;
#endif
}

struct Timing {
  double wall_ms = 0, cpu_ms = 0;
};

struct Summary {
  double wall50 = 0, wall95 = 0, wall_max = 0;
  double cpu50 = 0, cpu95 = 0, cpu_max = 0;
};

static Summary summarize(std::vector<Timing> samples) {
  std::vector<double> wall, cpu;
  for (const Timing& sample : samples) {
    wall.push_back(sample.wall_ms);
    cpu.push_back(sample.cpu_ms);
  }
  auto percentiles = [](std::vector<double> values) {
    std::sort(values.begin(), values.end());
    auto at = [&](double q) { return values[static_cast<size_t>(q * (values.size() - 1))]; };
    return std::vector<double>{at(0.5), at(0.95), values.back()};
  };
  const auto w = percentiles(std::move(wall));
  const auto c = percentiles(std::move(cpu));
  return {w[0], w[1], w[2], c[0], c[1], c[2]};
}

static Snapshot synthetic(double at, int n, uint64_t step) {
  Snapshot s;
  s.at = at;
  s.logical_cpus = 8;
  s.uptime_s = 3600;
  s.boot_time = 1700000000;
  s.cpu_model = "bench cpu";
  s.memory.total = 16ull << 30;
  s.memory.used = 8ull << 30;
  s.cores.assign(8, Core{1000, 2000, 3000, 100});
  s.processes.reserve(static_cast<size_t>(n));
  for (int i = 0; i < n; ++i) {
    Process p;
    p.pid = 1000 + i;
    p.ppid = 1;
    p.started = 7;
    p.name = "process-" + std::to_string(i);
    p.has_cpu = p.has_memory = p.has_disk = true;
    const uint64_t base = static_cast<uint64_t>(i) * 100000;
    p.cpu_ns = base + step * 1000000;
    p.cycles = base + step * 100000000;
    p.instructions = base + step * 50000000;
    p.footprint = p.resident = (static_cast<uint64_t>(i % 97) + 1) << 20;
    p.disk_read = base + step * 1000;
    p.disk_written = base + step * 2000;
    s.processes.push_back(std::move(p));
  }
  return s;
}

int main() {
  // Real sampling, network + detail on and off. Wall and thread CPU time are
  // reported separately because sample() includes kernel work.
  for (bool net : {true, false}) {
    for (bool detail : {true, false}) {
      std::vector<Timing> samples;
      for (int i = 0; i < 20; ++i) {
        const auto wall_start = Clock::now();
        const double cpu_start = thread_ms();
        volatile size_t n = sample(net, nullptr, detail).processes.size();
        (void)n;
        samples.push_back({elapsed_ms(wall_start, Clock::now()), thread_ms() - cpu_start});
      }
      const Summary p = summarize(std::move(samples));
      std::printf("sample(network=%d detail=%d)  wall p50 %.3f p95 %.3f max %.3f ms  cpu p50 %.3f p95 %.3f max %.3f ms\n",
                  net ? 1 : 0, detail ? 1 : 0, p.wall50, p.wall95, p.wall_max, p.cpu50, p.cpu95, p.cpu_max);
    }
  }

  for (int n : {100, 500, 1000, 2000}) {
    Monitor monitor;
    monitor.update(synthetic(0, n, 0));
    Rates rates;
    std::vector<Timing> updates;
    for (int i = 1; i <= 12; ++i) {
      Snapshot next = synthetic(i, n, static_cast<uint64_t>(i));
      const auto wall_start = Clock::now();
      const double cpu_start = thread_ms();
      rates = monitor.update(std::move(next));
      updates.push_back({elapsed_ms(wall_start, Clock::now()), thread_ms() - cpu_start});
    }
    const Summary p = summarize(std::move(updates));
    std::printf("monitor.update(%d processes)  wall p50 %.3f p95 %.3f max %.3f ms  cpu p50 %.3f ms\n", n,
                p.wall50, p.wall95, p.wall_max, p.cpu50);

    std::vector<Timing> rankings;
    volatile size_t rows = 0;
    for (int i = 0; i < 20; ++i) {
      const auto wall_start = Clock::now();
      const double cpu_start = thread_ms();
      rows = ranked(rates, Sort::Cpu).size();
      rankings.push_back({elapsed_ms(wall_start, Clock::now()), thread_ms() - cpu_start});
    }
    const Summary r = summarize(std::move(rankings));
    std::printf("ranked(%d)  wall p50 %.3f p95 %.3f ms  cpu p50 %.3f ms  rows %zu\n", n, r.wall50,
                r.wall95, r.cpu50, static_cast<size_t>(rows));
  }

  // Dashboard frames mutate visible values so every frame has real damage.
  for (int n : {100, 500, 1000, 2000}) {
    Monitor monitor;
    monitor.update(synthetic(0, n, 0));
    Rates rates = monitor.update(synthetic(1, n, 1));
    DashState dash;
    axtui::Tester tester([&](axtui::Ui& ui) { return dashboard(ui, rates, dash, false); },
                         axtui::TermSize{120, 40, 17, 36});
    axtui::set_metrics_enabled(true);
    (void)axtui::take_metrics();
    tester.idle();
    (void)axtui::take_metrics();
    std::vector<Timing> frames;
    for (int i = 0; i < 20; ++i) {
      rates.cpu = 0.1 + 0.03 * i;
      rates.processes[static_cast<size_t>(i) % rates.processes.size()].cpu = 2.0 + i;
      const auto wall_start = Clock::now();
      const double cpu_start = thread_ms();
      tester.idle();
      frames.push_back({elapsed_ms(wall_start, Clock::now()), thread_ms() - cpu_start});
    }
    const axtui::ActivityMetrics ui = axtui::take_metrics();
    axtui::set_metrics_enabled(false);
    const Summary p = summarize(std::move(frames));
    const double frames_count = static_cast<double>(std::max<uint64_t>(1, ui.frames));
    std::printf("dashboard(%d processes, 120x40)  wall p50 %.3f p95 %.3f max %.3f ms  cpu p50 %.3f ms  "
                "build %.3f layout %.3f regions %.3f clear %.3f paint %.3f ms/frame\n",
                n, p.wall50, p.wall95, p.wall_max, p.cpu50,
                ui.build_ns / 1e6 / frames_count, ui.layout_ns / 1e6 / frames_count,
                ui.regions_ns / 1e6 / frames_count, ui.clear_ns / 1e6 / frames_count,
                ui.paint_ns / 1e6 / frames_count);

    const axtui::Canvas& canvas = tester.canvas();
    const int tile_w = std::min(canvas.width(), 10 * 17);
    const int tile_h = std::min(canvas.height(), 2 * 36);
    axtui::detail::TilePixels pixels;
    std::string raw;
    pixels.capture(canvas, 0, 0, tile_w, tile_h, raw);
    std::vector<Timing> comparisons, compressions;
    std::string payload;
    for (int i = 0; i < 30; ++i) {
      const auto compare_wall = Clock::now();
      const double compare_cpu = thread_ms();
      volatile bool same = pixels.matches(canvas, 0, 0, tile_w, tile_h);
      (void)same;
      comparisons.push_back({elapsed_ms(compare_wall, Clock::now()), thread_ms() - compare_cpu});

      const auto compress_wall = Clock::now();
      const double compress_cpu = thread_ms();
      payload = axtui::detail::tile_payload(raw);
      compressions.push_back({elapsed_ms(compress_wall, Clock::now()), thread_ms() - compress_cpu});
    }
    const Summary compare = summarize(std::move(comparisons));
    const Summary compress = summarize(std::move(compressions));
    std::printf("tile(%dx%d)  compare p50 %.3f ms  compress p50 %.3f ms  raw %zu bytes  payload %zu bytes\n",
                tile_w, tile_h, compare.wall50, compress.wall50, raw.size(), payload.size());
  }
  return 0;
}
