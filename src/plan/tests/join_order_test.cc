#include "../join_order.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <gtest/gtest.h>

#include "antb1/common/int128.h"
#include "antb1/common/narrow.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/table.h"
#include "antb1/plan/types.h"

#include "../join_cost.h"
#include "../join_graph.h"
#include "../join_statistics.h"
#include "../scope.h"
#include "plan_test_util.h"
#include "trace_test_util.h"

namespace antb1::plan {
namespace {

using testing::FakeTable;

constexpr int64_t kLargest = std::numeric_limits<int64_t>::max();

TEST(RowEstimatesTest, BoundsOverlapScansAcrossJoinBlocks) {
  using Scan = RowEstimates::OverlapScan;
  testing::TraceRecorder sink;
  PlannerTrace trace(sink);
  trace.Start();
  RowEstimates estimates(&trace);
  EXPECT_EQ(estimates.ReserveOverlapScan(100'000, 4, true), Scan::kDeferred);
  EXPECT_EQ(estimates.ReserveOverlapScan(100'001, 4, true), Scan::kUnavailable);
  EXPECT_TRUE(estimates.overlap_deferred());
  EXPECT_FALSE(estimates.overlap_reserved());
  EXPECT_EQ(estimates.ReserveOverlapScan(0, 1), Scan::kUnavailable);
  EXPECT_EQ(estimates.ReserveOverlapScan(1, 0), Scan::kUnavailable);
  EXPECT_EQ(estimates.ReserveOverlapScan(100'001, 1), Scan::kUnavailable);
  EXPECT_EQ(estimates.ReserveOverlapScan(1, 5), Scan::kUnavailable);
  EXPECT_EQ(estimates.ReserveOverlapScan(90'000, 2), Scan::kReserved);
  EXPECT_EQ(estimates.ReserveOverlapScan(10'001, 1), Scan::kUnavailable);
  EXPECT_EQ(estimates.ReserveOverlapScan(1, 3), Scan::kUnavailable);
  EXPECT_EQ(estimates.ReserveOverlapScan(10'000, 2), Scan::kReserved);
  EXPECT_EQ(estimates.ReserveOverlapScan(1, 1), Scan::kUnavailable);
  trace.Finish(true);
  const auto* deferred = sink.Find("overlap_scan", "provisional_order");
  ASSERT_NE(deferred, nullptr);
  EXPECT_EQ(testing::Fact(*deferred, "rows_left"), 100'000);
  EXPECT_EQ(testing::Fact(*deferred, "parts_left"), 4);
  const auto* reserved = sink.Find("overlap_scan", "reserved");
  ASSERT_NE(reserved, nullptr);
  EXPECT_EQ(testing::Fact(*reserved, "rows_left"), 10'000);
  EXPECT_EQ(testing::Fact(*reserved, "parts_left"), 2);
  EXPECT_NE(sink.Find("overlap_scan", "invalid_size"), nullptr);
  EXPECT_NE(sink.Find("overlap_scan", "row_budget"), nullptr);
  EXPECT_NE(sink.Find("overlap_scan", "part_budget"), nullptr);
}

std::vector<JoinRelation> Relations(const std::vector<std::optional<int64_t>>& rows) {
  std::vector<JoinRelation> out;
  out.reserve(rows.size());
  for (const std::optional<int64_t>& r : rows) {
    out.push_back(JoinRelation{.rows = r});
  }
  return out;
}

JoinEdge Edge(std::size_t a, std::size_t b, std::optional<int64_t> a_domain = std::nullopt,
              std::optional<int64_t> b_domain = std::nullopt) {
  return JoinEdge{.a = a, .b = b, .a_domain = a_domain, .b_domain = b_domain};
}

// The binder's complete cost search. The default returns a provisional
// order for multi-way joins and defers the search until after unnesting.
std::vector<JoinStep> DPccpOrder(std::span<const JoinRelation> relations,
                                 std::span<const JoinEdge> edges) {
  return OrderJoins(relations, edges, kBuildSideRatio, JoinOrderSearch::kDPccp);
}

// ADR 0022's rule, which the search replaced. The cases below that pin rules 1 to 5 ask for it by
// name, because it is still what orders a block of more relations than the search is bounded for,
// and what `--join-order greedy` selects.
std::vector<JoinStep> GreedyOrder(std::span<const JoinRelation> relations,
                                  std::span<const JoinEdge> edges,
                                  int64_t ratio = kBuildSideRatio) {
  return OrderJoins(relations, edges, ratio, JoinOrderSearch::kGreedy);
}

// The cheapest an order of these relations can be, by a plain search over every subset and every
// split of it. The reference the search must match: a lost or duplicated connected pair would just
// make it choose a worse plan, which nothing else would notice.
int64_t OptimalCost(std::span<const JoinRelation> relations, std::span<const JoinEdge> edges) {
  const std::size_t n = relations.size();
  const auto all = static_cast<std::uint32_t>((std::uint64_t{1} << n) - 1);
  std::vector<int64_t> best(std::size_t{1} << n, -1);
  const auto set_of = [n](std::uint32_t mask) {
    RelationSet out;
    for (std::size_t r = 0; r < n; ++r) {
      if (((mask >> r) & 1U) != 0) {
        out.set(r);
      }
    }
    return out;
  };
  const auto joined = [&edges](std::uint32_t a, std::uint32_t b) {
    return std::ranges::any_of(edges, [a, b](const JoinEdge& edge) {
      const bool a_to_b = ((a >> edge.a) & 1U) != 0 && ((b >> edge.b) & 1U) != 0;
      const bool b_to_a = ((a >> edge.b) & 1U) != 0 && ((b >> edge.a) & 1U) != 0;
      return a_to_b || b_to_a;
    });
  };
  for (std::size_t r = 0; r < n; ++r) {
    best[std::size_t{1} << r] = 0;  // a relation costs nothing: its scan is the same in any order
  }
  for (std::uint32_t mask = 1; mask <= all; ++mask) {
    if (std::popcount(mask) < 2) {
      continue;
    }
    // Every proper non-empty subset is numerically smaller, so one ascending pass suffices.
    for (std::uint32_t sub = (mask - 1) & mask; sub != 0; sub = (sub - 1) & mask) {
      const std::uint32_t other = mask ^ sub;
      if (best[sub] < 0 || best[other] < 0 || !joined(sub, other)) {
        continue;
      }
      const int64_t cost = best[sub] + best[other] + SubsetRows(relations, edges, set_of(mask)) +
                           std::min(SubsetRows(relations, edges, set_of(sub)),
                                    SubsetRows(relations, edges, set_of(other)));
      if (best[mask] < 0 || cost < best[mask]) {
        best[mask] = cost;
      }
    }
  }
  return best[all];
}

// The relations in the order they join, reconstructed from a left-deep step list: the probe, which
// is the first step's left input, then each step's right input. A step list that is not left-deep
// has no such sequence, so this also pins left-deepness -- which is what the greedy order produces.
std::vector<std::size_t> Order(const std::vector<JoinStep>& steps) {
  std::vector<std::size_t> out;
  if (steps.empty()) {
    return out;
  }
  EXPECT_FALSE(steps.front().left.step) << "the first step's left input is the probe";
  out.push_back(steps.front().left.index);
  for (std::size_t k = 0; k < steps.size(); ++k) {
    EXPECT_FALSE(steps[k].right.step) << "step " << k << " adds a relation";
    EXPECT_EQ(steps[k].left.step, k > 0) << "step " << k;
    if (k > 0) {
      EXPECT_EQ(steps[k].left.index, k - 1) << "step " << k << " joins the one before it";
    }
    out.push_back(steps[k].right.index);
  }
  return out;
}

std::vector<int64_t> Estimates(const std::vector<JoinStep>& steps) {
  std::vector<int64_t> out;
  out.reserve(steps.size());
  for (const JoinStep& step : steps) {
    out.push_back(step.estimate);
  }
  return out;
}

std::vector<std::vector<std::size_t>> Keys(const std::vector<JoinStep>& steps) {
  std::vector<std::vector<std::size_t>> out;
  out.reserve(steps.size());
  for (const JoinStep& step : steps) {
    out.push_back(step.edges);
  }
  return out;
}

// Rule 1 of the join order: the probe is the relation with the most rows, the first of them in
// FROM order on a tie, and a relation of unknown rows counts as the largest. The probe is the left
// input of the first step rather than a step of its own: a step is a join, and there is one fewer
// of them than there are relations.
TEST(JoinOrderTest, TransitiveKeysConnectTheCheapPairAndChargeOnlyIndependentEqualities) {
  const auto relations = Relations({2, 10'000, 3});
  const JoinEdge first{
      .a = 0, .b = 1, .a_domain = 10, .b_domain = 10, .a_key = ColumnId{1}, .b_key = ColumnId{2}};
  const JoinEdge second{
      .a = 1, .b = 2, .a_domain = 10, .b_domain = 10, .a_key = ColumnId{2}, .b_key = ColumnId{3}};
  std::vector<JoinEdge> edges{first, second};
  RelationSet all;
  all.set(0).set(1).set(2);
  const int64_t written_rows = SubsetRows(relations, edges, all);
  InferJoinEdges(edges);
  ASSERT_EQ(edges.size(), 3U);
  EXPECT_EQ(edges.back().a_key, ColumnId{1});
  EXPECT_EQ(edges.back().b_key, ColumnId{3});
  EXPECT_EQ(SubsetRows(relations, edges, all), written_rows);
  RelationSet endpoints;
  endpoints.set(0).set(2);
  EXPECT_EQ(SubsetRows(relations, edges, endpoints), 1);
  const auto steps = DPccpOrder(relations, edges);
  ASSERT_EQ(steps.size(), 2U);
  EXPECT_EQ(steps.front().edges, std::vector<std::size_t>{2});
  EXPECT_EQ(steps.back().edges.size(), 1U);
}

TEST(JoinOrderTest, ClosurePreservesNullSemanticsAndIndependentColumnsOfOneRelation) {
  const auto key = [](std::size_t a, std::size_t b, ColumnId left, ColumnId right, bool nulls) {
    return JoinEdge{.a = a,
                    .b = b,
                    .a_domain = 8,
                    .b_domain = 8,
                    .a_key = left,
                    .b_key = right,
                    .null_equal = nulls};
  };
  const std::vector<JoinEdge> mixed{key(0, 1, ColumnId{1}, ColumnId{2}, false),
                                    key(1, 2, ColumnId{2}, ColumnId{3}, true)};
  auto edges = mixed;
  InferJoinEdges(edges);
  ASSERT_EQ(edges.size(), 3U);
  EXPECT_TRUE(std::ranges::none_of(edges, &JoinEdge::null_equal));
  edges = mixed;
  edges.front().null_equal = true;
  // A second column from relation zero also has to match.
  edges.push_back(key(0, 1, ColumnId{4}, ColumnId{2}, true));
  InferJoinEdges(edges);
  ASSERT_EQ(edges.size(), 4U);
  EXPECT_TRUE(edges.back().null_equal);
  for (const auto& [name, search] : kJoinOrderNames) {
    SCOPED_TRACE(name);
    const auto steps = OrderJoins(Relations({2, 800, 3}), edges, kBuildSideRatio, search);
    ASSERT_EQ(steps.size(), 2U);
    EXPECT_EQ(steps[0].edges.size() + steps[1].edges.size(), 3U);
  }
}

TEST(JoinOrderTest, TraceKeepsKeyModesSeparateAndUsesOriginalComponentIndices) {
  const auto inputs = Relations({2, 4, 8, 16});
  const JoinEdge ordinary{.a = 1, .b = 3, .a_key = ColumnId{7}, .b_key = ColumnId{9}};
  auto null_safe = ordinary;
  null_safe.null_equal = true;
  // The second component has local inputs 0 and 1, and local edge indices 0 to 3.
  const std::vector edges{Edge(0, 2), ordinary, null_safe, ordinary, null_safe};
  const auto plain = DPccpOrder(inputs, edges);
  testing::TraceRecorder events;
  PlannerTrace trace(events, {.rule = "independent_key"});
  trace.Start();
  const auto steps =
      OrderJoins(inputs, edges, kBuildSideRatio, JoinOrderSearch::kDPccp, {}, &trace);
  trace.Finish(true);
  ASSERT_EQ(steps.size(), 3U);
  ASSERT_EQ(steps.size(), plain.size());
  for (std::size_t i = 0; i < steps.size(); ++i) {
    EXPECT_EQ(steps[i].edges, plain[i].edges);
  }
  EXPECT_EQ(steps[1].edges, (std::vector<std::size_t>{1, 2}));
  EXPECT_NE(events.Find("independent_key", "no_column_id"), nullptr);
  int64_t seen = 0;
  for (const auto& event : events.events) {
    if (event.phase != "binding") {
      continue;
    }
    ASSERT_EQ(event.rule, "independent_key");
    const auto index = seen++;
    EXPECT_EQ(testing::Fact(event, "edge"), index);
    if (index == 0) {
      continue;
    }
    EXPECT_EQ(testing::Fact(event, "component"), 1);
    EXPECT_EQ(testing::Fact(event, "join"), 1);
    EXPECT_EQ(testing::Fact(event, "a"), 1);
    EXPECT_EQ(testing::Fact(event, "b"), 3);
    EXPECT_EQ(testing::Fact(event, "a_column"), 7);
    EXPECT_EQ(testing::Fact(event, "b_column"), 9);
    EXPECT_EQ(testing::Fact(event, "null_equal"), index % 2 == 0);
    EXPECT_EQ(event.reason, index <= 2 ? "independent" : "already_implied");
    EXPECT_EQ(event.outcome, index <= 2 ? TraceOutcome::kApplied : TraceOutcome::kSkipped);
  }
  EXPECT_EQ(seen, 5);
}

TEST(JoinOrderTest, TheProbeIsTheLargestRelation) {
  const std::vector<JoinEdge> chain = {Edge(0, 1), Edge(1, 2), Edge(2, 3)};
  const auto steps = GreedyOrder(Relations({10, 30, 20, 30}), chain);
  ASSERT_EQ(steps.size(), 3U);
  EXPECT_FALSE(steps.front().left.step);
  EXPECT_EQ(steps.front().left.index, 1U);
  EXPECT_FALSE(steps.front().edges.empty()) << "a join always has a key";
  const auto unknown = GreedyOrder(Relations({10, std::nullopt, 50, std::nullopt}), chain);
  ASSERT_EQ(unknown.size(), 3U);
  EXPECT_EQ(unknown.front().left.index, 1U);
  // One relation is its own tree, so there is nothing to join and no step at all.
  EXPECT_TRUE(GreedyOrder(Relations({7}), {}).empty());
  EXPECT_TRUE(GreedyOrder({}, {}).empty());
}

// The search must choose an order of the lowest cost there is. A plain search over every subset
// and every split is the reference: nothing else would notice a connected pair the enumeration
// loses, because a lost pair only makes the plan quietly worse.
TEST(JoinOrderTest, TheSearchChoosesAnOrderOfTheLowestCost) {
  struct Case {
    std::vector<std::optional<int64_t>> rows;
    std::vector<JoinEdge> edges;
    std::string_view what;
  };
  // The last is Q5's shape: a fact table, two dimensions behind it, and a cycle that closes on the
  // relation joined last, which is what makes its two-key join selective.
  for (const Case& c : std::vector<Case>{
           {.rows = {100, 10}, .edges = {Edge(0, 1, 10, 10)}, .what = "one join"},
           {.rows = {1000, 100, 10},
            .edges = {Edge(0, 1, 100, 100), Edge(1, 2, 10, 10)},
            .what = "a chain"},
           {.rows = {1000, 100, 10},
            .edges = {Edge(0, 1, 100, 100), Edge(1, 2, 10, 10), Edge(0, 2, 10, 10)},
            .what = "a triangle"},
           {.rows = {1'000'000, 10, 10, 10},
            .edges = {Edge(0, 1, 10, 10), Edge(0, 2, 10, 10), Edge(0, 3, 10, 10)},
            .what = "a star"},
           {.rows = {100, 200, 300, 400, 500},
            .edges = {Edge(0, 1, 50, 50), Edge(1, 2, 60, 60), Edge(2, 3, 70, 70),
                      Edge(3, 4, 80, 80), Edge(0, 4, 90, 90)},
            .what = "a cycle of five"},
           {.rows = {1'500'000, 2'275'919, 59'986'052, 100'000, 25, 1},
            .edges = {Edge(0, 1, 1'500'000, 1'500'000), Edge(1, 2, 15'000'000, 15'000'000),
                      Edge(2, 3, 100'000, 100'000), Edge(0, 3, 25, 25), Edge(3, 4, 25, 25),
                      Edge(4, 5, 5, 5)},
            .what = "a fact table, its dimensions, and a cycle through the last of them"}}) {
    SCOPED_TRACE(c.what);
    const std::vector<JoinRelation> relations = Relations(c.rows);
    const auto steps = DPccpOrder(relations, c.edges);
    ASSERT_EQ(steps.size(), c.rows.size() - 1);
    EXPECT_EQ(OrderCost(relations, c.edges, steps), OptimalCost(relations, c.edges));
    // And it is at least as good as the rule it replaced, which is the point of having it.
    EXPECT_LE(OrderCost(relations, c.edges, steps),
              OrderCost(relations, c.edges, GreedyOrder(relations, c.edges)));
  }
}

// The rows of a subset, which is what the search compares. Within a pair of relations the largest
// domain of their edges wins; across pairs the divisors multiply.
TEST(JoinOrderTest, SubsetRowsDividesOncePerPair) {
  const auto set_of = [](std::initializer_list<std::size_t> members) {
    RelationSet out;
    for (const std::size_t r : members) {
      out.set(r);
    }
    return out;
  };
  const std::vector<JoinRelation> relations = Relations({1000, 100, 10});
  // One pair, one edge: 1000 x 100 / 100.
  EXPECT_EQ(SubsetRows(relations, std::vector{Edge(0, 1, 100, 100)}, set_of({0, 1})), 1000);
  // A subset of one relation is its own rows, and the empty subset is one row (nothing joined).
  EXPECT_EQ(SubsetRows(relations, std::vector{Edge(0, 1, 100, 100)}, set_of({1})), 100);
  EXPECT_EQ(SubsetRows(relations, std::vector{Edge(0, 1, 100, 100)}, set_of({})), 1);
  // A relation an edge does not reach multiplies in undivided: 1000 x 100 / 100 x 10.
  EXPECT_EQ(SubsetRows(relations, std::vector{Edge(0, 1, 100, 100)}, set_of({0, 1, 2})), 10000);
  // Two edges between the *same* pair are one composite key: the larger domain divides, not their
  // product, so this is 1000 x 100 / 100 rather than / (100 x 5).
  EXPECT_EQ(
      SubsetRows(relations, std::vector{Edge(0, 1, 100, 100), Edge(0, 1, 5, 5)}, set_of({0, 1})),
      1000);
  // Two edges to *different* relations do narrow twice: 1000 x 100 x 10 / (100 x 10).
  EXPECT_EQ(SubsetRows(relations, std::vector{Edge(0, 1, 100, 100), Edge(0, 2, 10, 10)},
                       set_of({0, 1, 2})),
            1000);
  // A key with no value at all empties the join, whether or not the other side has a domain: one
  // side having no value is the whole of the answer, and the unknown side cannot put rows back.
  EXPECT_EQ(SubsetRows(relations, std::vector{Edge(0, 1, 0, 100)}, set_of({0, 1})), 0);
  EXPECT_EQ(SubsetRows(relations, std::vector{Edge(0, 1, std::nullopt, 0)}, set_of({0, 1})), 0);
  EXPECT_EQ(SubsetRows(relations, std::vector{Edge(0, 1, 0, std::nullopt)}, set_of({0, 1})), 0);
  // An edge neither side of which has a domain divides by nothing, so the join reads as the product
  // of its inputs. A domain divides, so standing in the largest domain available -- the relation's
  // rows -- would make the join read as the FEWEST rows it could have rather than the most, which
  // is the one direction this estimate may not err in.
  EXPECT_EQ(SubsetRows(relations, std::vector{Edge(0, 1)}, set_of({0, 1})), 1000 * 100);
  // One side's domain is enough, and it divides alone: the unknown side cannot be fewer than the
  // known one, so the known one is the whole of what the pair's selectivity is known to be. This is
  // the case a derived table always produces, since only a table carries a domain.
  EXPECT_EQ(SubsetRows(relations, std::vector{Edge(0, 1, std::nullopt, 25)}, set_of({0, 1})),
            1000 * 100 / 25);
  EXPECT_EQ(SubsetRows(relations, std::vector{Edge(0, 1, 25, std::nullopt)}, set_of({0, 1})),
            1000 * 100 / 25);
  // A relation of unknown rows still counts as the largest, saturating rather than wrapping.
  EXPECT_EQ(
      SubsetRows(Relations({std::nullopt, std::nullopt}), std::vector{Edge(0, 1)}, set_of({0, 1})),
      kLargest);
}

// Two tight pairs joined by a weak edge: joining each pair first and then the two results carries
// far fewer rows than any chain, so the plan the search chooses is not left-deep at all. The Order
// helper above would reject it, which is the point of checking the shape directly.
TEST(JoinOrderTest, TheSearchChoosesATreeThatIsNotAChain) {
  const std::vector<JoinRelation> relations = Relations({1000, 1000, 1000, 1000});
  // 0-1 and 2-3 narrow to 1000 rows each; 1-2 narrows to nothing, so whichever chain is taken
  // carries a million rows twice, where the two pairs first carry it once.
  const std::vector<JoinEdge> edges = {Edge(0, 1, 1000, 1000), Edge(2, 3, 1000, 1000),
                                       Edge(1, 2, 1, 1)};
  const auto steps = DPccpOrder(relations, edges);
  ASSERT_EQ(steps.size(), 3U);
  EXPECT_EQ(OrderCost(relations, edges, steps), OptimalCost(relations, edges));
  EXPECT_LT(OrderCost(relations, edges, steps),
            OrderCost(relations, edges, GreedyOrder(relations, edges)));
  // The root joins two results, which no chain does.
  EXPECT_TRUE(steps.back().left.step) << "the root's left input is a join";
  EXPECT_TRUE(steps.back().right.step) << "the root's right input is a join";
}

// At the cap the search runs; one relation more and the greedy rule orders the block instead. The
// graph is the pair-of-pairs above with a chain hung off it, so the two choose differently: the
// search finds the bushy root, and the greedy walk cannot.
TEST(JoinOrderTest, TheSearchGivesWayToTheGreedyRuleAboveTheCap) {
  const auto graph = [](std::size_t n) {
    std::vector<JoinEdge> edges = {Edge(0, 1, 1000, 1000), Edge(2, 3, 1000, 1000),
                                   Edge(1, 2, 1, 1)};
    for (std::size_t r = 4; r < n; ++r) {
      edges.push_back(Edge(r - 1, r, 1000, 1000));
    }
    return edges;
  };
  const auto bushy = [](const std::vector<JoinStep>& steps) {
    return std::ranges::any_of(
        steps, [](const JoinStep& step) { return step.left.step && step.right.step; });
  };
  const std::vector<JoinRelation> at_cap =
      Relations(std::vector<std::optional<int64_t>>(kSearchRelations, 1000));
  const auto edges = graph(kSearchRelations);
  const std::vector<JoinStep> searched = DPccpOrder(at_cap, edges);
  ASSERT_EQ(searched.size(), kSearchRelations - 1);
  EXPECT_TRUE(bushy(searched)) << "at the cap the search runs";
  EXPECT_EQ(searched.back().order_source, JoinOrderSource::kDPccp);
  const auto initial = OrderJoins(at_cap, edges);
  ASSERT_EQ(initial.size(), searched.size());
  EXPECT_EQ(initial.back().order_source, JoinOrderSource::kDeferred);
  EXPECT_EQ(Order(initial), Order(GreedyOrder(at_cap, edges)));

  const std::vector<JoinRelation> over_cap =
      Relations(std::vector<std::optional<int64_t>>(kSearchRelations + 1, 1000));
  const std::vector<JoinEdge> over = graph(kSearchRelations + 1);
  const std::vector<JoinStep> fell_back = DPccpOrder(over_cap, over);
  ASSERT_EQ(fell_back.size(), kSearchRelations);
  EXPECT_FALSE(bushy(fell_back)) << "one relation more and the greedy rule orders it";
  EXPECT_EQ(Order(fell_back), Order(GreedyOrder(over_cap, over)));
  const auto fixed = OrderJoins(over_cap, over);
  ASSERT_EQ(fixed.size(), fell_back.size());
  EXPECT_EQ(fixed.back().order_source, JoinOrderSource::kFixed);
  EXPECT_EQ(Order(fixed), Order(fell_back));
}

// Rule 2: of the relations joined to those already joined, the smallest estimate |L| x |R| /
// max(domain) comes next, whatever its own size; every join builds on the relation it adds.
TEST(JoinOrderTest, TheSmallestEstimateJoinsNext) {
  // f(1000) joins a(100) on a key of 1000 values (f's) against 100, and b(10) on 10 values.
  const auto steps = GreedyOrder(Relations({1000, 100, 10}),
                                 std::vector{Edge(0, 1, 1000, 100), Edge(0, 2, 10, 10)});
  EXPECT_EQ(Order(steps), (std::vector<std::size_t>{0, 1, 2}));
  EXPECT_EQ(Estimates(steps), (std::vector<int64_t>{100, 100}));
  EXPECT_EQ(Keys(steps), (std::vector<std::vector<std::size_t>>{{0}, {1}}));
  for (const JoinStep& step : steps) {
    EXPECT_EQ(step.build, BuildSide::kRight);
  }
  // A relation without an edge to the joined ones waits for one: c joins only through b.
  const auto through =
      GreedyOrder(Relations({1000, 5, 100}), std::vector{Edge(1, 2), Edge(0, 2, 100, 100)});
  EXPECT_EQ(Order(through), (std::vector<std::size_t>{0, 2, 1}));
  EXPECT_EQ(Keys(through), (std::vector<std::vector<std::size_t>>{{1}, {0}}));
}

// The domains keep a many-to-many edge (few values on both sides) out of the order while a key edge
// is available (ADR 0022): f(1000) has the key edge to x(500), 500 values on both sides, and the
// many-to-many edge to m(10), 2 values on both sides, whose join gives 5000 rows. With the domains
// x comes first; the control, row counts alone (unknown domains), takes m first.
TEST(JoinOrderTest, AManyToManyEdgeWaitsWhileAKeyEdgeIsAvailable) {
  const std::vector<JoinRelation> relations = Relations({1000, 500, 10});
  const auto with_domains =
      GreedyOrder(relations, std::vector{Edge(0, 1, 500, 500), Edge(0, 2, 2, 2)});
  EXPECT_EQ(Order(with_domains), (std::vector<std::size_t>{0, 1, 2}));
  EXPECT_EQ(Estimates(with_domains), (std::vector<int64_t>{1000, 5000}));
  // The control still takes m first, on row counts alone. What it no longer does is believe that
  // doing so costs 10 rows: with no domain on either edge the steps read as the products of their
  // inputs, 10,000 and 5,000,000, which over-states the true 5,000 twofold where the old reading
  // under-stated it five-hundredfold. An estimate that reads a many-to-many join as a key lookup
  // is how the search comes to pick one.
  const auto rows_only = GreedyOrder(relations, std::vector{Edge(0, 1), Edge(0, 2)});
  EXPECT_EQ(Order(rows_only), (std::vector<std::size_t>{0, 2, 1}));
  EXPECT_EQ(Estimates(rows_only), (std::vector<int64_t>{10'000, 5'000'000}));
}

// Every edge between the relation that joins and those already joined is a key of its join, so the
// edge that closes a cycle is a second key; with several edges the largest domain divides. Ties go
// to the relation first in FROM.
TEST(JoinOrderTest, ACycleGetsASecondKey) {
  // a(1000), b(100), c(10): a-b on 100 values, b-c and a-c on 10. b and c tie at 1000 after a.
  const auto steps =
      GreedyOrder(Relations({1000, 100, 10}),
                  std::vector{Edge(0, 1, 100, 100), Edge(1, 2, 10, 10), Edge(0, 2, 10, 10)});
  EXPECT_EQ(Order(steps), (std::vector<std::size_t>{0, 1, 2}));
  EXPECT_EQ(Keys(steps), (std::vector<std::vector<std::size_t>>{{0}, {1, 2}}));
  EXPECT_EQ(Estimates(steps), (std::vector<int64_t>{1000, 1000}));
  // Two keys between the same relations: the larger domain divides (1000 x 50 / 50).
  const auto pair =
      GreedyOrder(Relations({1000, 50}), std::vector{Edge(0, 1, 5, 5), Edge(1, 0, 50, 20)});
  EXPECT_EQ(Keys(pair), (std::vector<std::vector<std::size_t>>{{0, 1}}));
  EXPECT_EQ(Estimates(pair), (std::vector<int64_t>{1000}));
}

// A relation without rows, or a key without a non-NULL value, makes the join empty: estimate 0,
// which joins first, and everything joined after it is 0 too.
TEST(JoinOrderTest, EmptyInputsEstimateZero) {
  const auto empty =
      GreedyOrder(Relations({1000, 0, 10}), std::vector{Edge(0, 1), Edge(0, 2, 10, 10)});
  EXPECT_EQ(Order(empty), (std::vector<std::size_t>{0, 1, 2}));
  EXPECT_EQ(Estimates(empty), (std::vector<int64_t>{0, 0}));
  const auto all_null =
      GreedyOrder(Relations({1000, 50, 10}), std::vector{Edge(0, 1, 0, 50), Edge(0, 2, 10, 10)});
  EXPECT_EQ(Order(all_null), (std::vector<std::size_t>{0, 1, 2}));
  EXPECT_EQ(Estimates(all_null), (std::vector<int64_t>{0, 0}));
  // A domain that falls back to an empty relation's rows is empty as well.
  const auto none = GreedyOrder(Relations({0, 0}), std::vector{Edge(0, 1)});
  EXPECT_EQ(Order(none), (std::vector<std::size_t>{0, 1}));
  EXPECT_EQ(Estimates(none), (std::vector<int64_t>{0}));
}

// Estimates are computed in 128 bits: they saturate at INT64_MAX instead of overflowing, and are at
// least 1 for inputs with rows. A relation of unknown rows counts as INT64_MAX rows.
TEST(JoinOrderTest, EstimatesSaturateAndStayPositive) {
  constexpr int64_t kHuge = 4'000'000'000'000'000'000;
  const auto huge = GreedyOrder(Relations({kHuge, kHuge}), std::vector{Edge(0, 1, 1, 1)});
  EXPECT_EQ(Estimates(huge), (std::vector<int64_t>{kLargest}));
  const auto unknown =
      GreedyOrder(Relations({std::nullopt, std::nullopt}), std::vector{Edge(0, 1)});
  EXPECT_EQ(Estimates(unknown), (std::vector<int64_t>{kLargest}));
  const auto small = GreedyOrder(Relations({10, 10}), std::vector{Edge(0, 1, 1000, 1000)});
  EXPECT_EQ(Estimates(small), (std::vector<int64_t>{1}));
  // A negative count (no valid footer has one) counts as no row.
  const auto negative = GreedyOrder(Relations({10, -5}), std::vector{Edge(0, 1, -1, 3)});
  EXPECT_EQ(Estimates(negative), (std::vector<int64_t>{0}));
}

TEST(JoinOrderTest, FirstUnconnected) {
  EXPECT_EQ(FirstUnconnected(0, {}), std::nullopt);
  EXPECT_EQ(FirstUnconnected(1, {}), std::nullopt);
  EXPECT_EQ(FirstUnconnected(2, {}), std::optional<std::size_t>(1));
  EXPECT_EQ(FirstUnconnected(3, std::vector{Edge(0, 1)}), std::optional<std::size_t>(2));
  EXPECT_EQ(FirstUnconnected(3, std::vector{Edge(1, 2)}), std::optional<std::size_t>(1));
  EXPECT_EQ(FirstUnconnected(4, std::vector{Edge(2, 3), Edge(0, 2), Edge(3, 1)}), std::nullopt);
  EXPECT_EQ(FirstUnconnected(4, std::vector{Edge(0, 3), Edge(3, 0), Edge(1, 2)}),
            std::optional<std::size_t>(1));
}

// A dv_id-like key: a range of 2^32 values over 96 non-NULL rows.
FakeTable& Sparse(FakeTable& table, int field) {
  return table.WithParts({50, 50})
      .WithStats(0, field,
                 PartStats{.min = 1000, .max = 4'294'968'296, .null_count = 2, .rows = 50})
      .WithStats(1, field, PartStats{.min = 2000, .max = 3000, .null_count = 2, .rows = 50});
}

// KeyDomain: the integer range when every part has exact statistics, capped at the non-NULL rows
// (a sparse key is not 2^32 values); else the largest distinct-count hint when every part has one;
// else unknown.
TEST(JoinOrderTest, KeyDomains) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  FakeTable sparse(schema, 100);
  EXPECT_EQ(KeyDomain(Sparse(sparse, 0), 0), std::optional<int64_t>(96));
  FakeTable dense(schema, 40);
  dense.WithParts({10, 30})
      .WithStats(0, 0, PartStats{.min = 1, .max = 10, .null_count = 0, .rows = 10})
      .WithStats(1, 0, PartStats{.min = 5, .max = 40, .null_count = 20, .rows = 30});
  EXPECT_EQ(KeyDomain(dense, 0), std::optional<int64_t>(20));  // min(40 values, 20 non-NULL rows)
  dense.WithStats(1, 0, PartStats{.min = 5, .max = 40, .null_count = 0, .rows = 30});
  EXPECT_EQ(KeyDomain(dense, 0), std::optional<int64_t>(40));
  // A part of NULLs only adds nothing; NULLs only everywhere is an empty domain.
  FakeTable nulls(schema, 20);
  nulls.WithParts({10, 10})
      .WithStats(0, 0,
                 PartStats{.min = std::nullopt, .max = std::nullopt, .null_count = 10, .rows = 10})
      .WithStats(1, 0, PartStats{.min = -3, .max = 1, .null_count = 3, .rows = 10});
  EXPECT_EQ(KeyDomain(nulls, 0), std::optional<int64_t>(5));
  nulls.WithStats(
      1, 0, PartStats{.min = std::nullopt, .max = std::nullopt, .null_count = 10, .rows = 10});
  EXPECT_EQ(KeyDomain(nulls, 0), std::optional<int64_t>(0));
  // A part without statistics (or with values but no range): the hints, when every part has one.
  FakeTable hinted(schema, 20);
  hinted.WithParts({10, 10})
      .WithStats(0, 0, PartStats{.min = 1, .max = 1000, .null_count = 0, .rows = 10})
      .WithDistinctCount(0, 0, 7)
      .WithDistinctCount(1, 0, 9);
  EXPECT_EQ(KeyDomain(hinted, 0), std::optional<int64_t>(9));
  hinted.WithStats(1, 0, PartStats{.min = std::nullopt, .max = 5, .null_count = 0, .rows = 10});
  EXPECT_EQ(KeyDomain(hinted, 0), std::optional<int64_t>(9));
  FakeTable partial(schema, 20);
  partial.WithParts({10, 10}).WithDistinctCount(1, 0, 4);
  EXPECT_EQ(KeyDomain(partial, 0), std::nullopt);
  EXPECT_EQ(KeyDomain(FakeTable(schema, 5), 0), std::nullopt);  // one part, nothing known
  FakeTable no_parts(schema, 0);
  EXPECT_EQ(KeyDomain(no_parts.WithParts({}), 0), std::optional<int64_t>(0));
}

// KeyDomain over statistics that no Parquet footer gives antb1: a range of 128-bit values (HUGEINT)
// wider than an Int128 saturates, and the non-NULL rows cap it; a part whose min exceeds its max
// has no exact statistics; a part of negative rows adds no value.
TEST(JoinOrderTest, KeyDomainsOfExtremeStatistics) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const Int128 widest = PowerOfTen(38) - 1;  // HUGEINT's 38 digits
  FakeTable wide(schema, 20);
  wide.WithParts({10, 10})
      .WithStats(0, 0, PartStats{.min = -widest, .max = 0, .null_count = 0, .rows = 10})
      .WithStats(1, 0, PartStats{.min = 1, .max = widest, .null_count = 4, .rows = 10});
  EXPECT_EQ(KeyDomain(wide, 0), std::optional<int64_t>(16));
  FakeTable extreme(schema, 10);
  extreme.WithParts({10}).WithStats(
      0, 0, PartStats{.min = kInt128Min, .max = kInt128Max, .null_count = 0, .rows = 10});
  EXPECT_EQ(KeyDomain(extreme, 0), std::optional<int64_t>(10));
  extreme.WithStats(0, 0, PartStats{.min = 0, .max = kInt128Max, .null_count = 0, .rows = 10});
  EXPECT_EQ(KeyDomain(extreme, 0), std::optional<int64_t>(10));

  FakeTable reversed(schema, 20);
  reversed.WithParts({10, 10})
      .WithStats(0, 0, PartStats{.min = 1, .max = 5, .null_count = 0, .rows = 10})
      .WithStats(1, 0, PartStats{.min = 9, .max = 3, .null_count = 0, .rows = 10})
      .WithDistinctCount(0, 0, 4)
      .WithDistinctCount(1, 0, 6);
  EXPECT_EQ(KeyDomain(reversed, 0), std::optional<int64_t>(6));
  FakeTable reversed_alone(schema, 10);
  reversed_alone.WithParts({10}).WithStats(
      0, 0, PartStats{.min = 9, .max = 3, .null_count = 0, .rows = 10});
  EXPECT_EQ(KeyDomain(reversed_alone, 0), std::nullopt);

  FakeTable negative(schema, 10);
  negative.WithParts({10, -3})
      .WithStats(0, 0, PartStats{.min = 1, .max = 50, .null_count = 0, .rows = 10})
      .WithStats(1, 0, PartStats{.min = 1, .max = 50, .null_count = -5, .rows = -3});
  EXPECT_EQ(KeyDomain(negative, 0), std::optional<int64_t>(10));
}

TEST(RowEstimatesTest, TracesFooterFallbacksWithoutRepeatingReads) {
  const auto table = std::make_shared<FakeTable>(testing::AllTypesSchema(), 100);
  table->WithParts({60, 40})
      .WithStats(0, 0, {.min = 70101, .max = 70199, .rows = 60})
      .WithStats(1, 0, {.min = 70199, .max = 70101, .rows = 40})
      .WithDistinctCount(0, 0, 41)
      .WithDistinctCount(1, 0, 17)
      .WithDistinctCount(0, 1, 15);
  testing::TraceRecorder sink;
  PlannerTrace trace(sink);
  trace.Start();
  RowEstimates estimates(&trace);
  for (int i = 0; i < 2; ++i) {
    EXPECT_FALSE(estimates.Range(table, 0).exact);
    EXPECT_EQ(estimates.Column(table, 0).domain, 41);
    EXPECT_EQ(estimates.Column(table, 1).domain, std::nullopt);
  }
  trace.Finish(true);
  EXPECT_EQ(table->stats_reads(), 3);
  EXPECT_EQ(table->distinct_reads(), 4);
  const auto* invalid = sink.Find("column_range", "invalid_range");
  ASSERT_NE(invalid, nullptr);
  EXPECT_EQ(testing::Fact(*invalid, "part"), 1);
  const auto* hint = sink.Find("column_domain", "largest_hint");
  ASSERT_NE(hint, nullptr);
  EXPECT_EQ(testing::Fact(*hint, "domain"), 41);
  const auto* missing = sink.Find("column_domain", "missing_hint");
  ASSERT_NE(missing, nullptr);
  EXPECT_EQ(testing::Fact(*missing, "field"), 1);
  EXPECT_EQ(testing::Fact(*missing, "part"), 1);
  EXPECT_EQ(testing::Fact(*missing, "domain"), -1);
}

TEST(RowEstimatesTest, TracesSetBoundsAndPropagationOfUnknownJoinRows) {
  const auto known = std::make_shared<const LogicalNode>(JoinNode{.estimate = 27});
  const auto unknown = std::make_shared<const LogicalNode>(JoinNode{});
  testing::TraceRecorder sink;
  PlannerTrace trace(sink);
  trace.Start();
  const auto estimate = [&](SetTermKind kind) {
    const LogicalNode set = SetOperationNode{
        .inputs = {known, unknown}, .formula = {{.input = 0}, {.input = 1}, {.kind = kind}}};
    const auto rows = EstimateRows(set, &trace);
    EXPECT_EQ(rows, EstimateRows(set));
    return rows;
  };
  EXPECT_EQ(estimate(SetTermKind::kUnion), std::nullopt);
  EXPECT_EQ(estimate(SetTermKind::kIntersect), 27);
  EXPECT_EQ(estimate(SetTermKind::kIntersectAll), 27);
  EXPECT_EQ(estimate(SetTermKind::kExcept), 27);
  EXPECT_EQ(EstimateRows(UnionAllNode{.inputs = {known, unknown}}, &trace), std::nullopt);
  trace.Finish(true);
  const auto* joined = sink.Find("operator_rows", "stored_join_estimate");
  ASSERT_NE(joined, nullptr);
  EXPECT_NE(joined->node_id, 0U);
  EXPECT_EQ(testing::Fact(*joined, "rows"), 27);
  const auto* sum = sink.Find("set_rows", "union_sum");
  ASSERT_NE(sum, nullptr);
  EXPECT_EQ(testing::Fact(*sum, "rows"), -1);
  EXPECT_NE(sink.Find("operator_rows", "unknown_union_input"), nullptr);
  EXPECT_NE(sink.Find("set_rows", "minimum_known"), nullptr);
  EXPECT_NE(sink.Find("set_rows", "first_operand"), nullptr);
}

// RowEstimates and EstimateRows: a table's exact row count; for a sub-plan, a Scan's table's rows
// through every single-input node, one row for an ungrouped aggregate and a RowCount, and unknown
// for a join.
TEST(JoinOrderTest, RowsOfRelationsAndSubPlans) {
  const auto table = std::make_shared<FakeTable>(testing::AllTypesSchema(), 100);
  ColumnIdSource ids;
  const Binding t =
      Binding::OfTable("t", TableSource{.table = table, .table_name = "t", .span = {}}, ids);
  EXPECT_EQ(RowEstimates{}.Rows(t), std::optional<int64_t>(100));
  const Binding unknown = Binding::OfTable(
      "u",
      TableSource{.table = std::make_shared<FakeTable>(testing::AllTypesSchema(), std::nullopt),
                  .table_name = "u",
                  .span = {}},
      ids);
  EXPECT_EQ(RowEstimates{}.Rows(unknown), std::nullopt);

  const LogicalNodePtr scan = t.Node();
  const auto node = [](auto n) { return std::make_shared<const LogicalNode>(std::move(n)); };
  for (const LogicalNodePtr& above :
       {node(FilterNode{.input = scan}), node(ComputeNode{.input = scan}),
        node(ProjectNode{.input = scan}), node(GroupAggregateNode{.input = scan}),
        node(SortNode{.input = scan}), node(LimitNode{.input = scan, .limit = 3})}) {
    EXPECT_EQ(EstimateRows(*above), std::optional<int64_t>(100)) << NodeName(*above);
  }
  EXPECT_EQ(EstimateRows(*scan), std::optional<int64_t>(100));
  EXPECT_EQ(EstimateRows(RowCountNode{.table = table}), std::optional<int64_t>(1));
  EXPECT_EQ(EstimateRows(JoinNode{.left = scan, .right = scan}), std::nullopt);
  EXPECT_EQ(EstimateRows(SetOperationNode{.inputs = {scan}}), std::nullopt);
  // A dependent join outputs at most its left input's rows, for every kind the unnesting pass
  // admits, so it reads through to that side. The pass rewrites top-down, so this is what the outer
  // of two nested dependent joins has to read to choose a build side at all (ADR 0026).
  EXPECT_EQ(EstimateRows(DependentJoinNode{.left = scan, .right = scan}),
            std::optional<int64_t>(100));
  EXPECT_EQ(EstimateRows(DependentJoinNode{
                .left = node(DependentJoinNode{.left = scan, .right = scan}), .right = scan}),
            std::optional<int64_t>(100))
      << "nested, as the pass meets them";
  EXPECT_EQ(EstimateRows(DependentJoinNode{.left = node(JoinNode{.left = scan, .right = scan}),
                                           .right = scan}),
            std::nullopt)
      << "a join whose own estimate nothing set stays unknown through it";

  const ColumnId count = ids.Next();
  const LogicalNodePtr aggregate =
      node(AggregateNode{.input = node(FilterNode{.input = scan}),
                         .aggregates = {AggregateCall{.kind = AggKind::kCountStar, .id = count}}});
  const Binding sub = Binding::OfPlan(
      "sub", aggregate, {BindingColumn{.name = "n", .id = count, .type = LogicalType::kBigInt}});
  EXPECT_EQ(RowEstimates{}.Rows(sub), std::optional<int64_t>(1));
}

TEST(RowEstimatesTest, TracesAllNullGroupKeyAsAFactorOfOne) {
  const auto table = std::make_shared<FakeTable>(testing::AllTypesSchema(), 10);
  table->WithParts({10})
      .WithStats(0, 0, {.min = 1, .max = 3, .rows = 10})
      .WithStats(0, 1, {.null_count = 10, .rows = 10});
  const std::vector keys{ColumnId{1}, ColumnId{2}};
  const LogicalNode scan = ScanNode{.table = table, .fields = {0, 1}, .ids = keys};
  EXPECT_EQ(DistinctValues(scan, keys), 3);

  testing::TraceRecorder sink;
  PlannerTrace trace(sink);
  trace.Start();
  EXPECT_EQ(DistinctValues(scan, keys, &trace), 3);
  trace.Finish(true);

  std::vector<const TraceEvent*> factors;
  for (const auto& event : sink.events) {
    if (event.rule == "group_key" && event.reason == "estimated_domain") {
      factors.push_back(&event);
    }
  }
  ASSERT_EQ(factors.size(), 2U);
  EXPECT_EQ(testing::Fact(*factors[0], "domain"), 3);
  EXPECT_EQ(testing::Fact(*factors[0], "factor"), 3);
  EXPECT_EQ(testing::Fact(*factors[0], "groups"), 3);
  EXPECT_EQ(testing::Fact(*factors[1], "domain"), 0);
  EXPECT_EQ(testing::Fact(*factors[1], "factor"), 1);
  EXPECT_EQ(testing::Fact(*factors[1], "groups"), 3);
}

TEST(JoinOrderTest, GroupEstimatesDistinguishAliasesFromRepeatedScanOccurrences) {
  const auto table = std::make_shared<FakeTable>(testing::AllTypesSchema(), 100);
  table->WithParts({100}).WithStats(0, 0,
                                    PartStats{.min = 1, .max = 2, .null_count = 0, .rows = 100});
  const auto node = [](auto n) { return std::make_shared<const LogicalNode>(std::move(n)); };
  const auto scan =
      node(ScanNode{.table = table, .fields = {0, 1}, .ids = {ColumnId{1}, kNoColumnId}});
  const auto key = [](std::uint32_t id) { return BoundColumn{.id = ColumnId{id}}; };
  const auto twice = node(
      ProjectNode{.input = scan, .columns = {key(1), key(1)}, .ids = {ColumnId{2}, ColumnId{3}}});
  // Two aliases of a source column have the same values. A reused scan under two inputs can
  // contribute independent values, even if both input plans refer to the same scan object.
  testing::TraceRecorder sink;
  PlannerTrace trace(sink);
  trace.Start();
  EXPECT_EQ(EstimateRows(GroupAggregateNode{.input = twice, .keys = {key(2), key(3)}}, &trace), 3);
  const auto left = node(ProjectNode{.input = scan, .columns = {key(1)}, .ids = {ColumnId{2}}});
  const auto right = node(ProjectNode{.input = scan, .columns = {key(1)}, .ids = {ColumnId{3}}});
  const auto joined = node(JoinNode{.left = left, .right = right, .estimate = 100});
  EXPECT_EQ(EstimateRows(GroupAggregateNode{.input = joined, .keys = {key(2), key(3)}}, &trace), 9);

  const auto unnamed = node(ProjectNode{.input = scan, .columns = {key(1)}, .ids = {kNoColumnId}});
  EXPECT_EQ(EstimateRows(GroupAggregateNode{.input = unnamed, .keys = {key(2)}}, &trace), 100);
  EXPECT_EQ(DistinctValues(*scan, {}), std::nullopt);

  table->WithStats(0, 0, PartStats{.min = 1, .max = std::nullopt, .null_count = 0, .rows = 100});
  EXPECT_EQ(KeyDomain(*table, 0), std::nullopt);
  EXPECT_EQ(EstimateRows(GroupAggregateNode{.input = twice, .keys = {key(2)}}, &trace), 100);
  trace.Finish(true);
  const auto* source = sink.Find("group_key", "source_field");
  ASSERT_NE(source, nullptr);
  EXPECT_EQ(testing::Fact(*source, "domain"), 2);
  EXPECT_EQ(testing::Fact(*source, "null_groups"), 1);
  const auto* alias = sink.Find("group_key", "same_field");
  ASSERT_NE(alias, nullptr);
  EXPECT_EQ(testing::Fact(*alias, "column"), 3);
  EXPECT_EQ(testing::Fact(*alias, "groups"), 3);
  EXPECT_NE(sink.Find("group_key", "reused_scan"), nullptr);
  EXPECT_NE(sink.Find("group_rows", "missing_source"), nullptr);
  EXPECT_NE(sink.Find("group_rows", "inexact_range"), nullptr);
}

// The relation limit's worst cases stay cheap: a chain of 256 relations joins from its largest end,
// one key per step, and a clique of 256 relations takes every edge to the joined ones as keys.
TEST(JoinOrderTest, TwoHundredFiftySixRelations) {
  std::vector<std::optional<int64_t>> rows;
  std::vector<JoinEdge> chain;
  for (std::size_t r = 0; r < kMaxRelations; ++r) {
    rows.emplace_back(1000 + static_cast<int64_t>(r));
    if (r > 0) {
      chain.push_back(Edge(r - 1, r));
    }
  }
  EXPECT_EQ(FirstUnconnected(kMaxRelations, chain), std::nullopt);
  const auto steps = GreedyOrder(Relations(rows), chain);
  ASSERT_EQ(steps.size(), kMaxRelations - 1);
  // The chain joins from its largest end, one relation and one key per step.
  EXPECT_EQ(Order(steps).front(), kMaxRelations - 1);
  for (std::size_t k = 0; k < steps.size(); ++k) {
    EXPECT_EQ(steps[k].right.index, kMaxRelations - 2 - k);
    EXPECT_EQ(steps[k].edges.size(), 1U);
  }

  std::vector<JoinEdge> clique;
  for (std::size_t a = 0; a < kMaxRelations; ++a) {
    for (std::size_t b = a + 1; b < kMaxRelations; ++b) {
      clique.push_back(Edge(a, b, 1000, 1000));
    }
  }
  const auto all =
      GreedyOrder(Relations(std::vector<std::optional<int64_t>>(kMaxRelations, 1000)), clique);
  ASSERT_EQ(all.size(), kMaxRelations - 1);
  EXPECT_EQ(Order(all).front(), 0U);
  for (std::size_t k = 0; k < all.size(); ++k) {
    EXPECT_EQ(all[k].right.index, k + 1);
    EXPECT_EQ(all[k].edges.size(), k + 1) << k;
    EXPECT_EQ(all[k].estimate, 1000);
  }
}

// The sides of the steps, in order.
std::vector<BuildSide> Builds(const std::vector<JoinStep>& steps) {
  std::vector<BuildSide> out;
  out.reserve(steps.size());
  for (const JoinStep& step : steps) {
    out.push_back(step.build);
  }
  return out;
}

// Rule 5 (ADR 0026): a step builds on the relation it adds, unless that relation is more than the
// ratio larger than the relations joined so far, when it builds on them instead. The first step is
// the probe and joins nothing, so its side is the default.
TEST(JoinOrderTest, TheBuildSideIsTheAddedRelationUnlessItIsDecisivelyLarger) {
  // 1000 probes; 10 then 900 join it. One edge of unknown domain, so each estimate is the product
  // over the larger side's rows: joining 10 leaves 1000, and 900 against that is far more than a
  // quarter of it, so the second step builds on the relations joined so far instead.
  const std::vector<JoinEdge> chain = {Edge(0, 1, 1000, 1000), Edge(0, 2, 1000, 1000)};
  const auto steps = GreedyOrder(Relations({1000, 10, 900}), chain);
  EXPECT_EQ(Order(steps), (std::vector<std::size_t>{0, 1, 2}));
  EXPECT_EQ(Estimates(steps), (std::vector<int64_t>{10, 9}));
  // The first step adds 10 rows to 1000: the added relation stays the build side. The second adds
  // 900 rows to an estimate of 10, which is 90x and so decisive: it builds on the left instead.
  EXPECT_EQ(Builds(steps), (std::vector<BuildSide>{BuildSide::kRight, BuildSide::kLeft}));
}

// A near-tie keeps the plan as it was: the ratio exists so that an estimate that is wrong by a
// little cannot move a join that is already right.
//
// Only a third relation can put the larger side on the build: with two, rule 1 makes the larger of
// them the probe, so the relation each step adds is already the smaller one. Here 1000 probes, a
// relation of 10 rows joins it down to an estimate of 10, and the last relation is compared against
// that 10 -- which is how a join of a shrinking pipeline to a whole table arises in a real query.
TEST(JoinOrderTest, AnExplicitBuildSideRatioKeepsTheAddedRelationOnANearTie) {
  const std::vector<JoinEdge> edges = {Edge(0, 1, 1000, 1000), Edge(0, 2, 1000, 1000)};
  const auto last = [&edges](int64_t rows, int64_t ratio = kBuildSideRatio) {
    return Builds(GreedyOrder(Relations({1000, 10, rows}), edges, ratio)).back();
  };
  EXPECT_EQ(last(40, 400), BuildSide::kRight);  // 40 against 10 is 4.0x: not more than the ratio
  EXPECT_EQ(last(41, 400), BuildSide::kLeft);   // 4.1x is
  // At a ratio of 100 hundredths the smaller side always builds, which is ADR 0022's own rule.
  EXPECT_EQ(last(11, 100), BuildSide::kLeft);
  EXPECT_EQ(last(10, 100), BuildSide::kRight);  // equal rows are no reason to move the build
  // A larger ratio trusts the estimates less: at 10x, 4.1x is no longer decisive.
  EXPECT_EQ(last(41, 1000), BuildSide::kRight);
}

// Unknown rows count as the largest for the order (rule 1), but must never decide a build side:
// building on a side that turns out to be large is the mistake the rule exists to avoid.
TEST(JoinOrderTest, AnUnknownOrEmptyEstimateKeepsTheAddedRelationAsTheBuildSide) {
  const std::vector<JoinEdge> edges = {Edge(0, 1, 1000, 1000), Edge(0, 2, 1000, 1000)};
  const auto last = [&edges](std::optional<int64_t> rows) {
    return Builds(GreedyOrder(Relations({1000, 10, rows}), edges)).back();
  };
  // Unknown rows on the side that would build: it counts as the largest for the order, but a side
  // that may turn out to be large is exactly what must not be chosen to build on.
  EXPECT_EQ(last(std::nullopt), BuildSide::kRight);
  // An estimate of no row at all is just as untrustworthy, and an empty build is free either way.
  EXPECT_EQ(Builds(GreedyOrder(Relations({1000, 0, 1000}), edges)).back(), BuildSide::kRight);
}

TEST(JoinOrderDeathTest, TheBuildSideRatioIsAtLeastOne) {
  EXPECT_DEATH((void)GreedyOrder(Relations({1, 2}), std::vector{Edge(0, 1)}, 99),
               "build_side_ratio >= 100");
}

// The build-side rule itself (ADR 0026), which both the join order and the unnesting pass call so
// that they cannot drift. The left input is the side already joined, the right the side added.
TEST(JoinOrderTest, TheDefaultBuildSideRatioBuildsTheSmallerEstimatedSide) {
  EXPECT_EQ(kBuildSideRatio, 100);
  EXPECT_EQ(ChooseBuildSide(100, 101), BuildSide::kLeft);
  EXPECT_EQ(ChooseBuildSide(100, 399), BuildSide::kLeft);
  EXPECT_EQ(ChooseBuildSide(100, 400), BuildSide::kLeft);
  EXPECT_EQ(ChooseBuildSide(100, 401), BuildSide::kLeft);
  EXPECT_EQ(ChooseBuildSide(100, 100), BuildSide::kRight);
  EXPECT_EQ(ChooseBuildSide(101, 100), BuildSide::kRight);
}

TEST(JoinOrderTest, ChooseBuildSideFlipsOnlyOnADecisiveDifference) {
  EXPECT_EQ(ChooseBuildSide(100, 399, 400), BuildSide::kRight);  // explicit 4 keeps 3.99x
  EXPECT_EQ(ChooseBuildSide(100, 401, 400), BuildSide::kLeft);
  EXPECT_EQ(ChooseBuildSide(100, 100), BuildSide::kRight);
  EXPECT_EQ(ChooseBuildSide(400, 100), BuildSide::kRight);  // a smaller right never moves a build
  // At 100 hundredths the smaller side always builds, which is ADR 0022's own rule; a larger ratio
  // trusts the estimates less.
  EXPECT_EQ(ChooseBuildSide(100, 101, 100), BuildSide::kLeft);
  EXPECT_EQ(ChooseBuildSide(100, 100, 100), BuildSide::kRight);
  EXPECT_EQ(ChooseBuildSide(100, 401, 1000), BuildSide::kRight);
  // Unknown on either side, and an estimate of no row, keep the build where it was.
  EXPECT_EQ(ChooseBuildSide(std::nullopt, 1'000'000), BuildSide::kRight);
  EXPECT_EQ(ChooseBuildSide(100, std::nullopt), BuildSide::kRight);
  EXPECT_EQ(ChooseBuildSide(0, 1'000'000), BuildSide::kRight);
  EXPECT_EQ(ChooseBuildSide(100, -1), BuildSide::kRight);
  // 128-bit arithmetic: the largest counts must not overflow into the wrong answer.
  EXPECT_EQ(ChooseBuildSide(1, kLargest), BuildSide::kLeft);
  EXPECT_EQ(ChooseBuildSide(kLargest, kLargest), BuildSide::kRight);
  EXPECT_EQ(ChooseBuildSide(kLargest, 1), BuildSide::kRight);
}

TEST(JoinOrderDeathTest, ChooseBuildSideNeedsARatioOfAtLeastOne) {
  EXPECT_DEATH((void)ChooseBuildSide(1, 2, 99), "build_side_ratio >= 100");
}

// A join's rows are estimated from the estimate the join order left on the node: the domains rule 3
// divides by are not reachable from a plan node, so nothing downstream could recompute it, and a
// join whose estimate was never set stays unknown.
TEST(JoinOrderTest, EstimateRowsReadsAJoinsOwnEstimate) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto scan = [&schema](int64_t rows) {
    return std::make_shared<const LogicalNode>(
        ScanNode{.table = std::make_shared<FakeTable>(schema, rows),
                 .table_name = "t",
                 .fields = {0},
                 .ids = {ColumnId{1}},
                 .span = {}});
  };
  JoinNode join{.kind = JoinKind::kInner, .left = scan(1000), .right = scan(10)};
  EXPECT_EQ(EstimateRows(LogicalNode{join}), std::nullopt);  // nothing estimated it
  join.estimate = 250;
  EXPECT_EQ(EstimateRows(LogicalNode{join}), std::optional<int64_t>(250));
  // A single-input node above it passes the estimate through as an upper bound, which is what lets
  // a pass above a subquery's aggregate see the join below it.
  const auto over = std::make_shared<const LogicalNode>(join);
  EXPECT_EQ(EstimateRows(LogicalNode{GroupAggregateNode{.input = over}}),
            std::optional<int64_t>(250));
}

// A union's rows are its inputs' added up (ADR 0036): saturated, since a sum of two large estimates
// must not wrap into a small one, and unknown where any input's is, since unknown must never read
// as small.
TEST(JoinOrderTest, EstimateRowsAddsAUnionsInputs) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto scan = [&schema](std::optional<int64_t> rows) {
    return std::make_shared<const LogicalNode>(
        ScanNode{.table = std::make_shared<FakeTable>(schema, rows),
                 .table_name = "t",
                 .fields = {0},
                 .ids = {ColumnId{1}},
                 .span = {}});
  };
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  EXPECT_EQ(EstimateRows(UnionAllNode{.inputs = {scan(1000), scan(10), scan(0)}}),
            std::optional<int64_t>(1010));
  EXPECT_EQ(EstimateRows(UnionAllNode{.inputs = {scan(kMax), scan(kMax)}}),
            std::optional<int64_t>(kMax));
  EXPECT_EQ(EstimateRows(UnionAllNode{.inputs = {scan(1000), scan(std::nullopt)}}), std::nullopt);
}

// The footer statistics one column's estimates read (ADR 0026): exact only when every part has
// them, since a part without them could hold any value.
TEST(JoinOrderTest, ColumnRanges) {
  // Two fields: `k` has statistics in every part, `d` is a DECIMAL and so has none anywhere
  // (ADR 0021), which is the case that matters -- an unrelated DECIMAL column in the same scan.
  const auto schema = arrow::schema(
      {arrow::field("k", arrow::int64()), arrow::field("d", arrow::decimal128(15, 2))});
  FakeTable table(schema, 40);
  table.WithParts({10, 30})
      .WithStats(0, 0, PartStats{.min = 1, .max = 10, .null_count = 0, .rows = 10})
      .WithStats(1, 0, PartStats{.min = 5, .max = 40, .null_count = 6, .rows = 30});
  const ColumnRange range = ColumnRangeOf(table, 0);
  EXPECT_TRUE(range.exact);
  EXPECT_EQ(range.min, std::optional<Int128>(1));
  EXPECT_EQ(range.max, std::optional<Int128>(40));
  EXPECT_EQ(range.non_null, 34);  // 10 + (30 - 6)
  // A column whose type has no statistics at all (DECIMAL, VARCHAR: ADR 0021) is not exact, so
  // every predicate on it takes a default factor.
  EXPECT_FALSE(ColumnRangeOf(table, 1).exact);
  EXPECT_EQ(ColumnRangeOf(table, 1).non_null, 0);
  // Nor is a column one of whose parts has none.
  FakeTable partial(schema, 40);
  partial.WithParts({10, 30}).WithStats(
      0, 0, PartStats{.min = 1, .max = 10, .null_count = 0, .rows = 10});
  EXPECT_FALSE(ColumnRangeOf(partial, 0).exact);
  // A part of NULLs only contributes nothing and keeps the column exact.
  FakeTable nulls(schema, 20);
  nulls.WithParts({10, 10})
      .WithStats(0, 0,
                 PartStats{.min = std::nullopt, .max = std::nullopt, .null_count = 10, .rows = 10})
      .WithStats(1, 0, PartStats{.min = 3, .max = 7, .null_count = 0, .rows = 10});
  const ColumnRange only_nulls = ColumnRangeOf(nulls, 0);
  EXPECT_TRUE(only_nulls.exact);
  EXPECT_EQ(only_nulls.min, std::optional<Int128>(3));
  EXPECT_EQ(only_nulls.non_null, 10);
  // A table without parts has nothing to read.
  EXPECT_FALSE(ColumnRangeOf(FakeTable(schema, 40).WithParts({}), 0).exact);
}

Predicate Compare(CompareOp op, Int128 value) {
  return Predicate{.kind = Predicate::Kind::kCompare,
                   .column = BoundColumn{},
                   .op = op,
                   .constant = Constant{.type = LogicalType::kBigInt, .value = value}};
}

// A column of 100 rows whose values run 1 to 100, one row each.
ColumnRange Hundred() { return ColumnRange{.min = 1, .max = 100, .non_null = 100, .exact = true}; }

TEST(RowEstimatesTest, ExplainsSelectivityWithoutRecordingLiteralsOrBounds) {
  const ColumnRange range{.min = 70101, .max = 70199, .non_null = 98, .exact = true};
  const auto value = [](Int128 v) { return Constant{.type = LogicalType::kBigInt, .value = v}; };
  Predicate list{.kind = Predicate::Kind::kIn,
                 .column = BoundColumn{.id = ColumnId{7}},
                 .values = {value(70107), value(70113), value(79101)}};
  testing::TraceRecorder sink;
  PlannerTrace trace(sink, {.rule = "selectivity"});
  trace.Start();
  EXPECT_EQ(PredicateRows(100, list, range, 50, &trace), 4);
  list.kind = Predicate::Kind::kNotIn;
  EXPECT_EQ(PredicateRows(100, list, range, 50, &trace), 96);
  EXPECT_EQ(PredicateRows(100, list, {}, std::nullopt, &trace), 90);
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kLt, 70150), range, 50, &trace), 49);
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kEq, 79101), range, 50, &trace), 0);
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kGe, kInt128Min), range, 50, &trace), 33);
  trace.Finish(true);
  const auto* in = sink.Find("selectivity", "list_domain");
  ASSERT_NE(in, nullptr);
  EXPECT_EQ(testing::Fact(*in, "column"), 7);
  EXPECT_EQ(testing::Fact(*in, "matching"), 2);
  EXPECT_EQ(testing::Fact(*in, "excluded"), 1);
  EXPECT_NE(sink.Find("selectivity", "list_complement"), nullptr);
  const auto* fallback = sink.Find("selectivity", "list_default");
  ASSERT_NE(fallback, nullptr);
  EXPECT_EQ(testing::Fact(*fallback, "default_percent"), 90);
  EXPECT_NE(sink.Find("selectivity", "range_fraction"), nullptr);
  EXPECT_NE(sink.Find("selectivity", "outside_range"), nullptr);
  EXPECT_NE(sink.Find("selectivity", "range_overflow"), nullptr);
  for (const auto& event : sink.events) {
    if (event.rule == "selectivity") {
      for (const auto& fact : event.evidence) {
        EXPECT_LT(fact.value, 70101) << fact.key;
      }
    }
  }
}

// PredicateRows over a range the footers give exactly: the part of the range the comparison admits.
TEST(JoinOrderTest, PredicateRowsFromAnExactRange) {
  const ColumnRange range = Hundred();
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kLt, 51), range, 100), 50);  // 1..50
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kLe, 50), range, 100), 50);
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kGt, 50), range, 100), 50);  // 51..100
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kGe, 51), range, 100), 50);
  // A constant outside the range admits all of it or none of it, and never more rows than there
  // are.
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kLt, 1000), range, 100), 100);
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kGt, 1000), range, 100), 0);
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kLt, -5), range, 100), 0);
  // Equality divides by the domain; inequality keeps the rest.
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kEq, 7), range, 100), 1);
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kNe, 7), range, 100), 99);
  // An estimate never reaches no row from a comparison that admits part of the range: a relation
  // estimated at nothing would be ordered first and stop every later estimate.
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kEq, 7), range, 1000), 1);
  EXPECT_EQ(PredicateRows(0, Compare(CompareOp::kEq, 7), range, 100), 0);
}

