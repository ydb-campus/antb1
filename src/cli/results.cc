#include "results.h"

#include <algorithm>
#include <format>
#include <limits>
#include <utility>

#include "antb1/common/narrow.h"
#include "antb1/common/source_span.h"
#include "antb1/plan/sql_status.h"

#include "cli_internal.h"
#include "grid.h"
#include "history.h"

namespace antb1::cli::tui {

Results::Results() = default;
Results::~Results() = default;
Results::Results(Results&&) noexcept = default;
Results& Results::operator=(Results&&) noexcept = default;

Results::Results(std::string_view sql, bool selection) : sql_(sql), selection_(selection) {}

arrow::Status Results::Execute(engine::Session& session, const std::function<double()>& seconds) {
  const double start = seconds();
  auto result = session.Execute(sql_);
  const double elapsed = seconds() - start;
  if (!result.ok()) {
    return result.status();
  }
  const auto rows = result->table->num_rows();
  const auto columns = result->table->num_columns();
  const auto peak = result->peak_memory;
  ARROW_ASSIGN_OR_RAISE(grid_, Grid::Make(std::move(*result)));
  summary_ = std::format("{} row{}  {} col{}  {:.2f} ms  peak {} B", rows, rows == 1 ? "" : "s",
                         columns, columns == 1 ? "" : "s", elapsed * 1000, peak);
  SetText(KnobDiagnostics(session.knob_report(), false));
  return arrow::Status::OK();
}

void Results::Fail(const arrow::Status& status, std::string_view buffer, std::size_t offset,
                   const plan::KnobReport* report) {
  auto text = std::format("{} error", ErrorKind(status));
  if (const auto detail = plan::GetSqlError(status)) {
    auto span = detail->span();
    span.offset = offset + std::min(span.offset, sql_.size());
    const auto location = ToLineColumn(buffer, span);
    error_line_ = location.line;
    text += std::format(" at line {}, column {}", location.line, location.column);
    const auto start = span.offset - (location.column - 1);
    const auto end = std::min(buffer.find('\n', span.offset), buffer.size());
    const auto prefix = buffer.substr(start, span.offset - start);
    const auto token = buffer.substr(span.offset, std::min(span.length, end - span.offset));
    // SQL columns count bytes. Align the caret with the terminal's escaped, wide text.
    const int before = Clip(prefix, std::numeric_limits<int>::max()).columns;
    const int width = Clip(token, std::numeric_limits<int>::max()).columns;
    text += std::format("\n{}\n{}\n{}{}", status.message(), buffer.substr(start, end - start),
                        std::string(Narrow<std::size_t>(before), ' '),
                        std::string(Narrow<std::size_t>(std::max(1, width)), '^'));
  } else {
    text += "\n" + status.message();
  }
  if (report != nullptr && !report->evaluations.empty()) {
    text += '\n';
    text += KnobDiagnostics(*report, false);
  }
  SetText(std::move(text));
}

void Results::MarkStale() {
  stale_ = true;
  error_line_ = 0;
}

std::string Results::SelectionLabel() const {
  return grid_ && !settings_ ? grid_->SelectionLabel() : std::string{};
}

std::string Results::Title(int width) const {
  std::string title = "Results";
  if (!empty()) {
    if (stale_) {
      title += " [stale]";
    }
    if (grid_ && !lines_.empty()) {
      title += settings_ ? " [D Grid]" : " [D Settings]";
    }
    title += selection_ ? "  Selection  " : "  ";
    title += SqlPreview(sql_, width);
  }
  return title;
}

void Results::SetText(std::string text) {
  text_ = std::move(text);
  lines_.clear();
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

std::string_view Results::Line(std::size_t index) const {
  const auto start = lines_[index];
  const auto end = index + 1 == lines_.size() ? text_.size() : lines_[index + 1];
  auto line = std::string_view(text_).substr(start, end - start);
  if (line.ends_with('\n')) {
    line.remove_suffix(1);
  }
  return line;
}

void Results::Draw(Frame& frame, Position origin, Size area, bool focused) {
  if (area.rows <= 0 || area.columns <= 0) {
    return;
  }
  if (empty()) {
    frame.Put(origin, "F5 Run SQL or selection", Style::kMuted);
    return;
  }
  if (grid_) {
    --area.rows;
    frame.Put({.row = origin.row + area.rows, .column = origin.column}, summary_, Style::kAccent);
    if (area.rows == 0) {
      return;
    }
    if (!settings_) {
      grid_->Draw(frame, origin, area, focused);
      return;
    }
  }
  page_ = std::min(lines_.size(), Narrow<std::size_t>(area.rows));
  top_ = std::min(top_, lines_.size() - page_);
  more_right_ = false;
  for (std::size_t i = 0; i < page_; ++i) {
    auto line = Line(top_ + i);
    const auto skip = SkipColumns(line, scroll_);
    line.remove_prefix(skip.bytes);
    const auto shown = Clip(line, area.columns - skip.padding);
    more_right_ |= shown.bytes < line.size();
    frame.Put({.row = origin.row + Narrow<int>(i), .column = origin.column + skip.padding},
              shown.text, summary_.empty() ? Style::kLiteral : Style::kPlain);
  }
}

std::optional<CellView> Results::Handle(const Event& event) {
  const auto key = event.key;
  if (grid_) {
    if (!lines_.empty() && key == Key::kText && (event.text == "d" || event.text == "D")) {
      settings_ = !settings_;
      return {};
    }
    if (!settings_) {
      if (key == Key::kEnter) {
        return grid_->Inspect();
      }
      grid_->Handle(event);
      return {};
    }
  }
  constexpr int kStep = 4;
  if (empty()) {
    return {};
  }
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
      break;
  }
  return {};
}
}  // namespace antb1::cli::tui
