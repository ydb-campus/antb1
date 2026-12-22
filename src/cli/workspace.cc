#include "workspace.h"

#include <algorithm>
#include <array>
#include <format>
#include <tuple>
#include <utility>

#include "antb1/common/narrow.h"

#include "cli_internal.h"
#include "debugger.h"
#include <unistd.h>

namespace antb1::cli::tui {
namespace {
constexpr int kSidebarWidth = 72;
constexpr int kMinRows = 10;
constexpr int kMinColumns = 36;
constexpr std::string_view kOpening = "Opening Parquet tables...";

struct TabSpec {
  Tab tab;
  Key key;
  std::string_view shortcut;
  std::string_view name;
  std::string_view hint;
  std::string_view busy;
};

constexpr std::array kTabs{
    TabSpec{.tab = Tab::kResults,
            .key = Key::kF5,
            .shortcut = "F5",
            .name = "Results",
            .hint = "F5 Run SQL or selection",
            .busy = "Running SQL..."},
    TabSpec{.tab = Tab::kExplain,
            .key = Key::kF6,
            .shortcut = "F6",
            .name = "Explain",
            .hint = "F6 Show logical plan",
            .busy = "Planning SQL..."},
    TabSpec{.tab = Tab::kPhysical,
            .key = Key::kF8,
            .shortcut = "F8",
            .name = "Physical",
            .hint = "F8 Show physical plan",
            .busy = "Building physical plan..."},
    TabSpec{.tab = Tab::kAnalyze,
            .key = Key::kF7,
            .shortcut = "F7",
            .name = "Analyze",
            .hint = "F7 Run SQL and show profile",
            .busy = "Running SQL with profiling..."},
    TabSpec{.tab = Tab::kDebug,
            .key = Key::kF10,
            .shortcut = "F10",
            .name = "Debug",
            .hint = "F10 Debug optimizations",
            .busy = "Debugging optimizations..."},
};

std::optional<std::size_t> Submission(Key key) {
  for (std::size_t i = 0; i < kTabs.size(); ++i) {
    if (kTabs[i].key == key) {
      return i;
    }
  }
  return {};
}

bool Fits(Size size) { return size.rows >= kMinRows && size.columns >= kMinColumns; }

void Put(Frame& frame, int row, int column, std::string_view value, Style style = Style::kPlain) {
  frame.Put({.row = row, .column = column}, value, style);
}

bool PaletteKey(const Event& event) { return event.key == Key::kControl && event.text == "p"; }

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
  if (workspace.mouse_enabled()) {
    ARROW_RETURN_NOT_OK(terminal.EnableMouse());
  }
  const auto step = [&] -> arrow::Result<bool> {
    auto screen = workspace.Draw(terminal.size(), color);
    ARROW_RETURN_NOT_OK(terminal.Draw(screen.frame, screen.cursor));
    ARROW_ASSIGN_OR_RAISE(auto event, terminal.Read());
    if (auto message = workspace.BusyMessage(event, terminal.size()); !message.empty()) {
      ARROW_RETURN_NOT_OK(Busy(terminal, color, message));
    }
    return workspace.Handle(event, terminal.size());
  };
  arrow::Status status;
  const auto turn = [&] {
    auto more = step();
    if (!more.ok()) {
      status = more.status();
      return false;
    }
    return *more;
  };
  while (turn() && workspace.RunPending(turn)) {
  }
  return status;
}

Workspace::Workspace(std::string sql) : Workspace(std::move(sql), nullptr, MonotonicSeconds) {}

Workspace::Workspace(std::string sql, std::unique_ptr<engine::Session> session,
                     std::function<double()> seconds, InitialView view)
    : session_(std::move(session)),
      seconds_(std::move(seconds)),
      addresses_(view.addresses),
      mouse_(view.mouse),
      editor_(std::move(sql)) {
  active_ = Narrow<std::size_t>(std::ranges::find(kTabs, view.tab, &TabSpec::tab) - kTabs.begin());
  if (view.schema) {
    focus_ = Pane::kSchema;
    registration_.emplace("");
  }
}

Workspace::~Workspace() = default;

bool Workspace::ShowingDebugger() const {
  return kTabs[active_].tab == Tab::kDebug && debugger_ && !debugger_->empty() && output().empty();
}

bool Workspace::OutputEmpty() const { return !ShowingDebugger() && output().empty(); }

std::string_view Workspace::BusyMessage(Key key, Size size) const {
  return BusyMessage(Event{.key = key}, size);
}

std::string_view Workspace::BusyMessage(const Event& event, Size size) const {
  if (!Fits(size) || cell_ || history_.active() || output().searching()) {
    return {};
  }
  const Event* action = &event;
  if (event.key == Key::kMouse) {
    action = ButtonEvent(event, size);
    if (action == nullptr) {
      return {};
    }
  }
  if (debugger_ && debugger_->editing()) {
    return debugger_->restarting() && action->key == Key::kEnter ? kTabs.back().busy
                                                                : std::string_view{};
  }
  bool debug_focus = focus_ == Pane::kOutput;
  if (menu_) {
    const auto* command = menu_->selected();
    if (action->key != Key::kEnter || command == nullptr) {
      return {};
    }
    action = &command->event;
    debug_focus = command->target.value_or(focus_) == Pane::kOutput;
  }
  if (registration_) {
    return action->key == Key::kEnter ? kOpening : std::string_view{};
  }
  if (const auto index = Submission(action->key)) {
    return kTabs[*index].busy;
  }
  if (debug_focus && ShowingDebugger() && debugger_->advancing(*action)) {
    return kTabs.back().busy;
  }
  return {};
}

arrow::Status Workspace::EnsureSession() {
  if (!session_) {
    ARROW_ASSIGN_OR_RAISE(session_, engine::Session::Make());
  }
  return arrow::Status::OK();
}

void Workspace::OpenKnobs() {
  if (const auto status = EnsureSession(); !status.ok()) {
    output().Fail(status, editor_.text(), 0, nullptr);
    return;
  }
  if (!debugger_) {
    debugger_ = std::make_unique<Debugger>();
  }
  debugger_->OpenKnobs(session_->options());
}

void Workspace::Submit(std::size_t index) {
  static_assert(kTabs.size() == std::tuple_size_v<decltype(outputs_)>);
  static_assert(kTabs.front().tab == Tab::kResults);
  if (planning_ || kTabs[index].tab == Tab::kDebug) {
    pending_submission_ = index;
    return;
  }
  active_ = index;
  const auto tab = kTabs[index].tab;
  const bool selection = !editor_.selected().empty();
  const auto sql = selection ? editor_.selected() : editor_.text();
  // Both execution paths must release the previous grid before the engine
  // resets its memory peak. Dry plans leave the grid and selection intact.
  if (tab == Tab::kAnalyze) {
    outputs_.front() = Results{};
  }
  output() = Results(sql, selection);
  history_.Record(sql);
  auto status = EnsureSession();
  if (status.ok()) {
    status = output().Execute(*session_, tab, seconds_, addresses_);
  }
  if (!status.ok()) {
    output().Fail(status, editor_.text(), selection ? editor_.selection().start() : 0,
                  session_ ? &session_->knob_report() : nullptr);
  }
  if (focus_ != Pane::kOutput) {
    focus_ = Pane::kSql;
    maximized_ = false;
  }
}

bool Workspace::RunPending(const std::function<bool()>& turn) {
  static_assert(kTabs.back().tab == Tab::kDebug);
  // A paused planner still owns this session. Always return from Run before
  // submitting another statement, saving settings or registering a table.
  for (;;) {
    if (pending_registration_) {
      const auto size = *pending_registration_;
      pending_registration_.reset();
      if (registration_) {
        EditRegistration(*registration_, {.key = Key::kEnter}, size);
      }
    }
    if (debugger_ && debugger_->save_requested() && debugger_->Save(*session_)) {
      MarkStale();
    }
    const bool restart = debugger_ && debugger_->restart_requested();
    if (restart) {
      pending_submission_ = kTabs.size() - 1;
    }
    if (!pending_submission_) {
      return true;
    }
    const auto index = *pending_submission_;
    pending_submission_.reset();
    if (kTabs[index].tab != Tab::kDebug) {
      Submit(index);
      return true;
    }

    active_ = index;
    focus_ = Pane::kOutput;
    // Moving the cursor alone must not change which SQL a restart compares.
    if (!restart || debug_revision_ != editor_.revision()) {
      debug_selection_ = editor_.selection();
      debug_revision_ = editor_.revision();
    }
    const auto offset = debug_selection_.start();
    const bool selection = debug_selection_.end() != offset;
    const std::string sql(selection ? editor_.text().substr(offset, debug_selection_.end() - offset)
                                    : editor_.text());
    history_.Record(sql);
    output() = Results{};
    if (const auto status = EnsureSession(); !status.ok()) {
      output() = Results(sql, selection);
      output().Fail(status, editor_.text(), selection ? offset : 0, nullptr);
      return true;
    }
    if (!debugger_) {
      debugger_ = std::make_unique<Debugger>();
    }
    bool keep_running = true;
    planning_ = true;
    const auto status = debugger_->Run(*session_, sql, [&] {
      keep_running = turn();
      return keep_running && !pending_submission_ && !pending_registration_ && !debugger_->stale();
    });
    planning_ = false;
    if (!status.ok()) {
      output() = Results(sql, selection);
      output().Fail(status, editor_.text(), selection ? offset : 0,
                    &session_->knob_report());
    }
    if (!keep_running) {
      return false;
    }
  }
}

void Workspace::SwitchTab(bool backwards) {
  const auto step = backwards ? outputs_.size() - 1 : 1;
  active_ = (active_ + step) % outputs_.size();
  if (maximized_ && focus_ != Pane::kOutput) {
    maximized_ = false;
    if (focus_ == Pane::kSchema) {
      focus_ = Pane::kSql;
    }
  }
}

void Workspace::MarkStale() {
  for (auto& tab : outputs_) {
    tab.MarkStale();
  }
  if (debugger_) {
    debugger_->MarkStale();
  }
}

arrow::Status Workspace::Register(const std::string& spec) {
  if (planning_) {
    return arrow::Status::Invalid("cannot register a table during optimization");
  }
  ARROW_RETURN_NOT_OK(EnsureSession());
  ARROW_ASSIGN_OR_RAISE(auto name, RegisterTable(*session_, spec));
  const auto table = session_->catalog().Find(name);
  browser_.Add(name, DescribeTable(*session_, name), table->exact_row_count(), table->data_size());
  MarkStale();
  return arrow::Status::OK();
}

void Workspace::EditRegistration(Editor& input, const Event& event, Size size) {
  if (event.key == Key::kEscape) {
    registration_.reset();
    if (focus_ == Pane::kSchema && !Sidebar(size)) {
      maximized_ = true;
    }
    return;
  }
  if (!Fits(size) || event.key == Key::kResize) {
    return;
  }
  if (event.key == Key::kEnter) {
    if (planning_) {
      pending_registration_ = size;
      return;
    }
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
  input.HandleInput(event);
}

Position Workspace::DrawRegistration(const Editor& input, Frame& frame, Size size) const {
  Put(frame, 1, 1, " Add Parquet table ", Style::kFocus);
  Put(frame, 3, 1, "NAME=PATH[,PATH|GLOB...]", Style::kMuted);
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
  frame.Footer(
      {{"Enter Add", Key::kEnter}, {"Esc Cancel", Key::kEscape}, {"^Q Quit", Key::kControl, "q"}});
  return input.DrawInput(frame, 4, size.columns, "> ");
}

bool Workspace::Sidebar(Size size) const { return sidebar_ && size.columns >= kSidebarWidth; }

void Workspace::Cycle(Size size, bool backwards) {
  if (focus_ == Pane::kSql) {
    focus_ = backwards && Sidebar(size) ? Pane::kSchema : Pane::kOutput;
  } else if (focus_ == Pane::kOutput) {
    focus_ = !backwards && Sidebar(size) ? Pane::kSchema : Pane::kSql;
  } else {
    focus_ = backwards ? Pane::kOutput : Pane::kSql;
  }
}

bool Workspace::HandleMenu(const Event& event, Size size) {
  if (event.key == Key::kEscape) {
    menu_.reset();
  } else if (event.key == Key::kF1 || PaletteKey(event)) {
    const bool help = event.key == Key::kF1;
    if (menu_ && menu_->help() == help) {
      menu_.reset();
    } else if (Fits(size)) {
      auto debug = CommandMenu::Debug::kNone;
      if (kTabs[active_].tab == Tab::kDebug) {
        debug = ShowingDebugger() ? CommandMenu::Debug::kSteps : CommandMenu::Debug::kSettings;
      }
      menu_.emplace(help ? CommandMenu::Mode::kHelp : CommandMenu::Mode::kPalette, output(),
                    !browser_.empty(), debug);
    }
  } else if (menu_ && Fits(size)) {
    if (event.key != Key::kEnter) {
      menu_->Handle(event);
    } else if (const auto* selected = menu_->selected(); selected != nullptr) {
      const auto command = *selected;
      menu_.reset();
      if (command.target) {
        focus_ = *command.target;
        if (focus_ == Pane::kSchema) {
          sidebar_ = true;
          maximized_ = !Sidebar(size);
        }
      }
      // Reuse shortcut dispatch, including revision tracking, history and quit.
      return Handle(command.event, size);
    }
  }
  return true;
}

bool Workspace::Handle(const Event& event, Size size) {
  if (event.key == Key::kMouse) {
    return HandleMouse(event, size);
  }
  drag_ = Drag::kNone;
  previous_click_.reset();
  if (event.key == Key::kUnknown) {
    return true;
  }
  if (event.key == Key::kResize) {
    drawn_size_ = {};
  }
  if (event.key == Key::kEndOfInput || (event.key == Key::kControl && event.text == "q")) {
    return false;
  }
  if (debugger_ && debugger_->editing()) {
    return (!Fits(size) && event.key != Key::kEscape) || debugger_->Handle(event);
  }
  if (event.key == Key::kResize && !registration_ && !maximized_ && !Sidebar(size) &&
      focus_ == Pane::kSchema) {
    focus_ = Pane::kSql;
  }
  const auto revision = editor_.revision();
  if (cell_) {
    if (event.key == Key::kEscape) {
      cell_.reset();
    } else if (Fits(size)) {
      cell_->Handle(event.key);
    }
  } else if (output().searching()) {
    if (Fits(size) || event.key == Key::kEscape) {
      output().Handle(event);
    }
  } else if (history_.active()) {
    if (Fits(size) || event.key == Key::kEscape) {
      if (auto sql = history_.Handle(event.key)) {
        editor_.Load(std::move(*sql));
        follow_caret_ = true;
        focus_ = Pane::kSql;
        maximized_ = false;
      }
    }
  } else if (registration_) {
    EditRegistration(*registration_, event, size);
  } else if (menu_ || event.key == Key::kF1 || PaletteKey(event)) {
    return HandleMenu(event, size);
  } else if (event.key == Key::kEscape) {
    if (focus_ == Pane::kSql && !maximized_) {
      editor_.Handle(event);
    }
    maximized_ = false;
    focus_ = Pane::kSql;
    follow_caret_ = true;
  } else if (Fits(size)) {
    if (const auto index = Submission(event.key)) {
      Submit(*index);
      return true;
    }
    if (event.control && (event.key == Key::kLeft || event.key == Key::kRight)) {
      SwitchTab(event.key == Key::kLeft);
      return true;
    }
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
      case Key::kF9:
        history_.Open();
        break;
      case Key::kTab:
      case Key::kBackTab:
        Cycle(size, event.key == Key::kBackTab);
        follow_caret_ = true;
        break;
      default:
        if (focus_ == Pane::kSql) {
          follow_caret_ = true;
          editor_.Handle(event);
        } else if (focus_ == Pane::kOutput) {
          if (kTabs[active_].tab == Tab::kDebug && event.key == Key::kText &&
              (event.text == "k" || event.text == "K")) {
            OpenKnobs();
            return true;
          }
          if (ShowingDebugger()) {
            return debugger_->Handle(event);
          }
          cell_ = output().Handle(event);
        } else {
          if (auto name = browser_.Handle(event.key)) {
            editor_.Handle({.key = Key::kText, .text = std::move(*name)});
            follow_caret_ = true;
            focus_ = Pane::kSql;
            maximized_ = false;
          }
        }
        break;
    }
  }
  if (editor_.revision() != revision) {
    MarkStale();
  }
  return true;
}

void Workspace::DrawTabs(Frame& frame, Size size, std::string_view selected) {
  // Keep the cell coordinates visible on narrow screens. The pane heading
  // always identifies the current tab, even without the full tab strip.
  constexpr std::array<std::string_view, kTabs.size()> kShort{"Rows", "Plan", "Phys", "Analyze",
                                                              "Debug"};
  constexpr int kShortWidth = 30;       // [Rows] Plan Phys Analyze Debug
  constexpr int kCompact = 40;          // [Results] Explain Physical Analyze Debug
  constexpr int kFull = kCompact + 16;  // Five function key labels
  const int room = size.columns - Narrow<int>(selected.size());
  if (maximized_ && focus_ != Pane::kOutput) {
    Put(frame, 0, 1, "antb1   SQL workspace", Style::kAccent);
    return;
  }
  int x = 0;
  if (room >= kFull + 10 || (room < kShortWidth + 2 && room >= 10)) {
    Put(frame, 0, 1, "antb1", Style::kAccent);
    x = 8;
  }
  if (room >= kShortWidth + 2) {
    for (std::size_t i = 0; i < kTabs.size(); ++i) {
      const auto& spec = kTabs[i];
      auto label = room >= kFull + 2 ? std::format("{} {}", spec.shortcut, spec.name)
                                     : std::string(room >= kCompact + 2 ? spec.name : kShort[i]);
      if (i == active_) {
        label = std::format("[{}]", label);
      }
      Put(frame, 0, x, label, i == active_ ? Style::kFocus : Style::kMuted);
      const int right = x + Narrow<int>(label.size());
      tab_labels_.push_back({.left = x, .right = right});
      x = right + 1;
    }
  }
  if (!selected.empty()) {
    Put(frame, 0, std::max(0, room - 1), selected, Style::kAccent);
  } else if (size.columns - x >= 23) {
    Put(frame, 0, size.columns - 22, "Ctrl+Left/Right Tabs", Style::kMuted);
  }
}

Screen Workspace::Draw(Size size, bool color) {
  tab_labels_.clear();
  auto screen = DrawContent(size, color);
  buttons_ = screen.frame.TakeButtons();
  drawn_size_ = Fits(size) ? size : Size{};
  return screen;
}

Screen Workspace::DrawContent(Size size, bool color) {
  Screen screen{.frame = Frame(size, color)};
  auto& frame = screen.frame;
  if (!Fits(size)) {
    Put(frame, 0, 0, "Resize to 36 x 10   Ctrl+Q quit", Style::kFocus);
    return screen;
  }
  if (debugger_ && debugger_->editing() && !debugger_->searching()) {
    screen.cursor = debugger_->DrawEditor(frame, size);
    return screen;
  }
  if (menu_) {
    screen.cursor = menu_->Draw(frame, size);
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
  const auto selected = focus_ == Pane::kOutput ? output().SelectionLabel() : std::string{};
  DrawTabs(frame, size, selected);
  const bool schema = maximized_ ? focus_ == Pane::kSchema : Sidebar(size);
  const auto [left, split] = Panes(size);
  const auto heading = [&](Pane pane, int row, int column, std::string_view title) {
    const bool active = focus_ == pane;
    const int edge = pane == Pane::kSchema && left > 0 ? left - 1 : size.columns;
    std::string rule;
    for (int i = column; i < edge; ++i) {
      rule += "─";
    }
    Put(frame, row, column, rule, Style::kMuted);
    Put(frame, row, column + 1, std::format("{} {} ", active ? '>' : ' ', title),
        active ? Style::kFocus : Style::kAccent);
  };
  if (schema) {
    heading(Pane::kSchema, 1, 0, "Schema");
    browser_.Draw(frame, {.rows = size.rows - 3, .columns = left > 0 ? left - 1 : size.columns},
                  focus_ == Pane::kSchema);
    if (left > 0) {
      Put(frame, 1, left - 1, "┬", Style::kMuted);
      for (int row = 2; row < size.rows - 1; ++row) {
        Put(frame, row, left - 1, row == split ? "├" : "│", Style::kMuted);
      }
    }
  }
  if (!maximized_ || focus_ == Pane::kSql) {
    heading(Pane::kSql, 1, left, "SQL");
    const auto cursor = DrawEditor(frame, left, size.columns - left, split - 2);
    if (focus_ == Pane::kSql) {
      screen.cursor = cursor;
    }
  }
  if (!maximized_ || focus_ == Pane::kOutput) {
    const int row = maximized_ ? 1 : split;
    const int width = size.columns - left - 1;
    const auto& spec = kTabs[active_];
    const bool debug = ShowingDebugger();
    heading(Pane::kOutput, row, left,
            debug ? debugger_->Title(width - 2) : output().Title(spec.tab, spec.name, width - 2));
    const Position origin{.row = row + 1, .column = left + 1};
    const Size area{.rows = size.rows - row - 2, .columns = width};
    if (OutputEmpty()) {
      frame.Put(origin, spec.hint, Style::kMuted);
    } else if (debug) {
      debugger_->Draw(frame, origin, area, focus_ == Pane::kOutput);
    } else {
      output().Draw(frame, origin, area, focus_ == Pane::kOutput);
    }
  }
  if (debugger_ && debugger_->searching()) {
    screen.cursor = debugger_->DrawEditor(frame, size);
  } else if (output().searching()) {
    screen.cursor = output().DrawSearch(frame, size);
  } else if (focus_ == Pane::kOutput && kTabs[active_].tab == Tab::kDebug && !ShowingDebugger()) {
    frame.Footer({{"F10 Debug", Key::kF10},
                  {"K Knobs", Key::kText, "k"},
                  OutputEmpty() ? Shortcut{"^P Menu", Key::kControl, "p"}
                                : Shortcut{"/ Find", Key::kText, "/"},
                  {"Esc SQL", Key::kEscape},
                  {"^Q Quit", Key::kControl, "q"}});
  } else if (focus_ == Pane::kOutput && ShowingDebugger()) {
    if (size.columns < kSidebarWidth) {
      frame.Footer({{"[", Key::kText, "["},
                    {"]", Key::kText, "]"},
                    {"E Info", Key::kText, "e"},
                    {"K Knobs", Key::kText, "k"},
                    {"R Restart", Key::kText, "r"}});
    } else {
      frame.Footer({{"[ Prev", Key::kText, "["},
                    {"] Next", Key::kText, "]"},
                    {"A All", Key::kText, "a"},
                    {"E Evidence", Key::kText, "e"},
                    {"K Knobs", Key::kText, "k"},
                    {"R Restart", Key::kText, "r"},
                    {"End Finish", Key::kEnd},
                    {"F4 Max", Key::kF4},
                    {"Esc SQL", Key::kEscape}});
    }
  } else if (!selected.empty()) {
    if (size.columns < kSidebarWidth) {
      frame.Footer({{"Enter View", Key::kEnter},
                    {"F4 Max", Key::kF4},
                    {"Esc SQL", Key::kEscape},
                    {"^Q", Key::kControl, "q"}});
    } else {
      frame.Footer({{"Enter View cell", Key::kEnter},
                    {"PgUp", Key::kPageUp},
                    {"PgDn", Key::kPageDown},
                    {"F4 Max", Key::kF4},
                    {"Esc SQL", Key::kEscape},
                    {"^Q Quit", Key::kControl, "q"}});
    }
  } else if (focus_ == Pane::kOutput && !output().empty()) {
    if (size.columns < kSidebarWidth) {
      frame.Footer({{"/ Find", Key::kText, "/"},
                    {"n Next", Key::kText, "n"},
                    {"N Prev", Key::kText, "N"},
                    {"Esc SQL", Key::kEscape}});
    } else {
      frame.Footer({{"/ Find", Key::kText, "/"},
                    {"n Next", Key::kText, "n"},
                    {"N Previous", Key::kText, "N"},
                    {"F4 Max", Key::kF4},
                    {"Esc SQL", Key::kEscape},
                    {"^Q Quit", Key::kControl, "q"}});
    }
  } else if (size.columns < kSidebarWidth) {
    frame.Footer({{"F1 Help", Key::kF1},
                  {"^P Menu", Key::kControl, "p"},
                  {"F5 Run", Key::kF5},
                  {"^Q Quit", Key::kControl, "q"}});
  } else if (size.columns < 110) {
    frame.Footer({{"F1 Help", Key::kF1},
                  {"^P Menu", Key::kControl, "p"},
                  {"F2 Schema", Key::kF2},
                  {"F3 Add", Key::kF3},
                  {"F4 Max", Key::kF4},
                  {"F5 Run", Key::kF5},
                  {"F9 SQL", Key::kF9},
                  {"^Q Quit", Key::kControl, "q"}});
  } else {
    frame.Footer({{"F1 Help", Key::kF1},
                  {"^P Menu", Key::kControl, "p"},
                  {"F2 Schema", Key::kF2},
                  {"F3 Add", Key::kF3},
                  {"F4 Max", Key::kF4},
                  {"F5 Run", Key::kF5},
                  {"F6 Explain", Key::kF6},
                  {"F8 Physical", Key::kF8},
                  {"F7 Analyze", Key::kF7},
                  {"F9 SQL", Key::kF9},
                  {"F10 Debug", Key::kF10},
                  {"^Q Quit", Key::kControl, "q"}});
  }
  return screen;
}
}  // namespace antb1::cli::tui
