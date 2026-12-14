// A small semantic palette made from the terminal's colors, with readable chip ink.
#pragma once
#include <array>
#include <cmath>
#include "axtui/theme.hpp"

namespace terminal_activity {

inline double luminance(axtui::Color c) {
  static const auto linear = [] {
    std::array<double, 256> values{};
    for (size_t i = 0; i < values.size(); ++i) {
      const double v = static_cast<double>(i) / 255;
      values[i] = v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
    }
    return values;
  }();
  return 0.2126 * linear[c.r] + 0.7152 * linear[c.g] + 0.0722 * linear[c.b];
}
inline double contrast(axtui::Color a, axtui::Color b) {
  const double x = luminance(a), y = luminance(b);
  return (std::max(x, y) + 0.05) / (std::min(x, y) + 0.05);
}
inline axtui::Color readable(axtui::Color c, axtui::Color bg, axtui::Color fg) {
  for (int i = 0; i < 10 && contrast(c, bg) < 3; ++i) c = axtui::mix(c, fg, 0.15f);
  return c;
}
inline axtui::Color ink_for(axtui::Color fill) {
  const auto black = axtui::rgb(0x000000), white = axtui::rgb(0xffffff);
  return contrast(fill, black) >= contrast(fill, white) ? black : white;
}
struct Palette {
  axtui::Color coral, maroon, salmon, cream, cyan, dim, grey;
  explicit Palette(const axtui::Theme& t)
      : coral(readable(t.red, t.bg, t.fg)), maroon(readable(t.violet, t.bg, t.fg)),
        salmon(readable(t.amber, t.bg, t.fg)), cream(readable(t.green, t.bg, t.fg)),
        cyan(readable(t.cyan, t.bg, t.fg)), dim(axtui::mix(t.bg, t.fg, 0.14f)),
        grey(readable(t.faint, dim, t.fg)) {}
};
}
