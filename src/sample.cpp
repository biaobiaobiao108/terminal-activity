#include "sample.hpp"

#include "format.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <libproc.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_var.h>
#include <netinet/in.h>
#include <sys/proc_info.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <string_view>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace terminal_activity {
namespace {

// Mach absolute-time units differ by CPU; ask the kernel instead of hard-coding a scale.
double mach_to_ns() {
  static const double scale = [] {
    mach_timebase_info_data_t tb{};
    mach_timebase_info(&tb);
    return tb.denom ? static_cast<double>(tb.numer) / tb.denom : 1.0;
  }();
  return scale;
}

double now_seconds() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

template <class T>
bool sysctl_value(const char* name, T& out) {
  size_t size = sizeof out;
  return sysctlbyname(name, &out, &size, nullptr, 0) == 0;
}

std::string sysctl_string(const char* name) {
  size_t size = 0;
  if (sysctlbyname(name, nullptr, &size, nullptr, 0) != 0 || size == 0) return {};
  std::string s(size, '\0');
  if (sysctlbyname(name, s.data(), &size, nullptr, 0) != 0) return {};
  s.resize(std::strlen(s.c_str()));
  return s;
}

// Keep one host send right for the lifetime of the sampler thread.
mach_port_t host_port() {
  struct Host {
    mach_port_t port = mach_host_self();
    ~Host() { mach_port_deallocate(mach_task_self(), port); }
  };
  static thread_local Host host;
  return host.port;
}

void read_cpu(Snapshot& s) {
  natural_t n = 0;
  processor_info_array_t info = nullptr;
  mach_msg_type_number_t count = 0;
  if (host_processor_info(host_port(), PROCESSOR_CPU_LOAD_INFO, &n, &info, &count) != KERN_SUCCESS) return;
  const auto* ticks = reinterpret_cast<processor_cpu_load_info_t>(info);
  s.cores.reserve(n);
  for (natural_t i = 0; i < n; ++i) {
    Core c;
    c.user = ticks[i].cpu_ticks[CPU_STATE_USER];
    c.system = ticks[i].cpu_ticks[CPU_STATE_SYSTEM];
    c.idle = ticks[i].cpu_ticks[CPU_STATE_IDLE];
    c.nice = ticks[i].cpu_ticks[CPU_STATE_NICE];
    s.cores.push_back(c);
  }
  vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(info), count * sizeof(integer_t));
}

void read_memory(Snapshot& s) {
  Memory& m = s.memory;
  static thread_local uint64_t physical = 0;
  if (!physical) sysctl_value("hw.memsize", physical);
  m.total = physical;
  static const uint64_t page = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
  vm_statistics64_data_t vm{};
  mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
  if (host_statistics64(host_port(), HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &count) == KERN_SUCCESS) {
    const uint64_t purgeable = vm.purgeable_count;
    const uint64_t internal = vm.internal_page_count;
    m.app = (internal > purgeable ? internal - purgeable : 0) * page;
    m.wired = static_cast<uint64_t>(vm.wire_count) * page;
    m.compressed = static_cast<uint64_t>(vm.compressor_page_count) * page;
    m.cached = (static_cast<uint64_t>(vm.external_page_count) + purgeable) * page;
    m.used = m.app + m.wired + m.compressed;
    m.free = m.total > m.used + m.cached ? m.total - m.used - m.cached : 0;
    m.pageins = vm.pageins;
    m.pageouts = vm.pageouts;
    m.faults = vm.faults;
  }
  xsw_usage swap{};
  if (sysctl_value("vm.swapusage", swap)) {
    m.swap_used = swap.xsu_used;
    m.swap_total = swap.xsu_total;
  }
}

