#include "live.hpp"

#include <chrono>

#include "axtui/loop.hpp"
#include "sample.hpp"

namespace terminal_activity {

Live::Live(double interval_seconds, bool network)
    : interval_(interval_seconds), network_(network), latest_(std::make_shared<const Rates>()) {
  thread_ = std::thread([this] { run(); });
}

Live::~Live() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    stop_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable()) thread_.join();
}

std::shared_ptr<const Rates> Live::latest() const {
  std::lock_guard<std::mutex> lock(mu_);
  if (failure_) std::rethrow_exception(failure_);
  return latest_;
}

void Live::run() try {
  const auto interval = std::chrono::duration<double>(interval_);
  while (!stop_) {
    if (!paused_) {
      auto rates = std::make_shared<const Rates>(monitor_.update(sample(network_)));
      {
        std::lock_guard<std::mutex> lock(mu_);
        latest_ = std::move(rates);
      }
      axtui::wake();  // draw the new numbers
    }
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait_for(lock, interval, [this] { return stop_.load(); });
  }
} catch (...) {
  // Unwind the UI on its own thread so the terminal restores its modes.
  {
    std::lock_guard<std::mutex> lock(mu_);
    failure_ = std::current_exception();
  }
  axtui::wake();
}

}  // namespace terminal_activity
