#pragma once

#include <cstddef>
#include <limits>
#include <map>
#include <optional>
#include <vector>

#include "antb1/plan/join_search_reason.h"
#include "antb1/plan/logical_plan.h"

#include "join_graph.h"

namespace antb1::plan {

class PlannerTrace;

// Visibility has separate bits for input occurrences and marks produced by joins.
// Only input occurrences are vertices in the DPhyp graph.
constexpr JoinMask MarkBit(std::size_t op) {
  static_assert(2 * kSearchRelations <= std::numeric_limits<JoinMask>::digits);
  return JoinVertex(op) << kSearchRelations;
}

// Direct aliases preserve the original source ID and producer, even across
// nested projections. A mark belongs to its operator, never to its build scan.
struct RegionColumn {
  std::size_t producer;  // index into inputs, or into joins for a mark
  ColumnId source;
  bool is_mark = false;

  [[nodiscard]] JoinMask Visibility() const {
    return is_mark ? MarkBit(producer) : JoinVertex(producer);
  }
};

struct RegionResidual {
  JoinPredicateId predicate;
  // Graph dependencies and the values actually read. A constant still belongs
  // to this join even though it supplies no crossing edge.
  JoinMask inputs;
  JoinMask reads;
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
[[nodiscard]] bool GuardedJoin(const JoinNode& join);
// A rejected child join is opaque during extraction. Use the same reason
// if the caller subsequently declines the region because of that input.
[[nodiscard]] JoinSearchReason JoinRegionRejection(const JoinNode& join, JoinRegionMode mode);

// Extract one bounded region at root, looking through direct projections.
// Directed mode also includes LEFT, SEMI, ANTI, strict FULL, MARK and the
// NULL-aware variants of MARK and ANTI, plus SINGLE and ONE-ROW candidates.
// Cross products, guarded joins and other operators remain opaque inputs. In
// particular, crossing a filter needs a proof that changing its evaluation is safe.
// Returns no region for a non-join root, an open or dependent plan, or an oversized
// region. Logical ids must be available, but column positions may still be stale.
std::optional<JoinRegion> ExtractJoinRegion(const LogicalNodePtr& root,
                                            JoinRegionMode mode = JoinRegionMode::kInner,
                                            bool* oversized = nullptr,
                                            JoinSearchReason* reason = nullptr,
                                            PlannerTrace* trace = nullptr);

// Replay the extracted splits and projections over the inputs, each used once.
// The input order is unchanged, so the recorded estimates and demand are still valid.
// As with other logical rewrites, resolve positions once the whole plan is assembled.
LogicalNodePtr RebuildJoinRegion(const JoinRegion& region);

// Exercise the complete round trip, including independent regions below opaque
// boundaries. Leaves the SQL optimizer and its join order unchanged.
LogicalPlan RebuildJoinRegions(const LogicalPlan& plan);

}  // namespace antb1::plan
