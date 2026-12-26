// Optional JSON Lines profiler. Disabled unless --profile is supplied.
#pragma once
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
  void close();
  bool active() const;

  void record_fast_sample(double seconds);
  void record_slow(std::string_view domain, double seconds);
  void maybe_write(bool force = false);

 private:
  Profiler();
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

inline bool profiling() { return Profiler::instance().active(); }

}