// A column whose footer range excludes the constant decides the predicate outright: an equality
// matches no row, and its complement excludes none. Without this a column of one distinct value
// estimates `col <> other` at almost no rows, which orders that relation first and then builds on
// the wrong side of its joins -- a plan strictly worse than the unfiltered footer count gave.
TEST(JoinOrderTest, PredicateRowsUsesTheRangeForEqualityAndItsComplement) {
  // 100 rows whose only value is 1, as a constant column's footers report it.
  const ColumnRange one{.min = 1, .max = 1, .non_null = 100, .exact = true};
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kEq, 7), one, 1), 0);    // cannot match
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kNe, 7), one, 1), 100);  // excludes nothing
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kEq, 1), one, 1), 100);  // the only value
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kNe, 1), one, 1), 1);    // floored, not 0
  // The complement never reaches no row even where the match saturates, because a relation
  // estimated at no row is ordered first and makes every later estimate 0 as well.
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kNe, 50), Hundred(), 1), 1);
  Predicate in{.kind = Predicate::Kind::kIn, .column = BoundColumn{}};
  const auto value = [](Int128 v) { return Constant{.type = LogicalType::kBigInt, .value = v}; };
  in.values = {value(7), value(8)};
  EXPECT_EQ(PredicateRows(100, in, one, 1), 0);  // no listed value is in the range
  in.kind = Predicate::Kind::kNotIn;
  EXPECT_EQ(PredicateRows(100, in, one, 1), 100);
  // A value inside the range counts; one outside does not.
  in.values = {value(1), value(8)};
  EXPECT_EQ(PredicateRows(100, in, one, 1), 1);  // NOT IN (1, 8): only 1 can match
  in.kind = Predicate::Kind::kIn;
  EXPECT_EQ(PredicateRows(100, in, one, 1), 100);  // IN (1, 8): 1 matches every row
  // Without an exact range no value can be excluded, so the factors apply as before.
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kNe, 7), ColumnRange{}, std::nullopt), 90);
}

