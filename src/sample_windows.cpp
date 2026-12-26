#include "sample.hpp"
#include "format.hpp"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <tlhelp32.h>
#include <winternl.h>
#include <bit>
#include <cstddef>
#include <cstring>
#include <psapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <chrono>
#include <ctime>
#include <algorithm>
#include <cstdlib>
#include <cwchar>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace terminal_activity {
namespace {
std::string utf8(const wchar_t* s, int length = -1) {
  int n = WideCharToMultiByte(CP_UTF8, 0, s, length, nullptr, 0, nullptr, nullptr);
  if (n <= 0) return {};
  std::string out(n, 0);
  WideCharToMultiByte(CP_UTF8, 0, s, length, out.data(), n, nullptr, nullptr);
  if (length < 0) out.pop_back();
  return out;
}

// GPU temperature via the vendor's user-mode library, loaded at runtime so
// the binary stays dependency-free on machines without that driver.
// AMD: ADL2 PMLog edge temperature (sensor 8).
// NVIDIA: NVML (nvmlDeviceGetTemperature, sensor 0 = GPU core). The DLL is
// not in System32 on consumer installs; it lives under
// Program Files\NVIDIA Corporation\NVSMI\nvml.dll.
// Intel: IGCL (igcl64.dll), ctlTemperatureGetState on a GPU-type sensor.
struct GpuApi {
  struct Context { void* value = nullptr; };
  using Create = int (*)(void* (*)(int), int, Context*);
  using Destroy = int (*)(Context);
  using Count = int (*)(Context, int*);
  using QueryLog = int (*)(Context, int, void*);
  struct Sensor { int supported, value; };
  struct PmLog { int size; Sensor sensors[256]; };
  HMODULE lib = nullptr;
  Context context{};
  Count count = nullptr;
  QueryLog query = nullptr;
  bool ready = false;

  GpuApi() {
    lib = LoadLibraryExW(L"atiadlxx.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!lib) lib = LoadLibraryExW(L"atiadlxy.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!lib) return;
    const auto addr = [this](const char* name) { return GetProcAddress(lib, name); };
    const auto create = std::bit_cast<Create>(addr("ADL2_Main_Control_Create"));
    const auto destroy = std::bit_cast<Destroy>(addr("ADL2_Main_Control_Destroy"));
    count = std::bit_cast<Count>(addr("ADL2_Adapter_NumberOfAdapters_Get"));
    query = std::bit_cast<QueryLog>(addr("ADL2_New_QueryPMLogData_Get"));
    if (!create || !destroy || !count || !query) return;
    destroy_ = destroy;
    if (create([](int n) { return std::malloc(n); }, 1, &context) != 0) return;
    ready = true;
  }
  ~GpuApi() {
    if (ready && destroy_) destroy_(context);
    if (lib) FreeLibrary(lib);
  }
  std::optional<double> read() {
    if (!ready) return std::nullopt;
    int adapters = 0;
    if (count(context, &adapters) != 0 || adapters <= 0) return std::nullopt;
    for (int a = 0; a < adapters; ++a) {
      PmLog log{};
      log.size = sizeof log;
      if (query(context, a, &log) != 0) continue;
      const Sensor& edge = log.sensors[8];  // ADL_PMLOG_TEMPERATURE_EDGE
      if (edge.supported && edge.value > 0) return static_cast<double>(edge.value);
    }
    return std::nullopt;
  }

 private:
  Destroy destroy_ = nullptr;
};

struct NvmlApi {
  using Init = int (*)();
  using Shutdown = int (*)();
  using Handle = void*;
  using ByIndex = int (*)(unsigned, Handle*);
  using TempGet = int (*)(Handle, int, unsigned*);
  HMODULE lib = nullptr;
  Shutdown shutdown_ = nullptr;
  ByIndex by_index = nullptr;
  TempGet temp_get = nullptr;
  bool ready = false;

  static HMODULE load() {
    if (HMODULE m = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) return m;
    wchar_t dir[MAX_PATH]{};
    const UINT n = GetEnvironmentVariableW(L"ProgramFiles", dir, MAX_PATH);
    if (n && n < MAX_PATH) {
      std::wstring path = std::wstring(dir, n) + L"\\NVIDIA Corporation\\NVSMI\\nvml.dll";
      if (HMODULE m = LoadLibraryW(path.c_str())) return m;
    }
    return nullptr;
  }

