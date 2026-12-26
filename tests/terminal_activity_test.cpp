// Rate, sampling and rendering checks using synthetic snapshots plus a host smoke test.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <zlib.h>

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#undef near
#undef far
#else
#include <unistd.h>
#include <sys/wait.h>
#include <signal.h>
#endif

#include "axtui/test.hpp"
#include "axtui/tile_pixels.hpp"
#include "axtui/presenter.hpp"
#include "axtui/text.hpp"
#include "chip.hpp"
#include "dashboard.hpp"
#include "format.hpp"
#include "live.hpp"
#include "model.hpp"
#include "palette.hpp"
#include "profile.hpp"
#include "axtui/terminal.hpp"
#include "axtui/input.hpp"
#include "axtui/node.hpp"
#include "axtui/editor.hpp"
#include "axtui/png.hpp"
#include <stdexcept>
#include "axtui/canvas.hpp"
#include "sample.hpp"

using namespace terminal_activity;

static int failures = 0;
#define CHECK(x) do { if (!(x)) { ++failures; std::printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #x); } } while (0)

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
  p.has_cpu = p.has_memory = p.has_disk = true;
  p.cpu_ns = cpu_ns;
  if (cycles) p.cycles = cycles;
  if (instructions) p.instructions = instructions;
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
  a.processes = {process(1, 1000000000, 1000000000, 1000000000)};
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
  CHECK(can_sort(r, Sort::Network) && !r.processes[1].has_net);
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
  CHECK(sanitize_name("plain.exe") == "plain.exe");
  CHECK(sanitize_name(std::string("a\x1b[31mb\nc\x7f")) == "a?[31mb?c?");
  CHECK(sanitize_name("\xC2\x85\xC2\x9Fok") == "??ok");  // C1 controls U+0085/U+009F
  CHECK(sanitize_name("caf\xC3\xA9") == "caf\xC3\xA9");  // valid UTF-8 kept
  CHECK(sanitize_name("\xFFx") == "?x");
  CHECK(sanitize_name("\xC0\xAF") == "??");              // overlong encoding
  CHECK(sanitize_name("\xED\xA0\x80") == "???");         // surrogate half
  CHECK(sanitize_name("\xE2\x80") == "??");              // truncated sequence
  CHECK(sanitize_name("\xE2\x80\xAE") == "?");           // U+202E right-to-left override
  CHECK(sanitize_name("\xEF\xBF\xBD") == "\xEF\xBF\xBD");  // a real replacement character is valid
  CHECK(sanitize_name("\xE2\x80\xA6") == "\xE2\x80\xA6");  // ellipsis kept
}

static void missing_counters() {
  Monitor monitor;
  auto a = reading(1), b = reading(2);
  a.processes = {process(1, 0, 0, 0)};
  a.processes.front().has_cpu = a.processes.front().has_disk = false;
  b.processes = {process(1, 9000000000, 0, 0)};
  b.processes.front().disk_read = 10000;
  monitor.update(a);
  const Rates r = monitor.update(b);
  CHECK(!r.has_cycles && !r.has_ipc);
  CHECK(!r.processes.front().has_cpu && r.processes.front().has_memory);
  CHECK(!r.processes.front().has_disk);
  CHECK(r.cycles_hist.empty() && r.ipc_hist.empty());
  CHECK(r.processes.front().cpu == 0 && r.disk_read == 0);
}

static void sampler_tracks_current_process() {
  const int pid =
#ifdef _WIN32
      _getpid();
#else
      getpid();
#endif
  const Snapshot first = sample(false);
  CHECK(first.logical_cpus > 0 && first.memory.total > 0);
  CHECK(first.connections.empty());
  const auto second = sample(false);
  auto self = [pid](const Process& p) { return p.pid == pid; };
  const auto a = std::find_if(first.processes.begin(), first.processes.end(), self);
  const auto b = std::find_if(second.processes.begin(), second.processes.end(), self);
  CHECK(a != first.processes.end() && b != second.processes.end());
  if (a == first.processes.end() || b == second.processes.end()) return;
  CHECK(a->started == b->started);
  CHECK(!a->name.empty() && a->name == b->name);
  CHECK(a->has_memory && b->has_memory && b->resident > 0);
  CHECK(a->has_cpu && b->has_cpu && a->cpu_ns <= b->cpu_ns);
#if defined(__linux__)
  // Perf counters open on the spot where a process is seen for the second
  // time, so the first sample has none. Two further samples must yield a
  // paired cycles rate that --dump and --shot rely on.
  // Where perf is unavailable the counters stay empty and nothing is checked.
  const auto third = sample(false);
  const auto c = std::find_if(third.processes.begin(), third.processes.end(), self);
  CHECK(!b->cycles || (c != third.processes.end() && c->cycles && c->instructions));
  if (c != third.processes.end() && c->cycles && b->cycles) {
    Monitor monitor;
    monitor.update(first);
    monitor.update(second);
    const Rates rates = monitor.update(third);
    CHECK(rates.has_cycles);
  }
#endif
#ifdef _WIN32
  CHECK(a->cycles && b->cycles && *a->cycles <= *b->cycles);
#endif
}