// The whole point of the complement floor, at the level the orderer sees: a filter that keeps every
// row must not make its relation look empty, because an empty estimate is ordered first and then
// every later estimate and build side in the block follows from it.
TEST(JoinOrderTest, AKeepEverythingFilterDoesNotCollapseTheOrder) {
  const ColumnRange one{.min = 1, .max = 1, .non_null = 100'000, .exact = true};
  const int64_t kept = PredicateRows(100'000, Compare(CompareOp::kNe, 0), one, 1);
  EXPECT_EQ(kept, 100'000);
  // 100,000 rows against a 100-row dimension and a 7-row one: the big relation still probes, and
  // each step still builds on the relation it adds.
  const auto steps =
      GreedyOrder(Relations({kept, 100, 7}), std::vector{Edge(0, 1, 100, 100), Edge(0, 2, 7, 7)});
  EXPECT_EQ(Order(steps), (std::vector<std::size_t>{0, 1, 2}));
  EXPECT_EQ(Builds(steps), (std::vector<BuildSide>{BuildSide::kRight, BuildSide::kRight}));
}

// The range arithmetic is guarded. Once the span is computable, a constant inside the range cannot
// overflow the subtraction -- the difference is at most the span -- so the case that can is a
// narrow range and a constant far outside it, which is where `max - constant` runs away. No Parquet
// column and no bound literal reach it today, a constant being typed as its column, so this pins
// the same defensive arithmetic KeyDomain already carries rather than a live case.
TEST(JoinOrderTest, PredicateRowsGuardsIts128BitArithmetic) {
  const ColumnRange narrow{.min = 0, .max = 10, .non_null = 100, .exact = true};
  // `>= kInt128Min` admits every value, and `max - kInt128Min` is what would overflow.
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kGe, kInt128Min), narrow, 100), 33);
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kGt, kInt128Min), narrow, 100), 33);
  // The mirror is asymmetric, because the subtrahend differs: `< kInt128Max` computes
  // `kInt128Max - min`, which fits and so admits every value exactly; `<= kInt128Max` then adds one
  // for the closed bound, and that is what overflows.
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kLt, kInt128Max), narrow, 100), 100);
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kLe, kInt128Max), narrow, 100), 33);
  // A constant just outside the range still computes exactly, so the guard does not fire early.
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kGe, -1), narrow, 100), 100);
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kLt, 11), narrow, 100), 100);
  // A range whose own span overflows is not a range at all: the span guard takes it first.
  const ColumnRange unbounded{.min = kInt128Min, .max = kInt128Max, .non_null = 100, .exact = true};
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kGe, 0), unbounded, 100), 33);
  // The product guard: with the span computable, `rows` times a numerator that wide overflows
  // before the division brings it back, and keeping every row errs toward the plan it already had.
  const ColumnRange wide{.min = 0, .max = kInt128Max - 1, .non_null = 100, .exact = true};
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kGe, 0), wide, 100), 100);
}

