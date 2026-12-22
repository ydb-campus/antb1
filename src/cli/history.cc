#include "history.h"

#include <algorithm>
#include <format>

#include "antb1/common/narrow.h"

namespace antb1::cli::tui {
namespace {
constexpr std::size_t kMaxEntries = 100;
}  // namespace

// Flatten whitespace in previews only. Limit copying to what fits on the row.
std::string SqlPreview(std::string_view sql, int width) {
  std::string preview;
  while (!sql.empty() && width > 0) {
    const auto separator = sql.find_first_of("\n\t");
    const auto part = Clip(sql.substr(0, separator), width);
    preview += part.text;
    if (part.bytes != separator || part.columns == width) {
      break;
    }
    preview += ' ';
    width -= part.columns + 1;
    sql.remove_prefix(separator + 1);
  }
  return preview;
}

void History::Record(std::string_view sql) {
  if (sql.find_first_not_of(" \t\r\n\f\v") == std::string_view::npos) {
    return;
  }
  std::erase(entries_, sql);
  entries_.emplace_front(sql);
  if (entries_.size() > kMaxEntries) {
    entries_.pop_back();
  }
}

void History::Open() {
  active_ = true;
  selected_ = 0;
  top_ = 0;
}

void History::Click(int row) {
  if (row >= 2 && top_ + Narrow<std::size_t>(row - 2) < entries_.size()) {
    selected_ = top_ + Narrow<std::size_t>(row - 2);
  }
}

void History::Scroll(Key direction) {
  ScrollList(direction, entries_.size(), page_, top_, selected_);
}

std::optional<std::string> History::Handle(Key key) {
  if (key == Key::kEscape) {
    active_ = false;
  }
  if (!active_ || entries_.empty()) {
    return {};
  }
  switch (key) {
    case Key::kUp:
    case Key::kPageUp:
      selected_ -= std::min(selected_, key == Key::kUp ? 1 : page_);
      break;
    case Key::kDown:
    case Key::kPageDown:
      selected_ = std::min(entries_.size() - 1, selected_ + (key == Key::kDown ? 1 : page_));
      break;
    case Key::kHome:
      selected_ = 0;
      break;
    case Key::kEnd:
      selected_ = entries_.size() - 1;
      break;
    case Key::kEnter:
      active_ = false;
      return entries_[selected_];
    default:
      break;
  }
  return {};
}

void History::Draw(Frame& frame, Size size) {
  frame.Put({.row = 0, .column = 1}, "SQL history", Style::kAccent);
  if (entries_.empty()) {
    frame.Put({.row = 2, .column = 1}, "No submissions yet", Style::kMuted);
    frame.Footer({{"Esc Return", Key::kEscape}});
    return;
  }
  frame.Put({.row = 0, .column = 15}, std::format("{} / {}", selected_ + 1, entries_.size()),
            Style::kMuted);
  frame.Put({.row = 1, .column = 1}, "Up/Down Move   PgUp/PgDn Page", Style::kMuted);
  page_ = std::min(entries_.size(), Narrow<std::size_t>(std::max(1, size.rows - 3)));
  top_ = std::min({top_, selected_, entries_.size() - page_});
  if (selected_ - top_ >= page_) {
    top_ = selected_ + 1 - page_;
  }
  for (auto i = top_; i < top_ + page_; ++i) {
    const auto row = 2 + Narrow<int>(i - top_);
    if (i == selected_) {
      frame.Put({.row = row, .column = 0}, ">", Style::kAccent);
    }
    frame.Put({.row = row, .column = 2}, SqlPreview(entries_[i], size.columns - 2),
              i == selected_ ? Style::kFocus : Style::kPlain);
  }
  frame.Footer({{"Enter Recall", Key::kEnter},
                {"Esc Cancel", Key::kEscape},
                {"^Q Quit", Key::kControl, "q"}});
}
}  // namespace antb1::cli::tui
