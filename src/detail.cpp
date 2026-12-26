#include "dashboard.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "axtui/axtui.hpp"
#include "format.hpp"
#include "palette.hpp"

using namespace axtui;
namespace terminal_activity {
namespace {
Node chart(Ui& ui, const std::string& title, const std::vector<float>& values, Color color, const std::string& scale) {
  ChartOptions opt;
  opt.color = color;
  opt.min = 0.f;
  float peak = 0;
  for (float value : values) if (std::isfinite(value)) peak = std::max(peak, value);
  const std::string label = scale + "  ·  peak " + count_text(peak);
  return panel(ui, title, col({view_region(line_chart(ui, values, opt).grow(), title, values), text(label, ui.theme.faint).clip()}).gap(ui.lh * 0.3f));
}
std::string span(const Rates& r, size_t n) {
  return "last ~" + printf_text("%.0f", r.span(n)) + "s  ·  auto scale from 0";
}
Node stats(Ui& ui, const std::string& title, const std::vector<std::string>& lines) {
  std::vector<Node> nodes;
  for (const auto& line : lines) nodes.push_back(text(line, ui.theme.fg).clip());
  return panel(ui, title, col(std::move(nodes)).gap(ui.lh * 0.45f));
}
}

Node detail_view(Ui& ui, const Rates& r, DashState& st) {
  const Palette pal(ui.theme);
  const bool process_detail = st.detail == Detail::Process;
  handle_termination(ui, r, st, process_detail ? st.detail_process : ProcessId{}, process_detail);
  std::vector<Node> body;
  std::string title;
  if (st.detail == Detail::Cpu) {
    title = "CPU / CORE";
    if (!r.cores.empty()) st.core = std::min(st.core, r.cores.size() - 1);
    const auto history = st.core < r.core_hist.size() ? r.core_hist[st.core] : std::vector<float>{};
    const double load = st.core < r.cores.size() ? r.cores[st.core] : 0;
    ChartOptions o; o.color = pal.coral; o.min = 0.f; o.max = 1.f;
    body.push_back(stats(ui, "CORE " + std::to_string(st.core + 1), {"Current " + percent_text(load), "h/l or ←/→ change core", "Overall " + percent_text(r.cpu) + "  ·  load " + (r.load1 < 0 ? std::string("—") : printf_text("%.2f", r.load1))}));
    body.push_back(panel(ui, "CORE ACTIVITY", col({view_region(line_chart(ui, history, o).grow(), "core", history), text("0–100%  ·  last ~" + printf_text("%.0f", r.span(history.size())) + "s", ui.theme.faint)})).grow());
    auto top = ranked(r, Sort::Cpu);
    std::vector<std::string> names;
    for (size_t i = 0; i < std::min<size_t>(5, top.size()); ++i) names.push_back(top[i]->name + "  " + printf_text("%.1f%%", top[i]->cpu));
    names.push_back("System-wide CPU leaders; per-core attribution unavailable");
    body.push_back(stats(ui, "BUSIEST PROCESSES", names));
  } else if (st.detail == Detail::Memory) {
    title = "MEMORY";
    const auto& m = r.memory;
#ifndef __APPLE__
    body.push_back(stats(ui, "PHYSICAL MEMORY", {"Used " + size_text(static_cast<double>(m.used), 1024),
      "Available " + size_text(static_cast<double>(m.total - m.used), 1024)}));
#ifdef __linux__
    body.push_back(stats(ui, "BREAKDOWN", {"Cached " + size_text(static_cast<double>(m.cached), 1024),
      "Free " + size_text(static_cast<double>(m.free), 1024) + "  ·  swap " + size_text(static_cast<double>(m.swap_used), 1024)}));
#endif
#else
    body.push_back(stats(ui, "BREAKDOWN", {"App " + size_text(m.app, 1024) + "  ·  wired " + size_text(m.wired, 1024),
      "Compressed " + size_text(m.compressed, 1024) + "  ·  cached " + size_text(static_cast<double>(m.cached), 1024),
      "Free " + size_text(static_cast<double>(m.free), 1024) + "  ·  swap " + size_text(static_cast<double>(m.swap_used), 1024)}));
#endif
#ifndef _WIN32
    body.push_back(chart(ui, "PAGE-INS / SECOND", r.pagein_hist, pal.coral, span(r, r.pagein_hist.size())).grow());
#endif
    auto top = ranked(r, Sort::Memory);
    std::vector<std::string> names;
    for (const auto* p : top) {
      if (!p->has_memory || names.size() == 5) break;
      names.push_back(p->name + "  " + size_text(static_cast<double>(p->footprint), 1024));
    }
    body.push_back(stats(ui, "LARGEST PROCESSES", names));
  } else if (st.detail == Detail::Network) {
    title = "NETWORK";
    body.push_back(stats(ui, "THROUGHPUT", {"Download " + size_text(r.rx) + "/s  ·  upload " + size_text(r.tx) + "/s",
      !r.network_enabled ? "Per-process network and connections disabled" : r.has_process_net ? "Per-process network available" : "Per-process network unavailable"}));
    body.push_back(row({chart(ui, "DOWNLOAD / SECOND", r.rx_hist, pal.cyan, span(r, r.rx_hist.size())).grow(),
                        chart(ui, "UPLOAD / SECOND", r.tx_hist, pal.coral, span(r, r.tx_hist.size())).grow()}).gap(ui.ch).grow());
    std::vector<std::string> interfaces;
    for (const auto& i : r.interfaces) interfaces.push_back(i.name + "  ↓ " + size_text(i.in) + "/s  ↑ " + size_text(i.out) + "/s");
    if (interfaces.empty()) interfaces.push_back("No active interface traffic");
    body.push_back(stats(ui, "INTERFACES", interfaces));
  } else if (st.detail == Detail::Cycles) {
    title = "CPU CYCLES";
    body.push_back(stats(ui, "CURRENT", {(r.has_cycles ? count_text(r.cycles) : std::string("—")) + " cycles/s  ·  IPC " + (r.has_ipc ? printf_text("%.2f", r.ipc) : std::string("—")),
#ifdef __linux__
      "Summed from readable process leaders; other threads excluded"}));
#else
      "Summed from readable process counters"}));
