#include "live.hpp"

#include <algorithm>
#include <chrono>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <unordered_map>

#include "axtui/loop.hpp"
#include "profile.hpp"
#include "sample.hpp"

namespace terminal_activity {

SlowCadence slow_cadence(double interval_seconds) {
  return {std::clamp(4.0 * interval_seconds, 2.0, 60.0), std::clamp(8.0 * interval_seconds, 4.0, 120.0)};
}

namespace {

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
    else Profiler::instance().record_slow(domain, seconds);
  }
};

}

Live::Live(double interval_seconds, bool network, std::function<Snapshot(bool)> sampler, SlowSource slow)
    : interval_(interval_seconds), network_(network), sampler_(std::move(sampler)), slow_(std::move(slow)),
      latest_(std::make_shared<const Rates>()) {
  if (!(interval_seconds > 0.05)) throw std::invalid_argument("Live interval must be positive");
  if (!sampler_) {
    if (!slow_.temperatures) slow_.temperatures = [](const std::atomic<bool>* stop) { return sample_temperatures(stop); };
    if (network_) {
      if (!slow_.connections) slow_.connections = [](const std::atomic<bool>* stop) { return sample_connections(stop); };
#ifdef __APPLE__
      if (!slow_.process_network) slow_.process_network = [](const std::atomic<bool>* stop) { return sample_process_network(stop); };
#endif
    }
  }
  if (slow_.temperatures || (network_ && (slow_.connections || slow_.process_network)))
    slow_thread_ = std::thread([this] { run_slow(); });
  thread_ = std::thread([this] { run(); });
}

Live::~Live() {
  stop_ = true;
  slow_cancel_ = true;
  cv_.notify_all();
  slow_cv_.notify_all();
  if (thread_.joinable()) thread_.join();
  if (slow_thread_.joinable()) slow_thread_.join();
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
    slow_cancel_ = paused;
    std::lock_guard slow_lock(slow_mu_);
    slow_paused_ = paused;
    slow_generation_ = generation_;
    slow_ready_ = false;
    slow_pending_ = SlowUpdate{};
    slow_pending_any_ = false;
  }
  cv_.notify_all();
  slow_cv_.notify_all();
}

void Live::deposit_slow(SlowUpdate update, uint64_t generation) {
  std::lock_guard lock(slow_mu_);
  if (stop_.load() || slow_paused_ || !slow_ready_ || slow_generation_ != generation) return;
  auto clear_error = [&](std::string_view domain) {
    if (slow_pending_.error_domain == domain) {
      slow_pending_.error.clear();
      slow_pending_.error_domain.clear();
    }
  };
  if (update.has_temperatures) {
    slow_pending_.has_temperatures = true;
    slow_pending_.temperatures_at = update.temperatures_at;
    slow_pending_.temperatures = update.temperatures;
    clear_error("temperatures");
  }
  if (update.has_connections) {
    slow_pending_.has_connections = true;
    slow_pending_.connections_at = update.connections_at;
    slow_pending_.connections = std::move(update.connections);
    slow_pending_.sockets = std::move(update.sockets);
    clear_error("connections");
  }
  if (update.has_process_net) {
    slow_pending_.has_process_net = true;
    slow_pending_.process_net_at = update.process_net_at;
    slow_pending_.network = std::move(update.network);
    clear_error("process_network");
  }
  if (!update.error.empty()) {
    slow_pending_.error = std::move(update.error);
    slow_pending_.error_domain = std::move(update.error_domain);
  }
  slow_pending_any_ = true;
}

