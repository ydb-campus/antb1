#include "../inner_join_inputs.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <variant>

#include <arrow/api.h>
#include <gtest/gtest.h>

#include "antb1/common/int128.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/planner_trace.h"
#include "antb1/plan/types.h"

#include "../join_region.h"
#include "../join_statistics.h"
#include "plan_test_util.h"
#include "trace_test_util.h"

namespace antb1::plan {
namespace {

constexpr ColumnId kKey{1};
constexpr ColumnId kPayload{2};
constexpr ColumnId kComputed{3};
constexpr ColumnId kLookup{4};

LogicalNodePtr Node(LogicalNode node) {
  return std::make_shared<const LogicalNode>(std::move(node));
}

LogicalNodePtr Scan(const std::shared_ptr<testing::FakeTable>& table) {
  return Node(
      ScanNode{.table = table, .table_name = "data", .fields = {2, 0}, .ids = {kKey, kPayload}});
}

std::optional<InnerInputs> Describe(LogicalNodePtr left, ColumnId key, RowEstimates& estimates,
                                    JoinSearchReason* reason = nullptr,
                                    PlannerTrace* trace = nullptr) {
  const auto right = Node(ScanNode{
      .table = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), std::nullopt),
      .table_name = "lookup",
      .fields = {2},
      .ids = {kLookup}});
  const auto root = Node(JoinNode{.left = std::move(left),
                                  .right = right,
                                  .keys = {{.left = {.id = key}, .right = {.id = kLookup}}}});
  const auto region = ExtractJoinRegion(root);
  if (!region) {
    ADD_FAILURE() << "Expected an extractable inner join";
    return std::nullopt;
  }
  return DescribeInnerInputs(*region, estimates, reason, ScanFilterMode::kStrongest, trace);
}

LogicalNodePtr AtMost(LogicalNodePtr input, int64_t value) {
  const Predicate predicate{.column = BoundColumn{.id = kKey},
                            .op = CompareOp::kLe,
                            .constant = {.value = Int128{value}}};
  return Node(FilterNode{.input = std::move(input), .predicates = {predicate}});
}

TEST(InnerJoinInputsTest, ReusesKeyStatisticsThroughACopyAndStackedScanFilters) {
  for (const int64_t nulls : {0, 80}) {
    SCOPED_TRACE(nulls);
    auto table = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 100);
    table->WithStats(0, 2, {.min = 1, .max = 100, .null_count = nulls, .rows = 100});
    const auto copy = std::make_shared<const Expr>(Expr{.node = ColumnExpr{.id = kKey}});
    const auto left = Node(ComputeNode{
        .input = AtMost(AtMost(Scan(table), 20), 50), .exprs = {copy}, .ids = {kComputed}});
    RowEstimates estimates;
    const auto inputs = Describe(left, kComputed, estimates);
    if (!inputs) {
      FAIL() << "A key copy and range filters are safe";
    }
    ASSERT_EQ(inputs->relations.size(), 2U);
    EXPECT_EQ(inputs->relations.front().rows, 20);
    EXPECT_EQ(inputs->relations.back().rows, std::nullopt);
    EXPECT_EQ(inputs->columns.at(kKey).column.name, "i64");
    EXPECT_EQ(inputs->columns.at(kPayload).column.type, LogicalType::kSmallInt);
    EXPECT_EQ(inputs->columns.at(kPayload).domain, std::nullopt);
    for (const auto id : {kKey, kComputed}) {
      const auto& column = inputs->columns.at(id);
      EXPECT_EQ(column.domain, 100 - nulls);
      // With 80 NULLs the non-NULL count happens to equal the filtered estimate.
      // Only a match against the original table's row count proves non-nullability.
      EXPECT_EQ(column.non_null, nulls == 0);
    }
    EXPECT_TRUE(Describe(left, kComputed, estimates));
    EXPECT_EQ(table->stats_reads(), 1);
  }
}

