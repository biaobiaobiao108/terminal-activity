// terminal_activity's rate maths, checked with readings made up here, and a check that the real readings
// on this Mac look sane. Nothing here draws or needs a terminal.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "axtui/test.hpp"
#include "chip.hpp"
#include "dashboard.hpp"
#include "format.hpp"
#include "live.hpp"
#include "model.hpp"
#include "palette.hpp"
#include "axtui/terminal.hpp"
#include "sample.hpp"
#include "wall.hpp"

using namespace terminal_activity;

static int failures = 0;
#define CHECK(x) ((x) ? void() : (void)(++failures, std::printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #x)))

static bool near(double a, double b) { return std::fabs(a - b) <= 1e-9 * std::max(1.0, std::fabs(b)); }

static Snapshot reading(double at) {
  Snapshot s;
  s.at = at;
  return s;
}

static Process process(int pid, uint64_t cpu_ns, uint64_t cycles, uint64_t instructions) {
  Process p;
  p.pid = pid;
  p.name = "proc" + std::to_string(pid);
  p.counters = true;
  p.cpu_ns = cpu_ns;
  p.cycles = cycles;
  p.instructions = instructions;
  return p;
}

static void cpu_and_memory() {
  Snapshot a = reading(10), b = reading(11);
  a.cores = {{100, 50, 850, 0}, {0, 0, 1000, 0}};
  b.cores = {{130, 70, 900, 0}, {0, 0, 2000, 0}};  // core 0: 50 busy of 100. Core 1: all idle
  a.memory.pageins = 100;
  b.memory.pageins = 160;
  Monitor m;
  m.update(a);
  const Rates r = m.update(b);
  CHECK(near(r.interval, 1));
  CHECK(r.cores.size() == 2);
  CHECK(near(r.cores[0], 0.5));
  CHECK(near(r.cores[1], 0));
  CHECK(near(r.cpu, 50.0 / 1100.0));
  CHECK(near(r.pageins, 60));
  CHECK(r.cpu_hist.size() == 1);
}

static void first_reading_has_no_rates() {
  Snapshot a = reading(5);
  a.cores = {{1, 1, 1, 0}};
  a.processes = {process(1, 1e9, 1e9, 1e9)};
  Monitor m;
  const Rates r = m.update(a);
  CHECK(r.interval == 0);
  CHECK(r.cpu == 0);
  CHECK(r.cycles == 0);
  CHECK(r.processes.size() == 1);
  CHECK(r.processes[0].cpu == 0);
}

static void network() {
  Snapshot a = reading(0), b = reading(1);
  a.interfaces = {{"lo0", true, true, 0, 0}, {"en0", true, false, 1000, 2000}, {"utun1", false, false, 0, 0}};
  b.interfaces = {{"lo0", true, true, 9000000, 9000000}, {"en0", true, false, 3000, 2500}, {"utun1", false, false, 50, 50}};
  Monitor m;
  m.update(a);
  const Rates r = m.update(b);
  CHECK(near(r.rx, 2000));  // loopback and interfaces that are down aren't counted
  CHECK(near(r.tx, 500));
  CHECK(r.interfaces.size() == 1);
  CHECK(r.interfaces[0].name == "en0");
}

static void processes() {
  Snapshot a = reading(0), b = reading(1);
  a.processes = {process(1, 0, 1000, 2000), process(2, 0, 5000, 5000)};
  b.processes = {process(1, 500000000, 3000, 8000), process(3, 0, 7000, 7000)};  // 2 has gone; 3 is new
  b.processes[0].has_net = true;
  b.processes[0].net_in = 4000;
  a.processes[0].has_net = true;
  a.processes[0].net_in = 1000;
  Monitor m;
  m.update(a);
  const Rates r = m.update(b);

  CHECK(r.cycles == 2000);
  CHECK(r.instructions == 6000);
  CHECK(near(r.ipc, 3));
  CHECK(r.processes.size() == 2);
  const ProcessRate& one = r.processes[0];
  CHECK(one.pid == 1);
  CHECK(near(one.cpu, 50));
  CHECK(near(one.ipc, 3));
  CHECK(near(one.net_in, 3000));
  const ProcessRate& three = r.processes[1];
  CHECK(three.pid == 3);
  CHECK(three.cycles == 0);  // new since the last reading, so no rate yet
}

