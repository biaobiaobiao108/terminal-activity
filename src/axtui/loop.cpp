#include "axtui/loop.hpp"

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>

#include "axtui/presenter.hpp"

namespace axtui {

#ifdef _WIN32
namespace {
HANDLE wake_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
}
void wake() { SetEvent(wake_event); }

std::string run(App& app, LoopOptions options) {
  if (!wake_event) return "cannot create wake event";
  ResetEvent(wake_event);
  HANDLE handles[] = {GetStdHandle(STD_INPUT_HANDLE), wake_event};
  bool g_quit = false;
#else
namespace {
int g_pipe[2] = {-1, -1};
volatile sig_atomic_t g_quit = 0, g_resized = 0;

void poke() {
  const int saved = errno;
  [[maybe_unused]] ssize_t n = ::write(g_pipe[1], "x", 1);
  errno = saved;
}
void on_quit(int) { g_quit = 1, poke(); }
void on_resize(int) { g_resized = 1, poke(); }

void handle(int sig, void (*f)(int)) {
  struct sigaction sa{};
  sa.sa_handler = f;
  sigemptyset(&sa.sa_mask);
  sigaction(sig, &sa, nullptr);
}
}

void wake() {
  if (g_pipe[1] >= 0) poke();
}

std::string run(App& app, LoopOptions options) {
  g_quit = 0;
  g_resized = 0;
  if (g_pipe[0] < 0) {
    if (pipe(g_pipe) != 0) return "couldn't create a pipe";
    for (int fd : g_pipe) {
      fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
      fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
  }
  char drain[256];
  while (::read(g_pipe[0], drain, sizeof drain) > 0) {}
  for (int sig : {SIGTERM, SIGHUP, SIGINT}) handle(sig, on_quit);
  handle(SIGWINCH, on_resize);
  signal(SIGPIPE, SIG_IGN);

#endif
  Terminal term;
  if (std::string e = term.open(options.track_theme); !e.empty()) return e;
  Presenter presenter(term);
  Canvas canvas;
  const auto start = std::chrono::steady_clock::now();
  auto now = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(); };
  auto fit = [&] {
    if (canvas.width() > 1) presenter.reset();
    canvas.resize(term.size().width(), term.size().height());
    app.resized(term.size(), term);
  };
  fit();

  // Over SSH each frame crosses the network, so draw fewer.
  const double least = 1.0 / std::min(std::clamp(options.fps, 1, 120), Terminal::remote() ? 20 : 120);
  double next = 0, drawn = -1, next_theme = 2;
  bool alive = true, hover_pending = false, skipped_stale = false;
  std::vector<Event> events;
  alive = term.read(events);  // what was typed during the checks
  for (const Event& e : events) app.event(e, now());
  while (alive && !g_quit && !app.finished()) {
    double wait = next < 0 ? -1 : std::max(0.0, next - now());
    if (options.track_theme) {
      const double until_theme = std::max(0.0, next_theme - now());
      wait = wait < 0 ? until_theme : std::min(wait, until_theme);
    }
    if (term.escape_pending()) wait = wait < 0 ? 0.03 : std::min(wait, 0.03);
#ifdef _WIN32
    DWORD result = WaitForMultipleObjects(2, handles, FALSE, wait < 0 ? 250 : static_cast<DWORD>(std::ceil(std::min(wait, .25) * 1000)));
    if (result == WAIT_FAILED) return "console wait failed";
    bool input = result == WAIT_OBJECT_0;
    bool timeout = result == WAIT_TIMEOUT;
#else
    pollfd fds[2] = {{STDIN_FILENO, POLLIN, 0}, {g_pipe[0], POLLIN, 0}};
    const int ready = poll(fds, 2, wait < 0 ? -1 : static_cast<int>(std::ceil(wait * 1000)));
    if (ready < 0 && errno != EINTR) break;
    bool input = ready > 0 && fds[0].revents;
    bool timeout = ready == 0;
#endif

    if (options.track_theme && now() >= next_theme) {
      term.query_colors();
      next_theme = now() + 2;
    }
    const bool due = next >= 0 && now() >= next;
    bool draw = false;
    events.clear();
    if (input) {
      alive = term.read(events);
      if (term.image_failed()) draw = true;  // to send it all again another way
    } else if (timeout && term.escape_pending()) {
      term.flush_escape(events);
    }
#ifdef _WIN32
    draw |= result == WAIT_OBJECT_0 + 1;
    auto old = term.size();
    bool refit = term.refresh_size() && (old.cols != term.size().cols || old.rows != term.size().rows);
#else
    if (ready > 0 && (fds[1].revents & POLLIN)) {
      char buf[256];
      while (::read(g_pipe[0], buf, sizeof buf) > 0) {
      }
      draw = true;
    }
    bool refit = false;
    if (g_resized) {
      g_resized = 0;
      refit = term.refresh_size();
    }
#endif
    bool hover_only = hover_pending || (next < 0 && !events.empty());
    if (draw) hover_only = false;  // wake or image error requires a full frame
    draw |= due;
    bool key_input = false;
    for (const Event& e : events) {
      if (e.type != Event::Type::Mouse || e.mouse != Event::Mouse::Move) hover_only = false;
      if (e.type == Event::Type::Key && !e.release) key_input = true;
      if (e.type == Event::Type::Resize) {
        refit = true;
      } else if (e.is_ctrl('z')) {
        term.suspend();
        refit = true;
      } else {
        app.event(e, now());
      }
      draw = true;
    }
    if (refit) {
      hover_only = false;
      fit();
      draw = true;
    }
    if (!draw || !alive || app.finished()) continue;
    const double early = drawn + least - now();
    if (!key_input && !refit && early > 0.001) {
      hover_pending = hover_only;
      next = drawn + least;  // gather input that arrives together into one frame
      continue;
    }
    // Input that arrived while this frame was being built is newer than the
    // frame: present it next round instead of showing a stale screen first.
    bool more_input = false;
#ifdef _WIN32
    {
      DWORD pending = 0;
      more_input = GetNumberOfConsoleInputEvents(handles[0], &pending) && pending > 0;
    }
#else
    {
      pollfd p{STDIN_FILENO, POLLIN, 0};
      more_input = poll(&p, 1, 0) > 0 && (p.revents & POLLIN);
    }
#endif
    if (more_input && !skipped_stale && !refit) {
      skipped_stale = true;
      next = now();  // draw again at once: the skipped frame left processed input unshown
      continue;
    }
    skipped_stale = false;
    hover_pending = false;
    Rect damage{};
    const bool partial = hover_only && app.repaint_hover(canvas, damage);
    if (partial && (damage.w <= 0 || damage.h <= 0)) {
      next = -1;
      continue;
    }
    drawn = now();
    std::vector<Rect> frame_damage;
    const std::vector<Rect>* damage_list = nullptr;
    double delay = -1;
    if (partial) {
      frame_damage.push_back(damage);
      damage_list = &frame_damage;
    } else {
      delay = app.frame(canvas, drawn);
      if (app.damage(frame_damage)) damage_list = &frame_damage;
    }
    next = delay < 0 ? -1 : drawn + std::max(delay, least);
    float cx, cy;
    app.caret(cx, cy);
    alive = presenter.present(canvas, cx, cy, damage_list);
    if (const double retry = presenter.retry_delay(); retry >= 0) {
      const double deadline = now() + retry;
      next = next < 0 ? deadline : std::min(next, deadline);
    }
  }
  term.close();
  return "";
}

}