TEST(InnerJoinInputsTest, WidensAKeyWithADistinctCountHintAndIgnoresUnusedUnsupportedFields) {
  const auto bound = testing::BindSql("SELECT t.i16, u.i32 FROM t JOIN u ON t.i16 = u.i32",
                                      testing::MakeCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto region = ExtractJoinRegion(bound->root);
  if (!region) {
    FAIL() << "Expected a projected join";
  }
  RowEstimates estimates;
  const auto inputs = DescribeInnerInputs(*region, estimates);
  if (!inputs) {
    FAIL() << "The unsupported list fields are unused";
  }
  const auto& t = region->SourceOf(bound->output.at(0).id);
  const auto& u = region->SourceOf(bound->output.at(1).id);
  EXPECT_EQ(inputs->relations.at(t.producer).rows, 100);
  EXPECT_EQ(inputs->relations.at(u.producer).rows, std::nullopt);
  const auto& compute = std::get<ComputeNode>(*region->inputs.at(t.producer));
  const auto& widened = inputs->columns.at(compute.ids.at(0));
  EXPECT_EQ(widened.column.type, LogicalType::kInteger);
  EXPECT_EQ(widened.domain, 100);
  EXPECT_FALSE(widened.non_null);
  EXPECT_EQ(inputs->columns.at(u.source).domain, std::nullopt);

  // Without the SELECT list, the region must also expose the unsupported list fields.
  const auto unprojected = ExtractJoinRegion(region->joins.at(0).original);
  if (!unprojected) {
    FAIL() << "Expected the join below the projection";
  }
  JoinSearchReason reason{};
  EXPECT_FALSE(DescribeInnerInputs(*unprojected, estimates, &reason));
  EXPECT_EQ(reason, JoinSearchReason::kUnsupportedColumn);
}

TEST(InnerJoinInputsTest, RequiresSafeArithmeticAndLeavesTheResultDomainUnknown) {
  const auto key = std::make_shared<const Expr>(Expr{.node = ColumnExpr{.id = kKey}});
  const auto sum = std::make_shared<const Expr>(
      Expr{.node = ArithExpr{.op = ArithOp::kAdd, .left = key, .right = key}});
  const auto compute = [&sum](const std::shared_ptr<testing::FakeTable>& table) {
    return Node(ComputeNode{.input = Scan(table), .exprs = {sum}, .ids = {kComputed}});
  };
  RowEstimates estimates;
  auto unbounded = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 100);
  unbounded->WithDistinctCount(0, 2, 100);
  JoinSearchReason reason{};
  EXPECT_FALSE(Describe(compute(unbounded), kComputed, estimates, &reason));
  EXPECT_EQ(reason, JoinSearchReason::kUnsafeCompute);

  auto bounded = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 100);
  bounded->WithStats(0, 2, {.min = 1, .max = 100, .rows = 100});
  const auto inputs = Describe(compute(bounded), kComputed, estimates, &reason);
  EXPECT_EQ(reason, JoinSearchReason::kNone);
  if (!inputs) {
    FAIL() << "The known range rules out overflow";
  }
  EXPECT_EQ(inputs->columns.at(kComputed).domain, std::nullopt);
  EXPECT_FALSE(inputs->columns.at(kComputed).non_null);
}

