#pragma once

#include <memory>

#include <arrow/result.h>

#include "antb1/exec/operator.h"
#include "antb1/plan/logical_plan.h"

namespace antb1::plan {
class PlannerTrace;
}  // namespace antb1::plan

namespace antb1::exec {

// Pass the recorder only during synchronous planning. Operators retain the function
// pointer for retries, but never the borrowed recorder.

using DimensionPlanBuilder = arrow::Result<std::unique_ptr<Operator>> (*)(const plan::LogicalPlan&,
                                                                          ProfileNode*,
                                                                          plan::PlannerTrace*);

// The candidate reads the dimension keys of this execution before it can commit to the late join.
// The original plan supplies the output schema and runs if the proof or candidate fails.
// build_original may recover sharing specific to the original tree. The schema probe and
// the independent retry of the deferred tree always use build.
arrow::Result<std::unique_ptr<Operator>> MakeDeferredDimensionJoin(
    plan::LogicalPlan fast, plan::LogicalPlan original, ProfileNode* profile,
    DimensionPlanBuilder build, DimensionPlanBuilder build_fast = nullptr,
    plan::PlannerTrace* trace = nullptr, DimensionPlanBuilder build_original = nullptr);

enum class SharedPlanGuard { kNone, kGroupPartitions, kJoinedInput, kParallelReaders };

// An empty combined inner join need not have read both original inputs. Verify the sorted
// attempt and its scans before returning any rows; otherwise retry the independent groups.
arrow::Result<std::unique_ptr<Operator>> MakeGuardedSharedGroups(
    const plan::LogicalPlan& plan, ProfileNode* profile, DimensionPlanBuilder independent,
    DimensionPlanBuilder combined, SharedPlanGuard guard = SharedPlanGuard::kGroupPartitions,
    bool require_unique_order = false, plan::PlannerTrace* trace = nullptr);

}  // namespace antb1::exec
