// A pixel buffer with the few shapes the interface needs.
#pragma once
#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

namespace axtui {

struct Rect {
  float x = 0, y = 0, w = 0, h = 0;
  bool contains(float px, float py) const { return px >= x && px < x + w && py >= y && py < y + h; }
  float right() const { return x + w; }
  float bottom() const { return y + h; }
};

struct Color {
  uint8_t r = 0, g = 0, b = 0;
  float a = 1;
  Color alpha(float k) const { return {r, g, b, a * k}; }
};
constexpr Color rgb(uint32_t hex) {
  return {static_cast<uint8_t>(hex >> 16), static_cast<uint8_t>(hex >> 8), static_cast<uint8_t>(hex), 1};
}
Color mix(Color a, Color b, float t);

struct Glyph {
  int w = 0, h = 0, left = 0, top = 0;  // top is above the baseline
  bool color = false;                   // RGBA, such as an emoji, instead of coverage
  std::vector<uint8_t> data;
};

class Canvas {
 public:
  Canvas() = default;
  Canvas(int w, int h) { resize(w, h); }
  void resize(int w, int h);
  int width() const { return w_; }
  int height() const { return h_; }
  // The canvas is opaque. Source images and colour glyphs still carry alpha.
  static constexpr int channels = 3;  // packed RGB
  const uint8_t* data() const { return px_.data(); }
  const uint8_t* row(int y) const { return px_.data() + static_cast<size_t>(y) * w_ * channels; }

  void clear(Color c);
  void clear(Rect r, Color c);
  void pixel(int x, int y, Color c);
  void rect(Rect r, Color c, float radius = 0);
  void border(Rect r, Color c, float radius, float thickness);
  void line(float x0, float y0, float x1, float y1, float thickness, Color c);  // with round ends
  // Fills between a line, whose points go left to right, and `base` below it.
  void area(const std::vector<std::pair<float, float>>& points, float base, Color top, Color bottom);
  void glyph(const Glyph& g, int x, int baseline, Color c);

  // Limits drawing to `r` within the current limit, until pop_clip().
  void push_clip(Rect r);
  void pop_clip() {
    if (clips_.empty()) return;
    clip_ = clips_.back();
    clips_.pop_back();
  }
  bool clipped_out(Rect r) const;

 private:
  struct Clip { int x0, y0, x1, y1; };
  void blend(uint8_t* p, Color c, float a) {
    int k = static_cast<int>(a * 256 + 0.5f);
    p[0] = static_cast<uint8_t>(p[0] + ((c.r - p[0]) * k) / 256);
    p[1] = static_cast<uint8_t>(p[1] + ((c.g - p[1]) * k) / 256);
    p[2] = static_cast<uint8_t>(p[2] + ((c.b - p[2]) * k) / 256);
  }
  void rounded(Rect r, Color c, float radius, float thickness);
  void span(int x0, int x1, int y, Color c);

  int w_ = 0, h_ = 0;
  std::vector<uint8_t> px_;
  Clip clip_{0, 0, 0, 0};
  std::vector<Clip> clips_;
};

}
