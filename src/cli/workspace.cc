#include "workspace.h"

#include <algorithm>
#include <array>
#include <format>
#include <utility>

#include "antb1/common/narrow.h"

#include "cli_internal.h"
#include <unistd.h>

namespace antb1::cli::tui {
namespace {
constexpr int kSidebarWidth = 72;
constexpr int kMinRows = 10;
constexpr int kMinColumns = 36;
constexpr std::string_view kOpening = "Opening Parquet tables...";

bool Fits(Size size) { return size.rows >= kMinRows && size.columns >= kMinColumns; }

void Put(Frame& frame, int row, int column, std::string_view value, Style style = Style::kPlain) {
  frame.Put({.row = row, .column = column}, value, style);
}

void Help(Frame& frame, Size size) {
  constexpr std::array kLines{
      "SQL workspace   /   Shortcuts",     "F5 Run selection or buffer",
      "F9 History     Enter recalls",      "Tab / Shift+Tab    Cycle panes",
      "F2 Schema  F3 Add  F4 Maximize",    "Results: arrows, PgUp/Dn, Home/End",
      "Enter View cell    Esc Back",       "Schema: arrows, Enter inserts",
      "Shift selects   Ctrl+A Select all", "Ctrl+Z Undo    Ctrl+Y Redo",
      "Enter New line   Ctrl+T Indent",    "Ctrl+C Interrupt and exit",
      "Ctrl+Home/End First/last cell",     "D  Toggle reported settings",
  };
  for (int i = 0; i < std::min(size.rows - 1, Narrow<int>(kLines.size())); ++i) {
    Put(frame, i, 1, kLines[Narrow<std::size_t>(i)], i == 0 ? Style::kAccent : Style::kPlain);
  }
  Put(frame, size.rows - 1, 1, "Esc  Return     Ctrl+Q  Quit", Style::kFocus);
}

arrow::Status Busy(const Terminal& terminal, bool color, std::string_view message) {
  Frame frame(terminal.size(), color);
  frame.Put({.row = 1, .column = 1}, message, Style::kAccent);
  frame.Put({.row = 3, .column = 1}, "Ctrl+C interrupts and exits", Style::kMuted);
  return terminal.Draw(frame);
}

arrow::Status Run(int input, int output, bool color, const WorkspaceFactory& start) {
  ARROW_ASSIGN_OR_RAISE(auto terminal, Terminal::Open(input, output));
  ARROW_RETURN_NOT_OK(Busy(*terminal, color, kOpening));
  {
    ARROW_ASSIGN_OR_RAISE(auto workspace, start());
    ARROW_RETURN_NOT_OK(RunWorkspace(*terminal, *workspace, color));
  }
  return terminal->Close();
}
}  // namespace

CliHooks Console(int input, int output, std::string_view term, bool color) {
  CliHooks hooks;
  if (!term.empty() && term != "dumb" && isatty(input) != 0 && isatty(output) != 0) {
    hooks.workspace = [input, output, color](const WorkspaceFactory& start) {
      return Run(input, output, color, start);
    };
  }
  return hooks;
}

arrow::Status RunWorkspace(Terminal& terminal, Workspace& workspace, bool color) {
  for (;;) {
    auto screen = workspace.Draw(terminal.size(), color);
    ARROW_RETURN_NOT_OK(terminal.Draw(screen.frame, screen.cursor));
    ARROW_ASSIGN_OR_RAISE(auto event, terminal.Read());
    if (auto message = workspace.BusyMessage(event.key, terminal.size()); !message.empty()) {
      ARROW_RETURN_NOT_OK(Busy(terminal, color, message));
    }
    if (!workspace.Handle(event, terminal.size())) {
      return arrow::Status::OK();
    }
  }
}

Workspace::Workspace(std::string sql) : Workspace(std::move(sql), nullptr, MonotonicSeconds) {}

Workspace::Workspace(std::string sql, std::unique_ptr<engine::Session> session,
                     std::function<double()> seconds)
    : session_(std::move(session)), seconds_(std::move(seconds)), editor_(std::move(sql)) {}

Workspace::~Workspace() = default;

std::string_view Workspace::BusyMessage(Key key, Size size) const {
  if (!Fits(size) || help_ || cell_ || history_.active()) {
    return {};
  }
  if (registration_ && key == Key::kEnter) {
    return kOpening;
  }
  if (!registration_ && key == Key::kF5) {
    return "Running SQL...";
  }
  return {};
}

arrow::Status Workspace::EnsureSession() {
  if (!session_) {
    ARROW_ASSIGN_OR_RAISE(session_, engine::Session::Make());
  }
  return arrow::Status::OK();
}

void Workspace::Submit() {
  const bool selection = !editor_.selected().empty();
  const auto sql = selection ? editor_.selected() : editor_.text();
  results_ = Results(sql, selection);
  history_.Record(sql);
  auto status = EnsureSession();
  if (status.ok()) {
    status = results_.Execute(*session_, seconds_);
  }
  if (!status.ok()) {
    results_.Fail(status, editor_.text(), selection ? editor_.selection().start() : 0,
                  session_ ? &session_->knob_report() : nullptr);
  }
  if (focus_ != Pane::kResults) {
    focus_ = Pane::kSql;
    maximized_ = false;
  }
}

arrow::Status Workspace::Register(const std::string& spec) {
  ARROW_RETURN_NOT_OK(EnsureSession());
  ARROW_ASSIGN_OR_RAISE(auto name, RegisterTable(*session_, spec));
  browser_.Add(name, DescribeTable(*session_, name));
  results_.MarkStale();
  return arrow::Status::OK();
}

void Workspace::EditRegistration(Editor& input, const Event& event, Size size) {
  if (event.key == Key::kEscape) {
    registration_.reset();
    return;
  }
  if (!Fits(size) || event.key == Key::kResize) {
    return;
  }
  if (event.key == Key::kEnter) {
    const auto status = Register(std::string(input.text()));
    if (!status.ok()) {
      error_ = status.message();
      return;
    }
    registration_.reset();
    sidebar_ = true;
    focus_ = Pane::kSchema;
    maximized_ = !Sidebar(size);
    return;
  }
  if (event.text.find_first_of("\r\n\0", 0, 3) != std::string::npos) {
    error_ = "Use one line without NUL bytes";
    return;
  }
  error_.clear();
  input.Handle(event);
}

Position Workspace::DrawRegistration(const Editor& input, Frame& frame, Size size) const {
  Put(frame, 1, 1, " Add Parquet table ", Style::kFocus);
  Put(frame, 3, 1, "NAME=PATH[,PATH|GLOB...]", Style::kMuted);
  const auto text = input.text();
  const int column = input.Column();
  const auto hidden = Clip(text, std::max(0, column - size.columns + 7));
  const auto visible = text.substr(hidden.bytes);
  Put(frame, 4, 0, "> ", Style::kAccent);
  Put(frame, 4, 2, visible);
  const auto range = input.selection();
  const auto first = std::max(range.start(), hidden.bytes);
  if (first < range.end()) {
    const int x = 2 + Clip(text.substr(hidden.bytes, first - hidden.bytes), size.columns).columns;
    Put(frame, 4, x, text.substr(first, range.end() - first), Style::kFocus);
  }
  if (error_.empty()) {
    Put(frame, 6, 1, "Example: sales=./sales*.parquet", Style::kMuted);
  } else {
    std::string_view rest = error_;
    for (int row = 6; row < size.rows - 1 && !rest.empty(); ++row) {
      const auto part = Clip(rest, size.columns - 2);
      Put(frame, row, 1, part.text, Style::kLiteral);
      rest.remove_prefix(part.bytes);
    }
  }
  Put(frame, size.rows - 1, 0, " Enter Add   Esc Cancel   ^Q Quit", Style::kFocus);
  return {.row = 4, .column = 2 + (column - hidden.columns)};
}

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
  if (event.key == Key::kResize && !maximized_ && !Sidebar(size) && focus_ == Pane::kSchema) {
    focus_ = Pane::kSql;
  }
  const auto revision = editor_.revision();
  if (cell_) {
    if (event.key == Key::kEscape) {
      cell_.reset();
    } else if (Fits(size)) {
      cell_->Handle(event.key);
    }
  } else if (history_.active()) {
    if (Fits(size) || event.key == Key::kEscape) {
      if (auto sql = history_.Handle(event.key)) {
        editor_.Load(std::move(*sql));
        focus_ = Pane::kSql;
        maximized_ = false;
      }
    }
  } else if (registration_) {
    EditRegistration(*registration_, event, size);
  } else if (event.key == Key::kF1) {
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
  } else if (Fits(size)) {
    switch (event.key) {
      case Key::kF2:
        if (size.columns < kSidebarWidth) {
          maximized_ = focus_ != Pane::kSchema;
          focus_ = maximized_ ? Pane::kSchema : Pane::kSql;
          break;
        }
        sidebar_ = maximized_ ? focus_ != Pane::kSchema : !sidebar_;
        maximized_ = false;
        if (!sidebar_ && focus_ == Pane::kSchema) {
          focus_ = Pane::kSql;
        }
        break;
      case Key::kF3:
        registration_.emplace("");
        error_.clear();
        break;
      case Key::kF4:
        maximized_ = !maximized_;
        if (!maximized_ && focus_ == Pane::kSchema && !Sidebar(size)) {
          focus_ = Pane::kSql;
        }
        break;
      case Key::kF5:
        Submit();
        break;
      case Key::kF9:
        history_.Open();
        break;
      case Key::kTab:
      case Key::kBackTab:
        Cycle(size, event.key == Key::kBackTab);
        break;
      default:
        if (focus_ == Pane::kSql) {
          editor_.Handle(event);
        } else if (focus_ == Pane::kResults) {
          cell_ = results_.Handle(event);
        } else {
          if (auto name = browser_.Handle(event.key)) {
            editor_.Handle({.key = Key::kText, .text = std::move(*name)});
            focus_ = Pane::kSql;
            maximized_ = false;
          }
        }
        break;
    }
  }
  if (editor_.revision() != revision) {
    results_.MarkStale();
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
  if (!Fits(size)) {
    Put(frame, 0, 0, "Resize to 36 x 10   Ctrl+Q quit", Style::kFocus);
    return screen;
  }
  if (cell_) {
    cell_->Draw(frame, size);
    return screen;
  }
  if (history_.active()) {
    history_.Draw(frame, size);
    return screen;
  }
  if (registration_) {
    screen.cursor = DrawRegistration(*registration_, frame, size);
    return screen;
  }
  Put(frame, 0, 1, "antb1", Style::kAccent);
  const auto selected = focus_ == Pane::kResults ? results_.SelectionLabel() : std::string{};
  Put(frame, 0, 9, selected.empty() ? "SQL workspace  /  in memory" : selected, Style::kMuted);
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
    browser_.Draw(frame, {.rows = size.rows - 3, .columns = left > 0 ? left - 1 : size.columns},
                  focus_ == Pane::kSchema);
    for (int row = 1; row < size.rows - 1 && left > 0; ++row) {
      Put(frame, row, left - 1, "|", Style::kMuted);
    }
  }
  // Leave room for a header, two rows and summary after the first run.
  const int split = maximized_
                        ? size.rows - 1
                        : std::min(size.rows * 2 / 3, size.rows - (results_.empty() ? 4 : 6));
  if (!maximized_ || focus_ == Pane::kSql) {
    heading(Pane::kSql, 1, left, "SQL");
    const auto cursor = DrawEditor(frame, left, size.columns - left, split - 2);
    if (focus_ == Pane::kSql) {
      screen.cursor = cursor;
    }
  }
  if (!maximized_ || focus_ == Pane::kResults) {
    const int row = maximized_ ? 1 : split;
    const int width = size.columns - left - 1;
    heading(Pane::kResults, row, left, results_.Title(width));
    results_.Draw(frame, {.row = row + 1, .column = left + 1},
                  {.rows = size.rows - row - 2, .columns = width}, focus_ == Pane::kResults);
  }
  if (!selected.empty()) {
    Put(frame, size.rows - 1, 0,
        size.columns < kSidebarWidth
            ? " Enter View  F4 Max  Esc SQL ^Q Quit"
            : " Enter View cell  Arrows Move  PgUp/PgDn Page  F4 Max  Esc SQL  ^Q Quit",
        Style::kFocus);
  } else {
    Put(frame, size.rows - 1, 0,
        size.columns < kSidebarWidth
            ? " F1 Help  F5 Run  F9 History ^Q Quit"
            : " F1 Help  F2 Schema  F3 Add  F4 Max  F5 Run  F9 History  Tab Focus ^Q Quit",
        Style::kFocus);
  }
  return screen;
}
}  // namespace antb1::cli::tui
