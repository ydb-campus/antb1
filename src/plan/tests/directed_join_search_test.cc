#include "../directed_join_search.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/api.h>
#include <gtest/gtest.h>

#include "antb1/common/int128.h"
#include "antb1/plan/explain.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/types.h"

#include "../dphyp.h"
#include "../join_memory.h"
#include "../join_statistics.h"
#include "../unnesting.h"
#include "plan_test_util.h"
#include "trace_test_util.h"

namespace antb1::plan {
namespace {

constexpr ColumnId kA{1};
constexpr ColumnId kRider{2};
constexpr ColumnId kB{3};
constexpr ColumnId kZone{4};
constexpr ColumnId kC{5};
constexpr ColumnId kD{6};
constexpr ColumnId kPickup{7};
constexpr ColumnId kMark{8};
constexpr ColumnId kAlias{9};
constexpr ColumnId kAgain{10};
constexpr SourceSpan kCondition{.offset = 43, .length = 17};

const char* Name(ColumnId id) { return id == kRider || id == kZone || id == kPickup ? "v" : "k"; }

LogicalNodePtr Scan(ColumnId id, int64_t rows, ColumnId extra = kNoColumnId) {
  auto table = std::make_shared<testing::FakeTable>(
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())}), rows);
  const int64_t domain = std::min<int64_t>(rows, 100);
  ScanNode scan{.table = table, .table_name = "t", .fields = {0}, .ids = {id}};
  if (extra != kNoColumnId) {
    scan.fields.push_back(1);
    scan.ids.push_back(extra);
  }
  for (const int field : scan.fields) {
    table->WithStats(
        0, field, rows == 0 ? PartStats{} : PartStats{.min = 0, .max = domain - 1, .rows = rows});
  }
  return std::make_shared<const LogicalNode>(std::move(scan));
}

JoinKey Key(ColumnId left, ColumnId right, bool null_equal = false) {
  return {.left = {.id = left, .name = Name(left)},
          .right = {.id = right, .name = Name(right)},
          .null_equal = null_equal};
}

LogicalNodePtr Join(JoinNode join) { return std::make_shared<const LogicalNode>(std::move(join)); }

const JoinNode& Top(const LogicalNodePtr& node) {
  if (const auto* project = std::get_if<ProjectNode>(node.get())) {
    return Top(project->input);
  }
  return std::get<JoinNode>(*node);
}

LogicalNodePtr Side(const JoinNode& join, ColumnId id) {
  return std::ranges::contains(OutputIds(*join.left), id) ? join.left : join.right;
}

void ExpectResolved(const LogicalNodePtr& original, const LogicalNodePtr& root) {
  ASSERT_NE(root, nullptr);
  LogicalPlan plan{.root = root};
  for (const auto id : OutputIds(*original)) {
    const bool mark = id == kMark || id == kAlias || id == kAgain;
    plan.output.push_back(
        {.name = Name(id), .type = mark ? LogicalType::kBoolean : LogicalType::kBigInt, .id = id});
  }
  EXPECT_EQ(OutputIds(*root), OutputIds(*original));
  EXPECT_EQ(PositionMismatch(plan), std::nullopt);
  EXPECT_TRUE(FreeVariables(*root).empty());
}

void ExpectWinner(const LogicalNodePtr& original, const DirectedJoinResult& result) {
  ASSERT_EQ(result.search, DPhypStatus::kComplete);
  ASSERT_NE(result.root, original);
  EXPECT_GE(result.best_cost, 0);
  EXPECT_LT(result.best_cost, result.input_cost);
  ASSERT_NO_FATAL_FAILURE(ExpectResolved(original, result.root));
}

testing::TraceRecorder TraceDirected(const LogicalNodePtr& input,
                                     TraceLevel level = TraceLevel::kSearch,
                                     DPhypLimits limits = {}) {
  RowEstimates plain_estimates;
  const auto plain = SearchDirectedJoins(input, plain_estimates, kBuildSideRatio, limits);
  const auto region = ExtractJoinRegion(input, JoinRegionMode::kDirected);
  if (!region) {
    ADD_FAILURE() << "expected a directed region";
    return {};
  }
  testing::TraceRecorder sink;
  PlannerTrace trace(sink, {.level = level});
  trace.Start();
  RowEstimates estimates(&trace);
  const auto result =
      SearchDirectedRegion(input, *region, estimates, kBuildSideRatio, limits, &trace);
  trace.Finish(result.search == DPhypStatus::kComplete);
  EXPECT_EQ(result.search, DPhypStatus::kComplete);
  EXPECT_EQ(result.work, plain.work);
  EXPECT_EQ(result.entries, plain.entries);
  EXPECT_EQ(result.complete_orders, plain.complete_orders);
  EXPECT_EQ(result.input_cost, plain.input_cost);
  EXPECT_EQ(result.best_cost, plain.best_cost);
  EXPECT_EQ(result.input_peak_bytes, plain.input_peak_bytes);
  EXPECT_EQ(result.best_peak_bytes, plain.best_peak_bytes);
  EXPECT_EQ(Explain({.root = result.root}), Explain({.root = plain.root}));
  return sink;
}

// ADR 0044's two-key example. A and B join on city. A second key on each
// identifies the rider and zone that must match the same row of D.
LogicalNodePtr TwoKeys(int64_t matches, bool early, JoinKind kind = JoinKind::kSemi,
                       int64_t c_rows = 120) {
  const auto a = Scan(kA, 100, kRider);
  const auto b = Scan(kB, 400, kZone);
  const auto c = Scan(kC, c_rows);
  const auto d = Scan(kD, matches, kPickup);
  const auto witness = [&](const LogicalNodePtr& probe) {
    return Join({.kind = kind,
                 .left = probe,
                 .right = d,
                 .keys = {Key(kRider, kD), Key(kZone, kPickup)},
                 .span = kCondition});
  };
  if (early) {
    const auto pair =
        Join({.left = a, .right = b, .keys = {Key(kA, kB)}, .build = BuildSide::kLeft});
    return ResolveSubtreePositions(
        Join({.left = witness(pair), .right = c, .keys = {Key(kRider, kC)}}));
  }
  const auto pair =
      Join({.left = a, .right = c, .keys = {Key(kRider, kC)}, .build = BuildSide::kLeft});
  return ResolveSubtreePositions(
      witness(Join({.left = pair, .right = b, .keys = {Key(kA, kB)}, .build = BuildSide::kLeft})));
}

void ExpectOneWitness(const JoinNode& semi) {
  ASSERT_EQ(semi.kind, JoinKind::kSemi);
  EXPECT_EQ(semi.span, kCondition);
  EXPECT_EQ(OutputIds(*semi.right), (std::vector{kD, kPickup}));
  ASSERT_EQ(semi.keys.size(), 2U);
  EXPECT_EQ(semi.keys[0].left.id, kRider);
  EXPECT_EQ(semi.keys[0].right.id, kD);
  EXPECT_EQ(semi.keys[1].left.id, kZone);
  EXPECT_EQ(semi.keys[1].right.id, kPickup);
  EXPECT_FALSE(std::ranges::contains(OutputIds(*semi.left), kD));
}

TEST(DirectedJoinSearchTest, SelectiveWitnessMovesBothKeysBeforeTheFanout) {
  const auto input = TwoKeys(1, false);
  RowEstimates estimates;
  const auto result = SearchDirectedJoins(input, estimates);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
  EXPECT_GE(result.complete_orders, 2U);
  const auto& root = Top(result.root);
  ASSERT_EQ(root.kind, JoinKind::kInner);
  EXPECT_EQ(OutputIds(*Side(root, kC)), std::vector{kC});
  const auto& semi = Top(Side(root, kA));
  ASSERT_NO_FATAL_FAILURE(ExpectOneWitness(semi));
  EXPECT_EQ(Top(semi.left).kind, JoinKind::kInner);
  EXPECT_EQ(semi.estimate, 4);
  // The result restores the original AC-B order above the new AB-C tree.
  EXPECT_EQ(OutputIds(*result.root), (std::vector{kA, kRider, kC, kB, kZone}));
}

TEST(DirectedJoinSearchTest, SearchesAnUnnestedTwoKeyExistsThroughRepeatedAliases) {
  auto catalog = testing::MakeCatalog();
  const auto table = [](int64_t rows) { return std::get<ScanNode>(*Scan(kA, rows, kRider)).table; };
  ASSERT_TRUE(catalog.Register("people", table(100)).ok());
  ASSERT_TRUE(catalog.Register("places", table(400)).ok());
  ASSERT_TRUE(catalog.Register("rides", table(120)).ok());
  ASSERT_TRUE(catalog.Register("visits", table(100)).ok());
  const auto bound = testing::BindSql(
      "SELECT q.rider, q.again, q.zone, c.k "
      "FROM (SELECT a.v AS rider, a.v AS again, b.v AS zone "
      "      FROM people a JOIN places b ON a.k = b.k) q "
      "JOIN rides c ON q.rider = c.k "
      "WHERE EXISTS (SELECT 1 FROM visits d WHERE d.k = q.again AND d.v = q.zone AND d.v < 3)",
      catalog);
  ASSERT_TRUE(bound.ok()) << bound.status();
  RowEstimates estimates;
  ASSERT_NE(FirstDependentJoin(bound->root), nullptr);
  EXPECT_FALSE(SearchDirectedJoins(bound->root, estimates).search);
  const auto input = Optimized(*bound, {.join_order = JoinOrderSearch::kDPccp});
  const auto result = SearchDirectedJoins(input.root, estimates);
  ASSERT_NE(result.root, input.root) << Explain(input);
  const LogicalPlan winner{.root = result.root, .output = input.output};
  EXPECT_EQ(FirstDependentJoin(result.root), nullptr);
  EXPECT_EQ(PositionMismatch(winner), std::nullopt);
  EXPECT_EQ(OutputIds(*result.root), OutputIds(*input.root));
  const auto& project = std::get<ProjectNode>(*result.root);
  ASSERT_EQ(project.columns.size(), 4U);
  EXPECT_NE(project.ids[0], project.ids[1]);
  EXPECT_EQ(project.columns[0].id, project.columns[1].id);
  const auto& root = Top(result.root);
  ASSERT_EQ(root.kind, JoinKind::kInner) << Explain(winner);
  const auto& semi = Top(Side(root, project.columns.front().id));
  ASSERT_EQ(semi.kind, JoinKind::kSemi);
  ASSERT_EQ(semi.keys.size(), 2U);
  EXPECT_EQ(semi.estimate, 12);
  EXPECT_TRUE(std::holds_alternative<FilterNode>(*semi.right));
  const auto again = SearchDirectedJoins(result.root, estimates);
  EXPECT_EQ(again.root, result.root);
  EXPECT_EQ(again.input_cost, result.best_cost);
}

TEST(DirectedJoinSearchTest, FullCoverageFavorsTheSmallerInnerPairBeforeExistence) {
  RowEstimates estimates;
  // AC has fewer rows than AB but building it to join B would gather
  // both the rider and C through the fan-out. Keep the narrow build.
  const auto wide = TwoKeys(100, true);
  const auto retained = SearchDirectedJoins(wide, estimates);
  EXPECT_EQ(retained.search, DPhypStatus::kComplete);
  EXPECT_EQ(retained.root, wide);
  EXPECT_EQ(retained.best_cost, retained.input_cost);
  // With a selective C it pays to form AC first and check the same
  // two-key witness only after joining B.
  const auto input = TwoKeys(100, true, JoinKind::kSemi, 50);
  const auto result = SearchDirectedJoins(input, estimates);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
  EXPECT_GE(result.complete_orders, 2U);
  const auto& semi = Top(result.root);
  ASSERT_NO_FATAL_FAILURE(ExpectOneWitness(semi));
  const auto& all = Top(semi.left);
  EXPECT_EQ(OutputIds(*Side(all, kB)), (std::vector{kB, kZone}));
  EXPECT_EQ(Top(Side(all, kA)).estimate, 50);
  EXPECT_EQ(semi.estimate, 200);
}

