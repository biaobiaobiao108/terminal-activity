// The real terminal: its modes, size and features. Everything it changes is put back on
// exit, on a signal and after a crash.
#pragma once
#include <optional>
#include <array>
#include <string>
#include <vector>

#include "axtui/canvas.hpp"
#include "axtui/input.hpp"

namespace axtui {

struct TerminalColors {
  std::optional<Color> foreground, background;
  std::array<std::optional<Color>, 8> palette{};
};

struct TermSize {
  int cols = 80, rows = 24, cell_w = 8, cell_h = 16;  // cells are in real pixels
  // Keeps extreme terminal reports from overflowing or allocating an unusable canvas.
  TermSize bounded() const;
  int width() const { return cols * cell_w; }
  int height() const { return rows * cell_h; }
};

class Terminal {
 public:
  Terminal() = default;
  ~Terminal();
  Terminal(const Terminal&) = delete;
  Terminal& operator=(const Terminal&) = delete;

  // Checks what the terminal can do, then takes over the screen. Returns why it can't,
  // or "" if it worked. In that case nothing on the screen has changed.
  // With `held_keys`, it also reports when keys are released and when the window loses
  // focus, if it can.
  std::string open(bool held_keys = false, bool theme_colors = false);
  void close();
  void suspend();  // Ctrl-Z; returns when the user comes back

  const TermSize& size() const { return size_; }
  bool refresh_size();            // false if the window can't show anything
  // Only with AXTUI_SHM=1, and if the terminal says it can.
  bool shared_memory() const { return shm_; }
  // Over SSH, every frame crosses the network.
  static bool remote();
  // After the terminal says it couldn't show an image. Drawing that way stops, as some
  // terminals say they can read shared memory, and then can't.
  bool image_failed() const { return image_failed_; }
  void stop_shared_memory() { shm_ = false, image_failed_ = false; }
  bool held_keys() const { return want_held_ && keyboard_; }
  std::optional<Color> background() const { return colors_.background ? colors_.background : colors_.palette[0]; }
  const TerminalColors& colors() const { return colors_; }
  void query_colors();

  bool write(std::string_view s);  // false if the terminal has gone
  // Reads what has arrived. Returns false if the terminal has gone.
  bool read(std::vector<Event>& out);
  bool escape_pending() const { return parser_.waiting(); }
  void flush_escape(std::vector<Event>& out) { parser_.flush(out); }
  void copy(const std::string& text);  // to the clipboard, with OSC 52

 private:
  void enter();
  void leave();
  void to_pixels(std::vector<Event>& events, size_t from);
  bool handle_reply(const std::string& r);

  InputParser parser_;
  TermSize size_;
  std::vector<Event> early_;  // typed during the checks
  TerminalColors colors_;
  bool colors_changed_ = false;
  bool open_ = false, raw_ = false, graphics_ = false, shm_ = false, pixel_mouse_ = false, done_ = false, image_failed_ = false, want_held_ = false, keyboard_ = false;
};

}
