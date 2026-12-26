#include "axtui/ui.hpp"

#include <cmath>
#include <chrono>
#include <cstdio>

#include "axtui/metrics.hpp"

namespace axtui {

namespace {
void collect(const Node& n, std::vector<std::string>& out) {
  if (n.on_key_ && !n.id_.empty()) out.push_back(n.id_);
  for (const Node& c : n.children) {
    if (n.kind == Node::Kind::Layers && c.block_) out.clear();
    collect(c, out);
  }
}

Node* find(Node& n, const std::string& id) {
  if (n.id_ == id) return &n;
  for (Node& c : n.children)
    if (Node* f = find(c, id)) return f;
  return nullptr;
}

Rect merge(Rect a, Rect b) {
  if (a.w <= 0 || a.h <= 0) return b;
  if (b.w <= 0 || b.h <= 0) return a;
  const float x = std::min(a.x, b.x), y = std::min(a.y, b.y);
  return {x, y, std::max(a.right(), b.right()) - x, std::max(a.bottom(), b.bottom()) - y};
}

bool same_rect(Rect a, Rect b) {
  return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

Rect intersect(Rect a, Rect b) {
  const float x = std::max(a.x, b.x), y = std::max(a.y, b.y);
  return {x, y, std::max(0.f, std::min(a.right(), b.right()) - x),
                std::max(0.f, std::min(a.bottom(), b.bottom()) - y)};
}

Rect hover_bounds(const std::vector<Node*>& nodes) {
  Rect bounds{};
  for (Node* n : nodes)
    if (n->hover_) bounds = merge(bounds, n->rect);
  return bounds;
}

}

void Ui::next_frame(double seconds) {
  if (std::isnan(seconds)) return;
  seconds = std::max(0.0, seconds);
  next_ = next_ < 0 ? seconds : std::min(next_, seconds);
}

Runtime::Runtime(AppView view, RunOptions options) : view_(std::move(view)), opt_(std::move(options)) {
  resize(size_, std::nullopt);
}

void Runtime::resized(const TermSize& size, Terminal& term) {
  term_ = &term;
  resize(size, term.background());
  if (opt_.loop.track_theme)
    ui_.theme = Theme::for_terminal(opt_.background.value_or(term.background().value_or(rgb(0x0b0b0b))), term.colors());
}

void Runtime::resize(const TermSize& size, std::optional<Color> background) {
  const TermSize bounded = size.bounded();
  if (!font_ || bounded.cell_w != size_.cell_w) font_ = std::make_unique<Font>(opt_.font, static_cast<float>(bounded.cell_w));
  size_ = bounded;
  ui_.theme = Theme::for_background(opt_.background ? *opt_.background : background.value_or(rgb(0x0b0b0b)));
  ui_.ch = font_->advance();
  ui_.lh = font_->line_height();
  ui_.width = static_cast<float>(bounded.width());
  ui_.height = static_cast<float>(bounded.height());
  stale_ = true;
  force_full_ = true;
}

void Runtime::build_once(const Event* e) {
  const bool measure = metrics_enabled();
  const auto begin = measure ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  ui_.event_ = e;
  tree_ = view_(ui_);
  ui_.event_ = nullptr;
  const auto built = measure ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  layout(tree_, *font_, ui_.width, ui_.height);
  if (measure) {
    const auto end = std::chrono::steady_clock::now();
    record_build(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(built - begin).count()),
                 static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(end - built).count()));
  }
  focusable_.clear();
  collect(tree_, focusable_);
  stale_ = false;
}

void Runtime::build(const Event* e) {
  build_once(e);
  if (std::find(focusable_.begin(), focusable_.end(), ui_.focus_) != focusable_.end()) return;
  // What was focused is gone. Build again, because the view shows what's focused.
  const std::string first = focusable_.empty() ? "" : focusable_.front();
  if (ui_.focus_ == first) return;
  ui_.focus_ = first;
  build_once(nullptr);
}

void Runtime::event(const Event& e, double now) {
  ui_.now = now;
  ui_.dt = 0;
  if (e.type == Event::Type::Focus) {
    if (!e.focused) ++ui_.input_sequence_;
    return;
  }
  if (e.type == Event::Type::Key) {
    if (e.release) return;
    if (opt_.ctrl_c_quits && e.is_ctrl('c')) return ui_.quit(130);
  }
  if (opt_.static_hover && e.type == Event::Type::Mouse && e.mouse == Event::Mouse::Move) {
    ui_.mouse_x = e.x;
    ui_.mouse_y = e.y;
    return;
  }
  // Earlier input may have changed something, so handlers from before it can't be trusted.
  if (stale_) build(nullptr);
  if (e.type == Event::Type::Key || e.type == Event::Type::Paste ||
      (e.type == Event::Type::Mouse && e.mouse != Event::Mouse::Move))
    ++ui_.input_sequence_;
  if (e.type == Event::Type::Mouse ? mouse(e) : use(e)) {
    stale_ = true;
    return;
  }
  build(&e);
  stale_ = true;
}

