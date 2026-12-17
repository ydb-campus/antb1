#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "antb1/plan/logical_plan.h"
#include "antb1/plan/plan_options.h"

#include "join_graph.h"

namespace antb1::plan {

class PlannerTrace;

// A column can leave a subset once all consumers inside the join block have run.
struct JoinCostColumn {
  std::size_t relation = 0;
  int64_t bytes = 0;
  bool needed_above = false;
  std::vector<RelationSet> uses;
};

struct JoinCostInputs {
  // Inequality comparisons eligible for the conservative selectivity estimate.
  std::span<const RelationSet> comparisons;
  std::span<const JoinCostColumn> columns;
  // The logical search can price both orientations at the configured ratio.
  // The binder and the graph-only oracle retain the smaller-input model.
  std::optional<int64_t> build_side_ratio;
};

// The rows the relations of `set` produce when joined, as the cost the search minimises reads them:
// every relation's rows multiplied, divided per pair connected by an independent equality. The
// divisor is the largest domain of the edges between that pair -- two keys between the same two
// relations are the one composite key they describe, whose parts narrow together, a foreign key
// into a composite primary key being the common case. Across pairs the divisors multiply, so two
// independent constraints to different relations can narrow twice. In 128 bits, saturated, at least
// 1, and 0 when a relation has no row or a key has no value. A property of the set alone, not of
// any order of it.
//
// This is the narrower of the ADR's two readings and nothing that decides memory may use it: a
// build side reads a join's rows the other way (ADR 0026's C5). It is public so that a test can
// check the search's choice against every other order of the same graph.
int64_t SubsetRows(std::span<const JoinRelation> relations, std::span<const JoinEdge> edges,
                   RelationSet set, PlannerTrace* trace = nullptr);

// Conservative estimate carried by an executable step. Only the strongest crossing divisor
// counts, even when the search could multiply several independent divisors.
// In the uniform shortcut, crossing contains one representative of all equivalent key costs.
int64_t JoinRowsOf(std::span<const JoinEdge> edges, int64_t left, int64_t right,
                   std::span<const std::size_t> crossing, PlannerTrace* trace = nullptr,
                   bool uniform = false);

// Building the preserved side of a LEFT join requires match tracking and
// a second emission phase. Both the binder and the logical search require 2x.
inline constexpr int64_t kPreservedBuildRatio = 200;

// The side a join builds on, from its two inputs' estimated rows (rule 5 of OrderJoins;
// docs/adr/0026-join-performance.md): `BuildSide::kRight`, the side every join built on before that
// ADR, unless the right input's estimate exceeds the left's by more than `build_side_ratio`
// hundredths, when it builds on the left instead. An unknown estimate on either side, and an
// estimate of no row at all, keep `kRight`: neither may be read as small, since building on a side
// that turns out to be large is the mistake the rule exists to avoid. A ratio below 100 is a
// programming error. One function so that the order's rule and the unnesting pass's cannot drift.
BuildSide ChooseBuildSide(const std::optional<int64_t>& left, const std::optional<int64_t>& right,
                          int64_t build_side_ratio = kBuildSideRatio,
                          PlannerTrace* trace = nullptr);

// Incremental cost of an inner join when no payload information is available.
int64_t RowJoinCost(int64_t left, int64_t right, int64_t output);

// One bounded inner region. Inputs are borrowed for the search. Cache only properties that
// depend on the subset alone. The enumerator owns split discovery, child costs and tie breaking.
class JoinCostModel {
 public:
  JoinCostModel(std::span<const JoinRelation> relations, std::span<const JoinEdge> edges,
                JoinCostInputs inputs = {}, PlannerTrace* trace = nullptr);

  [[nodiscard]] int64_t Rows(JoinMask set, PlannerTrace* trace = nullptr);
  // Bytes of columns still read above the subset, excluding row references.
  [[nodiscard]] int64_t PayloadBytes(const RelationSet& set) const;
  // Excludes child costs. Use the same input order as the candidate, including on row ties.
  // An existing tree or an emitted step already has a concrete build side.
  // A non-null trace overrides the model's search recorder, so input and winning
  // steps can be explained at decision level without emitting every candidate.
  [[nodiscard]] int64_t StepCost(JoinMask left, JoinMask right,
                                 std::optional<BuildSide> side = std::nullopt,
                                 PlannerTrace* trace = nullptr);

 private:
  struct SubsetCost {
    int64_t width = 8;  // row bookkeeping even for a join with no live output column
    std::ptrdiff_t comparisons_ready = 0;
  };

  [[nodiscard]] SubsetCost CostOfSubset(const RelationSet& set) const;

  std::span<const JoinRelation> relations_;
  std::span<const JoinEdge> edges_;
  JoinCostInputs inputs_;
  PlannerTrace* trace_;
  std::vector<int64_t> rows_;
  std::vector<SubsetCost> costs_;
};

}  // namespace antb1::plan
