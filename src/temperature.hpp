#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <optional>
#include <vector>

namespace terminal_activity {
struct Temperatures {
  std::optional<double> cpu_c, gpu_c;
};
// Returns a mean of readable core/die sensors. Missing sensors stay unavailable, including
// on platforms without a sensor backend.
Temperatures read_temperatures(const std::atomic<bool>* stop = nullptr);
// SMC flt and sp78 decoders are exposed separately for deterministic tests.
std::optional<double> decode_temperature(uint32_t type, const uint8_t* bytes, uint32_t size);
std::optional<double> mean_temperatures(const std::vector<double>& values, bool reject_sentinel);
}
