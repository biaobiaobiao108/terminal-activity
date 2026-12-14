// A rounded tile with a short label; the wall's visual unit.
#pragma once
#include <string>
#include <string_view>

#include "axtui/canvas.hpp"
#include "axtui/node.hpp"

namespace terminal_activity {

struct Chip {
  std::string label;
  axtui::Color fill, ink;
};

// Draws `c` into `r`, clipping its centered label.
void draw_chip(axtui::Paint& p, axtui::Rect r, const Chip& c, float radius);

// The wall selects a fitting label and already knows its display width.
void draw_chip_label(axtui::Paint& p, axtui::Rect r, std::string_view label, int cols, axtui::Color ink);

// Fits `s` to at most `cols` display columns without splitting characters.
std::string fit_label(const std::string& s, int cols);

}
