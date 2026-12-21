#pragma once

#include <array>
#include <cstddef>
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

struct Column {
  std::string name;
  std::string type;
};

class SchemaBrowser {
 public:
  void Add(std::string name, std::vector<Column> columns);
  bool empty() const { return tables_.empty(); }
  std::optional<std::string> Handle(Key key);
  void Draw(Frame& frame, Size area, bool focused);

 private:
  struct Table {
    std::string name;
    std::vector<Column> columns;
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
  std::string_view BusyMessage(Key key, Size size) const;
  bool Handle(const Event& event, Size size);
  Screen Draw(Size size, bool color);
  const Editor& editor() const { return editor_; }

 private:
  bool HandleMenu(const Event& event, Size size);
  arrow::Status EnsureSession();
  Results& output() { return outputs_[active_]; }
  const Results& output() const { return outputs_[active_]; }
  void Submit(std::size_t index);
  void SwitchTab(bool backwards);
  void MarkStale();
  void DrawTabs(Frame& frame, Size size, std::string_view selected) const;
  bool Sidebar(Size size) const;
  void Cycle(Size size, bool backwards);
  Position DrawEditor(Frame& frame, int left, int width, int height);

  void EditRegistration(Editor& input, const Event& event, Size size);
  Position DrawRegistration(const Editor& input, Frame& frame, Size size) const;

  std::unique_ptr<engine::Session> session_;
  std::function<double()> seconds_;
  bool addresses_;
  History history_;
  std::array<Results, 4> outputs_;
  std::size_t active_ = 0;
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