static void counters_that_go_backwards_count_as_nothing() {
  Snapshot a = reading(0), b = reading(1);
  a.processes = {process(1, 0, 9000, 9000)};
  b.processes = {process(1, 0, 100, 100)};  // a reused pid, say
  Monitor m;
  m.update(a);
  const Rates r = m.update(b);
  CHECK(r.processes[0].cycles == 0);
}

static void formatting() {
  CHECK(size_text(1500) == "1.5 KB");
  CHECK(size_text(24.0 * 1024 * 1024 * 1024, 1024) == "24 GB");
  CHECK(count_text(4.2e9) == "4.2G");
  CHECK(count_text(950) == "950");
  CHECK(percent_text(0.37) == "37%");
  CHECK(uptime_text(3 * 86400 + 4 * 3600) == "3d 4h");
  CHECK(uptime_text(12 * 60) == "12m");
}

static void missing_counters() {
  Monitor monitor;
  auto a = reading(1), b = reading(2);
  a.processes = {process(1, 0, 0, 0)};
  a.processes.front().counters = false;
  b.processes = {process(1, 9000000000, 0, 0)};
  b.processes.front().disk_read = 10000;
  monitor.update(a);
  const Rates r = monitor.update(b);
  CHECK(!r.has_cycles && !r.has_ipc);
  for (const auto& label : wall_labels(r)) CHECK(!label.starts_with("IPC "));
  CHECK(r.cycles_hist.empty() && r.ipc_hist.empty());
  CHECK(r.processes.front().cpu == 0 && r.disk_read == 0);
}

static void real_readings() {
  const Snapshot s = sample(true);
  CHECK(!s.cores.empty());
  CHECK(s.memory.total > 0);
  CHECK(s.memory.used > 0 && s.memory.used <= s.memory.total);
  CHECK(!s.processes.empty());
  CHECK(!s.interfaces.empty());
  bool counted = false;
  for (const Process& p : s.processes) counted = counted || (p.counters && p.cpu_ns > 0);
  CHECK(counted);

  Monitor m;
  m.update(s);
  const Snapshot later = sample(false);
  CHECK(!later.network_enabled && later.connections.empty());
  const Rates r = m.update(later);
  CHECK(r.interval > 0);
  CHECK(r.cpu >= 0 && r.cpu <= 1);
  for (double c : r.cores) CHECK(c >= 0 && c <= 1);
}

// The background sampler: after a little more than two intervals there are rates to read.
static void live_sampler() {
  Live live(0.5, false);
  std::this_thread::sleep_for(std::chrono::milliseconds(1300));
  const auto r = live.latest();
  CHECK(r != nullptr);
  CHECK(r->interval > 0);
  CHECK(!r->cores.empty());
  live.set_paused(true);
  CHECK(live.paused());
}

// Two readings with a few processes and a connection, for the wall.
static Rates busy_rates() {
  Snapshot a = reading(10), b = reading(11);
  a.cpu_model = b.cpu_model = "Test CPU";
  a.memory.total = b.memory.total = 16ull << 30;
  a.logical_cpus = b.logical_cpus = 8;
  a.boot_time = b.boot_time = 1000;
  Process safari = process(42, 0, 0, 0), second = process(43, 0, 0, 0), rex = process(44, 0, 0, 0);
  safari.name = "Safari (Renderer)";
  second.name = "Safari (GPU)";
  rex.name = "rex";
  a.processes = b.processes = {safari, second, rex};
  a.processes.front().cycles = a.processes.front().instructions = 100;
  b.processes.front().cycles = 200;
  b.processes.front().instructions = 300;
  Connection c;
  c.pid = 42;
  c.process = "Safari";
  c.protocol = "tcp4";
  c.local = "192.168.1.2:50000";
  c.remote = "142.250.1.1:443";
  c.state = "ESTABLISHED";
  b.connections = {c};
  Monitor m;
  m.update(a);
  return m.update(b);
}

static std::vector<uint8_t> pixels(const axtui::Canvas& c) {
  const size_t n = static_cast<size_t>(c.width()) * static_cast<size_t>(c.height()) * 4;
  return std::vector<uint8_t>(c.data(), c.data() + n);
}

// The share of pixels that are bright enough to be a lit chip, a label or a footer.
static double bright_share(const axtui::Canvas& c) {
  size_t bright = 0, total = 0;
  for (int y = 0; y < c.height(); ++y) {
    const uint8_t* row = c.row(y);
    for (int x = 0; x < c.width(); ++x, row += 4) {
      ++total;
      if (std::max({row[0], row[1], row[2]}) > 90) ++bright;
    }
  }
  return total ? static_cast<double>(bright) / static_cast<double>(total) : 0;
}

