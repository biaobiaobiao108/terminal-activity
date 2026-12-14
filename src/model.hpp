// Turns two readings from sample() into rates: CPU busy, cycles a second, bytes a second.
#pragma once
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>
#include <unordered_map>

#include "sample.hpp"

namespace terminal_activity {

constexpr size_t kHistory = 120;  // readings kept for each chart

struct ProcessRate {
  bool has_disk = false;
  int pid = 0, ppid = 0;
  std::string name;
  bool counters = false;             // the kernel gave us counters for it
  double cpu = 0;                    // percent of one core, so one busy thread is 100
  double cycles = 0;                 // CPU cycles a second
  double instructions = 0;           // instructions a second
  double ipc = 0;                    // instructions per cycle over the interval; 0 when idle
  uint64_t resident = 0, footprint = 0;  // bytes now
  double disk_read = 0, disk_write = 0;  // bytes a second
  bool has_net = false;
  double net_in = 0, net_out = 0;    // bytes a second
  int sockets = 0;
};

struct InterfaceRate {
  std::string name;
  double in = 0, out = 0;  // bytes a second
};

struct ActivityEvent {
  double at = 0;
  std::string description;
  int pid = 0;
};

struct ProcessHistory {
  std::deque<float> cpu, memory, disk, network;
};

struct Rates {
  bool has_cycles = false, has_ipc = false, has_disk = false, has_process_disk = false;
  double at = 0;        // seconds, from a steady clock
  double interval = 0;  // seconds the rates cover. 0 for the first reading, which has no rates yet

  // CPU
  double cpu = 0;               // 0 to 1, all cores together
  Temperatures temperatures;
  std::vector<double> cores;    // 0 to 1 each
  double load1 = 0;
  std::string cpu_model;
  int logical_cpus = 0;
  uint64_t uptime_s = 0;
  uint64_t boot_time = 0;  // seconds since 1970, when the Mac booted

  // Memory: the latest reading, and how fast the kernel is reading pages back in
  Memory memory;
  double pageins = 0, pageouts = 0, faults = 0;  // a second

  // Network: all interfaces that are up, except loopback
  double rx = 0, tx = 0;                       // bytes a second
  std::vector<InterfaceRate> interfaces;       // busiest first
  bool nettop = false;
  bool network_enabled = true;

  // Processes and the CPU's counters, summed over every process
  double cycles = 0, instructions = 0, ipc = 0;
  double disk_read = 0, disk_write = 0;
  std::vector<ProcessRate> processes;          // every process, in no particular order
  std::vector<Connection> connections;
  size_t established = 0, listening = 0;

  // History, oldest first: CPU (0 to 1), bytes a second in and out, cycles a second, IPC,
  // and page-ins a second
  std::vector<float> cpu_hist, rx_hist, tx_hist, cycles_hist, ipc_hist, pagein_hist;
  std::vector<std::vector<float>> core_hist;
  std::unordered_map<int, ProcessHistory> process_history;
  std::vector<ActivityEvent> events;
};

class Monitor {
 public:
  // Takes the next reading and returns the rates since the one before it.
  Rates update(Snapshot s);

 private:
  bool primed_ = false;
  Snapshot prev_;
  std::deque<float> cpu_, rx_, tx_, cycles_, ipc_, pagein_;
  std::vector<std::deque<float>> cores_;
  std::unordered_map<int, ProcessHistory> processes_;
  std::deque<ActivityEvent> events_;
};

}  // namespace terminal_activity