void read_interfaces(Snapshot& s) {
  int mib[6] = {CTL_NET, PF_ROUTE, 0, 0, NET_RT_IFLIST2, 0};
  size_t len = 0;
  if (sysctl(mib, 6, nullptr, &len, nullptr, 0) != 0 || len == 0) return;
  static thread_local std::vector<char> buf;
  buf.resize(len);
  if (sysctl(mib, 6, buf.data(), &len, nullptr, 0) != 0) return;
  char* end = buf.data() + len;
  for (char* p = buf.data(); p + sizeof(if_msghdr) <= end;) {
    const auto* hdr = reinterpret_cast<const if_msghdr*>(p);
    const size_t available = static_cast<size_t>(end - p);
    if (hdr->ifm_msglen == 0 || hdr->ifm_msglen > available) break;
    if (hdr->ifm_type == RTM_IFINFO2) {
      if (hdr->ifm_msglen < sizeof(if_msghdr2) + offsetof(sockaddr_dl, sdl_data)) break;
      const auto* m = reinterpret_cast<const if_msghdr2*>(p);
      const auto* dl = reinterpret_cast<const sockaddr_dl*>(m + 1);
      // sockaddr_dl occupies sdl_len bytes in the message; sdl_data holds the name after the fixed header.
      if (dl->sdl_len < offsetof(sockaddr_dl, sdl_data) ||
          sizeof(if_msghdr2) + dl->sdl_len > hdr->ifm_msglen ||
          dl->sdl_nlen > dl->sdl_len - offsetof(sockaddr_dl, sdl_data)) break;
      Interface f;
      f.name = sanitize_name(std::string_view(dl->sdl_data, dl->sdl_nlen));
      f.up = (m->ifm_flags & IFF_UP) != 0;
      f.loopback = (m->ifm_flags & IFF_LOOPBACK) != 0;
      f.in_bytes = m->ifm_data.ifi_ibytes;
      f.out_bytes = m->ifm_data.ifi_obytes;
      s.interfaces.push_back(std::move(f));
    }
    p += hdr->ifm_msglen;
  }
}

void read_host(Snapshot& s) {
  static const auto model = sanitize_name(sysctl_string("machdep.cpu.brand_string"));
  s.cpu_model = model;
  static thread_local int cpus = -1;
  static thread_local uint64_t boot_at = 0;
  if (cpus < 0) sysctl_value("hw.logicalcpu", cpus);
  if (!boot_at) {
    timeval boot{};
    if (sysctl_value("kern.boottime", boot)) boot_at = static_cast<uint64_t>(boot.tv_sec);
  }
  if (cpus > 0) s.logical_cpus = cpus;
  s.boot_time = boot_at;
  if (boot_at) {
    const double up = std::difftime(std::time(nullptr), static_cast<time_t>(boot_at));
    s.uptime_s = up > 0 ? static_cast<uint64_t>(up) : 0;
  }
  s.load1 = -1;
  double load[1] = {-1};
  if (getloadavg(load, 1) == 1) s.load1 = load[0];
}

std::string raw_process_name(pid_t pid) {
  char path[PROC_PIDPATHINFO_MAXSIZE];
  if (proc_pidpath(pid, path, sizeof path) > 0) {
    const char* slash = std::strrchr(path, '/');
    return slash ? slash + 1 : path;
  }
  char name[256] = {};
  proc_name(pid, name, sizeof name);
  return name[0] ? std::string(name) : "pid " + std::to_string(pid);
}

std::string process_name(pid_t pid) { return sanitize_name(raw_process_name(pid)); }

struct ProcessEntry {
  pid_t pid = 0;
  int ppid = -1;
};