TEST(InnerJoinInputsTest, ChecksBothEndsOfAnIntegerDomainAtTheDecimalPrecisionCap) {
  const auto scan = Scan(std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 100));
  const auto column = std::make_shared<const Expr>(
      Expr{.node = ColumnExpr{.id = kPayload}, .type = LogicalType::kSmallInt});
  const auto check = [&](int64_t factor, JoinSearchReason expected) {
    SCOPED_TRACE(factor);
    const auto type = LogicalType::Decimal(14, 1);
    const auto literal = std::make_shared<const Expr>(
        Expr{.node = ConstantExpr{.value = {.type = type, .value = Int128{factor}}}, .type = type});
    const auto product = std::make_shared<const Expr>(
        Expr{.node = ArithExpr{.op = ArithOp::kMultiply, .left = column, .right = literal},
             .type = LogicalType::Decimal(18, 1)});
    const auto compute = Node(ComputeNode{.input = scan, .exprs = {product}, .ids = {kComputed}});
    RowEstimates estimates;
    JoinSearchReason reason{};
    EXPECT_EQ(Describe(compute, kKey, estimates, &reason).has_value(),
              expected == JoinSearchReason::kNone);
    EXPECT_EQ(reason, expected);
  };
  // Only -32768 reaches a magnitude of 10^18 at the boundary.
  constexpr int64_t kBoundary = 30'517'578'125'000;
  check(kBoundary - 1, JoinSearchReason::kNone);
  check(kBoundary, JoinSearchReason::kUnsafeCompute);
  check(-kBoundary, JoinSearchReason::kUnsafeCompute);
}

TEST(InnerJoinInputsTest, DeclinesOpaqueInputsAndFiltersThatCannotBeSkipped) {
  const auto scan = Scan(std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 100));
  const Predicate mixed{.kind = Predicate::Kind::kCompareColumns,
                        .column = BoundColumn{.id = kKey},
                        .other = BoundColumn{.id = kPayload, .type = LogicalType::kSmallInt},
                        .op = CompareOp::kLt};
  RowEstimates estimates;
  JoinSearchReason reason{};
  EXPECT_FALSE(
      Describe(Node(FilterNode{.input = scan, .predicates = {mixed}}), kKey, estimates, &reason));
  EXPECT_EQ(reason, JoinSearchReason::kUnsafeFilter);
  EXPECT_FALSE(Describe(Node(LimitNode{.input = scan, .limit = 2}), kKey, estimates, &reason));
  EXPECT_EQ(reason, JoinSearchReason::kLimitBarrier);
}

TEST(InnerJoinInputsTest, RejectsMissingOrInvalidPhysicalFieldsEvenUnderACompute) {
  const auto table = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 100);
  RowEstimates estimates;
  for (const int field : {-1, 11}) {
    const auto bad = Node(ScanNode{.table = table, .fields = {field}, .ids = {kKey}});
    JoinSearchReason reason{};
    EXPECT_FALSE(Describe(bad, kKey, estimates, &reason));
    EXPECT_EQ(reason, JoinSearchReason::kInvalidScan);
  }
  const auto copy = std::make_shared<const Expr>(Expr{.node = ColumnExpr{.id = kKey}});
  const auto compute = [&copy](LogicalNodePtr input) {
    return Node(ComputeNode{.input = std::move(input), .exprs = {copy}, .ids = {kComputed}});
  };
  EXPECT_FALSE(
      Describe(compute(Node(ScanNode{.fields = {0}, .ids = {kKey}})), kComputed, estimates));
  const auto list = Node(ScanNode{.table = table, .fields = {8}, .ids = {kKey}});
  EXPECT_FALSE(Describe(compute(list), kComputed, estimates));
}

TEST(InnerJoinInputsTest, AcceptsTotalFiltersWithZeroOrTwoColumnReads) {
  const auto table = std::make_shared<testing::FakeTable>(
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())}), 100);
  const auto scan = Node(ScanNode{.table = table, .fields = {0, 1}, .ids = {kKey, kPayload}});
  const Predicate range{.kind = Predicate::Kind::kCompareColumns,
                        .column = BoundColumn{.id = kKey},
                        .other = BoundColumn{.id = kPayload},
                        .op = CompareOp::kLt};
  const auto filter =
      Node(FilterNode{.input = scan, .predicates = {range, {.kind = Predicate::Kind::kFalse}}});
  RowEstimates estimates;
  const auto inputs = Describe(filter, kKey, estimates);
  if (!inputs) {
    FAIL() << "Both tests can be skipped";
  }
  EXPECT_EQ(inputs->relations.front().rows, 0);
}

