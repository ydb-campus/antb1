#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include "antb1/plan/join_search_reason.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/plan_options.h"

#include "dphyp.h"
#include "join_region.h"
#include "join_statistics.h"

namespace antb1::plan {

struct InnerJoinResult {
  LogicalNodePtr root;
  std::optional<DPhypStatus> search;                  // absent if the region was ineligible
  JoinSearchReason reason = JoinSearchReason::kNone;  // ineligibility before enumeration
  std::size_t hyperedges = 0;  // includes inferred keys and connecting residuals
  int64_t input_cost = -1;
  int64_t best_cost = -1;
  int64_t input_peak_bytes = -1;
  int64_t best_peak_bytes = -1;
  std::size_t inferred_keys = 0;
  std::size_t pairs = 0;
  std::size_t work = 0;
  std::size_t entries = 0;
};

// For a maximal region already classified by the optimizer as all INNER.
[[nodiscard]] InnerJoinResult SearchInnerRegion(const LogicalNodePtr& root, JoinRegion& region,
                                                RowEstimates& estimates, int64_t build_side_ratio,
                                                DPhypLimits limits, PlannerTrace* trace = nullptr);

// Search one closed inner region (ADR 0044, J4). The caller must allow reordering
// at this boundary, including the order of its output rows. Prefer plans within the memory
// budget, then lower work. Preserve root on a tie. A replacement has the same output ids and fresh
// positions.
[[nodiscard]] InnerJoinResult SearchInnerJoins(const LogicalNodePtr& root, RowEstimates& estimates,
                                               int64_t build_side_ratio = kBuildSideRatio,
                                               DPhypLimits limits = {});

}  // namespace antb1::plan
