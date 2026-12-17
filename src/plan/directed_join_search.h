#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include "antb1/plan/join_search_reason.h"
#include "antb1/plan/logical_plan.h"

#include "dphyp.h"
#include "join_region.h"
#include "join_statistics.h"

namespace antb1::plan {

struct DirectedJoinResult {
  LogicalNodePtr root;
  std::optional<DPhypStatus> search;                  // absent for an ineligible region
  JoinSearchReason reason = JoinSearchReason::kNone;  // ineligibility before enumeration
  std::size_t hyperedges = 0;                         // includes alternative anchors for ONE-ROW
  int64_t input_cost = -1;
  int64_t best_cost = -1;
  int64_t input_peak_bytes = -1;
  int64_t best_peak_bytes = -1;
  std::size_t pairs = 0;
  std::size_t work = 0;
  std::size_t entries = 0;
  std::size_t complete_orders = 0;  // legal root combinations, including orientations
};

// For a maximal region already classified by the optimizer as mixed or directed.
[[nodiscard]] DirectedJoinResult SearchDirectedRegion(const LogicalNodePtr& root,
                                                      const JoinRegion& region,
                                                      RowEstimates& estimates,
                                                      int64_t build_side_ratio, DPhypLimits limits,
                                                      PlannerTrace* trace = nullptr);

// Search one closed, order-insensitive region containing LEFT, SEMI, ANTI, strict FULL,
// MARK, a NULL-aware lookup or a proven scalar join (ADR 0044, J5-J8).
// Each operator keeps its conditions together.
// Pure inner regions have a separate search with equality inference (J4).
[[nodiscard]] DirectedJoinResult SearchDirectedJoins(const LogicalNodePtr& root,
                                                     RowEstimates& estimates,
                                                     int64_t build_side_ratio = kBuildSideRatio,
                                                     DPhypLimits limits = {});

}  // namespace antb1::plan
