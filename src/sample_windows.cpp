#include "sample.hpp"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <chrono>
#include <ctime>
#include <stdexcept>
#include <unordered_map>

namespace terminal_activity {
namespace {
std::string utf8(const wchar_t* s) {
  int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
  if (n <= 1) return {};
  std::string out(n, 0);
  WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
  out.pop_back();
  return out;
}
uint64_t ticks(FILETIME t) { return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime; }

std::string processor_name() {
  std::string model;
  wchar_t name[256]{};
  DWORD length = sizeof name;
  if (RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString",
                   RRF_RT_REG_SZ, nullptr, name, &length) == ERROR_SUCCESS)
    model = utf8(name);
  model.erase(model.find_last_not_of(' ') + 1);
  return model;
}

struct ProcessorQuery {
  PDH_HQUERY query{};
  PDH_HCOUNTER counter{}, reads{}, writes{};
  bool disks = false;

  ProcessorQuery() {
    if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS) return;
    disks = !PdhAddEnglishCounterW(query, L"\\PhysicalDisk(_Total)\\Disk Read Bytes/sec", 0, &reads) &&
            !PdhAddEnglishCounterW(query, L"\\PhysicalDisk(_Total)\\Disk Write Bytes/sec", 0, &writes);
    if (PdhAddEnglishCounterW(query, L"\\Processor Information(*)\\% Idle Time", 0, &counter))
      counter = nullptr;
  }
  ~ProcessorQuery() { if (query) PdhCloseQuery(query); }
};

void processors(Snapshot& s) {
  static const auto model = processor_name();
  s.cpu_model = model;
  static thread_local ProcessorQuery counters;
  auto& [query, counter, reads, writes, disks] = counters;
  if (counter && !PdhCollectQueryData(query)) {
    PDH_RAW_COUNTER read{}, write{};
    if (disks && !PdhGetRawCounterValue(reads, nullptr, &read) && !PdhGetRawCounterValue(writes, nullptr, &write)) {
      s.has_disk_totals = true;
      s.disk_read = read.FirstValue;
      s.disk_write = write.FirstValue;
    }
    DWORD bytes = 0, n = 0;
    if (PdhGetRawCounterArrayW(counter, &bytes, &n, nullptr) == static_cast<PDH_STATUS>(PDH_MORE_DATA)) {
      std::vector<BYTE> data(bytes);
      auto items = reinterpret_cast<PDH_RAW_COUNTER_ITEM_W*>(data.data());
      if (!PdhGetRawCounterArrayW(counter, &bytes, &n, items)) {
        for (DWORD i = 0; i < n; ++i) {
          if (wcsstr(items[i].szName, L"_Total")) continue;
          auto& c = items[i].RawValue;
          Core core;
          core.idle = static_cast<uint32_t>(c.FirstValue / 1000);
          core.system = static_cast<uint32_t>((c.SecondValue - c.FirstValue) / 1000);
          s.cores.push_back(core);
        }
      }
    }
  }
  s.logical_cpus = static_cast<int>(s.cores.size());
}

void processes(Snapshot& s) {
  HANDLE list = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (list == INVALID_HANDLE_VALUE) return;
  PROCESSENTRY32W pe{};
  pe.dwSize = sizeof pe;
  for (BOOL more = Process32FirstW(list, &pe); more; more = Process32NextW(list, &pe)) {
    if (!pe.th32ProcessID) continue;
    Process p;
    p.pid = pe.th32ProcessID;
    p.ppid = pe.th32ParentProcessID;
    p.name = utf8(pe.szExeFile);
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p.pid);
    if (h) {
      FILETIME start, end, k, u;
      PROCESS_MEMORY_COUNTERS mem{};
      if (GetProcessTimes(h, &start, &end, &k, &u)) {
        p.started = ticks(start);
        p.cpu_ns = (ticks(k) + ticks(u)) * 100;
        p.has_cpu = true;
      }
      p.has_memory = GetProcessMemoryInfo(h, &mem, sizeof mem);
      p.footprint = p.resident = mem.WorkingSetSize;
      ULONG64 cycles;
      if (QueryProcessCycleTime(h, &cycles)) p.cycles = cycles;
      CloseHandle(h);
    }
    s.processes.push_back(std::move(p));
  }
  CloseHandle(list);
}

