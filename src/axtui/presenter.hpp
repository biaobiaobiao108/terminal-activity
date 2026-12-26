// Shows a canvas with the kitty graphics protocol, sending only the parts that changed.
#pragma once
#include <chrono>
#include <deque>
#include <memory>
#include <string>
#include <vector>

#include "axtui/canvas.hpp"
#include "axtui/terminal.hpp"
#include "axtui/tile_pixels.hpp"

namespace axtui {

namespace detail {
// Compresses one tile's pixels into the base64 chunk payload sent after "o=z,m=".
std::string tile_payload(const std::string& pixels);
}

class Presenter {
 public:
  explicit Presenter(Terminal& t);
  ~Presenter();
  Presenter(const Presenter&) = delete;
  Presenter& operator=(const Presenter&) = delete;

  double retry_delay() const;
  void reset();  // after a resize: send everything again
  // The caret's position lets input methods open their window next to it.
  // If supplied, damage lists all changed pixels since the previous call; an
  // empty list means no pixel changed and only the caret is updated.
  bool present(const Canvas& c, float caret_x, float caret_y, const std::vector<Rect>* damage = nullptr);

 private:
  // An image covering whole cells. Each update uses the tile's other id and then deletes
  // the old image, so there is never a gap on screen.
  struct Tile {
    int x, y, w, h;
    bool second = false, shown = false;
    detail::TilePixels pixels{};
  };
  void build(const Canvas& c);
  // Each worker owns one tile until the transfer is encoded.
  void send(std::string& out, const Canvas& c, Tile& t, uint32_t id, uint64_t serial) const;

  struct Worker;
  std::vector<std::unique_ptr<Worker>> workers_;
  Terminal& term_;
  uint32_t base_;
  uint64_t serial_ = 0;
  int frames_ = 0;
  std::chrono::steady_clock::time_point retry_after_{};
  bool retry_pending_ = false;
  std::vector<Tile> tiles_;
  int w_ = 0, h_ = 0;
  std::string output_;  // reused across frames so the transfer buffer keeps its capacity
  // The terminal deletes each object after reading it. These are only for cleaning up
  // after a terminal that quit first.
  std::deque<std::string> names_;
};

}
