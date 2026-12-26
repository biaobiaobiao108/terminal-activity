#pragma once

#include <cstring>
#include <string>
#include <vector>

#include "axtui/canvas.hpp"

namespace axtui::detail {

// Keep exact comparisons without storing another full canvas. Adjacent identical
// rows share an index. Canvas dimensions are bounded to 8192 pixels.
class TilePixels {
 public:
  size_t bytes() const { return pixels_.capacity() + rows_.capacity() * sizeof(uint16_t); }

  bool matches(const Canvas& c, int x, int y, int w, int h) const {
    const size_t stride = static_cast<size_t>(w) * Canvas::channels;
    if (rows_.size() != static_cast<size_t>(h) || stride != stride_) return false;
    for (int i = 0; i < h; ++i)
      if (std::memcmp(c.row(y + i) + x * Canvas::channels, pixels_.data() + rows_[i] * stride, stride) != 0) return false;
    return true;
  }

  void capture(const Canvas& c, int x, int y, int w, int h, std::string& raw) {
    stride_ = static_cast<size_t>(w) * Canvas::channels;
    raw.clear();
    raw.reserve(stride_ * h);
    rows_.resize(h);
    uint16_t index = 0;
    for (int i = 0; i < h; ++i) {
      const auto* row = reinterpret_cast<const char*>(c.row(y + i) + x * Canvas::channels);
      if (i && std::memcmp(row, raw.data() + raw.size() - stride_, stride_) != 0) ++index;
      rows_[i] = index;
      raw.append(row, stride_);
    }
    const size_t size = (index + 1) * stride_;
    if (size > pixels_.capacity() || size * 2 < pixels_.capacity()) {
      std::string fresh;
      fresh.reserve(size);
      pixels_.swap(fresh);
    }
    pixels_.clear();
    for (int i = 0; i < h; ++i)
      if (!i || rows_[i] != rows_[i - 1]) pixels_.append(raw.data() + i * stride_, stride_);
  }

 private:
  size_t stride_ = 0;
  std::string pixels_;
  std::vector<uint16_t> rows_;
};

}