std::string endpoint(int af, const void* addr, DWORD port) {
  char value[INET6_ADDRSTRLEN]{};
  if (!InetNtopA(af, const_cast<void*>(addr), value, sizeof value)) return {};
  return (af == AF_INET6 ? "[" + std::string(value) + "]" : std::string(value)) + ":" +
         std::to_string(ntohs(static_cast<u_short>(port)));
}
template <class Table, bool tcp, int af>
void connections(Snapshot& s, const std::unordered_map<int, Process*>& owners) {
  auto query = [](void* data, DWORD* bytes) {
    if constexpr (tcp)
      return GetExtendedTcpTable(data, bytes, FALSE, af, TCP_TABLE_OWNER_PID_ALL, 0);
    else
      return GetExtendedUdpTable(data, bytes, FALSE, af, UDP_TABLE_OWNER_PID, 0);
  };
  DWORD bytes = 0;
  if (query(nullptr, &bytes) != ERROR_INSUFFICIENT_BUFFER) return;
  std::vector<BYTE> data(bytes);
  if (query(data.data(), &bytes)) return;
  auto t = reinterpret_cast<Table*>(data.data());
  for (DWORD i = 0; i < t->dwNumEntries; ++i) {
    auto& row = t->table[i];
    Connection c;
    c.pid = row.dwOwningPid;
    c.protocol = std::string(tcp ? "tcp" : "udp") + (af == AF_INET ? "4" : "6");
    if constexpr (af == AF_INET)
      c.local = endpoint(af, &row.dwLocalAddr, row.dwLocalPort);
    else
      c.local = endpoint(af, row.ucLocalAddr, row.dwLocalPort);
    if constexpr (tcp) {
      constexpr const char* states[] = {
          "",          "CLOSED",     "LISTEN",  "SYN_SENT", "SYN_RECEIVED", "ESTABLISHED", "FIN_WAIT1",
          "FIN_WAIT2", "CLOSE_WAIT", "CLOSING", "LAST_ACK", "TIME_WAIT",    "DELETE_TCB"};
      if (row.dwState < 13) c.state = states[row.dwState];
      if (c.state != "LISTEN") {
        if constexpr (af == AF_INET)
          c.remote = endpoint(af, &row.dwRemoteAddr, row.dwRemotePort);
        else
          c.remote = endpoint(af, row.ucRemoteAddr, row.dwRemotePort);
      }
    }
    if (auto it = owners.find(c.pid); it != owners.end()) {
      c.process = it->second->name;
      ++it->second->sockets;
    }
    s.connections.push_back(std::move(c));
  }
}
}  // namespace
std::string terminate_process(ProcessId target) {
  if (target.pid <= 1 || !target.started || static_cast<DWORD>(target.pid) == GetCurrentProcessId())
    return "Cannot terminate this process";
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, target.pid);
  if (!h) {
    const DWORD error = GetLastError();
    if (error == ERROR_INVALID_PARAMETER) return "Process exited";
    if (error == ERROR_ACCESS_DENIED) return "Access denied";
    return "Cannot open process (Windows error " + std::to_string(error) + ")";
  }
  FILETIME start, end, kernel, user;
  BOOL critical = FALSE;
  std::string error;
  if (!GetProcessTimes(h, &start, &end, &kernel, &user) || ticks(start) != target.started)
    error = "Process changed or identity unavailable";
  else if (!IsProcessCritical(h, &critical) || critical)
    error = "Cannot safely terminate this process";
  else if (!TerminateProcess(h, 1))
    error = "Termination failed (Windows error " + std::to_string(GetLastError()) + ")";
  CloseHandle(h);
  return error;
}

Snapshot sample(bool network, const std::atomic<bool>*) {
  Snapshot s;
  s.at = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
  s.network_enabled = network;
  s.uptime_s = GetTickCount64() / 1000;
  s.boot_time = std::time(nullptr) - s.uptime_s;
  s.load1 = -1;
  processors(s);
  MEMORYSTATUSEX m{};
  m.dwLength = sizeof m;
  if (!GlobalMemoryStatusEx(&m) || s.cores.empty())
    throw std::runtime_error("cannot read CPU or physical memory counters");
  s.memory.total = m.ullTotalPhys;
  s.memory.used = m.ullTotalPhys - m.ullAvailPhys;
  processes(s);
  MIB_IF_TABLE2* table = nullptr;
  if (!GetIfTable2(&table)) {
    for (ULONG i = 0; i < table->NumEntries; ++i) {
      const auto& r = table->Table[i];
      if (r.InterfaceAndOperStatusFlags.FilterInterface ||
          (r.Type == IF_TYPE_PROP_VIRTUAL && r.InterfaceAndOperStatusFlags.EndPointInterface))
        continue;
      s.interfaces.push_back({utf8(r.Alias), r.OperStatus == IfOperStatusUp, r.Type == IF_TYPE_SOFTWARE_LOOPBACK,
                              r.InOctets, r.OutOctets});
    }
    FreeMibTable(table);
  }
  if (network) {
    std::unordered_map<int, Process*> owners;
    owners.reserve(s.processes.size());
    for (auto& p : s.processes) owners.emplace(p.pid, &p);
    connections<MIB_TCPTABLE_OWNER_PID, true, AF_INET>(s, owners);
    connections<MIB_TCP6TABLE_OWNER_PID, true, AF_INET6>(s, owners);
    connections<MIB_UDPTABLE_OWNER_PID, false, AF_INET>(s, owners);
    connections<MIB_UDP6TABLE_OWNER_PID, false, AF_INET6>(s, owners);
  }
  return s;
}
}  // namespace terminal_activity
