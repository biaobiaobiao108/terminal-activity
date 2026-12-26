// Optional JSON Lines profiler. Disabled unless --profile is supplied.
#pragma once
#include <chrono>
#include <memory>
#include <string>
#include <string_view>

namespace terminal_activity {

class Profiler {
 public:
  static Profiler& instance();
  ~Profiler();
  Profiler(const Profiler&) = delete;
  Profiler& operator=(const Profiler&) = delete;

  // Opens a fresh file, resets platform work counters and enables renderer
  // timing. Returns false when the file cannot be created.
  bool open(const std::string& path);
  bool close();
  bool active() const;

  void record_fast_sample(double seconds);
  void record_platform(std::string_view domain, double seconds);
  void record_slow(std::string_view domain, double seconds);
  void maybe_write(bool force = false);

 private:
  Profiler();
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

inline bool profiling() { return Profiler::instance().active(); }

struct TimedSample {
  const bool enabled = profiling();
  const std::string_view domain;
  const std::chrono::steady_clock::time_point start = enabled ? std::chrono::steady_clock::now()
                                                             : std::chrono::steady_clock::time_point{};
  explicit TimedSample(std::string_view name) : domain(name) {}
  ~TimedSample() {
    if (!enabled) return;
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (domain.empty()) Profiler::instance().record_fast_sample(seconds);
    else if (domain.starts_with("platform.")) Profiler::instance().record_platform(domain.substr(9), seconds);
    else Profiler::instance().record_slow(domain, seconds);
  }
};

}
