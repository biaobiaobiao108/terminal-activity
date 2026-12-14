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

void Live::set_paused(bool paused) {
  {
    std::lock_guard lock(mu_);
    if (paused_ == paused) return;
    paused_ = paused;
    ++generation_;
  }
  cv_.notify_all();
}

void Live::run() try {
  using Clock = std::chrono::steady_clock;
  const auto interval = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(interval_));
  auto next = Clock::now();
  uint64_t generation = 0;
  std::unique_lock lock(mu_);
  while (!stop_.load()) {
    cv_.wait(lock, [&] { return stop_.load() || !paused_; });
    if (stop_.load()) break;
    if (generation != generation_) {
      generation = generation_;
      monitor_.resume();
      next = Clock::now();
    }
    lock.unlock();
    auto snapshot = sample(network_, &stop_);
    lock.lock();
    if (stop_.load() || generation != generation_) continue;
    lock.unlock();
    auto rates = std::make_shared<const Rates>(monitor_.update(std::move(snapshot)));
    lock.lock();
    if (stop_.load() || generation != generation_) continue;
    latest_ = std::move(rates);
    axtui::wake();
    // Skip missed deadlines instead of issuing a burst of catch-up samples.
    const auto now = Clock::now();
    next += interval * (1 + (now - next) / interval);
    cv_.wait_until(lock, next, [&] { return stop_.load() || generation != generation_; });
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
