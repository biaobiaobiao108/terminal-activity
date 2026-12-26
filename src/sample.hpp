// A system snapshot from platform APIs; sampling does not require root. Most counters are
// running totals, while memory use and connections are point-in-time snapshots.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>
#include "temperature.hpp"

namespace terminal_activity {

struct Core {
  // Platform-specific counters; model.cpp takes unsigned 32-bit deltas.
  uint32_t user = 0, system = 0, idle = 0, nice = 0;
};

struct Memory {
  uint64_t total = 0;                        // bytes of RAM
  uint64_t used = 0;                         // memory in use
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

// Empty on success. Refuses unknown or (on Windows/Linux, atomically) changed start
// times; macOS re-checks right before kill() and keeps a small unavoidable race.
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
  bool has_net = false;                      // per-process network counter available
  uint64_t net_in = 0, net_out = 0;          // running totals
  bool has_disk = false;
  int sockets = 0;                           // TCP and UDP sockets it has open
};

struct ProcessIdHash {
  size_t operator()(const ProcessId& id) const noexcept {
    return std::hash<uint64_t>{}(id.started ^ (static_cast<uint64_t>(static_cast<uint32_t>(id.pid)) << 32));
  }
};

struct ProcessSocketCount {
  ProcessId id;
  int sockets = 0;
};

struct ProcessNetCounter {
  ProcessId id;
  uint64_t in = 0, out = 0;
};

struct ProcessNetSample {
  bool supported = false;
  double at = 0;
  std::vector<ProcessNetCounter> counters;
};

struct Connection {
  ProcessId owner;
  std::string process;
  std::string protocol;       // "tcp4", "tcp6", "udp4" or "udp6"
  std::string local, remote;  // "address:port". Remote is empty when there is no peer
  std::string state;          // TCP state such as "ESTABLISHED" or "LISTEN"; empty for UDP
};

struct ConnectionSample {
  double at = 0;
  std::vector<Connection> connections;
  std::vector<ProcessSocketCount> sockets;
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

// Cumulative work counters used by tests and the optional profiler. They
// describe platform calls, not wall time, so regressions stay measurable
// without asserting timings on shared CI hosts.
struct SamplingMetrics {
  std::atomic<uint64_t> fast_calls{0};
  std::atomic<uint64_t> temperature_polls{0};
  std::atomic<uint64_t> connection_polls{0};
  std::atomic<uint64_t> process_network_polls{0};
  std::atomic<uint64_t> process_batches{0};
  std::atomic<uint64_t> process_metadata_reads{0};
  std::atomic<uint64_t> process_metadata_cache_hits{0};
  std::atomic<uint64_t> nettop_starts{0};
  std::atomic<uint64_t> proc_fd_entries{0};
  std::atomic<uint64_t> proc_net_reads{0};
  std::atomic<uint64_t> perf_opens{0};
  std::atomic<uint64_t> windows_process_opens{0};
  std::atomic<uint64_t> windows_interface_queries{0};
  std::atomic<uint64_t> windows_interface_updates{0};
  std::atomic<uint64_t> windows_connection_queries{0};
};

inline SamplingMetrics& sampling_metrics() {
  static SamplingMetrics metrics;
  return metrics;
}

inline void reset_sampling_metrics() {
  SamplingMetrics& m = sampling_metrics();
  m.fast_calls = 0;
  m.temperature_polls = 0;
  m.connection_polls = 0;
  m.process_network_polls = 0;
  m.process_batches = 0;
  m.process_metadata_reads = 0;
  m.process_metadata_cache_hits = 0;
  m.nettop_starts = 0;
  m.proc_fd_entries = 0;
  m.proc_net_reads = 0;
  m.perf_opens = 0;
  m.windows_process_opens = 0;
  m.windows_interface_queries = 0;
  m.windows_interface_updates = 0;
  m.windows_connection_queries = 0;
}

// The fast sample covers CPU, memory, interfaces and process counters. Slow
// domains are sampled independently through the functions below.
Snapshot sample_fast(bool network = true, const std::atomic<bool>* stop = nullptr);
Temperatures sample_temperatures(const std::atomic<bool>* stop = nullptr);
ConnectionSample sample_connections(const std::atomic<bool>* stop = nullptr);
ProcessNetSample sample_process_network(const std::atomic<bool>* stop = nullptr);

// Synchronous full sample for --dump, --shot and tests. With `network` false
// it skips connections and per-process traffic; with `detail` false it also
// skips temperatures and those slow domains.
Snapshot sample(bool network = true, const std::atomic<bool>* stop = nullptr, bool detail = true);

}
