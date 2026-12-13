#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <vector>

#include "antb1/plan/logical_plan.h"

#include "join_graph.h"

namespace antb1::plan {

// A direct alias keeps the producing input and the id that input exposes. Several
// distinct output ids can refer to the same source, even across nested projections.
struct RegionColumn {
  std::size_t input;
  ColumnId source;
};

struct RegionResidual {
  JoinPredicateId predicate;
  // Actual reads only. Zero still denotes a predicate owned by this join. It
  // supplies no crossing edge and must not be dropped or applied at every split.
  JoinMask inputs;
};

// One original operator. The two masks identify its children, not just the columns
// used by its predicates. The immutable node owns the keys, expressions and metadata.
// The two lists correspond positionally to its keys and residuals, respectively.
struct RegionJoin {
  JoinMask left;
  JoinMask right;
  LogicalNodePtr original;
  std::vector<JoinHyperedge> keys;
  std::vector<RegionResidual> residuals;

  [[nodiscard]] const JoinNode& node() const;
};

// Input occurrences are numbered left to right.
// Operators and their predicates are numbered in postorder. Projections are recorded
// inside out at the exact subset where they changed the visible columns.
struct JoinRegion {
  std::vector<LogicalNodePtr> inputs;
  std::map<ColumnId, RegionColumn> columns;
  std::vector<RegionJoin> joins;
  std::map<JoinMask, std::vector<LogicalNodePtr>> projections;
  std::vector<ColumnId> output;

  [[nodiscard]] const RegionColumn& SourceOf(ColumnId id) const;
};

enum class JoinRegionMode { kInner, kDirected };

// The FULL proof in ADR 0044 covers only conjunctions of ordinary equality keys.
[[nodiscard]] bool IsStrictFullJoin(const JoinNode& join);

// Extract one bounded region at root, looking through direct projections.
// Directed mode additionally includes LEFT, SEMI, ordinary ANTI and strict FULL.
// Cross products, guarded joins and other operators remain opaque inputs. In
// particular, crossing a filter needs a proof that changing its evaluation is safe.
// Returns no region for a non-join root, an open or dependent plan, or an oversized
// region. Logical ids must be available, but column positions may still be stale.
std::optional<JoinRegion> ExtractJoinRegion(const LogicalNodePtr& root,
                                            JoinRegionMode mode = JoinRegionMode::kInner);

// Replay the extracted splits and projections over the inputs, each used once.
// The input order is unchanged, so the recorded estimates and demand are still valid.
// As with other logical rewrites, resolve positions once the whole plan is assembled.
LogicalNodePtr RebuildJoinRegion(const JoinRegion& region);

// Exercise the complete round trip, including independent regions below opaque
// boundaries. Leaves the SQL optimizer and its join order unchanged.
LogicalPlan RebuildJoinRegions(const LogicalPlan& plan);

}  // namespace antb1::plan
