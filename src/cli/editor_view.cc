#include <algorithm>
#include <format>
#include <limits>
#include <string>
#include <string_view>

#include "antb1/common/narrow.h"

#include "workspace.h"

namespace antb1::cli::tui {
namespace {
std::size_t LineOffset(std::string_view sql, std::size_t row) {
  std::size_t start = 0;
  for (std::size_t i = 0; i < row; ++i) {
    const auto end = sql.find('\n', start);
    if (end == std::string_view::npos) {
      return sql.size();  // A click below the last line goes to the end of the buffer.
    }
    start = end + 1;
  }
  return start;
}

std::size_t LastPage(std::string_view sql, std::size_t rows) {
  const auto lines = Narrow<std::size_t>(std::ranges::count(sql, '\n')) + 1;
  return lines - std::min(lines, rows);
}

bool Digit(char c) { return c >= '0' && c <= '9'; }
bool Letter(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; }

bool Keyword(std::string_view token) {
  constexpr std::string_view kWords =
      " SELECT DISTINCT FROM WHERE GROUP BY HAVING ORDER ASC DESC LIMIT OFFSET AS WITH RECURSIVE "
      " JOIN LEFT RIGHT FULL OUTER INNER CROSS ON USING UNION ALL EXCEPT INTERSECT VALUES "
      " AND OR NOT IS NULL TRUE FALSE BETWEEN IN EXISTS LIKE CASE WHEN THEN ELSE END CAST "
      " OVER PARTITION ROWS RANGE UNBOUNDED PRECEDING FOLLOWING CURRENT ROW NULLS FIRST LAST ";
  if (token.size() > 10) {
    return false;
  }
  std::string word = " ";
  for (char c : token) {
    word += c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
  }
  word += ' ';
  return kWords.contains(word);
}

// Presentation only. Keep coloring incomplete text, including an unterminated quote or comment.
// No parser dependency, and no edits to the underlying SQL.
struct Token {
  std::size_t end;
  Style style;
};

Token Scan(std::string_view sql, std::size_t at) {
  const char first = sql[at];
  std::size_t i = at + 1;
  if (sql.substr(at).starts_with("--")) {
    return {.end = std::min(sql.size(), sql.find('\n', i)), .style = Style::kMuted};
  }
  if (sql.substr(at).starts_with("/*")) {
    ++i;
    std::size_t depth = 1;
    while (i < sql.size() && depth != 0) {
      if (sql.substr(i).starts_with("/*")) {
        ++depth;
        i += 2;
      } else if (sql.substr(i).starts_with("*/")) {
        --depth;
        i += 2;
      } else {
        ++i;
      }
    }
    return {.end = i, .style = Style::kMuted};
  }
  if (first == '\'' || first == '"') {
    while (i < sql.size()) {
      if (sql[i++] == first) {
        if (i == sql.size() || sql[i] != first) {
          break;
        }
        ++i;
      }
    }
    return {.end = i, .style = first == '\'' ? Style::kLiteral : Style::kIdentifier};
  }
  if (Letter(first)) {
    while (i < sql.size() && (Letter(sql[i]) || Digit(sql[i]))) {
      ++i;
    }
    return {.end = i,
            .style = Keyword(sql.substr(at, i - at)) ? Style::kAccent : Style::kIdentifier};
  }
  if (Digit(first)) {
    while (i < sql.size() && (Digit(sql[i]) || sql[i] == '.')) {
      ++i;
    }
    return {.end = i, .style = Style::kLiteral};
  }
  while (i < sql.size() && (sql[i] == ' ' || static_cast<unsigned char>(sql[i]) >= 128)) {
    ++i;
  }
  return {.end = i, .style = Style::kPlain};
}

struct Painter {
  Frame& frame;
  std::string_view sql;
  Selection selection;
  Token token{.end = 0, .style = Style::kPlain};

