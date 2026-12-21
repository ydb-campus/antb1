#include "cell_view.h"

#include <algorithm>
#include <format>
#include <string_view>
#include <utility>

#include "antb1/common/narrow.h"

namespace antb1::cli::tui {
namespace {
constexpr std::size_t kStride = 32;
}  // namespace

CellView::CellView(std::string title, std::optional<std::string> value)
    : title_(std::move(title)), null_(!value), value_(std::move(value).value_or("<NULL>")) {}

Label CellView::Line(std::size_t offset) const {
  return Clip(std::string_view(value_).substr(offset), width_, /*escape_detached=*/true);
}

void CellView::IndexLine() {
  if (indexed_rows_ % kStride == 0) {
    offsets_.push_back(indexed_bytes_);
  }
  indexed_bytes_ += Line(indexed_bytes_).bytes;
  ++indexed_rows_;
}

std::size_t CellView::FirstByte() const {
  if (offsets_.empty()) {
    return 0;
  }
  auto offset = offsets_[top_ / kStride];
  for (std::size_t i = 0; i < top_ % kStride; ++i) {
    offset += Line(offset).bytes;
  }
  return offset;
}

void CellView::MoveTo(std::size_t row) {
  while (indexed_bytes_ < value_.size() && indexed_rows_ < row + page_) {
    IndexLine();
  }
  top_ = std::min(row, indexed_rows_ - std::min(indexed_rows_, page_));
}

void CellView::Draw(Frame& frame, Size size) {
  // Every row must fit at least one four-column escaped byte.
  if (size.columns < 6 || size.rows < 4) {
    return;
  }
  if (width_ != size.columns - 2) {
    const auto anchor = FirstByte();
    width_ = size.columns - 2;
    offsets_.clear();
    indexed_rows_ = 0;
    indexed_bytes_ = 0;
    while (indexed_bytes_ < value_.size() && indexed_bytes_ <= anchor) {
      IndexLine();
    }
    top_ = indexed_rows_ == 0 ? 0 : indexed_rows_ - 1;
  }
  page_ = Narrow<std::size_t>(size.rows - 3);
  MoveTo(top_);
  frame.Put({.row = 0, .column = 1}, title_, Style::kAccent);
  const auto first = FirstByte();
  auto offset = first;
  for (int row = 2; row < size.rows - 1 && offset < value_.size(); ++row) {
    const auto line = Line(offset);
    frame.Put({.row = row, .column = 1}, line.text);
    offset += line.bytes;
  }
  std::string range = null_ ? "SQL NULL" : "0 bytes";
  if (!null_ && !value_.empty()) {
    range = std::format("Bytes {}-{} / {}", first + 1, offset, value_.size());
  }
  frame.Put({.row = 1, .column = 1}, range, Style::kMuted);
  frame.Footer({{"Esc Back", Key::kEscape},
                {"PgUp", Key::kPageUp},
                {"PgDn", Key::kPageDown},
                {"Home", Key::kHome},
                {"End", Key::kEnd}});
}

void CellView::Handle(Key key) {
  if (width_ == 0) {
    return;
  }
  switch (key) {
    case Key::kUp:
    case Key::kPageUp:
      top_ -= std::min(top_, key == Key::kUp ? 1 : page_);
      break;
    case Key::kDown:
    case Key::kPageDown:
      MoveTo(top_ + (key == Key::kDown ? 1 : page_));
      break;
    case Key::kHome:
      top_ = 0;
      break;
    case Key::kEnd:
      MoveTo(value_.size());
      break;
    default:
      break;
  }
}
}  // namespace antb1::cli::tui