bool Runtime::use(const Event& e) {
  if (Node* n = ui_.focus_.empty() ? nullptr : find(tree_, ui_.focus_); n && n->on_key_) {
    auto f = n->on_key_;
    if (f(e)) return true;
  }
  if (e.type != Event::Type::Key || e.key != Key::Tab || focusable_.size() < 2) return false;
  size_t at = static_cast<size_t>(std::find(focusable_.begin(), focusable_.end(), ui_.focus_) - focusable_.begin());
  ui_.focus_ = focusable_[(at + (e.shift ? focusable_.size() - 1 : 1)) % focusable_.size()];
  return true;
}

bool Runtime::mouse(const Event& e) {
  ui_.mouse_x = e.x;
  ui_.mouse_y = e.y;
  switch (e.mouse) {
    case Event::Mouse::WheelUp:
    case Event::Mouse::WheelDown: {
      const double by = (e.mouse == Event::Mouse::WheelUp ? -1 : 1) * ui_.lh * 1.5;
      const std::vector<Node*> under = path(tree_, e.x, e.y);
      for (auto n = under.rbegin(); n != under.rend(); ++n) {
        if (!(*n)->scroll_) continue;
        const double before = (*n)->scroll_->target;
        (*n)->scroll_->by(by);
        if ((*n)->scroll_->target != before) return true;  // otherwise scroll what it's in
      }
      return false;
    }
    case Event::Mouse::Press: {
      if (e.button != 0) return false;
      const std::vector<Node*> under = path(tree_, e.x, e.y);
      bool used = false;
      for (auto n = under.rbegin(); n != under.rend(); ++n)
        if ((*n)->on_key_ && !(*n)->id_.empty()) {
          ui_.focus_ = (*n)->id_;
          used = true;
          break;
        }
      for (auto n = under.rbegin(); n != under.rend(); ++n) {
        if ((*n)->on_click_) {
          auto f = (*n)->on_click_;
          f();
          return true;
        }
      }
      return used;
    }
    case Event::Mouse::Drag:
    case Event::Mouse::Release:
      return false;
    default:
      return true;  // the next frame shows it, so there's no need to build for every movement
  }
}

void Runtime::hover() {
  painted_x_ = ui_.mouse_x;
  painted_y_ = ui_.mouse_y;
  const std::vector<Node*> nodes = path(tree_, painted_x_, painted_y_);
  for (Node* n : nodes) n->hovered = true;
  const Rect current = hover_bounds(nodes);
  hover_damage_ = same_rect(current, hover_rect_) ? Rect{} : merge(hover_rect_, current);
  hover_rect_ = current;
}

bool Runtime::repaint_hover(Canvas& c, Rect& damage) {
  if (!opt_.static_hover || stale_ || ui_.next_ >= 0) return false;
  auto before = path(tree_, painted_x_, painted_y_);
  auto after = path(tree_, ui_.mouse_x, ui_.mouse_y);
  damage = {};
  auto include = [&](Node* n) {
    if (!n->hover_) return;
    const Rect r = n->rect;
    if (!damage.w) damage = r;
    else {
      const float x = std::min(damage.x, r.x), y = std::min(damage.y, r.y);
      damage = {x, y, std::max(damage.right(), r.right()) - x, std::max(damage.bottom(), r.bottom()) - y};
    }
  };
  for (Node* n : before) {
    if (std::find(after.begin(), after.end(), n) == after.end()) include(n);
    n->hovered = false;
  }
  for (Node* n : after) {
    if (std::find(before.begin(), before.end(), n) == before.end()) include(n);
    n->hovered = true;
  }
  painted_x_ = ui_.mouse_x;
  painted_y_ = ui_.mouse_y;
  hover_rect_ = hover_bounds(after);
  hover_damage_ = {};
  if (damage.w > 0 && damage.h > 0) {
    c.push_clip(damage);
    c.rect({0, 0, ui_.width, ui_.height}, ui_.theme.bg);
    paint(tree_, Paint{c, *font_}, 0, 0);
    c.pop_clip();
  }
  return true;
}

