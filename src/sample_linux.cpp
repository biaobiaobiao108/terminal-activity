#include "sample.hpp"
#include <arpa/inet.h>
#include <dirent.h>
#include <memory>
#include <linux/perf_event.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace terminal_activity {
namespace {
namespace fs = std::filesystem;
using Numbers = std::unordered_map<std::string, uint64_t>;
std::string line(const fs::path& path) {
  std::string s;
  std::getline(std::ifstream(path), s);
  return s;
}
uint64_t number(std::string_view s, int base = 10) {
  uint64_t n = 0;
  std::from_chars(s.data(), s.data() + s.size(), n, base);
  return n;
}
Numbers fields(const fs::path& path) {
  Numbers values;
  std::ifstream file(path);
  for (std::string row; std::getline(file, row);) {
    std::istringstream in(row);
    std::string key;
    uint64_t n;
    if (in >> key >> n) values[key] = n;
  }
  return values;
}
void sensors(Snapshot& s) {
  std::vector<double> cpu, gpu;
  std::error_code ec;
  for (auto& dir : fs::directory_iterator("/sys/class/hwmon", ec)) {
    auto name = line(dir.path() / "name");
    bool graphics = name == "amdgpu" || name == "nouveau" || name == "i915";
    if (!graphics && name != "coretemp" && name != "k10temp" && name != "cpu_thermal") continue;
    for (auto& file : fs::directory_iterator(dir.path(), ec)) {
      auto key = file.path().filename().string();
      if (key.starts_with("temp") && key.ends_with("_input"))
        (graphics ? gpu : cpu).push_back(number(line(file.path())) / 1000.);
    }
  }
  s.temperatures = {mean_temperatures(cpu, false), mean_temperatures(gpu, false)};
}
struct Counters {
  int cycles = -1, instructions = -1;
  uint64_t started = 0;
  ~Counters() {
    if (instructions >= 0) close(instructions);
    if (cycles >= 0) close(cycles);
  }
  size_t descriptors() const { return (cycles >= 0) + (instructions >= 0); }
  void collect(Process& p, size_t& available) {
    if (started != p.started) {
      available += descriptors();
      if (instructions >= 0) close(instructions);
      if (cycles >= 0) close(cycles);
      cycles = instructions = -1;
      if (!available) return;
      started = p.started;
      perf_event_attr attr{};
      attr.size = sizeof attr;
      attr.type = PERF_TYPE_HARDWARE;
      attr.exclude_kernel = attr.exclude_hv = 1;
      attr.config = PERF_COUNT_HW_CPU_CYCLES;
      cycles = syscall(SYS_perf_event_open, &attr, p.pid, -1, -1, PERF_FLAG_FD_CLOEXEC);
      attr.config = PERF_COUNT_HW_INSTRUCTIONS;
      if (cycles >= 0 && available >= 2)
        instructions = syscall(SYS_perf_event_open, &attr, p.pid, -1, cycles, PERF_FLAG_FD_CLOEXEC);
      available -= descriptors();
    }
    uint64_t value;
    if (cycles >= 0 && read(cycles, &value, sizeof value) == sizeof value) p.cycles = value;
    if (instructions >= 0 && read(instructions, &value, sizeof value) == sizeof value) p.instructions = value;
  }
};
std::string endpoint(std::string_view token) {
  auto colon = token.find(':');
  if (colon != 8 && colon != 32) return {};
  uint32_t addr[4]{};
  for (size_t i = 0; i < colon / 8; ++i) addr[i] = number(token.substr(i * 8, 8), 16);
  char buf[INET6_ADDRSTRLEN]{};
  if (!inet_ntop(colon == 8 ? AF_INET : AF_INET6, addr, buf, sizeof buf)) return {};
  return (colon == 8 ? std::string(buf) : "[" + std::string(buf) + "]") + ":" +
         std::to_string(number(token.substr(colon + 1), 16));
}
bool read_process_stat(const fs::path& dir, Process& p) {
  auto stat = line(dir / "stat");
  auto end = stat.rfind(')');
  if (end == std::string::npos) return false;
  p.name = stat.substr(stat.find('(') + 1, end - stat.find('(') - 1);
  for (char& ch : p.name) if (static_cast<unsigned char>(ch) < 32) ch = '?';
  std::istringstream in(stat.substr(end + 1));
  std::string word;
  uint64_t user = 0, system = 0, rss = 0;
  in >> word >> p.ppid;
  for (int i = 5; i <= 13; ++i) in >> word;
  in >> user >> system;
  for (int i = 16; i <= 21; ++i) in >> word;
  if (!(in >> p.started >> word >> rss)) return false;
  static const auto hz = sysconf(_SC_CLK_TCK), page = sysconf(_SC_PAGESIZE);
  p.cpu_ns = (user + system) / hz * 1000000000ULL + (user + system) % hz * 1000000000ULL / hz;
  p.footprint = p.resident = rss * page;
  p.has_cpu = p.has_memory = true;
  return true;
}

void read_io(const fs::path& path, Process& p) {
  std::ifstream file(path);
  bool read = false, written = false;
  for (std::string row; std::getline(file, row);) {
    const std::string_view line(row);
    if (line.starts_with("read_bytes: ")) {
      p.disk_read = number(line.substr(12));
      read = true;
    } else if (line.starts_with("write_bytes: ")) {
      p.disk_written = number(line.substr(13));
      written = true;
    }
    if (read && written) {
      p.has_disk = true;
      return;
    }
  }
}

void processes(Snapshot& s, const std::atomic<bool>* stop) {
  static thread_local std::unordered_map<int, Counters> perf;
  // Reserve descriptors for procfs, the terminal and screenshot output.
  rlimit limit{};
  const size_t budget = getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_cur > 64
                            ? limit.rlim_cur - 64 : 0;
  size_t used = 0;
  for (const auto& entry : perf) used += entry.second.descriptors();
  size_t available = budget > used ? budget - used : 0;
  std::unordered_set<int> alive;
  std::unordered_map<std::string, size_t> owners;
  std::error_code ec;
  for (auto& entry : fs::directory_iterator("/proc", ec)) {
    if (stop && stop->load()) return;
    const auto& dir = entry.path();
    Process p;
    p.pid = number(dir.filename().string());
    if (!p.pid) continue;
    if (!read_process_stat(dir, p)) continue;
    read_io(dir / "io", p);
    alive.insert(p.pid);
    if (perf.contains(p.pid) || available) perf[p.pid].collect(p, available);
    if (s.network_enabled) {
      auto close_dir = [](DIR* d) { closedir(d); };
      std::unique_ptr<DIR, decltype(close_dir)> fd(opendir((dir / "fd").c_str()), close_dir);
      if (fd) {
        while (auto* item = readdir(fd.get())) {
          if (item->d_name[0] == '.') continue;
          char buffer[32];  // socket:[<uint64 inode>]
          const auto n = readlinkat(dirfd(fd.get()), item->d_name, buffer, sizeof buffer);
          if (n <= 9 || n == sizeof buffer) continue;
          std::string_view link(buffer, n);
          if (link.starts_with("socket:[") && link.back() == ']')
            owners.emplace(link.substr(8, link.size() - 9), s.processes.size());
        }
      }
    }
    s.processes.push_back(std::move(p));
  }
  std::erase_if(perf, [&](const auto& pair) { return !alive.contains(pair.first); });
  if (!s.network_enabled) return;
  for (std::string proto : {"tcp", "tcp6", "udp", "udp6"}) {
    std::ifstream file("/proc/net/" + proto);
    std::string row;
    std::getline(file, row);
    while (std::getline(file, row)) {
      std::istringstream in(row);
      std::string skip, local, remote, state, inode;
      if (!(in >> skip >> local >> remote >> state >> skip >> skip >> skip >> skip >> skip >> inode)) continue;
      Connection c;
      c.protocol = proto.size() == 3 ? proto + "4" : proto;
      c.local = endpoint(local);
      if (number(remote.substr(remote.find(':') + 1), 16)) c.remote = endpoint(remote);
      if (proto.starts_with("tcp")) {
        constexpr const char* states[] = {"",          "ESTABLISHED", "SYN_SENT",    "SYN_RECEIVED", "FIN_WAIT1",
                                          "FIN_WAIT2", "TIME_WAIT",   "CLOSED",      "CLOSE_WAIT",   "LAST_ACK",
                                          "LISTEN",    "CLOSING",     "NEW_SYN_RECV"};
        auto id = number(state, 16);
        if (id < 13) c.state = states[id];
      }
      if (auto it = owners.find(inode); it != owners.end()) {
        auto& p = s.processes[it->second];
        c.pid = p.pid;
        c.process = p.name;
        ++p.sockets;
      }
      s.connections.push_back(std::move(c));
    }
  }
}
}  // namespace
std::string terminate_process(ProcessId target) {
  if (target.pid <= 1 || !target.started || target.pid == getpid()) return "Cannot terminate this process";
  // Bind the signal to this process even if the PID is recycled after reading stat.
  const int fd = syscall(SYS_pidfd_open, target.pid, 0);
  if (fd < 0) return std::strerror(errno);
  Process current;
  std::string error;
  if (!read_process_stat(fs::path("/proc") / std::to_string(target.pid), current) || current.started != target.started)
    error = "Process exited or identity changed";
  else if (syscall(SYS_pidfd_send_signal, fd, SIGTERM, nullptr, 0) != 0)
    error = std::strerror(errno);
  close(fd);
  return error;
}

