#include "../dphyp.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "../join_graph.h"
#include "../join_order.h"

namespace antb1::plan {
namespace {

// Each binary key has domain two and each pair has at most one key. Extra hyperedges
// constrain connectivity only. With at most five inputs and multiples of 16 for their row
// counts, every division is exact even when four keys join the last input. All products fit
// in int64_t. This lets the reference compute costs independently of JoinCostModel.
struct Graph {
  std::vector<JoinRelation> relations;
  std::vector<JoinEdge> keys;
  std::vector<JoinHyperedge> edges;

  explicit Graph(std::size_t n) {
    constexpr std::array<int64_t, 5> kRows = {32, 80, 16, 112, 48};
    for (std::size_t i = 0; i < n; ++i) {
      relations.push_back({.rows = kRows[i]});
    }
  }

  void Add(JoinMask left, JoinMask right) {
    edges.emplace_back(left, right, JoinPredicateId{edges.size()});
  }

  void Key(std::size_t a, std::size_t b) {
    keys.push_back({.a = a, .b = b, .a_domain = 2, .b_domain = 2});
    Add(JoinVertex(a), JoinVertex(b));
  }
};

int64_t Rows(const Graph& graph, JoinMask set) {
  int64_t rows = 1;
  for (std::size_t i = 0; i < graph.relations.size(); ++i) {
    if ((set & JoinVertex(i)) != 0) {
      const auto count = graph.relations[i].rows;
      if (!count) {
        ADD_FAILURE() << "The exact row oracle needs a known count for input " << i;
        return 0;
      }
      rows *= *count;
    }
  }
  for (const JoinEdge& key : graph.keys) {
    if ((set & JoinVertex(key.a)) != 0 && (set & JoinVertex(key.b)) != 0) {
      rows /= 2;
    }
  }
  return rows;
}

// The union must contain the entire edge, and its intersection with one child must be
// exactly one endpoint. Do not use the enumerator's crossing or neighbourhood tests.
bool Crosses(const Graph& graph, JoinMask set, JoinMask child) {
  return std::ranges::any_of(graph.edges, [set, child](const JoinHyperedge& edge) {
    const JoinMask endpoints = edge.left() | edge.right();
    const JoinMask inside = child & endpoints;
    return (set & endpoints) == endpoints && (inside == edge.left() || inside == edge.right());
  });
}

using Split = std::pair<JoinMask, JoinMask>;

void CheckAgainstExhaustiveSearch(const Graph& graph) {
  // Every proper subset precedes its parent in numeric order. A set has a plan iff it is
  // a singleton or some crossing split joins two sets which themselves have plans.
  const JoinMask count = JoinMask{1} << graph.relations.size();
  std::vector<int64_t> rows(count);
  std::vector<int64_t> best(count, -1);
  std::vector<Split> expected;
  for (JoinMask set = 1; set < count; ++set) {
    rows[set] = Rows(graph, set);
    if (std::has_single_bit(set)) {
      best[set] = 0;
      continue;
    }
    const JoinMask first = set & (~set + 1U);
    for (JoinMask left = (set - 1) & set; left != 0; left = (left - 1) & set) {
      const JoinMask right = set ^ left;
      if ((left & first) == 0 || best[left] < 0 || best[right] < 0 || !Crosses(graph, set, left)) {
        continue;
      }
      expected.emplace_back(left, right);
      const int64_t cost = best[left] + best[right] + rows[set] + std::min(rows[left], rows[right]);
      if (best[set] < 0 || cost < best[set]) {
        best[set] = cost;
      }
    }
  }

  std::vector<DPhypSplit> splits;
  const auto result = SearchDPhyp(
      {.relations = graph.relations, .keys = graph.keys, .graph = graph.edges}, {}, &splits);
  std::vector<Split> actual;
  actual.reserve(splits.size());
  for (const auto& split : splits) {
    actual.emplace_back(split.left, split.right);
  }
  // Sorting preserves duplicates, including a split reached through several predicates.
  std::ranges::sort(expected);
  std::ranges::sort(actual);
  ASSERT_EQ(actual, expected);
  if (best.back() < 0) {
    EXPECT_EQ(result.status, DPhypStatus::kDisconnected);
    EXPECT_TRUE(result.memo.empty());
    return;
  }
  ASSERT_EQ(result.status, DPhypStatus::kComplete);
  ASSERT_EQ(result.memo.size(), best.size());
  for (JoinMask set = 1; set < count; ++set) {
    ASSERT_EQ(result.memo[set].cost, best[set]) << "subset " << set;
  }
  if (graph.edges.size() == graph.keys.size()) {
    const auto steps = OrderJoins(graph.relations, graph.keys);
    EXPECT_EQ(OrderCost(graph.relations, graph.keys, steps), best.back());
  }
}

Graph BinaryGraph(std::size_t n, std::size_t selected) {
  Graph graph(n);
  for (std::size_t a = 0; a < n; ++a) {
    for (std::size_t b = a + 1; b < n; ++b) {
      if ((selected & 1U) != 0) {
        graph.Key(a, b);
      }
      selected >>= 1U;
    }
  }
  return graph;
}

TEST(DPhypTest, AllSimpleGraphsThroughFiveVerticesMatchExhaustiveSearchAndDPccp) {
  // Every labelled chain, star, cycle, clique and disconnected graph on these vertices.
  for (std::size_t n = 2; n <= 5; ++n) {
    const std::size_t pairs = (n * (n - 1)) / 2;
    for (std::size_t selected = 0; selected < (std::size_t{1} << pairs); ++selected) {
      SCOPED_TRACE(::testing::Message() << "n=" << n << " edges=" << selected);
      CheckAgainstExhaustiveSearch(BinaryGraph(n, selected));
    }
  }
}

TEST(DPhypTest, AllFourVertexGraphsWithOneCompoundEdge) {
  // Includes impossible far sides, a forbidden nonrepresentative, and smaller destinations
  // that subsume part of a compound endpoint. Try both 1-to-3 and 2-to-2 edges.
  for (std::size_t selected = 0; selected < 64; ++selected) {
    const Graph base = BinaryGraph(4, selected);
    for (JoinMask left = 1; left < 16; ++left) {
      for (JoinMask right = left + 1; right < 16; ++right) {
        if ((left & right) != 0 || std::popcount(left | right) < 3) {
          continue;
        }
        SCOPED_TRACE(::testing::Message() << "edges=" << selected << " " << left << "-" << right);
        Graph graph = base;
        graph.Add(left, right);
        CheckAgainstExhaustiveSearch(graph);
      }
    }
  }
}

TEST(DPhypTest, OverlappingAndRepeatedEdgesUnderEveryRenumbering) {
  std::array<std::size_t, 5> order = {0, 1, 2, 3, 4};
  do {
    SCOPED_TRACE(::testing::PrintToString(order));
    Graph graph(order.size());
    graph.Key(order[0], order[1]);
    graph.Key(order[1], order[2]);
    graph.Key(order[3], order[4]);
    const JoinMask ab = JoinVertex(order[0]) | JoinVertex(order[1]);
    const JoinMask bc = JoinVertex(order[1]) | JoinVertex(order[2]);
    const JoinMask de = JoinVertex(order[3]) | JoinVertex(order[4]);
    graph.Add(ab, de);
    graph.Add(de, ab);
    graph.Add(bc, de);
    graph.Add(ab, JoinVertex(order[4]));
    CheckAgainstExhaustiveSearch(graph);
  } while (std::ranges::next_permutation(order).found);
}

TEST(DPhypTest, IncompleteRepresentativesGrowButNeverSupplyAChildPlan) {
  Graph graph(4);
  graph.Key(0, 1);
  graph.Key(2, 3);
  constexpr JoinMask kAB = JoinVertex(0) | JoinVertex(1);
  constexpr JoinMask kC = JoinVertex(2);
  constexpr JoinMask kD = JoinVertex(3);
  graph.Add(kAB, kC | kD);
  const auto result =
      SearchDPhyp({.relations = graph.relations, .keys = graph.keys, .graph = graph.edges});
  ASSERT_EQ(result.status, DPhypStatus::kComplete);
  // C seeds the complement of AB. ABC is visited but cannot itself join, so ABC | D
  // must never compete with the only real root split.
  EXPECT_EQ(result.memo[kAB | kC].cost, -1);
  EXPECT_EQ(result.memo.back().split, (DPhypSplit{.left = kAB, .right = kC | kD}));
  EXPECT_EQ(result.entries, 7U);
}

TEST(DPhypTest, AForbiddenVertexExcludesTheEntireDestination) {
  Graph graph(4);
  graph.Key(0, 1);
  graph.Key(0, 3);
  graph.Add(JoinVertex(1), JoinVertex(2) | JoinVertex(3));
  // A can grow to AB with D excluded. B cannot then introduce C as representative
  // of CD. The correct traversal visits 14 sets and prices four splits both ways.
  std::vector<DPhypSplit> splits;
  const auto result =
      SearchDPhyp({.relations = graph.relations, .keys = graph.keys, .graph = graph.edges},
                  {.max_work = 22}, &splits);
  EXPECT_EQ(result.status, DPhypStatus::kDisconnected);
  EXPECT_EQ(result.work, 22U);
  EXPECT_EQ(splits.size(), 4U);
  EXPECT_TRUE(result.memo.empty());
}

TEST(DPhypTest, SubsumedDestinationsDoNotAddGrowthSeedsInEitherEdgeOrder) {
  Graph graph(3);
  graph.Key(0, 2);
  graph.Key(1, 2);
  const auto search = [&](std::vector<DPhypSplit>& trace) {
    return SearchDPhyp({.relations = graph.relations, .keys = graph.keys, .graph = graph.edges}, {},
                       &trace);
  };
  std::vector<DPhypSplit> expected;
  const auto base = search(expected);
  ASSERT_EQ(base.status, DPhypStatus::kComplete);
  // From A, the destination C subsumes BC. Using B as another seed would add growth
  // visits even though the same four splits would ultimately be costed.
  graph.Add(JoinVertex(0), JoinVertex(1) | JoinVertex(2));
  graph.Add(JoinVertex(2), JoinVertex(0));
  for (int i = 0; i < 2; ++i) {
    std::vector<DPhypSplit> actual;
    const auto result = search(actual);
    ASSERT_EQ(result.status, DPhypStatus::kComplete);
    EXPECT_EQ(result.work, base.work);
    EXPECT_EQ(actual, expected);
    EXPECT_EQ(result.memo.back().cost, base.memo.back().cost);
    std::ranges::reverse(graph.edges);
  }
}

TEST(DPhypTest, StableTiesAndBudgetsIncludeBothOrientations) {
  Graph graph(3);
  graph.relations.assign(3, JoinRelation{.rows = 1});
  graph.Key(0, 1);
  graph.Key(1, 2);
  const DPhypProblem problem{
      .relations = graph.relations, .keys = graph.keys, .graph = graph.edges};
  constexpr JoinMask kA = JoinVertex(0);
  constexpr JoinMask kB = JoinVertex(1);
  constexpr JoinMask kC = JoinVertex(2);
  const std::vector<DPhypSplit> expected = {{.left = kB, .right = kC},
                                            {.left = kA, .right = kB},
                                            {.left = kA, .right = kB | kC},
                                            {.left = kA | kB, .right = kC}};
  std::vector<DPhypSplit> splits;
  const auto exact = SearchDPhyp(problem, {.max_work = 18, .max_entries = 6}, &splits);
  ASSERT_EQ(exact.status, DPhypStatus::kComplete);
  EXPECT_EQ(splits, expected);
  EXPECT_EQ(exact.memo.back().cost, 4);
  EXPECT_EQ(exact.memo.back().split, expected[2]);
  EXPECT_EQ(exact.entries, 6U);
  EXPECT_EQ(exact.work, 18U);

  // Stop before growth, within a complement, within a larger subgraph, or after
  // finding a root but before the last orientation. No partial winner may escape.
  for (const std::size_t work : {0U, 2U, 3U, 17U}) {
    splits = expected;
    const auto stopped = SearchDPhyp(problem, {.max_work = work}, &splits);
    EXPECT_EQ(stopped.status, DPhypStatus::kWorkLimit);
    EXPECT_EQ(stopped.work, work);
    EXPECT_TRUE(stopped.memo.empty());
    EXPECT_TRUE(splits.empty());
  }
  const auto no_trace = SearchDPhyp(problem, {.max_work = 11});
  EXPECT_EQ(no_trace.status, DPhypStatus::kWorkLimit);
  EXPECT_TRUE(no_trace.memo.empty());
  for (const std::size_t entries : {2U, 5U}) {
    splits = expected;
    const auto stopped = SearchDPhyp(problem, {.max_entries = entries}, &splits);
    EXPECT_EQ(stopped.status, DPhypStatus::kMemoLimit);
    EXPECT_EQ(stopped.entries, entries);
    EXPECT_TRUE(stopped.memo.empty());
    EXPECT_TRUE(splits.empty());
  }
}

TEST(DPhypTest, ACheaperReverseOrientationReplacesAnEntryWithoutSpendingAnotherSlot) {
  const std::vector<JoinRelation> relations(2, JoinRelation{.rows = 5});
  const std::vector keys = {JoinEdge{.a = 0, .b = 1, .a_domain = 5, .b_domain = 5}};
  constexpr JoinMask kA = JoinVertex(0);
  constexpr JoinMask kB = JoinVertex(1);
  const std::vector graph = {JoinHyperedge(kA, kB, JoinPredicateId{0})};
  const std::vector comparisons = {RelationSet{kA | kB}};
  const std::vector<JoinCostColumn> columns = {{.relation = 0, .bytes = 4, .uses = comparisons},
                                               {.relation = 1, .bytes = 8, .needed_above = true}};
  const auto result = SearchDPhyp({.relations = relations,
                                   .keys = keys,
                                   .graph = graph,
                                   .inputs = {.comparisons = comparisons, .columns = columns}},
                                  {.max_entries = 3});
  ASSERT_EQ(result.status, DPhypStatus::kComplete);
  // Equal input rows charge the right build. A costs 12 bytes per row and B costs 16.
  EXPECT_EQ(result.memo.back().cost, (5 * 12) + (5 * 28) + (3 * 16));
  EXPECT_EQ(result.memo.back().split, (DPhypSplit{.left = kB, .right = kA}));
  EXPECT_EQ(result.entries, 3U);
}

TEST(DPhypTest, SaturatedCostsStillHavePlans) {
  Graph graph(3);
  graph.relations[1].rows = std::nullopt;
  graph.Key(0, 1);
  graph.Key(1, 2);
  const auto result =
      SearchDPhyp({.relations = graph.relations, .keys = graph.keys, .graph = graph.edges});
  ASSERT_EQ(result.status, DPhypStatus::kComplete);
  EXPECT_EQ(result.memo.back().cost, std::numeric_limits<int64_t>::max());
  EXPECT_NE(result.memo.back().split, DPhypSplit{});
}

TEST(DPhypTest, BoundsTheSearchBeforeAllocatingMaskTables) {
  EXPECT_EQ(SearchDPhyp({}).status, DPhypStatus::kDisconnected);
  std::vector<JoinRelation> relations(1, JoinRelation{.rows = 1});
  const auto single = SearchDPhyp({.relations = relations});
  ASSERT_EQ(single.status, DPhypStatus::kComplete);
  EXPECT_EQ(single.memo.back().cost, 0);
  EXPECT_EQ(single.memo.back().split, DPhypSplit{});

  relations.resize(kSearchRelations, JoinRelation{.rows = 1});
  std::vector<JoinHyperedge> graph;
  for (std::size_t i = 1; i < kSearchRelations; ++i) {
    graph.emplace_back(JoinVertex(i - 1), JoinVertex(i), JoinPredicateId{i - 1});
  }
  const auto chain = SearchDPhyp({.relations = relations, .graph = graph});
  ASSERT_EQ(chain.status, DPhypStatus::kComplete);
  EXPECT_EQ(chain.memo.back().cost, 22);
  EXPECT_EQ(chain.entries, 78U);  // All nonempty intervals of a 12-vertex chain.

  relations.push_back({.rows = 1});
  const auto rejected = SearchDPhyp({.relations = relations, .graph = graph});
  EXPECT_EQ(rejected.status, DPhypStatus::kVertexLimit);
  EXPECT_TRUE(rejected.memo.empty());
  EXPECT_EQ(rejected.entries, 0U);
  EXPECT_EQ(rejected.work, 0U);
}

}  // namespace
}  // namespace antb1::plan