TEST(DirectedJoinSearchTest, AntiKeepsTheComplementOfEstimatedCoverage) {
  const auto input = TwoKeys(99, false, JoinKind::kAnti);
  RowEstimates estimates;
  const auto result = SearchDirectedJoins(input, estimates);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
  const auto& root = Top(result.root);
  ASSERT_EQ(root.kind, JoinKind::kInner);
  const auto& anti = Top(Side(root, kA));
  ASSERT_EQ(anti.kind, JoinKind::kAnti);
  EXPECT_EQ(anti.keys.size(), 2U);
  EXPECT_EQ(anti.estimate, 4);
}

TEST(DirectedJoinSearchTest, TraceIdentifiesTheControllingWitnessKeyAndItsComplement) {
  auto table = std::make_shared<testing::FakeTable>(
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())}), 100);
  table->WithStats(0, 0, {.min = 0, .max = 99, .rows = 100});
  table->WithStats(0, 1, {.min = 0, .max = 19, .rows = 100});
  const auto witness = std::make_shared<const LogicalNode>(
      ScanNode{.table = table, .table_name = "t", .fields = {0, 1}, .ids = {kB, kZone}});
  for (const auto kind : {JoinKind::kSemi, JoinKind::kAnti}) {
    const auto input = ResolveSubtreePositions(Join({.kind = kind,
                                                     .left = Scan(kA, 100, kRider),
                                                     .right = witness,
                                                     .keys = {Key(kA, kB), Key(kRider, kZone)}}));
    const auto sink = TraceDirected(input);
    const auto* coverage =
        sink.Find("witness_rows", kind == JoinKind::kSemi ? "matches" : "complement");
    ASSERT_NE(coverage, nullptr);
    EXPECT_EQ(testing::Fact(*coverage, "key"), 1);
    EXPECT_EQ(testing::Fact(*coverage, "probe_key"), std::to_underlying(kRider));
    EXPECT_EQ(testing::Fact(*coverage, "witness_key"), std::to_underlying(kZone));
    EXPECT_EQ(testing::Fact(*coverage, "probe_domain"), 100);
    EXPECT_EQ(testing::Fact(*coverage, "witness_domain"), 20);
    EXPECT_EQ(testing::Fact(*coverage, "matched"), 20);
    EXPECT_EQ(testing::Fact(*coverage, "rows"), kind == JoinKind::kSemi ? 20 : 80);
    const auto* winner = sink.Find("winner");
    ASSERT_NE(winner, nullptr);
    const auto id = testing::Fact(*winner, "candidate").value_or(0);
    ASSERT_GT(id, 0);
    for (const auto* rule :
         {"witness_rows", "directed_work", "directed_rows", "peak_memory", "memo"}) {
      EXPECT_TRUE(std::ranges::any_of(sink.events, [&](const TraceEvent& event) {
        return event.rule == rule && testing::Fact(event, "candidate") == id;
      })) << rule;
    }
  }
}

