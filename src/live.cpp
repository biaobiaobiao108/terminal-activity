#include "live.hpp"

#include <chrono>
#include <cmath>
#include <future>
#include <stdexcept>
#include <unordered_map>

#include "axtui/loop.hpp"
#include "sample.hpp"

namespace terminal_activity {

namespace {

// Values from the latest full sample, extended to `s`: temperatures and
// connections are point-in-time, so they carry over; per-process network
// counters are extrapolated from the rate between the last two full samples
// so Monitor still sees a counter on every cycle.
void merge_detail(Snapshot& s, const Snapshot& detail, const Snapshot& base) {
  s.temperatures = detail.temperatures;
  s.connections = detail.connections;
  std::unordered_map<int, const Process*> in_detail, in_base;
  in_detail.reserve(detail.processes.size());
  for (const Process& d : detail.processes) in_detail.emplace(d.pid, &d);
  const bool extrapolate = base.at > 0 && detail.at > base.at && s.at >= detail.at;
  if (extrapolate) {
    in_base.reserve(base.processes.size());
    for (const Process& b : base.processes) in_base.emplace(b.pid, &b);
  }
  for (Process& p : s.processes) {
    const auto dit = in_detail.find(p.pid);
    if (dit == in_detail.end() || dit->second->started != p.started) continue;
    const Process& d = *dit->second;
    p.sockets = d.sockets;
    if (!extrapolate || !d.has_net) continue;
    const auto bit = in_base.find(p.pid);
    if (bit == in_base.end() || bit->second->started != p.started || !bit->second->has_net) continue;
    const Process& b = *bit->second;
    if (d.net_in < b.net_in || d.net_out < b.net_out) continue;
    const double span = detail.at - base.at;
    const double ahead = s.at - base.at;
    p.has_net = true;
    p.net_in = static_cast<uint64_t>(std::llround(b.net_in + (d.net_in - b.net_in) / span * ahead));
    p.net_out = static_cast<uint64_t>(std::llround(b.net_out + (d.net_out - b.net_out) / span * ahead));
  }
}

}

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
  auto take_full = [&] {
    const bool full = until_full_ == 0;
    if (full) until_full_ = 3;
    else --until_full_;
    return full;
  };
  std::unique_lock lock(mu_);
  while (!stop_.load()) {
   try {
    cv_.wait(lock, [&] { return stop_.load() || !paused_; });
    if (stop_.load()) break;
    if (generation != generation_) {
      generation = generation_;
      monitor_.resume();
      until_full_ = 0;
      have_detail_ = false;
      detail_ = Snapshot{};
      detail_base_ = Snapshot{};
      next = Clock::now();
    }
    lock.unlock();
    Snapshot snapshot;
    const bool full = take_full();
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
        until_full_ = 3;
        axtui::wake();
        lock.unlock();
      }
#endif
    } else {
#ifdef __APPLE__
    snapshot = sample_base(network_, &stop_);
    // Read temperatures in parallel with the network phase of this same sample.
    std::future<Temperatures> sensors;
    if (full) sensors = std::async(std::launch::async, read_temperatures, &stop_);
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
      until_full_ = 3;
      axtui::wake();
      lock.unlock();
    }
#endif
#ifdef __APPLE__
    if (full) {
      if (network_) sample_network(snapshot, &stop_);
      snapshot.temperatures = sensors.get();
    }
#else
    snapshot = sample(network_, &stop_, full);
#endif
    }
    lock.lock();
    if (stop_.load() || generation != generation_) continue;
    lock.unlock();
    if (full) {
      detail_base_ = have_detail_ ? detail_ : Snapshot{};
      detail_ = snapshot;
      have_detail_ = true;
    } else if (have_detail_) {
      merge_detail(snapshot, detail_, detail_base_);
    }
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
