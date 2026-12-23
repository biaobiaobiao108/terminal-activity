// Dashboard shared by the live view and --shot.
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
  // ranked() cache: indices into the current frame's processes, so a hit on a
  // different frame object can never hold pointers into a freed snapshot.
  uint64_t ranked_fingerprint = 0;
  bool ranked_valid = false;
  std::vector<size_t> ranked_rows;
  std::string filter;
  bool filtering = false;
};

bool can_sort(const Rates& r, Sort by);
const char* sort_name(Sort by);

// Processes worth showing, largest first by `by`; pointers refer into `r`.
std::vector<const ProcessRate*> ranked(const Rates& r, Sort by);

std::optional<axtui::Node> process_dialog(axtui::Ui& ui, const Rates& r, DashState& st, bool paused);

axtui::Node detail_view(axtui::Ui& ui, const Rates& r, DashState& st);

// The returned node refers to `r`, which must outlive its use.
axtui::Node dashboard(axtui::Ui& ui, const Rates& r, DashState& st, bool paused);

}
