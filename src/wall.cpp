#include "wall.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>

#include "axtui/axtui.hpp"
#include "axtui/text.hpp"
#include "chip.hpp"
#include "dashboard.hpp"
#include "format.hpp"
#include "palette.hpp"

using namespace axtui;

namespace terminal_activity {

struct WallLayout {
  struct Cell {
    uint64_t id;
    double u, v, period, offset;
    Rect bounds;
    int room;
  };
  uint64_t seed = 0;
  float ch = 0, lh = 0, width = 0, height = 0;
  std::vector<Cell> cells;
};

namespace {

constexpr double kTwoPi = 6.283185307179586;
constexpr double kEase = 0.7;  // seconds for a new reading to be most of the way on the wall

// splitmix64; seeding by position keeps chip identity stable until the wall seed changes.
uint64_t mix(uint64_t x) {
  x += 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31);
}

uint64_t H(uint64_t a, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0) { return mix(mix(mix(mix(a) ^ b) ^ c) ^ d); }

// Uniform value in [0, 1).
double U(uint64_t h) { return static_cast<double>(h >> 11) * 0x1.0p-53; }

uint64_t hash_text(const std::string& s) {
  uint64_t h = 1469598103934665603ULL;  // FNV-1a
  for (unsigned char c : s) {
    h ^= c;
    h *= 1099511628211ULL;
  }
  return h;
}

// The shape: a few waves across the wall and a blob, placed by the seed.
struct Shape {
  double a1, a2, a3, a4;  // how many waves across the wall
  double p1, p2, p3;      // where each wave starts
  double cx, cy, sx, sy;  // the blob
};

Shape shape_of(uint64_t seed) {
  auto range = [seed](uint64_t k, double lo, double hi) { return lo + (hi - lo) * U(H(seed, k)); };
  Shape s;
  s.a1 = range(1, 0.8, 2.2);
  s.a2 = range(2, 0.8, 2.2);
  s.a3 = range(3, 1.0, 3.0);
  s.a4 = range(4, 1.0, 3.0);
  s.p1 = range(5, 0, kTwoPi);
  s.p2 = range(6, 0, kTwoPi);
  s.p3 = range(7, 0, kTwoPi);
  s.cx = range(8, 0.38, 0.62);
  s.cy = range(9, 0.38, 0.60);
  s.sx = range(10, 0.14, 0.24);
  s.sy = range(11, 0.20, 0.34);
  return s;
}

// Signed shape field; callers light chips above an activity-dependent threshold.
double field(const Shape& s, double u, double v, double phase, double detail) {
  double f = 0.55 * std::sin(s.a1 * u * kTwoPi + s.p1 + 0.9 * phase) * std::cos(s.a2 * v * kTwoPi + s.p2 - 0.6 * phase);
  f += 0.35 * std::sin((s.a3 * u + s.a4 * v) * kTwoPi + s.p3 + 0.5 * phase);
  const double cx = s.cx + 0.08 * std::sin(0.35 * phase + s.p3);
  const double cy = s.cy + 0.06 * std::cos(0.27 * phase + s.p1);
  const double dx = (u - cx) / s.sx, dy = (v - cy) / s.sy;
  f += 1.2 * std::exp(-(dx * dx + dy * dy));
  f += detail * std::sin(17 * u + 11 * v + 2.0 * phase);  // fine detail, from IPC
  return f;
}

// The chip kinds, in the order of WallState::weights. Dim is only for chips that aren't lit.
enum Kind { kKindCoral, kKindCyan, kKindCream, kKindMaroon, kKindSalmon, kKindDim };

Color fill_of(int kind, const Palette& pal) {
  const Color fills[] = {pal.coral, pal.cyan, pal.cream, pal.maroon, pal.salmon, pal.dim};
  return fills[kind];
}

int pick_lit(const double* weights, double roll) {
  double total = 0;
  for (int i = 0; i < 5; ++i) total += weights[i];
  double at = roll * total;
  for (int i = 0; i < 5; ++i) {
    if (at < weights[i]) return i;
    at -= weights[i];
  }
  return kKindSalmon;
}

// Snapshot copied into the draw callback so the callback owns all referenced data.
struct Frame {
  uint64_t seed = 0;
  Shape shape{};
  Palette palette{Theme::for_background(rgb(0x0b0b0b))};
  double clock = 0, phase = 0, churn = 0, detail = 0, load = 0, cpu = 0, sweep = 0;
  std::vector<double> cores;
  double weights[6] = {};
  std::vector<std::string> labels;
  std::vector<int> label_cols;
};

void layout_wall(WallLayout& cache, Rect area, uint64_t seed, float ch, float lh) {
  const float gap_x = ch * 0.45f, chip_h = lh * 0.9f, gap_y = lh * 0.14f, pitch = chip_h + gap_y;
  if (cache.seed == seed && cache.ch == ch && cache.lh == lh && cache.width == area.w && cache.height == area.h) return;
  cache.seed = seed;
  cache.ch = ch;
  cache.lh = lh;
  cache.width = area.w;
  cache.height = area.h;
  cache.cells.clear();
  if (area.w < ch * 4 || area.h < chip_h) return;
  const int cols = static_cast<int>(area.w / ch);
  const int rows = static_cast<int>((area.h + gap_y) / pitch);
  for (int row = 0; row < rows; ++row) {
    const float y = static_cast<float>(row) * pitch;
    const double v = (row * pitch + chip_h / 2) / area.h;
    int x = 0;
    for (uint64_t k = 0; x < cols; ++k) {
      const uint64_t id = H(seed, static_cast<uint64_t>(row), k);
      int w = 2 + static_cast<int>(H(id, 7) % 5);  // two to six columns, the same every time
      if (w > cols - x) w = cols - x;
      if (w < 2) break;
      const int x0 = x;
      x += w + 1;

      const double u = (x0 * ch + w * ch / 2.0) / area.w;
      // Each chip changes at its own pace, so the wall keeps moving even when the shape doesn't.
      const double period = 0.6 + 2.2 * U(H(id, 1));
      const double offset = U(H(id, 2)) * period;
      const Rect bounds{x0 * ch, y, w * ch - gap_x, chip_h};
      cache.cells.push_back({id, u, v, period, offset, bounds, static_cast<int>(bounds.w / ch)});
    }
  }
}

void draw_wall(Paint& p, Rect area, const Frame& f, float ch, float lh, WallLayout& cache) {
  layout_wall(cache, area, f.seed, ch, lh);
  const int cores = static_cast<int>(f.cores.size());
  const double scan = std::fmod(f.clock * f.sweep, 1.0);  // a line that sweeps across, lighting chips
  const float radius = lh * 0.9f * 0.22f;
  const double speed = 1 + f.churn;  // more page-ins and disk, more chips change
  for (const auto& [id, u, v, period, offset, bounds, room] : cache.cells) {
    const uint64_t tick = static_cast<uint64_t>(std::floor((f.clock * speed + offset) / period));
    const uint64_t roll = H(id, tick, 3);

    const int band = cores ? std::min(cores - 1, static_cast<int>(u * cores)) : -1;
    const double core_load = band >= 0 ? f.cores[static_cast<size_t>(band)] : f.cpu;
    const double threshold = 0.56 - 0.9 * core_load - 0.2 * std::min(f.load, 1.0);
    const bool sweeping = std::fabs(u - scan) < 0.03;
    const bool lit = field(f.shape, u, v, f.phase, f.detail) > threshold || sweeping;

    int kind = kKindDim;
    if (lit) {
      kind = sweeping ? kKindCream : pick_lit(f.weights, U(roll));
    } else if (U(H(roll, 5)) >= 0.3) {
      continue;  // most unlit chips are left dark, like the gaps in the video
    }

    const Color fill = fill_of(kind, f.palette);
    const Rect rect{area.x + bounds.x, area.y + bounds.y, bounds.w, bounds.h};
    p.canvas.rect(rect, fill, radius);
    if (lit && !f.labels.empty()) {
      // The label this chip rolls, or the next one that fits its width, so names are not cut.
      const size_t n = f.labels.size(), start = H(roll, 9) % n;
      for (size_t j = 0; j < n; ++j) {
        const size_t idx = (start + j) % n;
        if (f.label_cols[idx] <= room) {
          draw_chip_label(p, rect, f.labels[idx], f.label_cols[idx], ink_for(fill));
          break;
        }
      }
    }
  }
}

}

