#include "axtui/widgets.hpp"

#include <algorithm>
#include <cmath>

#include "axtui/editor.hpp"
#include "axtui/text.hpp"

namespace axtui {

namespace {
bool plain_key(const Event& e, Key k) { return e.type == Event::Type::Key && e.key == k && !e.ctrl && !e.alt; }

// The lowest and highest values, with some room between them.
std::pair<float, float> range(const std::vector<float>& values, const ChartOptions& o, bool from_zero) {
  float lo = INFINITY, hi = -INFINITY;
  for (float v : values)
    if (std::isfinite(v)) lo = std::min(lo, v), hi = std::max(hi, v);
  if (lo > hi) lo = 0, hi = 1;
  if (from_zero) lo = std::min(lo, 0.f), hi = std::max(hi, 0.f);
  lo = o.min.value_or(lo);
  hi = o.max.value_or(hi);
  if (!(hi - lo > 1e-9f)) hi = lo + std::max(1.f, std::fabs(lo) * 0.1f);
  return {lo, hi};
}
}

Node input(Ui& ui, const std::string& name, std::string& value, InputOptions o) {
  const Theme t = ui.theme;
  const std::string id = "input:" + name;
  Editor& ed = ui.state<Editor>(id);
  if (ed.text() != value) ed.set(value);
  const bool focused = ui.focused(id);
  Node field = custom(-1, ui.lh, [&ui, t, focused, value, cursor = ed.cursor(), hint = o.placeholder](Paint& p, Rect r) {
    const float adv = p.font.advance();
    const float before = text_cols(std::string_view(value).substr(0, std::min(cursor, value.size()))) * adv;
    const float caret_w = std::max(2.f, std::round(adv * 0.16f));
    const float shift = std::max(0.f, before + caret_w - r.w);  // keeps the cursor in view
    p.canvas.push_clip(r);
    if (value.empty()) p.font.draw(p.canvas, hint, r.x + adv * 0.5f, r.y, t.faint);
    p.font.draw(p.canvas, value, r.x - shift, r.y, t.fg);
    if (focused) {
      ui.caret_x = r.x + before - shift;
      ui.caret_y = r.y + r.h / 2;
      p.canvas.rect({ui.caret_x, r.y + r.h * 0.16f, caret_w, r.h * 0.68f}, t.blue, caret_w / 2);
    }
    p.canvas.pop_clip();
  });
  Node box = col({std::move(field)})
                 .pad(ui.ch, std::round(ui.lh * 0.25f))
                 .fill(t.fg.alpha(0.05f), ui.ch * 0.8f)
                 .on_key(id, [&ed, &value, submit = std::move(o.on_submit)](const Event& e) {
                   if (e.type == Event::Type::Key && e.key == Key::Enter) {
                     if (!submit) return false;
                     const std::string s = value;
                     ed.remember(s);
                     submit(s);
                     return true;
                   }
                   if (!ed.handle(e)) return false;
                   if (ed.text().find('\n') != std::string::npos) {  // pasted lines become one
                     const size_t from_end = ed.text().size() - ed.cursor();
                     std::string s = ed.text();
                     std::replace(s.begin(), s.end(), '\n', ' ');
                     ed.set(std::move(s), from_end);
                   }
                   value = ed.text();
                   return true;
                 });
  box.border_ = focused ? t.blue.alpha(0.8f) : t.fg.alpha(0.14f);
  return box;
}

Node panel(const Look& l, const std::string& title, Node child) {
  std::vector<Node> in;
  if (!title.empty()) {
    in.push_back(text(title, l.theme.muted).clip());
    in.push_back(space(std::round(l.lh * 0.4f)));
  }
  if (child.grow_ <= 0) child.grow_ = 1;
  in.push_back(std::move(child));
  return col(std::move(in)).pad(l.ch * 1.5f, std::round(l.lh * 0.6f)).fill(l.theme.panel, l.ch);
}


Node modal(const Look& l, Node child) {
  Node box = col({std::move(child)}).hug().pad(l.ch * 2.5f, l.lh).fill(mix(l.theme.bg, l.theme.fg, 0.08f), l.ch * 1.2f);
  box.border_ = l.theme.line;
  return col({spacer(), std::move(box), spacer()}).align(Align::Center).fill(l.theme.bg.alpha(0.75f)).block();
}

Node key_hints(const Look& l, const std::vector<std::pair<std::string, std::string>>& keys) {
  std::vector<Span> out;
  for (const auto& [key, what] : keys) {
    if (!out.empty()) out.push_back({"   ", l.theme.faint, false});
    out.push_back({key, l.theme.muted, true});
    out.push_back({" " + what, l.theme.faint, false});
  }
  return rich(std::move(out));
}

Node list(Ui& ui, const std::string& name, size_t count, size_t& selected,
          const std::function<Node(size_t, bool)>& make, ListOptions o) {
  const std::string id = "list:" + name;
  Scroll& s = ui.scroll(id);
  const double h = std::max(1.f, std::round(o.row_height > 0 ? o.row_height : ui.lh));
  if (count) selected = std::min(selected, count - 1);
  s.fit(s.view, count * h);
  const Theme& t = ui.theme;
  // It can't be taller than the window, so this is always enough rows.
  const size_t first = std::min(count, static_cast<size_t>(s.y / h));
  const size_t last = std::min(count, first + static_cast<size_t>(ui.height / h) + 2);
  std::vector<Node> rows;
  rows.reserve(last - first);
  for (size_t i = first; i < last; ++i) {
    const bool on = i == selected;
    Node container;
    container.children.push_back(make(i, on));
    Node r = std::move(container)
                 .pad(ui.ch, 0)
                 .height(static_cast<float>(h))
                 .hover(t.strong.alpha(0.05f), ui.ch * 0.5f)
                 .on_click([&selected, i, open = o.on_open] {
                   if (selected == i && open) open(i);
                   else selected = i;
                 });
    rows.push_back(std::move(r).fill(on ? (ui.focused(id) ? mix(t.bg, t.blue, 0.30f) : mix(t.bg, t.fg, 0.10f)) : t.bg.alpha(0),
                                     ui.ch * 0.5f));
  }
  Node n = scroll(s, col(std::move(rows))).bar(t.faint);
  n.content_ = count * h;
  n.content_y = first * h;
  struct Prefix { uint64_t sequence = 0; double until = -1; };
  auto* prefix = o.vim ? &ui.state<Prefix>("prefix:" + id) : nullptr;
  return std::move(n).grow().on_key(id, [&ui, &s, &selected, count, h, prefix, defer = o.defer_enter,
                                        open = std::move(o.on_open)](const Event& e) {
    if (!count) return false;
    const size_t page = std::max<size_t>(1, static_cast<size_t>(s.view / h));
    const size_t half = std::max<size_t>(1, page / 2);
    if (prefix && e.exact('g')) {
      if (prefix->sequence + 1 != ui.input_sequence() || ui.now > prefix->until) {
        *prefix = {ui.input_sequence(), ui.now + 1};
        return true;
      }
      *prefix = {};
      selected = 0;
    } else if (prefix && e.exact('G')) selected = count - 1;
    else if (prefix && e.is_ctrl('u')) selected -= std::min(selected, half);
    else if (prefix && e.is_ctrl('d')) selected = std::min(count - 1, selected + half);
    else if (plain_key(e, Key::Up) || (prefix && e.exact('k'))) selected -= selected > 0;
    else if (plain_key(e, Key::Down) || (prefix && e.exact('j'))) selected = std::min(count - 1, selected + 1);
    else if (plain_key(e, Key::PageUp)) selected -= std::min(selected, page);
    else if (plain_key(e, Key::PageDown)) selected = std::min(count - 1, selected + page);
    else if (plain_key(e, Key::Home)) selected = 0;
    else if (plain_key(e, Key::End)) selected = count - 1;
    else if (open && ((!defer && plain_key(e, Key::Enter)) || (prefix && e.exact('l')))) return open(selected), true;
    else return false;
    s.show(selected * h, (selected + 1) * h);
    return true;
  });
}

Node table(Ui& ui, const std::string& id, const std::vector<Column>& columns, size_t count, size_t& selected,
           const std::function<Cell(size_t, size_t)>& cell, TableOptions o) {
  const Theme& t = ui.theme;
  auto place = [&](Node n, const Column& c) {
    if (c.right) n.align_ = Align::End;
    n.one_line = true;
    if (c.width > 0) n.width_ = c.width * ui.ch;
    else n.grow_ = 1;
    return n;
  };
  std::vector<Node> head;
  head.reserve(columns.size());
  for (size_t i = 0; i < columns.size(); ++i) {
    const bool sorted = static_cast<int>(i) == o.sorted;
    const std::string arrow = !sorted ? "" : o.descending ? " ↓" : " ↑";
    Node n = place(text(columns[i].title + arrow, sorted ? t.fg : t.faint), columns[i]);
    if (o.on_sort) n = std::move(std::move(n).hover(t.strong.alpha(0.06f), ui.ch * 0.4f)).on_click([f = o.on_sort, i] { f(i); });
    head.push_back(std::move(n));
  }
  const float gap = ui.ch * 2;
  Node body = list(ui, id, count, selected, [&](size_t r, bool on) {
    std::vector<Node> cells;
    cells.reserve(columns.size());
    for (size_t i = 0; i < columns.size(); ++i) {
      Cell c = cell(r, i);
      cells.push_back(place(text(std::move(c.text), c.color.value_or(on ? t.strong : t.fg), c.bold), columns[i]));
    }
    return row(std::move(cells)).gap(gap);
  }, {0, std::move(o.on_open), o.vim, o.defer_enter});
  Node table_column;
  table_column.children.reserve(3);
  table_column.children.push_back(row(std::move(head)).gap(gap).pad(ui.ch, 0));
  table_column.children.push_back(space(std::round(ui.lh * 0.2f)));
  table_column.children.push_back(std::move(body));
  return std::move(table_column).grow();
}

Node line_chart(const Look& l, std::vector<float> values, ChartOptions o) {
  const Color color = o.color.value_or(l.theme.blue);
  return custom(-1, o.height, [color, o, values = std::move(values)](Paint& p, Rect r) {
    if (values.empty() || r.w < 2 || r.h < 2) return;
    const auto [lo, hi] = range(values, o, false);
    const float thick = std::max(1.5f, p.font.advance() * 0.14f), top = r.y + thick, tall = r.h - thick * 2;
    // With more values than pixels, draw the lowest and highest in each one, so peaks still show.
    const size_t n = values.size(), step = std::max<size_t>(1, n / static_cast<size_t>(r.w));
    std::vector<std::pair<float, float>> run;
    auto flush = [&] {
      p.canvas.area(run, r.bottom(), color.alpha(0.30f), color.alpha(0));
      for (size_t i = 1; i < run.size(); ++i) p.canvas.line(run[i - 1].first, run[i - 1].second, run[i].first, run[i].second, thick, color);
      if (run.size() == 1) p.canvas.line(run[0].first, run[0].second, run[0].first, run[0].second, thick, color);
      run.clear();
    };
    p.canvas.push_clip(r);
    auto add = [&](size_t i) {
      const float x = r.x + thick + (n > 1 ? (r.w - thick * 2) * static_cast<float>(i) / static_cast<float>(n - 1) : 0);
      run.emplace_back(x, top + tall * (1 - std::clamp((values[i] - lo) / (hi - lo), 0.f, 1.f)));
    };
    for (size_t i = 0; i < n; i += step) {
      size_t low = i, high = i;
      bool gap = false;
      for (size_t k = i; k < std::min(n, i + step); ++k) {
        gap = gap || !std::isfinite(values[k]);
        if (values[k] < values[low]) low = k;
        if (values[k] > values[high]) high = k;
      }
      if (gap) {
        flush();
        continue;
      }
      add(std::min(low, high));
      if (low != high) add(std::max(low, high));
    }
    const bool ends = !run.empty() && std::isfinite(values.back());
    const std::pair<float, float> end = ends ? run.back() : std::pair<float, float>{};
    flush();
    if (ends) p.canvas.line(end.first, end.second, end.first, end.second, thick * 1.4f, color);
    p.canvas.pop_clip();
  });
}


}
