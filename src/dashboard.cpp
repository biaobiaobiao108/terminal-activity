#include "dashboard.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cctype>
#include <string>
#include <utility>

#include "axtui/axtui.hpp"
#include "chip.hpp"
#include "format.hpp"
#include "palette.hpp"

using namespace axtui;

namespace terminal_activity {
namespace {

struct Hasher {
  uint64_t h = 1469598103934665603ull;
  void mix(uint64_t v) { h = (h ^ v) * 1099511628211ull; }
  void number(double v) {
    uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof bits);
    mix(bits);
  }
  void text(std::string_view s) {
    mix(s.size());
    for (unsigned char c : s) mix(c);
  }
  void color(Color c) { mix(c.r); mix(c.g); mix(c.b); number(c.a); }
  void optional(const std::optional<Color>& c) {
    mix(c.has_value());
    if (c) color(*c);
  }
  void floats(const std::vector<float>& v) {
    mix(v.size());
    for (float f : v) number(f);
  }
};

void hash_node(Hasher& h, const Node& n) {
  h.mix(static_cast<uint64_t>(n.kind));
  h.mix(n.children.size());
  for (const Node& c : n.children) {
    if (c.region_) h.text(c.region_id_);
    else hash_node(h, c);
  }
  if (n.scroll_) h.number(n.scroll_->y);
  h.mix(n.spans.size());
  for (const Span& s : n.spans) {
    h.text(s.text);
    h.color(s.color);
    h.mix(s.bold);
  }
  h.mix(n.draw ? 1 : 0);
  h.optional(n.fill_);
  h.optional(n.border_);
  h.optional(n.hover_);
  h.optional(n.bar_);
  h.mix(static_cast<uint64_t>(n.align_));
  h.mix(n.one_line);
  h.mix(n.center_);
  h.mix(n.hug_);
  h.mix(n.block_);
  h.number(n.gap_);
  h.number(n.grow_);
  h.number(n.width_);
  h.number(n.height_);
  h.number(n.radius_);
  h.number(n.pad_x);
  h.number(n.pad_y);
  h.number(n.pad_left);
  h.number(n.scale_);
  h.number(n.content_);
  h.number(n.content_y);
}

Node as_region(Node n, std::string id, uint64_t extra = 0) {
  Hasher h;
  h.mix(extra);
  hash_node(h, n);
  return std::move(n).region(std::move(id), h.h);
}

// List rows can change independently while the panel and scroll position stay fixed.
void mark_rows(Node& n) {
  if (n.scroll_) {
    for (auto& content : n.children)
      for (auto& item : content.children) item = as_region(std::move(item), "row");
    return;
  }
  for (auto& child : n.children) mark_rows(child);
}

Node chip_panel(Node n, std::string id, const Hasher& grid) {
  auto mark = [&](auto&& self, Node& node) -> void {
    if (node.draw || node.kind == Node::Kind::Text) {
      const uint64_t version = node.draw ? grid.h : 0;
      node = as_region(std::move(node), "value", version);
      return;
    }
    for (auto& child : node.children) self(self, child);
  };
  mark(mark, n);
  return as_region(std::move(n), std::move(id));
}

Node as_region(Node n, std::string id, const Hasher& extra) {
  return as_region(std::move(n), std::move(id), extra.h);
}

// Lays chips out in `columns`, vertically centered and capped at `max_h`.
Node chip_grid(std::vector<Chip> chips, int columns, float max_h) {
  return custom(-1, -1, [chips = std::move(chips), columns, max_h](Paint& p, Rect r) {
    if (chips.empty() || columns <= 0) return;
    const int rows = (static_cast<int>(chips.size()) + columns - 1) / columns;
    const float gap = std::max(2.f, std::round(p.font.advance() * 0.5f));
    const float w = (r.w - gap * static_cast<float>(columns - 1)) / static_cast<float>(columns);
    float h = (r.h - gap * static_cast<float>(rows - 1)) / static_cast<float>(rows);
    if (max_h > 0) h = std::min(h, max_h);
    if (w <= 0 || h <= 0) return;
    const float top = r.y + std::floor((r.h - (h * static_cast<float>(rows) + gap * static_cast<float>(rows - 1))) / 2);
    for (size_t i = 0; i < chips.size(); ++i) {
      const int row = static_cast<int>(i) / columns, column = static_cast<int>(i) % columns;
      const Rect cell{r.x + static_cast<float>(column) * (w + gap), top + static_cast<float>(row) * (h + gap), w, h};
      draw_chip(p, cell, chips[i], std::min(w, h) * 0.2f);
    }
  });
}

// Two filled time series sharing one scale.
Node area_plot(std::vector<float> a, Color ca, std::vector<float> b, Color cb) {
  return custom(-1, -1, [a = std::move(a), b = std::move(b), ca, cb](Paint& p, Rect r) {
    if (r.w < 4 || r.h < 4) return;
    float hi = 1;  // bytes a second: at least 1, so an idle network is a flat line
    for (float v : a) hi = std::max(hi, v);
    for (float v : b) hi = std::max(hi, v);
    const float thick = std::max(1.5f, p.font.advance() * 0.14f);
    const float base = r.bottom();
    const float tall = r.h - thick;
    auto series = [&](const std::vector<float>& v, Color c) {
      if (v.size() < 2) return;
      std::vector<std::pair<float, float>> pts;
      pts.reserve(v.size());
      for (size_t i = 0; i < v.size(); ++i) {
        const float x = r.x + r.w * static_cast<float>(i) / static_cast<float>(v.size() - 1);
        pts.emplace_back(x, base - tall * (v[i] / hi));
      }
      p.canvas.area(pts, base, c.alpha(0.40f), c.alpha(0.03f));
      for (size_t i = 1; i < pts.size(); ++i)
        p.canvas.line(pts[i - 1].first, pts[i - 1].second, pts[i].first, pts[i].second, thick, c);
    };
    series(a, ca);
    series(b, cb);
  });
}

Node header(Ui& ui, const Rates& r, bool paused) {
  const Theme& t = ui.theme;
  const std::string machine = r.cpu_model.empty() ? "This computer" : r.cpu_model;
  const std::string facts = machine + "  ·  " + std::to_string(r.logical_cpus) + " cores  ·  " +
                            size_text(static_cast<double>(r.memory.total), 1024) + " memory  ·  up " +
                            uptime_text(r.uptime_s);
  const bool sample_error = !r.sample_error.empty(), slow_error = !r.slow_error.empty();
  const std::string state = paused ? "paused" : sample_error ? "error" : slow_error ? "slow error"
                                           : r.interval > 0 ? "live" : "measuring";
  return as_region(row({text("terminal-activity", t.strong, true).scale(1.4f), text(facts, t.muted).clip().grow(),
                        text(state, paused || slow_error ? t.amber : sample_error ? t.red : t.faint)})
                        .gap(ui.ch * 2)
                        .center(),
                   "header");
}

// Temperature is separated from the compact charts for legibility.
Node temperatures(Ui& ui, const Rates& r) {
  const Palette pal(ui.theme);
  const bool pending = r.at == 0;
  auto reading = [&](const char* name, std::optional<double> value, Color color) {
    const std::string shown = pending ? "..." : temperature_text(value);
    return row({text(name, ui.theme.muted, true),
                text(shown, value ? color : ui.theme.faint, true).scale(2.0f)}).gap(ui.ch).center().grow();
  };
  return as_region(row({reading("CPU", r.temperatures.cpu_c, pal.coral),
                        reading("GPU", r.temperatures.gpu_c, pal.cyan),
                        text("TEMP", ui.theme.faint).clip()})
                       .gap(ui.ch * 2)
                       .center(),
                   "temperatures");
}

Node cpu_panel(Ui& ui, const Rates& r) {
  const Palette pal(ui.theme);
  std::vector<Chip> chips;
  chips.reserve(r.cores.size());
  for (double u : r.cores) {
    Chip c{std::to_string(static_cast<int>(std::lround(u * 100))), pal.cream, ink_for(pal.cream)};
    if (u < 0.08) c.fill = pal.dim, c.ink = pal.grey;
    else if (u >= 0.5) c.fill = pal.coral, c.ink = ink_for(c.fill);
    chips.push_back(std::move(c));
  }
  const int columns = static_cast<int>(std::clamp<size_t>((r.cores.size() + 1) / 2, 1, 14));
  Hasher extra;
  for (const Chip& chip : chips) {
    extra.text(chip.label);
    extra.color(chip.fill);
    extra.color(chip.ink);
  }
  return chip_panel(panel(ui, "CPU  " + percent_text(r.cpu),
                         col({chip_grid(std::move(chips), columns, ui.lh * 2.2f).grow(),
                              text(std::to_string(r.logical_cpus) + " cores  ·  load " + (r.load1 < 0 ? std::string("—") : printf_text("%.1f", r.load1)), ui.theme.faint).clip()})
                             .gap(ui.lh * 0.3f)),
                   "cpu", extra);
}

// Each chip represents 1/40 of RAM, coloured by memory category.
Node memory_panel(Ui& ui, const Rates& r) {
  const Palette pal(ui.theme);
  const Theme& t = ui.theme;
  const Memory& m = r.memory;
  const double total = m.total ? static_cast<double>(m.total) : 1;
  struct Part {
    double bytes;
    Color color;
  };
#ifndef __APPLE__
  const Part parts[] = {{static_cast<double>(m.used), pal.coral}, {total - m.used, pal.dim}};
#else
  const Part parts[] = {{static_cast<double>(m.app), pal.coral},        {static_cast<double>(m.wired), pal.maroon},
                        {static_cast<double>(m.compressed), pal.salmon}, {static_cast<double>(m.cached), pal.cream},
                        {static_cast<double>(m.free), pal.dim}};
#endif
  constexpr int kCells = 40;
  std::vector<Chip> chips;
  double edge = 0;
  size_t part = 0;
  for (int i = 0; i < kCells; ++i) {
    const double at = (i + 0.5) / kCells * total;
    while (part + 1 < sizeof parts / sizeof parts[0] && at > edge + parts[part].bytes) {
      edge += parts[part].bytes;
      ++part;
    }
    chips.push_back(Chip{"", parts[part].color, ink_for(pal.cream)});
  }
#ifndef __APPLE__
  Hasher memory_extra;
  for (const Chip& chip : chips) memory_extra.color(chip.fill);
  return chip_panel(panel(ui, "MEMORY  " + size_text(static_cast<double>(m.used), 1024) + " used",
                         col({chip_grid(std::move(chips), 20, ui.lh).grow(),
                              rich({{"■ used  ", pal.coral}, {"■ avail " + size_text(static_cast<double>(m.total - m.used), 1024), t.faint}}).clip()})),
                   "memory", memory_extra);
#else
  if (ui.width < ui.ch * 105) {
    Hasher memory_extra;
    for (const Chip& chip : chips) memory_extra.color(chip.fill);
    return chip_panel(panel(ui, "MEMORY  " + size_text(static_cast<double>(m.used), 1024) + " used",
                           col({chip_grid(std::move(chips), 20, ui.lh).grow(),
                                rich({{"■ app  ", pal.coral}, {"■ wired  ", pal.maroon}, {"■ compressed", pal.salmon}}).clip(),
                                rich({{"■ cached  ", pal.cream}, {"■ free  ", pal.grey}, {"swap " + size_text(static_cast<double>(m.swap_used), 1024), t.faint}}).clip()})
                               .gap(ui.lh * 0.1f)),
                     "memory", memory_extra);
  }
  Hasher memory_extra;
  for (const Chip& chip : chips) memory_extra.color(chip.fill);
  return chip_panel(panel(ui, "MEMORY  " + size_text(static_cast<double>(m.used), 1024) + " used",
                         col({chip_grid(std::move(chips), 20, ui.lh * 1.2f).grow(),
                              rich({{"■ ", pal.coral}, {"app  ", t.fg}, {"■ ", pal.maroon}, {"wired", t.fg}}).clip(),
                              rich({{"■ ", pal.salmon}, {"compressed  ", t.fg}, {"■ ", pal.cream}, {"cached", t.fg}}).clip(),
                              rich({{"■ ", pal.dim}, {"free  ", t.fg}, {"swap " + size_text(static_cast<double>(m.swap_used), 1024), t.faint}}).clip()})
                             .gap(ui.lh * 0.2f)),
                   "memory", memory_extra);
#endif
}

Node network_panel(Ui& ui, const Rates& r) {
  const Palette pal(ui.theme);
  const Theme& t = ui.theme;
  std::vector<Node> lines;
  lines.push_back(rich({{"↓ " + size_text(r.rx) + "/s", pal.cyan}, {"   ↑ " + size_text(r.tx) + "/s", pal.coral}}).clip());
  lines.push_back(area_plot(r.rx_hist, pal.cyan, r.tx_hist, pal.coral).grow());
  if (!r.network_enabled) lines.push_back(text("Process network disabled", t.faint).clip());
  else if (!r.has_process_net) lines.push_back(text("Per-process net —", t.faint).clip());
  else if (!r.interfaces.empty()) {
    const InterfaceRate& top = r.interfaces.front();
    lines.push_back(text(top.name + "  ↓ " + size_text(top.in) + "/s  ↑ " + size_text(top.out) + "/s", t.faint).clip());
  }
  Hasher extra;
  extra.floats(r.rx_hist);
  extra.floats(r.tx_hist);
  return as_region(panel(ui, "NETWORK", col(std::move(lines)).gap(ui.lh * 0.3f)), "network", extra);
}

Node cycles_panel(Ui& ui, const Rates& r) {
  const Palette pal(ui.theme);
  const Theme& t = ui.theme;
  Hasher extra;
  extra.floats(r.cycles_hist);
  extra.floats(r.ipc_hist);
  if (!r.has_cycles) return as_region(panel(ui, "CYCLES", text("Counters unavailable", t.faint)), "cycles", extra);
  std::vector<float> giga;
  giga.reserve(r.cycles_hist.size());
  for (float v : r.cycles_hist) giga.push_back(v / 1e9f);
  ChartOptions options;
  options.color = pal.coral;
  options.min = 0.f;
  std::vector<Node> lines;
  lines.push_back(rich({{count_text(r.cycles) + " cycles/s", pal.coral}, {"   IPC " + (r.has_ipc ? printf_text("%.2f", r.ipc) : std::string("—")), t.fg}}).clip());
  lines.push_back(line_chart(ui, std::move(giga), options).grow());
#ifndef _WIN32
  lines.push_back(text("page-ins " + count_text(r.pageins) + "/s  ·  " + printf_text("%.0f", r.span(r.cycles_hist.size())) + "s history", t.faint).clip());
#endif
  return as_region(panel(ui, "CYCLES", col(std::move(lines)).gap(ui.lh * 0.3f)), "cycles", extra);
}

Node band(Ui& ui, const Rates& r, DashState& st) {
  if (ui.height < ui.lh * 26) {
    const Theme& t = ui.theme;
    auto cpu = std::move(text("CPU " + percent_text(r.cpu), t.fg).clip().grow()).on_click([&st] { st.detail = Detail::Cpu; });
    auto mem = std::move(text("MEM " + size_text(static_cast<double>(r.memory.used), 1024), t.fg).clip().grow()).on_click([&st] { st.detail = Detail::Memory; });
    auto net = std::move(text("NET ↓ " + size_text(r.rx) + "/s  ↑ " + size_text(r.tx) + "/s", t.fg).clip().grow()).on_click([&st] { st.detail = Detail::Network; });
    auto cyc = std::move(text(r.has_cycles ? "CYC " + count_text(r.cycles) + "/s" : "CYC —", t.fg).clip().grow()).on_click([&st] { st.detail = Detail::Cycles; });
    return as_region(panel(ui, "OVERVIEW", col({row({std::move(cpu), std::move(mem)}).gap(ui.ch),
                                                row({std::move(net), std::move(cyc)}).gap(ui.ch)}).gap(ui.lh * 0.2f)),
                     "band");
  }
  auto cpu = std::move(cpu_panel(ui, r)).on_click([&st] { st.detail = Detail::Cpu; });
  auto mem = std::move(memory_panel(ui, r)).on_click([&st] { st.detail = Detail::Memory; });
  auto net = std::move(network_panel(ui, r)).on_click([&st] { st.detail = Detail::Network; });
  auto cyc = std::move(cycles_panel(ui, r)).on_click([&st] { st.detail = Detail::Cycles; });
  if (ui.width < ui.ch * 105) {
    return col({row({std::move(cpu).grow(), std::move(mem).grow()}).gap(ui.ch).grow(),
                row({std::move(net).grow(), std::move(cyc).grow()}).gap(ui.ch).grow()})
        .gap(ui.lh * 0.3f).height(ui.lh * 12);
  }
  return row({std::move(cpu).grow(), std::move(mem).grow(), std::move(net).grow(), std::move(cyc).grow()})
      .gap(ui.ch * 2).height(ui.lh * 9.5f);
}

int column_for(Sort by) {
  switch (by) {
    case Sort::Cpu: return 2;
    case Sort::Cycles: return 3;
    case Sort::Memory: return 5;
    case Sort::Disk: return 6;
    case Sort::Network: return 7;
    default: return 2;
  }
}

Node processes_panel(Ui& ui, const Rates& r, DashState& st, const std::vector<const ProcessRate*>& rows) {
  const Palette pal(ui.theme);
  const Theme t = ui.theme;
  const bool compact = ui.width < ui.ch * 105;
  const bool narrow = ui.width < ui.ch * 55;
  const std::vector<Column> all_columns = {{"PROCESS", 0, false}, {"PID", 6, true},    {"CPU %", 7, true},
                                       {"CYCLES/S", 9, true}, {"IPC", 5, true},    {"MEMORY", 8, true},
                                       {"DISK R+W/S", 11, true}, {"NET/S", 22, true}};
  std::vector<int> mapping = narrow     ? std::vector<int>{0, 1, 2}
                              : compact ? std::vector<int>{0, 2, 5, 6}
                                        : std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7};
  std::erase_if(mapping, [&](int c) {
    return (c == 3 && !r.has_cycles) || (c == 4 && !r.has_ipc) ||
           (c == 6 && !r.has_process_disk) || (c == 7 && !r.has_process_net);
  });
  std::vector<Column> columns;
  for (int c : mapping) columns.push_back(all_columns[static_cast<size_t>(c)]);
  auto cell = [&rows, t, mapping, pal](size_t i, size_t column) -> Cell {
    const size_t c = static_cast<size_t>(mapping[column]);
    const ProcessRate& p = *rows[i];
    const std::string none = "–";
    switch (c) {
      case 0: return Cell(p.name);
      case 1: return Cell(std::to_string(p.pid), t.faint);
      case 2: {
        if (!p.has_cpu) return Cell(none, t.faint);
        return Cell(printf_text("%.1f", p.cpu), p.cpu >= 50 ? pal.coral : p.cpu >= 5 ? t.fg : t.faint, p.cpu >= 50);
      }
      case 3: return p.has_cycles ? Cell(count_text(p.cycles), t.fg) : Cell(none, t.faint);
      case 4: return p.has_ipc ? Cell(printf_text("%.2f", p.ipc), t.fg) : Cell(none, t.faint);
      case 5: return p.has_memory ? Cell(size_text(static_cast<double>(p.footprint), 1024), t.fg) : Cell(none, t.faint);
      case 6: return p.has_disk ? Cell(size_text(p.disk_total()) + "/s", pal.cyan) : Cell(none, t.faint);
      case 7:
        if (!p.has_net) return Cell(none, t.faint);
        return Cell("↓ " + size_text(p.net_in) + "  ↑ " + size_text(p.net_out), pal.cyan);
    }
    return Cell("");
  };
  TableOptions options;
  options.vim = true;
  options.defer_enter = st.kill_arm.has_value();
  auto sorted = std::find(mapping.begin(), mapping.end(), column_for(st.sort));
  options.sorted = sorted == mapping.end() ? -1 : static_cast<int>(sorted - mapping.begin());
  options.descending = true;
  options.on_sort = [&st, mapping](size_t c) {
    switch (mapping[c]) {
      case 2: st.sort = Sort::Cpu; break;
      case 3: st.sort = Sort::Cycles; break;
      case 5: st.sort = Sort::Memory; break;
      case 6: st.sort = Sort::Disk; break;
      case 7: st.sort = Sort::Network; break;
      default: return;
    }
    st.selected = 0;
  };
  options.on_open = [&st](size_t i) {
    if (i < st.last_processes.size()) {
      st.detail_process = st.last_processes[i];
      st.detail = Detail::Process;
    }
  };
  Node result = panel(ui, "PROCESSES  " + std::to_string(rows.size()) + "  ·  by " + sort_name(st.sort),
                      table(ui, "processes", columns, rows.size(), st.selected, cell, options));
  mark_rows(result);
  return as_region(std::move(result), "processes");
}

