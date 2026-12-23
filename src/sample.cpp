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
  int cpus = 0;
  if (sysctl_value("hw.logicalcpu", cpus)) s.logical_cpus = cpus;
  timeval boot{};
  if (sysctl_value("kern.boottime", boot)) {
    s.boot_time = static_cast<uint64_t>(boot.tv_sec);
    const double up = std::difftime(std::time(nullptr), boot.tv_sec);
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
      if (n > 0) text.append(buffer, static_cast<size_t>(n));
    }
    return false;
  }
};

void read_nettop(Nettop& child, std::unordered_map<int, NetBytes>& out, const std::atomic<bool>* stop) {
  std::string text;
  if (!child.collect(text, stop)) return;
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

void add_socket(const socket_fdinfo& fd, Process& p, Snapshot& s) {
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
  c.pid = p.pid;
  c.process = p.name;
  ++p.sockets;
  s.connections.push_back(std::move(c));
}

void read_sockets(Process& p, Snapshot& s, std::vector<proc_fdinfo>& fds) {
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
    if (fds[i].proc_fdtype != PROX_FDTYPE_SOCKET) continue;
    socket_fdinfo si{};
    if (proc_pidfdinfo(p.pid, fds[i].proc_fd, PROC_PIDFDSOCKETINFO, &si, sizeof si) <= 0) continue;
    add_socket(si, p, s);
  }
}

void read_processes(Snapshot& s, const std::atomic<bool>* stop) {
  int count = proc_listallpids(nullptr, 0);
  if (count <= 0) return;
  static thread_local std::vector<pid_t> pids;
  pids.resize(static_cast<size_t>(count) + 64);
  count = proc_listallpids(pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
  if (count <= 0) return;

  s.processes.reserve(static_cast<size_t>(count));
  for (int i = 0; i < count; ++i) {
    if (stop && stop->load()) break;
    const pid_t pid = pids[static_cast<size_t>(i)];
    if (pid <= 0) continue;
    Process p;
    p.pid = pid;
    p.name = process_name(pid);
    proc_bsdinfo bsd{};
    if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bsd, sizeof bsd) == sizeof bsd) p.ppid = static_cast<int>(bsd.pbi_ppid);
    rusage_info_v4 ri{};
    if (proc_pid_rusage(pid, RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&ri)) == 0) {
      p.has_cpu = p.has_memory = p.has_disk = true;
      p.started = ri.ri_proc_start_abstime;
      p.cpu_ns = static_cast<uint64_t>(static_cast<double>(ri.ri_user_time + ri.ri_system_time) * mach_to_ns());
      if (ri.ri_cycles) p.cycles = ri.ri_cycles;
      if (ri.ri_instructions) p.instructions = ri.ri_instructions;
      p.resident = ri.ri_resident_size;
      p.footprint = ri.ri_phys_footprint;
      p.disk_read = ri.ri_diskio_bytesread;
      p.disk_written = ri.ri_diskio_byteswritten;
    }
    s.processes.push_back(std::move(p));
  }
}

}

void sample_network(Snapshot& s, const std::atomic<bool>* stop) {
  if (stop && stop->load()) return;
  Nettop child;
  const bool started = child.start();
  static thread_local std::vector<proc_fdinfo> fds(128);
  for (auto& p : s.processes) {
    if (stop && stop->load()) return;
    read_sockets(p, s, fds);
  }
  if (!started) return;
  std::unordered_map<int, NetBytes> net;
  net.reserve(s.processes.size());
  read_nettop(child, net, stop);
  for (auto& p : s.processes) {
    const int pid = p.pid;
    if (auto it = net.find(pid); it != net.end()) {
      p.has_net = true;
      p.net_in = it->second.in;
      p.net_out = it->second.out;
    }
  }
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

Snapshot sample_base(bool network, const std::atomic<bool>* stop) {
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
  auto temperatures = detail ? read_temperatures(stop) : Temperatures{};
  auto s = sample_base(network, stop);
  s.temperatures = temperatures;
  if (network && detail) sample_network(s, stop);
  return s;
}

}