TEST(InnerJoinInputsTest, TraceLocatesTheFailingExpressionBelowASafeFilter) {
  const auto scan = Scan(std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 100));
  const auto key = std::make_shared<const Expr>(Expr{.node = ColumnExpr{.id = kKey}});
  const auto sum = std::make_shared<const Expr>(
      Expr{.node = ArithExpr{.op = ArithOp::kAdd, .left = key, .right = key}});
  constexpr ColumnId kSum{5};
  const auto compute =
      Node(ComputeNode{.input = scan, .exprs = {key, sum}, .ids = {kComputed, kSum}});
  constexpr int64_t kPrivateLimit = 812'735;
  const auto filter = AtMost(compute, kPrivateLimit);
  RowEstimates estimates;
  JoinSearchReason reason{};
  EXPECT_FALSE(Describe(filter, kSum, estimates, &reason));
  EXPECT_EQ(reason, JoinSearchReason::kUnsafeCompute);
  testing::TraceRecorder events;
  PlannerTrace trace(events, {.rule = "input_safety"});
  trace.Start();
  trace.SetRegion(3);
  EXPECT_FALSE(Describe(filter, kSum, estimates, &reason, &trace));
  const auto node_id = trace.NodeId(compute);
  trace.Finish(true);
  EXPECT_EQ(reason, JoinSearchReason::kUnsafeCompute);
  EXPECT_NE(events.Find("input_safety", "total_filter"), nullptr);
  EXPECT_NE(events.Find("input_safety", "total_compute"), nullptr);
  const auto* failed = events.Find("input_safety", "unsafe_compute");
  ASSERT_NE(failed, nullptr);
  EXPECT_EQ(failed->phase, "dphyp");
  EXPECT_EQ(failed->outcome, TraceOutcome::kRejected);
  EXPECT_EQ(failed->region_id, 3U);
  EXPECT_EQ(failed->node_id, node_id);
  EXPECT_EQ(testing::Fact(*failed, "input"), 0);
  EXPECT_EQ(testing::Fact(*failed, "slot"), 1);
  EXPECT_EQ(testing::Fact(*failed, "column"), std::to_underlying(kSum));
  for (const auto& event : events.events) {
    for (const auto& fact : event.evidence) {
      EXPECT_NE(fact.value, kPrivateLimit);
    }
  }
}

TEST(InnerJoinInputsTest, TraceRequiresEveryGroupingKeyForSingleMatch) {
  constexpr ColumnId kFirst{5};
  constexpr ColumnId kSecond{6};
  const auto table = std::make_shared<testing::FakeTable>(
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())}), 100);
  const auto left = Node(ScanNode{.table = table, .fields = {0, 1}, .ids = {kKey, kPayload}});
  const auto right = Node(ScanNode{.table = table, .fields = {0, 1}, .ids = {kComputed, kLookup}});
  const auto group = Node(GroupAggregateNode{
      .input = right, .keys = {{.id = kComputed}, {.id = kLookup}}, .key_ids = {kFirst, kSecond}});
  for (const bool complete : {false, true}) {
    SCOPED_TRACE(complete);
    const auto root = Node(JoinNode{
        .kind = JoinKind::kSingle,
        .left = left,
        .right = group,
        .keys = {{.left = {.id = kKey}, .right = {.id = kFirst}},
                 {.left = {.id = kPayload}, .right = {.id = complete ? kSecond : kFirst}}}});
    const auto region = ExtractJoinRegion(root, JoinRegionMode::kDirected);
    if (!region) {
      FAIL() << "Expected an extractable scalar join";
    }
    RowEstimates estimates;
    JoinSearchReason reason{};
    const auto ordinary = DescribeInnerInputs(*region, estimates, &reason);
    EXPECT_EQ(ordinary.has_value(), complete);
    const auto baseline = reason;
    testing::TraceRecorder events;
    PlannerTrace trace(events, {.rule = "scalar_proof"});
    trace.Start();
    const auto traced =
        DescribeInnerInputs(*region, estimates, &reason, ScanFilterMode::kStrongest, &trace);
    const auto node_id = trace.NodeId(group);
    trace.Finish(true);
    EXPECT_EQ(reason, baseline);
    EXPECT_EQ(traced.has_value(), complete);
    EXPECT_EQ(events.Find("input_safety"), nullptr);
    EXPECT_NE(events.Find("scalar_proof", "covered_group_key"), nullptr);
    const auto* verdict =
        events.Find("scalar_proof", complete ? "unique_by_group_keys" : "missing_group_key");
    ASSERT_NE(verdict, nullptr);
    EXPECT_EQ(verdict->outcome, complete ? TraceOutcome::kApplied : TraceOutcome::kRejected);
    EXPECT_EQ(verdict->node_id, node_id);
    EXPECT_EQ(testing::Fact(*verdict, "input"), 1);
    if (!complete) {
      EXPECT_EQ(testing::Fact(*verdict, "slot"), 1);
      EXPECT_EQ(testing::Fact(*verdict, "column"), std::to_underlying(kSecond));
    }
  }
}