Node connections_panel(Ui& ui, const Rates& r, size_t& selected) {
  const Theme& t = ui.theme;
  const std::string title = "CONNECTIONS  " + std::to_string(r.established) + " established  ·  " +
                            std::to_string(r.listening) + " listening";
  auto& open = ui.state<std::vector<const Connection*>>("open-connections");
  open.clear();
  for (const Connection& c : *r.connections)
    if (c.state == "ESTABLISHED" && !c.remote.empty()) open.push_back(&c);
  if (!r.network_enabled)
    return as_region(panel(ui, "CONNECTIONS", text("Disabled with --no-network", t.faint)), "connections");
  if (open.empty())
    return as_region(panel(ui, title, text("No established connections visible.", t.faint)), "connections");
  Node result = panel(ui, title, list(ui, "connections", open.size(), selected, [&open, &t](size_t i, bool) {
    const Connection& c = *open[i];
    return rich({{c.process + "   ", t.strong}, {c.local + "  →  " + c.remote, t.fg}, {"   " + c.protocol, t.faint}}).clip();
  }, {0, {}, true}));
  mark_rows(result);
  return as_region(std::move(result), "connections");
}

}

Node view_region(Node node, std::string name, const std::vector<float>& data) {
  Hasher extra;
  extra.floats(data);
  return as_region(std::move(node), std::move(name), extra);
}

