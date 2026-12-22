#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "antb1/cli/cli.h"

#include "commands.h"
#include "editor.h"
#include "history.h"
#include "results.h"
#include "terminal.h"

namespace antb1::engine {
class Session;
}

namespace antb1::cli::tui {

class Debugger;

struct Column {
  std::string name;
  std::string type;
};

class SchemaBrowser {
 public:
  void Add(std::string name, std::vector<Column> columns, std::optional<int64_t> rows = {},
           std::optional<int64_t> bytes = {});
  bool empty() const { return tables_.empty(); }
  std::optional<std::string> Handle(Key key);
  bool Click(int row);
  void Scroll(Key direction, int height);
  void Draw(Frame& frame, Size area, bool focused);

 private:
  struct Table {
    std::string name;
    std::vector<Column> columns;
    std::string summary;
    std::string compact;
    bool expanded = false;
  };
  struct Row {
    std::size_t table;
    std::optional<std::size_t> column;
  };
  void AppendRows(std::size_t i);
  std::vector<Table> tables_;
  std::vector<Row> rows_;
  std::size_t selected_ = 0;
  std::size_t top_ = 0;
};

struct Screen {
  Frame frame;
  std::optional<Position> cursor;
};

struct InitialView {
  bool addresses = false;
  bool schema = false;
  bool mouse = true;
  Tab tab = Tab::kResults;
};

// No terminal I/O in the controller. A resize changes the viewport, never the buffer or selection.
class Workspace {
 public:
  explicit Workspace(std::string sql);
  Workspace(std::string sql, std::unique_ptr<engine::Session> session,
            std::function<double()> seconds, InitialView view = {});
  ~Workspace();
  arrow::Status Register(const std::string& spec);
  bool registering() const { return registration_.has_value(); }
  bool mouse_enabled() const { return mouse_; }
  std::string_view BusyMessage(const Event& event, Size size) const;
  std::string_view BusyMessage(Key key, Size size) const;
  bool Handle(const Event& event, Size size);
  // Drive synchronous optimizer pauses with the same draw/read/Handle turn as
  // the outer loop. A false result propagates quit through a paused session.
  bool RunPending(const std::function<bool()>& turn);
  Screen Draw(Size size, bool color);
  const Editor& editor() const { return editor_; }

 private:
  bool HandleMenu(const Event& event, Size size);
  arrow::Status EnsureSession();
  void OpenKnobs();
  Results& output() { return outputs_[active_]; }
  const Results& output() const { return outputs_[active_]; }
  bool ShowingDebugger() const;
  bool OutputEmpty() const;
  void Submit(std::size_t index);
  void SwitchTab(bool backwards);
  void MarkStale();
  Screen DrawContent(Size size, bool color);
  void DrawTabs(Frame& frame, Size size, std::string_view selected);
  bool Sidebar(Size size) const;
  void Cycle(Size size, bool backwards);
  std::optional<Position> DrawEditor(Frame& frame, int left, int width, int height);
  void PlaceCaret(Position at, bool extend);
  void ScrollEditor(Key direction);

  enum class Drag { kNone, kEditor, kSidebar, kSplit };
  struct Click {
    Position at;
    double time;
  };
  struct TabLabel {
    int left;
    int right;
  };
  struct Layout {
    int left;
    int split;
  };
  Layout Panes(Size size) const;
  Pane PaneAt(Position at, Layout layout) const;
  const Event* ButtonEvent(const Event& event, Size size) const;
  bool HandleMouse(const Event& event, Size size);
  void Wheel(const Event& event, Size size);
  bool Press(const Event& event, Size size);
  void DragTo(Position at);
  bool DoubleClick(Position at);

  void EditRegistration(Editor& input, const Event& event, Size size);
  Position DrawRegistration(const Editor& input, Frame& frame, Size size) const;

  std::unique_ptr<engine::Session> session_;
  std::function<double()> seconds_;
  bool addresses_;
  bool mouse_;
  History history_;
  std::array<Results, 5> outputs_;
  std::size_t active_ = 0;
  std::unique_ptr<Debugger> debugger_;
  Selection debug_selection_;
  std::size_t debug_revision_ = 0;
  bool planning_ = false;
  std::optional<std::size_t> pending_submission_;
  std::optional<Size> pending_registration_;
  std::optional<CellView> cell_;
  SchemaBrowser browser_;
  std::optional<Editor> registration_;
  std::string error_;
  Editor editor_;
  Pane focus_ = Pane::kSql;
  bool sidebar_ = true;
  bool maximized_ = false;
  std::optional<CommandMenu> menu_;
  std::size_t top_ = 0;
  int scroll_ = 0;
  Position editor_origin_{};
  Size editor_area_{};
  bool follow_caret_ = true;
  Size drawn_size_{};
  std::vector<Button> buttons_;
  std::vector<TabLabel> tab_labels_;
  Drag drag_ = Drag::kNone;
  std::optional<Click> previous_click_;
  std::optional<int> sidebar_width_;
  std::optional<int> split_row_;
};

// NO_COLOR opts out only when the environment entry has a nonempty value.
constexpr bool DisablesColor(std::string_view entry) {
  constexpr std::string_view kPrefix = "NO_COLOR=";
  return entry.starts_with(kPrefix) && entry.size() > kPrefix.size();
}

// Only the executable opts in to driving a real terminal. Stream callers can supply a runner.
CliHooks Console(int input, int output, std::string_view term, bool color);
arrow::Status RunWorkspace(Terminal& terminal, Workspace& workspace, bool color);

}  // namespace antb1::cli::tui
