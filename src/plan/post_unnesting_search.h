#pragma once

#include <set>

#include "antb1/plan/logical_plan.h"
#include "antb1/plan/plan_options.h"

#include "dphyp.h"
#include "join_statistics.h"

namespace antb1::plan {

// Search maximal safe regions after unnesting. Use the existing tree for
// ties or exhausted budgets. Protected producers are opaque on sharing retries.
LogicalNodePtr SearchJoinRegions(const LogicalNodePtr& root, RowEstimates& estimates,
                                 const BindOptions& options,
                                 const std::set<const LogicalNode*>& preserve,
                                 DPhypLimits limits = {});

}  // namespace antb1::plan
