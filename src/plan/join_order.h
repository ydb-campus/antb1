#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "antb1/plan/logical_plan.h"
#include "antb1/plan/plan_options.h"

#include "join_cost.h"
#include "join_graph.h"

// The join order of an inner block (docs/adr/0022-joins-and-query-blocks.md, "Join order",
// decision C9; docs/adr/0026-join-performance.md's C5): a cost search over the trees of up to
// kSearchRelations relations, ADR 0022's greedy left-deep rule beyond, both from footer statistics
// only, in integer arithmetic, so that a plan depends on metadata alone and is the same for any
// thread count. Private to the plan module.

namespace antb1::plan {

// Adds the missing relation pairs that compare equivalent keys in this inner block.
// Written edges stay first. A class matches NULLs only when all its comparisons do.
void InferJoinEdges(std::vector<JoinEdge>& edges, PlannerTrace* trace = nullptr,
                    std::size_t join_block = 0);

// An input of a join step: a relation of the block, or the result of an earlier step. Naming the
// inputs rather than "the relation this step adds" is what lets an order be something other than a
// chain, since either input may be a composite (ADR 0026's C5).
struct JoinOperand {
  bool step = false;      // whether `index` names a step rather than a relation
  std::size_t index = 0;  // a relation of the block, or a step before this one
};

// One join of an order: its two inputs and the edges between them. The steps are in dependency
// order, so every operand that names a step names an earlier one, and the last step is the root.
struct JoinStep {
  JoinOperand left;
  JoinOperand right;
  // The independent edges between the two inputs, ascending: the keys of this join. Empty only for
  // a cross step between two parts no edge connects: a nested loop (ADR 0040), its residuals its
  // only conditions.
  std::vector<std::size_t> edges;
  // The side this join builds on: its right input, unless that input's estimate exceeds its left
  // input's by more than `build_side_ratio` (ADR 0026). An unknown estimate on either side keeps
  // the right: unknown must never read as small.
  BuildSide build = BuildSide::kRight;
  int64_t estimate = 0;  // the rows this join outputs, estimated and saturated
  JoinOrderSource order_source = JoinOrderSource::kFixed;
};

// The first relation, in FROM order, that the edges do not connect to relation 0, or std::nullopt
// when they connect every relation. A disconnected graph is a cross product (ADR 0040): the binder
// appends the relations left out that join as one row above the rest, and OrderJoins crosses the
// rest's parts. Every edge must join two relations below `relations`.
std::optional<std::size_t> FirstUnconnected(std::size_t relations, std::span<const JoinEdge> edges);

// The join order of the relations, one step per join, so relations.size() - 1 of them, in
// dependency order (none for a single relation).
//
// Relations the edges do not connect are a cross product (ADR 0040). Each part the edges connect
// is ordered on its own, by the rules below, with keyed joins only; then the parts are crossed,
// left-deep: the part of the most rows first (an unknown count as the most), the probe that
// streams, then the others from the fewest rows up, each the right input and the build of its
// cross step, whose edges are empty and whose estimate is the product. A cross never comes inside
// a part, where the estimates could not tell it from a keyed join, and no build is a product of
// parts. Ties go to the part first in FROM. The rest of this comment is about one connected part.
//
// With `JoinOrderSearch::kDPccp` and at most kSearchRelations relations, dynamic programming over
// connected subsets chooses the order: of all the trees the edges allow, including those that are
// not a chain, it takes one whose joins carry the fewest rows in total. The cost of a subset is the
// cost of the two it joins plus the rows it produces and the rows of the smaller of the two, the
// side a hash join holds; a single relation costs nothing, its scan being the same in any order.
// SubsetRows first discards equalities implied by paths wholly inside the subset. Of the
// remaining edges between each pair of relations, the largest domain divides: a composite key
// narrows the pair once. Ties keep the plan found first, and the subsets are
// visited in a fixed order, so the choice is a function of the relations and the edges alone.
//
// Use ADR 0022's greedy rule for `kGreedy`, above kSearchRelations relations and for the
// multi-input DPhyp seed (`kCost` or `kDPhyp`). A pair keeps DPccp's orientation.
//   1. The probe, first, is the relation with the most rows (unknown counts as the most).
//   2. Then, of the relations with an edge to those already joined, the one with the smallest
//      estimate joins next. Its edges to them all become its keys, so the edge that closes a cycle
//      becomes a second key.
//   3. Joining R to rows L estimates |L| x |R| / d, d the largest domain of any of those edges'
//      sides, at least 1: computed in 128 bits, rounded down, at least 1 and saturated at
//      INT64_MAX. It is 0 when L or R has no row, or a side of the edges has an empty domain.
//   4. Ties go to the relation first in FROM.
//   5. Each step builds on its right input, unless that input's rows exceed its left input's
//      estimate by more than `build_side_ratio` hundredths, when it builds on the left instead
//      (JoinStep::build).
// join_block identifies this inner block within the SELECT for trace consumers.
// Edges that do not join two different relations below relations.size(), or a ratio below 100, are
// a programming error.
std::vector<JoinStep> OrderJoins(std::span<const JoinRelation> relations,
                                 std::span<const JoinEdge> edges,
                                 int64_t build_side_ratio = kBuildSideRatio,
                                 JoinOrderSearch search = JoinOrderSearch::kCost,
                                 JoinCostInputs cost_inputs = {}, PlannerTrace* trace = nullptr,
                                 std::size_t join_block = 0);

// The row-only cost of `steps`: the rows every one of its joins produces plus the rows
// of its smaller input (the side a hash join holds), summed over its steps.
// Edges that do not join two different relations below relations.size() are a programming error.
int64_t OrderCost(std::span<const JoinRelation> relations, std::span<const JoinEdge> edges,
                  std::span<const JoinStep> steps);

}  // namespace antb1::plan
