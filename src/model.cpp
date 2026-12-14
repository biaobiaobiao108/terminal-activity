#include "model.hpp"

#include <algorithm>
#include <unordered_map>
#include <limits>

namespace terminal_activity {
namespace {

// How much a counter moved. A counter that went backwards (a reused pid, say) counts as nothing.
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

}  // namespace

Rates Monitor::update(Snapshot s) {
  Rates r;
  r.at = s.at;
  r.load1 = s.load1;
  r.cpu_model = s.cpu_model;
  r.temperatures = s.temperatures;
  r.logical_cpus = s.logical_cpus;
  r.uptime_s = s.uptime_s;
  r.boot_time = s.boot_time;
  r.memory = s.memory;
  r.nettop = s.nettop;
  r.network_enabled = s.network_enabled;
  r.connections = s.connections;
  for (const Connection& c : s.connections) {
    if (c.state == "ESTABLISHED") ++r.established;
    else if (c.state == "LISTEN") ++r.listening;
  }

  const bool first = !primed_;
  const double dt = first ? 0 : s.at - prev_.at;
  r.interval = dt > 0 ? dt : 0;
  r.cores.assign(s.cores.size(), 0.0);

  if (dt > 0) {
    // CPU: how much of each core's time since the last reading was not idle
    double busy_all = 0, total_all = 0;
    if (prev_.cores.size() == s.cores.size()) {
      for (size_t i = 0; i < s.cores.size(); ++i) {
        const Core& a = prev_.cores[i];
        const Core& b = s.cores[i];
        const double busy = static_cast<uint32_t>(b.user - a.user) + static_cast<uint32_t>(b.system - a.system) +
                            static_cast<uint32_t>(b.nice - a.nice);
        const double total = busy + static_cast<uint32_t>(b.idle - a.idle);
        r.cores[i] = total > 0 ? busy / total : 0;
        busy_all += busy;
        total_all += total;
      }
    }
    r.cpu = total_all > 0 ? busy_all / total_all : 0;

    // Memory: page-ins and faults a second
    const Memory& m = s.memory;
    const Memory& pm = prev_.memory;
    r.pageins = moved(m.pageins, pm.pageins) / dt;
    r.pageouts = moved(m.pageouts, pm.pageouts) / dt;
    r.faults = moved(m.faults, pm.faults) / dt;

    // Network: every interface that is up, except loopback
    std::unordered_map<std::string, const Interface*> before;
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

  // Processes: deltas for the ones we saw last time, so a new one has no rate yet
  std::unordered_map<int, const Process*> before;
  if (dt > 0) {
    before.reserve(prev_.processes.size());
    for (const Process& p : prev_.processes) before.emplace(p.pid, &p);
  }
  r.processes.reserve(s.processes.size());
  for (const Process& p : s.processes) {
    ProcessRate pr;
    r.has_cycles |= p.cycles != 0;
    r.has_ipc |= p.instructions != 0;
    r.has_process_disk |= p.has_disk && p.counters;
    pr.pid = p.pid;
    pr.ppid = p.ppid;
    pr.name = p.name;
    pr.counters = p.counters;
    pr.resident = p.resident;
    pr.footprint = p.footprint;
    pr.sockets = p.sockets;
    pr.has_net = p.has_net;
    if (dt > 0) {
      if (auto it = before.find(p.pid); it != before.end()) {
        const Process& q = *it->second;
        if (p.started && q.started && p.started != q.started) { r.processes.push_back(std::move(pr)); continue; }
        const double dcycles = !q.cycles ? 0 : moved(p.cycles, q.cycles);
        const double dinstr = !q.instructions ? 0 : moved(p.instructions, q.instructions);
        if (p.counters && q.counters) pr.cpu = moved(p.cpu_ns, q.cpu_ns) / (dt * 1e9) * 100;
        pr.cycles = dcycles / dt;
        pr.instructions = dinstr / dt;
        pr.ipc = dcycles > 0 ? dinstr / dcycles : 0;
        pr.has_disk = p.has_disk && q.has_disk && p.counters && q.counters;
        if (pr.has_disk) pr.disk_read = moved(p.disk_read, q.disk_read) / dt;
        if (pr.has_disk) pr.disk_write = moved(p.disk_written, q.disk_written) / dt;
        if (p.has_net && q.has_net) {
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
  r.ipc = r.cycles > 0 ? r.instructions / r.cycles : 0;

  if (dt > 0) {
    if (cores_.size() != r.cores.size()) cores_.resize(r.cores.size());
    for (size_t i = 0; i < r.cores.size(); ++i) push(cores_[i], static_cast<float>(r.cores[i]));
    std::unordered_map<int, ProcessHistory> active;
    std::unordered_map<int, const Process*> current;
    for (const auto& p : s.processes) current.emplace(p.pid, &p);
    for (const auto& p : r.processes) {
      auto& h = processes_[p.pid];
      const auto old = before.find(p.pid);
      const auto cur = current.find(p.pid);
      if (old != before.end() && cur != current.end() && cur->second->started && old->second->started && cur->second->started != old->second->started) h = {};
      const float missing = std::numeric_limits<float>::quiet_NaN();
      const bool has_prior = old != before.end() && (!cur->second->started || !old->second->started || cur->second->started == old->second->started);
      push(h.cpu, p.counters && has_prior && old->second->counters ? static_cast<float>(p.cpu) : missing);
      push(h.memory, p.counters ? static_cast<float>(p.footprint) : missing);
      push(h.disk, p.has_disk ? static_cast<float>(p.disk_read + p.disk_write) : missing);
      push(h.network, p.has_net && has_prior && old->second->has_net ? static_cast<float>(p.net_in + p.net_out) : missing);
      active.emplace(p.pid, std::move(h));
    }
    processes_ = std::move(active);
    // Record threshold crossings rather than repeating the same alert every sample.
    const ProcessRate* top = nullptr;
    for (const auto& p : r.processes) if (!top || p.cpu > top->cpu) top = &p;
    const bool cpu_spike = r.cpu >= 0.8 && (!cpu_.size() || cpu_.back() < 0.8f);
    const bool net_spike = r.rx + r.tx >= 10e6 && (rx_.empty() || rx_.back() + tx_.back() < 10e6f);
    const bool swap_jump = s.memory.swap_used > prev_.memory.swap_used + 64 * 1024 * 1024ULL;
    auto event = [&](std::string message, int pid) {
      events_.push_back({s.at, std::move(message), pid});
      if (events_.size() > 50) events_.pop_front();
    };
    if (cpu_spike) event("CPU above 80%" + (top ? ": " + top->name : ""), top ? top->pid : 0);
    if (net_spike) event("Network above 10 MB/s", 0);
    if (swap_jump) event("Swap grew by " + std::to_string((s.memory.swap_used - prev_.memory.swap_used) / (1024 * 1024)) + " MB", 0);
    push(cpu_, static_cast<float>(r.cpu));
    push(rx_, static_cast<float>(r.rx));
    push(tx_, static_cast<float>(r.tx));
    if (r.has_cycles) push(cycles_, static_cast<float>(r.cycles));
    if (r.has_ipc) push(ipc_, static_cast<float>(r.ipc));
    push(pagein_, static_cast<float>(r.pageins));
  }
  for (const auto& core : cores_) r.core_hist.push_back(as_vector(core));
  r.process_history = processes_;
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

}  // namespace terminal_activity