  NvmlApi() {
    lib = load();
    if (!lib) return;
    const auto addr = [this](const char* name) { return GetProcAddress(lib, name); };
    const auto init = std::bit_cast<Init>(addr("nvmlInit_v2"));
    shutdown_ = std::bit_cast<Shutdown>(addr("nvmlShutdown"));
    by_index = std::bit_cast<ByIndex>(addr("nvmlDeviceGetHandleByIndex_v2"));
    temp_get = std::bit_cast<TempGet>(addr("nvmlDeviceGetTemperature"));
    if (!init || !shutdown_ || !by_index || !temp_get) return;
    if (init() != 0) return;
    ready = true;
  }
  ~NvmlApi() {
    if (ready && shutdown_) shutdown_();
    if (lib) FreeLibrary(lib);
  }
  std::optional<double> read() {
    if (!ready) return std::nullopt;
    Handle device = nullptr;
    if (by_index(0, &device) != 0 || !device) return std::nullopt;
    unsigned celsius = 0;
    if (temp_get(device, 0, &celsius) != 0) return std::nullopt;  // sensor 0 = GPU
    return static_cast<double>(celsius);
  }
};

struct IntelApi {
  using Result = int32_t;
  using ApiHandle = void*;
  using AdapterHandle = void*;
  using TempHandle = void*;
  using Init = Result (*)(void*, ApiHandle*);
  using Close = Result (*)(ApiHandle);
  using EnumDevices = Result (*)(ApiHandle, uint32_t*, AdapterHandle*);
  using EnumTemps = Result (*)(AdapterHandle, uint32_t*, TempHandle*);
  using GetProps = Result (*)(TempHandle, void*);
  using GetState = Result (*)(TempHandle, double*);
  struct InitArgs {
    uint32_t size;
    uint8_t version;
    uint8_t pad[3]{};
    uint32_t app_version;   // CTL_MAKE_VERSION(1, 1)
    uint32_t flags;         // CTL_INIT_FLAG_USE_LEVEL_ZERO (telemetry needs it)
    uint32_t supported;
    uint8_t uid[16]{};
  };
  struct TempProps {
    uint32_t size;
    uint8_t version;
    uint8_t pad[3]{};
    int32_t type;           // 1 = CTL_TEMP_SENSORS_GPU, 0 = global
    double max_temperature;
  };
  HMODULE lib = nullptr;
  Close close_ = nullptr;
  EnumDevices enum_devices = nullptr;
  EnumTemps enum_temps = nullptr;
  GetProps get_props = nullptr;
  GetState get_state = nullptr;
  ApiHandle api = nullptr;
  bool ready = false;

