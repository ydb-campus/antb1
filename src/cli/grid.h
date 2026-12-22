#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <arrow/chunk_resolver.h>
#include <arrow/result.h>

#include "antb1/engine/session.h"

#include "cell_view.h"
#include "terminal.h"

namespace antb1::cli::tui {

class Grid {
 public:
  static arrow::Result<std::unique_ptr<Grid>> Make(engine::QueryResult result);
  int64_t num_rows() const { return result_.table->num_rows(); }
  int num_columns() const { return result_.table->num_columns(); }
  void Draw(Frame& frame, Position origin, Size area, bool focused);
  void Handle(const Event& event);
  bool SelectCell(Position at);
  void Scroll(Key direction);
  std::string SelectionLabel() const;
  std::optional<CellView> Inspect();

 private:
  explicit Grid(engine::QueryResult result);
  std::optional<std::string> Value(int64_t row, int column, int preview_width = 0);

  // Only painted cells are selectable. Wheel and page events can change top_ before a redraw.
  struct VisibleCells {
    Position origin{};
    int rows = 0;
    int columns = 0;
    int width = 0;
    int64_t first_row = 0;
  };
  VisibleCells cells_;
  // The result owns both the table and the memory pool backing its buffers.
  engine::QueryResult result_;
  std::vector<std::optional<arrow::ChunkResolver>> resolvers_;
  int64_t row_ = 0;
  int64_t top_ = 0;
  int64_t page_ = 1;
  int column_ = 0;
  int first_ = 0;
};
}  // namespace antb1::cli::tui
