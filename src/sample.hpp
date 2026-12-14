// What the system is doing, read from the kernel and from nettop. Nothing here needs root.
//
// Almost everything is a running total since boot (or since a process started). Only memory
// in use and the list of connections are snapshots. model.hpp turns two readings into rates.
#pragma once
#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include "temperature.hpp"

namespace terminal_activity {

struct Core {
  // Ticks since boot. They're 32-bit, so take differences as uint32_t.
  uint32_t user = 0, system = 0, idle = 0, nice = 0;
};

struct Memory {
  uint64_t total = 0;                        // bytes of RAM
  uint64_t used = 0;                         // app + wired + compressed, as Activity Monitor counts it
  uint64_t app = 0, wired = 0, compressed = 0, cached = 0, free = 0;  // bytes
  uint64_t swap_used = 0, swap_total = 0;    // bytes
  uint64_t pageins = 0, pageouts = 0, faults = 0;  // running totals, in pages
};

struct Interface {
  std::string name;
  bool up = false, loopback = false;
  uint64_t in_bytes = 0, out_bytes = 0;  // running totals
};

struct ProcessId {
  int pid = 0;
  uint64_t started = 0;
  bool operator==(const ProcessId&) const = default;
};

// Empty on success. Refuse unknown or changed start times.
std::string terminate_process(ProcessId target);

struct Process {
  int pid = 0, ppid = 0;
  uint64_t started = 0;
  std::string name;
  bool has_cpu = false, has_memory = false;
  uint64_t cpu_ns = 0;                       // running total of user + system time
  std::optional<uint64_t> cycles, instructions;     // running totals, from the CPU's counters
  uint64_t resident = 0, footprint = 0;      // bytes now
  uint64_t disk_read = 0, disk_written = 0;  // running totals
  bool has_net = false;                      // nettop reported it
  uint64_t net_in = 0, net_out = 0;          // running totals, from nettop
  bool has_disk = false;
  int sockets = 0;                           // TCP and UDP sockets it has open
};

struct Connection {
  int pid = 0;
  std::string process;
  std::string protocol;       // "tcp4", "tcp6", "udp4" or "udp6"
  std::string local, remote;  // "address:port". Remote is empty when there is no peer
  std::string state;          // TCP state such as "ESTABLISHED" or "LISTEN"; empty for UDP
};

struct Snapshot {
  bool has_disk_totals = false;
  uint64_t disk_read = 0, disk_write = 0;
  double at = 0;  // seconds, from a steady clock
  std::string cpu_model;
  int logical_cpus = 0;
  std::vector<Core> cores;
  Temperatures temperatures;
  Memory memory;
  std::vector<Interface> interfaces;
  std::vector<Process> processes;
  std::vector<Connection> connections;
  double load1 = 0;
  uint64_t uptime_s = 0;
  uint64_t boot_time = 0;  // seconds since 1970, when the system booted
  bool network_enabled = true;
};

#ifdef __APPLE__
// Live sampling publishes the base snapshot before waiting for network details.
Snapshot sample_base(bool network, const std::atomic<bool>* stop);
void sample_network(Snapshot& s, const std::atomic<bool>* stop);
#endif

// With `network` false it skips connections and per-process traffic.
Snapshot sample(bool network = true, const std::atomic<bool>* stop = nullptr);

}  // namespace terminal_activity
