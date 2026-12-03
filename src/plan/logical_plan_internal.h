#pragma once

#include <map>

#include "antb1/plan/logical_plan.h"

namespace antb1::plan {

// Rebind free references while preserving defined column IDs. The caller must
// replace the original subplan when installing the result.
LogicalNodePtr RebindFreeColumns(const LogicalNodePtr& node, std::map<ColumnId, ColumnId> bindings);

}  // namespace antb1::plan
