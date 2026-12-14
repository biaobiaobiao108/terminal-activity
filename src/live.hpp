// Samples in the background, once an interval, and hands the latest rates to the view.
#pragma once
#include <atomic>
#include <condition_variable>
#include <exception>
#include <memory>
#include <mutex>
#include <thread>

#include "model.hpp"

namespace terminal_activity {

class Live {
 public:
  Live(double interval_seconds, bool network);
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
  std::atomic<bool> paused_{false};
  uint64_t generation_ = 0;
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::shared_ptr<const Rates> latest_;
  std::exception_ptr failure_;
  Monitor monitor_;  // used only by the thread
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

}  // namespace terminal_activity