double Runtime::frame(Canvas& c, double now) {
  const bool measure = metrics_enabled();
  using Clock = std::chrono::steady_clock;
  auto ns = [](Clock::duration d) { return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count()); };
  ui_.dt = last_ < 0 ? 0 : std::clamp(now - last_, 0.0, 0.1);
  ui_.now = now;
  last_ = now;
  ui_.next_ = -1;
  for (auto& [id, s] : ui_.scrolls_)
    if (s.step(ui_.dt)) ui_.next_frame();
  build(nullptr);
  for (auto& [id, s] : ui_.scrolls_)
    if (std::fabs(s.target - s.y) >= 0.5) ui_.next_frame();
  hover();
  ui_.caret_x = ui_.caret_y = 0;
  const auto region_start = measure ? Clock::now() : Clock::time_point{};
  std::vector<Region> current;
  auto collect_regions = [&](auto&& self, const Node& n, Region* parent, Rect clip) -> void {
    if (n.kind == Node::Kind::Scroll) clip = intersect(clip, n.rect);
    // A short panel can still paint a fixed-height label below its layout box.
    if (parent && !n.lines.empty() && n.rect.bottom() > parent->rect.bottom())
      parent->rect = merge(parent->rect, intersect(n.rect, clip));
    if (n.region_) {
      if (parent) {
        const Rect part = intersect(n.rect, clip);
        if (part.w > 0 && part.h > 0) parent->parts.push_back({part, n.version_});
      } else {
        current.push_back({n.region_id_, n.rect, n.version_, {}});
        parent = &current.back();
      }
    }
    for (const Node& child : n.children) self(self, child, parent, clip);
  };
  collect_regions(collect_regions, tree_, nullptr, {0, 0, ui_.width, ui_.height});
  bool full = force_full_ || !have_frame_ || current.empty() || regions_.empty() ||
              current.size() != regions_.size();
  for (size_t i = 0; !full && i < current.size(); ++i) {
    const Region& now_region = current[i];
    const Region& old = regions_[i];
    full = now_region.id != old.id || now_region.rect.x != old.rect.x || now_region.rect.y != old.rect.y ||
           now_region.rect.w != old.rect.w || now_region.rect.h != old.rect.h;
  }
  std::vector<Rect> damage;
  if (!full) {
    auto add = [&](Rect r) {
      if (r.w <= 0 || r.h <= 0) return;
      for (size_t i = 0; i < damage.size();) {
        const Rect d = damage[i];
        if (d.x > r.right() || r.x > d.right() || d.y > r.bottom() || r.y > d.bottom()) {
          ++i;
          continue;
        }
        r = merge(d, r);
        damage.erase(damage.begin() + i);
        i = 0;
      }
      damage.push_back(r);
    };
    for (size_t i = 0; i < current.size(); ++i) {
      const Region& cur = current[i];
      const Region& old = regions_[i];
      if (cur.version != old.version || cur.parts.size() != old.parts.size()) {
        add(cur.rect);
        continue;
      }
      for (size_t j = 0; j < cur.parts.size(); ++j) {
        const Part& a = old.parts[j];
        const Part& b = cur.parts[j];
        if (!same_rect(a.rect, b.rect)) add(merge(a.rect, b.rect));
        else if (a.version != b.version) add(b.rect);
      }
    }
    add(hover_damage_);
  }
  const auto region_end = measure ? Clock::now() : Clock::time_point{};
  uint64_t clear_ns = 0, paint_ns = 0;
  Paint p{c, *font_};
  if (full) {
    const auto before_clear = measure ? Clock::now() : Clock::time_point{};
    c.clear(ui_.theme.bg);
    const auto before_paint = measure ? Clock::now() : Clock::time_point{};
    paint(tree_, p, 0, 0);
    if (measure) {
      const auto end = Clock::now();
      clear_ns += ns(before_paint - before_clear);
      paint_ns += ns(end - before_paint);
    }
  } else {
    for (const Rect& r : damage) {
      const auto before_clear = measure ? Clock::now() : Clock::time_point{};
      c.clear(r, ui_.theme.bg);
      c.push_clip(r);
      const auto before_paint = measure ? Clock::now() : Clock::time_point{};
      paint(tree_, p, 0, 0);
      c.pop_clip();
      if (measure) {
        const auto end = Clock::now();
        clear_ns += ns(before_paint - before_clear);
        paint_ns += ns(end - before_paint);
      }
    }
  }
  if (measure) record_frame(ns(region_end - region_start), clear_ns, paint_ns, full);
  regions_ = std::move(current);
  have_frame_ = true;
  force_full_ = false;
  partial_ = !full;
  last_damage_ = full ? std::vector<Rect>{} : std::move(damage);
  return ui_.next_;
}

bool Runtime::damage(std::vector<Rect>& out) {
  out = last_damage_;
  return partial_;
}

void Runtime::caret(float& x, float& y) const {
  x = ui_.caret_x;
  y = ui_.caret_y;
}

int run(AppView view, RunOptions options) {
  Runtime app(std::move(view), options);
  if (std::string e = run(app, options.loop); !e.empty()) {
    std::fprintf(stderr, "Can't start: %s.\nIt works in terminals such as Rex, Ghostty, kitty and WezTerm.\n", e.c_str());
    return 1;
  }
  return app.code();
}

}