static void fitted_labels() {
  CHECK(fit_label("Google", 3) == "Goo");
  CHECK(fit_label("Google", 10) == "Google");
  CHECK(fit_label("héllo", 2) == "hé");  // whole characters, not bytes
  CHECK(fit_label("Google", 0).empty());
}

static void seeds_follow_the_machine() {
  Rates a;
  a.cpu_model = "Apple M2";
  a.memory.total = 16ull << 30;
  a.logical_cpus = 8;
  a.boot_time = 1000;
  Rates same = a;
  CHECK(machine_seed(a) == machine_seed(same));
  Rates rebooted = a;
  rebooted.boot_time = 2000;
  CHECK(machine_seed(a) != machine_seed(rebooted));
  Rates other = a;
  other.cpu_model = "Apple M3";
  CHECK(machine_seed(a) != machine_seed(other));
}

static void wall_labels_come_from_the_machine() {
  const Rates r = busy_rates();
  const std::vector<std::string> labels = wall_labels(r);
  auto times = [&](const std::string& s) { return std::count(labels.begin(), labels.end(), s); };
  CHECK(times(":443") == 1);                  // the port of the one connection
  CHECK(times("Safari") >= 1 && times("Safari") <= 2);  // one chip per name, the busiest twice
  CHECK(times("Safari (Renderer)") == 0);     // shortened to a word
  CHECK(times("rex") >= 1);
  bool ipc = false;
  for (const std::string& s : labels) ipc = ipc || s.rfind("IPC ", 0) == 0;
  CHECK(ipc);
}

static void reroll_changes_the_seed() {
  WallState st;
  st.seed = 7;
  st.seeded = true;
  reroll(st, busy_rates());
  CHECK(st.seed != 7);
}

// The wall draws, its chips move as time goes on, and a fair share of them are lit.
static void wall_moves_and_lights() {
  const Rates r = busy_rates();
  WallState st;
  axtui::Tester tester([&](axtui::Ui& ui) { return wall(ui, r, st, false); }, axtui::TermSize{120, 40, 17, 36});
  tester.play(0.5);
  const std::vector<uint8_t> early = pixels(tester.canvas());
  CHECK(bright_share(tester.canvas()) > 0.05);
  tester.play(2.5);
  const std::vector<uint8_t> later = pixels(tester.canvas());
  CHECK(bright_share(tester.canvas()) > 0.05);
  CHECK(early != later);
}

static void histories_and_events() {
  Snapshot a = reading(10), b = reading(11), c = reading(12);
  a.cores = {{0, 0, 100, 0}};
  b.cores = {{90, 0, 110, 0}};
  c.cores = {{180, 0, 120, 0}};
  a.processes = {process(7, 0, 0, 0)};
  b.processes = {process(7, 500000000, 100, 100)};
  c.processes = {process(7, 1000000000, 200, 200)};
  a.processes[0].started = b.processes[0].started = 1;
  c.processes[0].started = 2;
  b.network_enabled = false;
  Monitor m;
  m.update(a);
  const auto r = m.update(b);
  CHECK(!r.network_enabled);
  CHECK(r.core_hist.size() == 1 && std::fabs(r.core_hist[0][0] - 0.9f) < 1e-6f);
  CHECK(r.events.size() == 1 && r.events[0].pid == 7);
  CHECK(r.process_history.at(7).cpu.size() == 1);
  CHECK(std::isnan(r.process_history.at(7).network.back()));
  const auto replaced = m.update(c);
  CHECK(replaced.process_history.at(7).cpu.size() == 1);
  CHECK(std::isnan(replaced.process_history.at(7).cpu.back()));
  CHECK(replaced.events.size() == 1);
}

