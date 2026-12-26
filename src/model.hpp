// Turns consecutive system snapshots into rates.
#pragma once
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "sample.hpp"

namespace terminal_activity {

constexpr size_t kHistory = 120;  // readings kept for each chart

struct ProcessRate {
  int pid = 0, ppid = 0;
  uint64_t started = 0;
  std::string name;
  bool has_cpu = false, has_cycles = false, has_ipc = false;
  bool has_memory = false, has_disk = false, has_net = false;
  double cpu = 0;                    // percent of one core, so one busy thread is 100
  double cycles = 0;                 // CPU cycles a second
  double instructions = 0;           // instructions a second
  double ipc = 0;                    // instructions per cycle over the interval; 0 when idle
  uint64_t resident = 0, footprint = 0;  // bytes now
  double disk_read = 0, disk_write = 0;  // bytes a second
  double net_in = 0, net_out = 0;    // bytes a second
  int sockets = 0;

  ProcessId id() const { return {pid, started}; }
  double disk_total() const { return disk_read + disk_write; }
};

struct InterfaceRate {
  std::string name;
  double in = 0, out = 0;  // bytes a second
};

struct ActivityEvent {
  double at = 0;
  std::string description;
  ProcessId process;
};

struct ProcessHistory {
  std::vector<float> cpu, memory, disk, network;
};

struct ProcessPoint {
  ProcessId id;
  float cpu, memory, disk, network;
};

struct HistoryFrame {
  double from;
  std::vector<ProcessPoint> points;
};

struct SlowProcessNet {
  ProcessId id;
  double net_in = 0, net_out = 0;  // bytes a second
};

// Results of the independent slow sampling domains. Only the domains with a
// flag set change the accumulated slow state.
struct SlowUpdate {
  bool has_temperatures = false;
  double temperatures_at = 0;
  Temperatures temperatures;
  bool has_connections = false;
  double connections_at = 0;
  std::vector<Connection> connections;
  std::vector<ProcessSocketCount> sockets;
  bool has_process_net = false;
  double process_net_at = 0;
  std::vector<SlowProcessNet> network;
  std::string error;
  std::string error_domain;
};

struct Rates {
  bool has_cycles = false, has_ipc = false, has_disk = false, has_process_disk = false;
  double at = 0;        // seconds, from a steady clock
  double interval = 0;  // seconds the rates cover. 0 for the first reading, which has no rates yet
  std::string sample_error;  // set by Live while the latest sample failed; rates are then the previous frame's
  std::string slow_error;    // set by Live while a slow domain failed; fast rates continue

  double cpu = 0;               // 0 to 1, all cores together
  Temperatures temperatures;
  double temperatures_at = 0;   // when the slow data was observed; 0 if never
  std::vector<double> cores;    // 0 to 1 each
  double load1 = 0;
  std::string cpu_model;
  int logical_cpus = 0;
  uint64_t uptime_s = 0;
  uint64_t boot_time = 0;  // seconds since 1970, when the system booted

  // Memory snapshot and per-second page/fault rates.
  Memory memory;
  double pageins = 0, pageouts = 0, faults = 0;  // a second

  // Network: all interfaces that are up, except loopback
  double rx = 0, tx = 0;                       // bytes a second
  std::vector<InterfaceRate> interfaces;       // busiest first
  bool has_process_net = false;
  bool network_enabled = true;

  // IPC uses only processes with both counters. Cycles include all readable processes.
  double cycles = 0, instructions = 0, ipc = 0;
  double disk_read = 0, disk_write = 0;
  std::vector<ProcessRate> processes;          // every process, in no particular order
  std::shared_ptr<const std::vector<Connection>> connections;  // shared until a slow result changes
  size_t established = 0, listening = 0;
  double connections_at = 0, process_net_at = 0;

  // History, oldest first: CPU fraction, network bytes/s, cycles/s, IPC and page-ins/s.
  std::vector<float> cpu_hist, rx_hist, tx_hist, cycles_hist, ipc_hist, pagein_hist;
  std::vector<std::vector<float>> core_hist;
  std::deque<std::shared_ptr<const HistoryFrame>> history;
  ProcessHistory process_history(ProcessId id) const;
  double span(size_t count) const;
  std::vector<ActivityEvent> events;
};

class Monitor {
 public:
  // Takes the next reading and returns the rates since the one before it.
  Rates update(Snapshot s);
  void apply_slow(SlowUpdate update);
  void set_slow_error(std::string error) { slow_error_ = std::move(error); }
  void resume();

 private:
  bool primed_ = false;
  Snapshot prev_;
  std::unordered_map<int, const Process*> before_processes_;
  std::unordered_map<std::string, const Interface*> before_interfaces_;
  std::deque<float> cpu_, rx_, tx_, cycles_, ipc_, pagein_;
  std::vector<std::deque<float>> cores_;
  std::deque<std::shared_ptr<const HistoryFrame>> history_;
  std::deque<ActivityEvent> events_;
  bool slow_temperatures_ = false, slow_connections_ = false, slow_network_ = false;
  double slow_temperatures_at_ = 0, slow_connections_at_ = 0, slow_network_at_ = 0;
  Temperatures slow_values_;
  std::shared_ptr<const std::vector<Connection>> slow_connections_values_;
  std::unordered_map<ProcessId, int, ProcessIdHash> slow_sockets_;
  std::unordered_map<ProcessId, std::pair<double, double>, ProcessIdHash> slow_net_;
  std::string slow_temperature_error_, slow_connection_error_, slow_network_error_;
  std::string slow_error_;
};

}