// Without statistics every shape takes its documented default factor, and the shapes the footers
// never cover take one always.
TEST(JoinOrderTest, PredicateRowsFromTheDefaultFactors) {
  const ColumnRange none;
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kEq, 7), none, std::nullopt), 10);  // 1 in 10
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kNe, 7), none, std::nullopt), 90);
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kLt, 7), none, std::nullopt), 33);
  // A domain is enough for equality even with no range to compare against.
  EXPECT_EQ(PredicateRows(100, Compare(CompareOp::kEq, 7), none, 4), 25);
  Predicate in{.kind = Predicate::Kind::kIn, .column = BoundColumn{}};
  in.values = {Constant{}, Constant{}, Constant{}};
  EXPECT_EQ(PredicateRows(100, in, none, 10), 30);  // 3 of 10 values
  EXPECT_EQ(PredicateRows(100, in, none, 2), 100);  // never more rows than there are
  in.kind = Predicate::Kind::kNotIn;
  EXPECT_EQ(PredicateRows(100, in, none, 10), 70);
  // A pattern match, two columns compared and a computed BOOLEAN have no statistics to read.
  EXPECT_EQ(PredicateRows(100, Predicate{.kind = Predicate::Kind::kLike, .column = BoundColumn{}},
                          Hundred(), 100),
            25);
  EXPECT_EQ(
      PredicateRows(100, Predicate{.kind = Predicate::Kind::kNotLike, .column = BoundColumn{}},
                    Hundred(), 100),
      75);  // the complement of LIKE's quarter
  EXPECT_EQ(PredicateRows(100, Predicate{.kind = Predicate::Kind::kCompareColumns}, Hundred(), 100),
            50);
  EXPECT_EQ(PredicateRows(100, Predicate{.kind = Predicate::Kind::kIsTrue, .column = BoundColumn{}},
                          Hundred(), 100),
            50);
  // IS NOT NULL reads the null count when it is exact, and a default factor otherwise.
  const Predicate not_null{.kind = Predicate::Kind::kIsNotNull, .column = BoundColumn{}};
  EXPECT_EQ(PredicateRows(100, not_null, ColumnRange{.non_null = 60, .exact = true}, 100), 60);
  EXPECT_EQ(PredicateRows(100, not_null, none, std::nullopt), 90);
  // IS NULL is its complement: the NULL rows when the null count is exact.
  const Predicate is_null{.kind = Predicate::Kind::kIsNull, .column = BoundColumn{}};
  EXPECT_EQ(PredicateRows(100, is_null, ColumnRange{.non_null = 60, .exact = true}, 100), 40);
  EXPECT_EQ(PredicateRows(100, is_null, none, std::nullopt), 10);
  // Rows another conjunct cut below the table's non-NULL count still keep one row, never none.
  EXPECT_EQ(PredicateRows(40, is_null, ColumnRange{.non_null = 60, .exact = true}, 100), 1);
  // A folded conjunct that is true for no row keeps none, whatever the statistics say.
  EXPECT_EQ(PredicateRows(100, Predicate{.kind = Predicate::Kind::kFalse}, Hundred(), 100), 0);
}

