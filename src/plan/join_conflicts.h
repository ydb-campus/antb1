#pragma once

#include <cstddef>
#include <span>
#include <vector>

#include "join_graph.h"
#include "join_region.h"

namespace antb1::plan {

class PlannerTrace;

// If a proposed result contains any vertex of trigger it must contain all of required.
struct JoinConflict {
  JoinMask trigger;
  JoinMask required;
};

struct JoinEligibility {
  JoinMask left;
  JoinMask right;
  bool fixed_right = false;
  // For ONE-ROW, any one of these nonempty probes can stand in for left.
  std::vector<JoinMask> anchors;
  std::vector<JoinConflict> conflicts;

  [[nodiscard]] std::span<const JoinMask> LeftEndpoints() const {
    if (anchors.empty()) {
      return {&left, 1};
    }
    return anchors;
  }

  // Directional even for INNER and FULL. The caller considers the reverse orientation
  // where commutation is legal and checks operator ownership and visible columns.
  [[nodiscard]] bool Applies(JoinMask a, JoinMask b, std::size_t index = 0,
                             PlannerTrace* trace = nullptr) const;
};

// CD-C for the relational core and the lookup and scalar extensions (ADR 0044).
// The result is in region.joins order. Each operator keeps its complete bundle of predicates.
[[nodiscard]] std::vector<JoinEligibility> DetectJoinConflicts(const JoinRegion& region,
                                                               PlannerTrace* trace = nullptr);

}  // namespace antb1::plan