#endif
    if (r.has_cycles) body.push_back(chart(ui, "CYCLES / SECOND", r.cycles_hist, pal.coral, span(r, r.cycles_hist.size())).grow());
    if (r.has_ipc) body.push_back(chart(ui, "INSTRUCTIONS PER CYCLE", r.ipc_hist, pal.cyan, span(r, r.ipc_hist.size())).grow());
  } else if (st.detail == Detail::Process) {
    title = "PROCESS";
    const auto it = std::find_if(r.processes.begin(), r.processes.end(), [&](const ProcessRate& p) { return p.id() == st.detail_process; });
    if (it == r.processes.end()) body.push_back(stats(ui, "PROCESS EXITED", {"This process is no longer visible."}).grow());
    else {
      const auto& p = *it;
      body.push_back(stats(ui, p.name + "  ·  PID " + std::to_string(p.pid), {
        "CPU " + (p.has_cpu ? printf_text("%.1f%%", p.cpu) : std::string("—")) +
          "  ·  memory " + (p.has_memory ? size_text(static_cast<double>(p.footprint), 1024) : "—"),
        p.has_disk ? "Disk read " + size_text(p.disk_read) + "/s  ·  write " + size_text(p.disk_write) + "/s" : "Disk unavailable",
        p.has_net ? "Network ↓ " + size_text(p.net_in) + "/s  ↑ " + size_text(p.net_out) + "/s" : "Per-process network unavailable"}));
      const auto h = r.process_history(p.id());
      if (!h.cpu.empty()) {
        body.push_back(row({chart(ui, "CPU %", h.cpu, pal.coral, span(r, h.cpu.size())).grow(),
                            chart(ui, "MEMORY BYTES", h.memory, pal.cream, span(r, h.memory.size())).grow()}).gap(ui.ch).grow());
        if (p.has_disk || p.has_net) body.push_back(row({chart(ui, "DISK BYTES / S", h.disk, pal.cyan, span(r, h.disk.size())).grow(),
                            chart(ui, "NETWORK BYTES / S", h.network, pal.salmon, span(r, h.network.size())).grow()}).gap(ui.ch).grow());
      }
      std::vector<std::string> relatives;
      for (const auto& other : r.processes) {
        if (other.pid == p.ppid) relatives.push_back("Parent: " + other.name + "  ·  " + std::to_string(other.pid));
        else if (other.ppid == p.pid && relatives.size() < 5) relatives.push_back("Child: " + other.name + "  ·  " + std::to_string(other.pid));
      }
      if (relatives.empty()) relatives.push_back("No visible parent or child processes");
      body.push_back(stats(ui, "RELATED PROCESSES", relatives));
      std::vector<std::string> connections;
      for (const auto& c : *r.connections) {
        if (!c.owner.started || c.owner != p.id() || c.remote.empty()) continue;
        connections.push_back(c.local + " → " + c.remote);
        if (connections.size() == 4) break;
      }
      if (connections.empty()) connections.push_back(r.network_enabled ? "No visible remote connections" : "Connections disabled");
      body.push_back(stats(ui, "CONNECTIONS", connections));
    }
  } else {
    title = "ACTIVITY EVENTS";
    if (r.events.empty()) body.push_back(stats(ui, "RECENT", {"No threshold crossings observed yet.", "CPU ≥80%  ·  network ≥10 MB/s  ·  swap growth >64 MB"}).grow());
    else {
      st.event = std::min(st.event, r.events.size() - 1);
      const auto events = r.events;
      ListOptions options;
      options.vim = true;
      options.on_open = [&st, events](size_t i) {
        if (i < events.size() && events[events.size() - 1 - i].process.pid) {
          st.detail_process = events[events.size() - 1 - i].process;
          st.detail = Detail::Process;
        }
      };
      body.push_back(panel(ui, "RECENT  ·  j/k move  ·  l opens process", list(ui, "events", events.size(), st.event,
        [events, now = r.at, t = ui.theme](size_t i, bool) {
          const auto& e = events[events.size() - 1 - i];
          return text(printf_text("%.0f", std::max(0.0, now - e.at)) + "s ago  ·  " + e.description, t.fg).clip();
        }, options)).grow());
      body.push_back(text("CPU ≥80%  ·  network ≥10 MB/s  ·  swap growth >64 MB", ui.theme.faint).clip());
    }
  }
  if (!r.sample_error.empty()) title += "  ·  error";
  body.insert(body.begin(), text(title, ui.theme.strong, true).scale(1.3f));
  if (auto status = termination_status(ui, st)) body.push_back(std::move(*status));
  else if (process_detail)
    body.push_back(key_hints(ui, {{"esc", "back"}, {"K", "terminate"}, {"space", "pause"}, {"q", "quit"}}));
  else body.push_back(key_hints(ui, {{"esc", "back"}, {"space", "pause"}, {"q", "quit"}}));
  for (size_t i = 0; i < body.size(); ++i)
    body[i] = view_region(std::move(body[i]), "detail:" + title + std::to_string(i));
  return col(std::move(body)).gap(ui.lh * 0.5f).pad(ui.ch * 2, ui.lh * 0.6f);
}
}
