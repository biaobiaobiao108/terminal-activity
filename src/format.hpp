// Human-readable number formatting.
#pragma once
#include <cstdint>
#include <string>
#include <optional>

namespace terminal_activity {

std::string temperature_text(std::optional<double> value);

// A printf with one number, such as "%.1f".
std::string printf_text(const char* format, double value);

// Bytes; pass base 1024 for memory and use the default 1000 for transfer rates.
std::string size_text(double bytes, double base = 1000);

// Big counts, such as cycles: 4.2G
std::string count_text(double n);

// A fraction, as a percentage: 0.37 is 37%
std::string percent_text(double fraction);

// Replaces control characters (including DEL and C1 controls) with '?', for
// text that came from other processes and may be printed to a terminal.
std::string sanitize_name(std::string_view s);

// Seconds, as the time since boot: 3d 4h, 4h 12m or 12m
std::string uptime_text(uint64_t seconds);

}
