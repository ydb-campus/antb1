#pragma once

#include <bitset>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include "antb1/common/int128.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/plan_options.h"
#include "antb1/plan/table.h"

#include "scope.h"

// The join order of an inner block (docs/adr/0022-joins-and-query-blocks.md, "Join order",
// decision C9; docs/adr/0026-join-performance.md's C5): a cost search over the trees of up to
// kSearchRelations relations, ADR 0022's greedy left-deep rule beyond, both from footer statistics
// only, in integer arithmetic, so that a plan depends on metadata alone and is the same for any
// thread count. Private to the plan module:
// the binder, the optimizer's unnesting pass (which chooses its own join's build side by the same
// rule, ADR 0026) and their tests include it.

namespace antb1::plan {

// The most relations a query may join (ADR 0022): the binder rejects more FROM items, which keeps
// every walk of a plan, recursive per node, bounded.
inline constexpr std::size_t kMaxRelations = 256;

// A relation of an inner block, in FROM order.
struct JoinRelation {
  std::optional<int64_t> rows;  // estimated (RelationRows); unknown counts as the largest
};

// An equality between a column of relation `a` and one of relation `b` that can be a join key.
struct JoinEdge {
  std::size_t a = 0;
  std::size_t b = 0;  // not a
  // The distinct values of each side's column (KeyDomain); an unknown one contributes nothing to
  // what the edge divides by (join_order.cc's DivisorOf).
  std::optional<int64_t> a_domain;
  std::optional<int64_t> b_domain;
  ColumnId a_key = kNoColumnId;
  ColumnId b_key = kNoColumnId;
  bool null_equal = false;
};

// Adds the missing relation pairs that compare equivalent keys in this inner block.
// Written edges stay first. A class matches NULLs only when all its comparisons do.
void InferJoinEdges(std::vector<JoinEdge>& edges);

// A set of a block's relations, by index. The order works in sets because every question it asks is
// a set question: which relations are below a step, which an edge connects, and -- for the search
// of ADR 0026's C5 -- whether one set contains another. kMaxRelations bits is 32 bytes, cheap to
// copy and to union.
using RelationSet = std::bitset<kMaxRelations>;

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
};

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
};

// The first relation, in FROM order, that the edges do not connect to relation 0, or std::nullopt
// when they connect every relation. A disconnected graph is a cross product (ADR 0040): the binder
// appends the relations left out that join as one row above the rest, and OrderJoins crosses the
// rest's parts. Every edge must join two relations below `relations`.
std::optional<std::size_t> FirstUnconnected(std::size_t relations, std::span<const JoinEdge> edges);

// The most relations a block may have before `kCost` gives way to `kGreedy`: beyond it the search's
// own work is no longer bounded for every shape a query may have.
inline constexpr std::size_t kSearchRelations = 12;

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
// With `JoinOrderSearch::kCost` and at most kSearchRelations relations, dynamic programming over
// connected subsets chooses the order: of all the trees the edges allow, including those that are
// not a chain, it takes one whose joins carry the fewest rows in total. The cost of a subset is the
// cost of the two it joins plus the rows it produces and the rows of the smaller of the two, the
// side a hash join holds; a single relation costs nothing, its scan being the same in any order.
// SubsetRows first discards equalities implied by paths wholly inside the subset. Of the
// remaining edges between each pair of relations, the largest domain divides: a composite key
// narrows the pair once. Ties keep the plan found first, and the subsets are
// visited in a fixed order, so the choice is a function of the relations and the edges alone.
//
// With `kGreedy`, or above kSearchRelations relations, ADR 0022's rule instead:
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
// Edges that do not join two different relations below relations.size(), or a ratio below 100, are
// a programming error.
std::vector<JoinStep> OrderJoins(std::span<const JoinRelation> relations,
                                 std::span<const JoinEdge> edges,
                                 int64_t build_side_ratio = kBuildSideRatio,
                                 JoinOrderSearch search = JoinOrderSearch::kCost,
                                 JoinCostInputs cost_inputs = {});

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
                   RelationSet set);

// The cost the search minimises for `steps`: the rows every one of its joins produces plus the rows
// of its smaller input (the side a hash join holds), summed over its steps.
// Edges that do not join two different relations below relations.size() are a programming error.
int64_t OrderCost(std::span<const JoinRelation> relations, std::span<const JoinEdge> edges,
                  std::span<const JoinStep> steps);

// The domain of top-level field `field` of `table` (the number of its distinct non-NULL values,
// estimated), from the parts' footer statistics:
//   1. when every part has exact statistics (Table::part_stats; a part with values needs its min
//      and max, the min at most the max), its integer range capped at its non-NULL values,
//      min(max - min + 1, non-NULL rows), saturated at INT64_MAX, so that a sparse key (few values
//      spread over a wide range) does not shrink every estimate to 1; 0 when every value is NULL;
//   2. else, when every part has a distinct-count hint (Table::part_distinct_count), the largest
//      of them, a lower bound of the column's count;
//   3. else std::nullopt: unknown, which divides nothing in a join estimate (join_order.cc's
//      DivisorOf) and gives a predicate its default factor.
// A table without parts has no value: 0.
std::optional<int64_t> KeyDomain(const Table& table, int field);

// The side a join builds on, from its two inputs' estimated rows (rule 5 of OrderJoins;
// docs/adr/0026-join-performance.md): `BuildSide::kRight`, the side every join built on before that
// ADR, unless the right input's estimate exceeds the left's by more than `build_side_ratio`
// hundredths, when it builds on the left instead. An unknown estimate on either side, and an
// estimate of no row at all, keep `kRight`: neither may be read as small, since building on a side
// that turns out to be large is the mistake the rule exists to avoid. A ratio below 100 is a
// programming error. One function so that the order's rule and the unnesting pass's cannot drift.
BuildSide ChooseBuildSide(const std::optional<int64_t>& left, const std::optional<int64_t>& right,
                          int64_t build_side_ratio = kBuildSideRatio);

