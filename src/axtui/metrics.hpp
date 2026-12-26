// Optional renderer counters for the host application's profiler. Disabled by
// default so the normal frame path pays one relaxed atomic load.
#pragma once
#include <cstdint>

namespace axtui {

struct ActivityMetrics {
  uint64_t frames = 0;
  uint64_t build_ns = 0;
  uint64_t layout_ns = 0;
  uint64_t regions_ns = 0;
  uint64_t clear_ns = 0;
  uint64_t paint_ns = 0;
  uint64_t presented_frames = 0;
  uint64_t compared_ns = 0;
  uint64_t compressed_ns = 0;
  uint64_t write_ns = 0;
  uint64_t bytes = 0;
  uint64_t images = 0;
};

void set_metrics_enabled(bool enabled);
bool metrics_enabled();

void record_build(uint64_t build_ns, uint64_t layout_ns);
void record_frame(uint64_t regions_ns, uint64_t clear_ns, uint64_t paint_ns);
void record_present(uint64_t compared_ns, uint64_t compressed_ns, uint64_t write_ns,
                    uint64_t bytes, uint64_t images);
ActivityMetrics take_metrics();

}
