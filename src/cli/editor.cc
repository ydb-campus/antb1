#include "editor.h"

#include <algorithm>
#include <limits>
#include <utility>

#include "antb1/common/utf8.h"

namespace antb1::cli::tui {
namespace {
constexpr std::size_t kHistoryLimit = 100;

std::size_t Next(std::string_view text, std::size_t at) {
  if (at == text.size()) {
    return at;
  }
  return at + std::max<std::size_t>(1, Utf8SequenceLength(text, at));
}

std::size_t Previous(std::string_view text, std::size_t at) {
  for (std::size_t length = 2; length <= 4 && length <= at; ++length) {
    if (Utf8SequenceLength(text, at - length) == length) {
      return at - length;
    }
  }
  return at == 0 ? 0 : at - 1;
}

// Clip can stop between two byte escapes of one non-printable scalar. Only snap back
// for a valid sequence spanning the cut. Malformed bytes are individually editable.
std::size_t CursorBoundary(std::string_view text, std::size_t cut) {
  for (std::size_t back = 1; back < 4 && back <= cut; ++back) {
    if (Utf8SequenceLength(text, cut - back) > back) {
      return cut - back;
    }
  }
  return cut;
}

std::size_t Start(std::string_view text, std::size_t at) {
  const auto newline = text.substr(0, at).rfind('\n');
  return newline == std::string_view::npos ? 0 : newline + 1;
}

std::size_t End(std::string_view text, std::size_t at) {
  return std::min(text.find('\n', at), text.size());
}

// Normalize newlines from files and terminal paste without changing any other bytes.
std::string Lines(std::string text) {
  std::size_t out = 0;
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\r') {
      text[out++] = '\n';
      if (i + 1 < text.size() && text[i + 1] == '\n') {
        ++i;
      }
    } else {
      text[out++] = text[i];
    }
  }
  text.resize(out);
  return text;
}
}  // namespace

std::size_t Selection::start() const { return std::min(anchor, cursor); }
std::size_t Selection::end() const { return std::max(anchor, cursor); }

Editor::Editor(std::string sql) : sql_(Lines(std::move(sql))) {}

void Editor::Load(std::string sql) {
  if (sql == sql_) {
    Move(selection_.cursor, false);
    return;
  }
  Replace({.cursor = sql_.size()}, std::move(sql));
}

std::string_view Editor::selected() const {
  return text().substr(selection_.start(), selection_.end() - selection_.start());
}

std::size_t Editor::LineStart() const { return Start(sql_, selection_.cursor); }

int Editor::Column() const {
  const auto start = LineStart();
  return Clip(text().substr(start, selection_.cursor - start), std::numeric_limits<int>::max())
      .columns;
}

void Editor::Move(std::size_t offset, bool extend) {
  selection_.cursor = offset;
  if (!extend) {
    selection_.anchor = offset;
  }
  preferred_column_.reset();
}

void Editor::Vertical(bool up, bool extend) {
  const auto start = LineStart();
  const auto end = End(sql_, selection_.cursor);
  if (up ? start == 0 : end == sql_.size()) {
    return;
  }
  const auto target = up ? Start(sql_, start - 1) : end + 1;
  const auto line = text().substr(target, End(sql_, target) - target);
  const int column = preferred_column_.value_or(Column());
  Move(target + CursorBoundary(line, Clip(line, column).bytes), extend);
  preferred_column_ = column;
}

void Editor::Apply(const Edit& change) {
  sql_.replace(change.at, change.removed.size(), change.inserted);
  ++revision_;
  Move(change.at + change.inserted.size(), false);
}

void Editor::Replace(Selection range, std::string text) {
  if (range.start() == range.end() && text.empty()) {
    return;
  }
  undo_.push_back({.before = selection_,
                   .at = range.start(),
                   .removed = sql_.substr(range.start(), range.end() - range.start()),
                   .inserted = std::move(text)});
  Apply(undo_.back());
  if (undo_.size() > kHistoryLimit) {
    undo_.pop_front();
  }
  redo_.clear();
}

void Editor::Control(std::string_view key) {
  if (key == "a") {
    Move(0, false);
    Move(sql_.size(), true);
  } else if (key == "t") {
    Replace(selection_, "  ");
  } else if (key == "z" && !undo_.empty()) {
    const auto& edit = undo_.back();
    sql_.replace(edit.at, edit.inserted.size(), edit.removed);
    ++revision_;
    selection_ = edit.before;
    preferred_column_.reset();
    redo_.push_back(std::move(undo_.back()));
    undo_.pop_back();
  } else if (key == "y" && !redo_.empty()) {
    Apply(redo_.back());
    undo_.push_back(std::move(redo_.back()));
    redo_.pop_back();
  }
}

void Editor::Handle(const Event& event) {
  const auto cursor = selection_.cursor;
  const bool selected = selection_.anchor != cursor;
  switch (event.key) {
    case Key::kControl:
      Control(event.text);
      break;
    case Key::kText:
      Replace(selection_, event.text);
      break;
    case Key::kPaste:
      Replace(selection_, Lines(event.text));
      break;
    case Key::kEnter: {
      const auto start = Start(sql_, selection_.start());
      const auto prefix = text().substr(start, selection_.start() - start);
      Replace(selection_, "\n" + std::string(prefix.substr(0, prefix.find_first_not_of(" \t"))));
      break;
    }
    case Key::kBackspace:
    case Key::kDelete: {
      auto range = selection_;
      if (!selected) {
        range.anchor = event.key == Key::kBackspace ? Previous(sql_, cursor) : Next(sql_, cursor);
      }
      Replace(range, {});
      break;
    }
    case Key::kLeft:
      Move(selected && !event.shift ? selection_.start() : Previous(sql_, cursor), event.shift);
      break;
    case Key::kRight:
      Move(selected && !event.shift ? selection_.end() : Next(sql_, cursor), event.shift);
      break;
    case Key::kHome:
      Move(event.control ? 0 : LineStart(), event.shift);
      break;
    case Key::kEnd:
      Move(event.control ? sql_.size() : End(sql_, cursor), event.shift);
      break;
    case Key::kUp:
    case Key::kDown:
      Vertical(event.key == Key::kUp, event.shift);
      break;
    case Key::kEscape:
      Move(cursor, false);
      break;
    default:
      break;
  }
}

}  // namespace antb1::cli::tui
