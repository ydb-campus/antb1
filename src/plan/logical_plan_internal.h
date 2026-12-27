#pragma once

#include <map>

#include "antb1/plan/logical_plan.h"

namespace antb1::plan {

constexpr bool IsPlainCount(const AggregateCall& call) {
  return call.kind == AggKind::kCountStar || call.kind == AggKind::kCount;
}

// A projection of column references only, including aliases and repeated reads.
const ProjectNode* DirectProject(const LogicalNodePtr& node);

// Check the ids of a complete logical subtree without requiring current indices.
// When supplied, the result schema must also match the root's output ids in order.
bool HasResolvableColumns(const LogicalNodePtr& root,
                          const std::vector<OutputColumn>* output = nullptr);

// Verify both column identities and their current indices in one pass, without
// requiring a result schema for this subtree.
[[nodiscard]] bool HasResolvedPositions(const LogicalNodePtr& root);

// Rebind free references while preserving defined column IDs. The caller must
// replace the original subplan when installing the result.
LogicalNodePtr RebindFreeColumns(const LogicalNodePtr& node, std::map<ColumnId, ColumnId> bindings);

// Free references with the types and names carried by their reads.
std::vector<BoundColumn> DescribeFreeVariables(const LogicalNode& node);

}  // namespace antb1::plan
