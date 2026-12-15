#include "join_cost.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>

#include "antb1/common/check.h"
#include "antb1/common/int128.h"

#include "join_graph.h"
#include "join_statistics.h"

namespace antb1::plan {
namespace {

constexpr int64_t kLargest = std::numeric_limits<int64_t>::max();

// A relation's rows: unknown counts as the largest, since unknown must never read as small, and a
// negative count as none.
int64_t BlockRows(std::span<const JoinRelation> relations, std::size_t relation) {
  return std::max<int64_t>(relations[relation].rows.value_or(kLargest), 0);
}

// What one edge divides by, and whether it is empty: the largest of its two sides' domains that the
// footers know. An unknown domain contributes NOTHING here rather than standing in its relation's
// rows -- the exact mirror of BlockRows above, and for the mirrored reason. Rows multiply, so an
// unknown that reads as the largest reads as the most rows, which is the safe direction. A domain
// DIVIDES, so an unknown that reads as the largest reads as the FEWEST rows, which is the one
// direction an estimate must never err in: under-stating the rows of a build is what materialises a
// side that does not fit (ADR 0026's C5), and under-stating an intermediate is what lets the search
// pick a plan that multiplies.
//
// The whole of a 145.2 s against 140.6 ms: a derived table's columns have no domain at all,
// because KeyDomainOf (src/plan/binder.cc) reads one only from a table, so an edge between a
// base-table column of 25 values and a derived column of 1,200,243 rows divided by 1,200,243
// instead of by 25, and a join the search ranked cheapest at 150,000 rows produced 6,697,748,923
// of them. ADR 0022 records both halves of that and never joined them up.
//
// Where neither side is known the edge divides by 1 and the join reads as the product of its
// inputs. That is deliberately the most pessimistic reading available: there is no value between
// "the largest domain possible" and "no information" that is not a guess, and a guess here is paid
// for in materialised rows.
struct EdgeDivisor {
  int64_t divisor = 1;  // 1: neither side's domain is known
  bool empty = false;   // a known domain of zero: that key has no value at all
};

EdgeDivisor DivisorOf(const JoinEdge& edge) {
  EdgeDivisor out;
  for (const std::optional<int64_t>& domain : {edge.a_domain, edge.b_domain}) {
    if (!domain.has_value()) {
      continue;
    }
    const int64_t values = std::max<int64_t>(*domain, 0);
    out.empty = out.empty || values == 0;
    out.divisor = std::max(out.divisor, values);
  }
  return out;
}

// Per pair of relations, what the equalities between them divide by: the largest domain of the
// edges between that pair (DivisorsOf). 1 when no edge connects them; `empty` when a key of theirs
// has no value at all.
struct PairDivisors {
  std::vector<int64_t> divisor;  // relations x relations, 1 where no edge
  std::vector<bool> empty;
  std::size_t n = 0;