  IntelApi() {
    lib = LoadLibraryExW(L"igcl64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!lib) return;
    const auto addr = [this](const char* name) { return GetProcAddress(lib, name); };
    const auto init = std::bit_cast<Init>(addr("ctlInit"));
    close_ = std::bit_cast<Close>(addr("ctlClose"));
    enum_devices = std::bit_cast<EnumDevices>(addr("ctlEnumerateDevices"));
    enum_temps = std::bit_cast<EnumTemps>(addr("ctlEnumTemperatureSensors"));
    get_props = std::bit_cast<GetProps>(addr("ctlTemperatureGetProperties"));
    get_state = std::bit_cast<GetState>(addr("ctlTemperatureGetState"));
    if (!init || !close_ || !enum_devices || !enum_temps || !get_props || !get_state) return;
    InitArgs args{};
    args.size = sizeof args;
    args.app_version = (1u << 16) | 1u;
    args.flags = 1;
    if (init(&args, &api) != 0) return;
    ready = true;
  }
  ~IntelApi() {
    if (ready && close_) close_(api);
    if (lib) FreeLibrary(lib);
  }
  std::optional<double> read() {
    if (!ready) return std::nullopt;
    uint32_t devices = 0;
    if (enum_devices(api, &devices, nullptr) != 0 || !devices) return std::nullopt;
    std::vector<AdapterHandle> adapters(devices);
    if (enum_devices(api, &devices, adapters.data()) != 0) return std::nullopt;
    for (AdapterHandle adapter : adapters) {
      uint32_t sensors = 0;
      if (enum_temps(adapter, &sensors, nullptr) != 0 || !sensors) continue;
      std::vector<TempHandle> handles(sensors);
      if (enum_temps(adapter, &sensors, handles.data()) != 0) continue;
      for (TempHandle handle : handles) {
        TempProps props{};
        props.size = sizeof props;
        if (get_props(handle, &props) != 0 || props.type != 1) continue;  // GPU sensors only
        double celsius = 0;
        if (get_state(handle, &celsius) == 0 && celsius > 0) return celsius;
      }
    }
    return std::nullopt;
  }
};

std::optional<double> gpu_temperature() {
  static thread_local GpuApi amd;
  if (auto v = amd.read()) return v;
  static thread_local NvmlApi nvidia;
  if (auto v = nvidia.read()) return v;
  static thread_local IntelApi intel;
  return intel.read();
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
  return sanitize_name(model);
}

struct ProcessorQuery {
  PDH_HQUERY query{};
  PDH_HCOUNTER counter{}, reads{}, writes{};
  bool disks = false;
  // Wall-clock stamp of the last successful collect, shared by every instance
  // (SecondValue is that stamp in disguise, not a per-core duration).
  int64_t last_stamp = 0;
  // Per-instance previous idle reading and computed busy counter, by instance name.
  // Parallel to `order`: PDH array index per core, in numeric order. Parsing
  // instance names only happens when the instance set first appears.
  std::vector<uint32_t> order;
  std::vector<int64_t> prev_idle;
  std::vector<uint64_t> busy;
  uint32_t total = 0;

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
  static thread_local ProcessorQuery counters;
  auto& counter = counters.counter;
  auto& disks = counters.disks;
  auto& reads = counters.reads;
  auto& writes = counters.writes;
  if (counters.query && !PdhCollectQueryData(counters.query)) {
    PDH_RAW_COUNTER read{}, write{};
    if (disks && !PdhGetRawCounterValue(reads, nullptr, &read) && !PdhGetRawCounterValue(writes, nullptr, &write)) {
      s.has_disk_totals = true;
      s.disk_read = read.FirstValue;
      s.disk_write = write.FirstValue;
    }
    if (!counter) {
      s.logical_cpus = static_cast<int>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
      return;
    }
    static thread_local std::vector<BYTE> data;
    DWORD bytes = static_cast<DWORD>(data.size()), n = 0;
    for (;;) {
      auto items = reinterpret_cast<PDH_RAW_COUNTER_ITEM_W*>(data.data());
      const auto status = PdhGetRawCounterArrayW(counter, &bytes, &n, items);
      if (status == static_cast<PDH_STATUS>(PDH_MORE_DATA) && bytes > data.size()) {
        data.resize(bytes);
        continue;
      }
      if (status != ERROR_SUCCESS) break;
      auto& items_now = items;
      if (!counters.order.empty() && counters.total == n) {
        const int64_t stamp = n ? items_now[n - 1].RawValue.SecondValue : 0;
        if (stamp > 0) {
          const uint64_t elapsed = counters.last_stamp > 0 && stamp > counters.last_stamp
                                       ? static_cast<uint64_t>(stamp - counters.last_stamp) : 0;
          s.cores.reserve(counters.order.size());
          for (size_t k = 0; k < counters.order.size(); ++k) {
            const int64_t idle = items_now[counters.order[k]].RawValue.FirstValue;
            Core core;
            core.idle = static_cast<uint32_t>(idle / 1000);
            if (elapsed > 0 && idle >= counters.prev_idle[k]) {
              const uint64_t delta = static_cast<uint64_t>(idle - counters.prev_idle[k]);
              counters.busy[k] += delta < elapsed ? elapsed - delta : 0;
            }
            core.system = static_cast<uint32_t>(counters.busy[k] / 1000);
            counters.prev_idle[k] = idle;
            s.cores.push_back(core);
          }
          counters.last_stamp = stamp;
        }
      } else {
        struct Row { uint32_t index; int group, number; int64_t idle; };
        std::vector<Row> rows;
        rows.reserve(n);
        int64_t stamp = 0;
        for (DWORD i = 0; i < n; ++i) {
          stamp = items_now[i].RawValue.SecondValue;
          if (wcsstr(items_now[i].szName, L"_Total")) continue;
          const auto& c = items_now[i].RawValue;
          // Instance names look like "0,11" (group,number); keep the numeric order.
          int group = 0, number = 0;
          const wchar_t* name = items_now[i].szName;
          const wchar_t* comma = wcschr(name, L',');
          if (comma) {
            group = static_cast<int>(std::wcstol(name, nullptr, 10));
            number = static_cast<int>(std::wcstol(comma + 1, nullptr, 10));
          }
          rows.push_back({i, group, number, c.FirstValue});
        }
        std::ranges::sort(rows, [](const Row& a, const Row& b) {
          return a.group != b.group ? a.group < b.group : a.number < b.number;
        });
        const bool same_cores = counters.prev_idle.size() == rows.size();
        std::vector<int64_t> old_prev = same_cores ? counters.prev_idle : std::vector<int64_t>{};
        std::vector<uint64_t> old_busy = same_cores ? counters.busy : std::vector<uint64_t>{};
        counters.order.clear();
        counters.prev_idle.clear();
        counters.busy.reserve(rows.size());
        counters.order.reserve(rows.size());
        counters.prev_idle.reserve(rows.size());
        for (const Row& row : rows) {
          counters.order.push_back(row.index);
          counters.prev_idle.push_back(row.idle);
        }
        counters.total = n;
        if (stamp > 0) {
          const uint64_t elapsed = counters.last_stamp > 0 && stamp > counters.last_stamp
                                       ? static_cast<uint64_t>(stamp - counters.last_stamp) : 0;
          s.cores.reserve(rows.size());
          for (size_t k = 0; k < rows.size(); ++k) {
            uint64_t busy = same_cores ? old_busy[k] : 0;
            // A rebuilt instance set keeps each core's balance when the count is unchanged.
            if (same_cores && elapsed > 0 && rows[k].idle >= old_prev[k]) {
              const uint64_t delta = static_cast<uint64_t>(rows[k].idle - old_prev[k]);
              busy += delta < elapsed ? elapsed - delta : 0;
            }
            counters.busy.push_back(busy);
            Core core;
            core.idle = static_cast<uint32_t>(rows[k].idle / 1000);
            core.system = static_cast<uint32_t>(busy / 1000);
            s.cores.push_back(core);
          }
          counters.last_stamp = stamp;
        }
      }
      break;
    }
  }
  // A failed PDH collect leaves cores empty for this sample; keep the real count
  // so collect() does not treat a transient counter failure as fatal.
  s.logical_cpus = s.cores.empty() ? static_cast<int>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS))
                                   : static_cast<int>(s.cores.size());
}