// KERN_PROC_ALL returns PIDs and parent IDs in one kernel call. Per-PID
// rusage still supplies the identity and counters, but metadata and names
// leave the periodic fast path.
bool process_table(std::vector<ProcessEntry>& out, const std::atomic<bool>* stop) {
  out.clear();
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0};
  size_t length = 0;
  if (sysctl(mib, 4, nullptr, &length, nullptr, 0) == 0 && length >= sizeof(kinfo_proc)) {
    static thread_local std::vector<char> buffer;
    const size_t rounded = length + sizeof(kinfo_proc) * 8;
    if (buffer.size() < rounded) buffer.resize(rounded);
    length = buffer.size();
    if (sysctl(mib, 4, buffer.data(), &length, nullptr, 0) == 0) {
      const size_t count = length / sizeof(kinfo_proc);
      out.reserve(count);
      for (size_t i = 0; i < count; ++i) {
        if (stop && stop->load()) break;
        const auto& row = reinterpret_cast<const kinfo_proc*>(buffer.data())[i];
        if (row.kp_proc.p_pid > 0)
          out.push_back({row.kp_proc.p_pid, static_cast<int>(row.kp_eproc.e_ppid)});
      }
      sampling_metrics().process_batches.fetch_add(1, std::memory_order_relaxed);
      if (!out.empty()) return true;
    }
  }
  int count = proc_listallpids(nullptr, 0);
  if (count <= 0) return false;
  static thread_local std::vector<pid_t> pids;
  pids.resize(static_cast<size_t>(count) + 64);
  count = proc_listallpids(pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
  if (count <= 0) return false;
  out.reserve(static_cast<size_t>(count));
  for (int i = 0; i < count; ++i) {
    if (stop && stop->load()) break;
    if (pids[static_cast<size_t>(i)] > 0) out.push_back({pids[static_cast<size_t>(i)], -1});
  }
  sampling_metrics().process_batches.fetch_add(1, std::memory_order_relaxed);
  return !out.empty();
}

struct CachedName {
  uint64_t started = 0;
  double refreshed_at = 0;
  std::string name;
};

const std::string& cached_process_name(pid_t pid, uint64_t started, double now) {
  static thread_local std::unordered_map<pid_t, CachedName> cache;
  SamplingMetrics& metrics = sampling_metrics();
  auto it = cache.find(pid);
  if (it != cache.end() && it->second.started == started && now >= it->second.refreshed_at &&
      now - it->second.refreshed_at < 10) {
    metrics.process_metadata_cache_hits.fetch_add(1, std::memory_order_relaxed);
    return it->second.name;
  }
  std::string name = process_name(pid);
  metrics.process_metadata_reads.fetch_add(1, std::memory_order_relaxed);
  if (it == cache.end()) {
    if (cache.size() >= 8192) cache.clear();
    it = cache.emplace(pid, CachedName{started, now, std::move(name)}).first;
  } else {
    it->second = CachedName{started, now, std::move(name)};
  }
  return it->second.name;
}

struct NetBytes {
  uint64_t in = 0, out = 0;
};

// Own the child directly so a stalled nettop cannot hold up shutdown.
struct Nettop {
  pid_t pid = -1;
  int output = -1;

  ~Nettop() {
    if (output >= 0) close(output);
    if (pid > 0) {
      kill(pid, SIGKILL);
      while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    }
  }

  bool start() {
    int fd[2];
    if (pipe(fd) != 0) return false;
    output = fd[0];
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) {
      close(fd[1]);
      return false;
    }
    char path[] = "/usr/bin/nettop", processes[] = "-P", samples[] = "-L", one[] = "1";
    char fields[] = "-J", bytes[] = "bytes_in,bytes_out", raw[] = "-x", numeric[] = "-n";
    char* args[] = {path, processes, samples, one, fields, bytes, raw, numeric, nullptr};
    char* env[] = {nullptr};
    pid_t child;
    const bool ok = !posix_spawn_file_actions_addclose(&actions, output) &&
                    !posix_spawn_file_actions_adddup2(&actions, fd[1], STDOUT_FILENO) &&
                    (fd[1] == STDOUT_FILENO || !posix_spawn_file_actions_addclose(&actions, fd[1])) &&
                    !posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0) &&
                    !posix_spawn(&child, path, &actions, nullptr, args, env);
    posix_spawn_file_actions_destroy(&actions);
    close(fd[1]);
    if (ok) pid = child;
    return ok;
  }

  bool collect(std::string& text, const std::atomic<bool>* stop) {
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::seconds(3);
    constexpr size_t kMaxOutput = 4 * 1024 * 1024;
    bool eof = false;
    while (Clock::now() < deadline && !(stop && stop->load())) {
      if (eof) {
        int status;
        const auto result = waitpid(pid, &status, WNOHANG);
        if (result == pid) {
          pid = -1;
          return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        }
        if (result < 0 && errno != EINTR) {
          if (errno == ECHILD) pid = -1;
          return false;
        }
      }
      pollfd stream{output, POLLIN, 0};
      const int ready = poll(&stream, eof ? 0 : 1, 25);
      if (ready < 0 && errno != EINTR) return false;
      if (ready <= 0) continue;
      char buffer[8192];
      const auto n = read(output, buffer, sizeof buffer);
      if (n < 0 && errno != EINTR) return false;
      if (n == 0) eof = true;
      if (n > 0) {
        if (text.size() + static_cast<size_t>(n) > kMaxOutput) return false;
        text.append(buffer, static_cast<size_t>(n));
      }
    }
    return false;
  }
};

