#include "../inner_join_search.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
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
#include "../join_cost.h"
#include "../join_memory.h"
#include "../join_statistics.h"
#include "../post_unnesting_search.h"
#include "plan_test_util.h"
#include "trace_test_util.h"

namespace antb1::plan {
namespace {

constexpr ColumnId kA{1};
constexpr ColumnId kB{2};
constexpr ColumnId kC{3};
constexpr ColumnId kD{4};
constexpr ColumnId kBx{5};
constexpr ColumnId kCx{6};
constexpr ColumnId kAx{7};
constexpr ColumnId kCy{8};

const char* FieldName(ColumnId id) {
  if (id == kCy) {
    return "y";
  }
  return id == kAx || id == kBx || id == kCx ? "x" : "k";
}

// Only k has a known range when supplied. A second column x always has an unknown domain.
LogicalNodePtr Scan(ColumnId k, std::optional<int64_t> rows,
                    std::optional<int64_t> max = std::nullopt, ColumnId x = kNoColumnId) {
  auto table = std::make_shared<testing::FakeTable>(
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("x", arrow::int64())}), rows);
  if (max && rows) {
    table->WithStats(0, 0, {.min = 1, .max = *max, .rows = *rows});
  }
  ScanNode scan{.table = table, .table_name = "t", .fields = {0}, .ids = {k}};
  if (x != kNoColumnId) {
    scan.fields.push_back(1);
    scan.ids.push_back(x);
  }
  return std::make_shared<const LogicalNode>(std::move(scan));
}

LogicalNodePtr Join(LogicalNodePtr left, LogicalNodePtr right, ColumnId a, ColumnId b,
                    bool null_equal = false) {
  const JoinKey key{.left = {.id = a, .name = FieldName(a)},
                    .right = {.id = b, .name = FieldName(b)},
                    .null_equal = null_equal};
  const auto build = ChooseBuildSide(EstimateRows(*left), EstimateRows(*right));
  return std::make_shared<const LogicalNode>(
      JoinNode{.left = std::move(left), .right = std::move(right), .keys = {key}, .build = build});
}

const JoinNode& Top(const LogicalNodePtr& root) {
  if (const auto* project = std::get_if<ProjectNode>(root.get())) {
    return Top(project->input);
  }
  return std::get<JoinNode>(*root);
}

void ExpectWinner(const LogicalNodePtr& original, const InnerJoinResult& result) {
  ASSERT_EQ(result.search, DPhypStatus::kComplete);
  ASSERT_NE(result.root, nullptr);
  ASSERT_NE(result.root, original);
  EXPECT_GE(result.best_cost, 0);
  EXPECT_LT(result.best_cost, result.input_cost);
  LogicalPlan plan{.root = result.root};
  for (const ColumnId id : OutputIds(*original)) {
    plan.output.push_back({.name = FieldName(id), .id = id});
  }
  EXPECT_EQ(OutputIds(*plan.root), OutputIds(*original));
  EXPECT_EQ(PositionMismatch(plan), std::nullopt);
  EXPECT_TRUE(FreeVariables(*plan.root).empty());
}

void ExpectOnlyKey(const JoinNode& join, ColumnId a, ColumnId b, bool null_equal = false) {
  ASSERT_EQ(join.keys.size(), 1U);
  EXPECT_TRUE(join.residual.empty());
  const auto& key = join.keys.front();
  EXPECT_EQ(key.null_equal, null_equal);
  EXPECT_TRUE((key.left.id == a && key.right.id == b) || (key.left.id == b && key.right.id == a));
}

TEST(InnerJoinSearchTest, PrefersTwoSelectiveChildrenToALargeIntermediate) {
  // AB and CD each produce 1,000 rows. B.x = C.x has no known divisor, so delaying
  // it until both pairs are complete avoids a million-row intermediate.
  const auto ab = Join(Scan(kA, 1000, 1000), Scan(kB, 1000, 1000, kBx), kA, kB);
  const auto abc = Join(ab, Scan(kC, 1000, 1000, kCx), kBx, kCx);
  const auto input = ResolveSubtreePositions(Join(abc, Scan(kD, 1000, 1000), kC, kD));
  RowEstimates estimates;
  const auto result = SearchInnerJoins(input, estimates);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
  EXPECT_EQ(result.input_cost, 2'004'000);
  EXPECT_EQ(result.best_cost, 1'005'000);
  EXPECT_EQ(result.inferred_keys, 0U);
  const auto& root = Top(result.root);
  EXPECT_EQ(OutputIds(*root.left), (std::vector{kA, kB, kBx}));
  EXPECT_EQ(OutputIds(*root.right), (std::vector{kC, kCx, kD}));
  ExpectOnlyKey(root, kBx, kCx);
  ExpectOnlyKey(Top(root.left), kA, kB);
  ExpectOnlyKey(Top(root.right), kC, kD);
  EXPECT_EQ(Top(root.left).estimate, 1000);
  EXPECT_EQ(Top(root.right).estimate, 1000);
  EXPECT_EQ(root.estimate, 1'000'000);
}

LogicalNodePtr Chain(bool ab_null_equal, bool bc_null_equal) {
  auto ab = Join(Scan(kA, 4), Scan(kB, 1000), kA, kB, ab_null_equal);
  return ResolveSubtreePositions(Join(std::move(ab), Scan(kC, 5), kB, kC, bc_null_equal));
}