uint64_t machine_seed(const Rates& r) {
  return H(hash_text(r.cpu_model), r.memory.total, static_cast<uint64_t>(r.logical_cpus), r.boot_time);
}

namespace {

std::string short_name(const std::string& name) {
  const auto cut = name.find_first_of(" (");
  std::string_view s(name.data(), cut == std::string::npos ? name.size() : cut);
  if (s.empty()) s = name;
  std::string out;
  int cols = 0;
  for (size_t i = 0; i < s.size();) {
    const size_t start = i;
    const Cluster c = next_cluster(s, i);
    if (cols + c.cols > 10) break;
    out.append(s.substr(start, i - start));
    cols += c.cols;
  }
  return out;
}

}

std::vector<std::string> wall_labels(const Rates& r) {
  std::vector<std::string> out, seen;
  const auto rows = ranked(r, Sort::Cpu);
  for (size_t i = 0; i < rows.size() && i < 40; ++i) {
    const std::string name = short_name(rows[i]->name);
    if (name.empty() || std::find(seen.begin(), seen.end(), name) != seen.end()) continue;  // one chip per name
    seen.push_back(name);
    out.push_back(name);
    if (seen.size() <= 8) out.push_back(name);  // the busiest appear more often
  }
  std::vector<std::string> ports;
  for (const Connection& c : r.connections) {
    if (c.state != "ESTABLISHED" || c.remote.empty() || ports.size() >= 12) continue;
    const auto colon = c.remote.rfind(':');
    if (colon == std::string::npos) continue;
    const std::string port = ":" + c.remote.substr(colon + 1);
    if (std::find(ports.begin(), ports.end(), port) == ports.end()) ports.push_back(port);
  }
  out.insert(out.end(), ports.begin(), ports.end());
  for (double c : r.cores) out.push_back(std::to_string(static_cast<int>(std::lround(c * 100))) + "%");
  out.push_back("↓" + size_text(r.rx));
  out.push_back("↑" + size_text(r.tx));
  if (r.has_cycles) out.push_back(count_text(r.cycles) + " cyc");
  if (r.has_ipc) out.push_back("IPC " + (r.has_ipc ? printf_text("%.2f", r.ipc) : std::string("—")));
  for (const char* symbol : {"↓", "↑", "→", "•", "∞", "±", "≥", "×", "÷", "%"}) out.push_back(symbol);
  return out;
}

