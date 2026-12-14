#include "temperature.hpp"
#ifdef __APPLE__
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#endif
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

namespace terminal_activity {
namespace {
constexpr uint32_t fourcc(char a, char b, char c, char d) {
  return (static_cast<uint32_t>(a) << 24) | (static_cast<uint32_t>(b) << 16) |
         (static_cast<uint32_t>(c) << 8) | static_cast<uint32_t>(d);
}
#ifdef __APPLE__
struct Version { uint8_t major, minor, build, reserved; uint16_t release; };
struct PowerLimit { uint16_t version, length; uint32_t cpu, gpu, memory; };
struct KeyInfo { uint32_t size, type; uint8_t attributes; };
struct Param {
  uint32_t key;
  Version version;
  PowerLimit power;
  KeyInfo info;
  uint8_t result, status, command;
  uint32_t index;
  uint8_t bytes[32];
};
static_assert(sizeof(Param) == 80, "Unexpected AppleSMC structure layout");

struct Sensor { uint32_t key; KeyInfo info; bool cpu; };
class SmcReader {
 public:
  ~SmcReader() { if (connection_) IOServiceClose(connection_); }
  Temperatures read(const std::atomic<bool>* stop) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_) initialize(stop);
    cpu_.clear();
    gpu_.clear();
    for (const Sensor& sensor : sensors_) {
      Param in{}, out{};
      in.key = sensor.key; in.info = sensor.info; in.command = 5;
      if (!call(in, out)) continue;
      auto value = decode_temperature(sensor.info.type, out.bytes, sensor.info.size);
      if (value) (sensor.cpu ? cpu_ : gpu_).push_back(*value);
    }
#if defined(__arm64__)
    constexpr bool reject_sentinel = true;
#else
    constexpr bool reject_sentinel = false;
#endif
    return {mean_temperatures(cpu_, reject_sentinel), mean_temperatures(gpu_, reject_sentinel)};
  }
 private:
  bool call(const Param& in, Param& out) {
    size_t size = sizeof out;
    return connection_ && IOConnectCallStructMethod(connection_, 2, &in, sizeof in, &out, &size) == KERN_SUCCESS &&
           size == sizeof out && out.result == 0;
  }
  bool info(uint32_t key, KeyInfo& result) {
    Param in{}, out{}; in.key = key; in.command = 9;
    if (!call(in, out) || out.info.size == 0 || out.info.size > 32) return false;
    result = out.info; return true;
  }
  void add(uint32_t key, bool cpu) {
    KeyInfo k{};
    if (!info(key, k)) return;
    if (k.type == fourcc('f','l','t',' ') || k.type == fourcc('s','p','7','8')) sensors_.push_back({key, k, cpu});
  }
  void initialize([[maybe_unused]] const std::atomic<bool>* stop) {
    initialized_ = true;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSMC"));
    if (!service) return;
    const kern_return_t result = IOServiceOpen(service, mach_task_self(), 0, &connection_);
    IOObjectRelease(service);
    if (result != KERN_SUCCESS) { connection_ = 0; return; }
#if defined(__arm64__)
    KeyInfo count_info{};
    Param in{}, out{};
    in.key = fourcc('#','K','E','Y');
    if (!info(in.key, count_info) || count_info.size != 4) return;
    in.info = count_info; in.command = 5;
    if (!call(in, out)) return;
    const uint32_t count = (static_cast<uint32_t>(out.bytes[0]) << 24) | (static_cast<uint32_t>(out.bytes[1]) << 16) |
                           (static_cast<uint32_t>(out.bytes[2]) << 8) | out.bytes[3];
    if (count > 16384) return;
    for (uint32_t i = 0; i < count; ++i) {
      if (stop && stop->load()) {
        sensors_.clear();
        IOServiceClose(connection_);
        connection_ = 0;
        initialized_ = false;
        return;
      }
      Param query{}, key{}; query.command = 8; query.index = i;
      if (!call(query, key)) continue;
      const char a = static_cast<char>(key.key >> 24), b = static_cast<char>(key.key >> 16);
      if (a == 'T' && (b == 'p' || b == 'e' || b == 'g')) add(key.key, b != 'g');
    }
#else
    // Intel's CPU/GPU die keys, falling back to proximity sensors when absent.
    add(fourcc('T','C','0','D'), true);
    if (sensors_.empty()) add(fourcc('T','C','0','P'), true);
    const size_t n = sensors_.size();
    add(fourcc('T','G','0','D'), false);
    if (sensors_.size() == n) add(fourcc('T','G','0','P'), false);
#endif
  }
  std::mutex mutex_;
  io_connect_t connection_ = 0;
  bool initialized_ = false;
  std::vector<Sensor> sensors_;
  std::vector<double> cpu_, gpu_;
};
#endif
}

std::optional<double> decode_temperature(uint32_t type, const uint8_t* bytes, uint32_t size) {
  if (!bytes) return {};
  if (type == fourcc('f','l','t',' ') && size == 4) {
    float f; std::memcpy(&f, bytes, sizeof f);
    if (std::isfinite(f)) return static_cast<double>(f);
  } else if (type == fourcc('s','p','7','8') && size == 2) {
    const uint16_t bits = (static_cast<uint16_t>(bytes[0]) << 8) | bytes[1];
    return static_cast<double>(static_cast<int16_t>(bits)) / 256.0;
  }
  return {};
}
std::optional<double> mean_temperatures(const std::vector<double>& values, bool reject_sentinel) {
  double sum = 0; size_t count = 0;
  for (double value : values) {
    if (!std::isfinite(value) || value < 15 || value > 120 || (reject_sentinel && std::fabs(value - 40) < 0.0001)) continue;
    sum += value; ++count;
  }
  return count ? std::optional<double>(sum / count) : std::nullopt;
}
#ifdef __APPLE__
Temperatures read_temperatures(const std::atomic<bool>* stop) {
  static SmcReader reader;
  return reader.read(stop);
}
#else
Temperatures read_temperatures(const std::atomic<bool>*) { return {}; }
#endif
}
