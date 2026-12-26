#include "model.hpp"

#include <algorithm>
#include <unordered_map>
#include <limits>
#include <utility>

namespace terminal_activity {
namespace {

// Counter rewinds, such as after PID reuse, contribute no movement.
double moved(uint64_t now, uint64_t before) { return now >= before ? static_cast<double>(now - before) : 0; }

template <class T>
void push(std::deque<T>& q, T v) {
  q.push_back(v);
  if (q.size() > kHistory) q.pop_front();
}

template <class T>
std::vector<float> as_vector(const std::deque<T>& q) {
  return std::vector<float>(q.begin(), q.end());
}

std::shared_ptr<const std::vector<Connection>> empty_connections() {
  static const auto empty = std::make_shared<const std::vector<Connection>>();
  return empty;
}

}

double Rates::span(size_t count) const {
  if (!count || history.empty()) return 0;
  return at - history[history.size() - std::min(count, history.size())]->from;
}

ProcessHistory Rates::process_history(ProcessId id) const {
  ProcessHistory result;
  result.cpu.reserve(history.size());
  result.memory.reserve(history.size());
  result.disk.reserve(history.size());
  result.network.reserve(history.size());
  for (const auto& frame : history) {
    const auto& points = frame->points;
    const auto it = std::lower_bound(points.begin(), points.end(), id.pid,
        [](const ProcessPoint& point, int pid) { return point.id.pid < pid; });
    if (it == points.end() || it->id != id) {
      result.cpu.clear();
      result.memory.clear();
      result.disk.clear();
      result.network.clear();
      continue;
    }
    result.cpu.push_back(it->cpu);
    result.memory.push_back(it->memory);
    result.disk.push_back(it->disk);
    result.network.push_back(it->network);
  }
  return result;
}

void Monitor::resume() {
  auto events = std::move(events_);
  *this = Monitor{};
  events_ = std::move(events);
}

void Monitor::apply_slow(SlowUpdate u) {
  if (u.has_temperatures) {
    slow_temperatures_ = true;
    slow_temperatures_at_ = u.temperatures_at;
    slow_values_ = u.temperatures;
    slow_temperature_error_.clear();
  }
  if (u.has_connections) {
    slow_connections_ = true;
    slow_connections_at_ = u.connections_at;
    slow_connections_values_ = std::make_shared<const std::vector<Connection>>(std::move(u.connections));
    slow_sockets_.clear();
    slow_sockets_.reserve(u.sockets.size());
    for (const ProcessSocketCount& s : u.sockets) slow_sockets_.emplace(s.id, s.sockets);
    slow_connection_error_.clear();
  }
  if (u.has_process_net) {
    slow_network_ = true;
    slow_network_at_ = u.process_net_at;
    slow_net_.clear();
    slow_net_.reserve(u.network.size());
    for (const SlowProcessNet& n : u.network) slow_net_.emplace(n.id, std::pair{n.net_in, n.net_out});
    slow_network_error_.clear();
  }
  if (!u.error.empty()) {
    if (u.error_domain == "connections") slow_connection_error_ = std::move(u.error);
    else if (u.error_domain == "process_network") slow_network_error_ = std::move(u.error);
    else slow_temperature_error_ = std::move(u.error);
  }
  slow_error_.clear();
  if (!slow_temperature_error_.empty()) slow_error_ = slow_temperature_error_;
  else if (!slow_connection_error_.empty()) slow_error_ = slow_connection_error_;
  else if (!slow_network_error_.empty()) slow_error_ = slow_network_error_;
}

Rates Monitor::update(Snapshot s) {
  Rates r;
  r.at = s.at;
  r.load1 = s.load1;
  r.cpu_model = std::move(s.cpu_model);
  r.temperatures = s.temperatures;
  if (r.temperatures.cpu_c || r.temperatures.gpu_c) r.temperatures_at = s.at;
  r.logical_cpus = s.logical_cpus;
  r.uptime_s = s.uptime_s;
  r.boot_time = s.boot_time;
  r.memory = s.memory;
  r.network_enabled = s.network_enabled;

  const bool first = !primed_;
  const double dt = first ? 0 : s.at - prev_.at;
  r.interval = dt > 0 ? dt : 0;
  r.cores.assign(s.cores.size(), 0.0);

  if (dt > 0) {
    double busy_all = 0, total_all = 0;
    if (prev_.cores.size() == s.cores.size()) {
      for (size_t i = 0; i < s.cores.size(); ++i) {
        const Core& a = prev_.cores[i];
        const Core& b = s.cores[i];
        // Core counters are monotonic 32-bit (platform) values; unsigned
        // subtraction is the intended wrap-around delta.
        const uint32_t idle_delta = b.idle - a.idle;
        const double busy = static_cast<uint32_t>(b.user - a.user) + static_cast<uint32_t>(b.system - a.system) +
                            static_cast<uint32_t>(b.nice - a.nice);
        const double total = busy + idle_delta;
        r.cores[i] = total > 0 ? busy / total : 0;
        busy_all += busy;
        total_all += total;
      }
    }
    r.cpu = total_all > 0 ? busy_all / total_all : 0;

    const Memory& m = s.memory;
    const Memory& pm = prev_.memory;
    r.pageins = moved(m.pageins, pm.pageins) / dt;
    r.pageouts = moved(m.pageouts, pm.pageouts) / dt;
    r.faults = moved(m.faults, pm.faults) / dt;

    auto& before = before_interfaces_;
    before.clear();
    before.reserve(prev_.interfaces.size());
    for (const Interface& i : prev_.interfaces) before.emplace(i.name, &i);
    for (const Interface& i : s.interfaces) {
      if (!i.up || i.loopback) continue;
      InterfaceRate ir;
      ir.name = i.name;
      if (auto it = before.find(i.name); it != before.end()) {
        ir.in = moved(i.in_bytes, it->second->in_bytes) / dt;
        ir.out = moved(i.out_bytes, it->second->out_bytes) / dt;
      }
      r.rx += ir.in;
      r.tx += ir.out;
      if (ir.in > 0 || ir.out > 0) r.interfaces.push_back(std::move(ir));
    }
    std::sort(r.interfaces.begin(), r.interfaces.end(),
              [](const InterfaceRate& a, const InterfaceRate& b) { return a.in + a.out > b.in + b.out; });
  }

  // Only a matching process identity in the previous snapshot can yield a rate.
  auto& before = before_processes_;
  before.clear();
  if (dt > 0) {
    before.reserve(prev_.processes.size());
    for (const Process& p : prev_.processes) before.emplace(p.pid, &p);
  }
  double paired_cycles = 0;
  r.processes.reserve(s.processes.size());
  for (Process& p : s.processes) {
    ProcessRate pr;
    pr.started = p.started;
    pr.pid = p.pid;
    pr.ppid = p.ppid;
    pr.name = std::move(p.name);
    pr.has_memory = p.has_memory;
    pr.resident = p.resident;
    pr.footprint = p.footprint;
    pr.sockets = p.sockets;
    if (dt > 0) {
      if (auto it = before.find(p.pid); it != before.end() && p.started == it->second->started) {
        const Process& q = *it->second;
        pr.has_cpu = p.has_cpu && q.has_cpu && p.cpu_ns >= q.cpu_ns;
        if (pr.has_cpu) pr.cpu = moved(p.cpu_ns, q.cpu_ns) / (dt * 1e9) * 100;
        pr.has_cycles = p.cycles && q.cycles && *p.cycles >= *q.cycles;
        if (pr.has_cycles) pr.cycles = moved(*p.cycles, *q.cycles) / dt;
        pr.has_ipc = pr.cycles > 0 && p.instructions && q.instructions && *p.instructions >= *q.instructions;
        if (pr.has_ipc) {
          pr.instructions = moved(*p.instructions, *q.instructions) / dt;
          pr.ipc = pr.instructions / pr.cycles;
          paired_cycles += pr.cycles;
        }
        r.has_cycles |= pr.has_cycles;
        r.has_ipc |= pr.has_ipc;
        pr.has_disk = p.has_disk && q.has_disk &&
                      p.disk_read >= q.disk_read && p.disk_written >= q.disk_written;
        r.has_process_disk |= pr.has_disk;
        if (pr.has_disk) pr.disk_read = moved(p.disk_read, q.disk_read) / dt;
        if (pr.has_disk) pr.disk_write = moved(p.disk_written, q.disk_written) / dt;
        pr.has_net = p.has_net && q.has_net && p.net_in >= q.net_in && p.net_out >= q.net_out;
        r.has_process_net |= pr.has_net;
        if (pr.has_net) {
          pr.net_in = moved(p.net_in, q.net_in) / dt;
          pr.net_out = moved(p.net_out, q.net_out) / dt;
        }
        r.cycles += pr.cycles;
        r.instructions += pr.instructions;
        r.disk_read += pr.disk_read;
        r.disk_write += pr.disk_write;
      }
    }
    r.processes.push_back(std::move(pr));
  }
  r.has_disk = r.has_process_disk;
  if (dt > 0 && s.has_disk_totals && prev_.has_disk_totals) {
    r.has_disk = true;
    r.disk_read = moved(s.disk_read, prev_.disk_read) / dt;
    r.disk_write = moved(s.disk_write, prev_.disk_write) / dt;
  }
  r.ipc = paired_cycles > 0 ? r.instructions / paired_cycles : 0;

  if (slow_connections_) {
    r.connections = slow_connections_values_ ? slow_connections_values_ : empty_connections();
    r.connections_at = slow_connections_at_;
  } else {
    if (!s.connections.empty())
      r.connections = std::make_shared<const std::vector<Connection>>(std::move(s.connections));
    else
      r.connections = empty_connections();
    r.connections_at = r.connections->empty() ? 0 : s.at;
  }
  for (const Connection& c : *r.connections) {
    if (c.state == "ESTABLISHED") ++r.established;
    else if (c.state == "LISTEN") ++r.listening;
  }
  if (slow_temperatures_) {
    r.temperatures = slow_values_;
    r.temperatures_at = slow_temperatures_at_;
  }
  r.slow_error = slow_error_;
  for (ProcessRate& p : r.processes) {
    if (slow_connections_) {
      p.sockets = 0;
      if (auto it = slow_sockets_.find(p.id()); it != slow_sockets_.end()) p.sockets = it->second;
    }
    if (slow_network_) {
      if (auto it = slow_net_.find(p.id()); it != slow_net_.end()) {
        p.has_net = true;
        p.net_in = it->second.first;
        p.net_out = it->second.second;
      }
    }
  }
  r.has_process_net = std::any_of(r.processes.begin(), r.processes.end(),
                                  [](const ProcessRate& p) { return p.has_net; });
  r.process_net_at = slow_network_ ? slow_network_at_ : r.has_process_net ? s.at : 0;

  if (dt > 0) {
    if (cores_.size() != r.cores.size()) cores_.resize(r.cores.size());
    for (size_t i = 0; i < r.cores.size(); ++i) push(cores_[i], static_cast<float>(r.cores[i]));
    // Share immutable samples across UI frames. Only the inspected process needs chart vectors.
    auto frame = std::make_shared<HistoryFrame>();
    frame->from = prev_.at;
    frame->points.reserve(r.processes.size());
    constexpr float missing = std::numeric_limits<float>::quiet_NaN();
    const ProcessRate* top = nullptr;
    for (const auto& p : r.processes) {
      if (p.has_cpu && (!top || p.cpu > top->cpu)) top = &p;
      frame->points.push_back({
          p.id(), p.has_cpu ? static_cast<float>(p.cpu) : missing,
          p.has_memory ? static_cast<float>(p.footprint) : missing,
          p.has_disk ? static_cast<float>(p.disk_total()) : missing,
          p.has_net ? static_cast<float>(p.net_in + p.net_out) : missing});
    }
    auto by_pid = [](const ProcessPoint& a, const ProcessPoint& b) { return a.id.pid < b.id.pid; };
    if (!std::is_sorted(frame->points.begin(), frame->points.end(), by_pid))
      std::sort(frame->points.begin(), frame->points.end(), by_pid);
    history_.push_back(std::move(frame));
    if (history_.size() > kHistory) history_.pop_front();
    // Record threshold crossings rather than repeating the same alert every sample.
    const bool cpu_spike = r.cpu >= 0.8 && (!cpu_.size() || cpu_.back() < 0.8f);
    const bool net_spike = r.rx + r.tx >= 10e6 && (rx_.empty() || rx_.back() + tx_.back() < 10e6f);
    const bool swap_jump = s.memory.swap_used > prev_.memory.swap_used + 64 * 1024 * 1024ULL;
    auto event = [&](std::string message, ProcessId id) {
      events_.push_back({s.at, std::move(message), id});
      if (events_.size() > 50) events_.pop_front();
    };
    if (cpu_spike) event("CPU above 80%" + (top ? ": " + top->name : ""), top ? top->id() : ProcessId{});
    if (net_spike) event("Network above 10 MB/s", {});
    if (swap_jump) event("Swap grew by " + std::to_string((s.memory.swap_used - prev_.memory.swap_used) / (1024 * 1024)) + " MB", {});
    push(cpu_, static_cast<float>(r.cpu));
    push(rx_, static_cast<float>(r.rx));
    push(tx_, static_cast<float>(r.tx));
    if (r.has_cycles || !cycles_.empty()) push(cycles_, r.has_cycles ? static_cast<float>(r.cycles) : missing);
    if (r.has_ipc || !ipc_.empty()) push(ipc_, r.has_ipc ? static_cast<float>(r.ipc) : missing);
    push(pagein_, static_cast<float>(r.pageins));
  }
  r.core_hist.reserve(cores_.size());
  for (const auto& core : cores_) r.core_hist.push_back(as_vector(core));
  r.history = history_;
  r.events.assign(events_.begin(), events_.end());
  r.cpu_hist = as_vector(cpu_);
  r.rx_hist = as_vector(rx_);
  r.tx_hist = as_vector(tx_);
  r.cycles_hist = as_vector(cycles_);
  r.ipc_hist = as_vector(ipc_);
  r.pagein_hist = as_vector(pagein_);

  prev_ = std::move(s);
  primed_ = true;
  return r;
}

}
