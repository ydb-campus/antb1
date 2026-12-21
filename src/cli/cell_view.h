#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "terminal.h"

namespace antb1::cli::tui {

class CellView {
 public:
  CellView(std::string title, std::optional<std::string> value);
  void Draw(Frame& frame, Size size);
  void Handle(Key key);

 private:
  Label Line(std::size_t offset) const;
  void IndexLine();
  void MoveTo(std::size_t row);
  std::size_t FirstByte() const;

  std::string title_;
  bool null_;
  std::string value_;
  int width_ = 0;
  std::size_t page_ = 1;
  std::size_t top_ = 0;
  // Sparse byte offsets into the original value. Only index up to the furthest page visited.
  std::vector<std::size_t> offsets_;
  std::size_t indexed_bytes_ = 0;
  std::size_t indexed_rows_ = 0;
};

}  // namespace antb1::cli::tui
