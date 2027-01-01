#pragma once

#include <cstddef>
#include <span>

namespace antb1::exec {

class ProfileNode;

// Recheck after an operator rejects any candidate ranges during admission.
[[nodiscard]] bool ReducesLongestTask(std::size_t largest, std::size_t target);

struct WorkSplitPlan {
  std::size_t active = 0;
  std::size_t extra = 0;
  std::size_t largest = 0;
  std::size_t mean = 0;
};

// Plan a single wave of work on the query executor. The caller supplies one count per
// weight and owns the boundaries, scratch admission and ordered reduction of each item.
// Empty items get zero tasks. If prefix is nonzero, every item processes up to that
// much work in a common first phase. Only the remaining work can be split.
[[nodiscard]] WorkSplitPlan PlanWorkSplits(std::span<const std::size_t> weights,
                                           std::span<std::size_t> counts, std::size_t workers,
                                           bool pressure, ProfileNode* profile,
                                           std::size_t minimum = 65'536, std::size_t max_splits = 4,
                                           std::size_t prefix = 0);

}  // namespace antb1::exec
