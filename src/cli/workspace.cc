#include "workspace.h"

#include <algorithm>
#include <array>
#include <format>
#include <utility>

#include "antb1/common/narrow.h"

#include <unistd.h>

namespace antb1::cli::tui {
namespace {
constexpr int kSidebarWidth = 72;
constexpr int kMinRows = 10;
constexpr int kMinColumns = 36;

void Put(Frame& frame, int row, int column, std::string_view value, Style style = Style::kPlain) {
  frame.Put({.row = row, .column = column}, value, style);
}

void Help(Frame& frame, Size size) {
  constexpr std::array kLines{
      "SQL editor   /   Shortcuts",       "Arrows / Home / End    Navigate",
      "Shift+move   Select   Ctrl+A All", "Ctrl+Home / End    Buffer limits",
      "Enter  New line    Ctrl+T Indent", "Ctrl+Z Undo        Ctrl+Y Redo",
      "Tab / Shift+Tab    Cycle panes",   "F2 Sidebar         F4 Maximize",
      "Ctrl+Q Quit and discard edits",
  };
  for (int i = 0; i < std::min(size.rows - 1, Narrow<int>(kLines.size())); ++i) {
    Put(frame, i, 1, kLines[Narrow<std::size_t>(i)], i == 0 ? Style::kAccent : Style::kPlain);
  }
  Put(frame, size.rows - 1, 1, "Esc  Return     Ctrl+Q  Quit", Style::kFocus);
}

arrow::Status Run(int input, int output, bool color, std::string sql) {
  ARROW_ASSIGN_OR_RAISE(auto terminal, Terminal::Open(input, output));
  ARROW_RETURN_NOT_OK(RunWorkspace(*terminal, std::move(sql), color));
  return terminal->Close();
}
}  // namespace

CliHooks Console(int input, int output, std::string_view term, bool color) {
  CliHooks hooks;
  if (!term.empty() && term != "dumb" && isatty(input) != 0 && isatty(output) != 0) {
    hooks.workspace = [input, output, color](std::string sql) {
      return Run(input, output, color, std::move(sql));
    };
  }
  return hooks;
}

arrow::Status RunWorkspace(Terminal& terminal, std::string sql, bool color) {
  Workspace workspace(std::move(sql));
  for (;;) {
    auto screen = workspace.Draw(terminal.size(), color);
    ARROW_RETURN_NOT_OK(terminal.Draw(screen.frame, screen.cursor));
    ARROW_ASSIGN_OR_RAISE(auto event, terminal.Read());
    if (!workspace.Handle(event, terminal.size())) {
      return arrow::Status::OK();
    }
  }
}

Workspace::Workspace(std::string sql) : editor_(std::move(sql)) {}

bool Workspace::Sidebar(Size size) const { return sidebar_ && size.columns >= kSidebarWidth; }

void Workspace::Cycle(Size size, bool backwards) {
  if (focus_ == Pane::kSql) {
    focus_ = backwards && Sidebar(size) ? Pane::kSchema : Pane::kResults;
  } else if (focus_ == Pane::kResults) {
    focus_ = !backwards && Sidebar(size) ? Pane::kSchema : Pane::kSql;
  } else {
    focus_ = backwards ? Pane::kResults : Pane::kSql;
  }
}

bool Workspace::Handle(const Event& event, Size size) {
  if (event.key == Key::kEndOfInput || (event.key == Key::kControl && event.text == "q")) {
    return false;
  }
  if (event.key == Key::kResize && !Sidebar(size) && focus_ == Pane::kSchema) {
    focus_ = Pane::kSql;
  }
  if (event.key == Key::kF1) {
    help_ = !help_;
  } else if (help_) {
    if (event.key == Key::kEscape) {
      help_ = false;
    }
  } else if (event.key == Key::kEscape) {
    if (focus_ == Pane::kSql && !maximized_) {
      editor_.Handle(event);
    }
    maximized_ = false;
    focus_ = Pane::kSql;
  } else if (size.rows >= kMinRows && size.columns >= kMinColumns) {
    switch (event.key) {
      case Key::kF2:
        if (size.columns < kSidebarWidth) {
          break;
        }
        sidebar_ = !sidebar_;
        maximized_ = false;
        if (!sidebar_ && focus_ == Pane::kSchema) {
          focus_ = Pane::kSql;
        }
        break;
      case Key::kF4:
        maximized_ = !maximized_;
        break;
      case Key::kTab:
      case Key::kBackTab:
        Cycle(size, event.key == Key::kBackTab);
        break;
      default:
        if (focus_ == Pane::kSql) {
          editor_.Handle(event);
        }
        break;
    }
  }
  return true;
}

Screen Workspace::Draw(Size size, bool color) {
  Screen screen{.frame = Frame(size, color)};
  auto& frame = screen.frame;
  if (help_) {
    Help(frame, size);
    return screen;
  }
  if (size.columns < kMinColumns || size.rows < kMinRows) {
    Put(frame, 0, 0, "Resize to 36 x 10   Ctrl+Q quit", Style::kFocus);
    return screen;
  }
  Put(frame, 0, 1, "antb1", Style::kAccent);
  Put(frame, 0, 9, "SQL workspace  /  in memory", Style::kMuted);
  const bool schema = maximized_ ? focus_ == Pane::kSchema : Sidebar(size);
  const int left = schema && !maximized_ ? size.columns / 4 : 0;
  const auto heading = [&](Pane pane, int row, int column, std::string_view title) {
    const bool active = focus_ == pane;
    const int edge = pane == Pane::kSchema && left > 0 ? left - 1 : size.columns;
    Put(frame, row, column, std::string(Narrow<std::size_t>(edge - column), '-'), Style::kMuted);
    Put(frame, row, column, std::format("{} {} ", active ? ">" : " ", title),
        active ? Style::kFocus : Style::kAccent);
  };
  if (schema) {
    heading(Pane::kSchema, 1, 0, "Schema");
    Put(frame, 3, 1, "No tables", Style::kMuted);
    for (int row = 1; row < size.rows - 1 && left > 0; ++row) {
      Put(frame, row, left - 1, "|", Style::kMuted);
    }
  }
  const int split = maximized_ ? size.rows - 1 : size.rows * 2 / 3;
  if (!maximized_ || focus_ == Pane::kSql) {
    heading(Pane::kSql, 1, left, "SQL");
    const auto cursor = DrawEditor(frame, left, size.columns - left, split - 2);
    if (focus_ == Pane::kSql) {
      screen.cursor = cursor;
    }
  }
  if (!maximized_ || focus_ == Pane::kResults) {
    const int row = maximized_ ? 1 : split;
    heading(Pane::kResults, row, left, "Results");
    Put(frame, row + 1, left + 1, "Edit only. Use query to run SQL.", Style::kMuted);
  }
  Put(frame, size.rows - 1, 0,
      size.columns < kSidebarWidth ? " F1 Help  Tab Focus  Ctrl+Q Quit"
                                   : " F1 Help   F2 Schema   F4 Maximize   Tab Focus   Ctrl+Q Quit",
      Style::kFocus);
  return screen;
}
}  // namespace antb1::cli::tui
