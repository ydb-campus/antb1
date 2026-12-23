#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "antb1/common/knobs.h"

#include "debug_history.h"
#include "terminal.h"

namespace antb1::engine {
class Session;
}

namespace antb1::cli::tui {

// Keep edits separate from the active session until the paused planner unwinds.
class DebugKnobs {
 public:
  DebugKnobs(const std::vector<std::string>& knobs, bool strict,
             const std::vector<DebugTarget>& targets);
  bool Handle(const Event& event);
  bool save_requested() const { return save_requested_; }
  void Draw(Frame& frame, Size size);
  bool Save(engine::Session& session);

 private:
  struct Row {
    const KnobDescriptor* knob = nullptr;  // Null for --knobs-strict.
    std::string selector;
    std::string label;
    std::size_t choice = 0;  // Unset, then the descriptor's domain in order.
    std::size_t initial = 0;
    std::string_view Value() const;
  };
  void Cycle(bool reverse);
  void Mouse(const Event& event);

  std::vector<Row> rows_;
  std::vector<std::size_t> order_;  // Preserve the order of existing --set arguments.
  std::size_t selected_ = 0;
  std::size_t top_ = 0;
  std::size_t page_ = 1;
  int value_column_ = 0;
  std::size_t selector_offset_ = 0;
  std::size_t selector_page_ = 0;
  bool save_requested_ = false;
  std::string error_;
};

}  // namespace antb1::cli::tui