Snapshot sample(bool network, const std::atomic<bool>* stop) {
  Snapshot s;
  s.network_enabled = network;
  s.at = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
  std::ifstream("/proc/loadavg") >> s.load1;
  s.uptime_s = number(line("/proc/uptime"));
  std::ifstream cpu("/proc/cpuinfo");
  for (std::string row; std::getline(cpu, row);) {
    if (row.starts_with("model name") || row.starts_with("Hardware")) {
      s.cpu_model = row.substr(row.find(':') + 2);
      break;
    }
  }
  if (s.cpu_model.empty()) s.cpu_model = "Linux";
  std::ifstream stat("/proc/stat");
  for (std::string row; std::getline(stat, row);) {
    std::istringstream in(row);
    std::string key;
    in >> key;
    if (key == "btime") in >> s.boot_time;
    if (!key.starts_with("cpu") || key == "cpu") continue;
    uint64_t u, n, k, idle, wait, irq, soft, steal;
    if (in >> u >> n >> k >> idle >> wait >> irq >> soft >> steal)
      s.cores.push_back({uint32_t(u), uint32_t(k + irq + soft + steal), uint32_t(idle + wait), uint32_t(n)});
  }
  s.logical_cpus = s.cores.size();
  auto mem = fields("/proc/meminfo"), vm = fields("/proc/vmstat");
  auto& m = s.memory;
  m.total = mem["MemTotal:"] * 1024;
  m.used = m.total - std::min(m.total, mem["MemAvailable:"] * 1024);
  m.free = mem["MemFree:"] * 1024;
  m.cached = mem["Cached:"] * 1024;
  m.swap_total = mem["SwapTotal:"] * 1024;
  m.swap_used = m.swap_total - mem["SwapFree:"] * 1024;
  m.faults = vm["pgfault"];
  m.pageins = vm["pgpgin"] * 1024 / sysconf(_SC_PAGESIZE);
  m.pageouts = vm["pgpgout"] * 1024 / sysconf(_SC_PAGESIZE);
  std::ifstream net("/proc/net/dev");
  for (std::string row; std::getline(net, row);) {
    auto pos = row.find(':');
    if (pos == std::string::npos) continue;
    Interface iface;
    std::istringstream(row.substr(0, pos)) >> iface.name;
    std::istringstream in(row.substr(pos + 1));
    in >> iface.in_bytes;
    uint64_t skip;
    for (int i = 0; i < 7; ++i) in >> skip;
    if (!(in >> iface.out_bytes)) continue;
    auto flags = line("/sys/class/net/" + iface.name + "/flags");
    auto bits = flags.size() > 2 ? number(flags.substr(2), 16) : 0;
    iface.up = bits & 1;
    iface.loopback = bits & 8;
    s.interfaces.push_back(iface);
  }
  if (!m.total || s.cores.empty()) throw std::runtime_error("cannot read CPU or memory from /proc");
  sensors(s);
  processes(s, stop);
  return s;
}
}  // namespace terminal_activity
