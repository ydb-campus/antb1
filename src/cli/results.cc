#include "results.h"

#include <algorithm>
#include <format>
#include <limits>
#include <utility>
#include <vector>

#include "antb1/common/narrow.h"
#include "antb1/common/source_span.h"
#include "antb1/engine/format.h"
#include "antb1/plan/sql_status.h"

#include "cli_internal.h"
#include "grid.h"
#include "history.h"

namespace antb1::cli::tui {
namespace {

// Keep the formatter's exact Total line when it fits. Shorter labels use the
// original counters, so resizing never has to parse rounded values or rerun SQL.
std::array<std::string, 4> TakeTotals(const Json& document, std::string& plan,
                                      std::string& split_summary) {
  const auto begin = document.at("output").text().size() + 1;
  const auto end = plan.find('\n', begin);
  auto total = plan.substr(begin, end - begin);
  plan.erase(begin, end - begin + 1);
  const auto time = CompactDuration(document.at("time_ns").integer());
  const auto& cpu_time = document.at("cpu_time_ns");
  const auto cpu = cpu_time.is_null() ? "n/a" : CompactDuration(cpu_time.integer());
  const auto rows = document.at("rows").integer();
  const auto memory = CompactBytes(document.at("peak_memory_bytes").integer());
  const auto threads = document.at("threads").integer();
  const auto counts = std::format("{} row{}  peak {}  {} thread{}", rows, rows == 1 ? "" : "s",
                                  memory, threads, threads == 1 ? "" : "s");
  split_summary = std::format("Rows discarded. F5  CPU {}", cpu);
  return {std::move(total), std::format("Total: {}  CPU {}  {}", time, cpu, counts),
          std::format("Total: {}  {}", time, counts),
          std::format("Total: {} {}r {} {}t", time, CompactCount(rows), memory, threads)};
}

// Highlight the same plain text as the one-shot CLI. Each operator occupies
// one line after Output. Only Analyze appends a final block of measured stats.
std::vector<TextSpan> PlanColors(std::string_view text, bool analyze) {
  std::vector<TextSpan> spans;
  std::size_t offset = 0;
  while (offset < text.size()) {
    const auto end = std::min(text.find('\n', offset), text.size());
    const auto line = text.substr(offset, end - offset);
    const auto paint = [&](std::size_t first, std::size_t last, Style style) {
      if (first < last) {
        spans.push_back({.begin = offset + first, .end = offset + last, .style = style});
      }
    };
    const auto name = line.find_first_not_of(" │├└─");
    const auto detail = std::min(line.find(' ', name), line.size());
    const auto stats =
        analyze && offset != 0 ? std::min(line.rfind("  [rows="), line.size()) : line.size();
    paint(0, std::min(name, line.size()), Style::kMuted);
    paint(name, detail, Style::kOperator);
    paint(detail + 1, stats, Style::kIdentifier);
    paint(stats + 2, line.size(), Style::kStats);
    offset = end + 1;
  }
  return spans;
}
}  // namespace

Results::Results() = default;
Results::~Results() = default;
Results::Results(Results&&) noexcept = default;
Results& Results::operator=(Results&&) noexcept = default;

Results::Results(std::string_view sql, bool selection) : sql_(sql), selection_(selection) {}

arrow::Status Results::Execute(engine::Session& session, Tab tab,
                               const std::function<double()>& seconds, bool addresses) {
  auto mode = engine::ExplainMode::kLogical;
  switch (tab) {
    case Tab::kResults:
      return Run(session, seconds);
    case Tab::kExplain:
      break;
    case Tab::kPhysical:
      mode = engine::ExplainMode::kPhysical;
      break;
    case Tab::kAnalyze:
      mode = engine::ExplainMode::kAnalyze;
      break;
    case Tab::kDebug:
      return arrow::Status::Invalid("debugging requires an interactive workspace");
  }
  ARROW_ASSIGN_OR_RAISE(
      auto document, session.ExplainJson(sql_, mode, nullptr, tab == Tab::kExplain && addresses));
  auto plan = engine::FormatPlan(document);
  if (tab == Tab::kAnalyze) {
    totals_ = TakeTotals(document, plan, split_summary_);
    summary_ = "Rows discarded. F5 runs for results";
  }
  auto spans = PlanColors(plan, tab == Tab::kAnalyze);
  plan += KnobDiagnostics(session.knob_report(), false);
  text_.SetText(std::move(plan), std::move(spans));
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

std::string Results::LayoutTitle(Tab tab, std::string_view name, int width) {
  std::string title(name);
  if (!empty()) {
    if (stale_) {
      title += " [stale]";
    }
    if (has_settings()) {
      title += settings_ ? " [D Grid]" : " [D Settings]";
    }
    if (selection_) {
      title += "  Selection";
    }
    if (tab == Tab::kResults) {
      title += "  " + SqlPreview(sql_, width);
    } else if (tab == Tab::kAnalyze && !failed_) {
      title += "  ";
      for (std::size_t i = 0; i < totals_.size(); ++i) {
        const auto& total = totals_[i];
        if (Narrow<int>(title.size() + total.size()) <= width) {
          split_totals_ = i >= 2;
          return title + total;
        }
      }
      // Move CPU to the pinned summary and keep the stale marker at minimum width.
      split_totals_ = true;
      constexpr std::string_view kLabel = "Total: ";
      title = std::format("{}{} Σ {}", name, stale_ ? "*" : "",
                          std::string_view(totals_.back()).substr(kLabel.size()));
    }
  }
  return title;
}

void Results::Draw(Frame& frame, Position origin, Size area, bool focused) {
  if (empty()) {
    return;
  }
  if (!summary_.empty() && area.rows > 0 && area.columns > 0) {
    --area.rows;
    frame.Put({.row = origin.row + area.rows, .column = origin.column},
              split_totals_ ? split_summary_ : summary_, Style::kAccent);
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