TEST(DirectedJoinSearchTest, RetainsACostlierSubsetWhenItsSmallerEstimateWinsAbove) {
  // AB then SEMI costs 306 and carries 32 rows. SEMI then AB additionally
  // holds and gathers the rider on the 53-row build and emits 31 rows
  // after rounding. C multiplies the difference by 100, carrying two
  // extra fields from A on the final build in either order.
  const auto ab =
      Join({.left = Scan(kA, 149, kRider), .right = Scan(kB, 60), .keys = {Key(kA, kB)}});
  const auto late =
      Join({.kind = JoinKind::kSemi, .left = ab, .right = Scan(kD, 36), .keys = {Key(kRider, kD)}});
  const auto input = ResolveSubtreePositions(Join(
      {.left = late, .right = Scan(kC, 10'000), .keys = {Key(kB, kC)}, .build = BuildSide::kLeft}));
  RowEstimates estimates;
  const auto result = SearchDirectedJoins(input, estimates);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
  EXPECT_EQ(result.input_cost, 306 + (3 * (32 + 3200)));
  EXPECT_EQ(result.best_cost, 322 + (53 + 31) + (3 * (31 + 3100)));
  const auto& pair = Top(Side(Top(result.root), kB));
  EXPECT_EQ(pair.estimate, 31);
  EXPECT_EQ(Top(Side(pair, kA)).kind, JoinKind::kSemi);
}

TEST(DirectedJoinSearchTest, MovementKeepsTheEntireWitnessInput) {
  // Every A has a matching D, but no D passes its join to empty B.
  // Checking D alone would change every filter or mark.
  const auto witness = Join({.left = Scan(kD, 100), .right = Scan(kB, 0), .keys = {Key(kD, kB)}});
  // Keep the witness result on the probe. Moving it before the fan-out
  // saves lookups without gathering a mark from the multiplying build.
  const auto copies = Join({.left = Scan(kA, 400), .right = Scan(kC, 200), .keys = {Key(kA, kC)}});
  for (const auto kind : {JoinKind::kSemi, JoinKind::kAnti, JoinKind::kMark,
                          JoinKind::kNullAwareMark, JoinKind::kNullAwareAnti}) {
    SCOPED_TRACE(ToString(kind));
    const auto mark = Traits(kind).appends_mark ? kMark : kNoColumnId;
    const auto input = ResolveSubtreePositions(Join(
        {.kind = kind, .left = copies, .right = witness, .keys = {Key(kA, kD)}, .mark = mark}));
    RowEstimates estimates;
    const auto result = SearchDirectedJoins(input, estimates);
    ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
    const auto& root = Top(result.root);
    ASSERT_EQ(root.kind, JoinKind::kInner);
    const auto& test = Top(Side(root, kA));
    ASSERT_EQ(test.kind, kind);
    EXPECT_EQ(test.mark, mark);
    EXPECT_EQ(OutputIds(*test.left), std::vector{kA});
    EXPECT_EQ(test.estimate, kind == JoinKind::kSemi ? 0 : 400);
    const auto& qualifier = Top(test.right);
    ASSERT_EQ(qualifier.kind, JoinKind::kInner);
    ASSERT_EQ(qualifier.keys.size(), 1U);
    EXPECT_EQ(OutputIds(*Side(qualifier, kB)), std::vector{kB});
    EXPECT_EQ(OutputIds(*Side(qualifier, kD)), std::vector{kD});
    EXPECT_EQ(qualifier.estimate, 0);
  }
}

ExprPtr Ref(ColumnId id) {
  return std::make_shared<const Expr>(Expr{.node = ColumnExpr{.id = id}});
}

ExprPtr IsNull(ExprPtr operand) {
  const Predicate test{.kind = Predicate::Kind::kIsNull,
                       .column = BoundColumn{.type = operand->type}};
  return std::make_shared<const Expr>(
      Expr{.node = PredicateExpr{.predicate = test, .operands = {std::move(operand)}},
           .type = LogicalType::kBoolean});
}

TEST(DirectedJoinSearchTest, LeftKeepsRightOnlyOnAndRespectsPreservedBuildThreshold) {
  for (const int64_t rows : {2, 3}) {
    SCOPED_TRACE(rows);
    const auto right_only = IsNull(Ref(kB));
    const auto outer = Join({.kind = JoinKind::kLeft,
                             .left = Scan(kA, 100),
                             .right = Scan(kB, rows),
                             .keys = {Key(kA, kB, true)},
                             .residual = {right_only},
                             .span = kCondition});
    const auto input =
        ResolveSubtreePositions(Join({.left = outer, .right = Scan(kC, 1), .keys = {Key(kA, kC)}}));
    RowEstimates estimates;
    const auto result = SearchDirectedJoins(input, estimates);
    ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
    const auto& root = Top(result.root);
    ASSERT_EQ(root.kind, JoinKind::kLeft);
    EXPECT_EQ(root.span, kCondition);
    EXPECT_EQ(OutputIds(*root.right), std::vector{kB});
    EXPECT_EQ(Top(root.left).kind, JoinKind::kInner);
    EXPECT_TRUE(Top(root.left).residual.empty());
    ASSERT_EQ(root.keys.size(), 1U);
    EXPECT_TRUE(root.keys.front().null_equal);
    ASSERT_EQ(root.residual.size(), 1U);
    EXPECT_TRUE(SameExpr(*root.residual.front(), *right_only));
    EXPECT_EQ(root.estimate, 1);
    EXPECT_EQ(root.build, rows == 2 ? BuildSide::kRight : BuildSide::kLeft);
    // A higher configured threshold overrides the shared twofold minimum.
    const auto higher = SearchDirectedJoins(input, estimates, 300);
    ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, higher));
    EXPECT_EQ(Top(higher.root).build, BuildSide::kRight);
  }
}

TEST(DirectedJoinSearchTest, AntiKeepsProbeOnlyOnWhenMovingAheadOfMultiplication) {
  const auto probe_only = IsNull(Ref(kA));
  const auto pair = Join({.left = Scan(kA, 100),
                          .right = Scan(kC, 10'000),
                          .keys = {Key(kA, kC)},
                          .build = BuildSide::kLeft});
  const auto input = ResolveSubtreePositions(Join({.kind = JoinKind::kAnti,
                                                   .left = pair,
                                                   .right = Scan(kD, 10),
                                                   .keys = {Key(kA, kD)},
                                                   .residual = {probe_only}}));
  RowEstimates estimates;
  const auto result = SearchDirectedJoins(input, estimates);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
  const auto& root = Top(result.root);
  ASSERT_EQ(root.kind, JoinKind::kInner);
  EXPECT_TRUE(root.residual.empty());
  const auto& anti = Top(Side(root, kA));
  ASSERT_EQ(anti.kind, JoinKind::kAnti);
  EXPECT_EQ(OutputIds(*anti.left), std::vector{kA});
  EXPECT_EQ(OutputIds(*anti.right), std::vector{kD});
  ASSERT_EQ(anti.residual.size(), 1U);
  EXPECT_TRUE(SameExpr(*anti.residual.front(), *probe_only));
  EXPECT_EQ(anti.estimate, 100);
  const auto trace = TraceDirected(input);
  EXPECT_NE(trace.Find("witness_rows", "residual_unknown"), nullptr);
  EXPECT_TRUE(std::ranges::any_of(trace.events, [](const TraceEvent& event) {
    return event.rule == "directed_work" && testing::Fact(event, "lookup_work") == 100 &&
           testing::Fact(event, "pair_work") == 20;
  }));
}

TEST(DirectedJoinSearchTest, DoesNotPriceAPreservedBuildOverANonStreamingProbe) {
  // The SEMI join emits matched build rows. Its parent cannot also use it
  // as the part pipeline of a preserved build, even with a tiny left input.
  const auto witness = Join({.kind = JoinKind::kSemi,
                             .left = Scan(kB, 100),
                             .right = Scan(kD, 10'000),
                             .keys = {Key(kB, kD)},
                             .build = BuildSide::kLeft});
  const auto input = ResolveSubtreePositions(Join(
      {.kind = JoinKind::kLeft, .left = Scan(kA, 1), .right = witness, .keys = {Key(kA, kB)}}));
  RowEstimates estimates;
  const auto result = SearchDirectedJoins(input, estimates);
  EXPECT_EQ(result.search, DPhypStatus::kComplete);
  EXPECT_EQ(result.best_cost, result.input_cost);
  EXPECT_EQ(result.root, input);
  const auto trace = TraceDirected(input);
  const auto* forced = trace.Find("directed_build", "non_streaming_probe");
  ASSERT_NE(forced, nullptr);
  EXPECT_EQ(testing::Fact(*forced, "input_override"), 0);
  EXPECT_EQ(testing::Fact(*forced, "proposed_left"), 1);
  EXPECT_EQ(testing::Fact(*forced, "build_left"), 0);
  EXPECT_EQ(testing::Fact(*forced, "threshold"), 200);

  // The same constraint also applies before enumeration, when pricing a
  // left-building input. A tie keeps that tree and skips reconstruction.
  auto placed = Top(input);
  placed.build = BuildSide::kLeft;
  const auto decisions = TraceDirected(Join(std::move(placed)), TraceLevel::kDecisions);
  const auto* priced = decisions.Find("directed_build", "non_streaming_probe");
  ASSERT_NE(priced, nullptr);
  EXPECT_EQ(testing::Fact(*priced, "input_override"), 1);
  EXPECT_EQ(testing::Fact(*priced, "proposed_left"), 1);
  EXPECT_EQ(testing::Fact(*priced, "build_left"), 0);
  EXPECT_EQ(testing::Fact(*priced, "ratio"), -1);
  EXPECT_EQ(testing::Fact(*priced, "threshold"), -1);
  EXPECT_EQ(testing::Fact(*priced, "candidate"), 0);
  EXPECT_EQ(decisions.Find("reconstruct"), nullptr);
}

TEST(DirectedJoinSearchTest, KeylessLeftKeepsTheWholeOnAndBuildsRight) {
  const auto outer = Join({.kind = JoinKind::kLeft,
                           .left = Scan(kA, 100),
                           .right = Scan(kB, 20),
                           .residual = {IsNull(Ref(kB))}});
  const auto input =
      ResolveSubtreePositions(Join({.left = outer, .right = Scan(kC, 1), .keys = {Key(kA, kC)}}));
  RowEstimates estimates;
  const auto result = SearchDirectedJoins(input, estimates);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
  const auto& root = Top(result.root);
  ASSERT_EQ(root.kind, JoinKind::kLeft);
  EXPECT_EQ(root.build, BuildSide::kRight);
  EXPECT_TRUE(root.keys.empty());
  ASSERT_EQ(root.residual.size(), 1U);
  EXPECT_TRUE(SameExpr(*root.residual.front(), *Top(outer).residual.front()));
  const auto trace = TraceDirected(input, TraceLevel::kDecisions);
  const auto* forced = trace.Find("directed_build", "keyless_left");
  ASSERT_NE(forced, nullptr);
  EXPECT_EQ(testing::Fact(*forced, "reconstructed"), 1);
  EXPECT_EQ(testing::Fact(*forced, "proposed_left"), 1);
  EXPECT_EQ(testing::Fact(*forced, "build_left"), 0);
  const auto* work = trace.Find("directed_work", "nested_loop");
  ASSERT_NE(work, nullptr);
  EXPECT_EQ(testing::Fact(*work, "pair_work"), 2000);
}

TEST(DirectedJoinSearchTest, KeepsCrossProductsAndGuardedOrInvalidInputsOutOfSearch) {
  const auto a = Scan(kA, 100);
  const auto b = Scan(kB, 10);
  const auto c = Scan(kC, 1000);
  const auto semi = [&](const LogicalNodePtr& pair) {
    return Join({.kind = JoinKind::kSemi, .left = pair, .right = c, .keys = {Key(kA, kC)}});
  };
  RowEstimates estimates;
  const auto inner = Join({.left = a, .right = b, .keys = {Key(kA, kB)}});
  EXPECT_FALSE(SearchDirectedJoins(inner, estimates).search);
  auto guarded = Top(inner);
  guarded.build_row_limit = 5;
  auto wrong_type = Top(inner);
  wrong_type.keys[0].left.type = LogicalType::kInteger;
  wrong_type.keys[0].right.type = LogicalType::kInteger;
  const auto cross = Join({.left = a, .right = b, .residual = {IsNull(Ref(kA)), IsNull(Ref(kB))}});
  for (const auto& [pair, reason] : {std::pair{Join(guarded), JoinSearchReason::kGuardedJoin},
                                     std::pair{Join(wrong_type), JoinSearchReason::kUnsupportedKey},
                                     std::pair{cross, JoinSearchReason::kCrossProduct}}) {
    const auto input = semi(pair);
    const auto result = SearchDirectedJoins(input, estimates);
    EXPECT_FALSE(result.search);
    EXPECT_EQ(result.reason, reason);
    EXPECT_EQ(result.root, input);
  }
}

TEST(DirectedJoinSearchTest, DistinguishesUnknownCountsUnknownCoverageAndAllNullKeys) {
  const auto unmeasured = [](ColumnId id, std::optional<int64_t> rows, bool nulls) {
    auto table = std::make_shared<testing::FakeTable>(
        arrow::schema({arrow::field("k", arrow::int64())}), rows);
    if (nulls && rows) {
      table->WithStats(0, 0, {.null_count = *rows, .rows = *rows});
    }
    return std::make_shared<const LogicalNode>(
        ScanNode{.table = table, .table_name = "t", .fields = {0}, .ids = {id}});
  };
  const auto cost = [](LogicalNodePtr a, LogicalNodePtr b, JoinKind kind, bool null_equal = false) {
    const auto input = Join({.kind = kind,
                             .left = std::move(a),
                             .right = std::move(b),
                             .keys = {Key(kA, kB, null_equal)}});
    RowEstimates estimates;
    const auto result = SearchDirectedJoins(input, estimates);
    EXPECT_EQ(result.search, DPhypStatus::kComplete);
    EXPECT_EQ(result.root, input);
    return result.best_cost;
  };
  const auto a = Scan(kA, 100);
  const auto b = Scan(kB, 5);
  const auto null_a = unmeasured(kA, 100, true);
  const auto null_b = unmeasured(kB, 5, true);
  // Charge the build, probe and surviving probes. Unknown coverage
  // predicts no reduction, even for ANTI.
  for (const auto kind : {JoinKind::kSemi, JoinKind::kAnti}) {
    EXPECT_EQ(cost(unmeasured(kA, 100, false), b, kind), 205);
    EXPECT_EQ(cost(a, unmeasured(kB, 5, false), kind), 205);
    EXPECT_EQ(cost(null_a, null_b, kind, true), 205);
    EXPECT_EQ(cost(unmeasured(kA, std::nullopt, false), b, kind),
              std::numeric_limits<int64_t>::max());
    EXPECT_EQ(cost(a, unmeasured(kB, std::nullopt, false), kind),
              std::numeric_limits<int64_t>::max());
  }
  EXPECT_EQ(cost(null_a, b, JoinKind::kSemi), 105);
  EXPECT_EQ(cost(a, null_b, JoinKind::kSemi), 105);
  EXPECT_EQ(cost(a, null_b, JoinKind::kAnti), 205);
  const auto observe = [&](std::optional<int64_t> rows) {
    return TraceDirected(Join({.kind = JoinKind::kAnti,
                               .left = a,
                               .right = unmeasured(kB, rows, false),
                               .keys = {Key(kA, kB)}}));
  };
  const auto missing_domain = observe(5);
  const auto* coverage = missing_domain.Find("witness_rows", "unknown_domain");
  ASSERT_NE(coverage, nullptr);
  EXPECT_EQ(testing::Fact(*coverage, "witness_domain"), -1);
  EXPECT_EQ(testing::Fact(*coverage, "matched"), -1);
  EXPECT_EQ(testing::Fact(*coverage, "rows"), 100);
  const auto missing_count = observe(std::nullopt);
  EXPECT_EQ(missing_count.Find("witness_rows"), nullptr);
  EXPECT_NE(missing_count.Find("directed_rows", "unknown_input"), nullptr);
}

TEST(DirectedJoinSearchTest, PaddedKeyCannotJoinCBeforeLeft) {
  // Empty B makes the cheaper A LEFT (B INNER C) observably wrong. Only
  // the original order drops the padded rows on B.k = C.k.
  const auto outer = Join({.kind = JoinKind::kLeft,
                           .left = Scan(kA, 100),
                           .right = Scan(kB, 0),
                           .keys = {Key(kA, kB)}});
  const auto input =
      ResolveSubtreePositions(Join({.left = outer, .right = Scan(kC, 1), .keys = {Key(kB, kC)}}));
  RowEstimates estimates;
  const auto result = SearchDirectedJoins(input, estimates);
  ASSERT_EQ(result.search, DPhypStatus::kComplete);
  EXPECT_EQ(result.best_cost, result.input_cost);
  EXPECT_EQ(result.root, input);
  ExpectResolved(input, result.root);
}

LogicalNodePtr TwoNullKeys(ColumnId id) {
  auto table =
      std::make_shared<testing::FakeTable>(arrow::schema({arrow::field("k", arrow::int64())}), 2);
  table->WithStats(0, 0, {.null_count = 2, .rows = 2});
  return std::make_shared<const LogicalNode>(
      ScanNode{.table = table, .table_name = "c", .fields = {0}, .ids = {id}});
}

TEST(DirectedJoinSearchTest, OnlyStrictLeftCanRotateThroughEmptyMiddleInput) {
  // A LEFT B pads every A. Both NULL keys in C match that padding under
  // IS NOT DISTINCT FROM, doubling A. Building B LEFT C first would lose them.
  const auto outer = Join({.kind = JoinKind::kLeft,
                           .left = Scan(kA, 1000),
                           .right = Scan(kB, 0),
                           .keys = {Key(kA, kB)}});
  const auto c = TwoNullKeys(kC);
  const auto plan = [&](bool null_equal) {
    return ResolveSubtreePositions(Join(
        {.kind = JoinKind::kLeft, .left = outer, .right = c, .keys = {Key(kB, kC, null_equal)}}));
  };
  RowEstimates estimates;
  const auto strict = plan(false);
  const auto rotated = SearchDirectedJoins(strict, estimates);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(strict, rotated));
  const auto& root = Top(rotated.root);
  ASSERT_EQ(root.kind, JoinKind::kLeft);
  EXPECT_EQ(OutputIds(*root.left), std::vector{kA});
  const auto& below = Top(root.right);
  ASSERT_EQ(below.kind, JoinKind::kLeft);
  EXPECT_EQ(OutputIds(*below.left), std::vector{kB});
  EXPECT_EQ(OutputIds(*below.right), std::vector{kC});
  EXPECT_EQ(below.estimate, 0);
  EXPECT_EQ(root.estimate, 1000);
  const auto trace = TraceDirected(strict, TraceLevel::kDecisions);
  const auto* build = trace.Find("directed_build", "nonpositive_rows");
  ASSERT_NE(build, nullptr);
  EXPECT_EQ(testing::Fact(*build, "left_rows"), 0);
  EXPECT_EQ(testing::Fact(*build, "build_left"), 0);

  const auto null_safe = plan(true);
  const auto blocked = SearchDirectedJoins(null_safe, estimates);
  EXPECT_EQ(blocked.search, DPhypStatus::kComplete);
  EXPECT_EQ(blocked.root, null_safe);
  EXPECT_EQ(blocked.best_cost, blocked.input_cost);
  ExpectResolved(null_safe, blocked.root);
}

TEST(DirectedJoinSearchTest, FullSwapReversesEveryKeyAndPricesTheNewRightBuild) {
  const auto input = ResolveSubtreePositions(Join({.kind = JoinKind::kFull,
                                                   .left = Scan(kA, 2, kRider),
                                                   .right = Scan(kB, 10, kZone),
                                                   .keys = {Key(kA, kZone), Key(kRider, kB)},
                                                   .span = kCondition}));
  RowEstimates estimates;
  for (const int64_t ratio : {100, 1000}) {
    SCOPED_TRACE(ratio);
    const auto result = SearchDirectedJoins(input, estimates, ratio);
    ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
    EXPECT_EQ(result.complete_orders, 2U);
    // Both orientations estimate two matches plus both potentially unmatched
    // inputs. Both keys are retained and gathered, including the second
    // word on the ten-row original or the two-row swapped build.
    EXPECT_EQ(result.input_cost, 14 + 10 + 10 + (2 + 10));
    EXPECT_EQ(result.best_cost, 14 + 2 + 2 + (2 + 2));
    const auto& full = Top(result.root);
    ASSERT_EQ(full.kind, JoinKind::kFull);
    EXPECT_EQ(full.build, BuildSide::kRight);
    EXPECT_EQ(full.span, kCondition);
    EXPECT_EQ(full.estimate, 14);
    EXPECT_EQ(full.left_input_estimate, 10);
    EXPECT_EQ(OutputIds(*full.right), (std::vector{kA, kRider}));
    ASSERT_EQ(full.keys.size(), 2U);
    EXPECT_EQ(full.keys[0].left.id, kZone);
    EXPECT_EQ(full.keys[0].right.id, kA);
    EXPECT_EQ(full.keys[1].left.id, kB);
    EXPECT_EQ(full.keys[1].right.id, kRider);
    const auto again = SearchDirectedJoins(result.root, estimates, ratio);
    EXPECT_EQ(again.input_cost, result.best_cost);
    EXPECT_EQ(again.root, result.root);
  }
}

TEST(DirectedJoinSearchTest, StrictFullRotatesThroughEmptyMiddleInput) {
  const auto ab = Join({.kind = JoinKind::kFull,
                        .left = Scan(kA, 1000),
                        .right = Scan(kB, 0, kZone),
                        .keys = {Key(kA, kB)}});
  const auto input = ResolveSubtreePositions(Join({.kind = JoinKind::kFull,
                                                   .left = ab,
                                                   .right = Scan(kC, 4),
                                                   .keys = {Key(kZone, kC)},
                                                   .span = kCondition}));
  RowEstimates estimates;
  const auto result = SearchDirectedJoins(input, estimates);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
  const auto& root = Top(result.root);
  ASSERT_EQ(root.kind, JoinKind::kFull);
  EXPECT_EQ(OutputIds(*root.left), std::vector{kA});
  EXPECT_EQ(root.build, BuildSide::kRight);
  EXPECT_EQ(root.estimate, 1004);
  const auto& cb = Top(root.right);
  ASSERT_EQ(cb.kind, JoinKind::kFull);
  EXPECT_EQ(cb.span, kCondition);
  EXPECT_EQ(cb.build, BuildSide::kRight);
  EXPECT_EQ(cb.estimate, 4);
  ASSERT_EQ(cb.keys.size(), 1U);
  EXPECT_EQ(cb.keys.front().left.id, kC);
  EXPECT_EQ(cb.keys.front().right.id, kZone);
}

TEST(DirectedJoinSearchTest, CompoundFullKeyNeedsBothSidesOfTheEarlierFull) {
  const auto ab = Join(
      {.kind = JoinKind::kFull, .left = Scan(kA, 2), .right = Scan(kB, 10), .keys = {Key(kA, kB)}});
  const auto input = ResolveSubtreePositions(Join({.kind = JoinKind::kFull,
                                                   .left = ab,
                                                   .right = Scan(kC, 100, kPickup),
                                                   .keys = {Key(kA, kC), Key(kB, kPickup)}}));
  RowEstimates estimates;
  const auto result = SearchDirectedJoins(input, estimates);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
  // Both joins can swap, but neither AC nor BC can enforce the whole top key.
  EXPECT_EQ(result.complete_orders, 2U);
  const auto& root = Top(result.root);
  EXPECT_EQ(OutputIds(*root.right), (std::vector{kB, kA}));
  ASSERT_EQ(root.keys.size(), 2U);
  EXPECT_EQ(root.keys[0].left.id, kC);
  EXPECT_EQ(root.keys[0].right.id, kA);
  EXPECT_EQ(root.keys[1].left.id, kPickup);
  EXPECT_EQ(root.keys[1].right.id, kB);
}

TEST(DirectedJoinSearchTest, FullPaddingInvalidatesBothNonNullProofsAboveTheJoin) {
  const auto ab = Join(
      {.kind = JoinKind::kFull, .left = Scan(kA, 2), .right = Scan(kB, 10), .keys = {Key(kA, kB)}});
  const auto c = TwoNullKeys(kC);
  for (const auto key : {kA, kB}) {
    const auto input =
        ResolveSubtreePositions(Join({.left = ab, .right = c, .keys = {Key(key, kC, true)}}));
    RowEstimates estimates;
    const auto result = SearchDirectedJoins(input, estimates);
    ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
    // Either side may be padded after FULL. Both NULLs in C can match
    // that padding even though the original scan has no NULL keys.
    const auto& inner = Top(result.root);
    ASSERT_EQ(inner.kind, JoinKind::kInner);
    EXPECT_EQ(Top(Side(inner, key)).kind, JoinKind::kFull);
    const auto trace = TraceDirected(input);
    const auto* suppression = trace.Find("directed_proof", "padded_null_equal");
    ASSERT_NE(suppression, nullptr);
    EXPECT_EQ(suppression->outcome, TraceOutcome::kSkipped);
    EXPECT_EQ(testing::Fact(*suppression, "left_key"), std::to_underlying(key));
    EXPECT_GT(testing::Fact(*suppression, "padded").value_or(0), 0);
    EXPECT_EQ(inner.estimate, 14 * 2);
    EXPECT_EQ(result.best_cost, (14 + 2) + (28 + 2));
  }
}

TEST(DirectedJoinSearchTest, FullRejectsMixedNullModesAndResidualsEvenBelowAnotherJoin) {
  const auto a = Scan(kA, 2, kRider);
  const auto b = Scan(kB, 10, kZone);
  const auto c = Scan(kC, 5);
  const auto pair = [&](bool null_equal, std::vector<ExprPtr> residual) {
    return Join({.kind = JoinKind::kFull,
                 .left = a,
                 .right = b,
                 .keys = {Key(kA, kB), Key(kRider, kZone, null_equal)},
                 .residual = std::move(residual)});
  };
  RowEstimates estimates;
  for (const auto& ab :
       {pair(true, {}), pair(false, {IsNull(Ref(kA))}),
        Join({.kind = JoinKind::kFull, .left = a, .right = b, .residual = {IsNull(Ref(kB))}})}) {
    // The lower FULL stays opaque. The upper join is strict, but its
    // opaque input lacks the evaluation-safety proof DescribeInnerInputs requires.
    const auto input = ResolveSubtreePositions(
        Join({.kind = JoinKind::kFull, .left = ab, .right = c, .keys = {Key(kB, kC)}}));
    const auto result = SearchDirectedJoins(input, estimates);
    EXPECT_FALSE(result.search);
    EXPECT_EQ(result.root, input);
  }
}

TEST(DirectedJoinSearchTest, MarksCanWaitForASelectiveInnerAndAlwaysBuildRight) {
  for (const auto kind : {JoinKind::kMark, JoinKind::kNullAwareMark}) {
    SCOPED_TRACE(ToString(kind));
    const auto mark = Join({.kind = kind,
                            .left = Scan(kA, 100),
                            .right = Scan(kD, 400),
                            .keys = {Key(kA, kD)},
                            .mark = kMark,
                            .span = kCondition});
    const auto input =
        ResolveSubtreePositions(Join({.left = mark, .right = Scan(kB, 1), .keys = {Key(kA, kB)}}));
    RowEstimates estimates;
    const auto result = SearchDirectedJoins(input, estimates);
    ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
    // Both plans build 400 rows. Only the late lookup probes and emits one.
    EXPECT_EQ(result.input_cost, 400 + (2 * 100) + 2);
    EXPECT_EQ(result.best_cost, 400 + (2 * 1) + 2);
    const auto& lookup = Top(result.root);
    ASSERT_EQ(lookup.kind, kind);
    EXPECT_EQ(lookup.build, BuildSide::kRight);
    EXPECT_EQ(lookup.mark, kMark);
    EXPECT_EQ(lookup.estimate, 1);
    EXPECT_EQ(lookup.span, kCondition);
    EXPECT_EQ(Top(lookup.left).kind, JoinKind::kInner);
    EXPECT_EQ(OutputIds(*lookup.right), std::vector{kD});
    const auto& project = std::get<ProjectNode>(*result.root);
    EXPECT_EQ(project.ids, (std::vector{kA, kMark, kB}));
    EXPECT_EQ(project.columns[1].type, LogicalType::kBoolean);
    EXPECT_EQ(SearchDirectedJoins(result.root, estimates).root, result.root);
  }
}

TEST(DirectedJoinSearchTest, InnerResidualWaitsForItsMarkThroughRepeatedAliases) {
  const auto mark = Join({.kind = JoinKind::kNullAwareMark,
                          .left = Scan(kA, 100),
                          .right = Scan(kD, 400),
                          .keys = {Key(kA, kD)},
                          .mark = kMark});
  const BoundColumn flag{.id = kMark, .name = "mark", .type = LogicalType::kBoolean};
  const auto projected = std::make_shared<const LogicalNode>(
      ProjectNode{.input = mark,
                  .columns = {{.id = kA, .name = "k"}, flag, flag},
                  .ids = {kA, kAlias, kAgain}});
  const auto test = std::make_shared<const Expr>(
      Expr{.node = ColumnExpr{.id = kAlias}, .type = LogicalType::kBoolean});
  const auto input = ResolveSubtreePositions(Join({.left = projected,
                                                   .right = Scan(kB, 1),
                                                   .keys = {Key(kA, kB)},
                                                   .residual = {test},
                                                   .build = BuildSide::kLeft}));
  RowEstimates estimates;
  const auto result = SearchDirectedJoins(input, estimates);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
  // The cheap build is legal. Delaying the mark as in the previous test
  // would leave the INNER without a value for its residual.
  EXPECT_EQ(result.best_cost, 400 + (2 * 100) + 2);
  const auto& inner = Top(result.root);
  ASSERT_EQ(inner.kind, JoinKind::kInner);
  ASSERT_EQ(inner.residual.size(), 1U);
  EXPECT_EQ(std::get<ColumnExpr>(inner.residual.front()->node).id, kMark);
  EXPECT_EQ(Top(Side(inner, kA)).mark, kMark);
  const auto& project = std::get<ProjectNode>(*result.root);
  EXPECT_EQ(project.columns[1].id, kMark);
  EXPECT_EQ(project.columns[2].id, kMark);
  EXPECT_EQ(project.columns[2].type, LogicalType::kBoolean);
}

TEST(DirectedJoinSearchTest, PricesOneLiveMarkAcrossFanoutEvenThroughRepeatedAliases) {
  for (const auto kind : {JoinKind::kMark, JoinKind::kNullAwareMark}) {
    SCOPED_TRACE(ToString(kind));
    const auto mark = Join({.kind = kind,
                            .left = Scan(kA, 100),
                            .right = Scan(kD, 20, kPickup),
                            .keys = {Key(kA, kD)},
                            .mark = kMark});
    const BoundColumn flag{.id = kMark, .name = "mark", .type = LogicalType::kBoolean};
    const auto projected = std::make_shared<const LogicalNode>(
        ProjectNode{.input = mark,
                    .columns = {{.id = kA, .name = "k"}, flag, flag},
                    .ids = {kA, kAlias, kAgain}});
    const auto input = ResolveSubtreePositions(Join({.left = projected,
                                                     .right = Scan(kB, 1000),
                                                     .keys = {Key(kA, kB)},
                                                     .build = BuildSide::kLeft}));
    RowEstimates estimates;
    const auto result = SearchDirectedJoins(input, estimates);
    ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
    // Neither the hidden witness payload nor the second alias adds a
    // gather. The earlier lookup saves probes but copies a packed flag.
    EXPECT_EQ(result.input_cost, 220 + 1100 + 100 + (2 * 1000));
    EXPECT_EQ(result.best_cost, 1100 + 2020);
    const int64_t batch = DPhypLimits{}.batch_size;
    const auto witness = JoinBuildBytes(20, 8, kind, BuildSide::kRight, true);
    const auto lookup = CombineJoinMemory(
        {}, {}, witness, JoinProbeBytes(100, 100, 8, kind, BuildSide::kRight, true, batch));
    const auto width = 8 + JoinFieldBytes(LogicalType::kBoolean);
    const auto copies = JoinBuildBytes(100, width, JoinKind::kInner, BuildSide::kLeft, true);
    const auto window =
        JoinProbeBytes(1000, 1000, width, JoinKind::kInner, BuildSide::kLeft, true, batch);
    EXPECT_EQ(result.input_peak_bytes, CombineJoinMemory(lookup, {}, copies, window).peak);
    EXPECT_EQ(Top(result.root).kind, kind);
    const auto again = SearchDirectedJoins(result.root, estimates);
    EXPECT_EQ(again.input_cost, result.best_cost);
    EXPECT_EQ(again.input_peak_bytes, result.best_peak_bytes);
    EXPECT_EQ(again.root, result.root);
  }
}

TEST(DirectedJoinSearchTest, DropsAResidualOnlyFieldAfterItsLastUse) {
  const auto copies = Join({.left = Scan(kA, 100, kRider),
                            .right = Scan(kB, 1000),
                            .keys = {Key(kA, kB)},
                            .build = BuildSide::kLeft});
  const auto semi = Join({.kind = JoinKind::kSemi,
                          .left = copies,
                          .right = Scan(kD, 20),
                          .keys = {Key(kA, kD)},
                          .residual = {IsNull(Ref(kRider))}});
  const auto input = ResolveSubtreePositions(std::make_shared<const LogicalNode>(
      ProjectNode{.input = semi, .columns = {{.id = kB, .name = "k"}}, .ids = {kB}}));
  RowEstimates estimates;
  const auto result = SearchDirectedJoins(input, estimates);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
  // The rider crosses the multiplying build only in the initial order.
  // Unknown residual selectivity keeps all probes in both estimates.
  EXPECT_EQ(result.input_cost, 1100 + (100 + 1000) + 2020 + (2 * 200));
  EXPECT_EQ(result.best_cost, 1100 + 220 + (2 * 20));
  EXPECT_EQ(Top(result.root).kind, JoinKind::kInner);
  EXPECT_EQ(SearchDirectedJoins(result.root, estimates).input_cost, result.best_cost);
}

TEST(DirectedJoinSearchTest, ChargesPreservedBuildFieldsAndSkipsNullPaddingReads) {
  const auto cost = [](JoinKind kind, BuildSide side) {
    const auto tree = Join({.kind = kind,
                            .left = Scan(kA, 2, kRider),
                            .right = Scan(kB, 100, kZone),
                            .keys = {Key(kA, kB)},
                            .build = side});
    RowEstimates estimates;
    return SearchDirectedJoins(tree, estimates).input_cost;
  };
  // Both probes match. An ANTI built on A holds but never emits its payload.
  EXPECT_EQ(cost(JoinKind::kSemi, BuildSide::kLeft), 104 + 2 + 2);
  EXPECT_EQ(cost(JoinKind::kSemi, BuildSide::kRight), 104);
  EXPECT_EQ(cost(JoinKind::kAnti, BuildSide::kLeft), 102 + 2);
  EXPECT_EQ(cost(JoinKind::kAnti, BuildSide::kRight), 102);
  EXPECT_EQ(cost(JoinKind::kLeft, BuildSide::kLeft), 4 + 2 + 2);

  const auto sparse = Join({.kind = JoinKind::kLeft,
                            .left = Scan(kA, 100),
                            .right = Scan(kB, 1, kZone),
                            .keys = {Key(kA, kB)}});
  RowEstimates estimates;
  // One build value is held and gathered once. The other 99 rows are padded.
  EXPECT_EQ(SearchDirectedJoins(sparse, estimates).input_cost, 101 + 99 + 1 + 1);
  const auto trace = TraceDirected(sparse, TraceLevel::kDecisions);
  const auto* work = trace.Find("directed_work", "keyed");
  ASSERT_NE(work, nullptr);
  EXPECT_EQ(testing::Fact(*work, "candidate"), 0);
  EXPECT_EQ(testing::Fact(*work, "padding_work"), 99);
  EXPECT_EQ(testing::Fact(*work, "payload_work"), 1);
  EXPECT_EQ(testing::Fact(*work, "gather_work"), 1);
  EXPECT_EQ(testing::Fact(*work, "step_cost"), 202);
  EXPECT_EQ(trace.Find("memo"), nullptr);
}

TEST(DirectedJoinSearchTest, GathersTheEntireVarcharBuildKey) {
  const auto scan = [](ColumnId id, int64_t rows) {
    auto table = std::make_shared<testing::FakeTable>(
        arrow::schema({arrow::field("k", arrow::utf8())}), rows);
    return std::make_shared<const LogicalNode>(
        ScanNode{.table = table, .table_name = "t", .fields = {0}, .ids = {id}});
  };
  auto key = Key(kA, kB);
  key.left.type = LogicalType::kVarchar;
  key.right.type = LogicalType::kVarchar;
  const auto input =
      Join({.kind = JoinKind::kLeft, .left = scan(kA, 5), .right = scan(kB, 2), .keys = {key}});
  RowEstimates estimates;
  const auto result = SearchDirectedJoins(input, estimates);
  ASSERT_EQ(result.search, DPhypStatus::kComplete);
  // Both keys are output. With unknown domains all ten pairs can match.
  // The right key takes four words to hold per row and gather per match.
  EXPECT_EQ(result.input_cost, (2 + 10) * 4);
  EXPECT_EQ(result.best_cost, result.input_cost);
}

TEST(DirectedJoinSearchTest, PricesWidthAndSaturatesLargeGathers) {
  const auto cost = [](const std::shared_ptr<arrow::DataType>& type, int64_t rows) {
    auto table = std::make_shared<testing::FakeTable>(
        arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", type)}), 100);
    table->WithStats(0, 0, {.min = 0, .max = 99, .rows = 100});
    const auto build = std::make_shared<const LogicalNode>(
        ScanNode{.table = table, .table_name = "t", .fields = {0, 1}, .ids = {kB, kZone}});
    const auto tree = Join(
        {.kind = JoinKind::kLeft, .left = Scan(kA, rows), .right = build, .keys = {Key(kA, kB)}});
    RowEstimates estimates;
    const auto result = SearchDirectedJoins(tree, estimates);
    EXPECT_EQ(result.search, DPhypStatus::kComplete);
    return result.input_cost;
  };
  EXPECT_EQ(cost(arrow::int64(), 400), 500 + 500);
  EXPECT_EQ(cost(arrow::decimal128(20, 0), 400), 500 + (2 * 500));
  EXPECT_EQ(cost(arrow::utf8(), 400), 500 + (4 * 500));
  constexpr auto kMax = std::numeric_limits<int64_t>::max();
  EXPECT_EQ(cost(arrow::utf8(), kMax / 2), kMax);
}

TEST(DirectedJoinSearchTest, RestoringAFullJoinPricesTheSameOutputOnRepeat) {
  const auto input = ResolveSubtreePositions(Join({.kind = JoinKind::kFull,
                                                   .left = Scan(kA, 2, kRider),
                                                   .right = Scan(kB, 10),
                                                   .keys = {Key(kA, kB)},
                                                   .needed_above = {kA}}));
  RowEstimates estimates;
  const auto result = SearchDirectedJoins(input, estimates);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
  EXPECT_EQ(result.input_cost, 14 + 10);
  // Restoring the original output after a swap reads the extra field
  // even though the original root's pruning hint omitted it.
  EXPECT_EQ(result.best_cost, 14 + 2 + 2 + (2 + 2));
  const auto again = SearchDirectedJoins(result.root, estimates);
  EXPECT_EQ(again.input_cost, result.best_cost);
  EXPECT_EQ(again.root, result.root);
}

TEST(DirectedJoinSearchTest, HiddenBuildKeepsOnlyKeysAndResidualFields) {
  const auto estimate = [](bool residual) {
    JoinNode semi{.kind = JoinKind::kSemi,
                  .left = Scan(kA, 400),
                  .right = Scan(kD, 100, kPickup),
                  .keys = {Key(kA, kD)}};
    if (residual) {
      semi.residual.push_back(IsNull(Ref(kPickup)));
    }
    RowEstimates estimates;
    return SearchDirectedJoins(ResolveSubtreePositions(Join(std::move(semi))), estimates);
  };
  const auto keys = estimate(false);
  const auto both = estimate(true);
  const auto expected = [](int64_t width) {
    constexpr auto kKind = JoinKind::kSemi;
    const auto bytes = JoinBuildBytes(100, width, kKind, BuildSide::kRight, true);
    const auto window =
        JoinProbeBytes(400, 400, width, kKind, BuildSide::kRight, true, DPhypLimits{}.batch_size);
    return CombineJoinMemory({}, {}, bytes, window).peak;
  };
  ASSERT_EQ(keys.search, DPhypStatus::kComplete);
  ASSERT_EQ(both.search, DPhypStatus::kComplete);
  EXPECT_EQ(keys.input_peak_bytes, expected(8));
  EXPECT_EQ(both.input_peak_bytes, expected(16));
  EXPECT_EQ(keys.best_peak_bytes, keys.input_peak_bytes);
  EXPECT_EQ(both.best_peak_bytes, both.input_peak_bytes);
  EXPECT_LT(keys.best_peak_bytes, both.best_peak_bytes);
}

TEST(DirectedJoinSearchTest, CostlierFullBuildFitsWhileItsParentsWitnessIsLive) {
  // Both orientations of A FULL B have identical output properties. Building
  // on A costs more work because every match gathers its extra payload.
  const auto ab = Join({.kind = JoinKind::kFull,
                        .left = Scan(kA, 100, kRider),
                        .right = Scan(kB, 1000),
                        .keys = {Key(kA, kB)}});
  const auto input = ResolveSubtreePositions(
      Join({.kind = JoinKind::kSemi, .left = ab, .right = Scan(kC, 1500), .keys = {Key(kA, kC)}}));
  constexpr int64_t kBatch = 4;
  const auto full = [](int64_t held, int64_t probed, int64_t width) {
    const auto bytes = JoinBuildBytes(held, width, JoinKind::kFull, BuildSide::kRight, true);
    const auto window =
        JoinProbeBytes(probed, 2100, width, JoinKind::kFull, BuildSide::kRight, true, kBatch);
    return CombineJoinMemory({}, {}, bytes, window);
  };
  const auto parent = [](JoinMemory child) {
    const auto bytes = JoinBuildBytes(1500, 8, JoinKind::kSemi, BuildSide::kRight, true);
    const auto window =
        JoinProbeBytes(2100, 2100, 8, JoinKind::kSemi, BuildSide::kRight, true, kBatch);
    return CombineJoinMemory({}, child, bytes, window).peak;
  };
  const auto cheap = full(1000, 100, 8);
  const auto small = full(100, 1000, 16);
  // Both child plans fit by themselves. Only the smaller build fits
  // when the parent has already built C and starts probing with AB.
  const int64_t limit = parent(small);
  ASSERT_LT(small.peak, cheap.peak);
  ASSERT_LT(cheap.peak, limit);
  ASSERT_LT(limit, parent(cheap));
  RowEstimates estimates;
  DPhypLimits limits;
  limits.batch_size = kBatch;
  const auto unconstrained = SearchDirectedJoins(input, estimates, kBuildSideRatio, limits);
  ASSERT_EQ(unconstrained.search, DPhypStatus::kComplete);
  EXPECT_EQ(unconstrained.root, input);
  EXPECT_EQ(unconstrained.input_peak_bytes, parent(cheap));
  EXPECT_EQ(unconstrained.best_peak_bytes, parent(cheap));

  limits.memory_limit = limit;
  const auto fitting = SearchDirectedJoins(input, estimates, kBuildSideRatio, limits);
  ASSERT_EQ(fitting.search, DPhypStatus::kComplete);
  ASSERT_NE(fitting.root, input);
  ASSERT_NO_FATAL_FAILURE(ExpectResolved(input, fitting.root));
  EXPECT_EQ(fitting.input_peak_bytes, parent(cheap));
  EXPECT_EQ(fitting.best_peak_bytes, limit);
  EXPECT_GT(fitting.best_cost, fitting.input_cost);
  EXPECT_GT(fitting.entries, unconstrained.entries);
  EXPECT_GT(fitting.work, unconstrained.work);
  const auto trace = TraceDirected(input, TraceLevel::kSearch, limits);
  EXPECT_NE(trace.Find("memory_dominance"), nullptr);
  EXPECT_NE(trace.Find("directed_rows", "full_upper_bound"), nullptr);
  const auto* preferred = trace.Find("preference", "only_candidate_fits");
  ASSERT_NE(preferred, nullptr);
  EXPECT_EQ(testing::Fact(*preferred, "limit"), limit);
  EXPECT_EQ(testing::Fact(*preferred, "peak_bytes"), limit);
  const auto* forced = trace.Find("directed_build", "right_only");
  ASSERT_NE(forced, nullptr);
  EXPECT_EQ(testing::Fact(*forced, "build_left"), 0);
  const auto& swapped = Top(Top(fitting.root).left);
  ASSERT_EQ(swapped.kind, JoinKind::kFull);
  EXPECT_EQ(OutputIds(*swapped.right), (std::vector{kA, kRider}));
  const auto replay = SearchDirectedJoins(fitting.root, estimates, kBuildSideRatio, limits);
  EXPECT_EQ(replay.input_cost, fitting.best_cost);
  EXPECT_EQ(replay.input_peak_bytes, limit);
  EXPECT_EQ(replay.root, fitting.root);

  // If both plans fit or neither fits, work again decides.
  for (const int64_t budget : {limit - 1, parent(cheap)}) {
    limits.memory_limit = budget;
    const auto result = SearchDirectedJoins(input, estimates, kBuildSideRatio, limits);
    EXPECT_EQ(result.search, DPhypStatus::kComplete);
    EXPECT_EQ(result.root, input);
    EXPECT_EQ(result.best_peak_bytes, parent(cheap));
  }
  // Additional alternatives count against both limits. Never accept
  // an incomplete search even when it has seen a plan that fits.
  limits.memory_limit = limit;
  limits.max_entries = unconstrained.entries;
  const auto memo = SearchDirectedJoins(input, estimates, kBuildSideRatio, limits);
  EXPECT_EQ(memo.search, DPhypStatus::kMemoLimit);
  EXPECT_EQ(memo.root, input);
  EXPECT_EQ(memo.input_peak_bytes, parent(cheap));
  EXPECT_EQ(memo.best_peak_bytes, -1);
  limits.max_entries = fitting.entries;
  limits.max_work = fitting.work - 1;
  const auto work = SearchDirectedJoins(input, estimates, kBuildSideRatio, limits);
  EXPECT_EQ(work.search, DPhypStatus::kWorkLimit);
  EXPECT_EQ(work.root, input);
  EXPECT_EQ(work.best_peak_bytes, -1);
}

TEST(DirectedJoinSearchTest, NullAwareJoinsDeclineInvalidMatchingInputs) {
  for (const auto kind : {JoinKind::kNullAwareMark, JoinKind::kNullAwareAnti}) {
    const JoinNode lookup{.kind = kind,
                          .left = Scan(kA, 100, kRider),
                          .right = Scan(kD, 10, kPickup),
                          .keys = {Key(kA, kD)},
                          .mark = kind == JoinKind::kNullAwareMark ? kMark : kNoColumnId};
    auto compound = lookup;
    compound.keys.push_back(Key(kRider, kPickup));
    auto null_safe = lookup;
    null_safe.keys.front().null_equal = true;
    auto residual = lookup;
    residual.residual = {IsNull(Ref(kRider))};
    auto left_build = lookup;
    left_build.build = BuildSide::kLeft;
    for (const auto& invalid : {compound, null_safe, residual, left_build}) {
      RowEstimates estimates;
      const auto input = Join(invalid);
      const auto result = SearchDirectedJoins(input, estimates);
      EXPECT_FALSE(result.search);
      EXPECT_EQ(result.root, input);
    }
  }
}

TEST(DirectedJoinSearchTest, NullAwareAntiPricesEmptyAndNullSetsBeforeKeyCoverage) {
  const auto mixed = [](ColumnId id) {
    auto table = std::make_shared<testing::FakeTable>(
        arrow::schema({arrow::field("k", arrow::int64())}), 10);
    table->WithStats(0, 0, {.min = 0, .max = 3, .null_count = 6, .rows = 10});
    return std::make_shared<const LogicalNode>(
        ScanNode{.table = table, .table_name = "t", .fields = {0}, .ids = {id}});
  };
  const auto cost = [](const LogicalNodePtr& probe, const LogicalNodePtr& witness) {
    const auto input = Join(
        {.kind = JoinKind::kNullAwareAnti, .left = probe, .right = witness, .keys = {Key(kA, kD)}});
    RowEstimates estimates;
    const auto result = SearchDirectedJoins(input, estimates);
    EXPECT_EQ(result.search, DPhypStatus::kComplete);
    return result.best_cost;
  };
  const auto a = mixed(kA);
  const auto d = mixed(kD);
  // Charge the build, all probes and the survivors. Empty D keeps the
  // six NULL probes. With two non-NULL keys, two of four values survive.
  EXPECT_EQ(cost(a, Scan(kD, 0)), 10 + 10);
  EXPECT_EQ(cost(a, Scan(kD, 2)), 2 + 10 + 2);
  const auto observe = [&](const LogicalNodePtr& witness) {
    return TraceDirected(Join(
        {.kind = JoinKind::kNullAwareAnti, .left = a, .right = witness, .keys = {Key(kA, kD)}}));
  };
  const auto coverage = observe(Scan(kD, 2));
  const auto* anti = coverage.Find("witness_rows", "complement");
  ASSERT_NE(anti, nullptr);
  EXPECT_EQ(testing::Fact(*anti, "probe_non_null"), 4);
  EXPECT_EQ(testing::Fact(*anti, "probe_total"), 10);
  EXPECT_EQ(testing::Fact(*anti, "eligible"), 4);
  EXPECT_EQ(testing::Fact(*anti, "rows"), 2);
  const auto empty = observe(Scan(kD, 0));
  const auto* kept = empty.Find("witness_rows", "empty_witness");
  ASSERT_NE(kept, nullptr);
  EXPECT_EQ(testing::Fact(*kept, "rows"), 10);
  const auto with_null = observe(d);
  const auto* none = with_null.Find("witness_rows", "null_witness");
  ASSERT_NE(none, nullptr);
  EXPECT_EQ(testing::Fact(*none, "witness_has_null"), 1);
  EXPECT_EQ(testing::Fact(*none, "rows"), 0);
  EXPECT_EQ(cost(TwoNullKeys(kA), Scan(kD, 2)), 2 + 2);
  EXPECT_EQ(cost(a, TwoNullKeys(kD)), 2 + 10);
  EXPECT_EQ(cost(Scan(kA, 100), d), 10 + 100);

  // A NULL seen in scan statistics need not reach a filtered or joined D.
  const Predicate non_null{.kind = Predicate::Kind::kIsNotNull, .column = BoundColumn{.id = kD}};
  const auto filtered =
      std::make_shared<const LogicalNode>(FilterNode{.input = d, .predicates = {non_null}});
  EXPECT_EQ(cost(Scan(kA, 100), filtered), 4 + 100 + 96);
  const auto filtered_trace = observe(filtered);
  const auto* evidence = filtered_trace.Find("directed_proof", "null_evidence");
  ASSERT_NE(evidence, nullptr);
  EXPECT_EQ(testing::Fact(*evidence, "raw_witness"), 0);
  EXPECT_EQ(testing::Fact(*evidence, "witness_has_null"), 0);
  EXPECT_EQ(testing::Fact(*evidence, "probe_fraction_known"), 1);
  const auto joined = Join({.left = d, .right = Scan(kB, 4), .keys = {Key(kD, kB)}});
  EXPECT_EQ(cost(Scan(kA, 100), joined), (4 + 10) + (10 + 100 + 96));
}

TEST(DirectedJoinSearchTest, OrdinaryMarkMovesItsWholeConditionAheadOfFanout) {
  const auto copies = Join({.left = Scan(kA, 100),
                            .right = Scan(kB, 1000),
                            .keys = {Key(kA, kB)},
                            .build = BuildSide::kLeft});
  const auto condition = IsNull(Ref(kA));
  for (const bool keyed : {false, true}) {
    JoinNode lookup{.kind = JoinKind::kMark,
                    .left = copies,
                    .right = Scan(kD, 20),
                    .residual = {condition},
                    .mark = kMark};
    if (keyed) {
      lookup.keys.push_back(Key(kA, kD, true));
    }
    const auto input = ResolveSubtreePositions(Join(std::move(lookup)));
    RowEstimates estimates;
    const auto result = SearchDirectedJoins(input, estimates);
    ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
    const auto& inner = Top(result.root);
    ASSERT_EQ(inner.kind, JoinKind::kInner);
    const auto& mark = Top(Side(inner, kA));
    ASSERT_EQ(mark.kind, JoinKind::kMark);
    EXPECT_EQ(mark.mark, kMark);
    EXPECT_EQ(mark.build, BuildSide::kRight);
    ASSERT_EQ(mark.keys.size(), keyed ? 1U : 0U);
    if (keyed) {
      EXPECT_TRUE(mark.keys.front().null_equal);
    }
    ASSERT_EQ(mark.residual.size(), 1U);
    EXPECT_TRUE(SameExpr(*mark.residual.front(), *condition));
  }
}

TEST(DirectedJoinSearchTest, SearchesScalarSubqueriesAfterUnnesting) {
  auto catalog = testing::MakeCatalog();
  const auto table = [](int64_t rows) { return std::get<ScanNode>(*Scan(kA, rows)).table; };
  ASSERT_TRUE(catalog.Register("people", table(100)).ok());
  ASSERT_TRUE(catalog.Register("trips", table(400)).ok());
  ASSERT_TRUE(catalog.Register("visits", table(50)).ok());
  for (const auto kind : {JoinKind::kSingle, JoinKind::kOneRow}) {
    SCOPED_TRACE(ToString(kind));
    const auto bound = testing::BindSql(
        kind == JoinKind::kSingle
            ? "SELECT a.k, (SELECT d.n FROM (SELECT k, count(*) AS n FROM visits GROUP BY k) d "
              "WHERE d.k = a.k) FROM people a JOIN trips b ON a.k = b.k"
            : "SELECT a.k, (SELECT count(*) FROM visits) FROM people a JOIN trips b ON a.k = b.k",
        catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    const auto input = Optimized(*bound, {.join_order = JoinOrderSearch::kDPccp});
    ASSERT_EQ(Top(input.root).kind, kind) << Explain(input);
    RowEstimates estimates;
    const auto result = SearchDirectedJoins(input.root, estimates);
    if (kind == JoinKind::kOneRow) {
      // The late broadcast ties attaching to the probe. Attaching to
      // the smaller build would gather the scalar once per match.
      EXPECT_EQ(result.search, DPhypStatus::kComplete);
      EXPECT_EQ(result.complete_orders, 5U);
      EXPECT_EQ(result.best_cost, result.input_cost);
      EXPECT_EQ(result.root, input.root);
      continue;
    }
    ASSERT_NE(result.root, input.root) << Explain(input);
    const LogicalPlan winner{.root = result.root, .output = input.output};
    EXPECT_EQ(PositionMismatch(winner), std::nullopt);
    EXPECT_EQ(OutputIds(*winner.root), OutputIds(*input.root));
    EXPECT_EQ(Top(winner.root).kind, JoinKind::kInner);
    EXPECT_EQ(SearchDirectedJoins(winner.root, estimates).root, winner.root);
  }
}

TEST(DirectedJoinSearchTest, SingleRequiresEveryGroupingKeyThroughAliases) {
  constexpr ColumnId kFirst{11};
  constexpr ColumnId kSecond{12};
  constexpr ColumnId kRepeat{13};
  const auto group = std::make_shared<const LogicalNode>(
      GroupAggregateNode{.input = Scan(kD, 400, kPickup),
                         .keys = {{.id = kD, .name = "k"}, {.id = kPickup, .name = "v"}},
                         .key_ids = {kC, kZone}});
  const BoundColumn first{.id = kC, .name = "k"};
  const auto aliases = std::make_shared<const LogicalNode>(
      ProjectNode{.input = group,
                  .columns = {first, {.id = kZone, .name = "v"}, first},
                  .ids = {kFirst, kSecond, kRepeat}});
  const auto input = [&](ColumnId other) {
    const auto single = Join({.kind = JoinKind::kSingle,
                              .left = Scan(kA, 100, kRider),
                              .right = aliases,
                              .keys = {Key(kA, kFirst), Key(kRider, other, true)},
                              .residual = {IsNull(Ref(kRepeat))},
                              .span = kCondition});
    return ResolveSubtreePositions(
        Join({.left = single, .right = Scan(kB, 1), .keys = {Key(kA, kB)}}));
  };
  RowEstimates estimates;
  const auto incomplete = input(kRepeat);
  const auto rejected = SearchDirectedJoins(incomplete, estimates);
  EXPECT_FALSE(rejected.search);
  EXPECT_EQ(rejected.reason, JoinSearchReason::kUnprovedScalarCardinality);
  EXPECT_EQ(rejected.root, incomplete);
  const auto complete = input(kSecond);
  const auto result = SearchDirectedJoins(complete, estimates);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(complete, result));
  // The residual assembles and tests at most one candidate per probe,
  // even when the estimated number of groups exceeds the key domain.
  // The second grouping key is also held and gathered once per output.
  EXPECT_EQ(result.input_cost, 400 + (2 * 100) + 2 + (2 * 100) + (400 + 100));
  EXPECT_EQ(result.best_cost, 400 + (2 * 1) + 2 + (2 * 1) + (400 + 1));
  const auto& single = Top(result.root);
  ASSERT_EQ(single.kind, JoinKind::kSingle);
  EXPECT_EQ(single.span, kCondition);
  EXPECT_EQ(single.estimate, 1);
  EXPECT_EQ(single.build, BuildSide::kRight);
  EXPECT_EQ(single.left_input_estimate, 1);
  EXPECT_EQ(estimates.Rows(*single.right), 400);
  ASSERT_EQ(single.keys.size(), 2U);
  EXPECT_EQ(single.keys[0].right.id, kC);
  EXPECT_EQ(single.keys[1].right.id, kZone);
  EXPECT_TRUE(single.keys[1].null_equal);
  ASSERT_EQ(single.residual.size(), 1U);
  EXPECT_TRUE(SameExpr(*single.residual.front(), *IsNull(Ref(kC))));
}

TEST(DirectedJoinSearchTest, OneRowUsesOneOfSeveralAnchorsExactlyOnce) {
  const auto count = std::make_shared<const LogicalNode>(
      AggregateNode{.input = Scan(kD, 0), .aggregates = {{.kind = AggKind::kCountStar, .id = kC}}});
  const auto scalar = [&](const LogicalNodePtr& probe) {
    return Join({.kind = JoinKind::kOneRow, .left = probe, .right = count, .span = kCondition});
  };
  const auto a = Scan(kA, 400);
  const auto b = Scan(kB, 200);
  const auto inner = [&](const LogicalNodePtr& right) {
    return Join({.left = a, .right = right, .keys = {Key(kA, kB)}});
  };
  for (const bool early_build : {false, true}) {
    const auto tree = early_build ? inner(scalar(b)) : scalar(inner(b));
    const auto input = ResolveSubtreePositions(tree);
    const auto trace = TraceDirected(input, TraceLevel::kSearch, {.batch_size = 3});
    EXPECT_NE(trace.Find("directed_work", "broadcast"), nullptr);
    // The scalar must be on the right, and when BC is already solved it
    // cannot be attached again at the split A | BC.
    const auto* rejected = trace.Find("split", "ineligible_orientation");
    ASSERT_NE(rejected, nullptr);
    const auto lookup_index = early_build ? 0U : 1U;
    EXPECT_EQ(testing::Fact(*rejected, "operator"), lookup_index);
    EXPECT_EQ(testing::Fact(*rejected, "tried_reverse"), 0);
    EXPECT_EQ(testing::Fact(*rejected, "fixed_right"), 1);
    EXPECT_TRUE(std::ranges::any_of(trace.events, [&](const TraceEvent& event) {
      return event.rule == "split" && event.reason == "operator_consumed" &&
             testing::Fact(event, "operator") == lookup_index &&
             testing::Fact(event, "left") == JoinVertex(0) &&
             testing::Fact(event, "right") == (JoinVertex(1) | JoinVertex(2)) &&
             testing::Fact(event, "left_used") == 0 &&
             testing::Fact(event, "right_used") == JoinVertex(lookup_index);
    }));
    const auto* memory = trace.Find("broadcast_memory", "repeated_values");
    ASSERT_NE(memory, nullptr);
    EXPECT_EQ(testing::Fact(*memory, "batch_size"), 3);
    EXPECT_EQ(testing::Fact(*memory, "width"), 8);
    EXPECT_EQ(testing::Fact(*memory, "repeated_bytes"), 24);
    EXPECT_EQ(testing::Fact(*memory, "build_bytes"), 40);
    RowEstimates estimates;
    const auto result = SearchDirectedJoins(input, estimates);
    ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
    // Both INNER orientations for each early placement and just one late
    // placement over AB, even though both discovery edges cross AB and C.
    EXPECT_EQ(result.complete_orders, 5U);
    EXPECT_EQ(result.hyperedges, 3U);
    EXPECT_EQ(result.reason, JoinSearchReason::kNone);
    // The 400-row probe is a better anchor than the 200-row build
    // (800 extra gathers) or the 800-row join result.
    EXPECT_EQ(result.input_cost, 1000 + 1 + (early_build ? 200 + 200 + 800 : 800));
    EXPECT_EQ(result.best_cost, 1000 + 1 + 400);
    const auto& root = Top(result.root);
    ASSERT_EQ(root.kind, JoinKind::kInner);
    const auto& lookup = Top(Side(root, kA));
    ASSERT_EQ(lookup.kind, JoinKind::kOneRow);
    EXPECT_EQ(lookup.span, kCondition);
    EXPECT_EQ(lookup.build, BuildSide::kRight);
    EXPECT_EQ(lookup.estimate, 400);
    EXPECT_TRUE(lookup.keys.empty());
    EXPECT_TRUE(lookup.residual.empty());
    EXPECT_EQ(OutputIds(*lookup.right), std::vector{kC});
  }
}

TEST(DirectedJoinSearchTest, OneRowCanWaitForASelectiveInnerUnlessItReadsTheValue) {
  const BoundColumn arg{.id = kD, .name = "k"};
  const auto totals = std::make_shared<const LogicalNode>(
      AggregateNode{.input = Scan(kD, 50),
                    .aggregates = {{.kind = AggKind::kMin, .arg = arg, .id = kC},
                                   {.kind = AggKind::kMax, .arg = arg, .id = kZone},
                                   {.kind = AggKind::kCount, .arg = arg, .id = kPickup}}});
  const auto lookup = Join({.kind = JoinKind::kOneRow, .left = Scan(kA, 100), .right = totals});
  JoinNode inner{.left = lookup, .right = TwoNullKeys(kB), .keys = {Key(kA, kB)}};
  RowEstimates estimates;
  const auto input = ResolveSubtreePositions(Join(inner));
  const auto result = SearchDirectedJoins(input, estimates);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
  // An ordinary equality against two NULLs eliminates both probes.
  EXPECT_EQ(Top(result.root).kind, JoinKind::kOneRow);
  EXPECT_EQ(Top(result.root).estimate, 0);
  EXPECT_EQ(result.best_cost, 2 + 1);
  inner.residual = {IsNull(Ref(kC))};
  const auto dependent = ResolveSubtreePositions(Join(inner));
  const auto fixed = SearchDirectedJoins(dependent, estimates);
  EXPECT_EQ(fixed.search, DPhypStatus::kComplete);
  EXPECT_EQ(fixed.complete_orders, 2U);
  EXPECT_EQ(fixed.root, dependent);
}

TEST(DirectedJoinSearchTest, ScalarBuildNeedsBothCardinalityAndTotalEvaluation) {
  const auto d = Scan(kD, 2);
  const auto checked = std::make_shared<const LogicalNode>(AggregateNode{
      .input = d,
      .aggregates = {{.kind = AggKind::kSingleValue, .arg = BoundColumn{.id = kD}, .id = kC}}});
  const auto pair = Join({.left = d, .right = Scan(kC, 1), .keys = {Key(kD, kC)}});
  const auto grouped = std::make_shared<const LogicalNode>(
      GroupAggregateNode{.input = d, .keys = {{.id = kD}}, .key_ids = {kC}});
  const auto probe = Join({.left = Scan(kA, 100), .right = Scan(kB, 400), .keys = {Key(kA, kB)}});
  const auto folded = std::make_shared<const LogicalNode>(
      RowCountNode{.table = std::make_shared<testing::FakeTable>(
                       std::get<ScanNode>(*d).table->schema(), std::nullopt),
                   .id = kC});
  const auto unsafe = std::make_shared<const LogicalNode>(
      AggregateNode{.input = checked, .aggregates = {{.kind = AggKind::kCountStar, .id = kZone}}});
  using enum JoinSearchReason;
  for (const auto& [build, reason] :
       {std::pair{d, kUnprovedScalarCardinality}, std::pair{checked, kUnsafeScalarAggregate},
        std::pair{pair, kUnprovedScalarCardinality}, std::pair{grouped, kUnprovedScalarCardinality},
        std::pair{folded, kUnprovedScalarCardinality}, std::pair{unsafe, kAggregateInput}}) {
    const auto input =
        ResolveSubtreePositions(Join({.kind = JoinKind::kOneRow, .left = probe, .right = build}));
    RowEstimates estimates;
    const auto result = SearchDirectedJoins(input, estimates);
    EXPECT_FALSE(result.search);
    EXPECT_EQ(result.reason, reason);
    EXPECT_EQ(result.root, input);
  }
}

TEST(DirectedJoinSearchTest, SingleRejectsRepeatedGroupingSetsAndComputedKeys) {
  const auto d = Scan(kD, 50);
  const auto sets = std::make_shared<const LogicalNode>(
      GroupingSetsNode{.input = d, .keys = {{.id = kD}}, .key_ids = {kC}, .sets = {{0}, {0}}});
  const auto group = std::make_shared<const LogicalNode>(
      GroupAggregateNode{.input = d, .keys = {{.id = kD}}, .key_ids = {kZone}});
  const auto constant =
      std::make_shared<const Expr>(Expr{.node = ConstantExpr{.value = {.value = Int128{1}}}});
  const auto computed = std::make_shared<const LogicalNode>(
      ComputeNode{.input = group, .exprs = {constant}, .ids = {kC}});
  const auto probe = Join({.left = Scan(kA, 100), .right = Scan(kB, 400), .keys = {Key(kA, kB)}});
  for (const auto& build : {sets, computed}) {
    const auto input = ResolveSubtreePositions(
        Join({.kind = JoinKind::kSingle, .left = probe, .right = build, .keys = {Key(kA, kC)}}));
    RowEstimates estimates;
    const auto result = SearchDirectedJoins(input, estimates);
    EXPECT_FALSE(result.search);
    EXPECT_EQ(result.reason, build == sets ? JoinSearchReason::kUnprovedScalarCardinality
                                           : JoinSearchReason::kComputedScalar);
    EXPECT_EQ(result.root, input);
  }
}

TEST(DirectedJoinSearchTest, UnsafeOnCannotMoveAcrossAnEmptyBuild) {
  // C is empty, so the input never evaluates the sum, which overflows at A.k = 1.
  constexpr Int128 kMax = std::numeric_limits<int64_t>::max();
  const auto literal =
      std::make_shared<const Expr>(Expr{.node = ConstantExpr{.value = {.value = kMax}}});
  const auto sum = std::make_shared<const Expr>(
      Expr{.node = ArithExpr{.op = ArithOp::kAdd, .left = Ref(kA), .right = literal}});
  const auto pair = Join({.left = Scan(kA, 100), .right = Scan(kC, 0), .keys = {Key(kA, kC)}});
  const auto input = ResolveSubtreePositions(Join({.kind = JoinKind::kSemi,
                                                   .left = pair,
                                                   .right = Scan(kD, 10),
                                                   .keys = {Key(kA, kD)},
                                                   .residual = {IsNull(sum)}}));
  RowEstimates estimates;
  const auto result = SearchDirectedJoins(input, estimates);
  EXPECT_FALSE(result.search);
  EXPECT_EQ(result.reason, JoinSearchReason::kUnsafeResidual);
  EXPECT_EQ(result.root, input);
  ExpectResolved(input, result.root);
  const auto region = ExtractJoinRegion(input, JoinRegionMode::kDirected);
  if (!region) {
    FAIL() << "expected a directed region";
  }
  testing::TraceRecorder sink;
  PlannerTrace trace(sink);
  trace.Start();
  const auto refused = SearchDirectedRegion(input, *region, estimates, kBuildSideRatio, {}, &trace);
  trace.Finish(true);
  EXPECT_EQ(refused.reason, result.reason);
  const auto* rejection = sink.Find("directed_proof", "unsafe_residual");
  ASSERT_NE(rejection, nullptr);
  EXPECT_EQ(testing::Fact(*rejection, "residual"), 0);
  EXPECT_EQ(sink.Find("directed_work"), nullptr);
}

TEST(DirectedJoinSearchTest, DecimalResidualCanUseBoundsOnAHiddenRightInput) {
  // SEMI, ANTI and MARK hide the right columns from the output, but the
  // residual reads them before deciding whether the pair matches.
  const auto amount = std::make_shared<const Expr>(
      Expr{.node = ColumnExpr{.id = kPickup}, .type = LogicalType::Decimal(4, 2)});
  const auto cast = std::make_shared<const Expr>(
      Expr{.node = CastExpr{.operand = amount}, .type = LogicalType::Decimal(5, 3)});
  const auto schema = arrow::schema(
      {arrow::field("k", arrow::int64()), arrow::field("v", arrow::decimal128(4, 2))});
  for (const bool bounded : {false, true}) {
    SCOPED_TRACE(bounded);
    auto table = std::make_shared<testing::FakeTable>(schema, 10);
    if (bounded) {
      table->WithStats(0, 1, {.min = -9999, .max = 9999, .rows = 10});
    }
    const auto right = std::make_shared<const LogicalNode>(
        ScanNode{.table = table, .table_name = "d", .fields = {0, 1}, .ids = {kD, kPickup}});
    for (const auto kind : {JoinKind::kLeft, JoinKind::kSemi, JoinKind::kAnti, JoinKind::kMark}) {
      SCOPED_TRACE(ToString(kind));
      const auto mark = Traits(kind).appends_mark ? kMark : kNoColumnId;
      const auto input = ResolveSubtreePositions(Join({.kind = kind,
                                                       .left = Scan(kA, 100),
                                                       .right = right,
                                                       .keys = {Key(kA, kD)},
                                                       .residual = {IsNull(cast)},
                                                       .mark = mark}));
      RowEstimates estimates;
      const auto result = SearchDirectedJoins(input, estimates);
      if (bounded) {
        EXPECT_EQ(result.search, DPhypStatus::kComplete);
      } else {
        EXPECT_FALSE(result.search);
        EXPECT_EQ(result.reason, JoinSearchReason::kUnsafeResidual);
        EXPECT_EQ(result.root, input);
      }
    }
  }
}

TEST(DirectedJoinSearchTest, TraceIdentifiesTheConsumerThatStillNeedsAWitness) {
  // Exercise the visibility guard independently of extraction. Start with a
  // legal inner tree, then propose hiding B while its output is still needed.
  const auto ab = Join({.left = Scan(kA, 10), .right = Scan(kB, 10), .keys = {Key(kA, kB)}});
  const auto tree = Join({.left = ab, .right = Scan(kC, 10), .keys = {Key(kB, kC)}});
  auto extracted = ExtractJoinRegion(tree, JoinRegionMode::kDirected);
  if (!extracted) {
    FAIL() << "expected a directed region";
  }
  auto& region = *extracted;
  ASSERT_EQ(region.joins.size(), 2U);
  auto semi = Top(ab);
  semi.kind = JoinKind::kSemi;
  region.joins[0].original = Join(std::move(semi));
  for (const bool output : {true, false}) {
    SCOPED_TRACE(output);
    if (!output) {
      std::erase(region.output, kB);
    }
    RowEstimates plain_estimates;
    const auto plain = SearchDirectedRegion(tree, region, plain_estimates, kBuildSideRatio, {});
    testing::TraceRecorder events;
    PlannerTrace trace(events, {.level = TraceLevel::kSearch, .rule = "split"});
    trace.Start();
    RowEstimates estimates(&trace);
    const auto result = SearchDirectedRegion(tree, region, estimates, kBuildSideRatio, {}, &trace);
    trace.Finish(true);
    ASSERT_EQ(result.search, DPhypStatus::kNoPlan);
    EXPECT_EQ(result.search, plain.search);
    EXPECT_EQ(result.root, tree);
    EXPECT_EQ(result.work, plain.work);
    EXPECT_EQ(result.entries, plain.entries);
    const auto* live = events.Find("split", "live_witness");
    ASSERT_NE(live, nullptr);
    EXPECT_EQ(testing::Fact(*live, "operator"), 0);
    EXPECT_EQ(testing::Fact(*live, "live"), JoinVertex(1));
    EXPECT_EQ(testing::Fact(*live, "consumer"), output ? -1 : 1);
    const auto* reversed = events.Find("split", "ineligible_orientation");
    ASSERT_NE(reversed, nullptr);
    EXPECT_EQ(testing::Fact(*reversed, "operator"), 0);
    EXPECT_EQ(testing::Fact(*reversed, "tried_reverse"), 0);
    EXPECT_EQ(testing::Fact(*reversed, "fixed_right"), 0);
    EXPECT_GT(testing::Fact(*live, "left_candidate").value_or(0), 0);
    EXPECT_GT(testing::Fact(*live, "right_candidate").value_or(0), 0);
    const auto* child = events.Find("split", "unsolved_child");
    ASSERT_NE(child, nullptr);
    EXPECT_EQ(testing::Fact(*child, "missing_left"), 1);
    EXPECT_EQ(testing::Fact(*child, "missing_right"), 0);
    const auto* missing = events.Find("split", "missing_input");
    ASSERT_NE(missing, nullptr);
    EXPECT_NE(testing::Fact(*missing, "missing").value_or(0), 0);
    EXPECT_EQ(events.Find("orientation"), nullptr);
  }
}

TEST(DirectedJoinSearchTest, BudgetExhaustionKeepsTheOriginalCompletePlan) {
  const auto input = TwoKeys(1, false);
  RowEstimates estimates;
  const auto work = SearchDirectedJoins(input, estimates, kBuildSideRatio, {.max_work = 1});
  EXPECT_EQ(work.search, DPhypStatus::kWorkLimit);
  EXPECT_EQ(work.root, input);
  const auto full = SearchDirectedJoins(input, estimates);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, full));
  ASSERT_GT(full.work, 1U);
  const auto last =
      SearchDirectedJoins(input, estimates, kBuildSideRatio, {.max_work = full.work - 1});
  EXPECT_EQ(last.search, DPhypStatus::kWorkLimit);
  EXPECT_EQ(last.root, input);
  testing::TraceRecorder events;
  PlannerTrace trace(events, {.level = TraceLevel::kSearch, .rule = "work_limit"});
  trace.Start();
  RowEstimates observed(&trace);
  const auto stopped =
      SearchDirectedJoins(input, observed, kBuildSideRatio, {.max_work = full.work - 1});
  trace.Finish(true);
  EXPECT_EQ(stopped.work, last.work);
  EXPECT_EQ(stopped.search, last.search);
  EXPECT_EQ(stopped.root, input);
  const auto* limit = events.Find("work_limit", "orientation");
  ASSERT_NE(limit, nullptr);
  EXPECT_EQ(testing::Fact(*limit, "max_work"), testing::Fact(*limit, "work"));
  EXPECT_GT(testing::Fact(*limit, "left_candidate").value_or(0), 0);
  EXPECT_GT(testing::Fact(*limit, "right_candidate").value_or(0), 0);
  const auto leaves = SearchDirectedJoins(input, estimates, kBuildSideRatio, {.max_entries = 3});
  EXPECT_EQ(leaves.search, DPhypStatus::kMemoLimit);
  EXPECT_EQ(leaves.root, input);
  const auto memo = SearchDirectedJoins(input, estimates, kBuildSideRatio, {.max_entries = 4});
  EXPECT_EQ(memo.search, DPhypStatus::kMemoLimit);
  EXPECT_EQ(memo.root, input);
  ExpectResolved(input, memo.root);
}

}  // namespace
}  // namespace antb1::plan