TEST(JoinOrderDeathTest, EdgesJoinTwoRelationsOfTheBlock) {
  EXPECT_DEATH((void)GreedyOrder(Relations({1, 2}), std::vector{Edge(1, 1)}), "edge.a != edge.b");
  EXPECT_DEATH((void)GreedyOrder(Relations({1, 2}), std::vector{Edge(0, 2)}), "edge.b < relations");
  EXPECT_DEATH((void)FirstUnconnected(2, std::vector{Edge(3, 0)}), "edge.a < relations");
}

// Relations no edge connects are a cross product (ADR 0040): each part the edges connect is
// ordered on its own, keyed joins only, and the parts are crossed left-deep -- the part of the
// most rows (an unknown count as the most) first, the others from the fewest rows up, each the
// right input and the build of a cross step whose edges are empty and whose estimate is the
// product. The same with every search mode.
TEST(JoinOrderTest, DisconnectedPartsCrossLeftDeep) {
  for (const auto& [name, search] : kJoinOrderNames) {
    SCOPED_TRACE(name);
    // A keyed pair and a relation apart: the pair joins first, then the cross.
    const auto pair_and_one = OrderJoins(Relations({1000, 10, 5}), std::vector{Edge(0, 1, 10, 10)},
                                         kBuildSideRatio, search);
    ASSERT_EQ(pair_and_one.size(), 2U);
    EXPECT_EQ(pair_and_one[0].edges, (std::vector<std::size_t>{0}));
    EXPECT_TRUE(pair_and_one[1].edges.empty());
    EXPECT_TRUE(pair_and_one[1].left.step);
    EXPECT_EQ(pair_and_one[1].left.index, 0U);
    EXPECT_FALSE(pair_and_one[1].right.step);
    EXPECT_EQ(pair_and_one[1].right.index, 2U);
    EXPECT_EQ(pair_and_one[1].build, BuildSide::kRight);
    EXPECT_EQ(pair_and_one[1].estimate, 5000);
    // No edge at all: the unknown relation first, then the others from the fewest rows up.
    const auto loose = OrderJoins(Relations({7, std::nullopt, 3, 50}), {}, kBuildSideRatio, search);
    EXPECT_EQ(Order(loose), (std::vector<std::size_t>{1, 2, 0, 3}));
    for (const JoinStep& step : loose) {
      EXPECT_TRUE(step.edges.empty());
      EXPECT_EQ(step.build, BuildSide::kRight) << "each cross builds one part";
    }
    // Two keyed parts: the larger is the probe, the smaller one's root the build of the cross.
    const auto two_parts =
        OrderJoins(Relations({100, 10, 1000, 20}),
                   std::vector{Edge(0, 1, 10, 10), Edge(2, 3, 20, 20)}, kBuildSideRatio, search);
    ASSERT_EQ(two_parts.size(), 3U);
    const JoinStep& cross = two_parts.back();
    EXPECT_TRUE(cross.edges.empty());
    ASSERT_TRUE(cross.left.step);
    ASSERT_TRUE(cross.right.step);
    EXPECT_EQ(two_parts[cross.left.index].edges, (std::vector<std::size_t>{1})) << "2-3 first";
    EXPECT_EQ(two_parts[cross.right.index].edges, (std::vector<std::size_t>{0}));
    EXPECT_EQ(cross.estimate, 1000 * 100);
    // A part of three relations after a part of two: its own steps come after the first part's,
    // so its operands are renumbered by that offset and its edges back to the block's.
    const auto three =
        OrderJoins(Relations({10, 20, 1000, 50, 5}),
                   std::vector{Edge(0, 1, 10, 10), Edge(2, 3, 50, 50), Edge(3, 4, 5, 5)},
                   kBuildSideRatio, search);
    ASSERT_EQ(three.size(), 4U);
    std::vector<std::size_t> seen_edges;
    for (std::size_t k = 0; k < three.size(); ++k) {
      for (const JoinOperand& operand : {three[k].left, three[k].right}) {
        if (operand.step) {
          EXPECT_LT(operand.index, k) << "step " << k << " reads a later step";
        } else {
          EXPECT_LT(operand.index, 5U);
        }
      }
      seen_edges.insert(seen_edges.end(), three[k].edges.begin(), three[k].edges.end());
    }
    std::ranges::sort(seen_edges);
    EXPECT_EQ(seen_edges, (std::vector<std::size_t>{0, 1, 2}))
        << "every edge, in the block's numbers";
    EXPECT_EQ(three[0].edges, (std::vector<std::size_t>{0})) << "the first part, first in FROM";
    const JoinStep& second = three[2];  // the three-relation part's second step
    EXPECT_TRUE((second.left.step && second.left.index == 1) ||
                (second.right.step && second.right.index == 1))
        << "it joins the part's first step, step 1 after the offset";
    EXPECT_TRUE(three[3].edges.empty());
  }
}

