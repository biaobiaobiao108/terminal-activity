#include <algorithm>
#include <charconv>
#include <chrono>
#include <string_view>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>

#include "axtui/axtui.hpp"
#include "axtui/png.hpp"
#include "axtui/test.hpp"
#include "dashboard.hpp"
#include "format.hpp"
#include "live.hpp"
#include "model.hpp"
#include "sample.hpp"
#include "wall.hpp"

using namespace axtui;
using namespace terminal_activity;

#ifndef KPOP_VERSION
#define KPOP_VERSION "dev"
#endif

namespace {

const char* kHelp =
    "kpop: watch system's CPU cycles, memory, network and processes.\n\n"
    "  kpop                     the live view. It needs a terminal with the kitty graphics protocol,\n"
    "                             such as Rex, Ghostty, kitty or WezTerm\n"
    "  kpop --dump              print one reading as text, then exit\n"
    "  kpop --shot <file.png>   draw one frame to a picture, without a terminal\n"
    "                             (about 5 seconds for dashboard, one sample for wall, to collect readings first)\n"
    "  --size <cols>x<rows>       the size of that picture, in characters (default 120x40;\n"
    "                             large sizes shrink cells to cap total pixels at 16M)\n"
    "  --at <seconds>             how far into the wall --shot draws, for --view wall (default 0)\n"
    "  --view <name>              dashboard or wall, for the live view and --shot (default dashboard)\n\n"
    "  --interval <seconds>       how often to sample in the live view and --dump, from 0.5 to 60 (default 1)\n"
    "  --sort <name>              cpu, cycles, memory, disk or network (default cpu)\n"
    "  --no-network               don't read connections or per-process network (faster)\n"
    "  -h, --help                 this\n"
    "      --version              print the version and exit\n\n"
    "In the live view: w switches between the dashboard and the wall, s changes the sort,\n"
    "1–4 inspect cards, Enter opens a process, k requests termination, / filters, e shows events,\n"
    "space pauses, q quits. On the wall, r rerolls, f changes focus, l toggles the legend.\n";

enum class Mode { Live, Dump, Shot };
enum class View { Dashboard, Wall };

struct Options {
  Mode mode = Mode::Live;
  View view = View::Dashboard;
  double interval = 1;
  bool network = true;
  Sort sort = Sort::Cpu;
  std::string path;
  int cols = 120, rows = 40;
  double at = 0;
};

bool parse_sort(const std::string& s, Sort& out) {
  std::string wanted = s;
  for (char& c : wanted) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  for (int i = 0; i < static_cast<int>(Sort::Count); ++i) {
    const Sort candidate = static_cast<Sort>(i);
    std::string name = sort_name(candidate);
    for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (wanted == name) {
      out = candidate;
      return true;
    }
  }
  return false;
}

void sleep_seconds(double s) { std::this_thread::sleep_for(std::chrono::duration<double>(s)); }

bool stdout_failed() {
  if (std::fflush(stdout) != 0 || std::ferror(stdout)) {
    std::fprintf(stderr, "kpop: couldn't write stdout\n");
    return true;
  }
  return false;
}

// Linux opens perf counters only for a process seen in an earlier sample, so
// a primer update runs first: with only two samples the second would open the
// counters and no paired rate could be computed from them.
Rates measure(Monitor& monitor, const Options& o) {
  monitor.update(sample(o.network));
  monitor.update(sample(o.network));
  sleep_seconds(o.interval);
  return monitor.update(sample(o.network));
}

// Strict decimal parsing for --interval/--at: strtod alone accepts hex float,
// leading blanks and "inf", which then need range checks against surprises.
bool parse_seconds(const char* value, double& out) {
  if (!value || !*value) return false;
  if (*value == ' ' || *value == '\t') return false;
  char* end = nullptr;
  const double v = std::strtod(value, &end);
  if (end == value || *end != '\0') return false;
  // strtod accepts 0x hex floats and inf/nan spellings; reject them by shape.
  for (const char* p = value; *p; ++p) {
    const char c = *p;
    if ((c >= '0' && c <= '9') || c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-') continue;
    return false;
  }
  out = v;
  return true;
}

bool parse_size(std::string_view value, int& cols, int& rows) {
  const char* end = value.data() + value.size();
  const auto width = std::from_chars(value.data(), end, cols);
  if (width.ec != std::errc{} || width.ptr == end || *width.ptr != 'x') return false;
  const auto height = std::from_chars(width.ptr + 1, end, rows);
  return height.ec == std::errc{} && height.ptr == end &&
         cols >= 80 && cols <= 400 && rows >= 24 && rows <= 200;
}

int unavailable_sort(Sort sort) {
  std::fprintf(stderr, "Per-process %s counters unavailable\n", sort_name(sort));
  return 2;
}

int live(const Options& o) {
  Live live(o.interval, o.network);
  DashState st;
  st.sort = o.sort;
  WallState wall_state;
  bool on_wall = o.view == View::Wall;
  std::shared_ptr<const Rates> frame;  // owns the live frame while views borrow it
  RunOptions run_options;
  run_options.static_hover = true;
  run_options.loop.track_theme = true;
  run_options.loop.fps = 30;
  bool pending_sort = o.sort != Sort::Cpu && o.sort != Sort::Memory;
  bool invalid_sort = false;
  std::shared_ptr<const Rates> sort_seen;
  int sort_frames = 0;
  const int result = run([&](Ui& ui) {
    frame = live.latest();
    if (!on_wall && pending_sort && frame->interval > 0) {
      // Counters can need a few samples to appear: Linux perf counters open
      // on the second sighting, so the first rate frame has none yet. Give up
      // after six rate frames, a sampling failure, or as soon as can_sort holds.
      if (frame != sort_seen) { sort_seen = frame; ++sort_frames; }
      const bool known = can_sort(*frame, o.sort);
      if (known || !frame->sample_error.empty() || sort_frames >= 6) {
        pending_sort = false;
        invalid_sort = !known;
        if (invalid_sort) ui.quit();
      }
    }
    if (!on_wall) {
      if (auto dialog = process_dialog(ui, *frame, st, live.paused())) return std::move(*dialog);
    }
    if (st.filtering) {
      if (ui.pressed(Key::Escape)) { st.filtering = false; st.filter.clear(); ui.focus("list:processes"); }
    } else {
      if (ui.pressed('q')) ui.quit();
      if (ui.pressed(Key::Escape)) { st.detail = Detail::None; ui.focus("list:processes"); }
      if (ui.pressed('w')) { on_wall = !on_wall; st.detail = Detail::None; }
      if (ui.pressed(' ')) live.set_paused(!live.paused());
      if (on_wall) {
        if (ui.pressed('r')) reroll(wall_state, *frame);
        if (ui.pressed('f')) wall_state.focus = (wall_state.focus + 1) % 4;
        if (ui.pressed('l')) wall_state.legend = !wall_state.legend;
      } else if (st.detail == Detail::None) {
        if (ui.pressed('s')) {
          pending_sort = false;
          do {
            st.sort = static_cast<Sort>((static_cast<int>(st.sort) + 1) % static_cast<int>(Sort::Count));
          } while (!can_sort(*frame, st.sort));
        }
        if (ui.pressed('/')) { st.filtering = true; ui.focus("input:filter"); }
        if (ui.pressed('1')) st.detail = Detail::Cpu;
        if (ui.pressed('2')) st.detail = Detail::Memory;
        if (ui.pressed('3')) st.detail = Detail::Network;
        if (ui.pressed('4')) st.detail = Detail::Cycles;
        if (ui.pressed('e')) st.detail = Detail::Events;
      } else if (st.detail == Detail::Cpu && !frame->cores.empty()) {
        if (ui.pressed(Key::Left)) st.core = (st.core + frame->cores.size() - 1) % frame->cores.size();
        if (ui.pressed(Key::Right)) st.core = (st.core + 1) % frame->cores.size();
      }
    }
    if (on_wall) return wall(ui, *frame, wall_state, live.paused());
    if (st.detail != Detail::None) return detail_view(ui, *frame, st);
    return dashboard(ui, *frame, st, live.paused());
  }, run_options);
  if (invalid_sort) return unavailable_sort(o.sort);
  return result;
}

// The wall only needs one rate reading, so it takes primer samples and a
// fixed short wait, then advances its clock by computation; the dashboard
// seeds charts with real history. Neither uses --interval.
int shot(const Options& o) {
  Monitor monitor;
  Rates rates;
  if (o.view == View::Wall) {
    monitor.update(sample(o.network));
    monitor.update(sample(o.network));
    sleep_seconds(0.5);
    rates = monitor.update(sample(o.network));
  } else {
    constexpr int seeds = 10;
    monitor.update(sample(o.network));
    for (int i = 0; i < seeds; ++i) {
      sleep_seconds(0.5);
      rates = monitor.update(sample(o.network));
    }
  }
  if (o.view == View::Dashboard && !can_sort(rates, o.sort)) return unavailable_sort(o.sort);
  DashState st;
  st.sort = o.sort;
  const bool on_wall = o.view == View::Wall;
  WallState wall_state = on_wall ? wall_at(rates, o.at) : WallState{};
  Tester tester(
      [&](Ui& ui) { return on_wall ? wall(ui, rates, wall_state, false) : dashboard(ui, rates, st, false); },
      TermSize{o.cols, o.rows, 17, 36});
  if (!tester.save(o.path)) {
    std::fprintf(stderr, "kpop: couldn't write %s\n", o.path.c_str());
    return 1;
  }
  return 0;
}

int dump(const Options& o) {
  Monitor monitor;
  const Rates r = measure(monitor, o);
  if (!can_sort(r, o.sort)) return unavailable_sort(o.sort);
  const std::string machine = r.cpu_model.empty() ? "this computer" : r.cpu_model;
  std::printf("%s, %d cores, %s memory, up %s, load %s\n\n", machine.c_str(), r.logical_cpus,
              size_text(static_cast<double>(r.memory.total), 1024).c_str(), uptime_text(r.uptime_s).c_str(),
              (r.load1 < 0 ? std::string("—") : printf_text("%.2f", r.load1)).c_str());
  std::printf("CPU       %s over %zu cores\n", percent_text(r.cpu).c_str(), r.cores.size());
  std::printf("Temp      CPU %s  ·  GPU %s\n", temperature_text(r.temperatures.cpu_c).c_str(),
              temperature_text(r.temperatures.gpu_c).c_str());
  const Memory& m = r.memory;
#ifndef __APPLE__
  std::printf("Memory    %s used of %s, %s available\n", size_text(static_cast<double>(m.used), 1024).c_str(),
              size_text(static_cast<double>(m.total), 1024).c_str(), size_text(static_cast<double>(m.total - m.used), 1024).c_str());
#else
  std::printf("Memory    %s used of %s: app %s, wired %s, compressed %s, cached %s, free %s\n",
              size_text(static_cast<double>(m.used), 1024).c_str(), size_text(static_cast<double>(m.total), 1024).c_str(),
              size_text(static_cast<double>(m.app), 1024).c_str(), size_text(static_cast<double>(m.wired), 1024).c_str(),
              size_text(static_cast<double>(m.compressed), 1024).c_str(), size_text(static_cast<double>(m.cached), 1024).c_str(),
              size_text(static_cast<double>(m.free), 1024).c_str());
#endif
#ifndef _WIN32
  std::printf("          swap %s  ·  page-ins %s/s  ·  faults %s/s\n",
              size_text(static_cast<double>(m.swap_used), 1024).c_str(), count_text(r.pageins).c_str(),
              count_text(r.faults).c_str());
#endif
  std::printf("Network   ↓ %s/s  ↑ %s/s", size_text(r.rx).c_str(), size_text(r.tx).c_str());
  for (size_t i = 0; i < r.interfaces.size() && i < 3; ++i)
    std::printf("  %s ↓ %s/s ↑ %s/s", r.interfaces[i].name.c_str(), size_text(r.interfaces[i].in).c_str(),
                size_text(r.interfaces[i].out).c_str());
  if (r.has_ipc) std::printf("\nCycles    %s cycles/s  ·  IPC %s  ·  %s instructions/s\n", count_text(r.cycles).c_str(),
              printf_text("%.2f", r.ipc).c_str(), count_text(r.instructions).c_str());
  else if (r.has_cycles) std::printf("\nCycles    %s cycles/s\n", count_text(r.cycles).c_str());
  else std::printf("\nCycles    —\n");
  if (r.has_disk) std::printf("Disk      read %s/s  ·  write %s/s\n\n", size_text(r.disk_read).c_str(), size_text(r.disk_write).c_str());

  else std::printf("Disk      —\n\n");
  const auto rows = ranked(r, o.sort);
  std::printf("Top processes by %s\n", sort_name(o.sort));
  std::printf("  %7s %6s %9s %5s %9s %10s  %-18s %s\n", "PID", "CPU %", "CYCLES/S", "IPC", "MEMORY", "DISK R+W/S", "NET/S", "NAME");
  for (size_t i = 0; i < rows.size() && i < 15; ++i) {
    const ProcessRate& p = *rows[i];
    const std::string net = p.has_net ? "↓ " + size_text(p.net_in) + " ↑ " + size_text(p.net_out) : "–";
    std::printf("  %7d %6s %9s %5s %9s %10s  %-18s %s\n", p.pid,
                p.has_cpu ? printf_text("%.1f", p.cpu).c_str() : "–",
                p.has_cycles ? count_text(p.cycles).c_str() : "–",
                p.has_ipc ? printf_text("%.2f", p.ipc).c_str() : "–",
                p.has_memory ? size_text(static_cast<double>(p.footprint), 1024).c_str() : "–",
                p.has_disk ? size_text(p.disk_total()).c_str() : "–", net.c_str(), p.name.c_str());
  }

  std::printf("\nConnections: %zu established, %zu listening", r.established, r.listening);
  if (!o.network) std::printf(" (skipped with --no-network)");
  std::printf("\n");
  size_t shown = 0;
  for (const Connection& c : r.connections) {
    if (c.state != "ESTABLISHED" || c.remote.empty()) continue;
    std::printf("  %-18s %s -> %s  %s\n", c.process.c_str(), c.local.c_str(), c.remote.c_str(), c.protocol.c_str());
    if (++shown == 10) break;
  }
  return stdout_failed() ? 1 : 0;
}

}

int main(int argc, char** argv) try {
  Options o;
  bool help = false;
  bool version = false;
  bool saw_dump = false, saw_shot = false, saw_size = false, saw_at = false, saw_view = false;
  auto value_of = [&](const char* option, int& i) -> const char* {
    if (i + 1 >= argc || argv[i + 1][0] == '-') {
      std::fprintf(stderr, "kpop: %s needs a value\n", option);
      return nullptr;
    }
    return argv[++i];
  };
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "-h" || a == "--help") {
      help = true;
      break;  // options after --help are not parsed
    } else if (a == "--dump") {
      o.mode = Mode::Dump;
      saw_dump = true;
    } else if (a == "--no-network") {
      o.network = false;
    } else if (a == "--version") {
      version = true;
      break;
    } else if (a == "--shot") {
      const char* value = value_of("--shot", i);
      if (!value) return 2;
      if (!*value) {
        std::fprintf(stderr, "kpop: --shot needs a file name\n");
        return 2;
      }
      o.mode = Mode::Shot;
      o.path = value;
      saw_shot = true;
    } else if (a == "--size") {
      const char* value = value_of("--size", i);
      if (!value) return 2;
      saw_size = true;
      if (!parse_size(value, o.cols, o.rows)) {
        std::fprintf(stderr, "kpop: --size takes COLSxROWS, such as 120x40\n");
        return 2;
      }
    } else if (a == "--view") {
      const char* value = value_of("--view", i);
      if (!value) return 2;
      saw_view = true;
      const std::string v = value;
      if (v == "dashboard") o.view = View::Dashboard;
      else if (v == "wall") o.view = View::Wall;
      else {
        std::fprintf(stderr, "kpop: --view takes dashboard or wall\n");
        return 2;
      }
    } else if (a == "--at") {
      const char* value = value_of("--at", i);
      if (!value) return 2;
      saw_at = true;
      double v = 0;
      if (!parse_seconds(value, v) || !(v >= 0 && v <= 600)) {
        std::fprintf(stderr, "kpop: --at takes a number of seconds from 0 to 600\n");
        return 2;
      }
      o.at = v;
    } else if (a == "--interval") {
      const char* value = value_of("--interval", i);
      if (!value) return 2;
      double v = 0;
      if (!parse_seconds(value, v) || !(v >= 0.5 && v <= 60)) {
        std::fprintf(stderr, "kpop: --interval takes a number from 0.5 to 60\n");
        return 2;
      }
      o.interval = v;
    } else if (a == "--sort") {
      const char* value = value_of("--sort", i);
      if (!value) return 2;
      if (!parse_sort(value, o.sort)) {
        std::fprintf(stderr, "kpop: --sort takes cpu, cycles, memory, disk or network\n");
        return 2;
      }
    } else {
      std::fprintf(stderr, "kpop: unknown option %s\n\n%s", a.c_str(), kHelp);
      return 2;
    }
  }
  if (help) {
    std::fputs(kHelp, stdout);
    return stdout_failed() ? 1 : 0;
  }
  if (version) {
    std::puts("kpop " KPOP_VERSION);
    return stdout_failed() ? 1 : 0;
  }
  if (saw_dump && saw_shot) {
    std::fprintf(stderr, "kpop: --dump and --shot cannot be combined\n");
    return 2;
  }
  if (saw_size && o.mode != Mode::Shot) {
    std::fprintf(stderr, "kpop: --size only applies to --shot\n");
    return 2;
  }
  if (saw_view && o.mode == Mode::Dump) {
    std::fprintf(stderr, "kpop: --view does not apply to --dump\n");
    return 2;
  }
  if (saw_at && !(o.mode == Mode::Shot && o.view == View::Wall)) {
    std::fprintf(stderr, "kpop: --at only applies to --shot --view wall\n");
    return 2;
  }
  if (o.mode == Mode::Dump || o.view == View::Dashboard) {
#ifndef __APPLE__
    if (o.sort == Sort::Network) return unavailable_sort(o.sort);
#else
    if (o.sort == Sort::Network && !o.network) return unavailable_sort(o.sort);
#endif
#ifdef _WIN32
    if (o.sort == Sort::Disk) return unavailable_sort(o.sort);
#endif
  }
  switch (o.mode) {
    case Mode::Dump: return dump(o);
    case Mode::Shot: return shot(o);
    case Mode::Live: return live(o);
  }
  return 0;
} catch (const std::exception& error) {
  std::fprintf(stderr, "kpop: %s\n", error.what());
  return 1;
}
