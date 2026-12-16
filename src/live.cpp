#include "live.hpp"

#include <chrono>
#include <future>
#include <stdexcept>

#include "axtui/loop.hpp"
#include "sample.hpp"

namespace terminal_activity {

Live::Live(double interval_seconds, bool network, std::function<Snapshot(bool)> sampler)
    : interval_(interval_seconds), network_(network), sampler_(std::move(sampler)), latest_(std::make_shared<const Rates>()) {
  if (!(interval_seconds > 0.05)) throw std::invalid_argument("Live interval must be positive");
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
  if (failure_ && !published_) std::rethrow_exception(failure_);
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
#ifdef __APPLE__
  bool preview = network_;
#elif defined(_WIN32)
  bool preview = true;
#endif
  std::unique_lock lock(mu_);
  while (!stop_.load()) {
   try {
    cv_.wait(lock, [&] { return stop_.load() || !paused_; });
    if (stop_.load()) break;
    if (generation != generation_) {
      generation = generation_;
      monitor_.resume();
      next = Clock::now();
    }
    lock.unlock();
    Snapshot snapshot;
    if (sampler_) {
      snapshot = sampler_(network_);
#if defined(__APPLE__) || defined(_WIN32)
      if (preview) {
        auto first = std::make_shared<const Rates>(Monitor{}.update(snapshot));
        lock.lock();
        if (stop_.load() || generation != generation_) continue;
        latest_ = std::move(first);
        published_ = true;
        failure_ = nullptr;
        preview = false;
        axtui::wake();
        lock.unlock();
      }
#endif
    } else {
#ifdef __APPLE__
    snapshot = sample_base(network_, &stop_);
    // Read temperatures in parallel with the network phase of this same sample.
    auto sensors = std::async(std::launch::async, read_temperatures, &stop_);
#endif
#if defined(__APPLE__) || defined(_WIN32)
    if (preview) {
      // An incomplete preview must never become the baseline for rate calculations.
#ifdef _WIN32
      auto first = std::make_shared<const Rates>(Monitor{}.update(sample_preview(network_)));
#else
      auto first = std::make_shared<const Rates>(Monitor{}.update(snapshot));
#endif
      lock.lock();
      if (stop_.load() || generation != generation_) continue;
      latest_ = std::move(first);
      published_ = true;
      failure_ = nullptr;
      preview = false;
      axtui::wake();
      lock.unlock();
    }
#endif
#ifdef __APPLE__
    if (network_) sample_network(snapshot, &stop_);
    snapshot.temperatures = sensors.get();
#else
    snapshot = sample(network_, &stop_);
#endif
    }
    lock.lock();
    if (stop_.load() || generation != generation_) continue;
    lock.unlock();
    auto rates = std::make_shared<const Rates>(monitor_.update(std::move(snapshot)));
    lock.lock();
    if (stop_.load() || generation != generation_) continue;
    latest_ = std::move(rates);
    published_ = true;
    failure_ = nullptr;
    axtui::wake();
    // Skip missed deadlines instead of issuing a burst of catch-up samples.
    const auto now = Clock::now();
    next += interval * (1 + (now - next) / interval);
    cv_.wait_until(lock, next, [&] { return stop_.load() || generation != generation_; });
   } catch (...) {
     // One failed sample keeps the last frame, marked with the error, and retries
     // next cycle. A failure before the first frame is fatal, so latest() can report it.
     if (lock.owns_lock()) lock.unlock();
     bool fatal = false;
     {
       const std::lock_guard guard(mu_);
       failure_ = std::current_exception();
       fatal = !published_;
      if (!fatal && latest_) {
        auto stale = std::make_shared<Rates>(*latest_);
        stale->sample_error = "sampling failed";
        try {
          std::rethrow_exception(failure_);
        } catch (const std::exception& error) {
          stale->sample_error = error.what();
        } catch (...) {
        }
        latest_ = std::move(stale);
      }
     }
     axtui::wake();
     if (fatal) throw;
     lock.lock();
     cv_.wait_for(lock, interval, [&] { return stop_.load() || generation != generation_; });
   }
  }
} catch (...) {
  // Unwind the UI on its own thread so the terminal restores its modes.
  {
    std::lock_guard<std::mutex> lock(mu_);
    failure_ = std::current_exception();
  }
  axtui::wake();
}

}
