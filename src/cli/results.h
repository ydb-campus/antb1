#pragma once

#include <array>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "cell_view.h"
#include "terminal.h"
#include "text_view.h"

namespace antb1::engine {
class Session;
}

namespace antb1::plan {
struct KnobReport;
}

namespace antb1::cli::tui {

class Grid;

enum class Tab { kResults, kExplain, kPhysical, kAnalyze, kDebug };

// One submission per tab. Only the Results tab can own query buffers.
class Results {
 public:
  Results();
  ~Results();
  Results(Results&&) noexcept;
  Results& operator=(Results&&) noexcept;
  Results(std::string_view sql, bool selection);
  arrow::Status Execute(engine::Session& session, Tab tab, const std::function<double()>& seconds,
                        bool addresses);
  void Fail(const arrow::Status& status, std::string_view buffer, std::size_t offset,
            const plan::KnobReport* report);
  void MarkStale();
  bool empty() const { return !grid_ && text_.empty(); }
  bool showing_grid() const { return grid_ && !settings_; }
  bool has_cells() const;
  bool has_settings() const { return grid_ && !text_.empty(); }
  bool searching() const { return text_.searching(); }
  Position DrawSearch(Frame& frame, Size size) const { return text_.DrawSearch(frame, size); }
  std::size_t error_line() const { return error_line_; }
  std::string Title(Tab tab, std::string_view name, int width) const;
  std::string SelectionLabel() const;
  void Draw(Frame& frame, Position origin, Size area, bool focused = false);
  std::optional<CellView> Handle(const Event& event);
  bool SelectCell(Position at);
  void Scroll(Key direction);

 private:
  arrow::Status Run(engine::Session& session, const std::function<double()>& seconds);

  std::unique_ptr<Grid> grid_;
  bool settings_ = false;
  std::string sql_;
  bool selection_ = false;
  bool stale_ = false;
  std::size_t error_line_ = 0;
  std::string summary_;
  std::array<std::string, 3> totals_;  // Full, compact and narrow Analyze headings.
  TextView text_;
  bool failed_ = false;
};
}  // namespace antb1::cli::tui
