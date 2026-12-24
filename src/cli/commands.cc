#include "commands.h"

#include <algorithm>
#include <format>
#include <utility>

#include "antb1/common/narrow.h"

#include "results.h"

namespace antb1::cli::tui {
namespace {
char Fold(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

bool Matches(std::string_view label, std::string_view filter) {
  return std::ranges::contains_subrange(label, filter, {}, Fold, Fold);
}
}  // namespace

CommandMenu::CommandMenu(Mode mode, const Results& output, bool has_tables, Debug debug)
    : mode_(mode) {
  const auto add = [&](std::string_view name, std::string_view shortcut, Event event,
                       std::optional<Pane> target = {}) {
    commands_.push_back(
        {.name = name, .shortcut = shortcut, .event = std::move(event), .target = target});
  };
  add("Run SQL", "F5", {.key = Key::kF5});
  add("Explain logical plan", "F6", {.key = Key::kF6});
  add("Show physical plan", "F8", {.key = Key::kF8});
  add("Analyze (runs SQL)", "F7", {.key = Key::kF7});
  add("Add Parquet table", "F3", {.key = Key::kF3});
  add("Toggle schema browser", "F2", {.key = Key::kF2});
  add("SQL history", "F9", {.key = Key::kF9});
  add("Maximize or restore", "F4", {.key = Key::kF4});
  add("Show help", "F1", {.key = Key::kF1});
  add("Debug optimizations", "F10", {.key = Key::kF10});
  add("Next pane", "Tab", {.key = Key::kTab});
  add("Previous pane", "Shift+Tab", {.key = Key::kBackTab});
  add("Next output tab", "Ctrl+Right", {.key = Key::kRight, .control = true});
  add("Previous output tab", "Ctrl+Left", {.key = Key::kLeft, .control = true});
  add("Return to SQL", "Esc", {.key = Key::kEscape});
  if (help() || debug == Debug::kSteps) {
    add("Previous debug step", "[ / Ctrl+Z", {.key = Key::kText, .text = "["}, Pane::kOutput);
    add("Next debug step", "] / Ctrl+Y", {.key = Key::kText, .text = "]"}, Pane::kOutput);
    add("First debug step", "Home", {.key = Key::kHome}, Pane::kOutput);
    add("Finish optimization", "End", {.key = Key::kEnd}, Pane::kOutput);
    add("Toggle all passes", "A", {.key = Key::kText, .text = "a"}, Pane::kOutput);
    add("Show evidence", "E", {.key = Key::kText, .text = "e"}, Pane::kOutput);
    add("Restart debugger", "R", {.key = Key::kText, .text = "r"}, Pane::kOutput);
  }
  if (help() || debug != Debug::kNone) {
    add("Edit knobs", "K", {.key = Key::kText, .text = "k"}, Pane::kOutput);
  }
  if (help() || output.has_cells()) {
    add("Inspect cell", "Enter", {.key = Key::kEnter}, Pane::kOutput);
    add("First cell", "Ctrl+Home", {.key = Key::kHome, .control = true}, Pane::kOutput);
    add("Last cell", "Ctrl+End", {.key = Key::kEnd, .control = true}, Pane::kOutput);
  }
  if (help() || output.has_settings()) {
    add("Toggle settings", "D", {.key = Key::kText, .text = "d"}, Pane::kOutput);
  }
  if (help() || debug == Debug::kSteps || (!output.empty() && !output.showing_grid())) {
    add("Find / search output", "/", {.key = Key::kText, .text = "/"}, Pane::kOutput);
    add("Next match", "n", {.key = Key::kText, .text = "n"}, Pane::kOutput);
    add("Previous match", "N", {.key = Key::kText, .text = "N"}, Pane::kOutput);
  }
  if (help() || has_tables) {
    add("Insert identifier", "Enter", {.key = Key::kEnter}, Pane::kSchema);
    add("Expand table", "Right", {.key = Key::kRight}, Pane::kSchema);
    add("Collapse or go up", "Left", {.key = Key::kLeft}, Pane::kSchema);
  }
  add("Select all SQL", "Ctrl+A", {.key = Key::kControl, .text = "a"}, Pane::kSql);
  add("Undo", "Ctrl+Z", {.key = Key::kControl, .text = "z"}, Pane::kSql);
  add("Redo", "Ctrl+Y", {.key = Key::kControl, .text = "y"}, Pane::kSql);
  add("Indent", "Ctrl+T", {.key = Key::kControl, .text = "t"}, Pane::kSql);
  add("New line", "Enter", {.key = Key::kEnter}, Pane::kSql);
  if (help()) {
    add("Command palette", "Ctrl+P", {.key = Key::kControl, .text = "p"});
    add("Move or scroll", "Arrows", {.key = Key::kUnknown});
    add("Extend selection", "Shift+Arrows", {.key = Key::kUnknown});
    add("Scroll by page", "PgUp/PgDn", {.key = Key::kUnknown});
    add("Start or end", "Home/End", {.key = Key::kUnknown});
    add("Confirm or recall", "Enter", {.key = Key::kUnknown});
    add("Close dialog", "Esc", {.key = Key::kUnknown});
    add("Interrupt and exit", "Ctrl+C", {.key = Key::kUnknown});
  }
  add("Quit workspace", "Ctrl+Q", {.key = Key::kControl, .text = "q"});
  Filter();
}

void CommandMenu::Filter() {
  visible_.clear();
  top_ = 0;
  selected_ = 0;
  for (std::size_t i = 0; i < commands_.size(); ++i) {
    const auto& command = commands_[i];
    if (Matches(command.name, filter_.text()) || Matches(command.shortcut, filter_.text())) {
      visible_.push_back(i);
    }
  }
}

const Command* CommandMenu::selected() const {
  return help() || visible_.empty() ? nullptr : &commands_[visible_[selected_]];
}

void CommandMenu::Click(int row) {
  const int first = help() ? 2 : 3;
  if (row >= first && top_ + Narrow<std::size_t>(row - first) < visible_.size()) {
    selected_ = top_ + Narrow<std::size_t>(row - first);
  }
}

void CommandMenu::Scroll(Key direction) {
  ScrollList(direction, visible_.size(), page_, top_, selected_);
}

void CommandMenu::Handle(const Event& event) {
  const auto last = visible_.empty() ? 0 : visible_.size() - 1;
  switch (event.key) {
    case Key::kUp:
    case Key::kPageUp:
      selected_ -= std::min(selected_, event.key == Key::kUp ? 1 : page_);
      break;
    case Key::kDown:
    case Key::kPageDown:
      selected_ = std::min(last, selected_ + (event.key == Key::kDown ? 1 : page_));
      break;
    case Key::kHome:
      selected_ = 0;
      break;
    case Key::kEnd:
      selected_ = last;
      break;
    default:
      if (!help()) {
        const auto revision = filter_.revision();
        filter_.HandleInput(event);
        if (filter_.revision() != revision) {
          Filter();
        }
      }
  }
}

std::optional<Position> CommandMenu::Draw(Frame& frame, Size size) {
  const int first = help() ? 2 : 3;
  page_ = Narrow<std::size_t>(size.rows - first - 1);
  const auto count = std::min(page_, visible_.size());
  top_ = std::min({top_, selected_, visible_.size() - count});
  if (selected_ >= top_ + page_) {
    top_ = selected_ + 1 - page_;
  }
  frame.Put({.row = 0, .column = 1}, help() ? "Shortcuts" : "Command palette", Style::kAccent);
  if (visible_.empty()) {
    frame.Put({.row = first, .column = 2}, "No matching commands", Style::kMuted);
  } else {
    frame.Put({.row = 0, .column = size.columns - 9},
              std::format("{} / {}", selected_ + 1, visible_.size()), Style::kMuted);
  }
  for (std::size_t i = 0; i < count; ++i) {
    const auto& command = commands_[visible_[top_ + i]];
    const int row = first + Narrow<int>(i);
    const bool current = top_ + i == selected_;
    const int key = size.columns - 2 - Narrow<int>(command.shortcut.size());
    if (current) {
      frame.Put({.row = row, .column = 0}, ">", Style::kAccent);
    }
    frame.Put({.row = row, .column = 2}, Fit(command.name, key - 3).text,
              current ? Style::kFocus : Style::kPlain);
    frame.Put({.row = row, .column = key}, command.shortcut, Style::kAccent);
  }
  if (help()) {
    frame.Footer({{"PgUp", Key::kPageUp}, {"PgDn", Key::kPageDown}, {"Esc Back", Key::kEscape}});
    return {};
  }
  frame.Footer({{"Up", Key::kUp},
                {"Down", Key::kDown},
                {"Enter Run", Key::kEnter},
                {"Esc Back", Key::kEscape}});
  return filter_.DrawInput(frame, 1, size.columns, "Filter > ");
}
}  // namespace antb1::cli::tui
