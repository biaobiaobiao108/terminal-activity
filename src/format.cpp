#include "format.hpp"

#include <cstdio>

namespace terminal_activity {

std::string temperature_text(std::optional<double> value) {
  return value ? printf_text("%.0f", *value) + "°C" : "—";
}


std::string printf_text(const char* format, double value) {
  char buf[64];
  std::snprintf(buf, sizeof buf, format, value);
  return buf;
}

std::string size_text(double bytes, double base) {
  static const char* const units[] = {"B", "KB", "MB", "GB", "TB"};
  int u = 0;
  while (bytes >= base && u < 4) {
    bytes /= base;
    ++u;
  }
  if (u == 0) return printf_text("%.0f B", bytes);
  return bytes < 10 ? printf_text("%.1f", bytes) + " " + units[u] : printf_text("%.0f", bytes) + " " + units[u];
}

std::string count_text(double n) {
  static const char* const units[] = {"", "k", "M", "G", "T"};
  int u = 0;
  while (n >= 1000 && u < 4) {
    n /= 1000;
    ++u;
  }
  return (n < 10 && u > 0 ? printf_text("%.1f", n) : printf_text("%.0f", n)) + units[u];
}

std::string percent_text(double fraction) { return printf_text("%.0f%%", fraction * 100); }

std::string uptime_text(uint64_t s) {
  const uint64_t days = s / 86400, hours = s / 3600 % 24, minutes = s / 60 % 60;
  if (days) return std::to_string(days) + "d " + std::to_string(hours) + "h";
  if (hours) return std::to_string(hours) + "h " + std::to_string(minutes) + "m";
  return std::to_string(minutes) + "m";
}

}