bool read_nettop(Nettop& child, std::unordered_map<int, NetBytes>& out, const std::atomic<bool>* stop) {
  out.clear();
  static thread_local std::string text;
  text.clear();
  if (!child.collect(text, stop)) return false;
  // Parse from the right because process names can contain dots and commas.
  std::string_view remaining(text);
  while (!remaining.empty()) {
    const auto newline = remaining.find('\n');
    auto line = remaining.substr(0, newline);
    remaining.remove_prefix(line.size() + (newline != remaining.npos));
    if (line.ends_with('\r')) line.remove_suffix(1);
    if (!line.ends_with(',')) continue;
    line.remove_suffix(1);
    const auto comma_out = line.rfind(',');
    if (comma_out == std::string::npos || comma_out == 0) continue;
    const auto comma_in = line.rfind(',', comma_out - 1);
    if (comma_in == std::string::npos) continue;
    const auto dot = line.rfind('.', comma_in);
    if (dot == std::string::npos) continue;
    char* end = nullptr;
    const long pid = std::strtol(line.data() + dot + 1, &end, 10);
    if (end == line.data() + dot + 1 || end != line.data() + comma_in || pid <= 0) continue;
    NetBytes b;
    b.in = std::strtoull(line.data() + comma_in + 1, nullptr, 10);
    b.out = std::strtoull(line.data() + comma_out + 1, nullptr, 10);
    out[static_cast<int>(pid)] = b;
  }
  return true;
}

const char* tcp_state_name(int state) {
  // The values of TSI_S_* in sys/proc_info.h, in order.
  static const char* const names[] = {"CLOSED",   "LISTEN",   "SYN_SENT",   "SYN_RECEIVED", "ESTABLISHED", "CLOSE_WAIT",
                                      "FIN_WAIT_1", "CLOSING", "LAST_ACK",   "FIN_WAIT_2",   "TIME_WAIT"};
  return state >= 0 && state < 11 ? names[state] : "UNKNOWN";
}

template <class Addr>
std::string endpoint(int family, const Addr& addr, unsigned port) {
  char text[INET6_ADDRSTRLEN] = {};
  if (family == AF_INET6) inet_ntop(AF_INET6, &addr.ina_6, text, sizeof text);
  else inet_ntop(AF_INET, &addr.ina_46.i46a_addr4, text, sizeof text);
  return std::string(text) + ":" + std::to_string(ntohs(static_cast<uint16_t>(port)));
}

struct SlowProcess {
  pid_t pid = 0;
  uint64_t started = 0;
  std::string name;
};

