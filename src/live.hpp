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

// Platform sources for the slow domains. Empty functions disable a domain;
// production Live() fills them with the platform implementations.
struct SlowSource {
  std::function<Temperatures(const std::atomic<bool>*)> temperatures;
  std::function<ConnectionSample(const std::atomic<bool>*)> connections;
  std::function<ProcessNetSample(const std::atomic<bool>*)> process_network;
};

struct SlowCadence {
  double temperatures = 0;  // also used for per-process network
  double connections = 0;
};

SlowCadence slow_cadence(double interval_seconds);

class Live {
 public:
  // sampler replaces platform fast sampling when set; tests use it to force failures.
  Live(double interval_seconds, bool network, std::function<Snapshot(bool)> sampler = nullptr, SlowSource slow = {});
  ~Live();
  Live(const Live&) = delete;
  Live& operator=(const Live&) = delete;

  // Never null. The rates stay the same until the next sample.
  std::shared_ptr<const Rates> latest() const;
  void set_paused(bool paused);
  bool paused() const { return paused_; }

 private:
  void stop_and_join();
  void run();
  void run_slow();
  void deposit_slow(SlowUpdate update, uint64_t generation);

  const double interval_;
  const bool network_;
  const std::function<Snapshot(bool)> sampler_;
  SlowSource slow_;
  std::atomic<bool> paused_{false};
  uint64_t generation_ = 0;
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::shared_ptr<const Rates> latest_;
  bool published_ = false;  // guarded by mu_; a failure before the first frame is fatal
  std::exception_ptr failure_;
  Monitor monitor_;  // used only by the fast thread
  std::atomic<bool> stop_{false};
  std::thread thread_;

  std::mutex slow_mu_;
  std::condition_variable slow_cv_;
  // Set while paused and while stopping so a running slow child can exit.
  std::atomic<bool> slow_cancel_{false};
  bool slow_ready_ = false, slow_paused_ = false;
  uint64_t slow_generation_ = 0;
  SlowUpdate slow_pending_;
  bool slow_pending_any_ = false;
  std::thread slow_thread_;
};

}
