#pragma once

#include <cstddef>
#include <deque>
#include <optional>
#include <string>
#include <string_view>

#include "terminal.h"

namespace antb1::cli::tui {

// A single line of SQL for the history list or the Results heading.
std::string SqlPreview(std::string_view sql, int width);

// Each entry holds exactly the bytes submitted, including a selection or failed query.
class History {
 public:
  void Record(std::string_view sql);
  void Open();
  bool active() const { return active_; }
  void Click(int row);
  void Scroll(Key direction);
  std::optional<std::string> Handle(Key key);
  void Draw(Frame& frame, Size size);

 private:
  std::deque<std::string> entries_;
  bool active_ = false;
  std::size_t selected_ = 0;
  std::size_t top_ = 0;
  std::size_t page_ = 1;
};

}  // namespace antb1::cli::tui