// A connected graph never crosses, however a cross would estimate (ADR 0040's OJ4b update): two
// small relations that an edge joins to a large one each join it on their own keys.
TEST(JoinOrderTest, AConnectedGraphNeverCrosses) {
  const std::vector<JoinRelation> star = Relations({1'000'000, 10, 10});
  const std::vector<JoinEdge> edges = {Edge(0, 1, 10, 10), Edge(0, 2, 10, 10)};
  for (const auto& [name, search] : kJoinOrderNames) {
    SCOPED_TRACE(name);
    for (const JoinStep& step : OrderJoins(star, edges, kBuildSideRatio, search)) {
      EXPECT_FALSE(step.edges.empty());
    }
  }
}

TEST(JoinGraphDeathTest, RejectsEmptyOrOverlappingEndpointsAtConstruction) {
  constexpr JoinMask kA = JoinVertex(0);
  constexpr JoinMask kB = JoinVertex(1);
  constexpr JoinMask kC = JoinVertex(2);
  EXPECT_DEATH((void)JoinHyperedge(0, kB, JoinPredicateId{0}), "left != 0");
  EXPECT_DEATH((void)JoinHyperedge(kA, 0, JoinPredicateId{0}), "right != 0");
  EXPECT_DEATH((void)JoinHyperedge(kA | kB, kB | kC, JoinPredicateId{0}), "left & right");
}

TEST(JoinGraphTest, AHyperedgeNeedsBothEntireEndpointsInEitherOrientation) {
  constexpr JoinMask kA = JoinVertex(0);
  constexpr JoinMask kB = JoinVertex(1);
  constexpr JoinMask kC = JoinVertex(2);
  constexpr JoinMask kD = JoinVertex(3);
  const JoinHyperedge first(kA | kB, kC, JoinPredicateId{7});
  const JoinHyperedge second(kA | kB, kC, JoinPredicateId{9});
  EXPECT_NE(first.predicate(), second.predicate());
  EXPECT_TRUE(first.Crosses(kA | kB, kC | kD));
  EXPECT_TRUE(first.Crosses(kC, kA | kB | kD));
  EXPECT_FALSE(first.Crosses(kA, kC));
  EXPECT_FALSE(first.Crosses(kA, kB | kC));
  EXPECT_FALSE(first.Crosses(kA | kB | kC, kD));
}

TEST(JoinGraphTest, EdgesWithoutColumnIdsRemainIndependentPredicates) {
  // Missing column IDs are not an equality class. Inferring a path through them would
  // connect A to C and change the NULL mode of the second predicate.
  std::vector edges = {Edge(0, 1, 5, 5), Edge(1, 2, 5, 5)};
  edges.back().null_equal = true;
  InferJoinEdges(edges);
  ASSERT_EQ(edges.size(), 2U);
  EXPECT_FALSE(edges.front().null_equal);
  EXPECT_TRUE(edges.back().null_equal);
  const auto steps = DPccpOrder(Relations({100, 5, 2}), edges);
  EXPECT_EQ(Keys(steps), (std::vector<std::vector<std::size_t>>{{1}, {0}}));
}

TEST(JoinCostModelDeathTest, SplitsNeedTwoNonemptyDisjointInputs) {
  const auto relations = Relations({5, 5});
  const std::vector edges = {Edge(0, 1)};
  JoinCostModel model(relations, edges);
  constexpr JoinMask kA = JoinVertex(0);
  constexpr JoinMask kB = JoinVertex(1);
  EXPECT_DEATH((void)model.StepCost(0, kB), "left != 0");
  EXPECT_DEATH((void)model.StepCost(kA, 0), "right != 0");
  EXPECT_DEATH((void)model.StepCost(kA | kB, kB), "left & right");
}

TEST(JoinCostModelTest, ChargeLiveBytesAndDiscountEachSubsetOnce) {
  const auto relations = Relations({5, 5, 2});
  const std::vector edges = {Edge(0, 1, 5, 5), Edge(1, 2, 2, 2)};
  constexpr JoinMask kA = JoinVertex(0);
  constexpr JoinMask kB = JoinVertex(1);
  constexpr JoinMask kC = JoinVertex(2);
  const RelationSet ab{kA | kB};
  const RelationSet bc{kB | kC};
  const std::vector comparisons = {ab, bc};
  const std::vector<JoinCostColumn> columns = {{.relation = 0, .bytes = 4, .uses = {ab}},
                                               {.relation = 1, .bytes = 8, .needed_above = true},
                                               {.relation = 2, .bytes = 4, .uses = {bc}}};
  JoinCostModel model(relations, edges, {.comparisons = comparisons, .columns = columns});
  // Equal row counts charge the right build. Gather all five pairs and keep three rows.
  EXPECT_EQ(model.StepCost(kA, kB), (5 * 16) + (5 * (12 + 16)) + (3 * 16));
  EXPECT_EQ(model.StepCost(kB, kA), (5 * 12) + (5 * (12 + 16)) + (3 * 16));
  // A is dead after AB. The first comparison reduces the second gather, but the second
  // comparison does not halve the survivors again. Child costs belong to the enumerator.
  EXPECT_EQ(model.StepCost(kA | kB, kC), (2 * 12) + (3 * (16 + 12)) + (3 * 16));
  EXPECT_EQ(model.Rows(kA | kB | kC), 5);
  JoinCostModel rows_only(relations, edges, {.columns = columns});
  EXPECT_EQ(rows_only.StepCost(kA | kB, kC), 5 + 2);
}

TEST(RowEstimatesTest, StackedScanFiltersUsePhysicalFieldsAndTheStrongestRestriction) {
  const auto table = std::make_shared<FakeTable>(
      arrow::schema({arrow::field("unused", arrow::int64()), arrow::field("k", arrow::int64())}),
      100);
  table->WithParts({100}).WithStats(0, 1, PartStats{.min = 1, .max = 100, .rows = 100});
  constexpr ColumnId kKey{42};
  const auto scan =
      std::make_shared<const LogicalNode>(ScanNode{.table = table, .fields = {1}, .ids = {kKey}});
  const auto filter = [](const LogicalNodePtr& input, int64_t limit) {
    Predicate predicate = Compare(CompareOp::kLe, limit);
    predicate.column->id = kKey;
    return std::make_shared<const LogicalNode>(
        FilterNode{.input = input, .predicates = {predicate}});
  };
  const auto filtered = filter(filter(scan, 20), 50);
  RowEstimates estimates;
  EXPECT_EQ(estimates.Rows(*filtered), 100);
  EXPECT_EQ(estimates.FilteredScanRows(*filtered, 100), 20);
}

Predicate EqualsOne(ColumnId id) {
  auto predicate = Compare(CompareOp::kEq, 1);
  predicate.column = BoundColumn{.id = id};
  return predicate;
}