TEST(InnerJoinSearchTest, InfersTheSmallPairAndKeepsOneIndependentKeyAboveIt) {
  for (const bool null_equal : {false, true}) {
    SCOPED_TRACE(null_equal);
    const auto input = Chain(null_equal, null_equal);
    RowEstimates estimates;
    const auto result = SearchInnerJoins(input, estimates);
    ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
    EXPECT_EQ(result.input_cost, 24'009);
    EXPECT_EQ(result.best_cost, 20'044);
    EXPECT_EQ(result.inferred_keys, 1U);
    EXPECT_EQ(result.hyperedges, 3U);
    EXPECT_EQ(result.reason, JoinSearchReason::kNone);
    const auto& root = Top(result.root);
    EXPECT_EQ(OutputIds(*root.left), (std::vector{kA, kC}));
    EXPECT_EQ(OutputIds(*root.right), std::vector{kB});
    ExpectOnlyKey(Top(root.left), kA, kC, null_equal);
    ASSERT_EQ(root.keys.size(), 1U);
    EXPECT_TRUE(root.residual.empty());
    EXPECT_EQ(root.keys.front().null_equal, null_equal);
    EXPECT_EQ(root.keys.front().right.id, kB);
    EXPECT_TRUE(root.keys.front().left.id == kA || root.keys.front().left.id == kC);
    EXPECT_EQ(Top(root.left).estimate, 20);
    EXPECT_EQ(root.estimate, 20'000);
    EXPECT_EQ(root.build, BuildSide::kLeft);
  }
}

TEST(InnerJoinSearchTest, TraceSeparatesPricingAKeyCycleFromReconstructingTheWinner) {
  for (const bool uniform : {false, true}) {
    SCOPED_TRACE(uniform);
    const auto ab = Join(Scan(kA, 4, 4), Scan(kB, 1000, uniform ? 4 : 20), kA, kB);
    const auto tree = ResolveSubtreePositions(Join(ab, Scan(kC, 5, 4), kB, kC));
    const DPhypLimits limits{.memory_limit = 1};
    RowEstimates plain_estimates;
    const auto plain = SearchInnerJoins(tree, plain_estimates, kBuildSideRatio, limits);
    testing::TraceRecorder events;
    PlannerTrace trace(events, {.level = TraceLevel::kSearch});
    trace.Start();
    RowEstimates estimates(&trace);
    const auto result = SearchInnerJoins(tree, estimates, kBuildSideRatio, limits);
    trace.Finish(true);
    ASSERT_EQ(result.search, DPhypStatus::kComplete);
    EXPECT_EQ(result.work, plain.work);
    EXPECT_EQ(result.best_cost, plain.best_cost);
    EXPECT_EQ(result.entries, plain.entries);
    EXPECT_EQ(Explain({.root = result.root}), Explain({.root = plain.root}));
    EXPECT_EQ(events.Find("crossing_key", "uniform_domains") != nullptr, uniform);
    EXPECT_EQ(events.Find("crossing_key", "already_implied") != nullptr, !uniform);
    const auto* dropped = events.Find("reconstruct_key", "already_implied");
    ASSERT_NE(dropped, nullptr);
    EXPECT_EQ(testing::Fact(*dropped, "null_equal"), 0);
    EXPECT_GT(testing::Fact(*dropped, "a_column").value_or(0), 0);
    EXPECT_GT(testing::Fact(*dropped, "b_column").value_or(0), 0);
  }
}

TEST(InnerJoinSearchTest, HonorsTheBuildRatioOnTheWinningSplit) {
  const auto input = Chain(false, false);
  RowEstimates estimates;
  // B has exactly 50 times as many rows as AC. Building AC at that threshold
  // requires choosing the other orientation, with AC on the right.
  const auto result = SearchInnerJoins(input, estimates, 5000);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
  const auto& root = Top(result.root);
  EXPECT_EQ(OutputIds(*root.left), std::vector{kB});
  EXPECT_EQ(root.build, BuildSide::kRight);
  EXPECT_EQ(Top(root.right).estimate, 20);
  EXPECT_EQ(result.best_cost, 20'044);
}

TEST(InnerJoinSearchTest, PricesTheSideThatWillActuallyBeBuilt) {
  const auto ab = Join(Scan(kA, 2), Scan(kB, 5), kA, kB);
  const auto input = ResolveSubtreePositions(Join(ab, Scan(kC, 4), kB, kC));
  RowEstimates estimates;
  const auto result = SearchInnerJoins(input, estimates, 200);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
  // A on the left of C would build four rows at the threshold and cost 57.
  EXPECT_EQ(result.input_cost, 56);
  EXPECT_EQ(result.best_cost, 55);
  const auto& ca = Top(Top(result.root).left);
  EXPECT_EQ(ca.build, BuildSide::kRight);
  EXPECT_EQ(OutputIds(*ca.right), std::vector{kA});
}

TEST(InnerJoinSearchTest, KeepsInputWhenTheEmittedBuildSideErasesTheSaving) {
  // AB has four rows. Each of A.x = C.k and B.x = C.k contributes a divisor
  // of four to the subset model. It predicts one ABC row and builds ABC
  // against two D rows, for a total of (4 + 4) + (1 + 4) + (2 + 1) = 16.
  const auto ab = Join(Scan(kA, 4, 4, kAx), Scan(kB, 4, 4, kBx), kA, kB);
  auto abc = Top(Join(ab, Scan(kC, 4, 4, kCx), kBx, kC));
  abc.keys.push_back({.left = {.id = kAx, .name = "x"}, .right = {.id = kC, .name = "k"}});
  const auto input = ResolveSubtreePositions(
      Join(std::make_shared<const LogicalNode>(std::move(abc)), Scan(kD, 2), kCx, kD));
  ASSERT_EQ(Top(input).build, BuildSide::kRight);
  RowEstimates estimates;
  const auto result = SearchInnerJoins(input, estimates);
  ASSERT_EQ(result.search, DPhypStatus::kComplete);
  // Emission uses one divisor per step, so ABC has four rows. Building D
  // costs one more row than the memo predicted and ties the input exactly.
  EXPECT_EQ(result.input_cost, 17);
  EXPECT_EQ(result.best_cost, 17);
  EXPECT_EQ(result.root, input);
}

TEST(InnerJoinSearchTest, DoesNotInferAcrossMixedNullSemantics) {
  for (const bool null_equal : {false, true}) {
    SCOPED_TRACE(null_equal);
    const auto input = Chain(null_equal, !null_equal);
    RowEstimates estimates;
    const auto result = SearchInnerJoins(input, estimates);
    EXPECT_EQ(result.search, DPhypStatus::kComplete);
    EXPECT_EQ(result.inferred_keys, 0U);
    EXPECT_EQ(result.best_cost, result.input_cost);
    EXPECT_EQ(result.root, input);
  }
}

ExprPtr Ref(ColumnId id) {
  return std::make_shared<const Expr>(Expr{.node = ColumnExpr{.id = id}});
}

ExprPtr Less(ExprPtr left, ExprPtr right) {
  const Predicate less{.kind = Predicate::Kind::kCompareColumns,
                       .column = BoundColumn{.index = 0},
                       .other = BoundColumn{.index = 1},
                       .op = CompareOp::kLt};
  return std::make_shared<const Expr>(Expr{
      .node = PredicateExpr{.predicate = less, .operands = {std::move(left), std::move(right)}},
      .type = LogicalType::kBoolean});
}

LogicalNodePtr WithComparison(LogicalNodePtr left, ExprPtr comparison) {
  return ResolveSubtreePositions(std::make_shared<const LogicalNode>(JoinNode{
      .left = std::move(left), .right = Scan(kC, 5), .residual = {std::move(comparison)}}));
}

LogicalNodePtr SumComparison(std::optional<int64_t> max) {
  const auto ab = Join(Scan(kA, 2, max), Scan(kB, 3, max, kBx), kA, kB);
  const auto with_d = Join(ab, Scan(kD, 1000), kBx, kD);
  const auto sum = std::make_shared<const Expr>(
      Expr{.node = ArithExpr{.op = ArithOp::kAdd, .left = Ref(kA), .right = Ref(kB)}});
  return WithComparison(with_d, Less(sum, Ref(kC)));
}

LogicalNodePtr ChildContaining(const JoinNode& join, ColumnId id) {
  return std::ranges::contains(OutputIds(*join.left), id) ? join.left : join.right;
}

TEST(InnerJoinSearchTest, HyperedgeMakesCReachableImmediatelyAfterAB) {
  // C has no binary edge. (A.k + B.k) < C.k can join it to AB before the fanout from D.
  const auto input = SumComparison(1);
  RowEstimates estimates;
  const auto result = SearchInnerJoins(input, estimates);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
  EXPECT_EQ(result.inferred_keys, 0U);
  const auto& root = Top(result.root);
  ExpectOnlyKey(root, kBx, kD);
  EXPECT_EQ(OutputIds(*ChildContaining(root, kD)), std::vector{kD});
  const auto& abc = Top(ChildContaining(root, kA));
  EXPECT_EQ(OutputIds(*ChildContaining(abc, kC)), std::vector{kC});
  ExpectOnlyKey(Top(ChildContaining(abc, kA)), kA, kB);
  EXPECT_TRUE(abc.keys.empty());
  ASSERT_EQ(abc.residual.size(), 1U);
  EXPECT_TRUE(SameExpr(*abc.residual.front(), *Top(input).residual.front()));
}

TEST(InnerJoinSearchTest, LeavesPotentiallyOverflowingSumInPlace) {
  const auto input = SumComparison(std::nullopt);
  RowEstimates estimates;
  const auto result = SearchInnerJoins(input, estimates);
  EXPECT_EQ(result.search, std::nullopt);
  EXPECT_EQ(result.reason, JoinSearchReason::kUnsafeResidual);
  EXPECT_EQ(result.root, input);
}

TEST(InnerJoinSearchTest, DecimalWideningInAResidualRequiresPhysicalBounds) {
  // Rescaling either input may fail on a pair that a different order never compares.
  for (const bool bounded : {false, true}) {
    SCOPED_TRACE(bounded);
    Catalog catalog;
    auto table = std::make_shared<testing::FakeTable>(
        arrow::schema(
            {arrow::field("i", arrow::int64()), arrow::field("p", arrow::decimal128(4, 2))}),
        10);
    if (bounded) {
      table->WithStats(0, 1, {.min = -9999, .max = 9999, .rows = 10});
    }
    ASSERT_TRUE(catalog.Register("dec", table).ok());
    const auto bound = testing::BindSql(
        "SELECT a.i FROM dec a JOIN dec b ON a.i = b.i "
        "AND CAST(a.p AS DECIMAL(5,3)) < CAST(b.p AS DECIMAL(5,3)) "
        "JOIN dec c ON b.i = c.i",
        catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    RowEstimates estimates;
    const auto result = SearchInnerJoins(bound->root, estimates);
    if (bounded) {
      EXPECT_EQ(result.search, DPhypStatus::kComplete);
    } else {
      EXPECT_EQ(result.search, std::nullopt);
      EXPECT_EQ(result.reason, JoinSearchReason::kUnsafeResidual);
      EXPECT_EQ(result.root, bound->root);
    }
  }
}

TEST(InnerJoinSearchTest, KeepsACostlierChildToFitAnOverlappingBuild) {
  // AB emits 30 rows, either ABC emits 120. Building AB while its A
  // table is live reaches 2,176 bytes but leaves only 1,840. Probing
  // BC with A built separately costs more work but peaks at 2,064.
  const auto ab = Join(Scan(kB, 30, 10, kBx), Scan(kA, 10, 10), kB, kA);
  const auto abc = Join(Scan(kC, 40, 10, kCx), ab, kC, kBx);
  const auto root = ResolveSubtreePositions(Join(abc, Scan(kD, 100, 10), kCx, kD));
  RowEstimates estimates;
  DPhypLimits limits{.memory_limit = 6160, .batch_size = 4};
  const auto search = [&](const LogicalNodePtr& input) {
    return SearchInnerJoins(input, estimates, kBuildSideRatio, limits);
  };
  // D adds 4,000 retained bytes before executing ABC. Its 96-byte
  // window overlaps ABC's retained state, not the setup peak of AB.
  const auto chosen = search(root);
  ASSERT_EQ(chosen.search, DPhypStatus::kComplete);
  ASSERT_NE(chosen.root, root);
  EXPECT_EQ(chosen.input_cost, 1490);
  EXPECT_EQ(chosen.best_cost, 1580);
  EXPECT_EQ(chosen.input_peak_bytes, 6176);
  EXPECT_EQ(chosen.best_peak_bytes, 6160);
  EXPECT_EQ(OutputIds(*chosen.root), OutputIds(*root));
  const auto replay = search(chosen.root);
  EXPECT_EQ(replay.input_cost, chosen.best_cost);
  EXPECT_EQ(replay.input_peak_bytes, chosen.best_peak_bytes);
  EXPECT_EQ(replay.root, chosen.root);

  // The trace explains why the more expensive candidate wins, including
  // the exact one-byte-sensitive peak. Only search traces enumerate losers.
  for (const auto level : {TraceLevel::kSummary, TraceLevel::kDecisions, TraceLevel::kSearch}) {
    testing::TraceRecorder sink;
    PlannerTrace trace(sink, {.level = level});
    trace.Start();
    trace.SetRegion(3);
    RowEstimates traced_estimates(&trace);
    const auto traced = SearchInnerJoins(root, traced_estimates, kBuildSideRatio, limits);
    trace.Finish(true);
    EXPECT_EQ(traced.search, chosen.search);
    EXPECT_EQ(traced.input_cost, chosen.input_cost);
    EXPECT_EQ(traced.best_cost, chosen.best_cost);
    EXPECT_EQ(traced.best_peak_bytes, chosen.best_peak_bytes);
    EXPECT_EQ(traced.work, chosen.work);
    EXPECT_EQ(traced.entries, chosen.entries);
    EXPECT_EQ(traced.pairs, chosen.pairs);
    EXPECT_EQ(Explain(LogicalPlan{.root = traced.root}), Explain(LogicalPlan{.root = chosen.root}));
    const auto* comparison = sink.Find("preference", "only_candidate_fits");
    EXPECT_EQ(sink.Find("memory_dominance") != nullptr, level == TraceLevel::kSearch);
    EXPECT_EQ(sink.Find("inner_step", "candidate") != nullptr, level == TraceLevel::kSearch);
    if (level == TraceLevel::kSummary) {
      EXPECT_EQ(comparison, nullptr);
      EXPECT_EQ(sink.Find("work"), nullptr);
      continue;
    }
    EXPECT_NE(sink.Find("memory_bound", "needs_frontier"), nullptr);
    EXPECT_NE(sink.Find("reprice", "need_peak"), nullptr);
    EXPECT_NE(sink.Find("inner_step", "input"), nullptr);
    EXPECT_NE(sink.Find("inner_step", "reconstructed"), nullptr);
    EXPECT_NE(sink.Find("work", "rows"), nullptr);
    ASSERT_NE(comparison, nullptr);
    EXPECT_TRUE(std::ranges::any_of(sink.events, [&](const TraceEvent& e) {
      return e.rule == "preference" && e.reason == "only_candidate_fits" && e.region_id == 3 &&
             testing::Fact(e, "incumbent_cost") == chosen.input_cost &&
             testing::Fact(e, "cost") == chosen.best_cost &&
             testing::Fact(e, "peak_bytes") == chosen.best_peak_bytes &&
             testing::Fact(e, "incumbent_peak") == chosen.input_peak_bytes &&
             testing::Fact(e, "limit") == limits.memory_limit;
    }));
    if (level == TraceLevel::kSearch) {
      const auto* step = sink.Find("inner_step", "candidate");
      ASSERT_NE(step, nullptr);
      const auto candidate = testing::Fact(*step, "candidate").value_or(0);
      ASSERT_GT(candidate, 0);
      EXPECT_TRUE(std::ranges::any_of(sink.events, [&](const TraceEvent& e) {
        return e.rule == "memo" && testing::Fact(e, "candidate") == candidate &&
               testing::Fact(e, "cost") == testing::Fact(*step, "cost") &&
               testing::Fact(e, "peak_bytes") == testing::Fact(*step, "peak_bytes");
      }));
    }
  }

  // One byte less requires a different, more expensive order.
  limits.memory_limit = 6159;
  const auto tighter = search(root);
  ASSERT_EQ(tighter.search, DPhypStatus::kComplete);
  EXPECT_EQ(tighter.best_cost, 1710);
  EXPECT_LE(tighter.best_peak_bytes, 6159);
  EXPECT_NE(tighter.root, root);

  // With every plan on the same side of the budget, rank by work.
  for (const int64_t bytes : {1, 6176, 1'000'000}) {
    limits.memory_limit = bytes;
    const auto same = search(root);
    ASSERT_EQ(same.search, DPhypStatus::kComplete);
    EXPECT_EQ(same.root, root);
    EXPECT_EQ(same.best_cost, same.input_cost);
  }
  limits.memory_limit = 6160;
  limits.max_work = chosen.work - 1;
  const auto work = search(root);
  EXPECT_EQ(work.search, DPhypStatus::kWorkLimit);
  EXPECT_EQ(work.root, root);
  EXPECT_EQ(work.best_peak_bytes, -1);
  testing::TraceRecorder stopped;
  PlannerTrace recorder(stopped, {.level = TraceLevel::kSearch, .rule = "work_limit"});
  recorder.Start();
  RowEstimates observed(&recorder);
  const auto limited = SearchInnerJoins(root, observed, kBuildSideRatio, limits);
  recorder.Finish(true);
  EXPECT_EQ(limited.work, work.work);
  EXPECT_EQ(limited.search, work.search);
  EXPECT_EQ(limited.root, root);
  const auto* limit = stopped.Find("work_limit", "orientation");
  ASSERT_NE(limit, nullptr);
  EXPECT_EQ(testing::Fact(*limit, "max_work"), testing::Fact(*limit, "work"));
  EXPECT_GT(testing::Fact(*limit, "left_candidate").value_or(0), 0);
  EXPECT_GT(testing::Fact(*limit, "right_candidate").value_or(0), 0);
  limits.max_work = chosen.work;
  limits.max_entries = chosen.entries - 1;
  const auto space = search(root);
  EXPECT_EQ(space.search, DPhypStatus::kMemoLimit);
  EXPECT_EQ(space.root, root);
  EXPECT_EQ(space.best_peak_bytes, -1);
}

// C joins D on k, A on x and B on y. The three equalities are independent.
LogicalNodePtr ScanC(int64_t rows, int64_t k_max, int64_t xy_max) {
  auto table = std::make_shared<testing::FakeTable>(
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("x", arrow::int64()),
                     arrow::field("y", arrow::int64())}),
      rows);
  for (int field = 0; field < 3; ++field) {
    table->WithStats(0, field, {.min = 1, .max = field == 0 ? k_max : xy_max, .rows = rows});
  }
  return std::make_shared<const LogicalNode>(
      ScanNode{.table = table, .fields = {0, 1, 2}, .ids = {kC, kCx, kCy}});
}

TEST(InnerJoinSearchTest, RoomierBudgetStillMinimizesExecutableWork) {
  // Independent keys give AB a divisor of 10 and AC, BC and CD a divisor of 100 each.
  const auto ab = Join(Scan(kA, 100, 10, kAx), Scan(kB, 100, 10, kBx), kA, kB);
  const auto cd = Join(ScanC(200, 100, 100), Scan(kD, 50), kC, kD);
  auto root = Top(Join(ab, cd, kAx, kCx));
  root.keys.push_back({.left = {.id = kBx, .name = "x"}, .right = {.id = kCy, .name = "y"}});
  const auto input = ResolveSubtreePositions(std::make_shared<const LogicalNode>(std::move(root)));

  // The subset model prices (A(BC))D at 450 by building 20 ABC rows. The executable
  // estimate is 200, so it builds 50 D rows and costs 480. Joining CD first costs 460.
  RowEstimates estimates;
  constexpr int64_t kMiB = int64_t{1024} * 1024;
  for (const int64_t limit : {kMiB, 64 * kMiB}) {
    SCOPED_TRACE(limit);
    const auto result =
        SearchInnerJoins(input, estimates, kBuildSideRatio, {.memory_limit = limit});
    ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
    EXPECT_LE(result.input_peak_bytes, limit);
    EXPECT_LE(result.best_peak_bytes, limit);
    EXPECT_EQ(result.best_cost, 460);
  }
}

TEST(InnerJoinSearchTest, UnlimitedSearchKeepsTheInputOnAMemoTie) {
  const auto cb = Join(ScanC(3, 1, 2), Scan(kB, 2, 2, kBx), kCy, kBx);
  auto cba = Top(Join(cb, Scan(kA, 2, 2, kAx), kB, kA));
  cba.keys.push_back({.left = {.id = kCx, .name = "x"}, .right = {.id = kAx, .name = "x"}});
  auto root = Top(Join(std::make_shared<const LogicalNode>(std::move(cba)), Scan(kD, 2), kC, kD));
  root.residual = {Less(Ref(kD), Ref(kCx))};
  const auto input = ResolveSubtreePositions(std::make_shared<const LogicalNode>(std::move(root)));

  // The comparison activates payload costs. ((CB)A)D costs 192 + 112 + 264. The
  // work-only memo prices ((AB)C)D at 128 + 144 + 296 by building one wide ABC row.
  RowEstimates estimates;
  const auto unlimited = SearchInnerJoins(input, estimates);
  ASSERT_EQ(unlimited.search, DPhypStatus::kComplete);
  EXPECT_EQ(unlimited.input_cost, 568);
  EXPECT_EQ(unlimited.best_cost, unlimited.input_cost);
  EXPECT_EQ(unlimited.best_peak_bytes, -1);
  EXPECT_EQ(unlimited.root, input);

  // Finite search sees three ABC rows and builds two narrow D rows instead, saving 32.
  const auto finite = SearchInnerJoins(input, estimates, kBuildSideRatio, {.memory_limit = 4096});
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, finite));
  EXPECT_EQ(finite.input_cost, 568);
  EXPECT_EQ(finite.best_cost, 536);
}

TEST(InnerJoinSearchTest, UnknownAndOverflowingBuildsCannotAppearSmall) {
  constexpr auto kMax = std::numeric_limits<int64_t>::max();
  RowEstimates estimates;
  for (const auto count : {std::optional<int64_t>{}, std::optional<int64_t>{kMax}}) {
    const auto root = ResolveSubtreePositions(Join(Scan(kA, 4), Scan(kB, count), kA, kB));
    auto join = Top(root);
    join.build = BuildSide::kRight;
    const auto input = std::make_shared<const LogicalNode>(std::move(join));
    const auto result = SearchInnerJoins(input, estimates, kBuildSideRatio,
                                         {.memory_limit = 1024, .batch_size = 1});
    ASSERT_EQ(result.search, DPhypStatus::kComplete);
    EXPECT_EQ(result.input_peak_bytes, kMax);
    EXPECT_EQ(result.best_peak_bytes, 184);
    EXPECT_NE(result.root, input);
  }
}

TEST(InnerJoinSearchTest, SizesProbeWindowsAndMatchBitsWithoutOverflow) {
  constexpr auto kMax = std::numeric_limits<int64_t>::max();
  EXPECT_EQ(JoinBuildBytes(65, 8, JoinKind::kFull, BuildSide::kRight, true), (65 * 40) + 16);
  EXPECT_EQ(JoinBuildBytes(65, 8, JoinKind::kInner, BuildSide::kRight, false), 65 * 16);
  EXPECT_EQ(JoinProbeBytes(1, 200, 8, JoinKind::kInner, BuildSide::kRight, true, 10),
            8 + (10 * 16));
  EXPECT_EQ(JoinProbeBytes(0, 100, 8, JoinKind::kFull, BuildSide::kRight, true, 10), 10 * 16);
  EXPECT_EQ(JoinProbeBytes(1, 200, 128, JoinKind::kSemi, BuildSide::kLeft, true, 100), 100 * 136);
  EXPECT_EQ(JoinProbeBytes(kMax, kMax, 8, JoinKind::kInner, BuildSide::kRight, true, kMax), kMax);
  EXPECT_EQ(
      CombineJoinMemory({.peak = 470, .retained = 210}, {.peak = 200, .retained = 180}, 300, 10)
          .peak,
      510);
  EXPECT_EQ(CombineJoinMemory({}, {.peak = kMax, .retained = 1}, kMax, 1).retained, kMax);
}

TEST(InnerJoinSearchTest, TraceSeparatesBuildStorageProbeWindowsAndPeakStages) {
  testing::TraceRecorder sink;
  PlannerTrace trace(sink);
  trace.Start();
  const JoinCostTrace context{.trace = &trace, .left = 3, .right = 4};
  EXPECT_EQ(JoinBuildBytes(65, 8, JoinKind::kFull, BuildSide::kRight, true, context), 2616);
  EXPECT_EQ(JoinBuildBytes(65, 8, JoinKind::kInner, BuildSide::kRight, false, context), 1040);
  EXPECT_EQ(JoinBuildBytes(std::nullopt, 8, JoinKind::kInner, BuildSide::kRight, true, context),
            std::numeric_limits<int64_t>::max());
  EXPECT_EQ(JoinProbeBytes(1, 200, 8, JoinKind::kInner, BuildSide::kRight, true, 10, context), 168);
  EXPECT_EQ(JoinProbeBytes(1, 200, 8, JoinKind::kSemi, BuildSide::kLeft, true, 10, context), 160);
  EXPECT_EQ(JoinProbeBytes(1, 200, 8, JoinKind::kSemi, BuildSide::kRight, true, 10, context), 8);
  const JoinMemory larger{.peak = 470, .retained = 210};
  const JoinMemory smaller{.peak = 200, .retained = 180};
  EXPECT_EQ(CombineJoinMemory(larger, smaller, 100, 10, context).peak, 470);
  EXPECT_EQ(CombineJoinMemory(larger, smaller, 300, 10, context).peak, 510);
  EXPECT_EQ(CombineJoinMemory(smaller, larger, 300, 10, context).peak, 770);
  EXPECT_EQ(CombineJoinMemory(larger, smaller, 300, 40, context).peak, 520);
  trace.Finish(true);
  const auto* keyed = sink.Find("build_memory", "keyed");
  ASSERT_NE(keyed, nullptr);
  EXPECT_EQ(testing::Fact(*keyed, "reference_bytes"), 520);
  EXPECT_EQ(testing::Fact(*keyed, "payload_bytes"), 520);
  EXPECT_EQ(testing::Fact(*keyed, "hash_bytes"), 1560);
  EXPECT_EQ(testing::Fact(*keyed, "match_bytes"), 16);
  EXPECT_EQ(testing::Fact(*keyed, "build_bytes"), 2616);
  EXPECT_NE(sink.Find("build_memory", "unknown_rows"), nullptr);
  EXPECT_NE(sink.Find("build_memory", "unkeyed"), nullptr);
  for (const auto* reason : {"matches_only", "concurrent", "separate_phases"}) {
    EXPECT_NE(sink.Find("probe_memory", reason), nullptr) << reason;
  }
  for (const auto* reason : {"build_child", "build_overlap", "probe_setup", "steady_probe"}) {
    const auto* event = sink.Find("peak_memory", reason);
    ASSERT_NE(event, nullptr) << reason;
    EXPECT_EQ(testing::Fact(*event, "left"), 3);
    EXPECT_EQ(testing::Fact(*event, "right"), 4);
  }
}

TEST(InnerJoinSearchTest, TraceExplainsWhichFrontierDimensionsMatter) {
  testing::TraceRecorder sink;
  PlannerTrace trace(sink, {.level = TraceLevel::kSearch});
  trace.Start();
  const JoinCostTrace context{.trace = &trace, .candidate = 4, .other = 5};
  const JoinMemory a{.peak = 100, .retained = 80};
  const JoinMemory b{.peak = 120, .retained = 60};
  EXPECT_TRUE(DominatesJoinOrder(2, a, 3, b, std::nullopt, context));
  EXPECT_TRUE(DominatesJoinOrder(2, a, 3, b, 119, context));
  EXPECT_FALSE(DominatesJoinOrder(2, a, 3, b, 120, context));
  EXPECT_FALSE(DominatesJoinOrder(2, b, 3, a, 120, context));
  EXPECT_FALSE(DominatesJoinOrder(3, a, 2, b, 120, context));
  EXPECT_TRUE(DominatesJoinOrder(2, a, 2, a, 120, context));
  EXPECT_FALSE(BetterJoinOrder(1, 120, 2, 100, 119, context));
  EXPECT_TRUE(BetterJoinOrder(1, 120, 2, 100, 120, context));
  EXPECT_FALSE(BetterJoinOrder(2, 100, 1, 120, 99, context));
  EXPECT_FALSE(BetterJoinOrder(2, 100, 2, 120, 120, context));
  trace.Finish(true);
  for (const auto* reason : {"higher_work", "work_only", "other_over_limit", "no_worse",
                             "higher_peak", "higher_retained"}) {
    const auto* event = sink.Find("memory_dominance", reason);
    ASSERT_NE(event, nullptr) << reason;
    EXPECT_EQ(testing::Fact(*event, "candidate"), 4);
    EXPECT_EQ(testing::Fact(*event, "other"), 5);
  }
  EXPECT_NE(sink.Find("preference", "only_incumbent_fits"), nullptr);
  EXPECT_NE(sink.Find("preference", "lower_work"), nullptr);
  EXPECT_NE(sink.Find("preference", "higher_work"), nullptr);
  EXPECT_NE(sink.Find("preference", "equal_cost"), nullptr);
}

TEST(InnerJoinSearchTest, TiedCostsKeepTheOriginalTree) {
  const auto ab = Join(Scan(kA, 5), Scan(kB, 5), kA, kB);
  const auto input = ResolveSubtreePositions(Join(ab, Scan(kC, 5), kB, kC));
  RowEstimates estimates;
  const auto result = SearchInnerJoins(input, estimates);
  EXPECT_EQ(result.search, DPhypStatus::kComplete);
  EXPECT_EQ(result.best_cost, result.input_cost);
  EXPECT_EQ(result.root, input);
  // An unlimited tie stops at the work memo as it did in J13. A finite
  // budget needs the alternative's peak even when the work estimate ties.
  EXPECT_GE(result.input_peak_bytes, 0);
  EXPECT_EQ(result.best_peak_bytes, -1);
  const auto finite = SearchInnerJoins(input, estimates, kBuildSideRatio,
                                       {.memory_limit = result.input_peak_bytes});
  EXPECT_EQ(finite.root, input);
  EXPECT_EQ(finite.best_cost, finite.input_cost);
  EXPECT_GE(finite.best_peak_bytes, 0);
  testing::TraceRecorder sink;
  PlannerTrace trace(sink);
  trace.Start();
  RowEstimates observed(&trace);
  EXPECT_EQ(SearchInnerJoins(input, observed).root, input);
  trace.Finish(true);
  EXPECT_NE(sink.Find("memory_bound", "unlimited"), nullptr);
  EXPECT_NE(sink.Find("reprice", "no_work_saving"), nullptr);
  EXPECT_EQ(sink.Find("inner_step", "reconstructed"), nullptr);
}

TEST(InnerJoinSearchTest, TraceLinksMemoryBoundToTheFixedBuildShortcut) {
  for (const auto count :
       {std::optional<int64_t>{}, std::optional<int64_t>{8}, std::optional<int64_t>{10}}) {
    const auto ab = Join(Scan(kA, 10, 10), Scan(kB, 10, 10), kA, kB);
    const auto input = ResolveSubtreePositions(Join(ab, Scan(kC, count, 10), kB, kC));
    testing::TraceRecorder sink;
    PlannerTrace trace(sink);
    trace.Start();
    RowEstimates estimates(&trace);
    const auto result = SearchInnerJoins(input, estimates, kBuildSideRatio,
                                         {.memory_limit = 100'000, .batch_size = 8});
    trace.Finish(true);
    ASSERT_EQ(result.search, DPhypStatus::kComplete);
    if (!count) {
      EXPECT_NE(sink.Find("memory_bound", "unknown_rows"), nullptr);
      EXPECT_EQ(sink.Find("fixed_build"), nullptr);
    } else {
      EXPECT_NE(sink.Find("memory_bound", "all_fit"), nullptr);
      EXPECT_NE(sink.Find("fixed_build", count == 10 ? "constant_rows" : "different_rows"),
                nullptr);
    }
  }
}

TEST(InnerJoinSearchTest, OneSidedResidualCannotConnectC) {
  const auto ab = Join(Scan(kA, 4), Scan(kB, 1000), kA, kB);
  const auto input = WithComparison(ab, Less(Ref(kA), Ref(kB)));
  RowEstimates estimates;
  const auto result = SearchInnerJoins(input, estimates);
  EXPECT_EQ(result.search, DPhypStatus::kNoPlan);
  EXPECT_EQ(result.root, input);
  JoinSearchStats stats;
  EXPECT_EQ(SearchJoinRegions(input, estimates, {.join_search_stats = &stats}, {}), input);
  EXPECT_EQ(stats.no_plan, 1U);
  EXPECT_EQ(stats.completed, 0U);
  EXPECT_EQ(stats.changed, 0U);
}

TEST(InnerJoinSearchTest, ExhaustingEitherBudgetPreservesTheEntireInput) {
  const auto input = Chain(false, false);
  RowEstimates estimates;
  const auto work = SearchInnerJoins(input, estimates, kBuildSideRatio, {.max_work = 0});
  EXPECT_EQ(work.search, DPhypStatus::kWorkLimit);
  EXPECT_EQ(work.root, input);
  const auto memo = SearchInnerJoins(input, estimates, kBuildSideRatio, {.max_entries = 2});
  EXPECT_EQ(memo.search, DPhypStatus::kMemoLimit);
  EXPECT_EQ(memo.root, input);
  EXPECT_EQ(PositionMismatch({.root = input, .output = {{.id = kA}, {.id = kB}, {.id = kC}}}),
            std::nullopt);
}

TEST(InnerJoinSearchTest, RestoresRepeatedAliasesAndRebindsResidualsAcrossQueryBlocks) {
  const auto bound = testing::BindSql(
      "SELECT q.y AS z, q.x AS again, q.y AS z, c.s "
      "FROM (SELECT p.k AS x, p.k AS y, p.v FROM "
      "      (SELECT a.i16 AS k, a.s AS v FROM t a JOIN t b ON a.i16 = b.i16) p) q "
      "JOIN ok c ON q.x = c.i16 AND q.v IS DISTINCT FROM c.s",
      testing::MakeCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  RowEstimates estimates;
  const auto result = SearchInnerJoins(bound->root, estimates);
  ASSERT_NE(result.root, bound->root) << Explain(*bound);
  EXPECT_EQ(result.inferred_keys, 1U);
  const LogicalPlan rebuilt{.root = result.root, .output = bound->output};
  EXPECT_EQ(OutputIds(*rebuilt.root), OutputIds(*bound->root));
  EXPECT_EQ(PositionMismatch(rebuilt), std::nullopt);
  EXPECT_TRUE(FreeVariables(*rebuilt.root).empty());
  const auto& project = std::get<ProjectNode>(*result.root);
  ASSERT_EQ(project.columns.size(), 4U);
  EXPECT_NE(project.ids[0], project.ids[2]);
  EXPECT_EQ(project.columns[0].id, project.columns[1].id);
  EXPECT_EQ(project.columns[0].id, project.columns[2].id);
  EXPECT_EQ(project.columns[0].type, LogicalType::kSmallInt);
  EXPECT_EQ(project.columns[3].type, LogicalType::kVarchar);
  const auto& top = Top(result.root);
  const auto explain = Explain(rebuilt);
  EXPECT_NE(explain.find("a.i16"), std::string::npos) << explain;
  EXPECT_NE(explain.find("b.i16"), std::string::npos) << explain;
  const auto pair = ChildContaining(top, project.columns[3].id);
  ASSERT_TRUE(std::holds_alternative<JoinNode>(*pair));
  // Either t occurrence can be first with c. Only the one supplying q.x
  // also supplies q.v. Check readiness by id independently of that tie.
  const bool ready = std::ranges::contains(OutputIds(*pair), project.columns[0].id);
  const auto& owner = ready ? Top(pair) : top;
  ASSERT_EQ(owner.residual.size(), 1U);
  EXPECT_TRUE((ready ? top : Top(pair)).residual.empty());
  std::vector<ColumnId> ids;
  CollectColumnIds(*owner.residual.front(), ids);
  ASSERT_EQ(ids.size(), 2U);
  EXPECT_TRUE(std::ranges::contains(ids, project.columns[3].id));
  for (const ColumnId id : ids) {
    EXPECT_EQ(std::ranges::contains(owner.needed_above, id), id == project.columns[3].id);
  }
  const auto again = SearchInnerJoins(result.root, estimates);
  EXPECT_EQ(again.root, result.root);
  EXPECT_EQ(again.search, DPhypStatus::kComplete);
  EXPECT_EQ(Explain({.root = again.root, .output = bound->output}), Explain(rebuilt));
}

TEST(InnerJoinSearchTest, AccountsForConstantsSingleInputAndRepeatedResidualsInOrder) {
  auto ab = Top(Join(Scan(kA, 4), Scan(kB, 1000), kA, kB));
  const auto unknown = std::make_shared<const Expr>(Expr{
      .node = ConstantExpr{.value = {.type = LogicalType::kBoolean, .value = std::monostate{}}},
      .type = LogicalType::kBoolean});
  const auto one = Less(Ref(kA), Ref(kA));
  ab.residual = {unknown, one};
  ab.keys.push_back(ab.keys.front());
  auto abc = Top(Join(std::make_shared<const LogicalNode>(std::move(ab)), Scan(kC, 5), kB, kC));
  const auto repeated = std::make_shared<const Expr>(
      Expr{.node = BoolExpr{.op = BoolOp::kNot, .args = {Less(Ref(kA), Ref(kC))}},
           .type = LogicalType::kBoolean});
  abc.residual = {repeated, repeated, unknown};
  const auto input = ResolveSubtreePositions(std::make_shared<const LogicalNode>(std::move(abc)));
  testing::TraceRecorder sink;
  PlannerTrace trace(sink, {.level = TraceLevel::kSearch});
  trace.Start();
  RowEstimates estimates(&trace);
  const auto result = SearchInnerJoins(input, estimates);
  trace.Finish(true);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
  const auto& root = Top(result.root);
  for (const auto* reason : {"constant", "single_input", "requires_inputs"}) {
    EXPECT_NE(sink.Find("residual_anchor", reason), nullptr);
  }
  EXPECT_NE(sink.Find("reconstruct_key", "already_implied"), nullptr);
  EXPECT_NE(sink.Find("reconstruct_residual", "first_covering_split"), nullptr);
  EXPECT_EQ(root.keys.size(), 1U);
  ASSERT_EQ(root.residual.size(), 3U);
  EXPECT_TRUE(SameExpr(*root.residual[0], *unknown));
  EXPECT_TRUE(SameExpr(*root.residual[1], *one));
  EXPECT_TRUE(SameExpr(*root.residual[2], *unknown));
  const auto& ac = Top(ChildContaining(root, kA));
  ASSERT_EQ(ac.residual.size(), 2U);
  for (const auto& expr : ac.residual) {
    EXPECT_TRUE(SameExpr(*expr, *repeated));
  }
}

TEST(InnerJoinSearchTest, AllNullDomainsStillMatchOnInferredNullSafeKeys) {
  const auto nulls = [](ColumnId id, int64_t rows) {
    auto table = std::make_shared<testing::FakeTable>(
        arrow::schema({arrow::field("k", arrow::int64())}), rows);
    table->WithStats(0, 0, {.null_count = rows, .rows = rows});
    return std::make_shared<const LogicalNode>(
        ScanNode{.table = table, .fields = {0}, .ids = {id}});
  };
  const auto ab = Join(nulls(kA, 4), nulls(kB, 1000), kA, kB, true);
  const auto input = ResolveSubtreePositions(Join(ab, nulls(kC, 5), kB, kC, true));
  testing::TraceRecorder sink;
  PlannerTrace trace(sink, {.level = TraceLevel::kSearch});
  trace.Start();
  RowEstimates estimates(&trace);
  const auto result = SearchInnerJoins(input, estimates);
  trace.Finish(true);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
  const auto& root = Top(result.root);
  const auto* proof = sink.Find("key_domains", "nulls_can_match");
  ASSERT_NE(proof, nullptr);
  EXPECT_EQ(proof->outcome, TraceOutcome::kSkipped);
  EXPECT_EQ(testing::Fact(*proof, "left_non_null"), 0);
  EXPECT_EQ(testing::Fact(*proof, "right_non_null"), 0);
  EXPECT_NE(sink.Find("equivalent_key", "inferred_key"), nullptr);
  EXPECT_EQ(root.estimate, 20'000);
  const auto& ac = Top(ChildContaining(root, kA));
  EXPECT_EQ(ac.estimate, 20);
  ExpectOnlyKey(ac, kA, kC, true);
}

TEST(InnerJoinSearchTest, MapsExtractedInputsToSearchOrderEvenOnRefusal) {
  const auto limited =
      std::make_shared<const LogicalNode>(LimitNode{.input = Scan(kA, 4), .limit = 2});
  const auto ca = Join(Scan(kC, 10), limited, kC, kA);
  const auto tree = Join(ca, Scan(kB, 5), kC, kB);
  testing::TraceRecorder events;
  PlannerTrace trace(events, {.level = TraceLevel::kSearch});
  RowEstimates estimates(&trace);
  trace.Start();
  const auto result = SearchInnerJoins(tree, estimates);
  trace.Finish(true);
  EXPECT_EQ(result.root, tree);
  EXPECT_EQ(result.reason, JoinSearchReason::kLimitBarrier);
  const auto* order = events.Find("input_order", "source_order");
  const auto* refusal = events.Find("input_safety", "limit_barrier");
  ASSERT_NE(order, nullptr);
  ASSERT_NE(refusal, nullptr);
  EXPECT_EQ(order->node_id, refusal->node_id);
  EXPECT_EQ(testing::Fact(*order, "original_input"), 1);
  EXPECT_EQ(testing::Fact(*order, "input"), 0);
  EXPECT_EQ(testing::Fact(*refusal, "input"), 0);
  EXPECT_LT(order->event_id, refusal->event_id);
  EXPECT_EQ(events.Find("vertex"), nullptr);
}

TEST(InnerJoinSearchTest, DeclinesOpaqueInputsAndMismatchedKeyTypes) {
  RowEstimates estimates;
  const auto a = Scan(kA, 4);
  EXPECT_FALSE(SearchInnerJoins(a, estimates).search);
  auto limited = std::make_shared<const LogicalNode>(LimitNode{.input = a, .limit = 2});
  const auto opaque = Join(limited, Scan(kB, 5), kA, kB);
  const auto limited_result = SearchInnerJoins(opaque, estimates);
  EXPECT_FALSE(limited_result.search);
  EXPECT_EQ(limited_result.reason, JoinSearchReason::kLimitBarrier);
  auto invalid = Top(Join(a, Scan(kB, 5), kA, kB));
  // The key pair agrees internally, but neither side agrees with its scan.
  invalid.keys.front().left.type = LogicalType::kInteger;
  invalid.keys.front().right.type = LogicalType::kInteger;
  const auto input = std::make_shared<const LogicalNode>(std::move(invalid));
  const auto result = SearchInnerJoins(input, estimates);
  EXPECT_FALSE(result.search);
  EXPECT_EQ(result.reason, JoinSearchReason::kUnsupportedKey);
  EXPECT_EQ(result.root, input);
}

TEST(InnerJoinSearchTest, ComparisonNeedsTwoDisjointNonemptyOperandsToConnectInputs) {
  const auto ab = Join(Scan(kA, 4), Scan(kB, 1000), kA, kB);
  const auto literal =
      std::make_shared<const Expr>(Expr{.node = ConstantExpr{.value = {.value = Int128{0}}}});
  const auto overlap = std::make_shared<const Expr>(
      Expr{.node = ArithExpr{.op = ArithOp::kAdd, .left = Ref(kA), .right = Ref(kC)}});
  const auto small = Join(Scan(kA, 4, 4), Scan(kB, 1000), kA, kB);
  const auto same_side = std::make_shared<const LogicalNode>(
      JoinNode{.left = small, .right = Scan(kC, 5, 5), .residual = {Less(overlap, Ref(kC))}});
  for (const auto& input : {WithComparison(ab, Less(literal, Ref(kC))),
                            WithComparison(ab, Less(Ref(kC), literal)), same_side}) {
    RowEstimates estimates;
    const auto result = SearchInnerJoins(input, estimates);
    EXPECT_EQ(result.search, DPhypStatus::kNoPlan);
    EXPECT_EQ(result.root, input);
  }
}

TEST(InnerJoinSearchTest, SaturationCannotWinOnOverflow) {
  const int64_t large = std::numeric_limits<int64_t>::max();
  const auto ab = Join(Scan(kA, large), Scan(kB, large), kA, kB);
  const auto input = ResolveSubtreePositions(Join(ab, Scan(kC, 5), kB, kC));
  RowEstimates estimates;
  const auto result = SearchInnerJoins(input, estimates);
  EXPECT_EQ(result.search, DPhypStatus::kComplete);
  EXPECT_EQ(result.input_cost, large);
  EXPECT_EQ(result.best_cost, large);
  EXPECT_EQ(result.root, input);
}

TEST(InnerJoinSearchTest, UnknownRowsStayOnTheProbeSide) {
  const auto ab = Join(Scan(kA, 1000, 1000), Scan(kB, std::nullopt), kA, kB);
  const auto input = ResolveSubtreePositions(Join(ab, Scan(kC, 1), kA, kC));
  RowEstimates estimates;
  const auto result = SearchInnerJoins(input, estimates);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, result));
  const auto& root = Top(result.root);
  EXPECT_EQ(OutputIds(*root.left), std::vector{kB});
  EXPECT_EQ(root.build, BuildSide::kRight);
  EXPECT_EQ(Top(root.right).estimate, 1);
  EXPECT_FALSE(root.estimate);
}

TEST(InnerJoinSearchTest, CountsAMixedCycleOnlyOnceWithoutChangingItsNullChecks) {
  const auto ab = Join(Scan(kA, 100, 100), Scan(kB, 100, 100), kA, kB);
  auto abc = Top(Join(ab, Scan(kC, 100, 100), kB, kC, true));
  abc.keys.push_back({.left = {.id = kA}, .right = {.id = kC}, .null_equal = true});
  const auto input = ResolveSubtreePositions(std::make_shared<const LogicalNode>(std::move(abc)));
  RowEstimates estimates;
  const auto result = SearchInnerJoins(input, estimates);
  EXPECT_EQ(result.input_cost, 400);
  EXPECT_EQ(result.best_cost, 400);
  EXPECT_EQ(result.root, input);
}

TEST(InnerJoinSearchTest, RepeatedSearchUsesTheSameDomainDivisorsAndRoundingOrder) {
  const auto ab = Join(Scan(kA, 18, 9), Scan(kB, 3, 2), kA, kB);
  const auto abc = Join(ab, Scan(kC, 2, 1), kB, kC);
  const auto input = ResolveSubtreePositions(Join(abc, Scan(kD, 2, 2), kC, kD));
  RowEstimates estimates;
  const auto first = SearchInnerJoins(input, estimates);
  ASSERT_NO_FATAL_FAILURE(ExpectWinner(input, first));
  const auto second = SearchInnerJoins(first.root, estimates);
  EXPECT_EQ(second.input_cost, first.best_cost);
  EXPECT_EQ(second.root, first.root);
}

}  // namespace
}  // namespace antb1::plan
