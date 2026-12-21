#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "terminal.h"

namespace antb1::engine {
class Session;
}

namespace antb1::plan {
struct KnobReport;
}

namespace antb1::cli::tui {

// Cache the CLI's table text, never an Arrow buffer. See ADR 0047, step 5.
class Results {
 public:
  Results() = default;
  Results(std::string_view sql, bool selection);
  arrow::Status Execute(engine::Session& session, const std::function<double()>& seconds);
  void Fail(const arrow::Status& status, std::string_view buffer, std::size_t offset,
            const plan::KnobReport* report);
  void MarkStale();
  bool empty() const { return lines_.empty(); }
  std::size_t error_line() const { return error_line_; }
  std::string Title(int width) const;
  void Draw(Frame& frame, Position origin, Size area);
  void Handle(Key key);

 private:
  void SetText(std::string text);
  std::string_view Line(std::size_t index) const;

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
