#pragma once

#include <cstdint>
#include <set>
#include <span>

#include "antb1/plan/logical_plan.h"
#include "antb1/plan/plan_options.h"

#include "dphyp.h"
#include "join_statistics.h"

namespace antb1::plan {

// A build-side change can reorder the rows and partial sums seen by an aggregate.
bool CanReorderGroups(std::span<const BoundColumn> keys, std::span<const AggregateCall> calls);

// The statement planner can supply the final DPccp order under an
// outermost slice. Share the statement's footer estimates across binding
// and join search. Standalone Optimize starts with a fresh cache.
enum class SliceOrder : std::uint8_t { kNone, kProvisional, kBound, kRefined };
arrow::Result<LogicalPlan> OptimizeBoundPlan(const LogicalPlan& plan, const BindOptions& options,
                                             LogicalPlan* memory_fallback,
                                             RowEstimates& join_estimates,
                                             SliceOrder slice = SliceOrder::kNone);

// Read component markers on the current tree, after any branch pruning.
bool HasJoinOrder(const LogicalNodePtr& node, JoinOrderSource source);

// Search maximal safe regions after unnesting. Use the existing tree for
// ties or exhausted budgets. Protected producers are opaque on sharing retries.
// As with other rewrites, read columns by id until Optimize resolves positions.
LogicalNodePtr SearchJoinRegions(const LogicalNodePtr& root, RowEstimates& estimates,
                                 const BindOptions& options,
                                 const std::set<const LogicalNode*>& preserve,
                                 DPhypLimits limits = {});

}  // namespace antb1::plan
