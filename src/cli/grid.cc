#include "grid.h"

#include <algorithm>
#include <cstddef>
#include <format>
#include <string_view>
#include <utility>

#include <arrow/array.h>
#include <arrow/chunked_array.h>

#include "antb1/common/narrow.h"
#include "antb1/engine/format.h"

namespace antb1::cli::tui {
namespace {
constexpr int kGap = 3;
constexpr int kMinWidth = 15;
constexpr int kMaxWidth = 40;

void Field(Frame& frame, Position at, std::string_view text, int width, bool numeric, Style style) {
  auto label = Fit(text, width);
  const std::string spaces(Narrow<std::size_t>(width - label.columns), ' ');
  frame.Put(at, numeric ? spaces + label.text : label.text + spaces, style);
}
}  // namespace

arrow::Result<std::unique_ptr<Grid>> Grid::Make(engine::QueryResult result) {
  if (!result.table) {
    return arrow::Status::Invalid("missing result table");
  }
  const auto count = Narrow<std::size_t>(result.table->num_columns());
  if (result.names.size() != count || result.types.size() != count) {
    return arrow::Status::Invalid("result metadata does not match the table");
  }
  for (const auto& column : result.table->columns()) {
    if (column->length() != result.table->num_rows()) {
      return arrow::Status::Invalid("result column length does not match the table");
    }
  }
  return std::unique_ptr<Grid>(new Grid(std::move(result)));
}

Grid::Grid(engine::QueryResult result)
    : result_(std::move(result)), resolvers_(result_.types.size()) {}

std::optional<std::string> Grid::Value(int64_t row, int column, int preview_width) {
  // Chunk boundaries need not match across columns. Index a column only when it
  // becomes visible, then reuse Arrow's cached resolver for paging and jumps.
  const auto index = Narrow<std::size_t>(column);
  const auto& data = *result_.table->column(column);
  auto& resolver = resolvers_[index];
  if (!resolver) {
    resolver.emplace(data.chunks());
  }
  const auto location = resolver->Resolve(row);
  const auto& chunk = *data.chunk(Narrow<int>(location.chunk_index));
  if (chunk.IsNull(location.index_in_chunk)) {
    return std::nullopt;
  }
  // FormatValue returns raw bytes for both types. Clip the borrowed view first
  // so redrawing a preview never copies a whole long VARCHAR into a string.
  if (preview_width > 0 &&
      (chunk.type_id() == arrow::Type::BINARY || chunk.type_id() == arrow::Type::STRING)) {
    const auto text =
        static_cast<const arrow::BinaryArray&>(chunk).GetView(location.index_in_chunk);
    return Fit(text, preview_width).text;
  }
  return engine::FormatValue(chunk, location.index_in_chunk, result_.types[index]);
}

std::optional<CellView> Grid::Inspect() {
  if (num_rows() == 0 || num_columns() == 0) {
    return {};
  }
  const auto index = Narrow<std::size_t>(column_);
  auto title = std::format("Row {}  Col {}  {}  {}", row_ + 1, column_ + 1,
                           plan::ToString(result_.types[index]), result_.names[index]);
  return CellView(std::move(title), Value(row_, column_));
}

std::string Grid::SelectionLabel() const {
  const auto rows = num_rows();
  const int columns = num_columns();
  return std::format("Row {}/{}  Col {}/{}", rows == 0 ? 0 : row_ + 1, rows,
                     columns == 0 ? 0 : column_ + 1, columns);
}

bool Grid::SelectCell(Position at) {
  if (at.row < cells_.origin.row || at.column < cells_.origin.column) {
    return false;
  }
  const int row = at.row - cells_.origin.row;
  const int x = at.column - cells_.origin.column;
  const int stride = cells_.width + kGap;
  const int column = x / stride;
  if (row >= cells_.rows || column >= cells_.columns || x % stride >= cells_.width) {
    return false;
  }
  row_ = cells_.first_row + row;
  column_ = first_ + column;
  return true;
}

void Grid::Scroll(Key direction) {
  if (cells_.rows == 0 || (direction != Key::kUp && direction != Key::kDown)) {
    return;
  }
  const int64_t last = num_rows() - cells_.rows;
  top_ = std::min(top_, last);
  if (direction == Key::kUp) {
    top_ -= std::min<int64_t>(top_, kWheelLines);
  } else {
    top_ += std::min<int64_t>(last - top_, kWheelLines);
  }
  // Preserve the selected row while visible, then follow the nearest edge.
  row_ = std::clamp(row_, top_, top_ + cells_.rows - 1);
}

void Grid::Handle(const Event& event) {
  const auto rows = num_rows();
  const int columns = num_columns();
  if (columns == 0) {
    return;
  }
  const int64_t last = std::max<int64_t>(0, rows - 1);
  switch (event.key) {
    case Key::kUp:
      row_ = std::max<int64_t>(0, row_ - 1);
      break;
    case Key::kDown:
      row_ = std::min(last, row_ + 1);
      break;
    case Key::kPageUp:
      top_ -= std::min(top_, page_);
      row_ -= std::min(row_, page_);
      break;
    case Key::kPageDown:
      top_ += std::min(last - top_, page_);
      row_ += std::min(last - row_, page_);
      break;
    case Key::kLeft:
      column_ = std::max(0, column_ - 1);
      break;
    case Key::kRight:
      column_ = std::min(columns - 1, column_ + 1);
      break;
    case Key::kHome:
      row_ = 0;
      if (event.control) {
        column_ = 0;
      }
      break;
    case Key::kEnd:
      row_ = last;
      if (event.control) {
        column_ = columns - 1;
      }
      break;
    default:
      break;
  }
}

void Grid::Draw(Frame& frame, Position origin, Size area, bool focused) {
  cells_ = {};
  const auto rows = num_rows();
  const int columns = num_columns();
  const int digits = std::max(2, Narrow<int>(std::to_string(rows).size()));
  const int available = area.columns - digits - kGap;
  if (area.rows <= 0 || available < 1 || columns == 0) {
    return;
  }

  // Stable widths let the user follow a column across pages. No off-screen
  // samples or preformatted rows are needed to lay out the viewport.
  const int visible = std::min(columns, std::max(1, (available + kGap) / (kMinWidth + kGap)));
  const int width = std::min(kMaxWidth, ((available + kGap) / visible) - kGap);
  first_ =
      std::clamp(first_, std::max(0, column_ - visible + 1), std::min(column_, columns - visible));
  page_ = std::max(1, area.rows - 1);
  top_ = std::clamp(top_, std::max<int64_t>(0, row_ - page_ + 1),
                    std::min(row_, std::max<int64_t>(0, rows - page_)));
  const int count = Narrow<int>(std::min<int64_t>(area.rows - 1, rows - top_));
  cells_ = {.origin = {.row = origin.row + 1, .column = origin.column + digits + kGap},
            .rows = count,
            .columns = visible,
            .width = width,
            .first_row = top_};

  Field(frame, origin, "#", digits, true, Style::kMuted);
  for (int i = 0; i < count; ++i) {
    const auto row = top_ + i;
    Field(frame, {.row = origin.row + 1 + i, .column = origin.column}, std::to_string(row + 1),
          digits, true, focused && row == row_ ? Style::kAccent : Style::kMuted);
  }
  for (int j = 0; j < visible; ++j) {
    const int column = first_ + j;
    const auto index = Narrow<std::size_t>(column);
    const auto type = result_.types[index];
    const bool numeric = plan::IsNumeric(type) || type == plan::LogicalType::kDecimal;
    const int x = cells_.origin.column + (j * (width + kGap));
    const bool active = focused && column == column_;
    for (int i = 0; i <= count; ++i) {
      frame.Put({.row = origin.row + i, .column = x - 2}, "|", Style::kMuted);
    }
    Field(frame, {.row = origin.row, .column = x}, result_.names[index], width, numeric,
          active ? Style::kFocus : Style::kAccent);
    for (int i = 0; i < count; ++i) {
      const auto row = top_ + i;
      const auto value = Value(row, column, width);
      auto style = value ? Style::kPlain : Style::kMuted;
      if (active && row == row_) {
        style = Style::kFocus;
      }
      Field(frame, {.row = origin.row + 1 + i, .column = x},
            value ? std::string_view(*value) : "<NULL>", width, numeric, style);
    }
  }
  if (rows == 0 && area.rows > 1) {
    frame.Put({.row = origin.row + 1, .column = origin.column}, "No rows", Style::kMuted);
  }
}
}  // namespace antb1::cli::tui