  void Line(Position at, std::size_t start, std::size_t end, int width) {
    while (start < end && width > 0) {
      while (token.end <= start) {
        token = Scan(sql, token.end);
      }
      auto stop = std::min(end, token.end);
      auto style = token.style;
      if (start < selection.start()) {
        stop = std::min(stop, selection.start());
      } else if (start < selection.end()) {
        stop = std::min(stop, selection.end());
        style = Style::kFocus;
      }
      const auto run = sql.substr(start, stop - start);
      const auto clipped = Clip(run, width);
      frame.Put(at, run, style);
      if (clipped.bytes != run.size()) {
        break;
      }
      width -= clipped.columns;
      at.column += clipped.columns;
      start = stop;
    }
  }
};
}  // namespace

Position Editor::DrawInput(Frame& frame, int row, int width, std::string_view prompt) const {
  const int left = std::min(width - 1, Clip(prompt, width).columns);
  frame.Put({.row = row, .column = 0}, prompt, Style::kAccent);
  const int column = Column();
  const int scroll = std::max(0, column - (width - left - 1));
  const auto hidden = SkipColumns(text(), scroll);
  frame.Put({.row = row, .column = left + hidden.padding}, text().substr(hidden.bytes));
  const auto first = std::max(selection_.start(), hidden.bytes);
  if (first < selection_.end()) {
    const auto prefix = text().substr(hidden.bytes, first - hidden.bytes);
    const int x = left + hidden.padding + Clip(prefix, width).columns;
    frame.Put({.row = row, .column = x}, text().substr(first, selection_.end() - first),
              Style::kFocus);
  }
  return {.row = row, .column = left + (column - scroll)};
}

void Workspace::PlaceCaret(Position at, bool extend) {
  if (editor_area_.rows == 0) {
    return;
  }
  const int row =
      std::clamp(at.row, editor_origin_.row, editor_origin_.row + editor_area_.rows - 1);
  const int x = std::clamp(at.column, editor_origin_.column,
                           editor_origin_.column + editor_area_.columns - 1);
  const auto line = top_ + Narrow<std::size_t>(row - editor_origin_.row);
  const int column =
      scroll_ + std::min(x - editor_origin_.column, std::numeric_limits<int>::max() - scroll_);
  editor_.MoveToColumn(LineOffset(editor_.text(), line), column, extend);
  follow_caret_ = true;
}

void Workspace::ScrollEditor(Key direction) {
  if (editor_area_.rows == 0) {
    return;
  }
  constexpr std::size_t kStep = kWheelLines;
  if (direction == Key::kUp) {
    top_ -= std::min(top_, kStep);
  } else {
    const auto rows = Narrow<std::size_t>(editor_area_.rows);
    top_ = std::min(top_ + kStep, LastPage(editor_.text(), rows));
  }
  follow_caret_ = false;
}

std::optional<Position> Workspace::DrawEditor(Frame& frame, int left, int width, int height) {
  const auto sql = editor_.text();
  const auto line =
      Narrow<std::size_t>(std::ranges::count(sql.substr(0, editor_.LineStart()), '\n'));
  const auto rows = Narrow<std::size_t>(height);
  if (follow_caret_) {
    top_ = std::min(top_, line);
    if (line - top_ >= rows) {
      top_ = line + 1 - rows;
    }
  } else if (height > editor_area_.rows) {
    top_ = std::min(top_, LastPage(sql, rows));
  }
  const int digits = std::max(3, Narrow<int>(std::to_string(top_ + rows).size()));
  const int gutter = digits + 2;
  const int available = width - gutter;
  editor_origin_ = {.row = 2, .column = left + gutter};
  editor_area_ = {.rows = height, .columns = available};
  const int column = editor_.Column();
  scroll_ = std::clamp(scroll_, std::max(0, column - available + 1), column);
  std::size_t start = LineOffset(sql, top_);
  const auto status = std::format(" Ln {}  Col {} ", line + 1, static_cast<unsigned>(column) + 1U);
  frame.Put({.row = 1, .column = left + width - Narrow<int>(status.size())}, status, Style::kMuted);
  Painter painter{.frame = frame, .sql = sql, .selection = editor_.selection()};
  for (int i = 0; i < height; ++i) {
    const auto number = top_ + Narrow<std::size_t>(i);
    const auto end = std::min(sql.find('\n', start), sql.size());
    const auto text = sql.substr(start, end - start);
    const auto hidden = SkipColumns(text, scroll_);
    const int row = i + editor_origin_.row;
    frame.Put({.row = row, .column = left}, std::format("{:>{}}", number + 1, digits),
              number == line ? Style::kAccent : Style::kMuted);
    if (number + 1 == output().error_line()) {
      frame.Put({.row = row, .column = left + digits}, "!", Style::kLiteral);
    }
    painter.Line({.row = row, .column = editor_origin_.column + hidden.padding},
                 start + hidden.bytes, end, available - hidden.padding);
    if (end == sql.size()) {
      break;
    }
    start = end + 1;
  }
  if (line < top_ || line - top_ >= rows) {
    return std::nullopt;
  }
  return Position{.row = editor_origin_.row + Narrow<int>(line - top_),
                  .column = editor_origin_.column + (column - scroll_)};
}
}  // namespace antb1::cli::tui
