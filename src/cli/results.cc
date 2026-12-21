#include "results.h"

#include <algorithm>
#include <format>
#include <limits>
#include <utility>

#include "antb1/common/narrow.h"
#include "antb1/common/source_span.h"
#include "antb1/engine/format.h"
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

arrow::Status Results::Execute(engine::Session& session, Tab tab,
                               const std::function<double()>& seconds, bool addresses) {
  std::string plan;
  switch (tab) {
    case Tab::kResults:
      return Run(session, seconds);
    case Tab::kExplain: {
      ARROW_ASSIGN_OR_RAISE(plan, session.Explain(sql_, nullptr, addresses));
      break;
    }
    case Tab::kPhysical: {
      ARROW_ASSIGN_OR_RAISE(plan, session.ExplainPhysical(sql_));
      break;
    }
    case Tab::kAnalyze: {
      ARROW_ASSIGN_OR_RAISE(auto profile, session.ExplainAnalyze(sql_));
      plan = engine::FormatProfile(profile, engine::ProfileFormat::kText);
      summary_ = "Rows discarded. F5 runs for results";
      break;
    }
  }
  plan += KnobDiagnostics(session.knob_report(), false);
  text_.SetText(std::move(plan));
  return arrow::Status::OK();
}

arrow::Status Results::Run(engine::Session& session, const std::function<double()>& seconds) {
  const double start = seconds();
  auto result = session.Execute(sql_);
  const double elapsed = seconds() - start;
  if (!result.ok()) {
    return result.status();
  }
  const auto peak = result->peak_memory;
  ARROW_ASSIGN_OR_RAISE(grid_, Grid::Make(std::move(*result)));
  const auto rows = grid_->num_rows();
  const int columns = grid_->num_columns();
  summary_ = std::format("{} row{}  {} col{}  {:.2f} ms  peak {} B", rows, rows == 1 ? "" : "s",
                         columns, columns == 1 ? "" : "s", elapsed * 1000, peak);
  text_.SetText(KnobDiagnostics(session.knob_report(), false));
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
  failed_ = true;
  text_.SetText(std::move(text));
}

void Results::MarkStale() {
  stale_ = true;
  error_line_ = 0;
}

bool Results::has_cells() const {
  return showing_grid() && grid_->num_rows() > 0 && grid_->num_columns() > 0;
}

std::string Results::SelectionLabel() const {
  return showing_grid() ? grid_->SelectionLabel() : std::string{};
}

std::string Results::Title(std::string_view name, int width) const {
  std::string title(name);
  if (!empty()) {
    if (stale_) {
      title += " [stale]";
    }
    if (has_settings()) {
      title += settings_ ? " [D Grid]" : " [D Settings]";
    }
    title += selection_ ? "  Selection  " : "  ";
    title += SqlPreview(sql_, width);
  }
  return title;
}

void Results::Draw(Frame& frame, Position origin, Size area, bool focused) {
  if (empty()) {
    return;
  }
  if (!summary_.empty() && area.rows > 0 && area.columns > 0) {
    --area.rows;
    frame.Put({.row = origin.row + area.rows, .column = origin.column}, summary_, Style::kAccent);
  }
  if (showing_grid()) {
    grid_->Draw(frame, origin, area, focused);
  } else {
    text_.Draw(frame, origin, area, failed_ ? Style::kLiteral : Style::kPlain);
  }
}

bool Results::SelectCell(Position at) { return showing_grid() && grid_->SelectCell(at); }

void Results::Scroll(Key direction) {
  if (direction != Key::kUp && direction != Key::kDown) {
    return;
  }
  if (showing_grid()) {
    grid_->Scroll(direction);
  } else if (!searching()) {
    for (int i = 0; i < kWheelLines; ++i) {
      text_.Handle({.key = direction});
    }
  }
}

std::optional<CellView> Results::Handle(const Event& event) {
  if (has_settings() && !searching() && event.key == Key::kText &&
      (event.text == "d" || event.text == "D")) {
    settings_ = !settings_;
  } else if (showing_grid()) {
    if (event.key == Key::kEnter) {
      return grid_->Inspect();
    }
    grid_->Handle(event);
  } else if (!text_.empty()) {
    text_.Handle(event);
  }
  return {};
}
}  // namespace antb1::cli::tui