void Live::run_slow() {
  using Clock = std::chrono::steady_clock;
  const auto now = [] {
    return std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
  };
  const SlowCadence cadence = slow_cadence(interval_);
  const double temperature_period = cadence.temperatures;
  const double network_period = cadence.temperatures;
  const double connection_period = cadence.connections;
  double next_temperature = 0, next_network = 0, next_connections = 0;
  uint64_t generation = 0;
  std::optional<ProcessNetSample> previous_network;
  for (;;) {
    bool do_temperature = false, do_network = false, do_connections = false;
    uint64_t job_generation = 0;
    {
      std::unique_lock lock(slow_mu_);
      for (;;) {
        if (stop_.load()) return;
        if (slow_paused_) {
          slow_cv_.wait(lock, [&] { return stop_.load() || !slow_paused_; });
          continue;
        }
        if (!slow_ready_) {
          slow_cv_.wait(lock, [&] { return stop_.load() || slow_paused_ || slow_ready_; });
          continue;
        }
        if (generation != slow_generation_) {
          generation = slow_generation_;
          next_temperature = next_network = next_connections = 0;
          previous_network.reset();
        }
        const double t = now();
        do_temperature = slow_.temperatures && t >= next_temperature;
        do_connections = network_ && slow_.connections && t >= next_connections;
        do_network = network_ && slow_.process_network && t >= next_network;
        if (do_temperature || do_connections || do_network) {
          job_generation = generation;
          break;
        }
        double wait = 1e9;
        if (slow_.temperatures) wait = std::min(wait, next_temperature - t);
        if (network_ && slow_.connections) wait = std::min(wait, next_connections - t);
        if (network_ && slow_.process_network) wait = std::min(wait, next_network - t);
        const uint64_t current = generation;
        slow_cv_.wait_for(lock, std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(std::max(0.0, wait))),
                          [&] { return stop_.load() || slow_paused_ || !slow_ready_ || slow_generation_ != current; });
      }
    }
    try {
      if (do_temperature) {
        TimedSample timer("temperatures");
        const Temperatures value = slow_.temperatures(&slow_cancel_);
        next_temperature = now() + temperature_period;
        SlowUpdate update;
        update.has_temperatures = true;
        update.temperatures_at = now();
        update.temperatures = value;
        deposit_slow(std::move(update), job_generation);
      } else if (do_connections) {
        TimedSample timer("connections");
        ConnectionSample sample = slow_.connections(&slow_cancel_);
        const double end = now();
        next_connections = end + connection_period;
        SlowUpdate update;
        update.has_connections = true;
        update.connections_at = sample.at > 0 ? sample.at : end;
        update.connections = std::move(sample.connections);
        update.sockets = std::move(sample.sockets);
        deposit_slow(std::move(update), job_generation);
      } else {
        TimedSample timer("process_network");
        ProcessNetSample sample = slow_.process_network(&slow_cancel_);
        const double end = now();
        next_network = end + network_period;
        if (sample.supported) {
          SlowUpdate update;
          update.has_process_net = true;
          update.process_net_at = sample.at > 0 ? sample.at : end;
          if (previous_network && sample.at > 0 && previous_network->at > 0 && sample.at > previous_network->at) {
            const double dt = sample.at - previous_network->at;
            std::unordered_map<ProcessId, const ProcessNetCounter*, ProcessIdHash> before;
            before.reserve(previous_network->counters.size());
            for (const ProcessNetCounter& c : previous_network->counters) before.emplace(c.id, &c);
            for (const ProcessNetCounter& c : sample.counters) {
              const auto it = before.find(c.id);
              if (it == before.end() || c.in < it->second->in || c.out < it->second->out) continue;
              update.network.push_back({c.id, static_cast<double>(c.in - it->second->in) / dt,
                                        static_cast<double>(c.out - it->second->out) / dt});
            }
          }
          previous_network = std::move(sample);
          deposit_slow(std::move(update), job_generation);
        } else {
          previous_network.reset();
        }
      }
    } catch (const std::exception& error) {
      const double end = now();
      if (do_temperature) next_temperature = end + temperature_period;
      else if (do_connections) next_connections = end + connection_period;
      else next_network = end + network_period;
      SlowUpdate update;
      update.error = error.what();
      update.error_domain = do_temperature ? "temperatures" : do_connections ? "connections" : "process_network";
      deposit_slow(std::move(update), job_generation);
    } catch (...) {
      const double end = now();
      if (do_temperature) next_temperature = end + temperature_period;
      else if (do_connections) next_connections = end + connection_period;
      else next_network = end + network_period;
      SlowUpdate update;
      update.error = "slow sampling failed";
      update.error_domain = do_temperature ? "temperatures" : do_connections ? "connections" : "process_network";
      deposit_slow(std::move(update), job_generation);
    }
  }
}

void Live::run() try {
  using Clock = std::chrono::steady_clock;
  const auto interval = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(interval_));
  auto next = Clock::now();
  uint64_t generation = 0;
  std::unique_lock lock(mu_);
  while (!stop_.load()) {
    try {
      cv_.wait(lock, [&] { return stop_.load() || !paused_; });
      if (stop_.load()) break;
      if (generation != generation_) {
        generation = generation_;
        monitor_.resume();
        {
          std::lock_guard slow_lock(slow_mu_);
          slow_pending_ = SlowUpdate{};
          slow_pending_any_ = false;
          slow_ready_ = false;
        }
        next = Clock::now();
      }
      lock.unlock();
      Snapshot snapshot;
      {
        TimedSample timer({});
        snapshot = sampler_ ? sampler_(network_) : sample_fast(network_, &stop_);
      }
      std::optional<SlowUpdate> slow_update;
      {
        std::lock_guard slow_lock(slow_mu_);
        if (slow_pending_any_) {
          slow_update.emplace(std::move(slow_pending_));
          slow_pending_ = SlowUpdate{};
          slow_pending_any_ = false;
        }
      }
      if (slow_update) monitor_.apply_slow(std::move(*slow_update));
      auto rates = std::make_shared<const Rates>(monitor_.update(std::move(snapshot)));
      {
        std::lock_guard slow_lock(slow_mu_);
        if (!slow_ready_) {
          slow_ready_ = true;
          slow_cv_.notify_all();
        }
      }
      lock.lock();
      if (stop_.load() || generation != generation_) continue;
      latest_ = std::move(rates);
      published_ = true;
      failure_ = nullptr;
      axtui::wake();
      const auto now = Clock::now();
      next += interval * (1 + (now - next) / interval);
      cv_.wait_until(lock, next, [&] { return stop_.load() || generation != generation_; });
    } catch (...) {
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
  {
    std::lock_guard<std::mutex> lock(mu_);
    failure_ = std::current_exception();
  }
  axtui::wake();
}

}