void reroll(WallState& st, const Rates& r) {
  uint64_t h = H(st.seed, static_cast<uint64_t>(r.at * 1000));
  for (const ProcessRate& p : r.processes) h = H(h, hash_text(p.name), static_cast<uint64_t>(p.pid));
  st.seed = h;
  st.seeded = true;
}

namespace {
double cycle_activity(const Rates& r) {
  return std::clamp(std::log10(1.0 + r.cycles) / 10.5, 0.0, 1.0);
}

void advance(WallState& st, double dt) {
  st.clock += dt;
  st.phase += dt * (0.25 + 0.9 * st.cycles);
}
}

WallState wall_at(const Rates& r, double seconds) {
  WallState st;
  st.cycles = cycle_activity(r);
  // Match Tester::play's rounding at tick boundaries without painting discarded frames.
  constexpr double step = 1.0 / 60;
  const double end = step + std::max(seconds, 0.05);
  for (double now = step; now < end - 1e-9;) {
    const double prev = now;
    now += step;
    advance(st, now - prev);
  }
  return st;
}

Node wall(Ui& ui, const Rates& r, WallState& st, bool paused) {
  const Theme& t = ui.theme;
  if (!st.seeded && r.at > 0) {
    st.seed = machine_seed(r);
    st.seeded = true;
  }
  if (r.at != st.last_at) {
    st.labels = wall_labels(r);
    st.label_cols.clear();
    for (const std::string& s : st.labels) st.label_cols.push_back(text_cols(s));
    st.last_at = r.at;
  }

  // Targets from this reading, eased towards so the wall never jumps.
  const double total = r.memory.total ? static_cast<double>(r.memory.total) : 1.0;
  const double net = std::clamp(std::log10(1.0 + r.rx + r.tx) / 7.0, 0.0, 1.0);
  const double cycles = cycle_activity(r);
  const double ipc = std::clamp(r.ipc / 2.0, 0.0, 1.0);
  const double churn = std::clamp(r.pageins / 200.0 + r.faults / 40000.0 + (r.disk_read + r.disk_write) / 20e6, 0.0, 1.0);
  const double load = std::clamp(r.load1 / std::max(1, r.logical_cpus), 0.0, 1.5);
  double targets[6] = {
      0.25 + 0.9 * r.cpu,
      0.04 + 0.9 * net,
      0.30 + 0.8 * static_cast<double>(r.memory.cached) / total,
      0.04 + 2.0 * static_cast<double>(r.memory.wired + r.memory.swap_used) / total,
      0.04 + 2.0 * static_cast<double>(r.memory.compressed) / total,
      0.20 + 2.0 * static_cast<double>(r.memory.free) / total,
  };
  if (st.focus == 1) targets[0] *= 4;
  if (st.focus == 2) { targets[2] *= 3; targets[3] *= 3; targets[4] *= 3; }
  if (st.focus == 3) targets[1] *= 6;
  double sum = 0;
  for (double w : targets) sum += w;
  for (double& w : targets) w /= sum;

  const double k = st.settled ? 1 - std::exp(-std::clamp(ui.dt, 0.0, 0.1) / kEase) : 1;
  auto ease = [k](double& v, double target) { v += (target - v) * k; };
  ease(st.cpu, r.cpu);
  ease(st.cycles, cycles);
  ease(st.detail, ipc);
  ease(st.churn, churn);
  ease(st.load, load);
  if (st.cores.size() != r.cores.size()) st.cores.assign(r.cores.size(), 0.0);
  for (size_t i = 0; i < r.cores.size(); ++i) ease(st.cores[i], r.cores[i]);
  for (int i = 0; i < 6; ++i) ease(st.weights[i], targets[i]);
  st.settled = true;

  if (!paused) {
    advance(st, std::clamp(ui.dt, 0.0, 0.1));
    ui.next_frame(1.0 / 8);
  }

  Frame f;
  f.palette = Palette(ui.theme);
  f.seed = st.seed;
  f.shape = shape_of(st.seed);
  // Quantize motion to the 1/8s frame grid so frames drawn between ticks
  // paint identical pixels and the presenter's tile diff can skip them.
  auto quantize = [](double v) { return std::floor(v * 8) / 8; };
  f.clock = quantize(st.clock);
  f.phase = quantize(st.phase);
  f.churn = st.churn;
  f.detail = 0.3 * st.detail;
  f.load = st.load;
  f.cpu = st.cpu;
  f.sweep = 0.05 + 0.1 * st.cycles;
  f.cores = st.cores;
  std::copy(std::begin(st.weights), std::end(st.weights), std::begin(f.weights));
  f.labels = st.labels;
  f.label_cols = st.label_cols;

  std::string summary = "CPU " + percent_text(r.cpu) + "   ↓ " + size_text(r.rx) + "/s  ↑ " + size_text(r.tx) +
                              "/s   " + (r.has_cycles ? count_text(r.cycles) : std::string("—")) + " cycles/s   IPC " + (r.has_ipc ? printf_text("%.2f", r.ipc) : std::string("—"));
  if (!r.sample_error.empty()) summary += "  ·  error";
  const float ch = ui.ch, lh = ui.lh;
  if (!st.layout) st.layout = std::make_shared<WallLayout>();
  Node canvas = custom(-1, -1, [f = std::move(f), ch, lh, cache = st.layout](Paint& p, Rect area) {
    draw_wall(p, area, f, ch, lh, *cache);
  }).grow();
  Node footer = row({text(summary, t.faint).clip().grow(),
                     key_hints(ui, {{"w", "dashboard"}, {"r", "new seed"}, {"space", paused ? "resume" : "pause"}, {"q", "quit"}})})
                    .gap(ui.ch * 2)
                    .center();
  const char* focus[] = {"all", "CPU", "memory", "network"};
  Node legend = text(std::string("focus: ") + focus[st.focus] + "  ·  CPU / network / memory  ·  motion follows activity", t.faint).clip();
  if (!st.legend) return col({std::move(canvas), std::move(footer)}).gap(ui.lh * 0.5f).pad(ui.ch * 2, ui.lh * 0.6f);
  return col({std::move(canvas), std::move(legend), text("f focus  ·  l legend", t.faint), std::move(footer)}).gap(ui.lh * 0.5f).pad(ui.ch * 2, ui.lh * 0.6f);
}

}