// Windows 10+ x64 SystemProcessInformation prefix. SDK headers hide some
// counters, so validate the layout against our own process before using it.
struct ProcessRecord {
  ULONG next, threads;
  uint64_t private_ws, faults_and_watermark, cycles, created, user, kernel;
  UNICODE_STRING name;
  LONG priority;
  HANDLE pid, parent;
  ULONG handles, session;
  SIZE_T key, peak_virtual, virtual_size;
  ULONG faults;
  SIZE_T peak_ws, working_set;
};
static_assert(offsetof(ProcessRecord, cycles) == 24 && offsetof(ProcessRecord, working_set) == 144);

struct CachedProcess {
  uint64_t started = 0;
  int ppid = 0;
  uint64_t last_seen = 0;
  std::string name;
};

bool process_snapshot(Snapshot& s) {
  static const auto query = std::bit_cast<decltype(&NtQuerySystemInformation)>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation"));
  if (!query) return false;
  static thread_local std::vector<BYTE> data;
  ULONG used = 0;
  for (;;) {
    const auto status = query(SystemProcessInformation, data.data(), static_cast<ULONG>(data.size()), &used);
    if (status >= 0) break;
    if (status != static_cast<NTSTATUS>(0xc0000004) || used <= data.size() || used > MAXDWORD - 65536) return false;
    data.resize(used + 65536);
  }
  if (used > data.size()) return false;
  const auto base = reinterpret_cast<uintptr_t>(data.data());
  const DWORD self = GetCurrentProcessId();
  static thread_local std::unordered_map<int, CachedProcess> names;
  static thread_local uint64_t generation = 0;
  static thread_local ULONGLONG next_cleanup = 0;
  ++generation;
  bool verified = false;
  for (size_t offset = 0;;) {
    if (used - offset < sizeof(ProcessRecord)) return false;
    ProcessRecord row;
    std::memcpy(&row, data.data() + offset, sizeof row);
    if (row.pid) {
      const auto address = reinterpret_cast<uintptr_t>(row.name.Buffer);
      if (!row.name.Length || row.name.Length % 2 || address % alignof(wchar_t) ||
          address < base || address + row.name.Length < address || address + row.name.Length > base + used)
        return false;
      Process p;
      p.pid = static_cast<int>(reinterpret_cast<uintptr_t>(row.pid));
      p.started = row.created;
      const int ppid = static_cast<int>(reinterpret_cast<uintptr_t>(row.parent));
      auto cached = names.find(p.pid);
      if (cached != names.end() && cached->second.started == row.created) {
        cached->second.last_seen = generation;
        p.ppid = cached->second.ppid;
        p.name = cached->second.name;
        sampling_metrics().process_metadata_cache_hits.fetch_add(1, std::memory_order_relaxed);
      } else {
        std::string name = sanitize_name(utf8(row.name.Buffer, row.name.Length / sizeof(wchar_t)));
        sampling_metrics().process_metadata_reads.fetch_add(1, std::memory_order_relaxed);
        if (cached == names.end()) {
          cached = names.emplace(p.pid, CachedProcess{row.created, ppid, generation, std::move(name)}).first;
        } else {
          cached->second = CachedProcess{row.created, ppid, generation, std::move(name)};
        }
        p.ppid = ppid;
        p.name = cached->second.name;
      }
      p.cpu_ns = (row.user + row.kernel) * 100;
      p.cycles = row.cycles;
      p.footprint = p.resident = row.working_set;
      p.has_memory = p.has_cpu = true;
      if (static_cast<DWORD>(p.pid) == self) {
        FILETIME created, exited, kernel, user;
        verified = GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user) &&
                   ticks(created) == row.created && row.working_set && row.cycles;
      }
      s.processes.push_back(std::move(p));
    }
    if (!row.next) break;
    if (row.next < sizeof(ProcessRecord) || row.next % alignof(ProcessRecord) || row.next > used - offset) return false;
    offset += row.next;
  }
  const ULONGLONG now = GetTickCount64();
  if (now >= next_cleanup) {
    std::erase_if(names, [&](const auto& pair) { return pair.second.last_seen != generation; });
    next_cleanup = now + 30000;
  }
  return verified;
}

