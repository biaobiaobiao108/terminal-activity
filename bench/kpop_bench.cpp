// Optional micro-benchmarks (KPOP_BUILD_BENCH=ON). Prints CPU milliseconds;
// wall-clock timing only where a sample includes a mandated sleep.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <vector>

#include "axtui/test.hpp"
#include "dashboard.hpp"
#include "model.hpp"
#include "sample.hpp"
#include "wall.hpp"

using namespace terminal_activity;
using Clock = std::chrono::steady_clock;

static double cpu_ms(Clock::time_point a, Clock::time_point b) {
  return std::chrono::duration<double, std::milli>(b - a).count();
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

static std::vector<double> percentiles(std::vector<double> v) {
  std::sort(v.begin(), v.end());
  auto at = [&](double q) { return v[static_cast<size_t>(q * (v.size() - 1))]; };
  return {at(0.5), at(0.95), v.back()};
}

int main() {
  // Real sampling, network + detail on and off.
  for (bool net : {true, false}) {
    for (bool detail : {true, false}) {
      std::vector<double> samples;
      for (int i = 0; i < 20; ++i) {
        const auto a = Clock::now();
        volatile size_t n = sample(net, nullptr, detail).processes.size();
        (void)n;
        samples.push_back(cpu_ms(a, Clock::now()));
      }
      const auto p = percentiles(samples);
      std::printf("sample(network=%d detail=%d)  p50 %.3f ms  p95 %.3f ms  max %.3f ms\n",
                  net ? 1 : 0, detail ? 1 : 0, p[0], p[1], p[2]);
    }
  }
  // Deterministic model work.
  for (int n : {500, 2000}) {
    Monitor monitor;
    monitor.update(synthetic(0, n, 0));
    std::vector<double> updates;
    Rates rates;
    for (int i = 1; i <= 10; ++i) {
      rates = monitor.update(synthetic(i, n, static_cast<uint64_t>(i)));
      const auto a = Clock::now();
      rates = monitor.update(synthetic(i + 0.5, n, static_cast<uint64_t>(i) + 1));
      updates.push_back(cpu_ms(a, Clock::now()));
    }
    const auto p = percentiles(updates);
    std::printf("monitor.update(%d processes)  p50 %.3f ms  p95 %.3f ms  max %.3f ms\n", n, p[0], p[1], p[2]);
    const auto a = Clock::now();
    volatile size_t rows = ranked(rates, Sort::Cpu).size();
    (void)rows;
    std::printf("ranked(%d)  %.3f ms\n", n, cpu_ms(a, Clock::now()));
    (void)rates.process_history(rates.processes.front().id());
  }
  // Frame work. Tester uses its own clock; idle() draws exactly one frame.
  {
    Monitor monitor;
    monitor.update(synthetic(0, 500, 0));
    const Rates rates = monitor.update(synthetic(1, 500, 1));
    DashState dash;
    axtui::Tester dash_t([&](axtui::Ui& ui) { return dashboard(ui, rates, dash, false); },
                          axtui::TermSize{120, 40, 17, 36});
    std::vector<double> frames;
    for (int i = 0; i < 20; ++i) {
      const auto a = Clock::now();
      dash_t.idle();
      frames.push_back(cpu_ms(a, Clock::now()));
    }
    const auto p = percentiles(frames);
    std::printf("dashboard frame 120x40  p50 %.3f ms  p95 %.3f ms  max %.3f ms\n", p[0], p[1], p[2]);
    WallState wall_state;
    axtui::Tester wall_t([&](axtui::Ui& ui) { return wall(ui, rates, wall_state, false); },
                         axtui::TermSize{200, 50, 17, 36});
    frames.clear();
    for (int i = 0; i < 20; ++i) {
      const auto a = Clock::now();
      wall_t.idle();
      frames.push_back(cpu_ms(a, Clock::now()));
    }
    const auto q = percentiles(frames);
    std::printf("wall frame 200x50  p50 %.3f ms  p95 %.3f ms  max %.3f ms\n", q[0], q[1], q[2]);
  }
  return 0;
}
