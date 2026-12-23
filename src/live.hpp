// Samples in the background and publishes the latest rates.
#pragma once
#include <atomic>
#include <condition_variable>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include "model.hpp"

namespace terminal_activity {

class Live {
 public:
  // sampler replaces platform sampling when set; tests use it to force failures.
  Live(double interval_seconds, bool network, std::function<Snapshot(bool)> sampler = nullptr);
  ~Live();
  Live(const Live&) = delete;
  Live& operator=(const Live&) = delete;

  // Never null. The rates stay the same until the next sample.
  std::shared_ptr<const Rates> latest() const;
  void set_paused(bool paused);
  bool paused() const { return paused_; }

 private:
  void run();

  const double interval_;
  const bool network_;
  const std::function<Snapshot(bool)> sampler_;
  std::atomic<bool> paused_{false};
  uint64_t generation_ = 0;
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::shared_ptr<const Rates> latest_;
  bool published_ = false;  // guarded by mu_; a failure before the first frame is fatal
  std::exception_ptr failure_;
  Monitor monitor_;  // used only by the thread
  // Thread-only grading state: expensive detail (connections, temperatures,
  // per-process network) is sampled every fourth cycle and merged into the
  // lightweight snapshots in between. detail_ is the newest full snapshot and
  // detail_base_ the full one before it, for counter extrapolation.
  int until_full_ = 0;
  bool have_detail_ = false;
  Snapshot detail_, detail_base_;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

}
