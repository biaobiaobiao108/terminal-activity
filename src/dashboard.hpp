// The dashboard: chips for the CPU cores and memory, plots for the network and cycles, and
// a table of processes. Used by the live view and by --shot, so they always look the same.
#pragma once
#include <cstddef>
#include <optional>
#include <vector>

#include "axtui/ui.hpp"
#include "model.hpp"

namespace terminal_activity {

enum class Sort { Cpu, Cycles, Memory, Disk, Network, Count };

enum class Detail { None, Cpu, Memory, Network, Cycles, Process, Events };

struct TerminationDialog {
  ProcessId target;
  std::string name;
  std::string result;
};

struct DashState {
  Sort sort = Sort::Cpu;
  size_t selected = 0;     // the process row
  size_t connection = 0;   // the connection row
  Detail detail = Detail::None;
  size_t core = 0, event = 0;
  ProcessId selected_process, detail_process;
  std::optional<TerminationDialog> termination;
  size_t last_selected = 0;
  std::vector<ProcessId> last_processes;
  std::string filter;
  bool filtering = false;
};

bool can_sort(const Rates& r, Sort by);
const char* sort_name(Sort by);

// The processes worth a row, biggest first by `by`. The pointers are into `r`.
std::vector<const ProcessRate*> ranked(const Rates& r, Sort by);

std::optional<axtui::Node> process_dialog(axtui::Ui& ui, const Rates& r, DashState& st, bool paused);

axtui::Node detail_view(axtui::Ui& ui, const Rates& r, DashState& st);

// Keeps `r` alive while the node is used.
axtui::Node dashboard(axtui::Ui& ui, const Rates& r, DashState& st, bool paused);

}  // namespace terminal_activity