  [[nodiscard]] std::size_t At(std::size_t u, std::size_t v) const { return (u * n) + v; }
};

PairDivisors DivisorsOf(std::size_t n, std::span<const JoinEdge> edges, const RelationSet& set) {
  PairDivisors out{
      .divisor = std::vector<int64_t>(n * n, 1), .empty = std::vector<bool>(n * n, false), .n = n};
  IndependentKeys independent;
  for (const JoinEdge& edge : edges) {
    if (!set.test(edge.a) || !set.test(edge.b)) {
      continue;
    }
    const EdgeDivisor one = DivisorOf(edge);
    const std::size_t at = out.At(std::min(edge.a, edge.b), std::max(edge.a, edge.b));
    if (one.empty) {
      out.empty[at] = true;  // a key with no value at all: the join keeps no row
    }
    if (!independent.Add(edge)) {
      continue;
    }
    // Within a pair the larger domain wins rather than the two multiplying: two keys between the
    // same two relations are one composite key, and its parts narrow together -- a foreign key
    // into a composite primary key is the common case, and multiplying there under-stated Q09's
    // largest join by 7.5x and made the search choose it first (ADR 0026's C5).
    out.divisor[at] = std::max(out.divisor[at], one.divisor);
  }
  return out;
}

// Take a single 50% discount even if several comparisons are ready: their selectivities may
// be correlated. Leave the estimates stored on executable join steps independent of this guess.
int64_t Discount(int64_t rows, bool comparison_ready) {
  return comparison_ready ? (rows / 2) + (rows % 2) : rows;
}

}  // namespace

// The rows a join of inputs of `left` and `right` rows produces, from the edges between them, as
// everything that decides memory must read it: the largest domain of any of those edges divides, so
// a second key reads as no more selective than the stronger one. A composite key has at least as
// many distinct values as its most selective column, so this never over-states selectivity -- and
// under-stating the rows of a build is what materialises a side that does not fit. ADR 0026's C5
// records the query that proved it. This is the estimate a step carries and the one ChooseBuildSide
// reads; only the search's own cost reads the narrower, independence-assuming one.
int64_t JoinRowsOf(std::span<const JoinEdge> edges, int64_t left, int64_t right,
                   std::span<const std::size_t> crossing) {
  bool empty = left == 0 || right == 0;
  int64_t divisor = 1;
  for (const std::size_t e : crossing) {
    const EdgeDivisor edge = DivisorOf(edges[e]);
    empty = empty || edge.empty;
    divisor = std::max(divisor, edge.divisor);
  }
  return empty ? 0 : std::max<int64_t>(SaturatedEstimate(Int128{left} * right / divisor), 1);
}

int64_t SubsetRows(std::span<const JoinRelation> relations, std::span<const JoinEdge> edges,
                   RelationSet set) {
  const PairDivisors pairs = DivisorsOf(relations.size(), edges, set);
  // In relation order, multiplying each relation's rows in and dividing by the divisor of every
  // pair it closes with a relation already taken in. Dividing as it goes keeps the running value
  // near a real cardinality, so nothing overflows in practice, and the order is fixed, so the
  // answer is the subset's and not any order's.
  Int128 running = 1;
  RelationSet done;
  bool empty = false;
  for (std::size_t r = 0; r < relations.size(); ++r) {
    if (!set.test(r)) {
      continue;
    }
    const int64_t rows = BlockRows(relations, r);
    running = MultiplyEstimate(running, rows);
    empty = empty || rows == 0;
    for (std::size_t u = 0; u < r; ++u) {
      if (!done.test(u)) {
        continue;
      }
      empty = empty || pairs.empty[pairs.At(u, r)];
      running /= pairs.divisor[pairs.At(u, r)];
    }
    done.set(r);
  }
  return empty ? 0 : std::max<int64_t>(SaturatedEstimate(running), 1);
}

BuildSide ChooseBuildSide(const std::optional<int64_t>& left, const std::optional<int64_t>& right,
                          int64_t build_side_ratio) {
  ANTB1_CHECK(build_side_ratio >= 100);
  if (!left.has_value() || !right.has_value() || *right < 0 || *left <= 0) {
    return BuildSide::kRight;
  }
  const bool decisive = Int128{*right} * 100 > Int128{build_side_ratio} * Int128{*left};
  return decisive ? BuildSide::kLeft : BuildSide::kRight;
}

// A hash join holds the smaller input in this model. Widen before adding even if just one
// estimate is unknown (INT64_MAX).
int64_t RowJoinCost(int64_t left, int64_t right, int64_t output) {
  return SaturatedEstimate(Int128{output} + std::min(left, right));
}

JoinCostModel::JoinCostModel(std::span<const JoinRelation> relations,
                             std::span<const JoinEdge> edges, JoinCostInputs inputs)
    : relations_(relations), edges_(edges), inputs_(inputs) {
  ANTB1_CHECK(relations.size() <= kSearchRelations);
  rows_.assign(std::size_t{1} << relations.size(), -1);
  if (!inputs_.comparisons.empty()) {
    costs_.resize(rows_.size());
  }
}

// The cost inputs depend only on the subset, so compute them on the same walk as the rows.
int64_t JoinCostModel::Rows(JoinMask s) {
  ANTB1_CHECK(s < rows_.size());
  if (rows_[s] < 0) {
    const RelationSet set{s};
    rows_[s] = SubsetRows(relations_, edges_, set);
    if (!costs_.empty()) {
      costs_[s] = CostOfSubset(set);
    }
  }
  return rows_[s];
}

JoinCostModel::SubsetCost JoinCostModel::CostOfSubset(const RelationSet& set) const {
  const auto ready = [&set](const RelationSet& use) { return (set & use) == use; };
  SubsetCost cost;
  cost.comparisons_ready = std::ranges::count_if(inputs_.comparisons, ready);
  cost.width += PayloadBytes(set);
  return cost;
}

int64_t JoinCostModel::PayloadBytes(const RelationSet& set) const {
  int64_t width = 0;
  const auto pending = [&set](const RelationSet& use) { return (set & use) != use; };
  for (const JoinCostColumn& column : inputs_.columns) {
    if (set.test(column.relation) &&
        (column.needed_above || std::ranges::any_of(column.uses, pending))) {
      width += column.bytes;
    }
  }
  return width;
}

int64_t JoinCostModel::StepCost(JoinMask left, JoinMask right, std::optional<BuildSide> side) {
  CheckJoinInputs(left, right);
  const JoinMask joined = left | right;
  const int64_t output_rows = Rows(joined);
  const int64_t left_rows = Rows(left);
  const int64_t right_rows = Rows(right);
  if (!side && inputs_.build_side_ratio) {
    side = ChooseBuildSide(left_rows, right_rows, *inputs_.build_side_ratio);
  }
  const bool build_left = side ? *side == BuildSide::kLeft : left_rows < right_rows;
  if (costs_.empty()) {
    return SaturatedEstimate(Int128{output_rows} + (build_left ? left_rows : right_rows));
  }
  const auto& a = costs_[left];
  const auto& b = costs_[right];
  const auto& s = costs_[joined];
  const auto comparisons_below = a.comparisons_ready + b.comparisons_ready;
  const int64_t candidates = Discount(output_rows, comparisons_below > 0);
  const int64_t survivors = Discount(output_rows, s.comparisons_ready > 0);
  const Int128 left_bytes = Int128{Discount(left_rows, a.comparisons_ready > 0)} * a.width;
  const Int128 right_bytes = Int128{Discount(right_rows, b.comparisons_ready > 0)} * b.width;
  // The executor assembles the candidate inputs before applying a residual.
  const Int128 build = build_left ? left_bytes : right_bytes;
  const bool comparison_here = s.comparisons_ready > comparisons_below;
  const Int128 gather = comparison_here ? Int128{candidates} * (a.width + b.width) : 0;
  return SaturatedEstimate(build + gather + (Int128{survivors} * s.width));
}

}  // namespace antb1::plan