bool can_sort(const Rates& r, Sort by) {
  if (by == Sort::Cycles) return r.has_cycles;
  if (by == Sort::Disk) return r.has_process_disk;
  if (by == Sort::Network) return r.has_process_net;
  return true;
}

const char* sort_name(Sort by) {
  switch (by) {
    case Sort::Cpu: return "CPU";
    case Sort::Cycles: return "cycles";
    case Sort::Memory: return "memory";
    case Sort::Disk: return "disk";
    case Sort::Network: return "network";
    default: return "CPU";
  }
}

std::vector<const ProcessRate*> ranked(const Rates& r, Sort by) {
  std::vector<const ProcessRate*> rows;
  rows.reserve(r.processes.size());
  for (const ProcessRate& p : r.processes)
    if (p.has_memory || p.has_cpu || p.has_cycles || p.has_disk || p.has_net || p.sockets) rows.push_back(&p);
  auto key = [by](const ProcessRate& p) -> double {
    switch (by) {
      case Sort::Cpu: return p.has_cpu ? p.cpu : -1;
      case Sort::Cycles: return p.has_cycles ? p.cycles : -1;
      case Sort::Memory: return p.has_memory ? static_cast<double>(p.footprint) : -1;
      case Sort::Disk: return p.has_disk ? p.disk_total() : -1;
      case Sort::Network: return p.has_net ? p.net_in + p.net_out : -1;
      default: return p.has_cpu ? p.cpu : -1;
    }
  };
  std::stable_sort(rows.begin(), rows.end(), [&key](const ProcessRate* a, const ProcessRate* b) { return key(*a) > key(*b); });
  return rows;
}

