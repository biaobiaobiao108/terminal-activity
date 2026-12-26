// The controls this application uses: a text input, panels, lists, tables and a line chart.
// Each returns a Node, so they can be combined with
// anything else. The ones that take a Ui react to input, and the rest only draw.
#pragma once
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "axtui/ui.hpp"

namespace axtui {

struct InputOptions {
  std::string placeholder;
  std::function<void(const std::string&)> on_submit;  // Enter. Clear the value here if it shouldn't stay
};
// One line of text. ↑ and ↓ go through what was submitted before.
Node input(Ui& ui, const std::string& id, std::string& value, InputOptions options = {});

Node panel(const Look& look, const std::string& title, Node child);
// Puts `child` in the middle, over everything else: layers({page, modal(ui, box)}).
Node modal(const Look& look, Node child);
// What the keys do, such as {{"q", "quit"}}.
Node key_hints(const Look& look, const std::vector<std::pair<std::string, std::string>>& keys);

struct ListOptions {
  float row_height = 0;                  // all rows are this tall; 0 is one line
  std::function<void(size_t)> on_open;   // Enter, or a click on the selected row
  bool vim = false;
  bool defer_enter = false;  // a pending confirmation owns Enter
};
// Only calls `row` for rows that can show, so it's as quick with a million rows as with ten.
// It fills the height it gets, so it needs a set height (the window has one).
Node list(Ui& ui, const std::string& id, size_t count, size_t& selected,
          const std::function<Node(size_t index, bool selected)>& row, ListOptions options = {});

struct Column {
  std::string title;
  float width = 0;  // in characters. 0 shares what's left
  bool right = false;
};
struct Cell {
  std::string text;
  std::optional<Color> color;
  bool bold = false;
  Cell(std::string t, std::optional<Color> c = {}, bool b = false) : text(std::move(t)), color(c), bold(b) {}
  Cell(const char* t) : text(t) {}
};
struct TableOptions {
  int sorted = -1;  // this column has an arrow
  bool descending = false;
  std::function<void(size_t column)> on_sort;  // a click on a title
  std::function<void(size_t row)> on_open;
  bool vim = false;
  bool defer_enter = false;
};
Node table(Ui& ui, const std::string& id, const std::vector<Column>& columns, size_t count, size_t& selected,
           const std::function<Cell(size_t row, size_t column)>& cell, TableOptions options = {});

// Values that aren't finite leave a gap.

struct ChartOptions {
  std::optional<Color> color;      // blue if not set
  std::optional<float> min, max;   // from the values if not set
  float height = -1;               // below 0 fills
};
Node line_chart(const Look& look, std::vector<float> values, ChartOptions options = {});

}
