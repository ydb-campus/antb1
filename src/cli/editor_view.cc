#include <algorithm>
#include <format>
#include <string>
#include <string_view>

#include "antb1/common/narrow.h"
#include "antb1/common/utf8.h"

#include "workspace.h"

namespace antb1::cli::tui {
namespace {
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

Position Workspace::DrawEditor(Frame& frame, int left, int width, int height) {
  const auto sql = editor_.text();
  const auto line =
      Narrow<std::size_t>(std::ranges::count(sql.substr(0, editor_.LineStart()), '\n'));
  const auto rows = Narrow<std::size_t>(height);
  top_ = std::min(top_, line);
  if (line - top_ >= rows) {
    top_ = line + 1 - rows;
  }
  const int digits = std::max(3, Narrow<int>(std::to_string(top_ + rows).size()));
  const int gutter = digits + 2;
  const int available = width - gutter;
  const int column = editor_.Column();
  scroll_ = std::clamp(scroll_, std::max(0, column - available + 1), column);
  std::size_t start = 0;
  for (std::size_t i = 0; i < top_; ++i) {
    start = sql.find('\n', start) + 1;
  }
  const auto status = std::format("Ln {}  Col {} ", line + 1, static_cast<unsigned>(column) + 1U);
  frame.Put({.row = 1, .column = left + width - Narrow<int>(status.size())}, status, Style::kMuted);
  Painter painter{.frame = frame, .sql = sql, .selection = editor_.selection()};
  for (int i = 0; i < height; ++i) {
    const auto number = top_ + Narrow<std::size_t>(i);
    const auto end = std::min(sql.find('\n', start), sql.size());
    const auto text = sql.substr(start, end - start);
    const auto hidden = Clip(text, scroll_);
    const int row = i + 2;
    frame.Put({.row = row, .column = left}, std::format("{:>{}}", number + 1, digits),
              number == line ? Style::kAccent : Style::kMuted);
    auto first = start + hidden.bytes;
    int pad = 0;
    if (hidden.columns < scroll_ && first < end) {
      // The left edge cuts a wide character or an escaped byte. Pad the visible remainder.
      const auto length = std::max<std::size_t>(1, Utf8SequenceLength(sql, first));
      const auto item = Clip(sql.substr(first, length), 4);
      pad = item.columns - (scroll_ - hidden.columns);
      first += item.bytes;
    }
    painter.Line({.row = row, .column = left + gutter + pad}, first, end, available - pad);
    if (end == sql.size()) {
      break;
    }
    start = end + 1;
  }
  return {.row = 2 + Narrow<int>(line - top_), .column = left + gutter + (column - scroll_)};
}
}  // namespace antb1::cli::tui