void processes(Snapshot& s) {
  sampling_metrics().process_batches.fetch_add(1, std::memory_order_relaxed);
  if (process_snapshot(s)) return;
  s.processes.clear();
  HANDLE list = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (list == INVALID_HANDLE_VALUE) return;
  PROCESSENTRY32W pe{};
  pe.dwSize = sizeof pe;
  for (BOOL more = Process32FirstW(list, &pe); more; more = Process32NextW(list, &pe)) {
    if (!pe.th32ProcessID) continue;
    Process p;
    p.pid = pe.th32ProcessID;
    p.ppid = pe.th32ParentProcessID;
    p.name = sanitize_name(utf8(pe.szExeFile));
    sampling_metrics().process_metadata_reads.fetch_add(1, std::memory_order_relaxed);
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p.pid);
    sampling_metrics().windows_process_opens.fetch_add(1, std::memory_order_relaxed);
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
void connections(ConnectionSample& out, const std::unordered_map<int, const Process*>& owners,
                 std::unordered_map<ProcessId, int, ProcessIdHash>& counts) {
  auto query = [](void* data, DWORD* bytes) {
    if constexpr (tcp)
      return GetExtendedTcpTable(data, bytes, FALSE, af, TCP_TABLE_OWNER_PID_ALL, 0);
    else
      return GetExtendedUdpTable(data, bytes, FALSE, af, UDP_TABLE_OWNER_PID, 0);
  };
  static thread_local std::vector<BYTE> data;
  sampling_metrics().windows_connection_queries.fetch_add(1, std::memory_order_relaxed);
  DWORD bytes = static_cast<DWORD>(data.size());
  for (;;) {
    const DWORD status = query(data.data(), &bytes);
    if (status == NO_ERROR) break;
    if (status != ERROR_INSUFFICIENT_BUFFER || bytes <= data.size() || bytes > MAXDWORD - 4096) return;
    data.resize(bytes + 4096);
    bytes = static_cast<DWORD>(data.size());
  }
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
      ++counts[{it->second->pid, it->second->started}];
    }
    out.connections.push_back(std::move(c));
  }
}
}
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

Temperatures sample_temperatures(const std::atomic<bool>*) {
  sampling_metrics().temperature_polls.fetch_add(1, std::memory_order_relaxed);
  Temperatures temperatures;
  // CPU die temperature has no user-mode API on Windows; only the GPU edge
  // temperature is readable via the vendor libraries. Missing stays unavailable.
  temperatures.gpu_c = gpu_temperature();
  return temperatures;
}

