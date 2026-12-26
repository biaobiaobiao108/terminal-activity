#include "axtui/metrics.hpp"

#include <atomic>

namespace axtui {
namespace {

std::atomic<bool> enabled{false};
std::atomic<uint64_t> frames{0}, build_ns_{0}, layout_ns_{0}, regions_ns_{0}, clear_ns_{0}, paint_ns_{0};
std::atomic<uint64_t> presented_frames{0}, compared_ns_{0}, compressed_ns_{0}, write_ns_{0}, bytes{0}, images{0};

std::atomic<uint64_t> full_frames{0}, peak_paint{0}, peak_present{0}, compression_bytes{0}, retries{0}, peak_cache{0};

void peak(std::atomic<uint64_t>& counter, uint64_t value) {
  uint64_t old = counter.load(std::memory_order_relaxed);
  while (value > old && !counter.compare_exchange_weak(old, value, std::memory_order_relaxed)) {}
}

uint64_t take(std::atomic<uint64_t>& value) { return value.exchange(0, std::memory_order_relaxed); }

}

void set_metrics_enabled(bool value) { enabled.store(value, std::memory_order_release); }
bool metrics_enabled() { return enabled.load(std::memory_order_relaxed); }

void record_build(uint64_t build, uint64_t layout) {
  if (!metrics_enabled()) return;
  build_ns_.fetch_add(build, std::memory_order_relaxed);
  layout_ns_.fetch_add(layout, std::memory_order_relaxed);
}

void record_frame(uint64_t regions, uint64_t clear, uint64_t paint, bool full) {
  if (!metrics_enabled()) return;
  frames.fetch_add(1, std::memory_order_relaxed);
  regions_ns_.fetch_add(regions, std::memory_order_relaxed);
  clear_ns_.fetch_add(clear, std::memory_order_relaxed);
  if (full) full_frames.fetch_add(1, std::memory_order_relaxed);
  peak(peak_paint, paint);
  paint_ns_.fetch_add(paint, std::memory_order_relaxed);
}

void record_present(uint64_t compared, uint64_t compressed, uint64_t write, uint64_t sent, uint64_t count,
                    uint64_t input, uint64_t cache, bool retry) {
  if (!metrics_enabled()) return;
  presented_frames.fetch_add(1, std::memory_order_relaxed);
  compared_ns_.fetch_add(compared, std::memory_order_relaxed);
  compressed_ns_.fetch_add(compressed, std::memory_order_relaxed);
  write_ns_.fetch_add(write, std::memory_order_relaxed);
  bytes.fetch_add(sent, std::memory_order_relaxed);
  peak(peak_present, compared + compressed + write);
  peak(peak_cache, cache);
  compression_bytes.fetch_add(input, std::memory_order_relaxed);
  if (retry) retries.fetch_add(1, std::memory_order_relaxed);
  images.fetch_add(count, std::memory_order_relaxed);
}

ActivityMetrics take_metrics() {
  ActivityMetrics out;
  out.frames = take(frames);
  out.build_ns = take(build_ns_);
  out.layout_ns = take(layout_ns_);
  out.regions_ns = take(regions_ns_);
  out.clear_ns = take(clear_ns_);
  out.paint_ns = take(paint_ns_);
  out.presented_frames = take(presented_frames);
  out.compared_ns = take(compared_ns_);
  out.compressed_ns = take(compressed_ns_);
  out.write_ns = take(write_ns_);
  out.bytes = take(bytes);
  out.images = take(images);
  out.full_frames = take(full_frames);
  out.peak_paint_ns = take(peak_paint);
  out.peak_present_ns = take(peak_present);
  out.peak_cache_bytes = take(peak_cache);
  out.compression_bytes = take(compression_bytes);
  out.retries = take(retries);
  return out;
}

}
