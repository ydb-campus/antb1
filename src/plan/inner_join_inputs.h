#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <vector>

#include "antb1/plan/logical_plan.h"

#include "join_graph.h"
#include "join_region.h"
#include "join_statistics.h"

namespace antb1::plan {

struct InnerColumn {
  BoundColumn column;
  std::optional<int64_t> domain;
  bool non_null = false;
};

struct InnerInputs {
  std::vector<JoinRelation> relations;      // in region input order
  std::map<ColumnId, InnerColumn> columns;  // indexed by RegionColumn::source
};

// Changing the build order can skip an input or evaluate one formerly skipped.
// Require total inputs and read domain statistics only for the region's keys.
std::optional<InnerInputs> DescribeInnerInputs(const JoinRegion& region, RowEstimates& estimates);

}  // namespace antb1::plan