static void real_readings() {
  const Snapshot s = sample(true);
  CHECK(!s.cores.empty());
  CHECK(s.memory.total > 0);
  CHECK(s.memory.used > 0 && s.memory.used <= s.memory.total);
  CHECK(s.memory.swap_used <= s.memory.swap_total);
  CHECK(!s.processes.empty());
  CHECK(!s.interfaces.empty());
  for (const auto& p : s.processes) {
    const auto sockets = std::count_if(s.connections.begin(), s.connections.end(), [&](const Connection& c) {
      return c.owner == ProcessId{p.pid, p.started} && c.process == p.name;
    });
    CHECK(sockets == p.sockets);
  }
  bool counted = false;
  for (const Process& p : s.processes) counted = counted || (p.has_cpu && p.cpu_ns > 0);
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
  const auto frozen = live.latest();
  std::this_thread::sleep_for(std::chrono::milliseconds(550));
  CHECK(live.latest() == frozen);
  live.set_paused(false);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (live.latest() == frozen && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  const auto resumed = live.latest();
  CHECK(resumed->at > frozen->at && resumed->interval == 0 && resumed->history.empty());
}

static void live_sampler_failure() {
  int calls = 0;
  auto sampler = [&calls](bool) -> Snapshot {
    if (++calls == 3) throw std::runtime_error("boom");
    Snapshot s;
    s.at = 100.0 + calls;
    s.logical_cpus = 1;
    s.cores.push_back({0, static_cast<uint32_t>(calls * 100), 100, 0});
    s.memory.total = 1 << 20;
    s.memory.used = 1 << 19;
    return s;
  };
  double good_at = -1;
  {
    Live live(0.1, false, sampler);
    auto wait_for = [&live](auto&& pred) {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
      while (std::chrono::steady_clock::now() < deadline) {
        if (pred(live.latest())) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
      return pred(live.latest());
    };
    CHECK(wait_for([&](const std::shared_ptr<const Rates>& r) {
      if (r->interval > 0 && r->sample_error.empty()) good_at = r->at;
      return good_at >= 0;
    }));
    CHECK(wait_for([&](const std::shared_ptr<const Rates>& r) { return r->sample_error == "boom" && r->at == good_at; }));
    CHECK(wait_for([&](const std::shared_ptr<const Rates>& r) { return r->sample_error.empty() && r->at > good_at; }));
  }
  Rates failed;
  failed.sample_error = "boom";
  DashState dash;
  axtui::Tester tester([&](axtui::Ui& ui) { return dashboard(ui, failed, dash, false); }, axtui::TermSize{120, 40, 17, 36});
  CHECK(tester.shows("error"));
}

// Terminating a real child process through the platform path. Windows needs a
// process that is not critical; a plain `ping`/`sleep` child qualifies.
static void terminate_child_process() {
  const Snapshot before = sample(false);
  const auto self = std::find_if(before.processes.begin(), before.processes.end(), [](const Process& p) {
#ifdef _WIN32
    return p.pid == static_cast<int>(GetCurrentProcessId());
#else
    return p.pid == static_cast<int>(getpid());
#endif
  });
  CHECK(self != before.processes.end() && self->started != 0);
  if (self == before.processes.end() || !self->started) return;
#ifdef _WIN32
  // Spawn ping so we have a disposable, non-critical target with a known start.
  STARTUPINFOW startup{};
  startup.cb = sizeof startup;
  PROCESS_INFORMATION child{};
  wchar_t command[] = L"ping -n 30 127.0.0.1";
  CHECK(CreateProcessW(nullptr, command, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &child));
  if (!child.dwProcessId) return;
  HANDLE handle = child.hProcess;
  FILETIME created{}, exited{}, kernel{}, user{};
  CHECK(GetProcessTimes(handle, &created, &exited, &kernel, &user));
  const uint64_t started = (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
  const std::string stopped = terminate_process({static_cast<int>(child.dwProcessId), started});
  CHECK(stopped.empty());
  CHECK(WaitForSingleObject(handle, 5000) == WAIT_OBJECT_0);
  CloseHandle(child.hThread);
  CloseHandle(handle);
  // A wrong start time must be refused without touching the target.
  CHECK(!terminate_process({static_cast<int>(child.dwProcessId), started + 1}).empty());
#else
  const pid_t child_pid = fork();
  CHECK(child_pid >= 0);
  if (child_pid == 0) {
    pause();
    _exit(127);
  }
  if (child_pid <= 0) return;
  const Snapshot spawned = sample(false);
  const auto target = std::find_if(spawned.processes.begin(), spawned.processes.end(),
                                   [child_pid](const Process& p) { return p.pid == static_cast<int>(child_pid); });
  CHECK(target != spawned.processes.end() && target->started != 0);
  if (target == spawned.processes.end()) {
    kill(child_pid, SIGKILL);
    int status = 0;
    waitpid(child_pid, &status, 0);
    return;
  }
  // Identity mismatch is refused before any signal is sent.
  CHECK(!terminate_process({static_cast<int>(child_pid), target->started + 1}).empty());
  CHECK(kill(child_pid, 0) == 0);
  const std::string stopped = terminate_process({static_cast<int>(child_pid), target->started});
  CHECK(stopped.empty());
  int status = 0;
  CHECK(waitpid(child_pid, &status, 0) == child_pid);
  CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
#endif
}

// Two readings with a few processes and a connection, for the views.
static Rates busy_rates() {
  Snapshot a = reading(10), b = reading(11);
  a.cpu_model = b.cpu_model = "Test CPU";
  a.memory.total = b.memory.total = 16ull << 30;
  a.logical_cpus = b.logical_cpus = 8;
  a.boot_time = b.boot_time = 1000;
  Process safari = process(42, 0, 0, 0), second = process(43, 0, 0, 0), rex = process(44, 0, 0, 0);
  safari.started = 7;
  safari.name = "Safari (Renderer)";
  second.name = "Safari (GPU)";
  rex.name = "rex";
  a.processes = b.processes = {safari, second, rex};
  a.processes.front().cycles = a.processes.front().instructions = 100;
  b.processes.front().cycles = 200;
  b.processes.front().instructions = 300;
  Connection c;
  c.owner = {42, safari.started};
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
  const size_t n = static_cast<size_t>(c.width()) * static_cast<size_t>(c.height()) * axtui::Canvas::channels;
  return std::vector<uint8_t>(c.data(), c.data() + n);
}

static void fitted_labels() {
  CHECK(fit_label("Google", 3) == "Goo");
  CHECK(fit_label("Google", 10) == "Google");
  CHECK(fit_label("héllo", 2) == "hé");  // whole characters, not bytes
  CHECK(fit_label("Google", 0).empty());
}

static void hover_reuses_layout() {
  using namespace axtui;
  RunOptions options;
  options.static_hover = true;
  int builds = 0;
  Runtime app([&](Ui& ui) {
    ++builds;
    return col({text("first", ui.theme.fg).height(24).hover(rgb(0xff0088).alpha(.5f), 4),
                text("second", ui.theme.fg).height(24).hover(rgb(0x0088ff).alpha(.5f), 4)});
  }, options);
  app.resize({80, 24, 8, 16}, std::nullopt);
  Canvas canvas(640, 384);
  app.frame(canvas, 0);
  Event e;
  e.type = Event::Type::Mouse;
  e.mouse = Event::Mouse::Move;
  e.x = 5;
  for (float y : {10.f, 12.f, 35.f, 80.f}) {
    e.y = y;
    const int previous = builds;
    app.event(e, 0);
    Rect damage;
    CHECK(app.repaint_hover(canvas, damage));
    CHECK(builds == previous);
    CHECK((damage.w == 0) == (y == 12));
    const auto partial = pixels(canvas);
    app.frame(canvas, 0);
    CHECK(partial == pixels(canvas));
  }
}

static void screenshot_matches_playback() {
  const Rates r = busy_rates();
  const axtui::TermSize size{80, 24, 10, 20};
  DashState dash;
  axtui::Tester dashboard_view([&](axtui::Ui& ui) { return dashboard(ui, r, dash, false); }, size);
  const auto first = pixels(dashboard_view.canvas());
  dashboard_view.play(0.1);
  CHECK(first == pixels(dashboard_view.canvas()));
}

static void dashboard_partial_repaint_matches_full() {
  Rates r = busy_rates();
  DashState state;
  bool paused = false;
  axtui::RunOptions options;
  options.static_hover = true;
  axtui::Tester t([&](axtui::Ui& ui) { return dashboard(ui, r, state, paused); }, {120, 40, 17, 36}, options);
  std::vector<axtui::Rect> damage;
  CHECK(!t.app().damage(damage));
  t.idle();
  CHECK(t.app().damage(damage) && damage.empty());
  auto matches_full = [](axtui::Tester& tester) {
    axtui::Canvas full(tester.canvas().width(), tester.canvas().height());
    full.clear(tester.ui().theme.bg);
    axtui::Paint paint{full, tester.app().font()};
    axtui::paint(tester.app().tree(), paint, 0, 0);
    return pixels(tester.canvas()) == pixels(full);
  };
  auto after_change = [&](bool expect_damage) {
    t.idle();
    const bool partial = t.app().damage(damage);
    if (expect_damage) CHECK(partial && !damage.empty());
    CHECK(matches_full(t));
    return partial;
  };

  // A value-only change damages just the affected cards, not the whole screen.
  r.cpu = 0.77;
  r.memory.used = (11ull << 30);
  after_change(true);
  long long damaged = 0;
  for (const auto& rect : damage) damaged += static_cast<long long>(rect.w) * static_cast<long long>(rect.h);
  CHECK(damaged < static_cast<long long>(t.ui().width) * static_cast<long long>(t.ui().height) / 3);

  // Selection, sorting, pause and sampling error each update their regions.
  t.press(axtui::Key::Down);
  CHECK(t.app().damage(damage) && matches_full(t));
  CHECK(!damage.empty() && damage.front().h <= t.ui().lh * 2 + 1);
  state.sort = Sort::Memory;
  state.selected = 0;
  after_change(true);
  paused = true;
  after_change(true);
  paused = false;
  after_change(true);
  r.sample_error = "boom";
  after_change(true);
  r.sample_error.clear();
  after_change(true);
  r.slow_error = "slow boom";
  after_change(true);
  CHECK(t.shows("slow error"));
  r.slow_error.clear();
  after_change(true);

  // Additional processes make the list scroll. Both the scroll step and the
  // settled position must match a full repaint.
  for (int i = 0; i < 60; ++i) {
    ProcessRate p;
    p.pid = 500 + i;
    p.name = "worker-" + std::to_string(i);
    p.has_cpu = p.has_memory = true;
    p.cpu = static_cast<double>(i % 17);
    p.footprint = (static_cast<uint64_t>(i % 13) + 1) << 20;
    r.processes.push_back(std::move(p));
  }
  after_change(true);
  t.ui().focus("list:processes");
  t.press(axtui::Key::End);
  CHECK(t.app().damage(damage) && matches_full(t));
  t.play(0.4);
  CHECK(t.ui().scroll("list:processes").y > 0);
  CHECK(matches_full(t));
  t.press(axtui::Key::Home);
  t.play(0.4);
  CHECK(matches_full(t));

  // Adding/removing the filter bar changes layout and therefore falls back to
  // a full repaint; typing into it only damages the filter and process regions.
  state.filtering = true;
  t.ui().focus("input:filter");
  t.idle();
  CHECK(!t.app().damage(damage));
  CHECK(matches_full(t));
  state.filter = "rex";
  after_change(true);
  state.filter.clear();
  state.filtering = false;
  t.ui().focus("list:processes");
  t.idle();
  CHECK(!t.app().damage(damage));
  CHECK(matches_full(t));

  // Temporary footer text appears and then expires, repainting correctly.
  state.kill_notice = DashState::KillNotice{"Termination requested", false, t.now() + 0.25};
  after_change(false);  // the unclipped hint row may change height, forcing a full frame
  t.play(0.35);
  CHECK(!state.kill_notice);
  CHECK(matches_full(t));

  // Hover uses the same presenter damage path even though the node tree is
  // not rebuilt.
  axtui::Node* hover = nullptr;
  auto find_hover = [&](auto&& self, axtui::Node& n) -> void {
    if (!hover && n.hover_ && n.rect.w > 0 && n.rect.h > 0) hover = &n;
    for (axtui::Node& child : n.children) self(self, child);
  };
  find_hover(find_hover, t.app().tree());
  CHECK(hover != nullptr);
  if (hover) {
    const float mx = hover->rect.x + hover->rect.w / 2;
    const float my = hover->rect.y + hover->rect.h / 2;
    axtui::Event move;
    move.type = axtui::Event::Type::Mouse;
    move.mouse = axtui::Event::Mouse::Move;
    move.x = mx;
    move.y = my;
    t.app().event(move, t.now());
    axtui::Rect hover_damage;
    CHECK(t.app().repaint_hover(t.canvas(), hover_damage));
    CHECK(hover_damage.w > 0 && hover_damage.h > 0);
    CHECK(matches_full(t));
    move.x = -10;
    move.y = -10;
    t.app().event(move, t.now());
    t.idle();
    CHECK(t.app().damage(damage) && !damage.empty());
    CHECK(matches_full(t));
  }

  // Theme or geometry changes force a complete frame.
  t.app().resize({120, 40, 17, 36}, axtui::rgb(0x102030));
  t.idle();
  CHECK(!t.app().damage(damage));
  CHECK(matches_full(t));

  axtui::Tester narrow([&](axtui::Ui& ui) { return dashboard(ui, r, state, false); }, {40, 10, 17, 36});
  r.processes.front().cpu = 77;
  narrow.idle();
  CHECK(narrow.app().damage(damage));
  CHECK(matches_full(narrow));

  axtui::Tester sized([&](axtui::Ui& ui) { return dashboard(ui, r, state, false); }, {90, 28, 17, 36});
  r.cpu = 0.93;
  r.processes.front().cpu = 88;
  sized.idle();
  CHECK(sized.app().damage(damage));
  CHECK(matches_full(sized));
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
  CHECK(r.events.size() == 1 && r.events[0].process.pid == 7);
  CHECK(r.process_history({7, 1}).cpu.size() == 1);
  CHECK(std::isnan(r.process_history({7, 1}).network.back()));
  const auto replaced = m.update(c);
  CHECK(replaced.process_history({7, 2}).cpu.size() == 1);
  CHECK(std::isnan(replaced.process_history({7, 2}).cpu.back()));
  CHECK(replaced.events.size() == 1);
  CHECK(replaced.events.front().process.started == 1);
  CHECK(replaced.process_history({7, 1}).cpu.empty());
  DashState state;
  state.detail = Detail::Process;
  state.detail_process = replaced.events.front().process;
  axtui::Tester t([&](axtui::Ui& ui) { return detail_view(ui, replaced, state); }, {120, 40, 17, 36});
  t.idle();
  CHECK(t.shows("PROCESS EXITED"));
}

static void paired_counters() {
  Monitor monitor;
  auto s = reading(1);
  s.processes = {process(1, 0, 100, 200), process(2, 0, 100, 0)};
  monitor.update(s);
  s.at++;
  s.processes[0].cycles = 200;
  s.processes[0].instructions = 400;
  s.processes[1].cycles = 1000;
  auto r = monitor.update(s);
  CHECK(r.has_ipc && near(r.ipc, 2));
  CHECK(r.cycles == 1000 && r.instructions == 200);
  CHECK(!r.processes[1].has_ipc && r.processes[1].has_cycles);
  s.at++;
  s.processes[0].cycles = 300;
  s.processes[1].instructions = 500;
  r = monitor.update(s);
  CHECK(r.has_ipc && r.ipc == 0);
  CHECK(r.processes[0].has_ipc && !r.processes[1].has_ipc);
  s.at++;
  s.processes[0].cycles.reset();
  s.processes[0].instructions = 900;
  r = monitor.update(s);
  CHECK(!r.has_ipc && r.instructions == 0);
  CHECK(std::isnan(r.ipc_hist.back()));
}

static void history_duration_and_resume() {
  Monitor monitor;
  auto s = reading(1);
  s.processes = {process(1, 0, 10, 10)};
  monitor.update(s);
  s.at++;
  const auto first = monitor.update(s);
  for (size_t i = 2; i < kHistory; ++i) {
    s.at++;
    monitor.update(s);
  }
  s.at += 61;
  s.memory.swap_used = 100ull << 20;
  auto r = monitor.update(s);
  CHECK(r.span(kHistory) == 180 && r.span(1) == 61);
  CHECK(r.history.front() == first.history.front());
  CHECK(first.process_history({1, 0}).cpu.size() == 1);
  s.at++;
  r = monitor.update(s);
  CHECK(r.history.size() == kHistory && r.history.front() != first.history.front());
  monitor.resume();
  s.at += 60;
  s.processes[0].cpu_ns = 60000000000ULL;
  r = monitor.update(s);
  CHECK(r.interval == 0 && r.history.empty() && r.cpu_hist.empty());
  CHECK(r.events.size() == 1 && !r.processes[0].has_cpu);
  s.at++;
  r = monitor.update(s);
  CHECK(r.span(kHistory) == 1 && r.processes[0].has_cpu && r.processes[0].cpu == 0);
}

static void disk_ranking() {
  Monitor monitor;
  auto s = reading(1);
  s.processes = {process(1, 0, 0, 0), process(2, 0, 0, 0)};
  monitor.update(s);
  s.at++;
  s.processes[0].disk_read = 500;
  s.processes[1].disk_written = 900;
  const auto r = monitor.update(s);
  CHECK(can_sort(r, Sort::Disk));
  CHECK(ranked(r, Sort::Disk).front()->pid == 2);
  CHECK(r.processes[1].disk_total() == 900);
  CHECK(!can_sort(r, Sort::Network));
}

static void dashboard_before_first_sample() {
  Rates r;
  CHECK(r.connections && r.connections->empty());
  DashState state;
  axtui::Tester t([&](axtui::Ui& ui) { return dashboard(ui, r, state, false); }, {120, 60, 17, 36});
  CHECK(t.shows("No established connections visible"));
}

static void process_connection_identity() {
  Rates r = busy_rates();
  DashState state;
  state.detail = Detail::Process;
  state.detail_process = r.processes.front().id();
  axtui::Tester t([&](axtui::Ui& ui) { return detail_view(ui, r, state); }, {120, 60, 17, 36});
  CHECK(t.shows("142.250.1.1:443"));
  ++r.processes.front().started;
  state.detail_process = r.processes.front().id();
  t.idle();
  CHECK(!t.shows("142.250.1.1:443") && t.shows("No visible remote connections"));
}

static void process_termination_confirmation() {
  Rates r = busy_rates();
  const int self =
#ifdef _WIN32
      _getpid();
#else
      getpid();
#endif
  r.processes[0].pid = self;
  r.processes[0].started = 10;
  r.processes[0].name = "self";
  DashState state;
  axtui::Tester t([&](axtui::Ui& ui) {
    if (state.detail != Detail::None) return detail_view(ui, r, state);
    return dashboard(ui, r, state, false);
  }, {120, 40, 17, 36});
  t.idle();
  const auto target = state.selected_process;
  CHECK(target.pid == self && target.started == 10);
  t.type("k");
  CHECK(!state.kill_arm);
  t.type("KK");
  CHECK(state.kill_arm && state.kill_arm->target == target && !state.kill_notice);
  CHECK(t.shows("Enter: terminate PID") && t.shows("Esc: cancel"));
  t.press(axtui::Key::Escape);
  CHECK(!state.kill_arm);
  t.type("K");
  axtui::Event blur;
  blur.type = axtui::Event::Type::Focus;
  blur.focused = false;
  t.send(blur);
  CHECK(!state.kill_arm);
  t.type("K");
  ++r.processes[0].started;
  t.idle();
  CHECK(!state.kill_arm);
  --r.processes[0].started;
  t.idle();
  t.type("Kx");
  CHECK(!state.kill_arm);
  t.type("Kj");
  CHECK(!state.kill_arm && state.selected == 1);
  t.type("kK");
  CHECK(state.kill_arm);
  t.play(3.1);
  CHECK(!state.kill_arm);
  t.type("K");
  t.press(axtui::Key::Enter);
  CHECK(state.detail == Detail::None && !state.kill_arm && state.kill_notice && state.kill_notice->error);
  CHECK(t.shows("Cannot terminate this process"));
  t.play(3.1);
  CHECK(!state.kill_notice);
  t.type("l");
  CHECK(state.detail == Detail::Process && state.detail_process == target);
  t.type("K");
  CHECK(state.kill_arm && state.kill_arm->target == target);
  t.press(axtui::Key::Escape);
  CHECK(state.detail == Detail::Process && !state.kill_arm);
  t.type("K");
  t.press(axtui::Key::Enter);
  CHECK(!state.kill_arm && state.kill_notice && state.kill_notice->error);
  state.kill_notice.reset();
  state.detail = Detail::None;
  state.filtering = true;
  t.ui().focus("input:filter");
  t.idle();
  t.type("KjkGglh");
  CHECK(state.filter == "KjkGglh" && !state.kill_arm && !state.kill_notice);
  CHECK(!terminate_process({0, 1}).empty());
  CHECK(!terminate_process({1, 1}).empty());
  CHECK(!terminate_process({42, 0}).empty());
}

static void vim_list_navigation() {
  Rates r = busy_rates();
  for (int i = 0; i < 60; ++i) {
    ProcessRate p;
    p.name = "item";
    p.pid = 1000 + i;
    p.has_cpu = true;
    r.processes.push_back(p);
  }
  DashState state;
  axtui::Tester t([&](axtui::Ui& ui) { return dashboard(ui, r, state, false); }, {120, 60, 12, 26});
  CHECK(t.ui().focused("list:processes"));
  t.type("jjk");
  CHECK(state.selected == 1 && !state.kill_arm);
  t.type("G");
  CHECK(state.selected == r.processes.size() - 1);
  auto& scroll = t.ui().scroll("list:processes");
  CHECK(scroll.target > 0);
  t.type("g");
  t.play(1.1);
  t.type("g");
  CHECK(state.selected == r.processes.size() - 1);
  t.type("kg");
  CHECK(state.selected == r.processes.size() - 2);
  t.type("g");
  CHECK(state.selected == 0 && scroll.target == 0);
  axtui::InputParser parser;
  std::vector<axtui::Event> keys;
  parser.feed("\x04\x15", keys);
  CHECK(keys.size() == 2);
  if (keys.size() != 2) return;
  t.send(keys[0]);
  CHECK(state.selected == std::max<size_t>(1, static_cast<size_t>(scroll.view / t.ui().lh) / 2));
  t.send(keys[1]);
  CHECK(state.selected == 0);
  t.press(axtui::Key::Tab);
  CHECK(t.ui().focused("list:connections"));
  t.type("Kl");
  CHECK(!state.kill_arm && state.detail == Detail::None);
}

static void compact_chart_legend_repaint() {
  Rates r = busy_rates();
  r.has_process_net = true;
  r.interfaces.push_back({"eth0", 1000, 100});
  DashState state;
  state.detail = Detail::Network;
  axtui::Tester t([&](axtui::Ui& ui) { return detail_view(ui, r, state); }, {55, 20, 9, 21});
  r.rx_hist = {0, 3000000};
  r.tx_hist = {0, 100};
  t.idle();
  axtui::Canvas full(t.canvas().width(), t.canvas().height());
  full.clear(t.ui().theme.bg);
  axtui::paint(t.app().tree(), {full, t.app().font()}, 0, 0);
  CHECK(pixels(t.canvas()) == pixels(full));
}

static void detail_partial_repaint() {
  Rates r = busy_rates();
  r.cores = {0.2};
  r.core_hist = {{0.1f, 0.4f, 0.2f}};
  DashState state;
  state.detail = Detail::Cpu;
  axtui::Tester t([&](axtui::Ui& ui) { return detail_view(ui, r, state); }, {120, 40, 12, 26});
  std::vector<axtui::Rect> damage;
  t.idle();
  CHECK(t.app().damage(damage) && damage.empty());
  r.core_hist[0][1] = 0.8f;
  t.idle();
  CHECK(t.app().damage(damage) && !damage.empty());
  axtui::Canvas full(t.canvas().width(), t.canvas().height());
  full.clear(t.ui().theme.bg);
  axtui::paint(t.app().tree(), {full, t.app().font()}, 0, 0);
  CHECK(pixels(t.canvas()) == pixels(full));
}

// At a tiny size only processes are shown: no header or cards.
static void dashboard_processes_only() {
  Rates r = busy_rates();
  DashState state;
  axtui::Tester tiny([&](axtui::Ui& ui) { return dashboard(ui, r, state, false); }, axtui::TermSize{40, 10, 17, 36});
  tiny.idle();
  CHECK(tiny.shows("PROCESSES"));
  CHECK(tiny.shows("rex"));
  CHECK(!tiny.shows("terminal-activity"));
  CHECK(!tiny.shows("OVERVIEW"));
  CHECK(!tiny.shows("TEMP"));
  // Interactions still work in this mode.
  tiny.press(axtui::Key::Down);
  tiny.idle();
  CHECK(state.selected_process.pid != 0);
  state.filtering = true;
  tiny.idle();
  CHECK(state.filtering);
  // A normal size keeps the full dashboard.
  DashState full_state;
  axtui::Tester full([&](axtui::Ui& ui) { return dashboard(ui, r, full_state, false); }, axtui::TermSize{120, 40, 17, 36});
  full.idle();
  CHECK(full.shows("terminal-activity"));
  // A narrow-but-tall window is also processes-only.
  DashState narrow_state;
  axtui::Tester narrow([&](axtui::Ui& ui) { return dashboard(ui, r, narrow_state, false); }, axtui::TermSize{40, 40, 17, 36});
  narrow.idle();
  CHECK(!narrow.shows("terminal-activity"));
  CHECK(narrow.shows("PROCESSES"));
}

static void dashboard_interaction() {
  Rates r = busy_rates();
  r.processes.clear();
  ProcessRate a; a.pid = 10; a.name = "Alpha"; a.has_cpu = a.has_memory = true; a.cpu = 50;
  ProcessRate b; b.pid = 20; b.name = "Beta"; b.has_cpu = b.has_memory = true; b.cpu = 20;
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
  CHECK(state.selected_process.pid == 20);
  r.processes[1].cpu = 90;
  t.idle();
  CHECK(state.selected_process.pid == 20 && state.selected == 0);
  t.press(axtui::Key::Enter);
  t.idle();
  CHECK(state.detail == Detail::Process && state.detail_process.pid == 20);
  CHECK(t.shows("Beta"));
  state.detail = Detail::None;
  state.filter = "alpha";
  t.idle();
  CHECK(t.shows("Alpha"));
  CHECK(!t.shows("Beta"));
  state.filtering = true;
  state.filter.clear();
  t.ui().focus("input:filter");
  t.idle();
  t.type("bet");
  t.idle();
  CHECK(state.filter == "bet");
  CHECK(!t.shows("Alpha"));
  t.press(axtui::Key::Backspace);
  t.idle();
  CHECK(state.filter == "be");
  t.press(axtui::Key::Backspace);
  t.press(axtui::Key::Backspace);
  t.idle();
  CHECK(state.filter.empty());
  CHECK(t.shows("Alpha"));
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
#ifndef __APPLE__
  const Temperatures unavailable = read_temperatures();
  CHECK(!unavailable.cpu_c && !unavailable.gpu_c);
#endif
  DashState state;
  axtui::Tester tester([&](axtui::Ui& ui) { return dashboard(ui, rates, state, false); }, axtui::TermSize{80, 30, 17, 36});
  CHECK(tester.shows("47°C") && tester.shows("44°C"));
}

static void packed_canvas_pixels() {
  using namespace axtui;
  Canvas c(3, 2);
  c.clear(rgb(0x102030));
  c.pixel(0, 1, rgb(0x506070).alpha(0.5f));
  c.glyph(Glyph{1, 1, 0, 1, true, {64, 32, 16, 255}}, 2, 2, rgb(0xffffff));
  const std::vector<uint8_t> expected{16, 32, 48, 16, 32, 48, 16, 32, 48,
                                      48, 64, 80, 16, 32, 48, 64, 32, 16};
  CHECK(pixels(c) == expected);
}

static void base64_payload() {
  std::string out = "prefix";
  for (auto part : {"", "f", "fo", "foo", "foob", "fooba", "foobar"})
    axtui::append_base64(out, part);
  CHECK(out == "prefixZg==Zm8=Zm9vZm9vYg==Zm9vYmE=Zm9vYmFy");
  CHECK(axtui::base64(std::string_view("\xff\x00\x80", 3)) == "/wCA");
}

struct TileChunk {
  bool more;
  std::string data;
};

static std::vector<TileChunk> tile_chunks(const std::string& payload) {
  std::vector<TileChunk> chunks;
  for (size_t at = 0; at < payload.size();) {
    if (payload.compare(at, 9, "\x1b_Gq=1,m=") == 0) at += 9;
    CHECK(at + 1 < payload.size() && (payload[at] == '0' || payload[at] == '1') && payload[at + 1] == ';');
    const bool more = payload[at] == '1';
    const size_t end = payload.find("\x1b\\", at);
    CHECK(end != std::string::npos);
    chunks.push_back({more, payload.substr(at + 2, end - at - 2)});
    at = end + 2;
  }
  return chunks;
}

static std::string base64_decode(std::string_view s) {
  static const std::string table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  int acc = 0, bits = 0;
  for (char c : s) {
    if (c == '=') break;
    const size_t v = table.find(c);
    CHECK(v != std::string::npos);
    acc = (acc << 6) | static_cast<int>(v);
    bits += 6;
    if (bits >= 8) {
      out.push_back(static_cast<char>((acc >> (bits -= 8)) & 0xFF));
      acc &= (1 << bits) - 1;
    }
  }
  return out;
}

// Decodes a tile payload; sets tiny_end when the stream ends in a one-or-two-byte final chunk.
static std::string tile_roundtrip(const std::string& pixels, bool& tiny_end) {
  const auto chunks = tile_chunks(axtui::detail::tile_payload(pixels));
  CHECK(!chunks.empty() && !chunks.back().more);
  for (size_t i = 0; i + 1 < chunks.size(); ++i) CHECK(chunks[i].more);
  tiny_end = chunks.size() > 1 && chunks.back().data.size() == 4;
  std::string joined;
  for (const auto& c : chunks) joined += c.data;
  const std::string packed = base64_decode(joined);
  std::string raw(pixels.size() + 64, 0);
  uLongf raw_size = static_cast<uLongf>(raw.size());
  CHECK(uncompress(reinterpret_cast<Bytef*>(raw.data()), &raw_size,
                   reinterpret_cast<const Bytef*>(packed.data()), static_cast<uLong>(packed.size())) == Z_OK);
  CHECK(raw_size == pixels.size());
  raw.resize(raw_size);
  return raw;
}

static void tile_payload_cases() {
  bool tiny_end = false;
  CHECK(tile_roundtrip("hello tile", tiny_end) == "hello tile");
  CHECK(tile_roundtrip("", tiny_end).empty());
  std::string random;
  uint32_t state = 0x12345678;
  for (int i = 0; i < 70000; ++i) {
    state ^= state << 13, state ^= state >> 17, state ^= state << 5;
    random.push_back(static_cast<char>(state >> 24));
  }
  CHECK(tile_roundtrip(random, tiny_end) == random);
  bool found_tiny_end = false;
  for (size_t n = 4000; n < 30000 && !found_tiny_end; ++n) {
    const std::string candidate = random.substr(0, n);
    CHECK(tile_roundtrip(candidate, tiny_end) == candidate);
    found_tiny_end = tiny_end;
  }
  CHECK(found_tiny_end);
}

static void repeated_tile_rows() {
  axtui::Canvas canvas(11, 9);
  canvas.clear(axtui::rgb(0x112233));
  axtui::detail::TilePixels tile;
  std::string raw;
  auto capture = [&] {
    tile.capture(canvas, 2, 1, 7, 8, raw);
    CHECK(raw.size() == 7 * 8 * 3);
    for (int y = 0; y < 8; ++y)
      CHECK(std::memcmp(raw.data() + y * 21, canvas.row(y + 1) + 6, 21) == 0);
    CHECK(tile.matches(canvas, 2, 1, 7, 8));
  };
  capture();
  for (int y : {8, 4, 5, 1}) {
    canvas.pixel(8, y, axtui::rgb(0xff00ff));
    CHECK(!tile.matches(canvas, 2, 1, 7, 8));
    capture();
  }
  canvas.pixel(9, 4, axtui::rgb(0xffffff));
  CHECK(tile.matches(canvas, 2, 1, 7, 8));
  canvas.clear(axtui::rgb(0x112233));
  CHECK(!tile.matches(canvas, 2, 1, 7, 8));
  capture();
}

static size_t count_text(std::string_view text, std::string_view needle) {
  size_t count = 0;
  for (size_t at = 0; (at = text.find(needle, at)) != std::string_view::npos; at += needle.size()) ++count;
  return count;
}

static void presenter_damage_transfer() {
  axtui::Terminal terminal;
  std::string captured;
  terminal.capture_writes(&captured);
  axtui::Canvas canvas(terminal.size().width(), terminal.size().height());
  canvas.clear(axtui::rgb(0x101820));
  axtui::Presenter presenter(terminal);
  const std::string image = "\x1b_Ga=T";

  CHECK(presenter.present(canvas, 0, 0, nullptr));
  const size_t full_images = count_text(captured, image);
  const size_t full_bytes = captured.size();
  CHECK(full_images > 1);

  // An empty damage list skips tile comparison and compression but still moves
  // the cursor for text input.
  captured.clear();
  std::vector<axtui::Rect> empty;
  CHECK(presenter.present(canvas, 16, 32, &empty));
  CHECK(count_text(captured, image) == 0);
  CHECK(captured.find("H") != std::string::npos);
  captured.clear();
  CHECK(presenter.present(canvas, 24, 40, nullptr));
  CHECK(count_text(captured, image) == 0);
  CHECK(captured.find("H") != std::string::npos);  // caret still commits without damage

  // One changed tile sends exactly one replacement and skips every other tile.
  canvas.pixel(10, 10, axtui::rgb(0xff8000));
  std::vector<axtui::Rect> damage{{0, 0, 20, 20}};
  captured.clear();
  CHECK(presenter.present(canvas, 0, 0, &damage));
  CHECK(count_text(captured, image) == 1);
  CHECK(captured.size() < full_bytes / 4);

  // Repeating the same damage does not resend an unchanged tile.
  captured.clear();
  CHECK(presenter.present(canvas, 0, 0, &damage));
  CHECK(count_text(captured, image) == 0);

  // After a terminal image failure the presenter resets and resends the full
  // frame even when the caller only passed partial damage.
  terminal.mark_image_failed();
  captured.clear();
  CHECK(presenter.present(canvas, 0, 0, &damage));
  CHECK(count_text(captured, image) == full_images);
  terminal.mark_image_failed();
  captured.clear();
  CHECK(presenter.present(canvas, 0, 0, &empty));
  CHECK(count_text(captured, image) == 0 && presenter.retry_delay() > 0);
}

static void bounded_terminal_sizes() {
  const axtui::TermSize huge = axtui::TermSize{100000, 100000, 100000, 100000}.bounded();
  CHECK(huge.width() <= 8192 && huge.height() <= 8192);
  CHECK(huge.cell_w >= 4 && huge.cell_h >= 8);
  CHECK(static_cast<int64_t>(huge.width()) * huge.height() <= 16'000'000);
  const axtui::TermSize shot = axtui::TermSize{400, 200, 17, 36}.bounded();
  CHECK(static_cast<int64_t>(shot.width()) * shot.height() <= 16'000'000);
  const axtui::TermSize zero = axtui::TermSize{0, 0, 0, 0}.bounded();
  CHECK(zero.cols == 1 && zero.rows == 1);
  CHECK(zero.width() == 4 && zero.height() == 8);
  axtui::Canvas canvas(100000, 100000);
  CHECK(static_cast<int64_t>(canvas.width()) * canvas.height() <= 16'000'000);
}

// Command keys must work with Shift or CapsLock (uppercase text/code).
static void uppercase_command_keys() {
  axtui::Event upper;
  upper.key = axtui::Key::Char;
  upper.text = "Q";
  upper.code = 'Q';
  CHECK(upper.is('q'));
  axtui::Event kitty;
  kitty.key = axtui::Key::Char;
  kitty.text = "K";
  kitty.code = 'k';
  kitty.shift = true;
  CHECK(kitty.is('k') && kitty.exact('K') && !kitty.exact('k'));
  axtui::InputParser parser;
  std::vector<axtui::Event> keys;
  parser.feed("kKGg\x1b[107;2u\x1b[103;2u", keys);
  CHECK(keys.size() == 6);
  if (keys.size() == 6) {
    CHECK(keys[0].exact('k') && !keys[0].exact('K'));
    CHECK(keys[1].exact('K') && !keys[1].exact('k'));
    CHECK(keys[2].exact('G') && keys[3].exact('g'));
    CHECK(keys[4].exact('K') && keys[5].exact('G'));
  }
  axtui::Event digit;
  digit.key = axtui::Key::Char;
  digit.text = "1";
  digit.code = '1';
  CHECK(digit.is('1') && !digit.is('q'));
}

static void input_parser_cases() {
  using namespace axtui;
  auto feed_all = [](const std::string& bytes) {
    InputParser parser;
    std::vector<Event> out;
    parser.feed(bytes, out);
    return out;
  };
  const auto plain = feed_all("a");
  CHECK(plain.size() == 1 && plain[0].key == Key::Char && plain[0].text == "a" && plain[0].code == 'a');
  const auto upper = feed_all("Q");
  CHECK(upper.size() == 1 && upper[0].is('q'));
  const auto ctrl = feed_all("\x03");
  CHECK(ctrl.size() == 1 && ctrl[0].is_ctrl('c'));
  const auto backspace_key = feed_all("\x7f");
  CHECK(backspace_key.size() == 1 && backspace_key[0].key == Key::Backspace);
  const auto up = feed_all("\x1b[A");
  CHECK(up.size() == 1 && up[0].key == Key::Up);
  const auto page_up = feed_all("\x1b[5~");
  CHECK(page_up.size() == 1 && page_up[0].key == Key::PageUp);
  const auto del = feed_all("\x1b[3~");
  CHECK(del.size() == 1 && del[0].key == Key::Delete);
  const auto shift_tab = feed_all("\x1b[Z");
  CHECK(shift_tab.size() == 1 && shift_tab[0].key == Key::Tab && shift_tab[0].shift);
  const auto kitty = feed_all("\x1b[113;5u");
  CHECK(kitty.size() == 1 && kitty[0].key == Key::Char && kitty[0].text == "q" && kitty[0].ctrl);
  const auto kitty_release = feed_all("\x1b[113;1:3u");
  CHECK(kitty_release.size() == 1 && kitty_release[0].release && !kitty_release[0].is('q'));
  const auto alt = feed_all("\x1b" "a");
  CHECK(alt.size() == 1 && alt[0].alt && alt[0].text == "a");
  const auto mouse = feed_all("\x1b[<0;10;20M");
  CHECK(mouse.size() == 1 && mouse[0].type == Event::Type::Mouse && mouse[0].mouse == Event::Mouse::Press &&
        mouse[0].x == 10 && mouse[0].y == 20 && mouse[0].button == 0);
  const auto wheel = feed_all("\x1b[<64;10;20M");
  CHECK(wheel.size() == 1 && wheel[0].mouse == Event::Mouse::WheelUp);
  const auto mouse_release = feed_all("\x1b[<0;10;20m");
  CHECK(mouse_release.size() == 1 && mouse_release[0].mouse == Event::Mouse::Release);
  const auto paste = feed_all("\x1b[200~hello\x1b[201~");
  CHECK(paste.size() == 1 && paste[0].type == Event::Type::Paste && paste[0].text == "hello");
  const auto reply = feed_all("\x1b_Gi=31;OK\x1b\\");
  CHECK(reply.size() == 1 && reply[0].type == Event::Type::Reply && reply[0].text == "_Gi=31;OK");
  const auto cell_reply = feed_all("\x1b[6;17;36t");
  CHECK(cell_reply.size() == 1 && cell_reply[0].type == Event::Type::Reply);

  InputParser split;
  std::vector<Event> out;
  split.feed("\xC3", out);
  CHECK(out.empty() && split.waiting());
  split.feed("\xA9", out);
  CHECK(out.size() == 1 && out[0].text == "\xC3\xA9" && out[0].code == 0xE9);

  InputParser esc;
  std::vector<Event> esc_out;
  esc.feed("\x1b", esc_out);
  CHECK(esc_out.empty() && esc.waiting());
  esc.flush(esc_out);
  CHECK(esc_out.size() == 1 && esc_out[0].key == Key::Escape);
}

static void editor_cases() {
  using namespace axtui;
  auto char_event = [](char c, bool ctrl = false, bool alt = false) {
    Event e;
    e.key = Key::Char;
    e.text = std::string(1, c);
    e.code = static_cast<unsigned char>(c);
    e.ctrl = ctrl;
    e.alt = alt;
    return e;
  };
  Editor ed;
  ed.set("hello world");
  CHECK(ed.handle(char_event('!')) && ed.text() == "hello world!");
  Event backspace;
  backspace.key = Key::Backspace;
  CHECK(ed.handle(backspace) && ed.text() == "hello world");
  CHECK(ed.handle(char_event('u', true)) && ed.text().empty());

  Editor hist;
  hist.set("one");
  hist.remember("one");
  hist.set("two");
  hist.remember("two");
  hist.set("draft");
  CHECK(hist.history(-1) && hist.text() == "two");
  CHECK(hist.history(-1) && hist.text() == "one");
  CHECK(!hist.history(-1));
  CHECK(hist.history(1) && hist.text() == "two");
  CHECK(hist.history(1) && hist.text() == "draft");

  Editor paste;
  Event paste_event;
  paste_event.type = Event::Type::Paste;
  paste_event.text = "a\r\nb\rc";
  CHECK(paste.handle(paste_event) && paste.text() == "a\nb\nc");

  Editor words;
  words.set("foo bar");
  Event alt_left;
  alt_left.key = Key::Left;
  alt_left.alt = true;
  CHECK(words.handle(alt_left) && words.cursor() == 4);

  Editor lines;
  lines.set("ab\ncdef");
  Event up;
  up.key = Key::Up;
  CHECK(lines.handle(up) && lines.cursor() == 2);

  Editor unicode;
  unicode.set("h\xC3\xA9");
  CHECK(unicode.handle(backspace) && unicode.text() == "h");
}

static void text_layout_cases() {
  using namespace axtui;
  const Color white = rgb(0xffffff);
  const auto wrapped = wrap({{"hello world foo", white}}, 5);
  CHECK(wrapped.size() >= 3);
  for (const Line& line : wrapped) CHECK(line.cols <= 5);
  const auto cjk = wrap({{"\xE4\xB8\xAD\xE6\x96\x87\xE4\xB8\xAD\xE6\x96\x87", white}}, 4);
  CHECK(cjk.size() == 2 && cjk[0].cols == 4 && cjk[1].cols == 4);
  const Line cut = elide({{"hello world", white}}, 5);
  CHECK(cut.text() == "hell\xE2\x80\xA6" && cut.cols == 5);
  CHECK(elide({{"hi", white}}, 5).text() == "hi");
  CHECK(elide({{"hi", white}}, 0).text().empty());
  CHECK(text_cols("\xF0\x9F\x87\xBA\xF0\x9F\x87\xB8") == 2);
  CHECK(visible("\x1b[31m") == "<U+001B>[31m");
  CHECK(visible("\t") == "    ");
  CHECK(visible("\xE2\x80\xAE") == "<U+202E>");
  const std::string invalid = "\xFF";
  size_t at = 0;
  CHECK(decode(invalid, at) == 0xFFFD && at == 1);
}

static void live_rejects_bad_interval() {
  bool threw = false;
  try {
    Live bad(0, false);
    (void)bad;
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

static void live_slow_cadence() {
  const SlowCadence half = slow_cadence(0.5);
  CHECK(half.temperatures == 2.0 && half.connections == 4.0);
  const SlowCadence one = slow_cadence(1.0);
  CHECK(one.temperatures == 4.0 && one.connections == 8.0);
  const SlowCadence ten = slow_cadence(10.0);
  CHECK(ten.temperatures == 40.0 && ten.connections == 80.0);
  const SlowCadence sixty = slow_cadence(60.0);
  CHECK(sixty.temperatures == 60.0 && sixty.connections == 120.0);
}

// A small PNG decoder for the screenshot test: checks signature, CRCs, IHDR
// and that IDAT holds one zlib stream of uncompressed-size rows.
static uint32_t png_u32(const std::vector<uint8_t>& data, size_t at) {
  return (static_cast<uint32_t>(data[at]) << 24) | (static_cast<uint32_t>(data[at + 1]) << 16) |
         (static_cast<uint32_t>(data[at + 2]) << 8) | data[at + 3];
}

static void png_screenshot_is_valid() {
  const std::string path = "png-check.png";
  axtui::Canvas canvas(17, 11);
  canvas.clear(axtui::rgb(0x203040));
  canvas.pixel(3, 4, axtui::rgb(0xff8000));
  CHECK(axtui::write_png(canvas, path));
  std::ifstream in(path, std::ios::binary);
  const std::vector<uint8_t> data{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  std::remove(path.c_str());
  const uint8_t signature[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  CHECK(data.size() > 8 && std::equal(std::begin(signature), std::end(signature), data.begin()));
  // CRC-32 (PNG polynomial) computed here so the test does not link zlib.
  auto crc = [](const uint8_t* bytes, size_t size) {
    uint32_t value = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i) {
      value ^= bytes[i];
      for (int bit = 0; bit < 8; ++bit) value = (value >> 1) ^ (value & 1 ? 0xEDB88320u : 0);
    }
    return value ^ 0xFFFFFFFFu;
  };
  size_t at = 8;
  bool saw_ihdr = false, saw_iend = false;
  std::vector<uint8_t> idat;
  while (at + 12 <= data.size()) {
    const uint32_t length = png_u32(data, at);
    if (at + 12 + static_cast<size_t>(length) > data.size()) break;
    const uint8_t* type = data.data() + at + 4;
    const uint8_t* body = type + 4;
    CHECK(crc(type, 4 + length) == png_u32(data, at + 8 + length));
    if (std::string{reinterpret_cast<const char*>(type), 4} == "IHDR") {
      saw_ihdr = true;
      CHECK(length == 13 && png_u32(data, at + 8) == 17 && png_u32(data, at + 12) == 11);
      CHECK(body[8] == 8 && body[9] == 2);  // 8-bit RGB
    } else if (std::string{reinterpret_cast<const char*>(type), 4} == "IDAT") {
      idat.insert(idat.end(), body, body + length);
    } else if (std::string{reinterpret_cast<const char*>(type), 4} == "IEND") {
      saw_iend = true;
      at += 12 + length;
      break;
    }
    at += 12 + length;
  }
  CHECK(saw_ihdr && saw_iend && at == data.size());
  const size_t stride = 1 + static_cast<size_t>(canvas.width()) * axtui::Canvas::channels;
  std::vector<uint8_t> raw(static_cast<size_t>(canvas.height()) * stride);
  uLongf raw_size = static_cast<uLongf>(raw.size());
  CHECK(uncompress(raw.data(), &raw_size, idat.data(), static_cast<uLong>(idat.size())) == Z_OK);
  CHECK(raw_size == raw.size());
  bool filters_zero = true;
  for (int y = 0; y < canvas.height(); ++y) filters_zero = filters_zero && raw[static_cast<size_t>(y) * stride] == 0;
  CHECK(filters_zero);
  const size_t pixel = 4 * stride + 1 + 3 * axtui::Canvas::channels;
  CHECK(raw[pixel] == 0xFF && raw[pixel + 1] == 0x80 && raw[pixel + 2] == 0x00);
}

// Slow domains are overlaid on fast rates by identity and survive fast cycles.
static void slow_domains() {
  Snapshot a = reading(10), b = reading(11), c = reading(12);
  a.cores = {{0, 0, 100, 0}};
  b.cores = {{90, 0, 110, 0}};
  c.cores = {{180, 0, 120, 0}};
  a.memory.total = b.memory.total = c.memory.total = 1 << 20;
  auto make_process = [](uint64_t cpu) {
    Process p;
    p.pid = 7;
    p.started = 3;
    p.name = "proc7";
    p.has_cpu = p.has_memory = true;
    p.cpu_ns = cpu;
    return p;
  };
  a.processes = {make_process(0)};
  b.processes = {make_process(100000000)};
  c.processes = {make_process(200000000)};
  Monitor monitor;
  monitor.update(a);
  Rates r = monitor.update(b);
  CHECK(!r.temperatures.cpu_c && !r.temperatures.gpu_c);
  CHECK(!r.has_process_net && r.connections->empty() && r.processes[0].sockets == 0);
  SlowUpdate slow;
  slow.has_temperatures = true;
  slow.temperatures_at = 11.5;
  slow.temperatures = {50.0, 40.0};
  slow.has_connections = true;
  slow.connections_at = 11.6;
  Connection connection;
  connection.owner = {7, 3};
  connection.process = "proc7";
  connection.protocol = "tcp4";
  connection.state = "ESTABLISHED";
  connection.local = "127.0.0.1:1";
  connection.remote = "127.0.0.1:2";
  slow.connections = {connection};
  slow.sockets = {{ProcessId{7, 3}, 2}};
  slow.has_process_net = true;
  slow.process_net_at = 11.7;
  slow.network = {{ProcessId{7, 3}, 1000.0, 500.0}};
  monitor.apply_slow(std::move(slow));
  r = monitor.update(c);
  CHECK(r.temperatures.cpu_c == 50.0 && r.temperatures.gpu_c == 40.0);
  CHECK(r.temperatures_at == 11.5 && r.connections_at == 11.6 && r.process_net_at == 11.7);
  CHECK(r.connections->size() == 1 && r.established == 1 && r.listening == 0);
  CHECK(r.has_process_net && r.processes[0].has_net);
  CHECK(near(r.processes[0].net_in, 1000.0) && near(r.processes[0].net_out, 500.0));
  CHECK(r.processes[0].sockets == 2 && r.slow_error.empty());
  // A slow failure keeps the last valid values and never stops fast rates.
  SlowUpdate failure;
  failure.temperature_error = "slow boom";
  monitor.apply_slow(std::move(failure));
  Snapshot d = reading(13);
  d.cores = {{270, 0, 130, 0}};
  d.memory.total = 1 << 20;
  d.processes = {make_process(300000000)};
  r = monitor.update(d);
  CHECK(r.slow_error == "slow boom" && r.processes[0].has_cpu);
  CHECK(r.temperatures.cpu_c == 50.0 && r.connections->size() == 1 && r.has_process_net);
  // A new absent process cannot inherit the old target's slow values.
  d.at = 14;
  Process other = make_process(0);
  other.pid = 8;
  other.started = 4;
  d.processes = {other};
  r = monitor.update(d);
  CHECK(r.processes[0].sockets == 0 && !r.processes[0].has_net);
  // A different slow domain succeeding must not hide a persistent failure;
  // only that domain's next valid result clears its error.
  SlowUpdate connections_ok;
  connections_ok.has_connections = true;
  connections_ok.connections_at = 12.5;
  monitor.apply_slow(std::move(connections_ok));
  d.at = 15;
  r = monitor.update(d);
  CHECK(r.slow_error == "slow boom");
  SlowUpdate temperatures_ok;
  temperatures_ok.has_temperatures = true;
  temperatures_ok.temperatures_at = 15.5;
  monitor.apply_slow(std::move(temperatures_ok));
  d.at = 16;
  r = monitor.update(d);
  CHECK(r.slow_error.empty() && !r.temperatures.cpu_c);
  // Resume resets the slow state too.
  monitor.resume();
  r = monitor.update(d);
  CHECK(!r.temperatures.cpu_c && r.connections->empty() && !r.has_process_net && r.slow_error.empty());
}

// A blocked slow job does not delay fast publication; its result arrives later.
static void live_slow_does_not_block_fast() {
  std::atomic<int> fast_calls{0};
  auto fast = [&](bool) -> Snapshot {
    const int call = ++fast_calls;
    Snapshot s;
    s.at = 100.0 + call;
    s.logical_cpus = 1;
    s.cores.push_back({0, static_cast<uint32_t>(call * 100), 0, 0});
    s.memory.total = 1 << 20;
    s.memory.used = 1 << 19;
    return s;
  };
  std::atomic<bool> release{false};
  std::atomic<int> slow_calls{0};
  SlowSource slow;
  slow.temperatures = [&](const std::atomic<bool>* stop) {
    ++slow_calls;
    while (!release.load() && !(stop && stop->load())) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return Temperatures{42.0, std::nullopt};
  };
  Live live(0.06, false, fast, std::move(slow));
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (slow_calls.load() < 1 && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  CHECK(slow_calls.load() == 1);
  double first_at = -1;
  const double start = live.latest()->at;
  while (std::chrono::steady_clock::now() < deadline) {
    const auto r = live.latest();
    if (r->at > start && r->interval > 0) {
      first_at = r->at;
      CHECK(!r->temperatures.cpu_c);  // slow still blocked
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  CHECK(first_at > start);
  release = true;
  bool got = false;
  const auto slow_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (std::chrono::steady_clock::now() < slow_deadline) {
    const auto r = live.latest();
    if (r->temperatures.cpu_c && *r->temperatures.cpu_c == 42.0) {
      got = true;
      CHECK(r->temperatures_at > 0);
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  CHECK(got);
}

static Snapshot fast_counter_snapshot(int call) {
  Snapshot s;
  s.at = 100.0 + call;
  s.logical_cpus = 1;
  s.cores.push_back({0, static_cast<uint32_t>(call * 100), 0, 0});
  s.memory.total = 1 << 20;
  s.memory.used = 1 << 19;
  return s;
}

static void live_pause_discards_fast_failure() {
  std::atomic<int> calls{0};
  std::atomic<bool> release{false};
  Live live(0.06, false, [&](bool) {
    const int call = ++calls;
    if (call == 2) {
      while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
      throw std::runtime_error("old failure");
    }
    return fast_counter_snapshot(call);
  });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (calls.load() < 2 && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  live.set_paused(true);
  const auto frozen = live.latest();
  release = true;
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  CHECK(calls.load() == 2 && frozen == live.latest() && frozen->sample_error.empty());
}

static void live_multiple_slow_failures() {
  SlowSource slow;
  slow.temperatures = [](auto) -> Temperatures { throw std::runtime_error("temperature failed"); };
  slow.connections = [](auto) -> ConnectionSample { throw std::runtime_error("connections failed"); };
  Live live(0.1, true, [](bool) { return fast_counter_snapshot(1); }, slow);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (std::chrono::steady_clock::now() < deadline) {
    const auto frame = live.latest();
    if (frame->slow_error.find("temperature failed") != std::string::npos &&
        frame->slow_error.find("connections failed") != std::string::npos) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(false);
}

static void live_network_becomes_unavailable() {
  SlowSource slow;
  int polls = 0;
  slow.process_network = [&](auto) {
    ++polls;
    if (polls > 2) return ProcessNetSample{};
    return ProcessNetSample{true, double(polls), {{{7, 3}, uint64_t(polls) * 100, 0}}};
  };
  int calls = 0;
  Live live(0.06, true, [&](bool) {
    Snapshot s = fast_counter_snapshot(++calls);
    auto p = process(7, 0, 0, 0);
    p.started = 3;
    s.processes.push_back(p);
    return s;
  }, slow);
  bool saw_rate = false;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
  while (std::chrono::steady_clock::now() < deadline) {
    const auto frame = live.latest();
    if (frame->has_process_net) saw_rate = true;
    else if (saw_rate) {
      CHECK(!frame->process_net_at && !can_sort(*frame, Sort::Network));
      CHECK(!frame->processes.front().has_net && frame->processes.front().net_in == 0);
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(false);
}

static void live_shutdown_while_paused() {
  for (int i = 0; i < 30; ++i) {
    SlowSource slow;
    slow.temperatures = [](auto) { return Temperatures{}; };
    Live live(60, false, [](bool) { return fast_counter_snapshot(1); }, slow);
    live.set_paused(true);
  }
}

static void live_pause_cancels_and_discards_slow() {
  std::atomic<int> fast_calls{0}, slow_calls{0};
  std::atomic<bool> cancelled{false};
  auto fast = [&](bool) { return fast_counter_snapshot(++fast_calls); };
  SlowSource slow;
  slow.temperatures = [&](const std::atomic<bool>* stop) {
    const int call = ++slow_calls;
    if (call == 1) {
      while (!stop->load()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
      cancelled = true;
      return Temperatures{66.0, std::nullopt};
    }
    return Temperatures{43.0, std::nullopt};
  };
  Live live(0.06, false, fast, std::move(slow));
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (slow_calls.load() == 0 && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  CHECK(slow_calls.load() == 1);
  live.set_paused(true);
  while (!cancelled.load() && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  CHECK(cancelled.load());  // the in-flight slow callback sees cancellation
  live.set_paused(false);
  bool resumed = false;
  const auto resumed_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (std::chrono::steady_clock::now() < resumed_deadline) {
    const auto r = live.latest();
    if (r->temperatures.cpu_c) {
      CHECK(*r->temperatures.cpu_c == 43.0);  // the pre-pause result was discarded
      resumed = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  CHECK(resumed);
}

static void live_destroy_cancels_slow() {
  std::atomic<int> fast_calls{0}, slow_calls{0};
  std::atomic<bool> cancelled{false};
  auto fast = [&](bool) { return fast_counter_snapshot(++fast_calls); };
  auto start = std::chrono::steady_clock::now();
  {
    SlowSource slow;
    slow.temperatures = [&](const std::atomic<bool>* stop) {
      ++slow_calls;
      while (!stop->load()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
      cancelled = true;
      return Temperatures{};
    };
    Live live(0.06, false, fast, std::move(slow));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (slow_calls.load() == 0 && std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    CHECK(slow_calls.load() == 1);
    start = std::chrono::steady_clock::now();
  }
  const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  CHECK(cancelled.load());
  CHECK(elapsed < 1.0);
}

static void live_no_network_skips_network_tasks() {
  std::atomic<int> fast_calls{0}, temperatures{0}, connections{0}, network{0};
  auto fast = [&](bool) { return fast_counter_snapshot(++fast_calls); };
  SlowSource slow;
  slow.temperatures = [&](const std::atomic<bool>*) {
    ++temperatures;
    return Temperatures{};
  };
  slow.connections = [&](const std::atomic<bool>*) {
    ++connections;
    return ConnectionSample{};
  };
  slow.process_network = [&](const std::atomic<bool>*) {
    ++network;
    return ProcessNetSample{};
  };
  {
    Live live(0.06, false, fast, std::move(slow));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
  }
  CHECK(temperatures.load() >= 1);
  CHECK(connections.load() == 0);
  CHECK(network.load() == 0);
}

static void platform_sampling_work() {
  reset_sampling_metrics();
  (void)sample(false, nullptr, false);
  auto& metrics = sampling_metrics();
  CHECK(metrics.fast_calls.load() == 1);
  CHECK(metrics.temperature_polls.load() == 0);
  CHECK(metrics.connection_polls.load() == 0);
  CHECK(metrics.process_network_polls.load() == 0);
  CHECK(metrics.proc_fd_entries.load() == 0);
  CHECK(metrics.proc_net_reads.load() == 0);

  reset_sampling_metrics();
  (void)sample_temperatures();
  CHECK(metrics.temperature_polls.load() == 1);
  CHECK(metrics.connection_polls.load() == 0);

  reset_sampling_metrics();
  (void)sample_connections();
  CHECK(metrics.connection_polls.load() == 1);
#if defined(__linux__)
  CHECK(metrics.proc_fd_entries.load() > 0);
  CHECK(metrics.proc_net_reads.load() == 4);
#elif defined(_WIN32)
  CHECK(metrics.windows_connection_queries.load() == 4);
  CHECK(metrics.windows_process_opens.load() == 0);
#endif

#ifdef __APPLE__
  reset_sampling_metrics();
  (void)sample_fast(false);
  (void)sample_fast(false);
  CHECK(metrics.process_batches.load() >= 2);
  CHECK(metrics.process_metadata_cache_hits.load() > 0);
  CHECK(metrics.proc_fd_entries.load() == 0);
  CHECK(metrics.proc_net_reads.load() == 0);
#elif defined(_WIN32)
  (void)sample_fast(false);
  reset_sampling_metrics();
  (void)sample_fast(false);
  CHECK(metrics.process_batches.load() >= 1);
  CHECK(metrics.windows_process_opens.load() == 0);
  CHECK(metrics.windows_interface_queries.load() == 0);
  CHECK(metrics.windows_interface_updates.load() > 0);
#endif
}

// A frame built twice with the same Rates object reuses the ranked rows.
static void dashboard_rank_cache() {
  Rates r = busy_rates();
  DashState state;
  axtui::Tester t([&](axtui::Ui& ui) { return dashboard(ui, r, state, false); }, axtui::TermSize{120, 40, 17, 36});
  t.idle();
  CHECK(state.ranked_valid);
  const auto* cached = &state.ranked_rows;
  const size_t size = state.ranked_rows.size();
  CHECK(size > 0);
  t.press(axtui::Key::Down);
  t.idle();
  CHECK(state.ranked_rows.size() == size);
  CHECK(state.selected_process.pid == r.processes[1].pid);
  (void)cached;
  r.processes[0].cpu = 90;  // an in-place mutation invalidates via the fingerprint
  t.idle();
  CHECK(state.selected_process.pid == r.processes[1].pid && state.selected == 1);
  Rates next = r;
  DashState fresh;
  axtui::Tester t2([&](axtui::Ui& ui) { return dashboard(ui, next, fresh, false); }, axtui::TermSize{120, 40, 17, 36});
  t2.idle();
  CHECK(fresh.ranked_valid);
  // A new frame object with identical contents must hit the index cache
  // without dereferencing the previous object's processes.
  Rates copy = r;
  axtui::Tester t3([&](axtui::Ui& ui) { return dashboard(ui, copy, state, false); }, axtui::TermSize{120, 40, 17, 36});
  t3.idle();
  CHECK(state.ranked_rows.size() == size);
  CHECK(state.selected_process.pid == r.processes[1].pid);
  CHECK(state.last_processes.size() == size);
}

// Synthetic scale: 500 processes keep history and ordering correct.
static void large_process_set() {
  Monitor monitor;
  auto make = [](double at, uint64_t step) {
    Snapshot s = reading(at);
    for (int i = 0; i < 500; ++i) {
      Process p;
      p.pid = 1000 + i;
      p.started = 7;
      p.name = "p" + std::to_string(i);
      p.has_cpu = p.has_memory = p.has_disk = true;
      p.cpu_ns = static_cast<uint64_t>(i) * 1000000 + step * 100000000;
      p.footprint = static_cast<uint64_t>(i + 1) << 20;
      s.processes.push_back(std::move(p));
    }
    return s;
  };
  monitor.update(make(0, 0));
  Rates r;
  for (int i = 1; i <= 3; ++i) r = monitor.update(make(i, static_cast<uint64_t>(i)));
  CHECK(r.processes.size() == 500);
  CHECK(r.history.size() == 3);
  const auto rows = ranked(r, Sort::Memory);
  CHECK(rows.size() == 500 && rows.front()->pid == 1499);
  CHECK(r.process_history({1000, 7}).cpu.size() == 3);
  CHECK(r.process_history({9999, 7}).cpu.empty());
}

static void profile_concurrent_windows() {
  const char* path = "kpop-windows-test.jsonl";
  auto& profiler = Profiler::instance();
  CHECK(profiler.open(path));
  std::thread sampler([&] {
    for (int i = 0; i < 10000; ++i) profiler.record_slow("connections", 0.001);
  });
  for (int i = 0; i < 30; ++i) profiler.maybe_write(true);
  sampler.join();
  CHECK(profiler.close());
  std::ifstream in(path);
  int total = 0;
  const std::string key = "\"connections\":[";
  for (std::string line; std::getline(in, line);) {
    const auto pos = line.find(key);
    CHECK(pos != std::string::npos);
    if (pos == std::string::npos) continue;
    const auto comma = line.find(',', pos);
    const int calls = std::stoi(line.substr(pos + key.size()));
    CHECK(near(std::stod(line.substr(comma + 1)), calls));
    total += calls;
  }
  CHECK(total == 10000);
  in.close();
  std::remove(path);
}

static void profile_records_jsonl() {
  const std::string path = "kpop-profile-test.jsonl";
  std::remove(path.c_str());
  Profiler& profiler = Profiler::instance();
  CHECK(profiler.open(path));
  (void)sample(false);
  Rates r = busy_rates();
  DashState state;
  axtui::Tester tester([&](axtui::Ui& ui) { return dashboard(ui, r, state, false); }, {120, 40, 17, 36});
  tester.idle();
  profiler.maybe_write(false);  // less than five seconds: nothing yet
  {
    std::ifstream in(path, std::ios::binary);
    CHECK(in.peek() == std::ifstream::traits_type::eof());
  }
  CHECK(profiler.close());
  std::ifstream in(path, std::ios::binary);
  const std::string line{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  CHECK(!line.empty() && line.find('\n') == line.size() - 1);
  CHECK(line.find("\"fast\":{\"calls\":1,") != std::string::npos);
  CHECK(line.find("\"temperatures\":[1,") != std::string::npos);
  CHECK(line.find("\"dashboard\":{\"frames\":") != std::string::npos);
  CHECK(line.find("\"dashboard\":{\"frames\":0,") == std::string::npos);
  CHECK(line.find("\"full_frames\":1,") != std::string::npos);
  CHECK(line.find("\"slow_max_ms\":{") != std::string::npos);
  CHECK(line.find("\"platform_ms\":{") != std::string::npos);
  CHECK(line.find("\"compression_bytes\":") != std::string::npos);
  in.close();
  std::remove(path.c_str());
}

int main() {
  input_parser_cases();
  editor_cases();
  text_layout_cases();
  live_rejects_bad_interval();
  live_slow_cadence();
  png_screenshot_is_valid();
  bounded_terminal_sizes();
  packed_canvas_pixels();
  base64_payload();
  tile_payload_cases();
  repeated_tile_rows();
  presenter_damage_transfer();
  uppercase_command_keys();
  temperature_readings();
  terminal_palette();
  histories_and_events();
  paired_counters();
  history_duration_and_resume();
  disk_ranking();
  dashboard_before_first_sample();
  process_connection_identity();
  process_termination_confirmation();
  vim_list_navigation();
  compact_chart_legend_repaint();
  detail_partial_repaint();
  dashboard_interaction();
  dashboard_processes_only();
  cpu_and_memory();
  first_reading_has_no_rates();
  network();
  processes();
  counters_that_go_backwards_count_as_nothing();
  formatting();
  missing_counters();
  sampler_tracks_current_process();
  real_readings();
  fitted_labels();
  hover_reuses_layout();
  screenshot_matches_playback();
  dashboard_partial_repaint_matches_full();
  terminate_child_process();
  live_sampler();
  live_sampler_failure();
  slow_domains();
  live_slow_does_not_block_fast();
  live_pause_discards_fast_failure();
  live_multiple_slow_failures();
  live_network_becomes_unavailable();
  live_shutdown_while_paused();
  live_pause_cancels_and_discards_slow();
  live_destroy_cancels_slow();
  live_no_network_skips_network_tasks();
  platform_sampling_work();
  dashboard_rank_cache();
  large_process_set();
  profile_concurrent_windows();
  profile_records_jsonl();
  if (failures) {
    std::printf("terminal_activity tests: %d failed\n", failures);
    return 1;
  }
  std::printf("terminal_activity tests: all passed\n");
  return 0;
}
