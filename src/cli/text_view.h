#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "editor.h"
#include "terminal.h"

namespace antb1::cli::tui {

// Sorted, non-overlapping byte ranges [begin, end) in the original text.
// Each range stays on one line and starts and ends at character boundaries.
struct TextSpan {
  std::size_t begin;
  std::size_t end;
  Style style;
};

// Each tab owns its text, viewport and last committed search. All offsets are
// byte positions in text_, except scroll_ which counts terminal columns.
class TextView {
 public:
  void SetText(std::string text, std::vector<TextSpan> spans = {});
  bool empty() const { return lines_.empty(); }
  void Draw(Frame& frame, Position origin, Size area, Style style = Style::kPlain);
  void Handle(const Event& event);
  bool searching() const { return input_ != nullptr; }
  Position DrawSearch(Frame& frame, Size size) const;

 private:
  std::string_view Line(std::size_t row) const;
  void Commit(std::string_view query);
  void Reveal(int width);
  void Highlight(Frame& frame, Position at, std::size_t start, std::size_t end) const;

  std::string text_;
  std::vector<TextSpan> spans_;
  std::vector<std::size_t> lines_;
  std::size_t top_ = 0;
  std::size_t page_ = 1;
  int scroll_ = 0;
  bool more_right_ = false;
  std::unique_ptr<Editor> input_;
  std::string query_;
  std::vector<std::size_t> hits_;
  std::size_t current_ = 0;
  bool follow_ = false;
};

}  // namespace antb1::cli::tui
