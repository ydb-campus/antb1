#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "cell_view.h"
#include "terminal.h"

namespace antb1::engine {
class Session;
}

namespace antb1::plan {
struct KnobReport;
}

namespace antb1::cli::tui {

class Grid;

// Grid owns the query buffers. Only errors and setting diagnostics use the text pager.
class Results {
 public:
  Results();
  ~Results();
  Results(Results&&) noexcept;
  Results& operator=(Results&&) noexcept;
  Results(std::string_view sql, bool selection);
  arrow::Status Execute(engine::Session& session, const std::function<double()>& seconds);
  void Fail(const arrow::Status& status, std::string_view buffer, std::size_t offset,
            const plan::KnobReport* report);
  void MarkStale();
  bool empty() const { return !grid_ && lines_.empty(); }
  std::size_t error_line() const { return error_line_; }
  std::string Title(int width) const;
  std::string SelectionLabel() const;
  void Draw(Frame& frame, Position origin, Size area, bool focused = false);
  std::optional<CellView> Handle(const Event& event);

 private:
  void SetText(std::string text);
  std::string_view Line(std::size_t index) const;

  std::unique_ptr<Grid> grid_;
  bool settings_ = false;
  std::string sql_;
  bool selection_ = false;
  bool stale_ = false;
  std::size_t error_line_ = 0;
  std::string summary_;
  std::string text_;
  std::vector<std::size_t> lines_;
  std::size_t top_ = 0;
  std::size_t page_ = 1;
  int scroll_ = 0;
  bool more_right_ = false;
};
}  // namespace antb1::cli::tui
