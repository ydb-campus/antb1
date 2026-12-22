#pragma once

#include <cstddef>
#include <deque>
#include <optional>
#include <string>
#include <string_view>

#include "terminal.h"

namespace antb1::cli::tui {

// Byte offsets into the original SQL. Cursor and anchor are always at character boundaries.
struct Selection {
  std::size_t anchor = 0;
  std::size_t cursor = 0;

  std::size_t start() const;
  std::size_t end() const;
};

class Editor {
 public:
  explicit Editor(std::string sql);
  void Load(std::string sql);
  void Handle(const Event& event);
  std::string_view text() const { return sql_; }
  std::size_t revision() const { return revision_; }
  Selection selection() const { return selection_; }
  std::string_view selected() const;
  std::size_t LineStart() const;
  int Column() const;
  // line_start is a byte offset and column is measured in terminal cells.
  void MoveToColumn(std::size_t line_start, int column, bool extend);
  // A single-line prompt shared by registration, plan search and the command palette.
  void HandleInput(const Event& event);
  Position DrawInput(Frame& frame, int row, int width, std::string_view prompt) const;

 private:
  // Keep the changed bytes, not a copy of the entire query for each keystroke.
  struct Edit {
    Selection before;
    std::size_t at;
    std::string removed;
    std::string inserted;
  };

  void Replace(Selection range, std::string text);
  void Apply(const Edit& change);
  void Control(std::string_view key);
  void Move(std::size_t offset, bool extend);
  void Vertical(bool up, bool extend);

  std::string sql_;
  std::size_t revision_ = 0;
  Selection selection_;
  std::optional<int> preferred_column_;
  std::deque<Edit> undo_;
  std::deque<Edit> redo_;
};

}  // namespace antb1::cli::tui
