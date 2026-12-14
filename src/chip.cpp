#include "chip.hpp"

#include <cmath>

#include "axtui/text.hpp"

namespace terminal_activity {

void draw_chip(axtui::Paint& p, axtui::Rect r, const Chip& c, float radius) {
  p.canvas.rect(r, c.fill, radius);
  if (c.label.empty()) return;
  const float adv = p.font.advance();
  const std::string label = fit_label(c.label, static_cast<int>(r.w / adv));
  draw_chip_label(p, r, label, axtui::text_cols(label), c.ink);
}

void draw_chip_label(axtui::Paint& p, axtui::Rect r, std::string_view label, int cols, axtui::Color ink) {
  if (label.empty()) return;
  const float w = static_cast<float>(cols) * p.font.advance();
  const float x = std::round(r.x + (r.w - w) / 2);
  const float y = std::round(r.y + (r.h - p.font.line_height()) / 2);
  p.font.draw(p.canvas, label, x, y, ink);
}

std::string fit_label(const std::string& s, int cols) {
  std::string out;
  int used = 0;
  size_t i = 0;
  while (i < s.size()) {
    const axtui::Cluster c = axtui::next_cluster(s, i);
    if (used + c.cols > cols) break;
    out.append(c.bytes);
    used += c.cols;
  }
  return out;
}

}