void add_socket(const socket_fdinfo& fd, const SlowProcess& p, ConnectionSample& s) {
  const socket_info& si = fd.psi;
  Connection c;
  if (si.soi_kind == SOCKINFO_TCP) {
    const auto& tcp = si.soi_proto.pri_tcp;
    c.protocol = si.soi_family == AF_INET6 ? "tcp6" : "tcp4";
    c.state = tcp_state_name(tcp.tcpsi_state);
    c.local = endpoint(si.soi_family, tcp.tcpsi_ini.insi_laddr, tcp.tcpsi_ini.insi_lport);
    if (tcp.tcpsi_ini.insi_fport != 0) c.remote = endpoint(si.soi_family, tcp.tcpsi_ini.insi_faddr, tcp.tcpsi_ini.insi_fport);
  } else if (si.soi_kind == SOCKINFO_IN && si.soi_protocol == IPPROTO_UDP) {
    const auto& udp = si.soi_proto.pri_in;
    c.protocol = si.soi_family == AF_INET6 ? "udp6" : "udp4";
    c.local = endpoint(si.soi_family, udp.insi_laddr, udp.insi_lport);
    if (udp.insi_fport != 0) c.remote = endpoint(si.soi_family, udp.insi_faddr, udp.insi_fport);
  } else {
    return;  // Unix sockets and the rest aren't network connections
  }
  c.pid = static_cast<int>(p.pid);
  c.process = p.name;
  s.connections.push_back(std::move(c));
}

void read_sockets(const SlowProcess& p, ConnectionSample& s, std::vector<proc_fdinfo>& fds, const std::atomic<bool>* stop) {
  if (stop && stop->load()) return;
  int got;
  for (;;) {
    const int capacity = static_cast<int>(fds.size() * sizeof(proc_fdinfo));
    got = proc_pidinfo(p.pid, PROC_PIDLISTFDS, 0, fds.data(), capacity);
    if (got <= 0) return;
    if (got < capacity) break;
    fds.resize(fds.size() * 2);
  }
  const size_t n = static_cast<size_t>(got) / sizeof(proc_fdinfo);
  for (size_t i = 0; i < n; ++i) {
    if (stop && stop->load()) return;
    if (fds[i].proc_fdtype != PROX_FDTYPE_SOCKET) continue;
    socket_fdinfo si{};
    if (proc_pidfdinfo(p.pid, fds[i].proc_fd, PROC_PIDFDSOCKETINFO, &si, sizeof si) <= 0) continue;
    add_socket(si, p, s);
  }
}

void read_processes(Snapshot& s, const std::atomic<bool>* stop) {
  static thread_local std::vector<ProcessEntry> entries;
  if (!process_table(entries, stop)) return;
  s.processes.reserve(entries.size());
  for (const ProcessEntry& entry : entries) {
    if (stop && stop->load()) break;
    const pid_t pid = entry.pid;
    if (pid <= 0) continue;
    Process p;
    p.pid = pid;
    p.ppid = entry.ppid;
    if (p.ppid < 0) {
      proc_bsdinfo bsd{};
      if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bsd, sizeof bsd) == sizeof bsd)
        p.ppid = static_cast<int>(bsd.pbi_ppid);
      sampling_metrics().process_metadata_reads.fetch_add(1, std::memory_order_relaxed);
    }
    rusage_info_v4 ri{};
    if (proc_pid_rusage(pid, RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&ri)) == 0) {
      p.has_cpu = p.has_memory = p.has_disk = true;
      p.started = ri.ri_proc_start_abstime;
      p.name = cached_process_name(pid, p.started, s.at);
      p.cpu_ns = static_cast<uint64_t>(static_cast<double>(ri.ri_user_time + ri.ri_system_time) * mach_to_ns());
      if (ri.ri_cycles) p.cycles = ri.ri_cycles;
      if (ri.ri_instructions) p.instructions = ri.ri_instructions;
      p.resident = ri.ri_resident_size;
      p.footprint = ri.ri_phys_footprint;
      p.disk_read = ri.ri_diskio_bytesread;
      p.disk_written = ri.ri_diskio_byteswritten;
    } else {
      p.name = cached_process_name(pid, 0, s.at);
    }
    s.processes.push_back(std::move(p));
  }
}

}

