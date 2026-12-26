// The event loop. It sleeps until there is input, a wake() or a frame to draw.
#pragma once
#include <string>
#include <vector>

#include "axtui/canvas.hpp"
#include "axtui/terminal.hpp"

namespace axtui {

class App {
 public:
  virtual ~App() = default;
  // Called first, and whenever the window or its cell size changes.
  virtual void resized(const TermSize& size, Terminal& term) = 0;
  virtual void event(const Event& e, double now) = 0;
  // Draws everything. Returns the seconds until the next frame, or a negative number to
  // wait for input, so nothing runs while the screen is still.
  virtual double frame(Canvas& c, double now) = 0;
  // True when `frame` repainted only the returned damage rectangles. An empty
  // list means no pixels changed. False means the frame may have changed anywhere.
  virtual bool damage(std::vector<Rect>& out) { (void)out; return false; }
  // Optional fast path for pointer motion while no frame is scheduled.
  // Return true with an empty rectangle if no pixels changed.
  virtual bool repaint_hover(Canvas&, Rect&) { return false; }
  virtual bool finished() const = 0;
  virtual void caret(float& x, float& y) const { x = y = 0; }
};

struct LoopOptions {
  int fps = 60;  // at most, up to 120. Fewer over SSH
  bool track_theme = false;  // query terminal colors at startup and every two seconds
};

// Runs until the app finishes or the terminal goes away. Returns why it couldn't start, or "".
std::string run(App& app, LoopOptions options = {});
// Draws another frame soon. Can be called from any thread.
void wake();

}