void handle_termination(Ui& ui, const Rates& r, DashState& st, ProcessId target, bool allow_arm) {
  const double now = ui.now;
  const bool arm = allow_arm && !st.filtering && ui.pressed_exact('K');
  const Event* e = ui.event();
  const bool confirm = allow_arm && ui.pressed(Key::Enter) && !e->ctrl && !e->alt && !e->shift;
  if (st.kill_arm && (!allow_arm || st.filtering || now >= st.kill_arm->until || st.kill_arm->target != target ||
                      ui.input_sequence() != st.kill_arm->sequence + (confirm ? 1 : 0)))
    st.kill_arm.reset();
  if (st.kill_notice && now >= st.kill_notice->until) st.kill_notice.reset();
  if (arm || (confirm && st.kill_arm)) {
    const auto found = std::find_if(r.processes.begin(), r.processes.end(),
                                    [&](const ProcessRate& p) { return p.id() == target; });
    if (!target.pid || found == r.processes.end()) {
      st.kill_arm.reset();
    } else if (confirm) {
      const ProcessId armed = st.kill_arm->target;
      const std::string name = st.kill_arm->name;
      st.kill_arm.reset();
      const std::string error = terminate_process(armed);
      if (error.empty())
        st.kill_notice = DashState::KillNotice{"Termination requested: " + name + "  ·  PID " + std::to_string(armed.pid), false, now + 3};
      else
        st.kill_notice = DashState::KillNotice{std::move(error), true, now + 3};
    } else {
      st.kill_arm = DashState::KillArm{target, ui.input_sequence(), found->name, now + 3};
    }
  }
  if (st.kill_arm) ui.next_frame(std::max(0.0, st.kill_arm->until - now));
  if (st.kill_notice) ui.next_frame(std::max(0.0, st.kill_notice->until - now));
}

