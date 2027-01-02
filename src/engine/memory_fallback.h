#pragma once

#include <atomic>
#include <cstddef>
#include <string_view>
#include <type_traits>

#include "antb1/exec/operator.h"
#include "antb1/plan/knob_bindings.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/optimizer.h"
#include "antb1/plan/planner_trace.h"

namespace antb1::engine {

// Each non-null flag permits a choice and records whether this run used it.
struct MemoryRetryFlags {
  std::atomic<bool>* speculative = nullptr;
  std::atomic<bool>* hashed_bitmap = nullptr;
  std::atomic<bool>* unused_key_filter = nullptr;
  std::atomic<bool>* union_range_filter = nullptr;
};

// Drain finishes or discards the whole result before it is exposed. If the new plan runs out of
// budget (including buffers held by earlier queries), release it before each retry.
// A guarded join order can also reject its intermediate build size.
template <class Run, class Replan = std::nullptr_t>
auto RunWithMemoryFallback(const plan::LogicalPlan& logical, const plan::LogicalPlan& fallback,
                           Run run, Replan replan = nullptr, plan::PlannerTrace* trace = nullptr,
                           plan::KnobContext* knobs = nullptr) {
  using plan::TraceOutcome;
  const auto execute = [&](const plan::LogicalPlan& chosen, MemoryRetryFlags flags) {
    if (trace != nullptr) {
      trace->BeginRun();
      trace->Summary("execution", "mode", TraceOutcome::kApplied,
                     flags.speculative != nullptr ? "speculative" : "conservative",
                     {{"node_id", trace->RunRootId(chosen.root)}});
    }
    auto result = run(chosen, flags);
    if (trace != nullptr) {
      if (result.ok()) {
        trace->Summary("execution", "run", TraceOutcome::kApplied, "completed");
      } else {
        const auto& status = result.status();
        std::string_view reason = "error";
        if (status.IsOutOfMemory()) {
          reason = "out_of_memory";
        } else if (exec::JoinReassociationRejected(status)) {
          reason = "join_guard";
        }
        trace->Summary("execution", "run", TraceOutcome::kFailed, reason);
      }
      trace->EndRun();
    }
    return result;
  };
  auto attempt = [&](const plan::LogicalPlan& chosen) {
    // The backend can refuse an allocation while an operator holds optional state, even with
    // an unlimited query budget. Drop the tree and retry without those allocations.
    std::atomic<bool> used = false;
    std::atomic<bool> bitmap = false;
    std::atomic<bool> omitted = false;
    std::atomic<bool> union_range = false;
    auto result = execute(chosen, {.speculative = &used,
                                   .hashed_bitmap = &bitmap,
                                   .unused_key_filter = &omitted,
                                   .union_range_filter = &union_range});
    // A dense UNION probe can cost more memory than plain decoding when most rows
    // survive. Retry with the same build footprint and keep skipping disjoint parts.
    if (!result.ok() && result.status().IsOutOfMemory() &&
        union_range.load(std::memory_order_relaxed)) {
      if (trace != nullptr) {
        trace->Summary("execution", "retry", TraceOutcome::kApplied, "disable_union_range_filter");
      }
      used.store(false, std::memory_order_relaxed);
      bitmap.store(false, std::memory_order_relaxed);
      omitted.store(false, std::memory_order_relaxed);
      result = execute(
          chosen, {.speculative = &used, .hashed_bitmap = &bitmap, .unused_key_filter = &omitted});
    }
    // Saving a serial filter can let a later build retain optional exact keys. Restore
    // just that filter first: the previous plan may depend on range-only pruning elsewhere.
    if (!result.ok() && result.status().IsOutOfMemory() &&
        omitted.load(std::memory_order_relaxed)) {
      if (trace != nullptr) {
        trace->Summary("execution", "retry", TraceOutcome::kApplied, "restore_unused_key_filter");
      }
      used.store(false, std::memory_order_relaxed);
      bitmap.store(false, std::memory_order_relaxed);
      result = execute(chosen, {.speculative = &used, .hashed_bitmap = &bitmap});
    }
    // Disabling all speculation also restores Bloom allocations for range-only
    // builds. First try the original memory footprint with only the bitmap removed.
    if (!result.ok() && result.status().IsOutOfMemory() && bitmap.load(std::memory_order_relaxed)) {
      if (trace != nullptr) {
        trace->Summary("execution", "retry", TraceOutcome::kApplied, "disable_hashed_bitmap");
      }
      used.store(false, std::memory_order_relaxed);
      result = execute(chosen, {.speculative = &used});
    }
    if (!result.ok() && result.status().IsOutOfMemory() && used.load(std::memory_order_relaxed)) {
      if (trace != nullptr) {
        trace->Summary("execution", "retry", TraceOutcome::kApplied, "disable_speculation");
      }
      return execute(chosen, {});
    }
    return result;
  };
  auto result = attempt(logical);
  if (!result.ok() && result.status().IsOutOfMemory() && fallback.root) {
    // Computing predicates on unmatched lookup rows can need temporary string buffers.
    // Try the same build without them before reverting to a possibly larger build.
    if (auto retry = plan::RetryWithoutLookupPrefix(logical, fallback); retry.root) {
      if (trace != nullptr) {
        trace->Summary("execution", "retry", TraceOutcome::kApplied, "without_lookup_prefix");
      }
      result = attempt(retry);
    }
  }
  if constexpr (!std::is_null_pointer_v<Replan>) {
    if (!result.ok() && result.status().IsOutOfMemory()) {
      // A replacement consumes the same retry as the saved plan.
      if (trace != nullptr) {
        trace->BeginReplan();
      }
      // A fresh bind has a new attempt. A failed or declined replan leaves the saved
      // tree with its original attempt and keeps discarded decisions in the report.
      const auto original = knobs == nullptr ? 0U : knobs->attempt;
      if (knobs != nullptr) {
        ++knobs->attempt;
      }
      auto replacement = replan();
      if (trace != nullptr) {
        trace->EndReplan(replacement.ok() && replacement->root != nullptr);
      }
      if (knobs != nullptr && (!replacement.ok() || !replacement->root)) {
        knobs->attempt = original;
        // Two selectors can first collide on the replacement. A saved tree cannot make
        // a malformed request valid.
        if (knobs->report.usage_error && !replacement.ok()) {
          return decltype(result)(replacement.status());
        }
      }
      // Stopping the planner also stops the saved retry.
      if (replacement.status().IsCancelled()) {
        return decltype(result)(replacement.status());
      }
      // Replanning is optional. On failure keep the saved retry, or
      // return the original execution error if there was no saved plan.
      if (replacement.ok() && replacement->root) {
        if (trace != nullptr) {
          trace->Summary("execution", "retry", TraceOutcome::kApplied, "dpccp_replan");
        }
        return attempt(*replacement);
      }
      if (trace != nullptr) {
        trace->Summary("execution", "replan",
                       replacement.ok() ? TraceOutcome::kSkipped : TraceOutcome::kFailed,
                       replacement.ok() ? "ineligible" : "replan_error");
      }
    }
  }
  if (!result.ok() && fallback.root &&
      (result.status().IsOutOfMemory() || exec::JoinReassociationRejected(result.status()))) {
    if (trace != nullptr) {
      trace->Summary("execution", "retry", TraceOutcome::kApplied, "saved_plan");
    }
    return attempt(fallback);
  }
  return result;
}

}  // namespace antb1::engine
