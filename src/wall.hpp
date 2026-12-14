// An animated wall of chips driven by system activity. Machine identity and boot time seed its
// stable layout; live readings control lighting, colours, motion and labels.
#pragma once
#include <cstdint>
#include <string>
#include <memory>
#include <vector>

#include "axtui/ui.hpp"
#include "model.hpp"

namespace terminal_activity {

struct WallLayout;

struct WallState {
  std::shared_ptr<WallLayout> layout;
  int focus = 0;  // all, CPU, memory, network
  bool legend = true;
  bool seeded = false;
  bool settled = false;   // the first reading is shown at once; later ones ease in
  uint64_t seed = 0;
  double clock = 0;       // seconds of motion; stops while paused
  double phase = 0;       // where the shape is; runs faster when the CPU has more cycles to spend
  double last_at = -1;    // the reading the labels were made from

  // Eased towards the latest reading, each from 0 to 1
  double cpu = 0, cycles = 0, detail = 0, churn = 0, load = 0;
  std::vector<double> cores;
  double weights[6] = {};  // coral, cyan, cream, maroon, salmon, dim
  std::vector<std::string> labels;
  std::vector<int> label_cols;  // display columns for each label
};

// A stable seed for this machine and boot.
uint64_t machine_seed(const Rates& r);

// The labels the chips show, made from one reading.
std::vector<std::string> wall_labels(const Rates& r);

// Initial state for a screenshot with one fixed reading.
WallState wall_at(const Rates& r, double seconds);

// Draws and advances one frame unless paused.
axtui::Node wall(axtui::Ui& ui, const Rates& r, WallState& st, bool paused);

// Starts again from a new seed, drawn from what is running now.
void reroll(WallState& st, const Rates& r);

}
