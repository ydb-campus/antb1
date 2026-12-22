#include "text_view.h"

#include <algorithm>
#include <format>
#include <limits>
#include <utility>

#include "antb1/common/narrow.h"

namespace antb1::cli::tui {
namespace {
int Columns(std::string_view text) { return Clip(text, std::numeric_limits<int>::max()).columns; }

// A span beginning on a combining mark needs its base character on screen.
std::size_t CellStart(std::string_view line, std::size_t at) {
  while (at > 0 && Clip(line.substr(at, 4), 0).bytes != 0) {
    at = CursorBoundary(line, at - 1);
  }
  return at;
}

// Walk the visible bytes once per layer. Keep a base character together with
// its combining marks when repainting, even if a span covers just one of them.
struct Overlay {
  Frame& frame;
  Position at;
  std::string_view text;
  std::size_t start;
  std::size_t end;

  void Paint(TextSpan span, std::size_t focus = std::string_view::npos) {
    auto stop = std::min(end, span.end);
    if (stop <= start || stop <= span.begin) {
      return;
    }
    const auto first =
        start + CellStart(text.substr(start, end - start), std::max(start, span.begin) - start);
    stop += Clip(text.substr(stop, end - stop), 0).bytes;
    const auto run = text.substr(first, stop - first);
    at.column += Columns(text.substr(start, first - start));
    const bool active = span.begin <= focus && focus < stop;
    frame.Put(at, run, active ? Style::kFocus : span.style);
    at.column += Columns(run);
    start = stop;
  }
};
}  // namespace

void TextView::SetText(std::string text, std::vector<TextSpan> spans) {
  *this = TextView{};
  text_ = std::move(text);
  spans_ = std::move(spans);
  std::size_t start = 0;
  while (start < text_.size()) {
    lines_.push_back(start);
    const auto end = text_.find('\n', start);
    if (end == std::string::npos) {
      break;
    }
    start = end + 1;
  }
}

std::string_view TextView::Line(std::size_t row) const {
  const auto start = lines_[row];
  const auto end = row + 1 == lines_.size() ? text_.size() : lines_[row + 1];
  auto line = std::string_view(text_).substr(start, end - start);
  if (line.ends_with('\n')) {
    line.remove_suffix(1);
  }
  return line;
}

void TextView::Commit(std::string_view query) {
  query_ = query;
  hits_.clear();
  current_ = 0;
  if (!query.empty()) {
    std::size_t start = 0;
    while ((start = text_.find(query, start)) != std::string::npos) {
      const auto end = start + query.size();
      if (CursorBoundary(text_, start) == start && CursorBoundary(text_, end) == end) {
        hits_.push_back(start);
        start += query.size();
      } else {
        ++start;
      }
    }
  }
  follow_ = !hits_.empty();
}

void TextView::Reveal(int width) {
  const auto hit = hits_[current_];
  const auto after = std::ranges::upper_bound(lines_, hit);
  const auto row = Narrow<std::size_t>(after - lines_.begin()) - 1;
  top_ = std::min(top_, row);
  if (row - top_ >= page_) {
    top_ = row + 1 - page_;
  }
  const auto line = Line(row);
  const auto offset = hit - lines_[row];
  const auto first = CellStart(line, offset);
  const int column = Columns(line.substr(0, first));
  const auto match = line.substr(first, offset - first + query_.size());
  const auto shown = Clip(match, width);
  if (column < scroll_ || shown.bytes < match.size() || column - scroll_ > width - shown.columns) {
    scroll_ = column;
  }
}

void TextView::Highlight(Frame& frame, Position at, std::size_t start, std::size_t end) const {
  if (frame.color() && !spans_.empty()) {
    Overlay colors{.frame = frame, .at = at, .text = text_, .start = start, .end = end};
    auto span = std::ranges::upper_bound(spans_, start, {}, &TextSpan::end);
    for (; span != spans_.end() && span->begin < end; ++span) {
      colors.Paint(*span);
    }
  }
  // Search always paints last, including on monochrome terminals.
  if (hits_.empty()) {
    return;
  }
  // Include a match that starts before the left edge but extends into the viewport.
  auto it = std::ranges::lower_bound(hits_, start);
  if (it != hits_.begin() && start - *(it - 1) < query_.size()) {
    --it;
  }
  Overlay matches{.frame = frame, .at = at, .text = text_, .start = start, .end = end};
  for (; it != hits_.end() && *it < end; ++it) {
    matches.Paint({.begin = *it, .end = *it + query_.size(), .style = Style::kAccent},
                  hits_[current_]);
  }
}

void TextView::Draw(Frame& frame, Position origin, Size area, Style style) {
  if (empty() || area.rows <= 0 || area.columns <= 0) {
    return;
  }
  if (!query_.empty() && (area.rows > 1 || hits_.empty())) {
    --area.rows;
    auto label =
        hits_.empty() ? "No matches" : std::format("Match {}/{}", current_ + 1, hits_.size());
    label += "  /";
    label += Clip(query_, area.columns).text;
    frame.Put({.row = origin.row + area.rows, .column = origin.column},
              Clip(label, area.columns).text, Style::kMuted);
    if (area.rows == 0) {
      return;
    }
  }
  page_ = std::min(lines_.size(), Narrow<std::size_t>(area.rows));
  if (follow_) {
    Reveal(area.columns);
  }
  top_ = std::min(top_, lines_.size() - page_);
  more_right_ = false;
  for (std::size_t i = 0; i < page_; ++i) {
    const auto row = top_ + i;
    auto line = Line(row);
    const auto skip = SkipColumns(line, scroll_);
    line.remove_prefix(skip.bytes);
    const auto shown = Clip(line, area.columns - skip.padding);
    more_right_ |= shown.bytes < line.size();
    const Position at{.row = origin.row + Narrow<int>(i), .column = origin.column + skip.padding};
    frame.Put(at, shown.text, style);
    if (shown.bytes != 0 && (!spans_.empty() || !hits_.empty())) {
      const auto first = lines_[row] + skip.bytes;
      Highlight(frame, at, first, first + shown.bytes);
    }
  }
}

void TextView::Handle(const Event& event) {
  if (empty()) {
    return;
  }
  const auto key = event.key;
  if (input_) {
    if (key == Key::kEnter) {
      Commit(input_->text());
      input_.reset();
    } else if (key == Key::kEscape) {
      input_.reset();
    } else {
      input_->HandleInput(event);
    }
    return;
  }
  if (key == Key::kText) {
    if (event.text == "/") {
      input_ = std::make_unique<Editor>("");
    } else if (!hits_.empty() && (event.text == "n" || event.text == "N")) {
      const auto step = event.text == "n" ? 1 : hits_.size() - 1;
      current_ = (current_ + step) % hits_.size();
      follow_ = true;
    }
    return;
  }
  constexpr int kStep = 4;
  switch (key) {
    case Key::kUp:
    case Key::kPageUp:
      top_ -= std::min(top_, key == Key::kUp ? 1 : page_);
      break;
    case Key::kDown:
    case Key::kPageDown:
      top_ = std::min(lines_.size() - page_, top_ + (key == Key::kDown ? 1 : page_));
      break;
    case Key::kHome:
      top_ = 0;
      scroll_ = 0;
      break;
    case Key::kEnd:
      top_ = lines_.size() - page_;
      break;
    case Key::kLeft:
      scroll_ = std::max(0, scroll_ - kStep);
      break;
    case Key::kRight:
      if (more_right_ && scroll_ <= std::numeric_limits<int>::max() - kStep) {
        scroll_ += kStep;
      }
      break;
    default:
      return;
  }
  follow_ = false;
}

Position TextView::DrawSearch(Frame& frame, Size size) const {
  if (!input_ || size.rows <= 0 || size.columns <= 0) {
    return {};
  }
  const std::string_view prompt = size.columns > 8 ? "Find /" : "/";
  return input_->DrawInput(frame, size.rows - 1, size.columns, prompt);
}

}  // namespace antb1::cli::tui