TEST(RowEstimatesTest, CombinesEqualityAndInOnlyAcrossDistinctKnownDomains) {
  const auto table = std::make_shared<FakeTable>(
      arrow::schema({arrow::field("a", arrow::int64()), arrow::field("b", arrow::int64()),
                     arrow::field("c", arrow::int64()), arrow::field("unknown", arrow::int64())}),
      100);
  table->WithStats(0, 0, {.min = 1, .max = 3, .rows = 100})
      .WithStats(0, 1, {.min = 1, .max = 8, .rows = 100})
      .WithStats(0, 2, {.min = 1, .max = 2, .rows = 100});
  constexpr ColumnId kA{9};
  constexpr ColumnId kAlias{8};
  constexpr ColumnId kB{7};
  constexpr ColumnId kC{6};
  constexpr ColumnId kUnknown{5};
  const auto scan = std::make_shared<const LogicalNode>(
      ScanNode{.table = table, .fields = {2, 1, 0, 0, 3}, .ids = {kC, kB, kAlias, kA, kUnknown}});
  const auto two = [](ColumnId id) {
    const auto value = [](Int128 v) { return Constant{.type = LogicalType::kBigInt, .value = v}; };
    return Predicate{.kind = Predicate::Kind::kIn,
                     .column = BoundColumn{.id = id},
                     .values = {value(1), value(2)}};
  };
  const auto lower = std::make_shared<const LogicalNode>(
      FilterNode{.input = scan, .predicates = {EqualsOne(kC), two(kAlias), two(kB)}});
  const FilterNode stacked{.input = lower, .predicates = {EqualsOne(kA), two(kB)}};
  RowEstimates estimates;
  constexpr auto kMode = ScanFilterMode::kDistinctDomains;
  EXPECT_EQ(estimates.FilteredScanRows(stacked, 100), 25);
  // Domain order gives 50 * 33 / 100 = 16, then 16 * 25 / 100 = 4.
  // Predicate order could give 3. Count neither the alias nor the duplicate twice.
  EXPECT_EQ(estimates.FilteredScanRows(stacked, 100, kMode), 4);
  testing::TraceRecorder sink;
  PlannerTrace trace(sink);
  trace.Start();
  RowEstimates traced(&trace);
  EXPECT_EQ(traced.FilteredScanRows(stacked, 100), 25);
  EXPECT_EQ(traced.FilteredScanRows(stacked, 100, kMode), 4);
  trace.Finish(true);
  const auto* alias = sink.Find("filter_factor", "correlated_domain");
  ASSERT_NE(alias, nullptr);
  EXPECT_EQ(testing::Fact(*alias, "column"), std::to_underlying(kAlias));
  EXPECT_EQ(testing::Fact(*alias, "first_column"), std::to_underlying(kA));
  EXPECT_EQ(testing::Fact(*alias, "strongest"), 33);
  EXPECT_NE(sink.Find("filter_factor", "cap_only"), nullptr);
  EXPECT_NE(sink.Find("filter_rows", "strongest"), nullptr);
  const auto* product = sink.Find("filter_rows", "combined_domains");
  ASSERT_NE(product, nullptr);
  EXPECT_EQ(testing::Fact(*product, "domains"), 3);
  EXPECT_EQ(testing::Fact(*product, "kept"), 4);
  const auto rows = [&](std::vector<Predicate> predicates) {
    return estimates.FilteredScanRows(
        FilterNode{.input = scan, .predicates = std::move(predicates)}, 100, kMode);
  };
  EXPECT_EQ(rows({EqualsOne(kA), two(kB), EqualsOne(kC)}), 4);
  // A default selectivity or a range can cap the estimate but cannot multiply it.
  EXPECT_EQ(rows({EqualsOne(kA), EqualsOne(kUnknown)}), 10);
  EXPECT_EQ(rows({EqualsOne(kA), two(kB), two(kUnknown)}), 8);
  auto range = Compare(CompareOp::kLe, 2);
  range.column = BoundColumn{.id = kB};
  EXPECT_EQ(rows({EqualsOne(kA), range}), 25);
  range.constant.value = Int128{0};
  EXPECT_EQ(rows({EqualsOne(kA), range}), 0);
}

TEST(RowEstimatesTest, DistinctDomainsWidenProductsAndPreserveEmptyInputs) {
  const auto rows = [](int64_t count, int64_t second_min = 0) {
    const auto table = std::make_shared<FakeTable>(
        arrow::schema({arrow::field("a", arrow::int64()), arrow::field("b", arrow::int64())}),
        count);
    table->WithStats(0, 0, {.min = 1, .max = 2, .rows = count})
        .WithStats(0, 1, {.min = second_min, .max = second_min + 1, .rows = count});
    const auto scan = std::make_shared<const LogicalNode>(
        ScanNode{.table = table, .fields = {0, 1}, .ids = {ColumnId{1}, ColumnId{2}}});
    const FilterNode filtered{.input = scan,
                              .predicates = {EqualsOne(ColumnId{1}), EqualsOne(ColumnId{2})}};
    RowEstimates estimates;
    return estimates.FilteredScanRows(filtered, count, ScanFilterMode::kDistinctDomains);
  };
  EXPECT_EQ(rows(0), 0);
  EXPECT_EQ(rows(2), 1);
  EXPECT_EQ(rows(kLargest), kLargest / 4);
  // Matching marginal statistics cannot distinguish copies from independent columns.
  EXPECT_EQ(rows(100, 1), 50);
}

TEST(RowEstimatesTest, ScanFiltersNeedAnIdentifiablePhysicalField) {
  const auto table = std::make_shared<FakeTable>(testing::AllTypesSchema(), 100);
  RowEstimates estimates;
  const auto estimate = [&](ScanNode scan) {
    Predicate predicate = Compare(CompareOp::kEq, 1);
    predicate.column->id = ColumnId{7};
    const FilterNode filter{.input = std::make_shared<const LogicalNode>(std::move(scan)),
                            .predicates = {predicate}};
    return estimates.FilteredScanRows(filter, 100);
  };
  // An unresolved field must not receive the default equality discount.
  EXPECT_EQ(estimate(ScanNode{.fields = {0}, .ids = {ColumnId{7}}}), 100);
  EXPECT_EQ(estimate(ScanNode{.table = table, .ids = {ColumnId{7}}}), 100);
  EXPECT_EQ(estimate(ScanNode{.table = table, .fields = {0}, .ids = {ColumnId{8}}}), 100);
  EXPECT_EQ(estimate(ScanNode{.table = table, .fields = {0}, .ids = {ColumnId{7}}}), 10);
  // A folded false condition needs no statistics, but a projection still ends a scan stack.
  const auto scan = std::make_shared<const LogicalNode>(ScanNode{.table = table});
  const auto project = std::make_shared<const LogicalNode>(ProjectNode{.input = scan});
  const Predicate reject{.kind = Predicate::Kind::kFalse};
  EXPECT_EQ(estimates.FilteredScanRows(FilterNode{.input = scan, .predicates = {reject}}, 100), 0);
  EXPECT_EQ(estimates.FilteredScanRows(FilterNode{.input = project, .predicates = {reject}}, 100),
            100);
}

TEST(JoinOrderTest, SearchAndBuildUseDifferentEstimatesForACycle) {
  const auto relations = Relations({1000, 10, 100, 5});
  const std::vector edges = {Edge(0, 1, 1000, 10), Edge(0, 2, 100, 100), Edge(1, 2, 10, 10),
                             Edge(2, 3, 5, 5)};
  const auto steps = DPccpOrder(relations, edges);
  EXPECT_EQ(Order(steps), (std::vector<std::size_t>{0, 1, 2, 3}));
  EXPECT_EQ(Keys(steps), (std::vector<std::vector<std::size_t>>{{0}, {1, 2}, {3}}));
  // Dividing by both independent keys into C gives the search 10 * 100 / 100 / 10 = 1 row.
  // Each step costs its output plus its smaller input.
  EXPECT_EQ(OrderCost(relations, edges, steps), (10 + 10) + (1 + 10) + (1 + 1));
  // The emitted join uses only the largest divisor, so its ten rows make D the final build.
  EXPECT_EQ(Estimates(steps), (std::vector<int64_t>{10, 10, 10}));
  EXPECT_EQ(Builds(steps),
            (std::vector<BuildSide>{BuildSide::kRight, BuildSide::kLeft, BuildSide::kRight}));
}

TEST(JoinOrderTest, LivePayloadChangesTheOrderWithoutDiscountingEmittedRows) {
  const auto relations = Relations({100, 25, 100});
  const std::vector edges = {Edge(0, 1, 50, 25), Edge(0, 2, 100, 100)};
  RelationSet ab;
  ab.set(0).set(1);
  RelationSet ac;
  ac.set(0).set(2);
  const std::vector comparisons = {ac};
  // A key on each side of each join and two more columns for the A-C inequality.
  std::vector<JoinCostColumn> columns = {
      {.relation = 0, .bytes = 8, .uses = {ab}}, {.relation = 1, .bytes = 8, .uses = {ab}},
      {.relation = 0, .bytes = 8, .uses = {ac}}, {.relation = 2, .bytes = 8, .uses = {ac}},
      {.relation = 0, .bytes = 8, .uses = {ac}}, {.relation = 2, .bytes = 8, .uses = {ac}}};
  const auto search = [&] {
    return OrderJoins(relations, edges, kBuildSideRatio, JoinOrderSearch::kDPccp,
                      {.comparisons = comparisons, .columns = columns});
  };
  // With only keys and comparison columns, joining B first halves the rows gathered for A-C.
  EXPECT_EQ(Order(search()), (std::vector<std::size_t>{0, 1, 2}));
  // Carrying B's output through the gather makes A-C first cheaper (11,000 vs 11,800 bytes).
  columns.push_back({.relation = 1, .bytes = 32, .needed_above = true});
  const auto steps = search();
  EXPECT_EQ(Order(steps), (std::vector<std::size_t>{0, 2, 1}));
  EXPECT_EQ(Estimates(steps), (std::vector<int64_t>{100, 50}));
}

TEST(JoinOrderTest, OrderCostSaturatesWhenAddingTheBuildToAnUnknownOutput) {
  const auto relations = Relations({1, std::nullopt});
  const std::vector edges = {Edge(0, 1)};
  const auto steps = DPccpOrder(relations, edges);
  // The unknown side probes. Adding the single build row to the output needs a wide sum.
  EXPECT_EQ(Order(steps), (std::vector<std::size_t>{1, 0}));
  EXPECT_EQ(Estimates(steps), (std::vector<int64_t>{kLargest}));
  EXPECT_EQ(OrderCost(relations, edges, steps), kLargest);
}

TEST(JoinCostModelTest, TraceSeparatesIndependentDivisorsFromExecutableKeys) {
  const auto inputs = Relations({10, 12, 8});
  const std::vector<JoinEdge> edges = {
      {.a = 0, .b = 1, .a_domain = 6, .a_key = ColumnId{1}, .b_key = ColumnId{2}},
      Edge(0, 1, 3),  // A weaker column of the same composite key.
      {.a = 1, .b = 2, .b_domain = 4, .a_key = ColumnId{2}, .b_key = ColumnId{3}},
      {.a = 0, .b = 2, .b_domain = 100, .a_key = ColumnId{1}, .b_key = ColumnId{3}}};
  const std::vector<std::size_t> crossing{2, 3};
  testing::TraceRecorder sink;
  PlannerTrace trace(sink);
  trace.Start();
  // The last edge closes a cycle in the subset. A binary executable join still uses the
  // largest domain of any crossing key, here the very same edge.
  EXPECT_EQ(SubsetRows(inputs, edges, RelationSet{7}, &trace), 40);
  EXPECT_EQ(JoinRowsOf(edges, 20, 8, crossing, &trace), 1);
  trace.Finish(true);
  const auto* weaker = sink.Find("subset_key", "no_improvement");
  ASSERT_NE(weaker, nullptr);
  EXPECT_EQ(testing::Fact(*weaker, "divisor"), 6);
  const auto* cycle = sink.Find("subset_key", "dependent_key");
  ASSERT_NE(cycle, nullptr);
  EXPECT_EQ(testing::Fact(*cycle, "set"), 7);
  EXPECT_EQ(testing::Fact(*cycle, "edge"), 3);
  EXPECT_EQ(testing::Fact(*cycle, "divisor"), 1);
  const auto* step = sink.Find("join_rows", "strongest_key");
  ASSERT_NE(step, nullptr);
  EXPECT_EQ(testing::Fact(*step, "edge"), 3);
  EXPECT_EQ(testing::Fact(*step, "a_column"), 1);
  EXPECT_EQ(testing::Fact(*step, "b_column"), 3);
  EXPECT_EQ(testing::Fact(*step, "b_domain"), 100);
  EXPECT_EQ(testing::Fact(*cycle, "b_domain"), 100);
  EXPECT_EQ(testing::Fact(*step, "divisor"), 100);
  EXPECT_EQ(testing::Fact(*step, "lower_bound"), 0);
}

TEST(JoinCostModelTest, TraceSeparatesEmptyUnknownAndRoundedCounts) {
  const auto inputs = Relations({1, 2});
  const std::vector<std::size_t> crossing{0};
  for (const int64_t domain : {0, 100}) {
    const std::vector edges = {Edge(0, 1, domain)};
    testing::TraceRecorder sink;
    PlannerTrace trace(sink);
    trace.Start();
    const int64_t expected = domain == 0 ? 0 : 1;
    EXPECT_EQ(SubsetRows(inputs, edges, RelationSet{3}, &trace), expected);
    EXPECT_EQ(JoinRowsOf(edges, 1, 2, crossing, &trace, true), expected);
    trace.Finish(true);
    for (const auto* rule : {"subset_rows", "join_rows"}) {
      const auto* event = sink.Find(rule);
      ASSERT_NE(event, nullptr);
      EXPECT_EQ(testing::Fact(*event, "lower_bound"), expected);
      EXPECT_EQ(testing::Fact(*event, "rows"), expected);
    }
    EXPECT_EQ(sink.Find("join_rows", "empty_domain") != nullptr, domain == 0);
    EXPECT_EQ(sink.Find("subset_key", "empty_domain") != nullptr, domain == 0);
  }
  testing::TraceRecorder sink;
  PlannerTrace trace(sink);
  trace.Start();
  const auto unknown = Relations({std::nullopt, 2});
  const std::vector edges = {Edge(0, 1)};
  EXPECT_EQ(SubsetRows(unknown, edges, RelationSet{3}, &trace), kLargest);
  EXPECT_EQ(JoinRowsOf(edges, kLargest, 2, crossing, &trace), kLargest);
  EXPECT_EQ(JoinRowsOf(edges, 0, 2, crossing, &trace), 0);
  // A direct estimate can involve inputs whose indexes exceed the search mask.
  const std::vector<JoinRelation> wide(101, {.rows = 2});
  RelationSet set;
  set.set(100);
  EXPECT_EQ(SubsetRows(wide, {}, set, &trace), 2);
  trace.Finish(true);
  EXPECT_NE(sink.Find("subset_input", "unknown_as_largest"), nullptr);
  EXPECT_NE(sink.Find("join_rows", "empty_input"), nullptr);
  const auto* product = sink.Find("join_rows", "product");
  ASSERT_NE(product, nullptr);
  EXPECT_EQ(testing::Fact(*product, "saturated"), 1);
  EXPECT_EQ(testing::Fact(*product, "edge"), -1);
  EXPECT_TRUE(std::ranges::any_of(sink.events, [](const TraceEvent& event) {
    return event.rule == "subset_input" && testing::Fact(event, "set") == -1 &&
           testing::Fact(event, "input") == 100 && testing::Fact(event, "running") == 2;
  }));
}

