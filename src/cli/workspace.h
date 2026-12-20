#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include "antb1/cli/cli.h"

#include "editor.h"
#include "terminal.h"

namespace antb1::cli::tui {

struct Screen {
  Frame frame;
  std::optional<Position> cursor;
};

// No process I/O in the controller. A resize changes the viewport, never the buffer or selection.
class Workspace {
 public:
  explicit Workspace(std::string sql);
  bool Handle(const Event& event, Size size);
  Screen Draw(Size size, bool color);
  const Editor& editor() const { return editor_; }

 private:
  enum class Pane { kSql, kResults, kSchema };
  bool Sidebar(Size size) const;
  void Cycle(Size size, bool backwards);
  Position DrawEditor(Frame& frame, int left, int width, int height);

  Editor editor_;
  Pane focus_ = Pane::kSql;
  bool sidebar_ = true;
  bool maximized_ = false;
  bool help_ = false;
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
arrow::Status RunWorkspace(Terminal& terminal, std::string sql, bool color);

}  // namespace antb1::cli::tui
