#include "axtui/font.hpp"
#include "axtui/text.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <stdexcept>
#ifdef _WIN32
#include <windows.h>
#else
#include <pango/pangocairo.h>
#endif

namespace axtui {
struct Font::Impl {
  std::string asked;
  float advance, size, spacing, ascent, descent;
  std::unordered_map<int, std::unique_ptr<Font>> sizes;
  std::unordered_map<std::string, Glyph> cache;

#ifdef _WIN32
  HFONT fonts[2]{};
  ~Impl() { for (auto font : fonts) if (font) DeleteObject(font); }
#else
  PangoFontDescription* descriptions[2]{};
  ~Impl() { for (auto desc : descriptions) if (desc) pango_font_description_free(desc); }
#endif

  Glyph render(std::string_view text, int cols, bool bold) {
    Glyph g;
    g.w = static_cast<int>(advance * std::max(1, cols));
    g.h = static_cast<int>(std::round(size * spacing));
    g.top = static_cast<int>(std::round((g.h + ascent - descent) / 2));
    g.data.resize(g.w * g.h);
#ifdef _WIN32
    HDC dc = CreateCompatibleDC(nullptr);
    BITMAPINFO info{};
    info.bmiHeader = {sizeof(BITMAPINFOHEADER), g.w, -g.h, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
    void* pixels = nullptr;
    auto bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    auto& font = fonts[bold];
    if (!font)
      font = CreateFontA(-static_cast<int>(size), 0, 0, 0, bold ? FW_BOLD : FW_NORMAL, 0, 0, 0,
                         DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, FIXED_PITCH, asked.c_str());
    if (dc && bitmap && font) {
      SelectObject(dc, bitmap);
      SelectObject(dc, font);
      PatBlt(dc, 0, 0, g.w, g.h, BLACKNESS);
      SetTextColor(dc, RGB(255, 255, 255));
      SetBkMode(dc, TRANSPARENT);
      std::wstring wide(text.size(), 0);
      int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(),
                                  static_cast<int>(wide.size()));
      RECT rect{0, 0, g.w, g.h};
      DrawTextW(dc, wide.data(), n, &rect, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_NOPREFIX);
      GdiFlush();
      for (size_t i = 0; i < g.data.size(); ++i) g.data[i] = static_cast<unsigned char*>(pixels)[4 * i];
    }
    DeleteDC(dc);
    DeleteObject(bitmap);
    if (!bitmap || !font || !dc) throw std::runtime_error("font rasterization failed");
#else
    auto surface = cairo_image_surface_create(CAIRO_FORMAT_A8, g.w, g.h);
    auto cr = cairo_create(surface);
    auto layout = pango_cairo_create_layout(cr);
    auto& desc = descriptions[bold];
    if (!desc) {
      desc = pango_font_description_new();
      pango_font_description_set_family(desc, asked.c_str());
      pango_font_description_set_absolute_size(desc, size * PANGO_SCALE);
      if (bold) pango_font_description_set_weight(desc, PANGO_WEIGHT_BOLD);
    }
    pango_layout_set_font_description(layout, desc);
    pango_layout_set_text(layout, text.data(), static_cast<int>(text.size()));
    int w, h;
    pango_layout_get_pixel_size(layout, &w, &h);
    cairo_move_to(cr, (g.w - w) / 2, (g.h - h) / 2);
    pango_cairo_show_layout(cr, layout);
    cairo_surface_flush(surface);
    auto data = cairo_image_surface_get_data(surface);
    if (data)
      for (int y = 0; y < g.h; ++y)
        std::copy_n(data + y * cairo_image_surface_get_stride(surface), g.w, g.data.begin() + y * g.w);
    g_object_unref(layout);
    cairo_destroy(cr);
    cairo_surface_destroy(surface);
    if (!data) throw std::runtime_error("font rasterization failed");
#endif
    // The line box contains padding for leading and descenders. Cache only ink.
    int left = g.w, right = 0, top = g.h, bottom = 0;
    for (int y = 0; y < g.h; ++y) {
      for (int x = 0; x < g.w; ++x) {
        if (!g.data[y * g.w + x]) continue;
        left = std::min(left, x);
        right = std::max(right, x + 1);
        top = std::min(top, y);
        bottom = y + 1;
      }
    }
    if (!bottom) return {};
    const int width = right - left;
    for (int y = top; y < bottom; ++y)
      std::memmove(g.data.data() + (y - top) * width, g.data.data() + y * g.w + left, width);
    g.left += left;
    g.top -= top;
    g.w = width;
    g.h = bottom - top;
    g.data.resize(g.w * g.h);
    g.data.shrink_to_fit();
    return g;
  }
};

Font::Font(const std::string& name, float advance, float spacing) : p_(new Impl) {
#ifdef _WIN32
  p_->asked = name.empty() ? "Consolas" : name;
#else
  p_->asked = name.empty() ? "monospace" : name;
#endif
  p_->spacing = spacing;
  p_->advance = std::max(4.f, std::round(advance));
  p_->size = p_->advance * 1.65f;
  p_->ascent = p_->size * .8f;
  p_->descent = p_->size * .2f;
}

Font::~Font() = default;

Font& Font::scaled(float scale) {
  const int advance = static_cast<int>(std::clamp(std::round(p_->advance * scale), 4.f, 400.f));
  if (!(scale > 0) || advance == static_cast<int>(p_->advance)) return *this;
  auto& f = p_->sizes[advance];
  // Large text needs less space between its lines.
  if (!f)
    f = std::make_unique<Font>(p_->asked, static_cast<float>(advance),
                               advance > p_->advance * 1.3f ? 1.3f : p_->spacing);
  return *f;
}

float Font::advance() const { return p_->advance; }
float Font::size() const { return p_->size; }
float Font::line_height() const { return std::round(p_->size * p_->spacing); }

const Glyph& Font::glyph(std::string_view cluster, int cols, bool bold) {
  std::string key(cluster);
  key.push_back(bold ? 'b' : 'r');
  auto it = p_->cache.find(key);
  if (it != p_->cache.end()) return it->second;
  if (p_->cache.size() > 4096) {
    // Drop the oldest half instead of everything, so common glyphs survive text churn.
    size_t drop = p_->cache.size() / 2;
    for (auto oldest = p_->cache.begin(); oldest != p_->cache.end() && drop; ) {
      oldest = p_->cache.erase(oldest);
      --drop;
    }
  }
  return p_->cache.emplace(std::move(key), p_->render(cluster, cols, bold)).first->second;
}

float Font::draw(Canvas& c, std::string_view s, float x, float y, Color color, bool bold) {
  const float start = x;
  const float text_h = p_->ascent + p_->descent;
  const int baseline = static_cast<int>(std::lround(y + (line_height() - text_h) / 2 + p_->ascent));
  for (size_t i = 0; i < s.size();) {
    Cluster cl = next_cluster(s, i);
    const float w = cl.cols * p_->advance;
    if (cl.bytes != " " && !c.clipped_out({x - 2, y, w + 4, line_height()}))
      c.glyph(glyph(cl.bytes, cl.cols, bold), static_cast<int>(std::lround(x)), baseline, color);
    x += w;
  }
  return x - start;
}

}