static void dashboard_interaction() {
  Rates r = busy_rates();
  r.processes.clear();
  ProcessRate a; a.pid = 10; a.name = "Alpha"; a.counters = true; a.cpu = 50;
  ProcessRate b; b.pid = 20; b.name = "Beta"; b.counters = true; b.cpu = 20;
  r.processes = {a, b};
  DashState state;
  axtui::Tester t([&](axtui::Ui& ui) {
    if (state.detail != Detail::None) return detail_view(ui, r, state);
    return dashboard(ui, r, state, false);
  }, axtui::TermSize{120, 40, 17, 36});
  t.idle();
  CHECK(t.shows("Alpha"));
  t.press(axtui::Key::Down);
  t.idle();
  CHECK(state.selected_pid == 20);
  r.processes[1].cpu = 90;
  t.idle();
  CHECK(state.selected_pid == 20 && state.selected == 0);
  t.press(axtui::Key::Enter);
  t.idle();
  CHECK(state.detail == Detail::Process && state.detail_pid == 20);
  CHECK(t.shows("Beta"));
  state.detail = Detail::None;
  state.filter = "alpha";
  t.idle();
  CHECK(t.shows("Alpha"));
  CHECK(!t.shows("Beta"));
}

static void terminal_palette() {
  axtui::TerminalColors colors;
  colors.foreground = axtui::rgb(0xeee6d8);
  colors.palette[1] = axtui::rgb(0xe34d37);
  colors.palette[2] = axtui::rgb(0x65c794);
  colors.palette[6] = axtui::rgb(0x45bdda);
  const auto theme = axtui::Theme::for_terminal(axtui::rgb(0x102030), colors);
  CHECK(theme.bg.r == 0x10 && theme.fg.r == 0xee);
  CHECK(theme.red.r == 0xe3 && theme.green.g == 0xc7 && theme.cyan.b == 0xda);
  const Palette dark(theme);
  CHECK(contrast(dark.coral, theme.bg) >= 3);
  CHECK(contrast(ink_for(dark.coral), dark.coral) >= 4.5);
  colors.foreground = axtui::rgb(0x181820);
  colors.palette[1] = axtui::rgb(0xf7e9dd);  // poorly contrasted terminal colors are adjusted
  const auto light_theme = axtui::Theme::for_terminal(axtui::rgb(0xf8f6f2), colors);
  const Palette light(light_theme);
  axtui::TerminalColors fallback;
  fallback.palette[7] = axtui::rgb(0xabcdef);
  CHECK(axtui::Theme::for_terminal(axtui::rgb(0), fallback).fg.r == 0xab);
  CHECK(contrast(light.coral, light_theme.bg) >= 3);
  CHECK(contrast(ink_for(light.coral), light.coral) >= 4.5);
}

static void temperature_readings() {
  constexpr uint32_t flt = 0x666c7420, sp78 = 0x73703738;
  const float value = 52.5f;
  uint8_t bytes[4]; std::memcpy(bytes, &value, sizeof value);
  CHECK(decode_temperature(flt, bytes, 4).has_value());
  CHECK(near(*decode_temperature(flt, bytes, 4), 52.5));
  const uint8_t fixed[] = {0x32, 0x80};
  CHECK(near(*decode_temperature(sp78, fixed, 2), 50.5));
  CHECK(!decode_temperature(flt, bytes, 2));
  CHECK(!decode_temperature(0, bytes, 4));
  CHECK(!mean_temperatures({40, 0, 150, std::numeric_limits<double>::quiet_NaN()}, true));
  CHECK(near(*mean_temperatures({40, 42, 50}, true), 46));
  CHECK(near(*mean_temperatures({40}, false), 40));
  CHECK(temperature_text(47.3) == "47°C");
  CHECK(temperature_text(std::nullopt) == "—");
  Snapshot input = reading(5); input.temperatures = {47.3, 44.2};
  Monitor monitor; const Rates rates = monitor.update(input);
  CHECK(rates.temperatures.cpu_c && near(*rates.temperatures.cpu_c, 47.3));
  DashState state;
  axtui::Tester tester([&](axtui::Ui& ui) { return dashboard(ui, rates, state, false); }, axtui::TermSize{80, 30, 17, 36});
  CHECK(tester.shows("47°C") && tester.shows("44°C"));
}

int main() {
  temperature_readings();
  terminal_palette();
  histories_and_events();
  dashboard_interaction();
  cpu_and_memory();
  first_reading_has_no_rates();
  network();
  processes();
  counters_that_go_backwards_count_as_nothing();
  formatting();
  missing_counters();
  real_readings();
  fitted_labels();
  seeds_follow_the_machine();
  wall_labels_come_from_the_machine();
  reroll_changes_the_seed();
  wall_moves_and_lights();
  live_sampler();
  if (failures) {
    std::printf("terminal_activity tests: %d failed\n", failures);
    return 1;
  }
  std::printf("terminal_activity tests: all passed\n");
  return 0;
}