ConnectionSample sample_connections(const std::atomic<bool>* stop) {
  sampling_metrics().connection_polls.fetch_add(1, std::memory_order_relaxed);
  ConnectionSample out;
  const double sampled_at = now_seconds();
  static thread_local std::vector<ProcessEntry> entries;
  if (process_table(entries, stop)) {
    static thread_local std::vector<proc_fdinfo> fds(128);
    out.sockets.reserve(entries.size());
    for (const ProcessEntry& entry : entries) {
      if (stop && stop->load()) break;
      const pid_t pid = entry.pid;
      if (pid <= 0) continue;
      rusage_info_v4 ri{};
      if (proc_pid_rusage(pid, RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&ri)) != 0) continue;
      const std::string& name = cached_process_name(pid, ri.ri_proc_start_abstime, sampled_at);
      SlowProcess p{pid, ri.ri_proc_start_abstime, name};
      const size_t before = out.connections.size();
      read_sockets(p, out, fds, stop);
      out.sockets.push_back({{static_cast<int>(pid), p.started}, static_cast<int>(out.connections.size() - before)});
    }
  }
  out.at = sampled_at;
  return out;
}

ProcessNetSample sample_process_network(const std::atomic<bool>* stop) {
  sampling_metrics().process_network_polls.fetch_add(1, std::memory_order_relaxed);
  ProcessNetSample out;
  if (stop && stop->load()) return out;
  Nettop child;
  const bool started = child.start();
  if (!started) return out;
  sampling_metrics().nettop_starts.fetch_add(1, std::memory_order_relaxed);
  out.supported = true;
  static thread_local std::unordered_map<int, NetBytes> net;
  if (!read_nettop(child, net, stop)) {
    if (stop && stop->load()) {
      out.supported = false;
      return out;
    }
    throw std::runtime_error("nettop failed");
  }
  out.counters.reserve(net.size());
  for (const auto& [pid, bytes] : net) {
    if (pid <= 0 || (stop && stop->load())) continue;
    rusage_info_v4 ri{};
    if (proc_pid_rusage(pid, RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&ri)) != 0) continue;
    out.counters.push_back({{pid, ri.ri_proc_start_abstime}, bytes.in, bytes.out});
  }
  out.at = now_seconds();
  return out;
}

Temperatures sample_temperatures(const std::atomic<bool>* stop) {
  sampling_metrics().temperature_polls.fetch_add(1, std::memory_order_relaxed);
  return read_temperatures(stop);
}

std::string terminate_process(ProcessId target) {
  if (target.pid <= 1 || !target.started || target.pid == getpid()) return "Cannot terminate this process";
  rusage_info_v4 info{};
  if (proc_pid_rusage(target.pid, RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&info)) != 0 ||
      info.ri_proc_start_abstime != target.started)
    return "Process exited or identity changed";
  // No pidfd on macOS: re-verify the identity as late as possible before kill().
  rusage_info_v4 again{};
  if (proc_pid_rusage(target.pid, RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&again)) != 0 ||
      again.ri_proc_start_abstime != target.started)
    return "Process exited or identity changed";
  if (kill(target.pid, SIGTERM) != 0) return std::strerror(errno);
  return {};
}

Snapshot sample_fast(bool network, const std::atomic<bool>* stop) {
  sampling_metrics().fast_calls.fetch_add(1, std::memory_order_relaxed);
  Snapshot s;
  s.at = now_seconds();
  s.network_enabled = network;
  read_cpu(s);
  read_memory(s);
  read_interfaces(s);
  read_host(s);
  read_processes(s, stop);
  return s;
}

Snapshot sample(bool network, const std::atomic<bool>* stop, bool detail) {
  Snapshot s = sample_fast(network, stop);
  if (!detail) return s;
  s.temperatures = sample_temperatures(stop);
  if (network) {
    ConnectionSample connections = sample_connections(stop);
    std::unordered_map<ProcessId, int, ProcessIdHash> sockets;
    sockets.reserve(connections.sockets.size());
    for (const ProcessSocketCount& count : connections.sockets) sockets.emplace(count.id, count.sockets);
    for (Process& p : s.processes) {
      if (const auto it = sockets.find(ProcessId{p.pid, p.started}); it != sockets.end()) p.sockets = it->second;
    }
    s.connections = std::move(connections.connections);
    ProcessNetSample net = sample_process_network(stop);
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
  }
  return s;
}

}