TEST(InnerJoinInputsTest, TraceSeparatesOneRowCardinalityFromTotalEvaluation) {
  const auto table = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 100);
  const auto left = Scan(table);
  const auto right = Node(ScanNode{.table = table, .fields = {2}, .ids = {kLookup}});
  const auto limit = Node(LimitNode{.input = right, .limit = 1});
  const AggregateCall count{.kind = AggKind::kCountStar, .id = kComputed};
  const AggregateCall checked{
      .kind = AggKind::kSingleValue, .arg = BoundColumn{.id = kLookup}, .id = ColumnId{5}};
  const auto check = [&](const LogicalNodePtr& build, std::string_view detail,
                         JoinSearchReason expected) {
    SCOPED_TRACE(detail);
    const auto root = Node(JoinNode{.kind = JoinKind::kOneRow, .left = left, .right = build});
    const auto region = ExtractJoinRegion(root, JoinRegionMode::kDirected);
    if (!region) {
      FAIL() << "Expected an extractable broadcast join";
    }
    RowEstimates estimates;
    JoinSearchReason reason{};
    testing::TraceRecorder events;
    PlannerTrace trace(events);
    trace.Start();
    const auto inputs =
        DescribeInnerInputs(*region, estimates, &reason, ScanFilterMode::kStrongest, &trace);
    const auto limit_id = trace.NodeId(limit);
    trace.Finish(true);
    EXPECT_EQ(reason, expected);
    EXPECT_EQ(inputs.has_value(), expected == JoinSearchReason::kNone);
    const auto* verdict = events.Find("scalar_proof", detail);
    ASSERT_NE(verdict, nullptr);
    EXPECT_EQ(testing::Fact(*verdict, "input"), 1);
    if (expected == JoinSearchReason::kUnsafeScalarAggregate) {
      EXPECT_EQ(testing::Fact(*verdict, "slot"), 1);
      EXPECT_EQ(testing::Fact(*verdict, "aggregate"), std::to_underlying(checked.kind));
    } else if (expected == JoinSearchReason::kLimitBarrier) {
      const auto* child = events.Find("input_safety", "limit_barrier");
      ASSERT_NE(child, nullptr);
      EXPECT_EQ(child->node_id, limit_id);
      EXPECT_EQ(testing::Fact(*child, "input"), 1);
    }
  };
  check(Node(RowCountNode{.table = table, .id = kComputed}), "exact_row_count",
        JoinSearchReason::kNone);
  check(Node(AggregateNode{.input = right, .aggregates = {count}}), "global_aggregate",
        JoinSearchReason::kNone);
  check(Node(AggregateNode{.input = right, .aggregates = {count, checked}}),
        "unsafe_scalar_aggregate", JoinSearchReason::kUnsafeScalarAggregate);
  check(Node(AggregateNode{.input = limit, .aggregates = {count}}), "limit_barrier",
        JoinSearchReason::kLimitBarrier);
}

}  // namespace
}  // namespace antb1::plan
