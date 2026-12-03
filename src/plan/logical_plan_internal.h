#pragma once

#include <map>

#include "antb1/plan/logical_plan.h"

namespace antb1::plan {

// Rebind free references while preserving defined column IDs. The caller must
// replace the original subplan when installing the result.
LogicalNodePtr RebindFreeColumns(const LogicalNodePtr& node, std::map<ColumnId, ColumnId> bindings);

bool IsUnionRooted(const LogicalNode& node);

// Free references with the types and names carried by their reads.
std::vector<BoundColumn> DescribeFreeVariables(const LogicalNode& node);

}  // namespace antb1::plan
