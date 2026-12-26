#include "axtui/presenter.hpp"

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <exception>
#include <functional>
#include <semaphore>
#include <thread>
#include <stdexcept>

#include "axtui/log.hpp"
#include "axtui/metrics.hpp"
#include "axtui/text.hpp"

namespace axtui {

namespace {
// Each compression worker owns its stream. A reset starts a standalone zlib
// image without allocating the dictionary again.
struct Compressor {
  z_stream stream{};
  Compressor() {
    if (deflateInit2(&stream, 1, Z_DEFLATED, 15, 6, Z_DEFAULT_STRATEGY) != Z_OK)
      throw std::runtime_error("cannot initialize tile compression");
  }
  ~Compressor() { deflateEnd(&stream); }

  void send(std::string& out, const std::string& pixels) {
    if (deflateReset(&stream) != Z_OK) throw std::runtime_error("cannot reset tile compression");
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(pixels.data()));
    stream.avail_in = static_cast<uInt>(pixels.size());
    // One extra byte distinguishes an exact 4096-character payload from a continuation.
    Bytef block[3073];
    size_t kept = 0;
    for (;;) {
      stream.next_out = block + kept;
      stream.avail_out = static_cast<uInt>(sizeof block - kept);
      const int status = deflate(&stream, Z_FINISH);
      if (status != Z_OK && status != Z_STREAM_END) throw std::runtime_error("tile compression failed");
      const size_t size = sizeof block - stream.avail_out;
      const bool more = size == sizeof block;
      out += more ? "1;" : "0;";
      append_base64(out, {reinterpret_cast<const char*>(block), size - more});
      out += "\x1b\\";
      if (!more) break;
      out += "\x1b_Gq=1,m=";
      block[0] = block[3072];
      kept = 1;
      if (status == Z_STREAM_END) {
        out += "0;" + base64({reinterpret_cast<const char*>(block), 1}) + "\x1b\\";
        break;
      }
    }
  }
};

#ifdef _WIN32
bool to_shared_memory(const std::string&, const std::string&) { return false; }
#else
bool to_shared_memory(const std::string& name, const std::string& bytes) {
  int fd = shm_open(name.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
  if (fd < 0) return false;
  bool ok = ftruncate(fd, static_cast<off_t>(bytes.size())) == 0;
  void* p = ok ? mmap(nullptr, bytes.size(), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
  ok = p != MAP_FAILED;
  if (ok) {
    std::memcpy(p, bytes.data(), bytes.size());
    munmap(p, bytes.size());
  }
  ::close(fd);
  if (!ok) shm_unlink(name.c_str());
  return ok;
}
#endif
}

namespace detail {
std::string tile_payload(const std::string& pixels) {
  Compressor compressor;
  std::string out;
  out.reserve(pixels.size() / 2 + 64);
  compressor.send(out, pixels);
  return out;
}
}

// Each worker borrows the frame callback until it signals completion.
struct Presenter::Worker {
  std::binary_semaphore start{0}, done{0};
  const std::function<void()>* task = nullptr;
  std::thread thread{[this] {
    for (;;) {
      start.acquire();
      if (!task) return;
      (*task)();
      done.release();
    }
  }};

  ~Worker() {
    task = nullptr;
    start.release();
    thread.join();
  }
};

Presenter::Presenter(Terminal& t) : term_(t), base_((static_cast<uint32_t>(getpid()) & 0x7FFF) << 16) {}

Presenter::~Presenter() {
#ifndef _WIN32
  for (const std::string& n : names_) shm_unlink(n.c_str());
#endif
}

void Presenter::reset() {
  std::string out;
  for (size_t i = 0; i < tiles_.size(); ++i)
    for (int k = 0; k < 2; ++k)
      if (tiles_[i].shown) out += "\x1b_Ga=d,d=I,q=2,i=" + std::to_string(base_ + i * 2 + k + 1) + "\x1b\\";
  out += "\x1b[2J";
  term_.write(out);
  tiles_.clear();
  workers_.clear();
  std::string().swap(output_);
}

void Presenter::build(const Canvas& c) {
  w_ = c.width();
  h_ = c.height();
  tiles_.clear();
  // A changed number should not force transmission of the whole row.
  // Bound image count on large terminals and keep shared-memory names under 64.
  const auto& s = term_.size();
  const int tw = (term_.shared_memory() ? std::max(48, (s.cols + 3) / 4)
                                        : std::max(10, (s.cols + 15) / 16)) * s.cell_w;
  const int th = (term_.shared_memory() ? std::max(4, (s.rows + 15) / 16)
                                        : std::max(2, (s.rows + 31) / 32)) * s.cell_h;
  for (int y = 0; y < h_; y += th)
    for (int x = 0; x < w_; x += tw) tiles_.push_back({x, y, std::min(tw, w_ - x), std::min(th, h_ - y)});
}

void Presenter::send(std::string& out, const Canvas& c, Tile& t, uint32_t id, uint64_t serial) const {
  static thread_local std::string pixels;
  t.pixels.capture(c, t.x, t.y, t.w, t.h, pixels);

  // C=1 keeps the cursor still, and q=1 asks only for errors.
  const std::string head = "\x1b[" + std::to_string(t.y / term_.size().cell_h + 1) + ";" +
                           std::to_string(t.x / term_.size().cell_w + 1) + "H\x1b_Ga=T,q=1,C=1,f=24,i=" + std::to_string(id) +
                           ",p=1,s=" + std::to_string(t.w) + ",v=" + std::to_string(t.h);
  if (term_.shared_memory()) {
    const std::string name = "/axtui-" + std::to_string(getpid()) + "-" + std::to_string(serial);
    if (to_shared_memory(name, pixels)) {
      out += head + ",t=s;" + base64(name) + "\x1b\\";
      return;
    }
  }
  static thread_local Compressor compressor;
  out += head + ",t=d,o=z,m=";
  compressor.send(out, pixels);
}

double Presenter::retry_delay() const {
  if (!retry_pending_) return -1;
  return std::max(0.0, std::chrono::duration<double>(retry_after_ - std::chrono::steady_clock::now()).count());
}

bool Presenter::present(const Canvas& c, float caret_x, float caret_y, const std::vector<Rect>* damage) {
  using Clock = std::chrono::steady_clock;
  const bool measure = metrics_enabled();
  auto ns = [](Clock::duration d) { return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count()); };
  const auto compare_start = measure ? Clock::now() : Clock::time_point{};
  bool rebuilt = false;
  if (term_.image_failed()) {
    term_.stop_shared_memory();
    retry_pending_ = true;
  }
  const bool retry = retry_pending_ && Clock::now() >= retry_after_;
  if (retry) {
    log("retrying failed images with a full direct transfer");
    retry_pending_ = false;
    retry_after_ = Clock::now() + std::chrono::seconds(2);
    if (!tiles_.empty()) reset();
  }
  if (tiles_.empty() || c.width() != w_ || c.height() != h_) {
    if (!tiles_.empty()) reset();
    build(c);
    rebuilt = true;
  }
  if (rebuilt) damage = nullptr;
  // Each changed tile is a job. Compressing is most of the work, and the tiles don't
  // depend on each other, so they're done at the same time and joined in order.
  struct Job {
    size_t tile;
    uint32_t id;
    uint64_t serial;
    std::string out;
  };
  std::vector<Job> jobs;
  size_t input_bytes = 0;
  for (size_t i = 0; i < tiles_.size(); ++i) {
    Tile& t = tiles_[i];
    if (damage) {
      bool hit = false;
      for (const Rect& r : *damage) {
        if (r.right() <= t.x || r.bottom() <= t.y || r.x >= t.x + t.w || r.y >= t.y + t.h) continue;
        hit = true;
        break;
      }
      if (!hit) continue;
    }
    if (t.shown && t.pixels.matches(c, t.x, t.y, t.w, t.h)) continue;
    Job job{i, 0, serial_++, {}};
    const uint32_t first = base_ + static_cast<uint32_t>(i) * 2 + 1;
    const bool next = t.shown ? !t.second : false;
    job.id = first + next;
    input_bytes += static_cast<size_t>(t.w) * t.h * Canvas::channels;
    jobs.push_back(std::move(job));
  }
  const auto compare_end = measure ? Clock::now() : Clock::time_point{};
  const TermSize& size = term_.size();
  auto caret_move = [&] {
    return "\x1b[" + std::to_string(std::clamp(static_cast<int>(caret_y) / size.cell_h + 1, 1, size.rows)) + ";" +
           std::to_string(std::clamp(static_cast<int>(caret_x) / size.cell_w + 1, 1, size.cols)) + "H";
  };
  if (jobs.empty()) {
    const std::string move = caret_move();
    const auto write_start = measure ? Clock::now() : Clock::time_point{};
    const bool ok = term_.write(move);
    if (measure) record_present(ns(compare_end - compare_start), 0,
                                ns(Clock::now() - write_start), move.size(), 0);
    return ok;
  }
  const auto compress_start = measure ? Clock::now() : Clock::time_point{};
  std::atomic<size_t> taken{0};
  std::exception_ptr failure;
  std::atomic_flag failed{};
  const std::function<void()> work = [&] {
    try {
      for (size_t k; (k = taken++) < jobs.size();) {
        auto& job = jobs[k];
        send(job.out, c, tiles_[job.tile], job.id, job.serial);
      }
    } catch (...) {
      if (!failed.test_and_set()) failure = std::current_exception();
    }
  };
  static const size_t limit = std::clamp(std::thread::hardware_concurrency(), 1u, 3u);
  const size_t helpers = std::min({jobs.size() - 1, limit - 1, input_bytes / (512 * 1024)});
  while (workers_.size() < helpers) workers_.push_back(std::make_unique<Worker>());
  for (size_t i = 0; i < helpers; ++i) {
    workers_[i]->task = &work;
    workers_[i]->start.release();
  }
  work();
  for (size_t i = 0; i < helpers; ++i) workers_[i]->done.acquire();
  if (failure) std::rethrow_exception(failure);
  const auto compress_end = measure ? Clock::now() : Clock::time_point{};

  const auto write_start = measure ? Clock::now() : Clock::time_point{};
  std::string& out = output_;
  out.assign("\x1b[?2026h");  // show all of it at once; reuse the previous capacity
  size_t bytes = 0;
  for (const Job& job : jobs) bytes += job.out.size() + 32;
  out.reserve(bytes + 64);
  for (Job& job : jobs) {
    Tile& t = tiles_[job.tile];
    out += job.out;
    // Only now is the old image replaced, so there's never a gap on screen.
    if (t.shown) out += "\x1b_Ga=d,d=I,q=2,i=" + std::to_string(job.id == base_ + job.tile * 2 + 1 ? job.id + 1 : job.id - 1) + "\x1b\\";
    if (term_.shared_memory()) {
      names_.push_back("/axtui-" + std::to_string(getpid()) + "-" + std::to_string(job.serial));
      if (names_.size() > 64) {
#ifndef _WIN32
        // The terminal has finished reading frames this old, so its shm object can go now.
        shm_unlink(names_.front().c_str());
#endif
        names_.pop_front();
      }
    }
    t.second = job.id != base_ + job.tile * 2 + 1;
    t.shown = true;
  }
  out += caret_move() + "\x1b[?2026l";
  if (logging() && frames_ < 3) log("frame %d: %zu images, %zu bytes, %s", frames_, jobs.size(), out.size(), term_.shared_memory() ? "shared memory" : "direct");
  ++frames_;
  const bool ok = term_.write(out);
  if (measure) {
    size_t cache = 0;
    for (const auto& tile : tiles_) cache += tile.pixels.bytes();
    record_present(ns(compare_end - compare_start), ns(compress_end - compress_start),
                   ns(Clock::now() - write_start), out.size(), jobs.size(), term_.shared_memory() ? 0 : input_bytes, cache, retry);
  }
  return ok;
}

}
