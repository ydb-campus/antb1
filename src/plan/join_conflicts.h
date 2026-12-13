#pragma once

#include <vector>

#include "join_graph.h"
#include "join_region.h"

namespace antb1::plan {

// If a proposed result contains any vertex of trigger it must contain all of required.
struct JoinConflict {
  JoinMask trigger;
  JoinMask required;
};

struct JoinEligibility {
  JoinMask left;
  JoinMask right;
  std::vector<JoinConflict> conflicts;

  // Directional even for INNER and FULL. The caller considers the reverse orientation
  // where commutation is legal and checks operator ownership and visible columns.
  [[nodiscard]] bool Applies(JoinMask a, JoinMask b) const;
};

// CD-C for the relational core and the MARK and NULL-aware extensions (ADR 0044).
// The result is in region.joins order. Each operator keeps its complete bundle of predicates.
[[nodiscard]] std::vector<JoinEligibility> DetectJoinConflicts(const JoinRegion& region);

}  // namespace antb1::plan