TEST(JoinCostModelTest, TraceExplainsBuildThresholdAndChargesEachComparisonOnce) {
  const auto inputs = Relations({5, 5, 2});
  const std::vector edges = {Edge(0, 1, 5), Edge(1, 2, 2)};
  const std::vector comparisons = {RelationSet{3}, RelationSet{6}};
  const std::vector<JoinCostColumn> columns = {
      {.relation = 0, .bytes = 4, .uses = {RelationSet{3}}},
      {.relation = 1, .bytes = 8, .needed_above = true},
      {.relation = 2, .bytes = 4, .uses = {RelationSet{6}}}};
  testing::TraceRecorder sink;
  PlannerTrace trace(sink);
  trace.Start();
  EXPECT_EQ(ChooseBuildSide(5, 10, 200, &trace), BuildSide::kRight);
  EXPECT_EQ(ChooseBuildSide(5, 11, 200, &trace), BuildSide::kLeft);
  EXPECT_EQ(ChooseBuildSide(0, 5, 200, &trace), BuildSide::kRight);
  JoinCostModel model(inputs, edges,
                      {.comparisons = comparisons, .columns = columns, .build_side_ratio = 100});
  const auto cost = model.StepCost(3, 4, std::nullopt, &trace);
  EXPECT_EQ(cost, model.StepCost(3, 4));
  trace.Finish(true);
  EXPECT_NE(sink.Find("build_side", "ratio_tie"), nullptr);
  EXPECT_NE(sink.Find("build_side", "nonpositive_rows"), nullptr);
  EXPECT_NE(sink.Find("build_side", "below_ratio"), nullptr);
  const auto* flipped = sink.Find("build_side", "above_ratio");
  ASSERT_NE(flipped, nullptr);
  EXPECT_EQ(testing::Fact(*flipped, "build_left"), 1);
  EXPECT_EQ(testing::Fact(*flipped, "ratio"), 200);
  const auto* step = sink.Find("work", "bytes");
  ASSERT_NE(step, nullptr);
  EXPECT_EQ(testing::Fact(*step, "left_comparisons"), 1);
  EXPECT_EQ(testing::Fact(*step, "new_comparisons"), 1);
  EXPECT_EQ(testing::Fact(*step, "rows"), 5);
  EXPECT_EQ(testing::Fact(*step, "candidates"), 3);
  EXPECT_EQ(testing::Fact(*step, "survivors"), 3);
  EXPECT_EQ(testing::Fact(*step, "build"), 2 * 12);
  EXPECT_EQ(testing::Fact(*step, "gather"), 3 * (16 + 12));
  EXPECT_EQ(testing::Fact(*step, "output"), 3 * 16);
  EXPECT_EQ(testing::Fact(*step, "work"), cost);
}

TEST(JoinOrderTest, TraceExplainsDPccpDiscoveryAndStableTies) {
  const auto inputs = Relations({1, 1, 1});
  const std::vector edges = {Edge(0, 1), Edge(0, 2), Edge(1, 2)};
  const auto plain = DPccpOrder(inputs, edges);
  testing::TraceRecorder sink;
  PlannerTrace trace(sink, {.level = TraceLevel::kSearch});
  trace.Start();
  const auto steps =
      OrderJoins(inputs, edges, kBuildSideRatio, JoinOrderSearch::kDPccp, {}, &trace);
  trace.Finish(true);
  ASSERT_EQ(steps.size(), plain.size());
  EXPECT_EQ(Keys(steps), Keys(plain));
  EXPECT_EQ(Estimates(steps), Estimates(plain));
  for (std::size_t i = 0; i < steps.size(); ++i) {
    EXPECT_EQ(steps[i].left.step, plain[i].left.step);
    EXPECT_EQ(steps[i].left.index, plain[i].left.index);
    EXPECT_EQ(steps[i].right.step, plain[i].right.step);
    EXPECT_EQ(steps[i].right.index, plain[i].right.index);
    EXPECT_EQ(steps[i].build, plain[i].build);
  }

  // The triangle admits every split. Pairs for different sets move, but all three
  // splits of set 7 keep discovery order. The first wins both equal-cost comparisons.
  using Split = std::pair<int64_t, int64_t>;
  std::vector<Split> discovered;
  std::vector<Split> costed;
  for (const auto& event : sink.events) {
    if (event.rule != "dpccp_pair" && event.rule != "dpccp_candidate") {
      continue;
    }
    EXPECT_EQ(event.phase, "binding");
    const bool pair = event.rule == "dpccp_pair";
    auto& seen = pair ? discovered : costed;
    EXPECT_EQ(testing::Fact(event, pair ? "discovery" : "order"), Narrow<int64_t>(seen.size()));
    seen.emplace_back(testing::Fact(event, "left_mask").value_or(-1),
                      testing::Fact(event, "right_mask").value_or(-1));
    if (!pair && seen.size() > 4) {
      EXPECT_EQ(event.reason, "equal_cost");
      EXPECT_EQ(event.outcome, TraceOutcome::kRejected);
      EXPECT_EQ(testing::Fact(event, "previous_left"), 1);
      EXPECT_EQ(testing::Fact(event, "previous_right"), 6);
    }
  }
  EXPECT_EQ(discovered, (std::vector<Split>{{2, 4}, {1, 4}, {1, 2}, {1, 6}, {5, 2}, {3, 4}}));
  EXPECT_EQ(costed, (std::vector<Split>{{1, 2}, {1, 4}, {2, 4}, {1, 6}, {5, 2}, {3, 4}}));
  const auto* extension = sink.Find("dpccp_pair", "extension");
  ASSERT_NE(extension, nullptr);
  EXPECT_EQ(testing::Fact(*extension, "added"), 4);
  EXPECT_EQ(testing::Fact(*extension, "size"), 3);
  ASSERT_EQ(steps.size(), 2U);
  EXPECT_FALSE(steps.back().left.step);
  EXPECT_EQ(steps.back().left.index, 0U);
  EXPECT_TRUE(steps.back().right.step);
}

TEST(JoinOrderTest, DPccpNeighborTraceExplainsExclusionsOnlyAtSearchLevel) {
  const auto inputs = Relations({10, 5, 2});
  const std::vector edges = {Edge(0, 1), Edge(0, 2), Edge(1, 2)};
  for (const auto level : {TraceLevel::kDecisions, TraceLevel::kSearch}) {
    testing::TraceRecorder sink;
    PlannerTrace trace(sink, {.level = level, .rule = "dpccp_neighbors"});
    trace.Start();
    const auto steps =
        OrderJoins(inputs, edges, kBuildSideRatio, JoinOrderSearch::kDPccp, {}, &trace);
    trace.Finish(true);
    EXPECT_EQ(OrderCost(inputs, edges, steps), OptimalCost(inputs, edges));
    EXPECT_EQ(sink.Find("dpccp_pair"), nullptr);
    EXPECT_EQ(sink.Find("dpccp_candidate"), nullptr);
    if (level == TraceLevel::kDecisions) {
      EXPECT_EQ(sink.Find("dpccp_neighbors"), nullptr);
      continue;
    }
    EXPECT_NE(sink.Find("dpccp_neighbors", "grow_subgraph"), nullptr);
    // Both 2 and 4 can seed a complement to 1. Growing 4 must exclude 2 so
    // the pair (1, 6) is discovered only when growing 2.
    const auto grow = [&](int64_t seed, int64_t excluded, int64_t available) {
      return std::ranges::any_of(sink.events, [&](const TraceEvent& event) {
        return event.rule == "dpccp_neighbors" && event.reason == "grow_complement" &&
               testing::Fact(event, "paired") == 1 && testing::Fact(event, "set") == seed &&
               testing::Fact(event, "excluded") == excluded &&
               testing::Fact(event, "available") == available;
      });
    };
    EXPECT_TRUE(grow(4, 3, 0));
    EXPECT_TRUE(grow(2, 1, 4));
    const auto* first = sink.Find("dpccp_neighbors", "find_complements");
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(first->outcome, TraceOutcome::kSkipped);
    EXPECT_EQ(testing::Fact(*first, "set"), 4);
    EXPECT_EQ(testing::Fact(*first, "adjacent"), 3);
    EXPECT_EQ(testing::Fact(*first, "forbidden"), 7);
  }
}

TEST(JoinOrderTest, FilteredDPccpTraceDistinguishesIdenticalDisconnectedTriangles) {
  const auto inputs = Relations({1, 1, 1, 1, 1, 1});
  const std::vector edges = {Edge(0, 2), Edge(0, 4), Edge(2, 4),
                             Edge(1, 3), Edge(1, 5), Edge(3, 5)};
  const auto plain = DPccpOrder(inputs, edges);
  for (const auto* rule : {"dpccp_pair", "dpccp_candidate", "dpccp_orientation"}) {
    testing::TraceRecorder sink;
    PlannerTrace trace(sink, {.level = TraceLevel::kSearch, .rule = rule});
    trace.Start();
    const auto steps = OrderJoins(inputs, edges, kBuildSideRatio, JoinOrderSearch::kDPccp, {},
                                  &trace, /*join_block=*/7);
    trace.Finish(true);
    ASSERT_EQ(steps.size(), 5U);
    EXPECT_EQ(Keys(steps), Keys(plain));
    EXPECT_EQ(Estimates(steps), Estimates(plain));
    // Both components restart their local numbering. The join number is block-wide.
    int64_t count = 0;
    const bool orientation = std::string_view(rule) == "dpccp_orientation";
    const int64_t per_component = orientation ? 2 : 6;
    for (const auto& event : sink.events) {
      if (event.phase != "binding") {
        continue;
      }
      ASSERT_EQ(event.rule, rule);
      EXPECT_EQ(testing::Fact(event, "join_block"), 7);
      EXPECT_EQ(testing::Fact(event, "component"), count / per_component);
      if (orientation) {
        EXPECT_EQ(testing::Fact(event, "step"), count % per_component);
        EXPECT_EQ(testing::Fact(event, "join"), count);
      } else {
        EXPECT_EQ(testing::Fact(event, event.rule == "dpccp_pair" ? "discovery" : "order"),
                  count % per_component);
      }
      ++count;
    }
    EXPECT_EQ(count, 2 * per_component);
  }
}

TEST(JoinOrderTest, TraceDistinguishesJoinBlocksWithinOneSelect) {
  testing::TraceRecorder sink;
  PlannerTrace trace(sink, {.level = TraceLevel::kSearch});
  trace.Start();
  const auto plan = testing::BindSql(
      "SELECT a.i16 FROM t a JOIN t b ON a.i16 = b.i16 JOIN t c ON c.i16 = b.i16 "
      "LEFT JOIN t d ON d.i16 = c.i16 JOIN t e ON e.i16 = a.i16 JOIN t f ON f.i16 = e.i16",
      testing::MakeCatalog(), {.join_order = JoinOrderSearch::kDPccp, .trace = &trace});
  trace.Finish(plan.ok());
  ASSERT_TRUE(plan.ok()) << plan.status();
  const auto* outer = sink.Find("outer_blocks", "left_join");
  ASSERT_NE(outer, nullptr);
  EXPECT_EQ(testing::Fact(*outer, "left_block"), 1);
  // The left operand and the enclosing block each order three inputs in component zero.
  for (const auto* rule : {"dpccp_neighbors", "dpccp_pair", "dpccp_candidate", "dpccp_orientation",
                           "initial_order", "independent_key"}) {
    for (const int64_t block : {0, 1}) {
      EXPECT_TRUE(std::ranges::any_of(sink.events,
                                      [&](const TraceEvent& event) {
                                        return event.rule == rule &&
                                               event.block_id == outer->block_id &&
                                               testing::Fact(event, "join_block") == block &&
                                               testing::Fact(event, "component") == 0;
                                      }))
          << rule << " in join block " << block;
    }
  }
}

TEST(JoinOrderTest, TraceRestoresComponentNumbersAndProbesAnUnknownInput) {
  const auto inputs = Relations({4, 100, std::nullopt, std::nullopt});
  const std::vector edges = {Edge(0, 2, 4)};
  const auto plain = DPccpOrder(inputs, edges);
  for (const auto level : {TraceLevel::kDecisions, TraceLevel::kSearch}) {
    testing::TraceRecorder sink;
    PlannerTrace trace(sink, {.level = level});
    trace.Start();
    const auto traced = OrderJoins(inputs, edges, kBuildSideRatio, JoinOrderSearch::kDPccp, {},
                                   &trace, /*join_block=*/4);
    trace.Finish(true);
    EXPECT_EQ(Order(traced), Order(plain));
    EXPECT_EQ(Estimates(traced), Estimates(plain));
    EXPECT_EQ(Keys(traced), Keys(plain));
    EXPECT_NE(sink.Find("build_side", "unknown_rows"), nullptr);
    EXPECT_EQ(sink.Find("work", "rows") != nullptr, level == TraceLevel::kSearch);
    EXPECT_TRUE(std::ranges::any_of(sink.events, [](const TraceEvent& event) {
      return event.rule == "component_input" && testing::Fact(event, "input") == 2 &&
             testing::Fact(event, "join_block") == 4 && testing::Fact(event, "component") == 0 &&
             testing::Fact(event, "local") == 1;
    }));
    const auto* orientation = sink.Find("dpccp_orientation", "probe_unknown");
    ASSERT_NE(orientation, nullptr);
    EXPECT_EQ(testing::Fact(*orientation, "normalized_left"), 1);
    EXPECT_EQ(testing::Fact(*orientation, "left"), 2);
    EXPECT_EQ(testing::Fact(*orientation, "build_left"), 0);
    const auto* probe = sink.Find("component_order", "largest_probe");
    ASSERT_NE(probe, nullptr);
    EXPECT_EQ(testing::Fact(*probe, "join_block"), 4);
    EXPECT_EQ(testing::Fact(*probe, "component"), 0);
    EXPECT_EQ(testing::Fact(*probe, "first_input"), 0);
    EXPECT_EQ(testing::Fact(*probe, "tie"), 1);
  }
}

}  // namespace
}  // namespace antb1::plan
