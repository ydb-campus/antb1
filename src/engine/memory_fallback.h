#pragma once

#include <atomic>
#include <cstddef>
#include <type_traits>

#include "antb1/exec/operator.h"
#include "antb1/plan/logical_plan.h"

namespace antb1::engine {

// Drain finishes or discards the whole result before it is exposed. If the new plan runs out of
// budget (including buffers held by earlier queries), release it and run the original plan once.
// A guarded join order can also reject its intermediate build size.
template <class Run, class Replan = std::nullptr_t>
auto RunWithMemoryFallback(const plan::LogicalPlan& logical, const plan::LogicalPlan& fallback,
                           Run run, Replan replan = nullptr) {
  auto attempt = [&run](const plan::LogicalPlan& chosen) {
    // The backend can refuse an allocation while an operator holds optional state, even with
    // an unlimited query budget. Drop the tree and retry without those allocations.
    std::atomic<bool> used = false;
    auto result = run(chosen, &used);
    if (!result.ok() && result.status().IsOutOfMemory() && used.load(std::memory_order_relaxed)) {
      return run(chosen, nullptr);
    }
    return result;
  };
  auto result = attempt(logical);
  if constexpr (!std::is_null_pointer_v<Replan>) {
    if (!result.ok() && result.status().IsOutOfMemory()) {
      // A replacement consumes the same retry as the saved plan.
      auto replacement = replan();
      // Replanning is optional. On failure keep the saved retry, or
      // return the original execution error if there was no saved plan.
      if (replacement.ok() && replacement->root) {
        return attempt(*replacement);
      }
    }
  }
  if (!result.ok() && fallback.root &&
      (result.status().IsOutOfMemory() || exec::JoinReassociationRejected(result.status()))) {
    return attempt(fallback);
  }
  return result;
}

}  // namespace antb1::engine