// What the parts' footers say about one top-level column over the whole table, as the estimates of
// ADR 0026 read them: the range of its non-NULL values and how many of its rows are not NULL.
struct ColumnRange {
  std::optional<Int128> min;  // over the non-NULL values of every part; empty when all are NULL
  std::optional<Int128> max;
  int64_t non_null = 0;  // rows that are not NULL, summed over the parts; only when `exact`
  bool exact = false;    // every part had statistics with its min at most its max, or only NULLs
};

// The footer statistics of top-level field `field` of `table` (Table::part_stats). A column whose
// type has no statistics -- DECIMAL, VARCHAR, DOUBLE (ADR 0021) -- is not exact.
ColumnRange ColumnRangeOf(const Table& table, int field);

// KeyDomain's answer for a column whose range has already been read, so that an estimate needing
// both pays for one walk of the parts rather than two: rule 1 comes from `range` alone, and only a
// column without exact statistics is walked again for rule 2's distinct-count hints.
std::optional<int64_t> ColumnDomain(const Table& table, int field, const ColumnRange& range);

// The rows of `rows` that `predicate` keeps, estimated (ADR 0026): from `range` and `domain`
// (KeyDomain) where the footers have them, and from a documented default factor for every shape
// they do not cover -- a pattern match, a comparison of two columns, a computed BOOLEAN, and any
// column whose type has no statistics. Integer arithmetic throughout, as join-order rule 3 is, so
// that the estimate depends on the metadata alone and is the same on every host. Never below 0, and
// never above `rows`; `rows` must not be negative.
int64_t PredicateRows(int64_t rows, const Predicate& predicate, const ColumnRange& range,
                      std::optional<int64_t> domain);

// Reuse footer ranges for a statement's bindings and across one recursive estimate.
class RowEstimates {
 public:
  [[nodiscard]] ColumnRange Range(const std::shared_ptr<Table>& table, int field);
  [[nodiscard]] std::optional<int64_t> Rows(const Binding& binding);
  [[nodiscard]] std::optional<int64_t> Rows(const LogicalNode& node);
  [[nodiscard]] bool ReserveOverlapScan(int64_t rows, int64_t parts);

 private:
  // Own the table handles so a released table's address cannot be reused as a cache key.
  std::unordered_map<std::shared_ptr<Table>, std::unordered_map<int, ColumnRange>> ranges_;
  int64_t overlap_rows_left_ = 100'000;
  int64_t overlap_parts_left_ = 4;
};

// The distinct values a grouping of `columns` over `node` would produce -- the groups a
// pre-aggregation there would build (docs/adr/0032-aggregate-placement.md's gate). The product of
// each column's KeyDomain, saturated, capped at the node's own estimated rows, since a grouping
// cannot make more groups than it reads rows.
//
// **std::nullopt where any column's domain is unknown, and a caller must read that as "no reduction
// known" and not as a small number.** This quantity sits where a *small* value argues for a
// rewrite, so the direction an unknown must not take is the favourable one -- the mirror of
// BlockDomain's lesson one screen up, and of BlockRows's the other way again. A column no Scan of
// `node` defines, which is every computed one, is unknown by the same rule.
//
// The product assumes the columns vary independently, which over-states the groups of a correlated
// pair; over-stating argues *against* a rewrite, so it errs the safe way for this caller. The cap
// is what keeps it from arguing against one absurdly.
std::optional<int64_t> DistinctValues(const LogicalNode& node, std::span<const ColumnId> columns);

// The same product and input-row cap, when the caller already has the individual estimates.
std::optional<int64_t> GroupCountFromDomains(const LogicalNode& node,
                                             std::span<const std::optional<int64_t>> domains);
std::optional<int64_t> GroupCountFromDomains(std::span<const std::optional<int64_t>> domains,
                                             std::optional<int64_t> rows);

struct ScanKeyDomain {
  const ScanNode* scan = nullptr;
  // Table-wide upper bound including NULL, from an exact range, the table row count, or
  // a distinct-count bound covering every part.
  std::optional<int64_t> max_values;
  // Tighter bound within any one part, when all parts report distinct counts.
  std::optional<int64_t> max_part_values;
};

// The distinct values of each of `columns` on its own, in their order, std::nullopt where the
// footers give none. One walk of the subtree answers for all of them, where asking DistinctValues
// once a column costs a walk each. If supplied, sources has one entry per column and receives
// the scan and grouping bound from the same footer read.
std::vector<std::optional<int64_t>> EachDistinctValues(const LogicalNode& node,
                                                       std::span<const ColumnId> columns,
                                                       std::span<ScanKeyDomain> sources = {});

// The rows a plan's node outputs, estimated from footer row counts: a Scan's table's, one for an
// ungrouped Aggregate and a RowCount, its input's for any other single-input node (an upper bound),
// and a Join's own `estimate`, which the binder kept there because the domains rule 3 divides by
// are not reachable from a plan node (unknown where nothing estimated it). A DependentJoin reads
// through to its left input, which bounds it for every kind the unnesting pass admits: the outer of
// two nested dependent joins is rewritten while its left input still holds the inner one, so
// without that it could not choose a build side at all (ADR 0026). A UnionAll's is the sum of its
// inputs', saturated at INT64_MAX, and unknown where any input's is.
std::optional<int64_t> EstimateRows(const LogicalNode& node);

}  // namespace antb1::plan
