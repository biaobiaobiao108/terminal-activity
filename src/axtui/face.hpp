// Proportional font: whole words are measured and drawn for correct kerning and ligatures.
// Measurements are cached for repeated layout (see flow.hpp).
#pragma once
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "axtui/canvas.hpp"

namespace axtui {

struct FaceStyle {
  bool bold = false, italic = false;
};

class Face {
 public:
  // `families` are tried in order; the system's serif is used if none is installed. `px` is
  // the size in pixels.
  Face(const std::vector<std::string>& families, float px, FaceStyle style = {});
  ~Face();
  Face(const Face&) = delete;
  Face& operator=(const Face&) = delete;

  float measure(std::string_view s);  // the advance, in pixels
  // Draws `s` with its baseline at `baseline`, starting at `x`. Returns its advance.
  float draw(Canvas& c, std::string_view s, float x, float baseline, Color color);

  float px() const;
  float ascent() const;
  float descent() const;
  float cap_height() const;
  float x_height() const;
  float space();  // the width of a space
  std::string name() const;
  FaceStyle style() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> p_;
};

}
