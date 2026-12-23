#include "sample.hpp"
#include "format.hpp"
#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <linux/perf_event.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <stdexcept>
#include <unordered_map>
#include <string_view>
#include <utility>

namespace terminal_activity {
namespace {
namespace fs = std::filesystem;
std::string_view token(std::string_view& row) {
  const auto start = row.find_first_not_of(" \t");
  if (start == row.npos) return {};
  row.remove_prefix(start);
  const auto end = row.find_first_of(" \t");
  const auto word = row.substr(0, end);
  row.remove_prefix(word.size());
  return word;
}
bool read_all(const fs::path& path, std::string& out) {
  out.clear();
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  char buf[8192];
  ssize_t n;
  while ((n = ::read(fd, buf, sizeof buf)) > 0) out.append(buf, static_cast<size_t>(n));
  ::close(fd);
  return n == 0;
}
std::string line(const fs::path& path) {
  static thread_local std::string buf;
  if (!read_all(path, buf)) return {};
  const size_t nl = buf.find('\n');
  return buf.substr(0, nl == std::string::npos ? buf.size() : nl);
}
uint64_t number(std::string_view s, int base = 10) {
  uint64_t n = 0;
  std::from_chars(s.data(), s.data() + s.size(), n, base);
  return n;
}
template <size_t N>
std::array<uint64_t, N> fields(const char* path, const std::string_view (&keys)[N]) {
  std::array<uint64_t, N> values{};
  static thread_local std::string buf;
  if (!read_all(path, buf)) return values;
  std::string_view rest_all(buf);
  while (!rest_all.empty()) {
    const size_t nl = rest_all.find('\n');
    std::string_view row = rest_all.substr(0, nl);
    rest_all.remove_prefix(nl == std::string_view::npos ? rest_all.size() : nl + 1);
    std::string_view rest(row);
    const auto key = token(rest);
    for (size_t i = 0; i < N; ++i)
      if (key == keys[i]) values[i] = number(token(rest));
  }
  return values;
}
void sensors(Snapshot& s) {
  struct SensorFile { fs::path input; std::string label; bool graphics; };
  static thread_local std::vector<SensorFile> files;
  if (files.empty()) {
    std::error_code ec;
    for (auto& dir : fs::directory_iterator("/sys/class/hwmon", ec)) {
      auto name = line(dir.path() / "name");
      bool graphics = name == "amdgpu" || name == "nouveau" || name == "i915";
      if (!graphics && name != "coretemp" && name != "k10temp" && name != "cpu_thermal") continue;
      for (auto& file : fs::directory_iterator(dir.path(), ec)) {
        auto key = file.path().filename().string();
        if (key.starts_with("temp") && key.ends_with("_input"))
          files.push_back({file.path(), line(dir.path() / (key.substr(0, key.size() - 6) + "_label")), graphics});
      }
    }
  }
  std::vector<double> cpu, gpu;
  std::vector<std::pair<std::string, double>> cpu_readings, gpu_readings;
  for (const auto& f : files) (f.graphics ? gpu_readings : cpu_readings).emplace_back(f.label, number(line(f.input)) / 1000.);
  auto pick = [](const std::vector<std::pair<std::string, double>>& values, std::initializer_list<const char*> preferred) {
    std::vector<double> chosen;
    for (const auto& [label, value] : values)
      for (const char* name : preferred)
        if (label.starts_with(name)) chosen.push_back(value);
    if (!chosen.empty()) return chosen;
    if (values.size() == 1) return std::vector<double>{values.front().second};
    std::vector<double> all;
    for (const auto& [label, value] : values) all.push_back(value);
    return all;
  };
  cpu = pick(cpu_readings, {"Package id", "Tctl"});
  gpu = pick(gpu_readings, {"edge"});
  s.temperatures = {mean_temperatures(cpu, false), mean_temperatures(gpu, false)};
}
struct Counters {
  bool seen = false;
  int cycles = -1, instructions = -1;
  uint64_t started = 0;
  double cooldown_until = 0;
  int sightings = 0;
  ~Counters() {
    if (instructions >= 0) close(instructions);
    if (cycles >= 0) close(cycles);
  }
  size_t descriptors() const { return (cycles >= 0) + (instructions >= 0); }
  void collect(Process& p, size_t& available, double now) {
    const bool failed = cycles < 0 && instructions < 0;
    if (failed && now < cooldown_until) return;
    const bool retry = failed && cooldown_until > 0 && now >= cooldown_until;
    if (started != p.started || retry) {
      if (cycles >= 0 || instructions >= 0) sightings = 0;  // a fresh identity starts over
      if (retry) sightings = 0;
      available += descriptors();
      if (instructions >= 0) close(instructions);
      if (cycles >= 0) close(cycles);
      cycles = instructions = -1;
      cooldown_until = 0;
      if (!available) return;
      // One failed identity probe costs two syscalls; only open for a process
      // seen twice, so short-lived and unperfable processes stay cheap.
      if (++sightings < 2) return;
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
      // Only pin the identity once a counter opened; a failed open retries
      // after the cooldown instead of on every sample.
      if (cycles >= 0 || instructions >= 0) started = p.started;
      else cooldown_until = now + 60;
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
  static thread_local std::string stat;
  if (!read_all(dir / "stat", stat)) return false;
  auto end = stat.rfind(')');
  if (end == std::string::npos) return false;
  const auto begin = stat.find('(');
  if (begin >= end) return false;
  p.name = sanitize_name(std::string_view(stat).substr(begin + 1, end - begin - 1));
  std::string_view rest(stat);
  rest.remove_prefix(end + 1);
  uint64_t user = 0, system = 0, rss = 0;
  for (int field = 3; field <= 24; ++field) {
    const auto word = token(rest);
    if (word.empty()) return false;
    auto parse = [&](auto& value) {
      const auto result = std::from_chars(word.data(), word.data() + word.size(), value);
      return result.ec == std::errc{} && result.ptr == word.data() + word.size();
    };
    if ((field == 4 && !parse(p.ppid)) || (field == 14 && !parse(user)) ||
        (field == 15 && !parse(system)) || (field == 22 && !parse(p.started)) ||
        (field == 24 && !parse(rss))) return false;
  }
  static const auto hz = sysconf(_SC_CLK_TCK), page = sysconf(_SC_PAGESIZE);
  if (hz <= 0 || page <= 0) return false;
  p.cpu_ns = (user + system) / hz * 1000000000ULL + (user + system) % hz * 1000000000ULL / hz;
  p.footprint = p.resident = rss * page;
  p.has_cpu = p.has_memory = true;
  return true;
}

void read_io(const fs::path& path, Process& p) {
  static thread_local std::string buf;
  if (!read_all(path, buf)) return;
  std::string_view rest_all(buf);
  bool read = false, written = false;
  while (!rest_all.empty()) {
    const size_t nl = rest_all.find('\n');
    std::string_view line(rest_all.substr(0, nl));
    rest_all.remove_prefix(nl == std::string_view::npos ? rest_all.size() : nl + 1);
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

void processes(Snapshot& s, const std::atomic<bool>* stop, bool detail) {
  static thread_local std::unordered_map<int, Counters> perf;
  // Reserve descriptors for procfs, the terminal and screenshot output.
  rlimit limit{};
  constexpr size_t kMaxPerfDescriptors = 512;
  const size_t budget = getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_cur > 64
                            ? std::min(static_cast<size_t>(limit.rlim_cur - 64), kMaxPerfDescriptors) : 0;
  size_t used = 0;
  s.processes.reserve(perf.size());
  for (auto& [pid, counters] : perf) {
    counters.seen = false;
    used += counters.descriptors();
  }
  size_t available = budget > used ? budget - used : 0;
  std::unordered_map<uint64_t, size_t> owners;
  std::error_code ec;
  for (auto& entry : fs::directory_iterator("/proc", ec)) {
    if (stop && stop->load()) return;
    const auto& dir = entry.path();
    Process p;
    p.pid = number(dir.filename().native());
    if (!p.pid) continue;
    if (!read_process_stat(dir, p)) continue;
    read_io(dir / "io", p);
    if (available || perf.contains(p.pid)) {
      auto& counters = perf[p.pid];
      counters.seen = true;
      counters.collect(p, available, s.at);
    }
    if (s.network_enabled && detail) {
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
            owners.emplace(number(link.substr(8, link.size() - 9)), s.processes.size());
        }
      }
    }
    s.processes.push_back(std::move(p));
  }
  std::erase_if(perf, [](const auto& pair) { return !pair.second.seen; });
  if (!s.network_enabled || !detail) return;
  static thread_local std::string table;
  for (std::string proto : {"tcp", "tcp6", "udp", "udp6"}) {
    if (!read_all("/proc/net/" + proto, table)) continue;
    std::string_view rows(table);
    bool header = true;
    while (!rows.empty()) {
      const size_t nl = rows.find('\n');
      std::string_view row = rows.substr(0, nl);
      rows.remove_prefix(nl == std::string_view::npos ? rows.size() : nl + 1);
      if (header) { header = false; continue; }
      std::string_view rest(row);
      token(rest);
      const auto local = token(rest), remote = token(rest), state = token(rest);
      for (int i = 0; i < 5; ++i) token(rest);
      const auto inode = token(rest);
      if (inode.empty()) continue;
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
      if (auto it = owners.find(number(inode)); it != owners.end()) {
        auto& p = s.processes[it->second];
        c.pid = p.pid;
        c.process = p.name;
        ++p.sockets;
      }
      s.connections.push_back(std::move(c));
    }
  }
}
}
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

Snapshot sample(bool network, const std::atomic<bool>* stop, bool detail) {
  Snapshot s;
  s.network_enabled = network;
  s.at = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
  s.load1 = -1;
  {
    static thread_local std::string buf;
    if (read_all("/proc/loadavg", buf)) {
      char* end = nullptr;
      const double value = std::strtod(buf.c_str(), &end);
      if (end != buf.c_str()) s.load1 = value;
    }
  }
  s.uptime_s = number(line("/proc/uptime"));
  static const std::string model = [] {
    static thread_local std::string buf;
    if (!read_all("/proc/cpuinfo", buf)) return std::string("Linux");
    std::string_view rest_all(buf);
    while (!rest_all.empty()) {
      const size_t nl = rest_all.find('\n');
      std::string_view row = rest_all.substr(0, nl);
      rest_all.remove_prefix(nl == std::string_view::npos ? rest_all.size() : nl + 1);
      if (row.starts_with("model name") || row.starts_with("Hardware")) {
        const size_t colon = row.find(':');
        return colon == std::string_view::npos ? std::string("Linux") : sanitize_name(row.substr(colon + 2));
      }
    }
    return std::string("Linux");
  }();
  s.cpu_model = model;
  {
    static thread_local std::string stat;
    if (read_all("/proc/stat", stat)) {
      std::string_view rest_all(stat);
      while (!rest_all.empty()) {
        const size_t nl = rest_all.find('\n');
        std::string_view row = rest_all.substr(0, nl);
        rest_all.remove_prefix(nl == std::string_view::npos ? rest_all.size() : nl + 1);
        std::string_view rest(row);
        const auto key = token(rest);
        if (key == "btime") {
          s.boot_time = number(token(rest));
          continue;
        }
        if (!key.starts_with("cpu") || key == "cpu") continue;
        auto w0 = token(rest), w1 = token(rest), w2 = token(rest), w3 = token(rest),
             w4 = token(rest), w5 = token(rest), w6 = token(rest), w7 = token(rest);
        if (w0.empty() || w1.empty() || w2.empty() || w3.empty() || w4.empty() || w5.empty() || w6.empty() || w7.empty()) continue;
        const uint64_t u = number(w0), n = number(w1), k = number(w2), idle = number(w3),
                       wait = number(w4), irq = number(w5), soft = number(w6), steal = number(w7);
        s.cores.push_back({uint32_t(u), uint32_t(k + irq + soft + steal), uint32_t(idle + wait), uint32_t(n)});
      }
    }
  }
  s.logical_cpus = s.cores.size();
  constexpr std::string_view mem_keys[] = {"MemTotal:", "MemAvailable:", "MemFree:", "Cached:", "SwapTotal:", "SwapFree:"};
  constexpr std::string_view vm_keys[] = {"pgfault", "pgpgin", "pgpgout"};
  const auto [total, available, free, cached, swap, unused] = fields("/proc/meminfo", mem_keys);
  const auto [faults, in_pages, out_pages] = fields("/proc/vmstat", vm_keys);
  auto& m = s.memory;
  m.total = total * 1024;
  m.used = m.total - std::min(m.total, available * 1024);
  m.free = free * 1024;
  m.cached = cached * 1024;
  m.swap_total = swap * 1024;
  const uint64_t swap_free = std::min(m.swap_total, unused * 1024);
  m.swap_used = m.swap_total - swap_free;
  m.faults = faults;
  static const auto page = sysconf(_SC_PAGESIZE);
  m.pageins = in_pages * 1024 / page;
  m.pageouts = out_pages * 1024 / page;
  {
    static thread_local std::string dev;
    static thread_local std::unordered_map<std::string, std::pair<bool, bool>> iface_flags;
    if (read_all("/proc/net/dev", dev)) {
      std::string_view rest_all(dev);
      bool header = true;
      while (!rest_all.empty()) {
        const size_t nl = rest_all.find('\n');
        std::string_view row = rest_all.substr(0, nl);
        rest_all.remove_prefix(nl == std::string_view::npos ? rest_all.size() : nl + 1);
        if (header) { header = false; continue; }
        const size_t pos = row.find(':');
        if (pos == std::string_view::npos) continue;
        Interface iface;
        std::string_view name_rest(row.substr(0, pos));
        iface.name = sanitize_name(token(name_rest));
        std::string_view rest(row.substr(pos + 1));
        iface.in_bytes = number(token(rest));
        for (int i = 0; i < 7; ++i) token(rest);
        auto out_word = token(rest);
        if (out_word.empty() && iface.in_bytes == 0) {
          // Malformed short row: same skip as the streaming version.
          continue;
        }
        iface.out_bytes = number(out_word);
        auto [it, inserted] = iface_flags.try_emplace(iface.name);
        if (inserted) {
          auto flags = line("/sys/class/net/" + iface.name + "/flags");
          auto bits = flags.size() > 2 ? number(flags.substr(2), 16) : 0;
          it->second = {static_cast<bool>(bits & 1), static_cast<bool>(bits & 8)};
        }
        iface.up = it->second.first;
        iface.loopback = it->second.second;
        s.interfaces.push_back(std::move(iface));
      }
    }
  }
  if (!m.total || s.cores.empty()) throw std::runtime_error("cannot read CPU or memory from /proc");
  if (detail) sensors(s);
  processes(s, stop, detail);
  return s;
}
}