std::optional<Node> termination_status(Ui& ui, const DashState& st) {
  if (st.kill_arm)
    return text("Enter: terminate PID " + std::to_string(st.kill_arm->target.pid) + "  ·  Esc: cancel  ·  " + st.kill_arm->name,
                ui.theme.amber)
        .clip();
  if (st.kill_notice) return text(st.kill_notice->text, st.kill_notice->error ? ui.theme.red : ui.theme.fg).clip();
  return std::nullopt;
}

Node dashboard(Ui& ui, const Rates& r, DashState& st, bool paused) {
  // Scratch pointers only live for this build. Table cells are created synchronously.
  auto& rows = ui.state<std::vector<const ProcessRate*>>("process-rows");
  rows.clear();
  // Fingerprint the values ranked() sorts by, so an in-place mutation of the
  // same Rates object still invalidates the cache.
  uint64_t fingerprint = 1469598103934665603ull;
  auto mix = [&fingerprint](uint64_t v) { fingerprint = (fingerprint ^ v) * 1099511628211ull; };
  mix(r.processes.size());
  mix(static_cast<uint64_t>(st.sort));
  mix(std::hash<std::string>{}(st.filter));
  for (const ProcessRate& proc : r.processes) {
    mix(static_cast<uint64_t>(proc.pid));
    mix(proc.started);
    mix(std::hash<std::string_view>{}(proc.name));
    uint64_t bits = 0;
    const bool any = proc.has_memory || proc.has_cpu || proc.has_cycles || proc.has_disk || proc.has_net || proc.sockets;
    mix(any ? 1 : 0);
    switch (st.sort) {
      case Sort::Cpu: { const double v = proc.has_cpu ? proc.cpu : -1; std::memcpy(&bits, &v, sizeof bits); break; }
      case Sort::Cycles: { const double v = proc.has_cycles ? proc.cycles : -1; std::memcpy(&bits, &v, sizeof bits); break; }
      case Sort::Memory: { const double v = proc.has_memory ? static_cast<double>(proc.footprint) : -1; std::memcpy(&bits, &v, sizeof bits); break; }
      case Sort::Disk: { const double v = proc.has_disk ? proc.disk_total() : -1; std::memcpy(&bits, &v, sizeof bits); break; }
      case Sort::Network: { const double v = proc.has_net ? proc.net_in + proc.net_out : -1; std::memcpy(&bits, &v, sizeof bits); break; }
      default: break;
    }
    mix(bits);
  }
  if (st.ranked_valid && st.ranked_fingerprint == fingerprint) {
    rows.reserve(st.ranked_rows.size());
    for (const size_t index : st.ranked_rows)
      if (index < r.processes.size()) rows.push_back(&r.processes[index]);
  } else {
    rows = ranked(r, st.sort);
    auto contains = [](std::string_view text, std::string_view needle) {
      if (needle.empty()) return true;
      for (size_t i = 0; i + needle.size() <= text.size(); ++i) {
        size_t j = 0;
        while (j < needle.size() &&
               std::tolower(static_cast<unsigned char>(text[i + j])) == std::tolower(static_cast<unsigned char>(needle[j])))
          ++j;
        if (j == needle.size()) return true;
      }
      return false;
    };
    const std::string& pid_filter = st.filter;
    rows.erase(std::remove_if(rows.begin(), rows.end(), [&](const ProcessRate* proc) {
      if (st.filter.empty()) return false;
      if (contains(proc->name, pid_filter)) return false;
      const std::string pid = std::to_string(proc->pid);
      return pid.find(pid_filter) == std::string::npos;
    }), rows.end());
    st.ranked_fingerprint = fingerprint;
    st.ranked_valid = true;
    st.ranked_rows.clear();
    st.ranked_rows.reserve(rows.size());
    for (const ProcessRate* proc : rows)
      st.ranked_rows.push_back(static_cast<size_t>(proc - r.processes.data()));
  }
  if (st.selected != st.last_selected && st.selected < st.last_processes.size())
    st.selected_process = st.last_processes[st.selected];
  auto chosen = std::find_if(rows.begin(), rows.end(), [&](const ProcessRate* p) { return p->id() == st.selected_process; });
  if (chosen != rows.end()) st.selected = static_cast<size_t>(chosen - rows.begin());
  else st.selected = rows.empty() ? 0 : std::min(st.selected, rows.size() - 1);
  st.selected_process = rows.empty() ? ProcessId{} : rows[st.selected]->id();
  st.last_selected = st.selected;
  st.last_processes.clear();
  st.last_processes.reserve(rows.size());
  for (const auto* p : rows) st.last_processes.push_back(p->id());
  handle_termination(ui, r, st, st.selected_process, ui.focused("list:processes"));
  // Below this size the header, temperatures and cards squeeze the process
  // table until the panels overlap; show processes only, for managing them.
  const bool processes_only = ui.height < ui.lh * 20 || ui.width < ui.ch * 55;
  std::vector<Node> body;
  if (!processes_only) {
    body.push_back(header(ui, r, paused));
    body.push_back(temperatures(ui, r));
    body.push_back(band(ui, r, st));
  }
  if (st.filtering || !st.filter.empty()) {
    Node field = input(ui, "filter", st.filter, {"Filter processes by name or PID", [&st, &ui](const std::string&) {
      st.filtering = false; ui.focus("list:processes");
    }});
    Hasher extra;
    extra.text(st.filter);
    extra.number(static_cast<double>(ui.state<Editor>("input:filter").cursor()));
    extra.mix(st.filtering);
    extra.mix(ui.focused("input:filter"));
    body.push_back(as_region(std::move(field), "filter", extra));
  }
  body.push_back(processes_panel(ui, r, st, rows).grow(2));
  if (!processes_only && ui.height >= ui.lh * 36) body.push_back(connections_panel(ui, r, st.connection).grow(1));
  std::vector<std::pair<std::string, std::string>> hints;
  if (!processes_only && ui.width >= ui.ch * 90) hints.emplace_back("1-4", "inspect");
  if (processes_only)
    hints.insert(hints.end(), {{"j/k", "move"}, {"l", "open"}, {"K", "terminate"}, {"/", "filter"}, {"s", "sort"}, {"q", "quit"}});
  else
    hints.insert(hints.end(), {{"j/k", "move"}, {"l", "open"}, {"K", "terminate"}, {"/", "filter"}, {"e", "events"},
                                {"s", "sort"}, {"q", "quit"}});
  Node footer;
  if (auto status = termination_status(ui, st)) footer = std::move(*status);
  else footer = processes_only ? std::move(key_hints(ui, hints)).clip() : key_hints(ui, hints);
  body.push_back(as_region(std::move(footer), "footer"));
  return col(std::move(body)).gap(ui.lh * 0.4f).pad(ui.ch * 2, ui.lh * 0.5f);
}

}
