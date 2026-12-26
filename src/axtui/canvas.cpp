#include "axtui/canvas.hpp"

#include <cmath>
#include <cstring>

namespace axtui {

namespace {
// The first and last pixel of a range, kept within the clip. Any number is safe, because
// it's limited before it becomes an int. NaN gives an empty range.
int first_pixel(float v, int lo, int hi) {
  if (!(v < static_cast<float>(hi))) return std::max(lo, hi);
  return v <= static_cast<float>(lo) ? lo : static_cast<int>(std::floor(v));
}
int last_pixel(float v, int lo, int hi) {
  if (!(v > static_cast<float>(lo))) return lo;
  return v >= static_cast<float>(hi) ? hi : static_cast<int>(std::ceil(v));
}
}

Color mix(Color a, Color b, float t) {
  t = std::clamp(t, 0.f, 1.f);
  auto m = [&](uint8_t x, uint8_t y) { return static_cast<uint8_t>(std::lround(x + (y - x) * t)); };
  return {m(a.r, b.r), m(a.g, b.g), m(a.b, b.b), a.a + (b.a - a.a) * t};
}

void Canvas::resize(int w, int h) {
  constexpr int kMaxSide = 8192;
  constexpr int64_t kMaxPixels = 16'000'000;
  w_ = std::clamp(w, 1, kMaxSide);
  h_ = std::clamp(h, 1, kMaxSide);
  if (static_cast<int64_t>(w_) * h_ > kMaxPixels) {
    const double shrink = std::sqrt(static_cast<double>(kMaxPixels) / (static_cast<double>(w_) * h_));
    w_ = std::max(1, static_cast<int>(w_ * shrink));
    h_ = std::max(1, static_cast<int>(h_ * shrink));
  }
  const size_t bytes = static_cast<size_t>(w_) * h_ * channels;
  if (bytes < px_.capacity() / 2) std::vector<uint8_t>().swap(px_);
  px_.assign(bytes, 255);
  clip_ = {0, 0, w_, h_};
  clips_.clear();
}

void Canvas::clear(Color c) {
  const uint8_t one[channels] = {c.r, c.g, c.b};
  const size_t stride = static_cast<size_t>(w_) * channels;
  for (size_t i = 0; i < stride; i += channels) std::memcpy(px_.data() + i, one, channels);
  for (int y = 1; y < h_; ++y) std::memcpy(px_.data() + y * stride, px_.data(), stride);
}

void Canvas::clear(Rect r, Color c) {
  const int x0 = first_pixel(r.x, 0, w_), x1 = last_pixel(r.right(), 0, w_);
  const int y0 = first_pixel(r.y, 0, h_), y1 = last_pixel(r.bottom(), 0, h_);
  if (x0 >= x1 || y0 >= y1) return;
  const size_t stride = static_cast<size_t>(w_) * channels;
  auto* first = px_.data() + static_cast<size_t>(y0) * stride + static_cast<size_t>(x0) * channels;
  const size_t bytes = static_cast<size_t>(x1 - x0) * channels;
  for (size_t i = 0; i < bytes; i += channels) {
    first[i] = c.r;
    first[i + 1] = c.g;
    first[i + 2] = c.b;
  }
  for (int y = y0 + 1; y < y1; ++y) std::memcpy(first + (y - y0) * stride, first, bytes);
}

void Canvas::push_clip(Rect r) {
  clips_.push_back(clip_);
  const Clip c = clip_;
  clip_ = {first_pixel(r.x, c.x0, c.x1), first_pixel(r.y, c.y0, c.y1), last_pixel(r.right(), c.x0, c.x1), last_pixel(r.bottom(), c.y0, c.y1)};
  clip_.x1 = std::max(clip_.x0, clip_.x1);  // empty, if they don't overlap
  clip_.y1 = std::max(clip_.y0, clip_.y1);
}

bool Canvas::clipped_out(Rect r) const {
  return r.right() <= clip_.x0 || r.x >= clip_.x1 || r.bottom() <= clip_.y0 || r.y >= clip_.y1;
}

// Distance from the edge of a rounded rectangle gives smooth corners and borders.
void Canvas::rounded(Rect r, Color c, float radius, float thickness) {
  if (r.w <= 0 || r.h <= 0 || c.a <= 0) return;
  radius = std::min({radius, r.w / 2, r.h / 2});
  const float cx = r.x + r.w / 2, cy = r.y + r.h / 2;
  const int x0 = first_pixel(r.x, clip_.x0, clip_.x1);
  const int x1 = last_pixel(r.right(), clip_.x0, clip_.x1);
  const int y0 = first_pixel(r.y, clip_.y0, clip_.y1);
  const int y1 = last_pixel(r.bottom(), clip_.y0, clip_.y1);
  if (x0 >= x1 || y0 >= y1) return;
  const float edge = std::max(radius, thickness) + 1;
  const int middle = last_pixel(r.x + edge, x0, x1);
  const int end = first_pixel(r.right() - edge, middle, x1);
  for (int y = y0; y < y1; ++y) {
    if (thickness <= 0 && y >= r.y + radius + 1 && y + 1 <= r.bottom() - radius - 1) {
      // Between the corners, only the first and last pixels can be partly covered.
      const int a = std::clamp(first_pixel(r.x + 1.5f, x0, x1), x0, x1), b = std::clamp(last_pixel(r.right() - 2.5f, a, x1), a, x1);
      auto side = [&](int lo, int hi) {
        for (int x = lo; x < hi; ++x) {
          const float cover = std::clamp(0.5f - (std::fabs(x + 0.5f - cx) - r.w / 2), 0.f, 1.f);
          if (cover > 0) blend(px_.data() + (static_cast<size_t>(y) * w_ + x) * channels, c, cover * c.a);
        }
      };
      side(x0, a);
      side(b, x1);
      span(a, b, y, c);
      continue;
    }
    const float qy = std::fabs(y + 0.5f - cy) - (r.h / 2 - radius);
    auto coverage = [thickness](float d) {
      float cover = std::clamp(0.5f - d, 0.f, 1.f);
      if (thickness > 0) cover -= std::clamp(0.5f - d - thickness, 0.f, 1.f);
      return cover;
    };
    auto corners = [&](int lo, int hi) {
      for (int x = lo; x < hi; ++x) {
        const float qx = std::fabs(x + 0.5f - cx) - (r.w / 2 - radius);
        const float d = std::hypot(std::max(qx, 0.f), std::max(qy, 0.f)) + std::min(std::max(qx, qy), 0.f) - radius;
        const float cover = coverage(d);
        if (cover > 0) blend(px_.data() + (static_cast<size_t>(y) * w_ + x) * channels, c, cover * c.a);
      }
    };
    corners(x0, middle);
    corners(end, x1);
    // Between the corners the horizontal edge gives every pixel the same coverage.
    if (end > middle) {
      Color fill = c;
      fill.a *= coverage(qy - radius);
      if (fill.a > 0) span(middle, end, y, fill);
    }
  }
}

// A run of whole pixels. The same as blending each one, but the compiler can do many at once.
void Canvas::span(int x0, int x1, int y, Color c) {
  if (x1 <= x0) return;
  uint8_t* p = px_.data() + (static_cast<size_t>(y) * w_ + x0) * channels;
  const int k = static_cast<int>(c.a * 256 + 0.5f), n = x1 - x0;
  if (k >= 256) {
    const uint8_t one[channels] = {c.r, c.g, c.b};
    for (int i = 0; i < n; ++i) std::memcpy(p + i * channels, one, channels);
    return;
  }
  const int r = c.r, g = c.g, b = c.b;
  for (int i = 0; i < n; ++i) {
    p[i * channels] = static_cast<uint8_t>(p[i * channels] + ((r - p[i * channels]) * k) / 256);
    p[i * channels + 1] = static_cast<uint8_t>(p[i * channels + 1] + ((g - p[i * channels + 1]) * k) / 256);
    p[i * channels + 2] = static_cast<uint8_t>(p[i * channels + 2] + ((b - p[i * channels + 2]) * k) / 256);
  }
}

void Canvas::pixel(int x, int y, Color c) {
  if (c.a <= 0 || x < clip_.x0 || x >= clip_.x1 || y < clip_.y0 || y >= clip_.y1) return;
  blend(px_.data() + (static_cast<size_t>(y) * w_ + x) * channels, c, c.a);
}

void Canvas::rect(Rect r, Color c, float radius) { rounded(r, c, radius, 0); }
void Canvas::border(Rect r, Color c, float radius, float thickness) { rounded(r, c, radius, thickness); }

void Canvas::line(float ax, float ay, float bx, float by, float thickness, Color c) {
  if (!std::isfinite(ax + ay + bx + by) || thickness <= 0) return;
  const float dx = bx - ax, dy = by - ay, len = dx * dx + dy * dy, reach = thickness / 2 + 1;
  const int y0 = first_pixel(std::min(ay, by) - reach, clip_.y0, clip_.y1);
  const int y1 = last_pixel(std::max(ay, by) + reach, clip_.y0, clip_.y1);
  for (int y = y0; y < y1; ++y) {
    // Only look at the part of the line that can reach this row.
    float t0 = 0, t1 = 1;
    if (std::fabs(dy) > 1e-3f) {
      t0 = std::clamp((y - reach - ay) / dy, 0.f, 1.f);
      t1 = std::clamp((y + 1 + reach - ay) / dy, 0.f, 1.f);
    }
    const float lo = ax + dx * t0, hi = ax + dx * t1;
    const int x0 = first_pixel(std::min(lo, hi) - reach, clip_.x0, clip_.x1);
    const int x1 = last_pixel(std::max(lo, hi) + reach, clip_.x0, clip_.x1);
    for (int x = x0; x < x1; ++x) {
      const float px = x + 0.5f - ax, py = y + 0.5f - ay;
      const float t = len > 0 ? std::clamp((px * dx + py * dy) / len, 0.f, 1.f) : 0;
      const float a = std::clamp(thickness / 2 + 0.5f - std::hypot(px - dx * t, py - dy * t), 0.f, 1.f);
      if (a > 0) blend(px_.data() + (static_cast<size_t>(y) * w_ + x) * channels, c, a * c.a);
    }
  }
}

void Canvas::area(const std::vector<std::pair<float, float>>& pts, float base, Color top, Color bottom) {
  if (pts.size() < 2 || !std::isfinite(base)) return;
  float highest = base;
  for (auto& p : pts) {
    if (!std::isfinite(p.first + p.second)) return;
    highest = std::min(highest, p.second);
  }
  const float tall = std::max(1.f, base - highest);
  const int x0 = first_pixel(pts.front().first, clip_.x0, clip_.x1);
  const int x1 = last_pixel(pts.back().first, clip_.x0, clip_.x1);
  const int first = first_pixel(highest, clip_.y0, clip_.y1), bottom_row = last_pixel(base, clip_.y0, clip_.y1);
  std::vector<Color> colors;
  for (int y = first; y < bottom_row; ++y) colors.push_back(mix(top, bottom, (y + 0.5f - highest) / tall));
  size_t i = 0;
  for (int x = x0; x < x1; ++x) {
    const float cx = std::clamp(x + 0.5f, pts.front().first, pts.back().first);
    while (i + 2 < pts.size() && pts[i + 1].first < cx) ++i;
    const auto& [ax, ay] = pts[i];
    const auto& [bx, by] = pts[i + 1];
    const float edge = bx > ax ? ay + (by - ay) * std::clamp((cx - ax) / (bx - ax), 0.f, 1.f) : by;
    const int y0 = first_pixel(edge, clip_.y0, clip_.y1);
    const int y1 = last_pixel(base, clip_.y0, clip_.y1);
    for (int y = y0; y < y1; ++y) {
      const Color c = colors[static_cast<size_t>(y - first)];
      const float a = std::clamp(y + 1 - edge, 0.f, 1.f) * std::clamp(base - y, 0.f, 1.f);
      blend(px_.data() + (static_cast<size_t>(y) * w_ + x) * channels, c, a * c.a);
    }
  }
}

void Canvas::glyph(const Glyph& g, int x, int baseline, Color c) {
  if (g.w <= 0 || g.h <= 0) return;
  const size_t needed = g.color ? static_cast<size_t>(g.w) * static_cast<size_t>(g.h) * 4 : static_cast<size_t>(g.w) * static_cast<size_t>(g.h);
  if (g.data.size() < needed) return;
  const int gx = x + g.left, gy = baseline - g.top;
  const int x0 = std::max(clip_.x0, gx), x1 = std::min(clip_.x1, gx + g.w);
  const int y0 = std::max(clip_.y0, gy), y1 = std::min(clip_.y1, gy + g.h);
  if (x0 >= x1) return;
  for (int yy = y0; yy < y1; ++yy) {
    uint8_t* p = px_.data() + (static_cast<size_t>(yy) * w_ + x0) * channels;
    for (int xx = x0; xx < x1; ++xx, p += channels) {
      size_t at = static_cast<size_t>(yy - gy) * g.w + (xx - gx);
      if (g.color) {
        const uint8_t* s = g.data.data() + at * 4;  // premultiplied
        for (int k = 0; k < 3; ++k) p[k] = static_cast<uint8_t>(std::min(255.f, s[k] * c.a + p[k] * (1 - s[3] / 255.f * c.a)));
      } else if (g.data[at]) {
        blend(p, c, g.data[at] / 255.f * c.a);
      }
    }
  }
}

}
