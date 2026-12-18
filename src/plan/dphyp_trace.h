#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "antb1/plan/planner_trace.h"

#include "dphyp.h"
#include "join_graph.h"
#include "join_region.h"

namespace antb1::plan {

// Masks are local to a region. Use the same numbering as the search, *after*
// inner inputs have been renumbered. A self-join has a vertex for each input.
inline void TraceDPhypInputs(PlannerTrace& trace, const JoinRegion& region,
                             std::span<const JoinRelation> inputs, const DPhypLimits& limits,
                             int64_t ratio, std::string_view strategy) {
  trace.Decision("dphyp", "enumerator", TraceOutcome::kApplied, strategy,
                 {{"max_work", limits.max_work},
                  {"max_entries", limits.max_entries},
                  {"max_vertices", kSearchRelations},
                  {"memory_limit", limits.memory_limit.value_or(-1)},
                  {"batch_size", limits.batch_size},
                  {"build_side_ratio", ratio}});
  if (!trace.WantsSearch() || !trace.WantsDecision("vertex")) {
    return;
  }
  for (std::size_t i = 0; i < inputs.size(); ++i) {
    trace.Search("dphyp", "vertex", TraceOutcome::kApplied, "input",
                 {{"mask", JoinVertex(i)},
                  {"node_id", trace.NodeId(region.inputs[i])},
                  {"rows", inputs[i].rows.value_or(-1)}});
  }
}

// Discovery can reach a split even when a child has no legal plan.
inline void TraceMissingChild(PlannerTrace* trace, JoinMask left, JoinMask right, bool missing_left,
                              bool missing_right) {
  if (trace != nullptr) {
    trace->Search("dphyp", "split", TraceOutcome::kRejected, "unsolved_child",
                  {{"left", left},
                   {"right", right},
                   {"missing_left", missing_left},
                   {"missing_right", missing_right}});
  }
}

}  // namespace antb1::plan