namespace {

void read_interfaces(Snapshot& s, const std::atomic<bool>* stop) {
  static thread_local std::vector<MIB_IF_ROW2> rows;
  static thread_local ULONGLONG refresh_at = 0;
  static thread_local bool refresh = true;
  auto enumerate = [&](const std::atomic<bool>* stop) {
    SamplingMetrics& metrics = sampling_metrics();
    metrics.windows_interface_queries.fetch_add(1, std::memory_order_relaxed);
    MIB_IF_TABLE2* table = nullptr;
    if (GetIfTable2(&table) != NO_ERROR || !table) return false;
    rows.clear();
    rows.reserve(table->NumEntries);
    for (ULONG i = 0; i < table->NumEntries; ++i) {
      if (stop && stop->load()) break;
      const auto& row = table->Table[i];
      if (row.InterfaceAndOperStatusFlags.FilterInterface ||
          (row.Type == IF_TYPE_PROP_VIRTUAL && row.InterfaceAndOperStatusFlags.EndPointInterface))
        continue;
      rows.push_back(row);
    }
    FreeMibTable(table);
    refresh_at = GetTickCount64() + 30000;
    return true;
  };
  if (rows.empty() || refresh || GetTickCount64() >= refresh_at) refresh = !enumerate(stop);
  if (!refresh) {
    for (MIB_IF_ROW2& row : rows) {
      if (stop && stop->load()) return;
      sampling_metrics().windows_interface_updates.fetch_add(1, std::memory_order_relaxed);
      if (GetIfEntry2(&row) != NO_ERROR) {
        refresh = true;
        break;
      }
    }
    if (refresh) refresh = !enumerate(stop);
  }
  if (refresh) return;
  for (const MIB_IF_ROW2& row : rows) {
    s.interfaces.push_back({sanitize_name(utf8(row.Alias)), row.OperStatus == IfOperStatusUp,
                            row.Type == IF_TYPE_SOFTWARE_LOOPBACK, row.InOctets, row.OutOctets});
  }
}

}

Snapshot sample_fast(bool network, const std::atomic<bool>* stop) {
  sampling_metrics().fast_calls.fetch_add(1, std::memory_order_relaxed);
  Snapshot s;
  s.network_enabled = network;
  s.uptime_s = GetTickCount64() / 1000;
  s.boot_time = std::time(nullptr) - s.uptime_s;
  s.load1 = -1;
  static const auto model = processor_name();
  s.cpu_model = model;
  processors(s);
  // Counter registration on the first call can take longer than a sample interval.
  s.at = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
  MEMORYSTATUSEX m{};
  m.dwLength = sizeof m;
  if (!GlobalMemoryStatusEx(&m) || !s.logical_cpus)
    throw std::runtime_error("cannot read CPU or physical memory counters");
  s.memory.total = m.ullTotalPhys;
  s.memory.used = m.ullTotalPhys - m.ullAvailPhys;
  processes(s);
  read_interfaces(s, stop);
  return s;
}

ConnectionSample sample_connections(const std::atomic<bool>* stop) {
  sampling_metrics().connection_polls.fetch_add(1, std::memory_order_relaxed);
  ConnectionSample out;
  if (stop && stop->load()) return out;
  Snapshot snapshot;
  processes(snapshot);
  static thread_local std::unordered_map<int, const Process*> owners;
  static thread_local std::unordered_map<ProcessId, int, ProcessIdHash> counts;
  owners.clear();
  counts.clear();
  owners.reserve(snapshot.processes.size());
  counts.reserve(snapshot.processes.size());
  for (const Process& p : snapshot.processes) {
    owners.emplace(p.pid, &p);
    counts.try_emplace(ProcessId{p.pid, p.started}, 0);
  }
  connections<MIB_TCPTABLE_OWNER_PID, true, AF_INET>(out, owners, counts);
  connections<MIB_TCP6TABLE_OWNER_PID, true, AF_INET6>(out, owners, counts);
  connections<MIB_UDPTABLE_OWNER_PID, false, AF_INET>(out, owners, counts);
  connections<MIB_UDP6TABLE_OWNER_PID, false, AF_INET6>(out, owners, counts);
  out.sockets.reserve(counts.size());
  for (const auto& [id, count] : counts) out.sockets.push_back({id, count});
  out.at = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
  return out;
}

ProcessNetSample sample_process_network(const std::atomic<bool>*) {
  sampling_metrics().process_network_polls.fetch_add(1, std::memory_order_relaxed);
  return {};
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
  }
  return s;
}
}
