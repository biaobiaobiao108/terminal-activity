#include "sample.hpp"

#include <unordered_map>
#include <utility>

#include "profile.hpp"

namespace terminal_activity {

Snapshot sample(bool network, const std::atomic<bool>* stop, bool detail) {
  Snapshot s;
  {
    TimedSample timer({});
    s = sample_fast(network, stop);
  }
  if (!detail) return s;
  {
    TimedSample timer("temperatures");
    s.temperatures = sample_temperatures(stop);
  }
  if (network) {
    ConnectionSample connections;
    {
      TimedSample timer("connections");
      connections = sample_connections(stop);
    }
    std::unordered_map<ProcessId, int, ProcessIdHash> sockets;
    sockets.reserve(connections.sockets.size());
    for (const ProcessSocketCount& count : connections.sockets) sockets.emplace(count.id, count.sockets);
    for (Process& p : s.processes) {
      if (const auto it = sockets.find(ProcessId{p.pid, p.started}); it != sockets.end()) p.sockets = it->second;
    }
    s.connections = std::move(connections.connections);
#ifdef __APPLE__
    ProcessNetSample net;
    {
      TimedSample timer("process_network");
      net = sample_process_network(stop);
    }
    if (net.supported) {
      std::unordered_map<ProcessId, const ProcessNetCounter*, ProcessIdHash> counters;
      counters.reserve(net.counters.size());
      for (const ProcessNetCounter& counter : net.counters) counters.emplace(counter.id, &counter);
      for (Process& p : s.processes) {
        if (const auto it = counters.find(ProcessId{p.pid, p.started}); it != counters.end()) {
          p.has_net = true;
          p.net_in = it->second->in;
          p.net_out = it->second->out;
        }
      }
    }
#endif
  }
  return s;
}

}
