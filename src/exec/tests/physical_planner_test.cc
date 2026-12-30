#include "antb1/exec/physical_planner.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/api.h>
#include <arrow/util/thread_pool.h>
#include <gtest/gtest.h>

#include "antb1/common/narrow.h"
#include "antb1/exec/limit.h"
#include "antb1/exec/profile.h"
#include "antb1/exec/scalar_aggregate.h"
#include "antb1/exec/sort.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/planner_trace.h"
#include "antb1/plan/sql_status.h"

#include "../hash_join.h"
#include "../parallel_compute.h"
#include "../part_operators.h"
#include "exec_test_util.h"

namespace antb1::exec {
namespace {

using plan::ColumnId;
using plan::LogicalType;
using testing::BigInt;
using testing::Column;
using testing::Int64Column;
using testing::Int64s;
using testing::MemoryTable;

constexpr int64_t kTwoTo62 = 4611686018427387904;

// The number of columns `node` returns if it is planned, for the scans, sorts and joins that the
// malformed-join cases build: a semi, anti or null-aware anti join returns its probe input's
// columns, a mark join those and its mark, any other join both inputs' columns. A missing input
// counts as the 2-column scan that it stands in for.
std::size_t WidthOf(const plan::LogicalNodePtr& node) {
  if (node == nullptr) {
    return 2;
  }
  if (const auto* join = std::get_if<plan::JoinNode>(node.get())) {
    const std::size_t left = WidthOf(join->left);
    const bool probe_only = join->kind == plan::JoinKind::kSemi ||
                            join->kind == plan::JoinKind::kAnti ||
                            join->kind == plan::JoinKind::kNullAwareAnti;
    if (plan::Traits(join->kind).appends_mark) {
      return left + 1;
    }
    return probe_only ? left : left + WidthOf(join->right);
  }
  if (const auto* sort = std::get_if<plan::SortNode>(node.get())) {
    return WidthOf(sort->input);
  }
  if (const auto* scan = std::get_if<plan::ScanNode>(node.get())) {
    return scan->fields.size();
  }
  ADD_FAILURE() << "WidthOf: a node the malformed-join cases do not build";
  return 0;
}

class PhysicalPlannerTest : public testing::ExecTest {
 protected:
  // x = 0..9 in batches of 4, 4 and 2; y = 10 * x, NULL where x is a multiple of 3. With `split`,
  // each batch is a part.
  static std::shared_ptr<MemoryTable> Table(bool split = false) {
    const auto schema =
        arrow::schema({arrow::field("x", arrow::int64()), arrow::field("y", arrow::int64())});
    arrow::RecordBatchVector batches;
    int64_t next = 0;
    for (const int64_t rows : {4, 4, 2}) {
      std::vector<std::optional<int64_t>> x;
      std::vector<std::optional<int64_t>> y;
      for (int64_t i = 0; i < rows; ++i, ++next) {
        x.emplace_back(next);
        y.emplace_back(next % 3 == 0 ? std::nullopt : std::optional(next * 10));
      }
      batches.push_back(arrow::RecordBatch::Make(schema, rows, {Int64s(x), Int64s(y)}));
    }
    return std::make_shared<MemoryTable>(schema, std::move(batches), split);
  }

  // A relation whose keys repeat, over three parts, so that one probe row matches several build
  // rows and one build row is matched by several probe rows: x in {1, 1, 2, 2, 2, 4}. Its y is
  // -x, where Table()'s is 10 * x, so that `this side's y > that side's x` is true one way round
  // and false the other: a join that read a residual's columns off the wrong side would agree
  // with one that read them off the right side if both relations held the same values.
  static std::shared_ptr<MemoryTable> Repeated() {
    const auto schema =
        arrow::schema({arrow::field("x", arrow::int64()), arrow::field("y", arrow::int64())});
    arrow::RecordBatchVector batches;
    for (const std::vector<int64_t>& part :
         {std::vector<int64_t>{1, 1}, std::vector<int64_t>{2, 2, 2}, std::vector<int64_t>{4}}) {
      std::vector<std::optional<int64_t>> x;
      std::vector<std::optional<int64_t>> y;
      x.reserve(part.size());
      y.reserve(part.size());
      for (const int64_t value : part) {
        x.emplace_back(value);
        y.emplace_back(-value);
      }
      batches.push_back(arrow::RecordBatch::Make(schema, static_cast<int64_t>(part.size()),
                                                 {Int64s(x), Int64s(y)}));
    }
    return std::make_shared<MemoryTable>(schema, std::move(batches), /*split=*/true);
  }

  static plan::LogicalNodePtr Node(plan::LogicalNode node) {
    return std::make_shared<const plan::LogicalNode>(std::move(node));
  }

  static plan::LogicalPlan PlanOf(plan::LogicalNodePtr root, std::size_t width = 1) {
    plan::LogicalPlan plan{.root = std::move(root), .output = {}};
    for (std::size_t i = 0; i < width; ++i) {
      plan.output.push_back({.name = "c" + std::to_string(i), .type = LogicalType::kBigInt});
    }
    return plan;
  }

  static std::shared_ptr<arrow::Table> Run(const plan::LogicalPlan& plan, int64_t batch_size = 3) {
    auto op = BuildPhysicalPlan(plan);
    EXPECT_TRUE(op.ok()) << op.status().ToString();
    if (!op.ok()) {
      return nullptr;
    }
    ExecContext ctx{.pool = arrow::default_memory_pool(), .batch_size = batch_size};
    auto table = Drain(**op, ctx);
    EXPECT_TRUE(table.ok()) << table.status().ToString();
    return table.ok() ? *table : nullptr;
  }
};

const OperatorDecision* PhysicalDecision(const ProfileNode& profile, std::string_view rule,
                                         std::string_view reason) {
  if (const auto* choices = profile.choices()) {
    for (const auto& event : choices->decisions) {
      if (event.phase == "physical" && event.rule == rule && event.reason == reason) {
        return &event;
      }
    }
  }
  return nullptr;
}

std::optional<int64_t> Evidence(const OperatorDecision& event, std::string_view key) {
  const auto found = std::ranges::find(event.evidence, key, &plan::TraceNumber::key);
  return found == event.evidence.end() ? std::nullopt : std::optional(found->value);
}

TEST_F(PhysicalPlannerTest, ReportsActualBuildRetentionAndInputSource) {
  const auto probe =
      Node(plan::ScanNode{.table = Table(true), .fields = {0}, .ids = {ColumnId{1}}});
  const auto build = Node(
      plan::ScanNode{.table = Table(true), .fields = {0, 1}, .ids = {ColumnId{2}, ColumnId{3}}});
  const plan::BoundColumn x{.index = 0, .id = ColumnId{1}};
  const plan::BoundColumn y{.index = 0, .id = ColumnId{2}};
  const auto sorted_build = Node(plan::SortNode{.input = build, .keys = {{.column = y}}});
  for (const bool sorted : {false, true}) {
    const auto& right = sorted ? sorted_build : build;
    const auto join = Node(plan::JoinNode{.left = probe,
                                          .right = right,
                                          .keys = {{.left = x, .right = y, .null_equal = true}},
                                          .needed_above = {x.id}});
    const auto query =
        PlanOf(Node(plan::ProjectNode{.input = join, .columns = {x}, .ids = {x.id}}));
    ProfileNode profile(true);
    const auto op = BuildPhysicalPlan(query, &profile);
    ASSERT_TRUE(op.ok()) << op.status();
    EXPECT_NE(PhysicalDecision(profile, "build_order", "hoisted"), nullptr);
    const auto& hash = *profile.Child(1);
    const auto* input =
        PhysicalDecision(hash, "build_input", sorted ? "drain_input" : "gather_parts");
    ASSERT_NE(input, nullptr);
    EXPECT_EQ(Evidence(*input, "retained"), 1);
    EXPECT_EQ(Evidence(*input, "fields"), 2);
    const auto* key = PhysicalDecision(hash, "build_payload", "key");
    ASSERT_NE(key, nullptr);
    EXPECT_EQ(Evidence(*key, "field"), 0);
    EXPECT_EQ(Evidence(*key, "null_equal"), 1);
    const auto* dropped = PhysicalDecision(hash, "build_payload", "dropped");
    ASSERT_NE(dropped, nullptr);
    EXPECT_EQ(Evidence(*dropped, "field"), 1);
    EXPECT_NE(PhysicalDecision(hash, "pipeline_boundary", sorted ? "blocking_operator" : "scan"),
              nullptr);
  }
}

TEST_F(PhysicalPlannerTest, AProbeMaskRequiresVerifiedProbeOnlyDemandAndUniqueKeys) {
  const plan::BoundColumn probe_key{.id = ColumnId{1}, .name = "x"};
  const plan::BoundColumn build_key{.id = ColumnId{2}, .name = "x"};
  const plan::BoundColumn joined_key{.index = 1, .id = build_key.id, .name = "x"};
  const plan::BoundColumn payload{.index = 2, .id = ColumnId{3}, .name = "y"};
  const auto probe = Node(plan::ScanNode{.table = Table(), .fields = {0}, .ids = {probe_key.id}});
  const auto scan = [&](const std::shared_ptr<MemoryTable>& table) {
    return Node(
        plan::ScanNode{.table = table, .fields = {0, 1}, .ids = {build_key.id, payload.id}});
  };
  // The first window matches two of four rows. The remaining windows match every row.
  const auto unique = Node(plan::FilterNode{
      .input = scan(Table()),
      .predicates = {testing::Compare(build_key, plan::CompareOp::kGe, BigInt(2))}});
  using Values = std::vector<std::optional<int64_t>>;
  const auto check = [&](const plan::LogicalNodePtr& build, std::vector<ColumnId> demand,
                         const plan::BoundColumn& output, const Values& expected, int64_t masked) {
    const auto join = Node(plan::JoinNode{.left = probe,
                                          .right = build,
                                          .keys = {{.left = probe_key, .right = build_key}},
                                          .needed_above = std::move(demand)});
    const auto query =
        PlanOf(Node(plan::ProjectNode{.input = join, .columns = {output}, .ids = {output.id}}));
    ProfileNode profile;
    auto op = BuildPhysicalPlan(query, &profile);
    ASSERT_TRUE(op.ok()) << op.status();
    ExecContext ctx{.batch_size = 4};
    const auto result = Drain(**op, ctx);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(Int64Column(**result), expected);
    const auto* hash = profile.Child(0)->Child(0);
    ASSERT_EQ(hash->name(), "HashJoin");
    const auto metrics = hash->metrics();
    const auto found = std::ranges::find(metrics, "probe_mask_rows", &ProfileMetric::name);
    EXPECT_EQ(found == metrics.end() ? 0 : found->value, masked);
  };
  const Values matches{2, 3, 4, 5, 6, 7, 8, 9};
  const Values values{20, std::nullopt, 40, 50, std::nullopt, 70, 80, std::nullopt};
  check(unique, {probe_key.id}, probe_key, matches, 8);
  check(unique, {build_key.id}, joined_key, matches, 0);
  check(unique, {payload.id}, payload, values, 0);
  check(unique, {}, payload, values, 0);
  check(unique, {probe_key.id, ColumnId{99}}, payload, values, 0);
  check(scan(Repeated()), {probe_key.id}, probe_key, {1, 1, 2, 2, 2, 4}, 0);
}

TEST_F(PhysicalPlannerTest, ReportsFailureOnTheOperatorThatDeclinedConstruction) {
  const auto root = Node(plan::ScanNode{});
  ProfileNode profile(true);
  const auto op = BuildPhysicalPlan(PlanOf(root), &profile);
  ASSERT_TRUE(op.status().IsInvalid());
  const auto* event = PhysicalDecision(profile, "build_failure", "operator");
  ASSERT_NE(event, nullptr);
  EXPECT_EQ(event->outcome, plan::TraceOutcome::kFailed);
  EXPECT_EQ(Evidence(*event, "kind"), Narrow<int64_t>(root->index()));
  EXPECT_EQ(Evidence(*event, "status"), static_cast<int>(op.status().code()));
  EXPECT_NE(PhysicalDecision(profile, "pipeline_boundary", "missing_table"), nullptr);
}

TEST_F(PhysicalPlannerTest, RowCountIsAnsweredFromMetadata) {
  const auto table = Table();
  const auto result = Run(PlanOf(Node(plan::RowCountNode{.table = table, .table_name = "t"})));
  EXPECT_EQ(testing::SingleInt64(*result), 10);
  EXPECT_EQ(table->scans(), 0);
}

TEST_F(PhysicalPlannerTest, DeferredWindowHasNoPhysicalExecutionPath) {
  const auto table = Table();
  const auto scan = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0}});
  for (const auto kind : {plan::WindowCall::Kind::kAggregate, plan::WindowCall::Kind::kRank,
                          plan::WindowCall::Kind::kRowNumber}) {
    plan::WindowCall call;
    call.kind = kind;
    call.frame = plan::WindowCall::Frame::kWholePartition;
    call.frame_omitted = false;
    const auto window =
        Node(plan::WindowNode{.input = scan, .calls = {call}, .span = {.offset = 7, .length = 15}});
    for (const bool profiled : {false, true}) {
      ProfileNode profile;
      auto result = BuildPhysicalPlan(PlanOf(window), profiled ? &profile : nullptr);
      ASSERT_FALSE(result.ok());
      const auto detail = plan::GetSqlError(result.status());
      ASSERT_NE(detail, nullptr);
      EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kUnsupported);
      const std::string_view phase = kind == plan::WindowCall::Kind::kAggregate ? "W6–W8" : "W8";
      EXPECT_NE(result.status().message().find(phase), std::string::npos);
      EXPECT_EQ(table->scans(), 0);
    }
  }
}

TEST_F(PhysicalPlannerTest, LimitOverProjectOverFilterOverScan) {
  const auto table = Table();
  const auto scan = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {1, 0}});
  const auto filter =
      Node(plan::FilterNode{.input = scan,
                            .predicates = {testing::Compare(Column(1, "x", LogicalType::kBigInt),
                                                            plan::CompareOp::kGe, BigInt(2))}});
  const auto project =
      Node(plan::ProjectNode{.input = filter, .columns = {Column(1, "x", LogicalType::kBigInt)}});
  const auto limit = Node(plan::LimitNode{.input = project, .limit = 5});
  EXPECT_EQ(Int64Column(*Run(PlanOf(limit))), (std::vector<std::optional<int64_t>>{2, 3, 4, 5, 6}));
}

// Limit(Sort) with a positive limit is one top-N SortOperator; LIMIT 0 and OFFSET alone keep a
// LimitOperator (over a full SortOperator for OFFSET).
TEST_F(PhysicalPlannerTest, LimitOverSortIsATopN) {
  const auto table = Table();
  const auto scan = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1}});
  const auto sort = Node(
      plan::SortNode{.input = scan,
                     .keys = {{.column = Column(1, "y", LogicalType::kBigInt), .descending = true},
                              {.column = Column(0, "x", LogicalType::kBigInt)}}});
  const auto limited = [&](std::optional<int64_t> limit, int64_t offset) {
    const auto node = Node(plan::LimitNode{.input = sort, .limit = limit, .offset = offset});
    return Node(
        plan::ProjectNode{.input = node, .columns = {Column(0, "x", LogicalType::kBigInt)}});
  };
  using Ids = std::vector<std::optional<int64_t>>;
  // y DESC (NULLs last): x 8 7 5 4 2 1, then 0 3 6 9 (y NULL) by x.
  EXPECT_EQ(Int64Column(*Run(PlanOf(limited(3, 2)))), (Ids{5, 4, 2}));
  EXPECT_EQ(Int64Column(*Run(PlanOf(limited(std::nullopt, 6)))), (Ids{0, 3, 6, 9}));
  EXPECT_EQ(Int64Column(*Run(PlanOf(limited(0, 1)))), Ids{});
  EXPECT_EQ(Int64Column(*Run(PlanOf(sort, 2))), (Ids{8, 7, 5, 4, 2, 1, 0, 3, 6, 9}));

  // The root operator of Limit(Sort).
  const auto root = [&](std::optional<int64_t> limit, int64_t offset) {
    const auto node = Node(plan::LimitNode{.input = sort, .limit = limit, .offset = offset});
    auto op = BuildPhysicalPlan(PlanOf(node, 2));
    EXPECT_TRUE(op.ok()) << op.status().ToString();
    return op.ok() ? *std::move(op) : nullptr;
  };
  // Over a part pipeline (here a scan), a top-N keeps each part's first rows: PartTopNOperator.
  EXPECT_EQ(dynamic_cast<const LimitOperator*>(root(3, 2).get()), nullptr);
  EXPECT_EQ(dynamic_cast<const SortOperator*>(root(3, 2).get()), nullptr);
  EXPECT_EQ(root(3, 2)->output_schema()->num_fields(), 2);
  EXPECT_NE(dynamic_cast<const LimitOperator*>(root(0, 0).get()), nullptr);
  EXPECT_NE(dynamic_cast<const LimitOperator*>(root(std::nullopt, 4).get()), nullptr);
}

// A global aggregation of only COUNT(DISTINCT) of one column over a scan is planned as COUNT over a
// GROUP BY of that column (a ScalarAggregateOperator root); one mixed with other calls or columns
// keeps the per-part aggregation (not ScalarAggregateOperator).
TEST_F(PhysicalPlannerTest, CountDistinctAloneBecomesAGroupBy) {
  const auto table = Table();
  const auto scan = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1}});
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto y = Column(1, "y", LogicalType::kBigInt);
  const auto root = [&](std::vector<plan::AggregateCall> calls) {
    const std::size_t width = calls.size();
    auto op = BuildPhysicalPlan(
        PlanOf(Node(plan::AggregateNode{.input = scan, .aggregates = std::move(calls)}), width));
    EXPECT_TRUE(op.ok()) << op.status().ToString();
    return op.ok() ? *std::move(op) : nullptr;
  };
  const plan::AggregateCall distinct_x{
      .kind = plan::AggKind::kCountDistinct, .arg = x, .type = LogicalType::kBigInt};
  const plan::AggregateCall distinct_y{
      .kind = plan::AggKind::kCountDistinct, .arg = y, .type = LogicalType::kBigInt};
  const plan::AggregateCall count_x{
      .kind = plan::AggKind::kCount, .arg = x, .type = LogicalType::kBigInt};
  EXPECT_NE(dynamic_cast<const ScalarAggregateOperator*>(root({distinct_x}).get()), nullptr);
  EXPECT_NE(dynamic_cast<const ScalarAggregateOperator*>(root({distinct_x, distinct_x}).get()),
            nullptr);
  EXPECT_EQ(dynamic_cast<const ScalarAggregateOperator*>(root({distinct_x, distinct_y}).get()),
            nullptr);
  EXPECT_EQ(dynamic_cast<const ScalarAggregateOperator*>(root({distinct_x, count_x}).get()),
            nullptr);
  // The same counts either way: x = 0..9, y with NULLs every third row (6 distinct values).
  const auto counts = [&](std::vector<plan::AggregateCall> calls) {
    const std::size_t width = calls.size();
    return Run(
        PlanOf(Node(plan::AggregateNode{.input = scan, .aggregates = std::move(calls)}), width));
  };
  EXPECT_EQ(Int64Column(*counts({distinct_x}), 0), (std::vector<std::optional<int64_t>>{10}));
  EXPECT_EQ(Int64Column(*counts({distinct_y}), 0), (std::vector<std::optional<int64_t>>{6}));
  EXPECT_EQ(Int64Column(*counts({distinct_x, distinct_y}), 1),
            (std::vector<std::optional<int64_t>>{6}));
}

// An aggregation with COUNT(DISTINCT) over a scan runs in two levels (ADR 0014) when its calls
// allow it, grouped or global (but a global COUNT(DISTINCT) of one column alone, which is a GROUP
// BY); otherwise the per-part GROUP BY or aggregate: a DOUBLE key, a DOUBLE SUM, a distinct
// column that is a key.
TEST_F(PhysicalPlannerTest, CountDistinctRunsInTwoLevels) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("x", arrow::int64()),
                     arrow::field("d", arrow::float64())});
  arrow::DoubleBuilder d;
  ASSERT_TRUE(d.AppendValues({0.5, -0.0, 0.0, 1.5}).ok());
  const auto table = std::make_shared<MemoryTable>(
      schema,
      arrow::RecordBatchVector{arrow::RecordBatch::Make(
          schema, 4, {Int64s({1, 1, 2, std::nullopt}), Int64s({5, 6, 5, 7}), *d.Finish()})},
      true);
  const auto scan = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1, 2}});
  const auto k = Column(0, "k", LogicalType::kBigInt);
  const auto x = Column(1, "x", LogicalType::kBigInt);
  const auto dbl = Column(2, "d", LogicalType::kDouble);
  const plan::AggregateCall distinct_x{
      .kind = plan::AggKind::kCountDistinct, .arg = x, .type = LogicalType::kBigInt};
  const plan::AggregateCall distinct_d{
      .kind = plan::AggKind::kCountDistinct, .arg = dbl, .type = LogicalType::kBigInt};
  const plan::AggregateCall distinct_k{
      .kind = plan::AggKind::kCountDistinct, .arg = k, .type = LogicalType::kBigInt};
  const plan::AggregateCall sum_d{
      .kind = plan::AggKind::kSum, .arg = dbl, .type = LogicalType::kDouble};
  const plan::AggregateCall max_x{
      .kind = plan::AggKind::kMax, .arg = x, .type = LogicalType::kBigInt};
  const auto grouped = [&](std::vector<plan::BoundColumn> keys,
                           std::vector<plan::AggregateCall> calls) {
    const std::size_t width = keys.size() + calls.size();
    auto op = BuildPhysicalPlan(
        PlanOf(Node(plan::GroupAggregateNode{
                   .input = scan, .keys = std::move(keys), .aggregates = std::move(calls)}),
               width));
    EXPECT_TRUE(op.ok()) << op.status().ToString();
    return op.ok() ? *std::move(op) : nullptr;
  };
  const auto global = [&](std::vector<plan::AggregateCall> calls) {
    const std::size_t width = calls.size();
    auto op = BuildPhysicalPlan(
        PlanOf(Node(plan::AggregateNode{.input = scan, .aggregates = std::move(calls)}), width));
    EXPECT_TRUE(op.ok()) << op.status().ToString();
    return op.ok() ? *std::move(op) : nullptr;
  };
  const auto two_level = [](const std::unique_ptr<Operator>& op) {
    return dynamic_cast<const PartTwoLevelAggregateOperator*>(op.get()) != nullptr;
  };
  EXPECT_TRUE(two_level(grouped({k}, {distinct_x})));
  EXPECT_TRUE(two_level(grouped({k}, {distinct_x, distinct_d, max_x})));
  EXPECT_TRUE(two_level(global({distinct_x, distinct_d})));
  EXPECT_TRUE(two_level(global({distinct_x, max_x})));
  EXPECT_FALSE(two_level(global({distinct_x})));  // a GROUP BY x, then COUNT
  EXPECT_FALSE(two_level(grouped({dbl}, {distinct_x})));
  EXPECT_FALSE(two_level(grouped({k}, {distinct_x, sum_d})));
  EXPECT_FALSE(two_level(grouped({k}, {distinct_k})));
  EXPECT_NE(dynamic_cast<const PartGroupAggregateOperator*>(grouped({k}, {distinct_k}).get()),
            nullptr);
  EXPECT_NE(dynamic_cast<const PartAggregateOperator*>(global({distinct_x, sum_d}).get()), nullptr);
  // COUNT(DISTINCT d) counts -0.0 with 0.0: 3 values; 3 values of x; MAX(x) = 7.
  const auto result = Run(PlanOf(
      Node(plan::AggregateNode{.input = scan, .aggregates = {distinct_x, distinct_d, max_x}}), 3));
  EXPECT_EQ(Int64Column(*result, 0), (std::vector<std::optional<int64_t>>{3}));
  EXPECT_EQ(Int64Column(*result, 1), (std::vector<std::optional<int64_t>>{3}));
  EXPECT_EQ(Int64Column(*result, 2), (std::vector<std::optional<int64_t>>{7}));
}

// A top-N reads late the columns that no filter, computation or key uses (ADR 0016), when
// limit + offset is at most half of the parts; not with a Project inside the pipeline, nor when
// every column is read.
TEST_F(PhysicalPlannerTest, TopNReadsUnusedColumnsLate) {
  const auto schema =
      arrow::schema({arrow::field("x", arrow::int64()), arrow::field("y", arrow::int64()),
                     arrow::field("z", arrow::int64())});
  arrow::RecordBatchVector batches;
  for (int64_t part = 0; part < 10; ++part) {
    batches.push_back(arrow::RecordBatch::Make(
        schema, 1, {Int64s({part}), Int64s({part * 10}), Int64s({part * 100})}));
  }
  const auto table = std::make_shared<MemoryTable>(schema, std::move(batches), true);
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto y = Column(1, "y", LogicalType::kBigInt);
  const auto z = Column(2, "z", LogicalType::kBigInt);
  const auto scan = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1, 2}});
  const auto detail = [&](const plan::LogicalNodePtr& input, const plan::BoundColumn& key,
                          int64_t limit, std::size_t width = 3) {
    ProfileNode root;
    auto op = BuildPhysicalPlan(
        PlanOf(Node(plan::LimitNode{
                   .input = Node(plan::SortNode{.input = input, .keys = {{.column = key}}}),
                   .limit = limit,
                   .offset = 0}),
               width),
        &root);
    EXPECT_TRUE(op.ok()) << op.status().ToString();
    return root.detail();
  };
  EXPECT_EQ(detail(scan, x, 2), "Sort x ASC NULLS LAST Limit 2 late=2 columns");
  EXPECT_EQ(detail(scan, x, 5), "Sort x ASC NULLS LAST Limit 5 late=2 columns");
  EXPECT_EQ(detail(scan, x, 6), "Sort x ASC NULLS LAST Limit 6") << "more than half of the parts";
  const auto filter = Node(plan::FilterNode{
      .input = scan,
      .predicates = {testing::Compare(z, plan::CompareOp::kGe, testing::BigInt(0))}});
  EXPECT_EQ(detail(filter, y, 2), "Sort y ASC NULLS LAST Limit 2 late=1 columns");
  const auto compute = Node(
      plan::ComputeNode{.input = filter,
                        .exprs = {std::make_shared<const plan::Expr>(plan::Expr{
                            .node = plan::ColumnExpr{.index = 0}, .type = LogicalType::kBigInt})}});
  EXPECT_EQ(detail(compute, y, 2, 4), "Sort y ASC NULLS LAST Limit 2") << "every column is read";
  const auto project = Node(plan::ProjectNode{.input = scan, .columns = {z, x}});
  EXPECT_EQ(detail(project, Column(1, "x", LogicalType::kBigInt), 2, 2),
            "Sort x ASC NULLS LAST Limit 2")
      << "a Project renumbers the columns";
  // The rows are those of the plain top-N.
  const auto rows = Run(PlanOf(
      Node(plan::LimitNode{
          .input = Node(plan::SortNode{.input = scan, .keys = {{.column = y, .descending = true}}}),
          .limit = 3,
          .offset = 1}),
      3));
  ASSERT_NE(rows, nullptr);
  EXPECT_EQ(Int64Column(*rows, 0), (std::vector<std::optional<int64_t>>{8, 7, 6}));
  EXPECT_EQ(Int64Column(*rows, 2), (std::vector<std::optional<int64_t>>{800, 700, 600}));
}

TEST_F(PhysicalPlannerTest, AggregateOverFilteredScanForEveryBatchSize) {
  const auto table = Table();
  const auto scan = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1}});
  const auto filter =
      Node(plan::FilterNode{.input = scan,
                            .predicates = {testing::Compare(Column(0, "x", LogicalType::kBigInt),
                                                            plan::CompareOp::kLt, BigInt(7))}});
  const auto y = Column(1, "y", LogicalType::kBigInt);
  const auto aggregate = Node(plan::AggregateNode{
      .input = filter,
      .aggregates = {{.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt},
                     {.kind = plan::AggKind::kCount, .arg = y, .type = LogicalType::kBigInt},
                     {.kind = plan::AggKind::kMax, .arg = y, .type = LogicalType::kBigInt}}});
  for (const int64_t batch_size : {1, 3, 64}) {
    const auto result = Run(PlanOf(aggregate, 3), batch_size);
    ASSERT_EQ(result->num_rows(), 1);
    EXPECT_EQ(Int64Column(*result, 0), (std::vector<std::optional<int64_t>>{7}));
    EXPECT_EQ(Int64Column(*result, 1), (std::vector<std::optional<int64_t>>{4}));  // 1 2 4 5
    EXPECT_EQ(Int64Column(*result, 2), (std::vector<std::optional<int64_t>>{50}));
  }
}

// A Compute over a whole input (here a sort) computes its batches in parallel; one inside a part
// pipeline (over the scan) stays ComputeOperator: the parts are the parallelism there.
TEST_F(PhysicalPlannerTest, ComputeOverAWholeInputIsParallel) {
  const auto table = Table();
  const auto scan = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0}});
  const auto plus_one = std::make_shared<const plan::Expr>(
      plan::Expr{.node = plan::ArithExpr{.op = plan::ArithOp::kAdd,
                                         .left = std::make_shared<const plan::Expr>(
                                             plan::Expr{.node = plan::ColumnExpr{.index = 0},
                                                        .type = LogicalType::kBigInt,
                                                        .name = "x"}),
                                         .right = std::make_shared<const plan::Expr>(plan::Expr{
                                             .node = plan::ConstantExpr{.value = BigInt(1)},
                                             .type = LogicalType::kBigInt,
                                             .name = "1"})},
                 .type = LogicalType::kBigInt,
                 .name = "x + 1"});
  const auto sort = Node(plan::SortNode{
      .input = scan, .keys = {plan::SortKey{.column = Column(0, "x", LogicalType::kBigInt)}}});
  const auto above = Node(plan::ComputeNode{.input = sort, .exprs = {plus_one}});
  const auto parallel = BuildPhysicalPlan(PlanOf(above, 2));
  ASSERT_TRUE(parallel.ok()) << parallel.status().ToString();
  EXPECT_NE(dynamic_cast<const ParallelComputeOperator*>(parallel->get()), nullptr);
  const auto over_scan =
      BuildPhysicalPlan(PlanOf(Node(plan::ComputeNode{.input = scan, .exprs = {plus_one}}), 2));
  ASSERT_TRUE(over_scan.ok()) << over_scan.status().ToString();
  EXPECT_EQ(dynamic_cast<const ParallelComputeOperator*>(over_scan->get()), nullptr);
  const auto result = Run(PlanOf(above, 2));
  EXPECT_EQ(Int64Column(*result, 1),
            (std::vector<std::optional<int64_t>>{1, 2, 3, 4, 5, 6, 7, 8, 9, 10}));
}

// The predicates of a Filter directly over the scan of a part pipeline that read one column are
// applied by the scan (ADR 0020), when the table supports it; the others stay in the Filter. The
// rows are the same either way.
TEST_F(PhysicalPlannerTest, FilterPredicatesArePushedIntoTheScan) {
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto y = Column(1, "y", LogicalType::kBigInt);
  plan::Predicate below = testing::Compare(x, plan::CompareOp::kLt, BigInt(0));
  below.kind = plan::Predicate::Kind::kCompareColumns;  // x < y
  below.other = y;
  const plan::Predicate not_null{
      .kind = plan::Predicate::Kind::kIsNotNull, .column = y, .span = {}};
  const auto plan_of = [&](const std::shared_ptr<MemoryTable>& table,
                           std::vector<plan::Predicate> predicates) {
    const auto scan = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1}});
    return PlanOf(Node(plan::FilterNode{.input = scan, .predicates = std::move(predicates)}), 2);
  };
  const std::vector<plan::Predicate> predicates = {
      testing::Compare(x, plan::CompareOp::kGe, BigInt(2)), below, not_null};
  for (const bool pushdown : {true, false}) {
    const auto table = Table(/*split=*/true);
    table->set_scan_filter(pushdown);
    for (const int64_t batch_size : {1, 3, 64}) {
      const auto rows = Run(plan_of(table, predicates), batch_size);
      ASSERT_NE(rows, nullptr);
      EXPECT_EQ(Int64Column(*rows, 0), (std::vector<std::optional<int64_t>>{2, 4, 5, 7, 8}))
          << "pushdown=" << pushdown << " batch_size=" << batch_size;
    }
    EXPECT_EQ(table->filtered_scans(), pushdown ? 9 : 0) << "3 parts, 3 batch sizes";
    ProfileNode root;
    ASSERT_TRUE(BuildPhysicalPlan(plan_of(table, predicates), &root).ok());
    ASSERT_EQ(root.children().size(), 1U);
    const ProfileNode& filter = *root.children()[0];
    EXPECT_EQ(filter.name(), "Filter");
    ASSERT_EQ(filter.children().size(), 1U);
    EXPECT_EQ(filter.children()[0]->name(), "Scan");
    EXPECT_EQ(filter.children()[0]->detail().ends_with(", 2 pushed predicates"), pushdown)
        << filter.children()[0]->detail();
  }
  // One predicate: singular. Only a comparison of two columns: nothing to push.
  auto table = Table(/*split=*/true);
  ProfileNode one;
  ASSERT_TRUE(BuildPhysicalPlan(plan_of(table, {not_null}), &one).ok());
  EXPECT_TRUE(one.children()[0]->children()[0]->detail().ends_with(", 1 pushed predicate"));
  ASSERT_NE(Run(plan_of(table, {below})), nullptr);
  EXPECT_EQ(table->filtered_scans(), 0);
  // A FALSE predicate ends the stream before anything is read: nothing is pushed, nor scanned.
  const plan::Predicate never{.kind = plan::Predicate::Kind::kFalse, .span = {}};
  table = Table(/*split=*/true);
  const auto none = Run(plan_of(table, {not_null, never}));
  ASSERT_NE(none, nullptr);
  EXPECT_EQ(none->num_rows(), 0);
  EXPECT_EQ(table->filtered_scans(), 0);
  EXPECT_TRUE(table->scanned_parts().empty());
}

// The narrow scans of late materialization (ADR 0016) apply the pushed predicates on their early
// columns too, and take their row ids from the positions the table reports: the late columns
// fetched are those of the rows that passed, whatever batches the filter emptied.
TEST_F(PhysicalPlannerTest, LateScansAreFiltered) {
  const auto x = Column(0, "x", LogicalType::kBigInt);
  // x >= 6 AND x <> 6: the first match, x = 7, is the last row of part 1.
  const std::vector<plan::Predicate> predicates = {
      testing::Compare(x, plan::CompareOp::kGe, BigInt(6)),
      testing::Compare(x, plan::CompareOp::kNe, BigInt(6))};
  for (const bool pushdown : {true, false}) {
    const auto table = Table(/*split=*/true);
    table->set_scan_filter(pushdown);
    const auto scan = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1}});
    const auto filter = Node(plan::FilterNode{.input = scan, .predicates = predicates});
    for (const bool descending : {false, true}) {
      const auto top =
          PlanOf(Node(plan::LimitNode{
                     .input = Node(plan::SortNode{
                         .input = filter, .keys = {{.column = x, .descending = descending}}}),
                     .limit = 1,
                     .offset = 0}),
                 2);
      ProfileNode root;
      ASSERT_TRUE(BuildPhysicalPlan(top, &root).ok());
      ASSERT_TRUE(root.detail().ends_with("late=1 columns")) << root.detail();
      ASSERT_EQ(root.children().size(), 1U);
      const ProfileNode& scan_slot = *root.children()[0]->children()[0];
      EXPECT_EQ(scan_slot.name(), "Scan");
      EXPECT_EQ(scan_slot.detail().ends_with(", 2 pushed predicates"), pushdown)
          << scan_slot.detail();
      for (const int64_t batch_size : {1, 3, 64}) {
        const auto rows = Run(top, batch_size);
        ASSERT_NE(rows, nullptr);
        EXPECT_EQ(Int64Column(*rows, 0), (std::vector<std::optional<int64_t>>{descending ? 9 : 7}))
            << "pushdown=" << pushdown << " batch_size=" << batch_size;
        EXPECT_EQ(
            Int64Column(*rows, 1),
            (std::vector<std::optional<int64_t>>{descending ? std::nullopt : std::optional(70)}))
            << "pushdown=" << pushdown << " batch_size=" << batch_size;
      }
    }
    EXPECT_EQ(table->filtered_scans() > 0, pushdown);
  }
}

// The rows a placement of a join returns: the join's, one, one per distinct x of the join's rows,
// or at most 3 of the join's.
enum class Expect : std::uint8_t { kJoin, kOne, kGroups, kLimit };

// A place of a join in a query: its root, the root's width, and its rows.
struct Placement {
  plan::LogicalNodePtr root;
  std::size_t width = 0;
  Expect rows = Expect::kJoin;
};

// The places of `join` (`width` columns, x its first) in a query over `scan` (x and y, one row of
// each x): at the root, below every other node (in the part pipeline it ends, or that goes on
// through it), and as an inner join's build input or probe input on x (each of the join's rows
// meets the one row of scan with its x).
std::vector<Placement> Placements(const plan::LogicalNodePtr& join, std::size_t width,
                                  const plan::LogicalNodePtr& scan) {
  const plan::BoundColumn x{.index = 0, .name = "x", .type = LogicalType::kBigInt};
  const auto node = [](plan::LogicalNode n) {
    return std::make_shared<const plan::LogicalNode>(std::move(n));
  };
  const auto inner = [&](const plan::LogicalNodePtr& left, const plan::LogicalNodePtr& right) {
    return node(plan::JoinNode{.kind = plan::JoinKind::kInner,
                               .left = left,
                               .right = right,
                               .keys = {plan::JoinKey{.left = x, .right = x}},
                               .residual = {},
                               .build = plan::BuildSide::kRight,
                               .span = {}});
  };
  const auto filter = node(plan::FilterNode{
      .input = join,
      .predicates = {plan::Predicate{.kind = plan::Predicate::Kind::kIsNotNull, .column = x}}});
  const auto sort = node(plan::SortNode{.input = join, .keys = {plan::SortKey{.column = x}}});
  const plan::AggregateCall min{
      .kind = plan::AggKind::kMin, .arg = x, .type = LogicalType::kBigInt};
  const plan::AggregateCall distinct{
      .kind = plan::AggKind::kCountDistinct, .arg = x, .type = LogicalType::kBigInt};
  const auto one = std::make_shared<const plan::Expr>(plan::Expr{
      .node = plan::ConstantExpr{.value = BigInt(1)}, .type = LogicalType::kBigInt, .name = "1"});
  return {
      {.root = join, .width = width, .rows = Expect::kJoin},
      {.root = filter, .width = width, .rows = Expect::kJoin},
      {.root = node(plan::ComputeNode{.input = join, .exprs = {one}}),
       .width = width + 1,
       .rows = Expect::kJoin},
      {.root = node(plan::ProjectNode{.input = join, .columns = {x}}),
       .width = 1,
       .rows = Expect::kJoin},
      {.root = node(plan::AggregateNode{.input = join, .aggregates = {min}}),
       .width = 1,
       .rows = Expect::kOne},
      {.root = node(plan::AggregateNode{.input = filter, .aggregates = {min}}),
       .width = 1,
       .rows = Expect::kOne},
      {.root = node(plan::AggregateNode{.input = join, .aggregates = {distinct}}),
       .width = 1,
       .rows = Expect::kOne},
      {.root = node(plan::GroupAggregateNode{.input = join, .keys = {x}, .aggregates = {min}}),
       .width = 2,
       .rows = Expect::kGroups},
      {.root = node(plan::GroupAggregateNode{.input = filter, .keys = {x}, .aggregates = {min}}),
       .width = 2,
       .rows = Expect::kGroups},
      {.root = sort, .width = width, .rows = Expect::kJoin},
      {.root = node(plan::LimitNode{.input = join, .limit = 3}),
       .width = width,
       .rows = Expect::kLimit},
      {.root = node(plan::LimitNode{.input = filter, .limit = 3}),
       .width = width,
       .rows = Expect::kLimit},
      {.root = node(plan::LimitNode{.input = sort, .limit = 3}),
       .width = width,
       .rows = Expect::kLimit},
      {.root = inner(scan, join), .width = 2 + width, .rows = Expect::kJoin},    // the build input
      {.root = inner(join, scan), .width = width + 2, .rows = Expect::kJoin},    // the probe input
      {.root = inner(filter, scan), .width = width + 2, .rows = Expect::kJoin},  // below its Filter
  };
}

// Joins of every kind run in every placement (Placements: a part pipeline goes on through their
// probes), with a profile and without, and return their rows there, none included. Over x = 0..9
// (y = 10x, NULL where x is a multiple of 3), self-joins: on x, semi keeps every row, anti and
// null-aware anti none, left matches every row; on y, anti keeps the rows of a NULL y, null-aware
// anti none (its build has a NULL key), and left pads them. A one-row join appends the row of
// MIN(x) and COUNT(*). The residual y > x (the right input's y) passes the rows of a non-NULL y
// but x = 0: semi keeps them, anti the others, and left pads the others. A mark join returns every
// row with its mark: TRUE on x; on y, FALSE for a NULL y (NULL in a null-aware mark join, whose
// build has a NULL key); with the residual, TRUE for the rows semi keeps and FALSE for the others.
// ADR 0026's C2b: a semi join may build on its left input, the side it preserves, instead of on
// the subquery side. It then probes with its right input, marks the build rows that matched and
// emits them once no part of its probe pipeline runs any more -- so it is the sink of that
// pipeline (PartRightJoinOperator) rather than a node inside one. The rows it keeps must be the
// rows the other direction keeps: the direction is a performance choice, never a semantic one.
// Two shapes a semi join never meets, because it emits only matched rows: a preserved side whose
// keys are all NULL, where every row is unmatched and the probe cannot change that, and a probe
// that yields no row at all, where the whole preserved side comes out. Both are ADR 0026's C2c.
TEST_F(PhysicalPlannerTest, AnAntiJoinOnItsLeftInputOverNullKeysAndAnEmptyProbe) {
  const auto table = Table(/*split=*/true);
  const auto scan = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1}});
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto y = Column(1, "y", LogicalType::kBigInt);
  // A relation whose key column is entirely NULL, over two parts, so the preserved side has no key
  // at all and every one of its rows is unmatched whatever the probe holds.
  const auto nulls = [] {
    const auto schema =
        arrow::schema({arrow::field("x", arrow::int64()), arrow::field("y", arrow::int64())});
    arrow::RecordBatchVector batches;
    const std::optional<int64_t> null;
    batches.push_back(arrow::RecordBatch::Make(schema, 2, {Int64s({0, 1}), Int64s({null, null})}));
    batches.push_back(arrow::RecordBatch::Make(schema, 2, {Int64s({2, 3}), Int64s({null, null})}));
    return std::make_shared<MemoryTable>(schema, std::move(batches), /*split=*/true);
  }();
  const auto null_keys = Node(plan::ScanNode{.table = nulls, .table_name = "n", .fields = {0, 1}});
  // A probe that yields no row: kFalse keeps none, whatever the data.
  const auto no_row = Node(plan::FilterNode{
      .input = scan, .predicates = {plan::Predicate{.kind = plan::Predicate::Kind::kFalse}}});
  using Values = std::vector<std::optional<int64_t>>;
  const auto join_of = [&](plan::JoinKind kind, const plan::LogicalNodePtr& left,
                           const plan::LogicalNodePtr& right) {
    return Node(plan::JoinNode{.kind = kind,
                               .left = left,
                               .right = right,
                               .keys = {plan::JoinKey{.left = y, .right = y}},
                               .residual = {},
                               .build = plan::BuildSide::kLeft,
                               .span = {}});
  };
  const auto sorted = [](const std::shared_ptr<arrow::Table>& rows) {
    Values xs = Int64Column(*rows, 0);
    std::ranges::sort(xs);
    return xs;
  };
  for (const int64_t batch_size : {1, 64}) {
    SCOPED_TRACE(batch_size);
    // Every preserved row's key is NULL: an anti join keeps all four, a semi join none. The whole
    // answer comes out of the retained rows, which no mark can ever reach.
    const auto all_null =
        Run(PlanOf(join_of(plan::JoinKind::kAnti, null_keys, scan), 2), batch_size);
    ASSERT_NE(all_null, nullptr);
    EXPECT_EQ(sorted(all_null), (Values{0, 1, 2, 3}));
    const auto none = Run(PlanOf(join_of(plan::JoinKind::kSemi, null_keys, scan), 2), batch_size);
    ASSERT_NE(none, nullptr);
    EXPECT_EQ(sorted(none), Values{});
    // A probe that yields no row marks nothing, so an anti join keeps every preserved row -- here
    // the six whose key is not NULL, since a NULL key is kept too but by the other store.
    const auto empty_probe =
        Run(PlanOf(join_of(plan::JoinKind::kAnti, scan, no_row), 2), batch_size);
    ASSERT_NE(empty_probe, nullptr);
    EXPECT_EQ(sorted(empty_probe), (Values{0, 1, 2, 3, 4, 5, 6, 7, 8, 9}));
  }
  // The probe of a build with no key is never opened: nothing it could yield changes the answer,
  // so its scan reads no row at all.
  ProfileNode root;
  ASSERT_TRUE(
      BuildPhysicalPlan(PlanOf(join_of(plan::JoinKind::kAnti, null_keys, scan), 2), &root).ok());
  ExecContext ctx{.pool = arrow::default_memory_pool(), .batch_size = 3};
  const arrow::Result<std::shared_ptr<arrow::Table>> rows = Drain(
      **BuildPhysicalPlan(PlanOf(join_of(plan::JoinKind::kAnti, null_keys, scan), 2), &root), ctx);
  ASSERT_TRUE(rows.ok()) << rows.status().ToString();
  ASSERT_EQ(root.children().size(), 2U) << "the probe pipeline, then the build";
  EXPECT_EQ(root.children()[0]->rows(), 0) << "the probe never ran";
}

TEST_F(PhysicalPlannerTest, SemiJoinPrunesProbePartsThroughReorderedAndRenamedProjectKeys) {
  const auto build = Node(plan::FilterNode{
      .input = Node(
          plan::ScanNode{.table = Table(), .table_name = "b", .fields = {0}, .ids = {ColumnId{1}}}),
      .predicates = {{.kind = plan::Predicate::Kind::kCompare,
                      .column = plan::BoundColumn{.index = 0, .id = ColumnId{1}, .name = "x"},
                      .op = plan::CompareOp::kEq,
                      .constant = BigInt(5)}}});
  for (const auto& source : {plan::BoundColumn{.index = 0, .id = ColumnId{2}, .name = "x"},
                             plan::BoundColumn{.index = 0, .id = ColumnId{3}, .name = "y"}}) {
    const auto table = Table(/*split=*/true);
    const auto scan = Node(plan::ScanNode{
        .table = table, .table_name = "p", .fields = {0, 1}, .ids = {ColumnId{2}, ColumnId{3}}});
    const auto reorder =
        Node(plan::ProjectNode{.input = scan,
                               .columns = {{.index = 1, .id = ColumnId{3}, .name = "y"}, source},
                               .ids = {ColumnId{4}, ColumnId{5}}});
    const auto rename =
        Node(plan::ProjectNode{.input = reorder,
                               .columns = {{.index = 1, .id = ColumnId{5}, .name = "k"}},
                               .ids = {ColumnId{6}}});
    const auto semi =
        Node(plan::JoinNode{.kind = plan::JoinKind::kSemi,
                            .left = build,
                            .right = rename,
                            .keys = {{.left = {.index = 0, .id = ColumnId{1}, .name = "x"},
                                      .right = {.index = 0, .id = ColumnId{6}, .name = "k"}}},
                            .build = plan::BuildSide::kLeft});
    const auto rows = Run(PlanOf(semi));
    ASSERT_NE(rows, nullptr);
    EXPECT_EQ(testing::SingleInt64(*rows), 5);
    // A hand-built plan can have a stale source ID. The physical projection still reads slot 0.
    EXPECT_EQ(table->scanned_parts(), source.id == ColumnId{2} ? (std::vector<int64_t>{1})
                                                               : (std::vector<int64_t>{0, 1, 2}));
  }
}

TEST_F(PhysicalPlannerTest, RemappedSemiJoinOffersRowFilterWhenInnerJoinOnlyOffersPartPruning) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto make_table = [&](const std::vector<std::optional<int64_t>>& keys) {
    auto batch =
        arrow::RecordBatch::Make(schema, static_cast<int64_t>(keys.size()), {Int64s(keys)});
    auto table = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, true);
    table->set_stats(false);
    return table;
  };
  constexpr int64_t kDenseKeys = 128;
  std::vector<std::optional<int64_t>> keys;
  keys.reserve(static_cast<std::size_t>(kDenseKeys + 2));
  for (int64_t k = 0; k < kDenseKeys; ++k) {
    keys.emplace_back(k);
  }
  keys.emplace_back(1005);
  keys.emplace_back(40'000);
  const auto scan = [&](const std::shared_ptr<MemoryTable>& table, plan::ColumnId id) {
    return Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0}, .ids = {id}});
  };
  const auto key = [](plan::ColumnId id) { return plan::BoundColumn{.id = id, .name = "k"}; };
  struct Case {
    plan::BuildSide build;
    bool project_build_key = false;
    bool stale_probe_id = false;
    bool narrowing_cast = false;
  };
  using enum plan::BuildSide;
  for (const Case& c : {Case{.build = kRight}, Case{.build = kLeft, .project_build_key = true},
                        Case{.build = kRight, .project_build_key = true},
                        Case{.build = kLeft, .project_build_key = true, .stale_probe_id = true},
                        Case{.build = kLeft, .project_build_key = true, .narrowing_cast = true}}) {
    SCOPED_TRACE(
        std::format("left_build={} project_build_key={} stale_probe_id={} narrowing_cast={}",
                    c.build == kLeft, c.project_build_key, c.stale_probe_id, c.narrowing_cast));
    const bool build_left = c.build == kLeft;
    const auto probe = make_table(keys);
    const auto type = c.narrowing_cast ? LogicalType::kSmallInt : LogicalType::kBigInt;
    const auto operand = [&](int index) -> plan::ExprPtr {
      auto column = std::make_shared<const plan::Expr>(
          plan::Expr{.node = plan::ColumnExpr{.index = index}, .type = LogicalType::kBigInt});
      if (c.narrowing_cast) {
        return std::make_shared<const plan::Expr>(
            plan::Expr{.node = plan::CastExpr{.operand = std::move(column)}, .type = type});
      }
      return column;
    };
    const auto compare = std::make_shared<const plan::Expr>(plan::Expr{
        .node = plan::PredicateExpr{.predicate = {.kind = plan::Predicate::Kind::kCompareColumns,
                                                  .column = Column(0, "a", type),
                                                  .other = Column(1, "b", type)},
                                    .operands = {operand(0), operand(1)}},
        .type = LogicalType::kBoolean});
    const auto build_input = scan(make_table(keys), ColumnId{1});
    const auto probe_input = scan(probe, ColumnId{2});
    const auto build_key = key(ColumnId{1});
    const auto probe_key = key(c.stale_probe_id ? ColumnId{9} : ColumnId{2});
    const auto inner = Node(plan::JoinNode{.kind = plan::JoinKind::kInner,
                                           .left = build_left ? build_input : probe_input,
                                           .right = build_left ? probe_input : build_input,
                                           .keys = {{.left = build_left ? build_key : probe_key,
                                                     .right = build_left ? probe_key : build_key}},
                                           .residual = {compare},
                                           .build = c.build});
    auto projected = key(c.project_build_key ? ColumnId{1} : ColumnId{2});
    projected.index = (c.project_build_key == build_left) ? 0 : 1;
    const auto project =
        Node(plan::ProjectNode{.input = inner, .columns = {projected}, .ids = {ColumnId{3}}});
    const auto semi =
        Node(plan::JoinNode{.kind = plan::JoinKind::kSemi,
                            .left = scan(make_table({5, 1005}), ColumnId{4}),
                            .right = project,
                            .keys = {{.left = key(ColumnId{4}), .right = key(ColumnId{3})}},
                            .build = plan::BuildSide::kLeft});
    auto op = BuildPhysicalPlan(PlanOf(semi));
    ASSERT_TRUE(op.ok()) << op.status().ToString();
    ExecContext ctx{.pool = arrow::default_memory_pool(), .batch_size = 64};
    const auto rows = Drain(**op, ctx);
    if (c.narrowing_cast) {
      // The rejected order still reaches the inner join's residual and raises an error.
      ASSERT_FALSE(rows.ok());
      EXPECT_NE(rows.status().message().find("40000"), std::string::npos) << rows.status();
      EXPECT_EQ(probe->filtered_scans(), 0);
    } else {
      ASSERT_TRUE(rows.ok()) << rows.status();
      auto result = Int64Column(**rows, 0);
      std::ranges::sort(result);
      EXPECT_EQ(result, (std::vector<std::optional<int64_t>>{5, 1005}));
      EXPECT_EQ(probe->filtered_scans(), c.stale_probe_id ? 0 : 1);
    }
  }
}

TEST_F(PhysicalPlannerTest, LaterJoinAddsExactKeysAlongsideAnEarlierScanFilter) {
  const auto find_sales = [](const ProfileNode& node, const auto& self) -> const ProfileNode* {
    if (node.detail().starts_with("Scan table=sales ")) {
      return &node;
    }
    for (const auto* child : node.children()) {
      if (const auto* found = self(*child, self); found != nullptr) {
        return found;
      }
    }
    return nullptr;
  };
  enum class Case : std::uint8_t {
    kBoth,
    kDuplicateKeys,
    kManyKeys,
    kShortSpan,
    kPushed,
    kResidual,
    kSingle,
    kCollision,
    kFallibleFilter,
    kFull,
    kDate,
    kLeftPublisher,
    kAntiPublisher
  };
  using enum Case;
  for (const Case which :
       {kBoth, kDuplicateKeys, kManyKeys, kShortSpan, kPushed, kResidual, kSingle, kCollision,
        kFallibleFilter, kFull, kDate, kLeftPublisher, kAntiPublisher}) {
    SCOPED_TRACE(static_cast<int>(which));
    const auto mode_type = which == kDate ? arrow::date32() : arrow::int64();
    const auto fact_schema =
        arrow::schema({arrow::field("day", arrow::int64()), arrow::field("mode", mode_type)});
    const auto mode_array = [&](const std::vector<std::optional<int64_t>>& values) {
      if (which != kDate) {
        return Int64s(values);
      }
      std::vector<std::optional<int32_t>> days;
      days.reserve(values.size());
      for (const auto& value : values) {
        days.push_back(value.transform([](int64_t day) { return Narrow<int32_t>(day); }));
      }
      return testing::Int32s(days)->View(mode_type).ValueOrDie();
    };
    arrow::RecordBatchVector parts;
    for (const int64_t first : {0, 32}) {
      std::vector<std::optional<int64_t>> days;
      std::vector<std::optional<int64_t>> modes;
      for (int64_t row = 0; row < 32; ++row) {
        days.emplace_back(first + row);
        if (row == 3) {
          modes.emplace_back(std::nullopt);
        } else {
          modes.emplace_back(which == kShortSpan ? 10 + (row % 2) : (row % 8) * 10);
        }
      }
      parts.push_back(arrow::RecordBatch::Make(fact_schema, 32, {Int64s(days), mode_array(modes)}));
    }
    auto facts = std::make_shared<MemoryTable>(fact_schema, std::move(parts), true);
    auto scan = Node(plan::ScanNode{.table = facts,
                                    .table_name = "sales",
                                    .fields = {0, 1},
                                    .ids = {ColumnId{1}, ColumnId{2}}});
    if (which == kPushed) {
      scan = Node(plan::FilterNode{
          .input = scan,
          .predicates = {
              {.kind = plan::Predicate::Kind::kCompare,
               .column =
                   plan::BoundColumn{.index = 1, .id = ColumnId{2}, .type = LogicalType::kBigInt},
               .op = plan::CompareOp::kGe,
               .constant = {.type = LogicalType::kBigInt, .value = Int128{20}}}}});
    }
    const auto dimension = [&](std::string name, ColumnId id,
                               const std::vector<std::optional<int64_t>>& values,
                               bool mode = false) {
      const auto schema = arrow::schema({arrow::field("key", mode ? mode_type : arrow::int64())});
      auto batch = arrow::RecordBatch::Make(schema, Narrow<int64_t>(values.size()),
                                            {mode ? mode_array(values) : Int64s(values)});
      return Node(plan::ScanNode{
          .table = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, true),
          .table_name = std::move(name),
          .fields = {0},
          .ids = {id}});
    };
    std::vector<std::optional<int64_t>> date_values{0, 1, 2, 3};
    auto date_kind = plan::JoinKind::kInner;
    if (which == kSingle) {
      date_values.emplace_back(0);
      date_kind = plan::JoinKind::kSingle;
    } else if (which == kFull) {
      date_kind = plan::JoinKind::kFull;
    }
    plan::JoinNode dates{.kind = date_kind,
                         .left = scan,
                         .right = dimension("days", ColumnId{3}, date_values),
                         .keys = {{.left = {.index = 0, .id = ColumnId{1}, .name = "day"},
                                   .right = {.index = 0, .id = ColumnId{3}, .name = "key"}}},
                         .build = plan::BuildSide::kRight};
    if (which == kResidual) {
      dates.residual.push_back(std::make_shared<const plan::Expr>(plan::Expr{
          .node =
              plan::PredicateExpr{.predicate = {.kind = plan::Predicate::Kind::kIsNotNull,
                                                .column = Column(0, "day", LogicalType::kBigInt)},
                                  .operands = {std::make_shared<const plan::Expr>(plan::Expr{
                                      .node = plan::ColumnExpr{.index = 0, .id = ColumnId{1}},
                                      .type = LogicalType::kBigInt})}},
          .type = LogicalType::kBoolean}));
    }
    std::vector<std::optional<int64_t>> mode_values{10, 20};
    if (which == kDuplicateKeys) {
      mode_values = {10, 10, 10, 20, 20};
    } else if (which == kManyKeys) {
      mode_values = {10, 20, 40, 50, 60};
    } else if (which == kShortSpan) {
      mode_values = {10, 12};
    }
    auto input = Node(std::move(dates));
    if (which == kFallibleFilter) {
      input = Node(plan::FilterNode{
          .input = input,
          .predicates = {
              {.kind = plan::Predicate::Kind::kCompare,
               .column =
                   plan::BoundColumn{.index = 1, .id = ColumnId{2}, .type = LogicalType::kBigInt},
               .op = plan::CompareOp::kGe,
               .constant = {.type = LogicalType::kInteger, .value = Int128{0}}}}});
    }
    if (which == kCollision) {
      input =
          Node(plan::JoinNode{.kind = plan::JoinKind::kInner,
                              .left = input,
                              .right = dimension("selected_days", ColumnId{5}, {1, 2}),
                              .keys = {{.left = {.index = 0, .id = ColumnId{1}, .name = "day"},
                                        .right = {.index = 0, .id = ColumnId{5}, .name = "key"}}},
                              .build = plan::BuildSide::kRight});
    }
    const bool build_left = which == kLeftPublisher || which == kAntiPublisher;
    if (build_left) {
      mode_values.emplace_back(90);  // the publishing join must still emit its unmatched build key
    }
    const auto mode_dimension = dimension("modes", ColumnId{4}, mode_values, true);
    const LogicalType key_type = which == kDate ? LogicalType::kDate : LogicalType::kBigInt;
    const plan::BoundColumn fact_mode{
        .index = 1, .id = ColumnId{2}, .name = "mode", .type = key_type};
    const plan::BoundColumn build_mode{
        .index = 0, .id = ColumnId{4}, .name = "key", .type = key_type};
    auto publish_kind = plan::JoinKind::kInner;
    if (which == kLeftPublisher) {
      publish_kind = plan::JoinKind::kLeft;
    } else if (which == kAntiPublisher) {
      publish_kind = plan::JoinKind::kAnti;
    }
    const auto join = Node(
        plan::JoinNode{.kind = publish_kind,
                       .left = build_left ? mode_dimension : input,
                       .right = build_left ? input : mode_dimension,
                       .keys = {{.left = build_left ? build_mode : fact_mode,
                                 .right = build_left ? fact_mode : build_mode}},
                       .build = build_left ? plan::BuildSide::kLeft : plan::BuildSide::kRight});
    std::size_t width = 4;
    if (which == kCollision) {
      width = 5;
    } else if (which == kAntiPublisher) {
      width = 1;
    }
    ProfileNode profile;
    auto op = BuildPhysicalPlan(PlanOf(join, width), &profile);
    ASSERT_TRUE(op.ok()) << op.status();
    ExecContext ctx{.pool = arrow::default_memory_pool()};
    const auto result = Drain(**op, ctx);
    const auto* sales = find_sales(profile, find_sales);
    ASSERT_NE(sales, nullptr);
    const auto metric = [sales](std::string_view name) -> std::optional<int64_t> {
      const auto metrics = sales->metrics();
      const auto found = std::ranges::find(metrics, name, &ProfileMetric::name);
      return found == metrics.end() ? std::nullopt : std::optional(found->value);
    };
    if (which == kFallibleFilter) {
      ASSERT_FALSE(result.ok());
      EXPECT_TRUE(result.status().IsInvalid()) << result.status();
      EXPECT_EQ(metric("key_exact_filter"), std::nullopt);
      continue;
    }
    if (which == kSingle) {
      ASSERT_FALSE(result.ok()) << "the rejected fact row still has a scalar cardinality error";
      EXPECT_EQ(metric("key_exact_filter"), std::nullopt);
      continue;
    }

    ASSERT_TRUE(result.ok()) << result.status();
    auto days = Int64Column(**result, 0);
    std::ranges::sort(days);
    std::vector<std::optional<int64_t>> expected{1, 2};
    if (which == kDuplicateKeys) {
      expected = {1, 1, 1, 2, 2};
    } else if (which == kShortSpan) {
      expected = {0, 2};
    } else if (which == kPushed) {
      expected = {2};
    } else if (which == kLeftPublisher) {
      expected = {10, 20, 90};
    } else if (which == kAntiPublisher) {
      expected = {90};
    } else if (which == kFull) {
      expected = {1, 2, 9, 10, 17, 18, 25, 26, 33, 34, 41, 42, 49, 50, 57, 58};
    }
    EXPECT_EQ(days, expected);
    const bool uses_exact = which == kBoth || which == kDuplicateKeys || which == kPushed ||
                            which == kCollision || build_left;
    EXPECT_EQ(metric("key_exact_filter"), uses_exact ? std::optional<int64_t>{1} : std::nullopt);
    if (uses_exact) {
      EXPECT_GT(metric("key_exact_dropped").value_or(0), 0);
    }
    if (which == kBoth) {
      EXPECT_EQ(facts->scanned_parts(), (std::vector<int64_t>{0}));
      EXPECT_EQ(sales->rows(), 2);
      EXPECT_EQ(metric("key_filter"), 1);
      EXPECT_EQ(metric("key_exact_dropped").value_or(0) + metric("key_dropped").value_or(0) +
                    sales->rows(),
                32);
    }
  }
}

TEST_F(PhysicalPlannerTest, JoinsBuildingOnTheirLeftInputKeepTheSameRows) {
  const auto table = Table(/*split=*/true);
  const auto repeated = Repeated();
  const auto scan = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1}});
  const auto dups = Node(plan::ScanNode{.table = repeated, .table_name = "r", .fields = {0, 1}});
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto y = Column(1, "y", LogicalType::kBigInt);
  const auto column = [](int index) {
    return std::make_shared<const plan::Expr>(
        plan::Expr{.node = plan::ColumnExpr{.index = index}, .type = LogicalType::kBigInt});
  };
  // The right input's y > the left input's x. Its columns are the left input's, then the right
  // input's, whichever side the join builds on -- which is the mapping a left-building join has to
  // invert to read them off a batch of candidate pairs.
  const auto compare = [&](int left_index, int right_index,
                           plan::CompareOp op = plan::CompareOp::kGt) {
    return std::make_shared<const plan::Expr>(plan::Expr{
        .node =
            plan::PredicateExpr{
                .predicate = plan::Predicate{.kind = plan::Predicate::Kind::kCompareColumns,
                                             .column = Column(0, "a", LogicalType::kBigInt),
                                             .other = Column(1, "b", LogicalType::kBigInt),
                                             .op = op},
                .operands = {column(left_index), column(right_index)}},
        .type = LogicalType::kBoolean});
  };
  // The table holds x = 0..9 and y = 10 * x, NULL where x is a multiple of 3.
  const plan::ExprPtr y_over_x = compare(3, 0);  // the right input's y > the left input's x
  const plan::ExprPtr x_over_y = compare(2, 1);  // the right input's x > the left input's y: never
  // Over the two inputs' x, the join's key alone (alike candidates, ADR 0022's E2c): always and
  // never.
  const plan::ExprPtr x_at_least_x = compare(0, 2, plan::CompareOp::kGe);
  const plan::ExprPtr x_above_x = compare(0, 2, plan::CompareOp::kGt);
  using Values = std::vector<std::optional<int64_t>>;
  struct Case {
    plan::LogicalNodePtr left;
    plan::LogicalNodePtr right;
    plan::BoundColumn key;
    plan::ExprPtr residual;
    Values xs;  // a semi join's rows, sorted: the directions agree on those, not on the order
    Values preserved;  // every row of the side both kinds preserve, sorted
    std::string_view what;
    // Built on the left: the candidate pairs the residuals meet (the probe's `pairs`), if pinned.
    std::optional<int64_t> left_pairs;
  };
  // The `pairs` of the join's probe, the HashJoin under the RightJoin sink, summed over its parts.
  const auto pairs_of = [](const ProfileNode& root) -> std::optional<int64_t> {
    std::vector<const ProfileNode*> nodes = {&root};
    while (!nodes.empty()) {
      const ProfileNode* node = nodes.back();
      nodes.pop_back();
      if (node->name() == "HashJoin") {
        for (const ProfileMetric& metric : node->metrics()) {
          if (metric.name == "pairs") {
            return metric.value;
          }
        }
        return std::nullopt;
      }
      for (const ProfileNode* child : node->children()) {
        nodes.push_back(child);
      }
    }
    return std::nullopt;
  };
  // t holds x = 0..9; r holds 1, 1, 2, 2, 2, 4.
  const Values all_t = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
  const Values all_r = {1, 1, 2, 2, 2, 4};
  // An anti join keeps exactly the rows a semi join over the same condition drops, so the two
  // partition the preserved side: that pins its answer without a second hand-written list, which is
  // what a NULL key or an unselected row would make easy to get wrong by hand.
  const auto complement = [](const Values& preserved, const Values& kept) {
    Values out = preserved;
    for (const std::optional<int64_t>& row : kept) {
      const auto at = std::ranges::find(out, row);
      EXPECT_NE(at, out.end()) << "a semi join kept a row its input does not hold";
      if (at != out.end()) {
        out.erase(at);
      }
    }
    return out;
  };
  for (const Case& c :
       {Case{.left = scan,
             .right = scan,
             .key = x,
             .xs = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9},
             .preserved = all_t,
             .what = "t on x"},
        Case{.left = scan,
             .right = scan,
             .key = y,
             .xs = {1, 2, 4, 5, 7, 8},
             .preserved = all_t,
             .what = "t on y, whose NULLs match nothing"},
        Case{.left = scan,
             .right = scan,
             .key = x,
             .residual = y_over_x,
             .xs = {1, 2, 4, 5, 7, 8},
             .preserved = all_t,
             .what = "t on x, y > x"},
        Case{.left = scan,
             .right = scan,
             .key = y,
             .residual = y_over_x,
             .xs = {1, 2, 4, 5, 7, 8},
             .preserved = all_t,
             .what = "t on y, y > x"},
        // Nothing passes, so nothing is marked: the sink emits no row at all.
        Case{.left = scan,
             .right = scan,
             .key = x,
             .residual = x_over_y,
             .xs = {},
             .preserved = all_t,
             .what = "t on x, x > y"},
        // The build's keys repeat, so one probe row marks several build rows (the 1:N path) and
        // the marked rows are not a prefix of the build.
        Case{.left = dups,
             .right = scan,
             .key = x,
             .xs = {1, 1, 2, 2, 2, 4},
             .preserved = all_r,
             .what = "repeated keys on the left"},
        Case{.left = dups,
             .right = scan,
             .key = x,
             .residual = y_over_x,
             .xs = {1, 1, 2, 2, 2, 4},
             .preserved = all_r,
             .what = "repeated keys on the left, y > x"},
        // The probe's keys repeat, so several probe rows mark the same build row: a mark has to be
        // idempotent, which an OR is and a count would not be.
        Case{.left = scan,
             .right = dups,
             .key = x,
             .xs = {1, 2, 4},
             .preserved = all_t,
             .what = "repeated keys on the right"},
        // The right input's y is negative here, so no pair passes; read off the wrong side the
        // residual would be the left input's y over the right input's x, and every pair would.
        Case{.left = scan,
             .right = dups,
             .key = x,
             .residual = y_over_x,
             .xs = {},
             .preserved = all_t,
             .what = "repeated keys on the right, y > x"},
        // Repeated keys on both sides and residuals over the key alone: one pair stands for a
        // row's others (ADR 0022's E2c), and building on the left, a row whose pair passes marks
        // its key's whole range, the rows each other pair would have marked. Each of r's 6 rows
        // meets one pair, where every pair would be 2 * 2 + 3 * 3 + 1 * 1 = 14.
        Case{.left = dups,
             .right = dups,
             .key = x,
             .residual = x_at_least_x,
             .xs = {1, 1, 2, 2, 2, 4},
             .preserved = all_r,
             .what = "repeated keys on both sides, x >= x",
             .left_pairs = 6},
        Case{.left = dups,
             .right = dups,
             .key = x,
             .residual = x_above_x,
             .xs = {},
             .preserved = all_r,
             .what = "repeated keys on both sides, x > x",
             .left_pairs = 6}}) {
    SCOPED_TRACE(c.what);
    const auto join_of = [&](plan::JoinKind kind, plan::BuildSide build) {
      return Node(plan::JoinNode{.kind = kind,
                                 .left = c.left,
                                 .right = c.right,
                                 .keys = {plan::JoinKey{.left = c.key, .right = c.key}},
                                 .residual = c.residual == nullptr
                                                 ? std::vector<plan::ExprPtr>{}
                                                 : std::vector<plan::ExprPtr>{c.residual},
                                 .build = build,
                                 .span = {}});
    };
    // The left-sided direction is the sink of its probe pipeline, so it emits in the build's
    // JoinTable::rows() order rather than in the probe's; both are deterministic.
    const auto sorted = [](const std::shared_ptr<arrow::Table>& rows) {
      Values xs = Int64Column(*rows, 0);
      std::ranges::sort(xs);
      return xs;
    };
    const auto pool = arrow::internal::ThreadPool::Make(4);
    ASSERT_TRUE(pool.ok()) << pool.status().ToString();
    // On the calling thread, then on a pool: with an executor the parts run at once, so several
    // probe threads mark one bitmap, the scheduler's window applies and a part it reruns marks the
    // same bits twice. The answer must not notice any of that.
    for (arrow::internal::Executor* executor :
         {static_cast<arrow::internal::Executor*>(nullptr),
          static_cast<arrow::internal::Executor*>(pool->get())}) {
      for (const int64_t batch_size : {1, 3, 64}) {
        SCOPED_TRACE(std::string(executor == nullptr ? "serial" : "pooled") +
                     " batch_size=" + std::to_string(batch_size));
        const auto drain = [&](plan::JoinKind kind, plan::BuildSide build,
                               ProfileNode* profile = nullptr) {
          auto op = BuildPhysicalPlan(PlanOf(join_of(kind, build), 2), profile);
          EXPECT_TRUE(op.ok()) << op.status().ToString();
          if (!op.ok()) {
            return std::shared_ptr<arrow::Table>{};
          }
          ExecContext ctx{.pool = arrow::default_memory_pool(),
                          .batch_size = batch_size,
                          .executor = executor,
                          .threads = executor == nullptr ? 1 : 4};
          auto drained = Drain(**op, ctx);
          EXPECT_TRUE(drained.ok()) << drained.status().ToString();
          return drained.ok() ? *drained : std::shared_ptr<arrow::Table>{};
        };
        // A semi join emits the rows the marks selected, an anti join those they did not plus the
        // build rows whose keys are NULL, which no mark can reach. Both directions of both kinds
        // must agree, and the two kinds must partition the side they preserve.
        ProfileNode semi_profile;
        ProfileNode anti_profile;
        const auto semi_right = drain(plan::JoinKind::kSemi, plan::BuildSide::kRight);
        const auto semi_left = drain(plan::JoinKind::kSemi, plan::BuildSide::kLeft, &semi_profile);
        const auto anti_right = drain(plan::JoinKind::kAnti, plan::BuildSide::kRight);
        const auto anti_left = drain(plan::JoinKind::kAnti, plan::BuildSide::kLeft, &anti_profile);
        if (c.left_pairs.has_value()) {
          EXPECT_EQ(pairs_of(semi_profile), c.left_pairs);
          EXPECT_EQ(pairs_of(anti_profile), c.left_pairs);
        }
        ASSERT_NE(semi_right, nullptr);
        ASSERT_NE(semi_left, nullptr);
        ASSERT_NE(anti_right, nullptr);
        ASSERT_NE(anti_left, nullptr);
        EXPECT_EQ(sorted(semi_right), c.xs);
        EXPECT_EQ(sorted(semi_left), c.xs);
        const Values rest = complement(c.preserved, c.xs);
        EXPECT_EQ(sorted(anti_right), rest);
        EXPECT_EQ(sorted(anti_left), rest);
        EXPECT_EQ(semi_left->schema()->field(0)->name(), semi_right->schema()->field(0)->name());
        EXPECT_EQ(anti_left->schema()->field(0)->name(), anti_right->schema()->field(0)->name());
      }
    }
    // Every place a join can sit, for the new direction: the matrix exists because a join that
    // ends its pipeline is reached differently from every node above it, and a LIMIT above it is
    // the trap -- the per-part row cap belongs to PartUnionOperator, and a join that owns its own
    // scheduler passes none, so a cap must never be applied to a probe that hands on no row.
    const auto n = static_cast<int64_t>(c.xs.size());
    // The repeated-key cases return a key more than once, so a GROUP BY above them has fewer rows
    // than the join does -- unlike every case of EveryJoinKindRunsEverywhere, whose xs are
    // distinct.
    Values keys = c.xs;
    std::ranges::sort(keys);
    // Not static_cast<int64_t>: an iterator difference is already `long int` on linux-64, where
    // int64_t is that type and GCC's -Wuseless-cast fires, while on Darwin int64_t is `long long`
    // and a cast would be needed. Letting the initialisation convert is right on both.
    const int64_t groups = std::ranges::unique(keys).begin() - keys.begin();
    for (const Placement& placement :
         Placements(join_of(plan::JoinKind::kSemi, plan::BuildSide::kLeft), 2, scan)) {
      int64_t expected = n;
      if (placement.rows == Expect::kOne) {
        expected = 1;
      } else if (placement.rows == Expect::kGroups) {
        expected = groups;
      } else if (placement.rows == Expect::kLimit) {
        expected = std::min<int64_t>(n, 3);
      }
      for (const bool profiled : {false, true}) {
        ProfileNode profile;
        auto placed = BuildPhysicalPlan(PlanOf(placement.root, placement.width),
                                        profiled ? &profile : nullptr);
        ASSERT_TRUE(placed.ok()) << plan::NodeName(*placement.root) << ": "
                                 << placed.status().ToString();
        ExecContext ctx{.pool = arrow::default_memory_pool(), .batch_size = 3};
        const arrow::Result<std::shared_ptr<arrow::Table>> result = Drain(**placed, ctx);
        ASSERT_TRUE(result.ok()) << plan::NodeName(*placement.root) << ": "
                                 << result.status().ToString();
        EXPECT_EQ((*result)->num_rows(), expected) << plan::NodeName(*placement.root);
      }
    }
    // A re-run of one operator: Drain opens, drains and closes, so twice over the same operator is
    // the (re)run Operator::Open documents. Open makes the marks afresh, so a bit the first run set
    // cannot carry into the second, and the position the sink emits from starts over.
    auto op = BuildPhysicalPlan(PlanOf(join_of(plan::JoinKind::kAnti, plan::BuildSide::kLeft), 2));
    ASSERT_TRUE(op.ok()) << op.status().ToString();
    const Values rerun = complement(c.preserved, c.xs);
    for (int run = 0; run < 2; ++run) {
      ExecContext ctx{.pool = arrow::default_memory_pool(), .batch_size = 3};
      const arrow::Result<std::shared_ptr<arrow::Table>> again = Drain(**op, ctx);
      ASSERT_TRUE(again.ok()) << again.status().ToString();
      EXPECT_EQ(sorted(*again), rerun) << "run " << run;
    }
    // The plan really is the new shape, for both kinds: without this a case would pass on a
    // planner that quietly kept building on the right.
    const auto tree_of = [&](plan::JoinKind kind) {
      ProfileNode root;
      EXPECT_TRUE(BuildPhysicalPlan(PlanOf(join_of(kind, plan::BuildSide::kLeft), 2), &root).ok());
      std::string names;
      const auto walk = [&names](const ProfileNode& node, auto&& self) -> void {
        names += node.name() + "/";
        for (const auto& child : node.children()) {
          self(*child, self);
        }
      };
      walk(root, walk);
      return names;
    };
    const std::string names = tree_of(plan::JoinKind::kSemi);
    EXPECT_EQ(tree_of(plan::JoinKind::kAnti), names) << "both kinds take the same operators";
    // The sink on top, its probe pipeline as child 0 and its own build as child 1 -- the build the
    // operator above it prepares before it opens. Without this the case would pass just as well on
    // a planner that quietly kept building on the right.
    EXPECT_EQ(names, "RightJoin/HashJoin/Scan/HashBuild/Scan/");
  }
}

// Alike candidates raise E2b's errors on either side. l holds x 1, 1, 2; r holds (x, big) (1, 3),
// (2, 2^62) and (2, 1). l.x * r.big > 0 overflows on the pair of l.x 2 and r.big 2^62:
// - built on the left, the residual reads only the build's key l.x, so its candidates are alike;
// - built on the right, it reads r.big, a build column that is no key, and meets every pair.
// Both raise the overflow, at every batch size, serial and pooled. r.big < 2 first leaves the one
// pair of r.big 1, which passes, and both sides agree: semi keeps l's row of x 2, anti its two rows
// of x 1.
TEST_F(PhysicalPlannerTest, AlikeResidualsRaiseTheSameErrorsOnEitherSide) {
  const auto schema =
      arrow::schema({arrow::field("x", arrow::int64()), arrow::field("big", arrow::int64())});
  const auto table = [&schema](const std::vector<std::optional<int64_t>>& x,
                               const std::vector<std::optional<int64_t>>& big) {
    const auto rows = static_cast<int64_t>(x.size());
    return std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{arrow::RecordBatch::Make(
                                                     schema, rows, {Int64s(x), Int64s(big)})});
  };
  const auto l = Node(
      plan::ScanNode{.table = table({1, 1, 2}, {0, 0, 0}), .table_name = "l", .fields = {0, 1}});
  const auto r = Node(plan::ScanNode{
      .table = table({1, 2, 2}, {3, kTwoTo62, 1}), .table_name = "r", .fields = {0, 1}});
  const auto column = [](int index) {
    return std::make_shared<const plan::Expr>(
        plan::Expr{.node = plan::ColumnExpr{.index = index}, .type = LogicalType::kBigInt});
  };
  // `operand <op> value` over the join's columns: l's x and big, then r's.
  const auto condition = [](plan::ExprPtr operand, plan::CompareOp op, int64_t value) {
    return std::make_shared<const plan::Expr>(plan::Expr{
        .node = plan::PredicateExpr{.predicate = testing::Compare(
                                        Column(0, "o", LogicalType::kBigInt), op, BigInt(value)),
                                    .operands = {std::move(operand)}},
        .type = LogicalType::kBoolean});
  };
  const plan::ExprPtr product =
      condition(std::make_shared<const plan::Expr>(plan::Expr{
                    .node =
                        plan::ArithExpr{
                            .op = plan::ArithOp::kMultiply, .left = column(0), .right = column(3)},
                    .type = LogicalType::kBigInt}),
                plan::CompareOp::kGt, 0);
  const plan::ExprPtr small = condition(column(3), plan::CompareOp::kLt, 2);
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto pool = arrow::internal::ThreadPool::Make(4);
  ASSERT_TRUE(pool.ok()) << pool.status().ToString();
  for (arrow::internal::Executor* executor :
       {static_cast<arrow::internal::Executor*>(nullptr),
        static_cast<arrow::internal::Executor*>(pool->get())}) {
    for (const plan::JoinKind kind : {plan::JoinKind::kSemi, plan::JoinKind::kAnti}) {
      for (const plan::BuildSide build : {plan::BuildSide::kLeft, plan::BuildSide::kRight}) {
        for (const int64_t batch_size : {1, 3, 64}) {
          SCOPED_TRACE(
              std::string(plan::ToString(kind)) +
              (build == plan::BuildSide::kLeft ? ", built on the left" : ", on the right") +
              (executor == nullptr ? ", serial" : ", pooled") +
              ", batch_size=" + std::to_string(batch_size));
          const auto run = [&](std::vector<plan::ExprPtr> residual) {
            const auto join = Node(plan::JoinNode{.kind = kind,
                                                  .left = l,
                                                  .right = r,
                                                  .keys = {plan::JoinKey{.left = x, .right = x}},
                                                  .residual = std::move(residual),
                                                  .build = build,
                                                  .span = {}});
            auto op = BuildPhysicalPlan(PlanOf(join, 2));
            EXPECT_TRUE(op.ok()) << op.status().ToString();
            ExecContext ctx{.pool = arrow::default_memory_pool(),
                            .batch_size = batch_size,
                            .executor = executor,
                            .threads = executor == nullptr ? 1 : 4};
            return op.ok() ? Drain(**op, ctx)
                           : arrow::Result<std::shared_ptr<arrow::Table>>(op.status());
          };
          const auto overflow = run({product});
          EXPECT_TRUE(overflow.status().IsExecutionError()) << overflow.status().ToString();
          const auto narrowed = run({small, product});
          ASSERT_TRUE(narrowed.ok()) << narrowed.status().ToString();
          std::vector<std::optional<int64_t>> xs = Int64Column(**narrowed, 0);
          std::ranges::sort(xs);
          const std::vector<std::optional<int64_t>> expected =
              kind == plan::JoinKind::kSemi ? std::vector<std::optional<int64_t>>{2}
                                            : std::vector<std::optional<int64_t>>{1, 1};
          EXPECT_EQ(xs, expected);
        }
      }
    }
  }
}

// A join that emits its build rows needs a part pipeline under its probe, because the sink that
// emits them is the sink of that pipeline. Where there is none the build side -- a performance
// choice, never a semantic one -- goes back to the right input, so the join still runs and still
// answers. A Sort under the probe is the shape: it ends the chain.
TEST_F(PhysicalPlannerTest, ASemiJoinWithoutAProbePipelineBuildsOnItsRightInputInstead) {
  const auto table = Table(/*split=*/true);
  const auto scan = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1}});
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto sorted = Node(plan::SortNode{.input = scan, .keys = {plan::SortKey{.column = x}}});
  const auto join_of = [&](const plan::LogicalNodePtr& right, plan::BuildSide build) {
    return Node(plan::JoinNode{.kind = plan::JoinKind::kSemi,
                               .left = scan,
                               .right = right,
                               .keys = {plan::JoinKey{.left = x, .right = x}},
                               .residual = {},
                               .build = build,
                               .span = {}});
  };
  using Values = std::vector<std::optional<int64_t>>;
  const Values all = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
  const auto rows = Run(PlanOf(join_of(sorted, plan::BuildSide::kLeft), 2));
  ASSERT_NE(rows, nullptr);
  Values xs = Int64Column(*rows, 0);
  std::ranges::sort(xs);
  EXPECT_EQ(xs, all);

  const auto tree = [](const plan::LogicalPlan& plan) {
    ProfileNode root;
    EXPECT_TRUE(BuildPhysicalPlan(plan, &root).ok());
    std::string names;
    const auto walk = [&names](const ProfileNode& node, auto&& self) -> void {
      names += node.name() + "/";
      for (const auto& child : node.children()) {
        self(*child, self);
      }
    };
    walk(root, walk);
    return names;
  };
  // The operator tree says what it really ran, and the profile's detail names the side with it:
  // the probe is the left input now, so it is a part pipeline again and the join runs inside one.
  EXPECT_EQ(tree(PlanOf(join_of(sorted, plan::BuildSide::kLeft), 2)),
            "PartUnion/HashJoin/Scan/HashBuild/Sort/PartUnion/Scan/");
  // With a part pipeline under the probe the same plan takes the sink: the fallback is about the
  // shape below the join, not about the kind or the side.
  EXPECT_EQ(tree(PlanOf(join_of(scan, plan::BuildSide::kLeft), 2)),
            "RightJoin/HashJoin/Scan/HashBuild/Scan/");
}

TEST_F(PhysicalPlannerTest, TraceExplainsWhereTheChosenLeftBuildWasReversed) {
  struct Reversals final : plan::PlannerTraceSink {
    std::vector<plan::TraceEvent> events;
    std::vector<std::string_view> refusals;
    std::string_view kept;
    void OnEvent(const plan::TraceEvent& event) override {
      if (event.phase == "physical" && event.rule == "build_right") {
        events.push_back(event);
      }
      if (event.phase == "physical" && event.rule == "keep_build") {
        kept = event.reason;
      }
      if (event.phase == "physical" && event.rule == "guard_refusal") {
        refusals.push_back(event.reason);
      }
    }
  };
  const auto scan = Node(plan::ScanNode{.table = Table(true), .fields = {0, 1}});
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto sorted = Node(plan::SortNode{.input = scan, .keys = {plan::SortKey{.column = x}}});
  for (const std::string_view reason :
       {"no_probe_pipeline", "early_stop", "keyless_left", "kept"}) {
    SCOPED_TRACE(reason);
    plan::JoinNode join{.kind = plan::JoinKind::kLeft,
                        .left = scan,
                        .right = reason == "no_probe_pipeline" ? sorted : scan,
                        .build = plan::BuildSide::kLeft};
    if (reason != "keyless_left") {
      join.keys.push_back({.left = x, .right = x});
    }
    const auto original = Node(std::move(join));
    const auto root =
        reason == "early_stop" ? Node(plan::LimitNode{.input = original, .limit = 1}) : original;
    Reversals sink;
    plan::PlannerTrace trace(sink);
    trace.Start();
    const auto id = trace.NodeId(original);
    const auto physical = BuildPhysicalPlan(PlanOf(root, 4), nullptr, &trace);
    trace.Finish(physical.ok());
    ASSERT_TRUE(physical.ok()) << physical.status();
    EXPECT_EQ(sink.refusals,
              (std::vector<std::string_view>{"no_deferred_dimension", "no_combined_producer",
                                             "no_joined_input"}));
    if (reason == "kept") {
      EXPECT_EQ(sink.kept, "probe_pipeline");
      EXPECT_TRUE(sink.events.empty());
      continue;
    }
    ASSERT_EQ(sink.events.size(), 1U);
    const auto& event = sink.events.front();
    EXPECT_EQ(event.reason, reason);
    EXPECT_EQ(event.node_id, id);
    const auto replacement =
        std::ranges::find(event.evidence, "replacement_id", &plan::TraceNumber::key);
    ASSERT_NE(replacement, event.evidence.end());
    EXPECT_GT(replacement->value, 0);
    EXPECT_NE(replacement->value, Narrow<int64_t>(id));
  }
}

TEST_F(PhysicalPlannerTest, LiveJoinPreparationShowsTheRealBuildBeforeConstructingOperators) {
  const auto table = Table(true);
  const auto scan = Node(plan::ScanNode{.table = table, .fields = {0, 1}});
  const auto query = PlanOf(Node(plan::JoinNode{.kind = plan::JoinKind::kLeft,
                                                .left = scan,
                                                .right = scan,
                                                .build = plan::BuildSide::kLeft}),
                            4);
  struct Preview final : plan::PlannerTraceSink, plan::PlanningObserver {
    int next = 2;
    int stop = 0;
    void OnEvent(const plan::TraceEvent& /*event*/) override {}
    bool Pause(const plan::TraceEvent& step, const plan::LogicalNodePtr& root) override {
      EXPECT_EQ(step.phase, "physical");
      EXPECT_EQ(step.step, next++);
      EXPECT_EQ(step.attempt_id, 1U);
      EXPECT_TRUE(step.duration_ns.has_value());
      EXPECT_EQ(step.outcome,
                step.step == 4 ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kSkipped);
      const auto* join = std::get_if<plan::JoinNode>(root.get());
      EXPECT_NE(join, nullptr);
      if (join != nullptr) {
        EXPECT_EQ(join->build, step.step < 4 ? plan::BuildSide::kLeft : plan::BuildSide::kRight);
      }
      return step.step != stop;
    }
  };
  for (const int stop : {2, 3, 4, 5, 0}) {
    SCOPED_TRACE(stop);
    Preview preview;
    preview.stop = stop;
    plan::PlannerTrace trace(preview, {.max_events = 1}, &preview);
    trace.Start();
    trace.BeginAttempt();
    ProfileNode profile;
    const auto physical = BuildPhysicalPlan(query, &profile, &trace);
    trace.Finish(physical.ok());
    EXPECT_EQ(preview.next, stop == 0 ? 6 : stop + 1);
    if (stop == 0) {
      EXPECT_TRUE(physical.ok()) << physical.status();
    } else {
      EXPECT_TRUE(physical.status().IsCancelled()) << physical.status();
      EXPECT_TRUE(profile.name().empty());
    }
  }
  EXPECT_EQ(table->scans(), 0);
  EXPECT_TRUE(table->scanned_parts().empty());
}

TEST_F(PhysicalPlannerTest, FilteredPhysicalRewriteDoesNotConsumeTraceIdentities) {
  const auto scan = Node(plan::ScanNode{.table = Table(true), .fields = {0, 1}});
  const auto join = Node(plan::JoinNode{
      .kind = plan::JoinKind::kLeft, .left = scan, .right = scan, .build = plan::BuildSide::kLeft});
  const auto query = PlanOf(join, 4);
  struct Sink final : plan::PlannerTraceSink {
    std::string_view finish;
    void OnEvent(const plan::TraceEvent& event) override {
      if (event.rule == "finish") {
        finish = event.reason;
      }
    }
  } sink;
  // The keyless join reverses its build. Neither the old nor the replacement
  // identity is needed to report which side the resulting operator builds.
  plan::PlannerTrace trace(sink, {.max_events = 1, .rule = "join_build"});
  trace.Start();
  ProfileNode profile(true, trace.selected_rule());
  const auto physical = BuildPhysicalPlan(query, &profile, &trace);
  ASSERT_TRUE(physical.ok()) << physical.status();
  EXPECT_EQ(profile.choices()->build_side, "right");
  EXPECT_EQ(trace.OwnerId(profile.choices()->logical), 0U);
  EXPECT_EQ(trace.NodeId(scan), 1U);
  trace.Finish(true);
  EXPECT_EQ(sink.finish, "completed");

  ProfileNode rebuilt(true, "build_right");
  const auto replay = BuildPhysicalPlan(query, &rebuilt);
  ASSERT_TRUE(replay.ok()) << replay.status();
  EXPECT_NE(PhysicalDecision(rebuilt, "build_right", "keyless_left"), nullptr);
  EXPECT_TRUE(rebuilt.choices()->build_side.empty());
}

TEST_F(PhysicalPlannerTest, FiltersCompletedProbeGroupsBeforeAnInnerJoin) {
  const auto facts = Node(plan::ScanNode{
      .table = Table(true), .fields = {0, 1}, .ids = {plan::ColumnId{1}, plan::ColumnId{2}}});
  const auto labels = Node(plan::ScanNode{
      .table = Repeated(), .fields = {0, 1}, .ids = {plan::ColumnId{3}, plan::ColumnId{4}}});
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto y = Column(1, "y", LogicalType::kBigInt);
  const auto groups = Node(plan::GroupAggregateNode{
      .input = facts, .keys = {x, y}, .key_ids = {plan::ColumnId{5}, plan::ColumnId{6}}});
  for (const bool build_left : {false, true}) {
    SCOPED_TRACE(build_left);
    const plan::JoinNode join{
        .kind = plan::JoinKind::kInner,
        .left = build_left ? labels : groups,
        .right = build_left ? groups : labels,
        .keys = {{.left = x, .right = x}},
        .build = build_left ? plan::BuildSide::kLeft : plan::BuildSide::kRight};
    auto probe_y = y;
    probe_y.id = plan::ColumnId{6};
    probe_y.index = build_left ? 3 : 1;
    auto build_y = y;
    build_y.id = plan::ColumnId{4};
    build_y.index = build_left ? 1 : 3;
    const auto keep = testing::Compare(probe_y, plan::CompareOp::kEq, BigInt(20));
    const auto plan_of = [&](const plan::JoinNode& input, std::vector<plan::Predicate> predicates) {
      return PlanOf(
          Node(plan::FilterNode{.input = Node(input), .predicates = std::move(predicates)}), 4);
    };
    const auto plan = plan_of(join, {keep});
    ProfileNode profile;
    auto op = BuildPhysicalPlan(plan, &profile);
    ASSERT_TRUE(op.ok()) << op.status();
    ASSERT_EQ(profile.name(), "HashJoin");
    ASSERT_EQ(profile.children().size(), 2U);
    const auto* filter = profile.children()[0];
    ASSERT_EQ(filter->name(), "Filter");
    ASSERT_EQ(filter->children().size(), 1U);
    EXPECT_EQ(filter->children()[0]->name(), "PartGroupAggregate");
    ExecContext ctx{.pool = arrow::default_memory_pool()};
    const auto rows = Drain(**op, ctx);
    ASSERT_TRUE(rows.ok()) << rows.status();
    EXPECT_EQ(filter->rows(), 1);
    EXPECT_EQ(Int64Column(**rows, probe_y.index),
              (std::vector<std::optional<int64_t>>{20, 20, 20}));
    EXPECT_EQ(Int64Column(**rows, build_y.index),
              (std::vector<std::optional<int64_t>>{-2, -2, -2}));

    const auto stays_above = [&](const plan::JoinNode& input,
                                 std::vector<plan::Predicate> predicates) {
      ProfileNode root;
      const auto query = BuildPhysicalPlan(plan_of(input, std::move(predicates)), &root);
      ASSERT_TRUE(query.ok()) << query.status();
      EXPECT_EQ(root.name(), "Filter");
    };
    // A mixed filter reads build values. A stale id/slot pair must not be rebound to the probe.
    const auto on_build = testing::Compare(build_y, plan::CompareOp::kEq, BigInt(-2));
    stays_above(join, {on_build});
    stays_above(join, {keep, on_build});
    build_y.id = probe_y.id;
    stays_above(join, {testing::Compare(build_y, plan::CompareOp::kEq, BigInt(-2))});
    if (!build_left) {
      auto outer = join;
      outer.kind = plan::JoinKind::kLeft;
      stays_above(outer, {keep});
    }
    auto guarded = join;
    guarded.residual.push_back(std::make_shared<const plan::Expr>(plan::Expr{
        .node =
            plan::PredicateExpr{
                .predicate = testing::Compare(x, plan::CompareOp::kGt, BigInt(0)),
                .operands = {std::make_shared<const plan::Expr>(plan::Expr{
                    .node = plan::ColumnExpr{.index = 0}, .type = LogicalType::kBigInt})}},
        .type = LogicalType::kBoolean}));
    stays_above(guarded, {keep});
  }
}

TEST_F(PhysicalPlannerTest, ComparesDecimalSumAndCountOnCompletedProbeGroups) {
  const auto amount = LogicalType::Decimal(8, 2);
  const auto total = LogicalType::Decimal(38, 2);
  const auto schema = arrow::schema(
      {arrow::field("x", arrow::int64()), arrow::field("amount", plan::ToArrow(amount))});
  const auto batch = arrow::RecordBatch::Make(
      schema, 7,
      {Int64s({1, 1, 2, 2, 3, 4, 4}),
       testing::Decimals(amount, {"50", "50", "50", "51", "101", std::nullopt, std::nullopt})});
  const auto facts = Node(plan::ScanNode{
      .table = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}),
      .fields = {0, 1},
      .ids = {plan::ColumnId{1}, plan::ColumnId{2}}});
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto groups = Node(plan::GroupAggregateNode{
      .input = facts,
      .keys = {x},
      .key_ids = {plan::ColumnId{3}},
      .aggregates = {{.kind = plan::AggKind::kSum,
                      .arg = Column(1, "amount", amount),
                      .type = total,
                      .id = plan::ColumnId{4}},
                     {.kind = plan::AggKind::kCountStar, .id = plan::ColumnId{5}}}});
  const auto label_schema = arrow::schema({arrow::field("x", arrow::int64())});
  const auto label_rows = arrow::RecordBatch::Make(label_schema, 6, {Int64s({1, 2, 2, 2, 3, 4})});
  const auto labels = Node(plan::ScanNode{
      .table = std::make_shared<MemoryTable>(label_schema, arrow::RecordBatchVector{label_rows}),
      .fields = {0},
      .ids = {plan::ColumnId{6}}});
  for (const bool build_left : {false, true}) {
    SCOPED_TRACE(build_left);
    const auto join = Node(
        plan::JoinNode{.kind = plan::JoinKind::kInner,
                       .left = build_left ? labels : groups,
                       .right = build_left ? groups : labels,
                       .keys = {{.left = x, .right = x}},
                       .build = build_left ? plan::BuildSide::kLeft : plan::BuildSide::kRight});
    const int offset = build_left ? 1 : 0;
    auto sum = Column(offset + 1, "total", total);
    sum.id = plan::ColumnId{4};
    auto count = Column(offset + 2, "n", LogicalType::kBigInt);
    count.id = plan::ColumnId{5};
    const auto keep_sum = testing::Compare(sum, plan::CompareOp::kGt,
                                           plan::Constant{.type = total, .value = Int128{100}});
    const auto keep_count = testing::Compare(count, plan::CompareOp::kGe, BigInt(2));
    const auto filtered =
        Node(plan::FilterNode{.input = join, .predicates = {keep_sum, keep_count}});
    ProfileNode profile;
    auto op = BuildPhysicalPlan(PlanOf(filtered, 4), &profile);
    ASSERT_TRUE(op.ok()) << op.status();
    ASSERT_EQ(profile.name(), "HashJoin");
    ASSERT_EQ(profile.children().size(), 2U);
    const auto* probe = profile.children()[0];
    ASSERT_EQ(probe->name(), "Filter");
    ASSERT_EQ(probe->children().size(), 1U);
    EXPECT_EQ(probe->children()[0]->name(), "PartGroupAggregate");
    ExecContext ctx{.pool = arrow::default_memory_pool()};
    const auto result = Drain(**op, ctx);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(probe->rows(), 1);
    EXPECT_EQ(Int64Column(**result, offset), (std::vector<std::optional<int64_t>>{2, 2, 2}));
  }
}

TEST_F(PhysicalPlannerTest, GroupedProbeRequiresBoundTypesAndIdsForEveryConjunct) {
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto scan = Node(plan::ScanNode{.table = Table(), .fields = {0}});
  const plan::ColumnId key_id{1};
  const plan::ColumnId count_id{2};
  const auto group = Node(plan::GroupAggregateNode{
      .input = scan,
      .keys = {x},
      .key_ids = {key_id},
      .aggregates = {{.kind = plan::AggKind::kCountStar, .id = count_id}}});
  const auto join = Node(plan::JoinNode{.kind = plan::JoinKind::kInner,
                                        .left = group,
                                        .right = scan,
                                        .keys = {{.left = x, .right = x}}});
  const auto decimal = LogicalType::Decimal(8, 2);
  const plan::Constant decimal_limit{.type = decimal, .value = Int128{100}};
  const auto threshold = BigInt(1);
  const plan::BoundColumn count{.index = 1, .id = count_id};
  const auto positive = testing::Compare(count, plan::CompareOp::kGt, BigInt(0));
  struct Case {
    std::string_view name;
    plan::BoundColumn column;
    plan::CompareOp op;
    plan::Constant constant;
    bool moves;
  };
  using enum plan::CompareOp;
  const std::vector<Case> cases{
      {.name = "count range", .column = count, .op = kGt, .constant = threshold, .moves = true},
      {.name = "key equality",
       .column = {.index = 0, .id = key_id},
       .op = kEq,
       .constant = threshold,
       .moves = true},
      {.name = "count described as decimal",
       .column = {.index = 1, .id = count_id, .type = decimal},
       .op = kGt,
       .constant = decimal_limit,
       .moves = false},
      {.name = "decimal literal on count",
       .column = count,
       .op = kGt,
       .constant = decimal_limit,
       .moves = false},
      {.name = "count without id",
       .column = {.index = 1},
       .op = kGt,
       .constant = threshold,
       .moves = false},
      {.name = "key range",
       .column = {.index = 0, .id = key_id},
       .op = kGt,
       .constant = threshold,
       .moves = false},
      {.name = "key described as date",
       .column = {.index = 0, .id = key_id, .type = LogicalType::kDate},
       .op = kEq,
       .constant = {.type = LogicalType::kDate, .value = Int128{1}},
       .moves = false}};
  for (const Case& test : cases) {
    SCOPED_TRACE(test.name);
    const auto second = testing::Compare(test.column, test.op, test.constant);
    const auto query =
        PlanOf(Node(plan::FilterNode{.input = join, .predicates = {positive, second}}), 3);
    ProfileNode profile(true);
    const auto op = BuildPhysicalPlan(query, &profile);
    ASSERT_TRUE(op.ok()) << op.status();
    EXPECT_EQ(profile.name(), test.moves ? "HashJoin" : "Filter");
    std::string_view reason = "movable";
    if (!test.moves) {
      reason = "aggregate_type";
      if (test.column.id == key_id) {
        reason = "group_key_comparison";
      } else if (test.column.id == plan::kNoColumnId) {
        reason = "comparison_shape";
      }
    }
    const auto* event = PhysicalDecision(profile, "filter_grouped_probe", reason);
    ASSERT_NE(event, nullptr);
    EXPECT_EQ(event->outcome,
              test.moves ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected);
    EXPECT_EQ(Evidence(*event, "predicates"), 2);
  }
}

TEST_F(PhysicalPlannerTest, ReassociatedAntiPreparesDimensionBeforeReturns) {
  for (const bool dimension_on_left : {false, true}) {
    for (const bool empty_dimension : {false, true}) {
      SCOPED_TRACE(dimension_on_left);
      SCOPED_TRACE(empty_dimension);
      const auto sales = Table(true);
      const auto dim = Table(true);
      const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
      const auto returns =
          std::make_shared<MemoryTable>(schema,
                                        arrow::RecordBatchVector{arrow::RecordBatch::Make(
                                            schema, 3, {Int64s({10, 10, std::nullopt})})},
                                        /*split=*/true);
      if (empty_dimension) {
        returns->FailPart(0);
      }
      const auto s = Node(plan::ScanNode{.table = sales, .fields = {0, 1}});
      auto d = Node(plan::ScanNode{.table = dim, .fields = {0, 1}});
      if (empty_dimension) {
        // 45 falls inside a part's footer range, but is absent from the rows.
        d = Node(
            plan::FilterNode{.input = d,
                             .predicates = {testing::Compare(Column(1, "y", LogicalType::kBigInt),
                                                             plan::CompareOp::kEq, BigInt(45))}});
      }
      const auto id = Column(0, "x", LogicalType::kBigInt);
      const auto inner = Node(plan::JoinNode{
          .left = dimension_on_left ? d : s,
          .right = dimension_on_left ? s : d,
          .keys = {{.left = id, .right = id}},
          .build = dimension_on_left ? plan::BuildSide::kLeft : plan::BuildSide::kRight});
      const auto key = Column(dimension_on_left ? 3 : 1, "y", LogicalType::kBigInt);
      const auto anti = Node(
          plan::JoinNode{.kind = plan::JoinKind::kAnti,
                         .left = inner,
                         .right = Node(plan::ScanNode{.table = returns, .fields = {0}}),
                         .keys = {{.left = key, .right = Column(0, "k", LogicalType::kBigInt)}},
                         .prepare_probe_build_first = true});
      ProfileNode profile(true);
      const auto op = BuildPhysicalPlan(PlanOf(anti, 4), &profile);
      ASSERT_TRUE(op.ok()) << op.status();
      const auto* order = PhysicalDecision(profile, "build_order", "probe_first");
      ASSERT_NE(order, nullptr);
      EXPECT_EQ(Evidence(*order, "build"), 0);
      EXPECT_EQ(Evidence(*order, "requires"), 1);
      const auto rows = Run(PlanOf(anti, 4));
      ASSERT_NE(rows, nullptr);
      if (empty_dimension) {
        EXPECT_EQ(rows->num_rows(), 0);
        EXPECT_FALSE(dim->scanned_parts().empty());
        EXPECT_TRUE(returns->scanned_parts().empty());
      } else {
        auto keys = Int64Column(*rows, key.index);
        std::ranges::sort(keys);
        EXPECT_EQ(keys,
                  (std::vector<std::optional<int64_t>>{std::nullopt, std::nullopt, std::nullopt,
                                                       std::nullopt, 20, 40, 50, 70, 80}));
      }
    }
  }
}

TEST_F(PhysicalPlannerTest, AnEmptyBuildPreservesErrorsFromInvalidGroupedProbeConstants) {
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto scan = Node(plan::ScanNode{.table = Table(), .fields = {0}});
  const auto groups = Node(plan::GroupAggregateNode{
      .input = scan,
      .keys = {x},
      .key_ids = {plan::ColumnId{1}},
      .aggregates = {{.kind = plan::AggKind::kCountStar, .id = plan::ColumnId{2}}}});
  const auto empty = Node(plan::LimitNode{.input = scan, .limit = 0});
  const auto join = Node(plan::JoinNode{.kind = plan::JoinKind::kInner,
                                        .left = groups,
                                        .right = empty,
                                        .keys = {{.left = x, .right = x}}});
  auto key = x;
  key.id = plan::ColumnId{1};
  auto count = Column(1, "n", LogicalType::kBigInt);
  count.id = plan::ColumnId{2};
  const auto positive = testing::Compare(count, plan::CompareOp::kGt, BigInt(0));
  const plan::Constant too_big{.type = LogicalType::kBigInt, .value = Int128{kTwoTo62} * 2};
  for (const auto& column : {key, count}) {
    const auto invalid = testing::Compare(column, plan::CompareOp::kEq, too_big);
    const auto query =
        PlanOf(Node(plan::FilterNode{.input = join, .predicates = {positive, invalid}}), 3);
    ProfileNode profile;
    auto op = BuildPhysicalPlan(query, &profile);
    ASSERT_TRUE(op.ok()) << op.status();
    EXPECT_EQ(profile.name(), "Filter");
    ExecContext ctx{.pool = arrow::default_memory_pool()};
    const auto result = Drain(**op, ctx);
    EXPECT_TRUE(result.status().IsInvalid()) << result.status();
    EXPECT_TRUE(result.status().message().contains("outside the range of BIGINT"))
        << result.status();
  }
}

TEST_F(PhysicalPlannerTest, RebaseSkipsUnnamedColumnsOfTheJoinBuild) {
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto events = Node(plan::ScanNode{.table = Repeated(), .fields = {0}});
  const auto groups = Node(plan::GroupAggregateNode{
      .input = events,
      .keys = {x},
      .key_ids = {plan::ColumnId{1}},
      .aggregates = {{.kind = plan::AggKind::kCountStar, .id = plan::ColumnId{2}}}});
  const auto labels = Node(plan::ScanNode{.table = Table(), .fields = {0, 1}});
  const auto join = Node(plan::JoinNode{.kind = plan::JoinKind::kInner,
                                        .left = labels,
                                        .right = groups,
                                        .keys = {{.left = x, .right = x}},
                                        .build = plan::BuildSide::kLeft});
  for (const int slot : {1, 3}) {
    // Slot 1 physically reads the build's y; slot 3 reads the count of the matching group.
    auto count = Column(slot, "n", LogicalType::kBigInt);
    count.id = plan::ColumnId{2};
    const auto query =
        PlanOf(Node(plan::FilterNode{
                   .input = join,
                   .predicates = {testing::Compare(count, plan::CompareOp::kGt, BigInt(2))}}),
               4);
    ProfileNode profile;
    auto op = BuildPhysicalPlan(query, &profile);
    ASSERT_TRUE(op.ok()) << op.status();
    EXPECT_EQ(profile.name(), slot == 3 ? "HashJoin" : "Filter");
    ExecContext ctx{.pool = arrow::default_memory_pool()};
    const auto rows = Drain(**op, ctx);
    ASSERT_TRUE(rows.ok()) << rows.status();
    EXPECT_EQ((*rows)->num_rows(), slot == 3 ? 1 : 3);
  }
}

TEST_F(PhysicalPlannerTest, AnUpperFilterEvaluatesMaskedGroupsAcrossStreamingOperators) {
  // The upper raw-plan comparison casts label to DOUBLE. One discarded group's label fails
  // conversion whenever an intervening operator passes the lower filter's mask through.
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto events =
      Node(plan::ScanNode{.table = Repeated(), .fields = {0}, .ids = {plan::ColumnId{1}}});
  // Sort coalesces the three tiny parts so both matching groups arrive in the same batch.
  const auto sorted = Node(plan::SortNode{.input = events, .keys = {{.column = x}}});
  const auto groups = Node(plan::GroupAggregateNode{
      .input = sorted,
      .keys = {x},
      .key_ids = {plan::ColumnId{2}},
      .aggregates = {{.kind = plan::AggKind::kCountStar, .id = plan::ColumnId{3}}}});
  const auto schema =
      arrow::schema({arrow::field("x", arrow::int64()), arrow::field("label", arrow::binary()),
                     arrow::field("limit", arrow::float64())});
  const auto batch =
      arrow::RecordBatch::Make(schema, 2,
                               {Int64s({1, 2}), testing::Strings({"bad", "2"}),
                                testing::ArrayOf<arrow::DoubleBuilder>(
                                    arrow::float64(), std::vector<std::optional<double>>{1, 1})});
  const auto labels = Node(plan::ScanNode{
      .table = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}),
      .fields = {0, 1, 2},
      .ids = {plan::ColumnId{4}, plan::ColumnId{5}, plan::ColumnId{6}}});
  const auto join = Node(plan::JoinNode{.kind = plan::JoinKind::kInner,
                                        .left = groups,
                                        .right = labels,
                                        .keys = {{.left = x, .right = x}}});
  auto count = Column(1, "n", LogicalType::kBigInt);
  count.id = plan::ColumnId{3};
  const auto selected = Node(plan::FilterNode{
      .input = join, .predicates = {testing::Compare(count, plan::CompareOp::kGt, BigInt(2))}});
  const plan::Predicate compare{.kind = plan::Predicate::Kind::kCompareColumns,
                                .column = Column(3, "label", LogicalType::kVarchar),
                                .other = Column(4, "limit", LogicalType::kDouble),
                                .op = plan::CompareOp::kGt};
  const auto limited = Node(plan::LimitNode{.input = selected, .limit = 100});
  const auto unioned =
      Node(plan::UnionAllNode{.inputs = {selected},
                              .columns = {{x, count, Column(2, "x", LogicalType::kBigInt),
                                           *compare.column, *compare.other}}});
  const auto semi = Node(plan::JoinNode{.kind = plan::JoinKind::kSemi,
                                        .left = selected,
                                        .right = labels,
                                        .keys = {{.left = x, .right = x}}});
  const auto padded = Node(plan::JoinNode{.kind = plan::JoinKind::kLeft,
                                          .left = selected,
                                          .right = labels,
                                          .keys = {{.left = x, .right = x}}});
  for (const auto& input : {selected, limited, unioned, semi, padded}) {
    SCOPED_TRACE(plan::NodeName(*input));
    const auto query = PlanOf(Node(plan::FilterNode{.input = input, .predicates = {compare}}),
                              input == padded ? 8 : 5);
    ProfileNode profile;
    auto op = BuildPhysicalPlan(query, &profile);
    ASSERT_TRUE(op.ok()) << op.status();
    ASSERT_EQ(profile.name(), "Filter");
    ExecContext ctx{.pool = arrow::default_memory_pool()};
    const auto rows = Drain(**op, ctx);
    EXPECT_FALSE(rows.ok());
    EXPECT_TRUE(rows.status().message().contains("bad")) << rows.status();
  }
}

TEST_F(PhysicalPlannerTest, ALimitKeepsTheFirstBatchSeenByACheckedCastAfterTheJoin) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto scan = [&](const std::vector<std::optional<int64_t>>& keys,
                        const std::vector<std::optional<int64_t>>& values) {
    const auto batch = arrow::RecordBatch::Make(schema, static_cast<int64_t>(keys.size()),
                                                {Int64s(keys), Int64s(values)});
    return Node(plan::ScanNode{
        .table = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}),
        .fields = {0, 1}});
  };
  const auto k = Column(0, "k", LogicalType::kBigInt);
  const auto v = Column(1, "v", LogicalType::kBigInt);
  // The ordinal sort makes one serial group table. The first input batch introduces keys
  // 1, 2, 3 in order. Their counts are 2, 1, 2.
  const auto ordered = Node(
      plan::SortNode{.input = scan({1, 2, 3, 1, 3}, {1, 2, 3, 4, 5}), .keys = {{.column = v}}});
  const auto group = Node(plan::GroupAggregateNode{
      .input = ordered,
      .keys = {k},
      .key_ids = {plan::ColumnId{1}},
      .aggregates = {{.kind = plan::AggKind::kCountStar, .id = plan::ColumnId{2}}}});
  // The duplicate build key fills the three-row window with matches for 1, 2, 2.
  // Removing group 2 before the join would let the invalid value for key 3 into that window.
  const auto join = Node(plan::JoinNode{.kind = plan::JoinKind::kInner,
                                        .left = group,
                                        .right = scan({1, 2, 2, 3}, {7, 0, 0, 40'000}),
                                        .keys = {{.left = k, .right = k}}});
  auto count = Column(1, "n", LogicalType::kBigInt);
  count.id = plan::ColumnId{2};
  const auto chosen = Node(plan::FilterNode{
      .input = join, .predicates = {testing::Compare(count, plan::CompareOp::kGt, BigInt(1))}});
  const auto project = Node(plan::ProjectNode{.input = chosen,
                                              .columns = {Column(3, "v", LogicalType::kBigInt)},
                                              .ids = {plan::ColumnId{3}}});
  const auto value = std::make_shared<const plan::Expr>(plan::Expr{
      .node = plan::ColumnExpr{.index = 0, .id = plan::ColumnId{3}}, .type = LogicalType::kBigInt});
  const auto cast = std::make_shared<const plan::Expr>(
      plan::Expr{.node = plan::CastExpr{.operand = value}, .type = LogicalType::kSmallInt});
  const auto compute =
      Node(plan::ComputeNode{.input = project, .exprs = {cast}, .ids = {plan::ColumnId{4}}});
  const auto limited = Node(plan::LimitNode{.input = compute, .limit = 1});
  // Check that this fixture distinguishes the two placements even under the same LIMIT.
  const auto early = plan::FilterGroupedProbe(std::get<plan::FilterNode>(*chosen),
                                              plan::GroupedProbeFilterMode::kPhysical);
  ASSERT_NE(early, nullptr);
  const auto early_project = plan::WithInputs(*project, {early});
  const auto early_compute = plan::WithInputs(*compute, {early_project});
  const auto early_limit = plan::WithInputs(*limited, {early_compute});
  for (const auto& root : {limited, early_limit, compute}) {
    auto op = BuildPhysicalPlan(PlanOf(root, 2));
    ASSERT_TRUE(op.ok()) << op.status();
    ExecContext ctx{.pool = arrow::default_memory_pool(), .batch_size = 3};
    const auto rows = Drain(**op, ctx);
    if (root == limited) {
      ASSERT_TRUE(rows.ok()) << rows.status();
      EXPECT_EQ(Int64Column(**rows, 0), (std::vector<std::optional<int64_t>>{7}));
    } else {
      EXPECT_TRUE(rows.status().IsExecutionError()) << rows.status();
      EXPECT_TRUE(rows.status().message().contains("40000")) << rows.status();
    }
  }
}

TEST_F(PhysicalPlannerTest, GroupedProbeFilterPreservesErrorsAndEmptyBuildShortCircuit) {
  const auto table = Table();
  const auto scan = Node(plan::ScanNode{.table = table, .fields = {0}, .ids = {plan::ColumnId{1}}});
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto operand = std::make_shared<const plan::Expr>(
      plan::Expr{.node = plan::ColumnExpr{.index = 0}, .type = LogicalType::kBigInt});
  const auto scale = std::make_shared<const plan::Expr>(plan::Expr{
      .node = plan::ConstantExpr{.value = BigInt(kTwoTo62)}, .type = LogicalType::kBigInt});
  const auto product = std::make_shared<const plan::Expr>(plan::Expr{
      .node = plan::ArithExpr{.op = plan::ArithOp::kMultiply, .left = operand, .right = scale},
      .type = LogicalType::kBigInt});
  const auto compute =
      Node(plan::ComputeNode{.input = scan, .exprs = {product}, .ids = {plan::ColumnId{2}}});
  const auto groups = Node(
      plan::GroupAggregateNode{.input = compute,
                               .keys = {x},
                               .key_ids = {plan::ColumnId{3}},
                               .aggregates = {{.kind = plan::AggKind::kMax,
                                               .arg = Column(1, "product", LogicalType::kBigInt),
                                               .id = plan::ColumnId{4}}}});
  auto key = x;
  key.id = plan::ColumnId{3};
  // Only group zero is wanted, but computing the discarded groups overflows. An empty build
  // skips the entire probe, as it did with the filter above the join.
  for (const int64_t minimum : {0, 10}) {
    SCOPED_TRACE(minimum);
    const auto build = Node(plan::FilterNode{
        .input = scan, .predicates = {testing::Compare(x, plan::CompareOp::kGe, BigInt(minimum))}});
    const auto join = Node(plan::JoinNode{.kind = plan::JoinKind::kInner,
                                          .left = groups,
                                          .right = build,
                                          .keys = {{.left = x, .right = x}}});
    const auto plan = PlanOf(
        Node(plan::FilterNode{
            .input = join, .predicates = {testing::Compare(key, plan::CompareOp::kEq, BigInt(0))}}),
        3);
    ProfileNode profile;
    auto op = BuildPhysicalPlan(plan, &profile);
    ASSERT_TRUE(op.ok()) << op.status();
    ASSERT_EQ(profile.name(), "HashJoin");
    ExecContext ctx{.pool = arrow::default_memory_pool()};
    const auto rows = Drain(**op, ctx);
    if (minimum == 0) {
      EXPECT_TRUE(rows.status().IsExecutionError()) << rows.status();
      EXPECT_TRUE(rows.status().message().contains("Overflow in multiplication")) << rows.status();
    } else {
      ASSERT_TRUE(rows.ok()) << rows.status();
      EXPECT_EQ((*rows)->num_rows(), 0);
    }
  }
}

TEST_F(PhysicalPlannerTest, ABuildSideFallbackKeepsTheConsumersPartPipeline) {
  const auto table = Table(/*split=*/true);
  const auto scan = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1}});
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto sorted = Node(plan::SortNode{.input = scan, .keys = {plan::SortKey{.column = x}}});
  const auto grouped = Node(plan::GroupAggregateNode{.input = scan, .keys = {x}});
  for (const auto& probe : {sorted, grouped}) {
    for (const plan::JoinKind kind : {plan::JoinKind::kSemi, plan::JoinKind::kAnti}) {
      const auto join = Node(plan::JoinNode{.kind = kind,
                                            .left = scan,
                                            .right = probe,
                                            .keys = {plan::JoinKey{.left = x, .right = x}},
                                            .build = plan::BuildSide::kLeft});
      const auto plan = PlanOf(Node(plan::GroupAggregateNode{.input = join, .keys = {x}}));
      ProfileNode profile;
      const auto op = BuildPhysicalPlan(plan, &profile);
      ASSERT_TRUE(op.ok()) << op.status().ToString();
      EXPECT_EQ(profile.name(), "PartGroupAggregate");
      const auto result = Run(plan);
      ASSERT_NE(result, nullptr);
      auto values = Int64Column(*result, 0);
      std::ranges::sort(values);
      const std::vector<std::optional<int64_t>> expected =
          kind == plan::JoinKind::kSemi
              ? std::vector<std::optional<int64_t>>{0, 1, 2, 3, 4, 5, 6, 7, 8, 9}
              : std::vector<std::optional<int64_t>>{};
      EXPECT_EQ(values, expected);
    }
  }
}

TEST_F(PhysicalPlannerTest, EveryJoinKindRunsEverywhere) {
  const auto table = Table(/*split=*/true);
  const auto scan = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1}});
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto y = Column(1, "y", LogicalType::kBigInt);
  const auto row = Node(plan::AggregateNode{
      .input = scan,
      .aggregates = {
          {.kind = plan::AggKind::kMin, .arg = x, .type = LogicalType::kBigInt},
          {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt}}});
  // y > x over the pair: the right input's y is column 3, the left input's x column 0.
  const auto column = [](int index) {
    return std::make_shared<const plan::Expr>(
        plan::Expr{.node = plan::ColumnExpr{.index = index}, .type = LogicalType::kBigInt});
  };
  const auto greater = std::make_shared<const plan::Expr>(plan::Expr{
      .node =
          plan::PredicateExpr{
              .predicate = plan::Predicate{.kind = plan::Predicate::Kind::kCompareColumns,
                                           .column = Column(0, "y", LogicalType::kBigInt),
                                           .other = Column(1, "x", LogicalType::kBigInt),
                                           .op = plan::CompareOp::kGt},
              .operands = {column(3), column(0)}},
      .type = LogicalType::kBoolean});
  using Values = std::vector<std::optional<int64_t>>;
  const Values all = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
  const std::optional<int64_t> null;
  const Values non_null_y = {null, 1, 2, null, 4, 5, null, 7, 8, null};
  struct Case {
    plan::JoinKind kind;
    std::optional<plan::BoundColumn> key;  // none: a one-row join of `row`
    bool residual = false;                 // y > x
    Values xs;                             // the x of the rows it returns
    Values right;  // a left join: the right input's x of each row (NULL: padded)
    std::vector<std::optional<bool>> marks;  // a mark join's, by row
  };
  const std::optional<bool> unknown;
  const std::vector<std::optional<bool>> every(10, true);
  const std::vector<std::optional<bool>> some = {false, true,  true, false, true,
                                                 true,  false, true, true,  false};
  for (const Case& c :
       {Case{.kind = plan::JoinKind::kSemi, .key = x, .xs = all},
        Case{.kind = plan::JoinKind::kAnti, .key = x, .xs = {}},
        Case{.kind = plan::JoinKind::kNullAwareAnti, .key = x, .xs = {}},
        Case{.kind = plan::JoinKind::kAnti, .key = y, .xs = {0, 3, 6, 9}},
        Case{.kind = plan::JoinKind::kNullAwareAnti, .key = y, .xs = {}},
        Case{.kind = plan::JoinKind::kOneRow, .key = {}, .xs = all},
        Case{.kind = plan::JoinKind::kLeft, .key = x, .xs = all, .right = all},
        Case{.kind = plan::JoinKind::kLeft, .key = y, .xs = all, .right = non_null_y},
        Case{.kind = plan::JoinKind::kSemi, .key = x, .residual = true, .xs = {1, 2, 4, 5, 7, 8}},
        Case{.kind = plan::JoinKind::kAnti, .key = x, .residual = true, .xs = {0, 3, 6, 9}},
        Case{.kind = plan::JoinKind::kLeft,
             .key = x,
             .residual = true,
             .xs = all,
             .right = non_null_y},
        Case{.kind = plan::JoinKind::kNullAwareMark, .key = x, .xs = all, .marks = every},
        Case{.kind = plan::JoinKind::kNullAwareMark,
             .key = y,
             .xs = all,
             .marks = {unknown, true, true, unknown, true, true, unknown, true, true, unknown}},
        Case{.kind = plan::JoinKind::kMark, .key = x, .xs = all, .marks = every},
        Case{.kind = plan::JoinKind::kMark, .key = y, .xs = all, .marks = some},
        Case{
            .kind = plan::JoinKind::kMark, .key = x, .residual = true, .xs = all, .marks = some}}) {
    SCOPED_TRACE(std::string(plan::ToString(c.kind)) +
                 (c.key.has_value() ? " on " + c.key->name : "") +
                 (c.residual ? " with a residual" : ""));
    const bool one_row = c.kind == plan::JoinKind::kOneRow;
    const bool wide = one_row || c.kind == plan::JoinKind::kLeft;
    const bool mark = plan::Traits(c.kind).appends_mark;
    std::vector<plan::JoinKey> keys;
    if (c.key.has_value()) {
      keys.push_back(plan::JoinKey{.left = *c.key, .right = *c.key});
    }
    const auto join = Node(plan::JoinNode{
        .kind = c.kind,
        .left = scan,
        .right = one_row ? row : scan,
        .keys = std::move(keys),
        .residual = c.residual ? std::vector<plan::ExprPtr>{greater} : std::vector<plan::ExprPtr>{},
        .build = plan::BuildSide::kRight,
        .span = {}});
    std::size_t width = wide ? 4 : 2;
    if (mark) {
      width = 3;
    }
    const auto rows = Run(PlanOf(join, width));
    ASSERT_NE(rows, nullptr);
    EXPECT_EQ(Int64Column(*rows, 0), c.xs);
    if (mark) {
      std::vector<std::optional<bool>> marks;
      for (const std::shared_ptr<arrow::Array>& chunk : rows->column(2)->chunks()) {
        const auto& values = static_cast<const arrow::BooleanArray&>(*chunk);
        for (int64_t i = 0; i < values.length(); ++i) {
          marks.push_back(values.IsNull(i) ? std::nullopt : std::optional(values.Value(i)));
        }
      }
      EXPECT_EQ(marks, c.marks);
    }
    if (c.kind == plan::JoinKind::kLeft) {
      EXPECT_EQ(Int64Column(*rows, 2), c.right);
    }
    if (one_row) {
      EXPECT_EQ(Int64Column(*rows, 2), Values(10, 0));
      EXPECT_EQ(Int64Column(*rows, 3), Values(10, 10));
    }
    const auto n = static_cast<int64_t>(c.xs.size());  // distinct xs: as many groups
    for (const Placement& placement : Placements(join, width, scan)) {
      int64_t expected = n;
      if (placement.rows == Expect::kOne) {
        expected = 1;
      } else if (placement.rows == Expect::kLimit) {
        expected = std::min<int64_t>(n, 3);
      }
      for (const bool profiled : {false, true}) {
        ProfileNode profile;
        auto op = BuildPhysicalPlan(PlanOf(placement.root, placement.width),
                                    profiled ? &profile : nullptr);
        ASSERT_TRUE(op.ok()) << plan::NodeName(*placement.root) << ": " << op.status().ToString();
        ExecContext ctx{.pool = arrow::default_memory_pool(), .batch_size = 3};
        const auto result = Drain(**op, ctx);
        ASSERT_TRUE(result.ok()) << plan::NodeName(*placement.root) << ": "
                                 << result.status().ToString();
        EXPECT_EQ((*result)->num_rows(), expected) << plan::NodeName(*placement.root);
      }
    }
  }
}

// What a correct plan never holds is Invalid, never unsupported: a join without its inputs or
// keys, a key of two types, a DOUBLE or BOOLEAN key, a key outside its input on either side, a
// residual that is missing, not BOOLEAN or outside the join; a join of another kind than inner
// that builds on its left input, a one-row join with keys or residuals, a null-aware anti or mark
// join without keys, a null-aware anti join of two keys or with a
// residual, a null-aware mark join with a residual, a semi, anti, mark or left join with a residual
// that is missing, not BOOLEAN or outside the join, or with a key of two types; in a part pipeline
// and over a serial probe input alike, with and without a profile (whose lines name the join by its
// EXPLAIN text). Each plan has its join's own width, so that only the join's shape can make it
// Invalid.
TEST_F(PhysicalPlannerTest, MalformedJoinsAreInvalidNotUnsupported) {
  const auto table = Table(/*split=*/true);
  const auto scan = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1}});
  const auto x = Column(0, "x", LogicalType::kBigInt);
  // A sorted scan: a probe input that is no part pipeline.
  const auto sorted = Node(plan::SortNode{.input = scan, .keys = {plan::SortKey{.column = x}}});
  const auto expr = [](int index, LogicalType type) {
    return std::make_shared<const plan::Expr>(
        plan::Expr{.node = plan::ColumnExpr{.index = index}, .type = type, .name = "c"});
  };
  const auto join_of = [&](const plan::LogicalNodePtr& probe, std::vector<plan::JoinKey> keys,
                           std::vector<plan::ExprPtr> residual,
                           plan::JoinKind kind = plan::JoinKind::kInner) {
    return Node(plan::JoinNode{.kind = kind,
                               .left = probe,
                               .right = scan,
                               .keys = std::move(keys),
                               .residual = std::move(residual),
                               .build = plan::BuildSide::kRight,
                               .span = {}});
  };
  const auto key = [](plan::BoundColumn left, plan::BoundColumn right) {
    return std::vector<plan::JoinKey>{
        plan::JoinKey{.left = std::move(left), .right = std::move(right)}};
  };
  // Each plan has the width its root would return, so that the root-width check never decides.
  const auto width_of = [](const plan::LogicalNodePtr& root) { return WidthOf(root); };
  const auto expect_invalid = [&](const plan::LogicalNodePtr& root, std::string_view what) {
    for (const bool profiled : {false, true}) {
      ProfileNode profile;
      const auto status =
          BuildPhysicalPlan(PlanOf(root, width_of(root)), profiled ? &profile : nullptr).status();
      EXPECT_TRUE(status.IsInvalid())
          << what << (profiled ? ", profiled" : "") << ": " << status.ToString();
      EXPECT_EQ(plan::GetSqlError(status), nullptr) << what << ": a malformed plan is a bug";
    }
  };
  expect_invalid(Node(plan::JoinNode{}), "no inputs");
  for (const plan::LogicalNodePtr& probe : {scan, sorted}) {
    expect_invalid(join_of(probe, key(x, Column(0, "x", LogicalType::kInteger)), {}),
                   "a key of two types");
    expect_invalid(
        join_of(probe,
                key(Column(0, "x", LogicalType::kDouble), Column(0, "x", LogicalType::kDouble)),
                {}),
        "a DOUBLE key");
    expect_invalid(
        join_of(probe,
                key(Column(0, "x", LogicalType::kBoolean), Column(0, "x", LogicalType::kBoolean)),
                {}),
        "a BOOLEAN key");
    expect_invalid(join_of(probe, key(Column(2, "x", LogicalType::kBigInt), x), {}),
                   "a probe key outside its input");
    expect_invalid(join_of(probe, key(x, Column(-1, "x", LogicalType::kBigInt)), {}),
                   "a build key outside its input");
    expect_invalid(join_of(probe, key(x, x), {nullptr}), "a missing residual");
    expect_invalid(join_of(probe, key(x, x), {expr(1, LogicalType::kBigInt)}), "a BIGINT residual");
    expect_invalid(join_of(probe, key(x, x), {expr(4, LogicalType::kBoolean)}),
                   "a residual outside the join");
    // The other kinds: building on the left, keys or residuals where none go, a bad residual and a
    // bad key.
    const auto kind_of = [&](plan::JoinKind kind, std::vector<plan::JoinKey> keys,
                             std::vector<plan::ExprPtr> residual,
                             plan::BuildSide build = plan::BuildSide::kRight) {
      return Node(plan::JoinNode{.kind = kind,
                                 .left = probe,
                                 .right = scan,
                                 .keys = std::move(keys),
                                 .residual = std::move(residual),
                                 .build = build,
                                 .span = {}});
    };
    const auto y = Column(1, "y", LogicalType::kBigInt);
    const auto boolean = expr(0, LogicalType::kBoolean);
    // A semi join (ADR 0026's C2b) and an anti join (its C2c) that build on their left input run:
    // they are the two KeepTheSameRows cases below, not malformed plans.
    for (const plan::JoinKind kind : {plan::JoinKind::kNullAwareAnti, plan::JoinKind::kFull,
                                      plan::JoinKind::kNullAwareMark, plan::JoinKind::kMark}) {
      expect_invalid(kind_of(kind, key(x, x), {}, plan::BuildSide::kLeft),
                     "a join that builds on its left input and cannot emit its rows");
    }
    // A well-formed one-row join (no key) that builds on its left input reaches the build-side
    // check itself (its kind has no `may_build_left`).
    expect_invalid(kind_of(plan::JoinKind::kOneRow, {}, {}, plan::BuildSide::kLeft),
                   "a one-row join that builds on its left input");
    expect_invalid(kind_of(plan::JoinKind::kOneRow, key(x, x), {}), "a one-row join with a key");
    expect_invalid(kind_of(plan::JoinKind::kOneRow, {}, {boolean}),
                   "a one-row join with a residual");
    expect_invalid(kind_of(plan::JoinKind::kNullAwareAnti, {}, {}),
                   "a null-aware anti join without keys");
    expect_invalid(kind_of(plan::JoinKind::kNullAwareMark, {}, {}),
                   "a null-aware mark join without keys");
    expect_invalid(kind_of(plan::JoinKind::kNullAwareMark, key(x, x), {boolean}),
                   "a null-aware mark join with a residual");
    // A left join without keys is a nested loop (ADR 0040), and well formed.
    expect_invalid(
        kind_of(plan::JoinKind::kNullAwareAnti,
                {plan::JoinKey{.left = x, .right = x}, plan::JoinKey{.left = y, .right = y}}, {}),
        "a null-aware anti join of two keys");
    expect_invalid(kind_of(plan::JoinKind::kNullAwareAnti, key(x, x), {boolean}),
                   "a null-aware anti join with a residual");
    expect_invalid(kind_of(plan::JoinKind::kSemi, key(x, x), {nullptr}),
                   "a semi join with a missing residual");
    expect_invalid(kind_of(plan::JoinKind::kSemi, key(x, x), {expr(1, LogicalType::kBigInt)}),
                   "a semi join with a BIGINT residual");
    expect_invalid(kind_of(plan::JoinKind::kAnti, key(x, x), {expr(3, LogicalType::kBigInt)}),
                   "an anti join with a BIGINT residual");
    expect_invalid(kind_of(plan::JoinKind::kLeft, key(x, x), {expr(3, LogicalType::kBigInt)}),
                   "a left join with a BIGINT residual");
    expect_invalid(kind_of(plan::JoinKind::kMark, key(x, x), {expr(3, LogicalType::kBigInt)}),
                   "a mark join with a BIGINT residual");
    for (const plan::JoinKind kind : {plan::JoinKind::kSemi, plan::JoinKind::kAnti,
                                      plan::JoinKind::kLeft, plan::JoinKind::kMark}) {
      expect_invalid(kind_of(kind, key(x, x), {expr(4, LogicalType::kBoolean)}),
                     "a residual outside the join of another kind");
    }
    expect_invalid(
        kind_of(plan::JoinKind::kAnti, key(x, Column(0, "x", LogicalType::kInteger)), {boolean}),
        "an anti join key of two types");
    expect_invalid(
        kind_of(plan::JoinKind::kLeft, key(x, Column(0, "x", LogicalType::kInteger)), {}),
        "a left join key of two types");
  }
  // A malformed join in a build input: in its part pipeline, and drained.
  for (const plan::LogicalNodePtr& probe : {scan, sorted}) {
    expect_invalid(
        Node(plan::JoinNode{.kind = plan::JoinKind::kInner,
                            .left = scan,
                            .right = join_of(probe, {}, {}, plan::JoinKind::kNullAwareAnti),
                            .keys = key(x, x),
                            .residual = {},
                            .build = plan::BuildSide::kRight,
                            .span = {}}),
        "no keys in a build input");
  }
}

// An inner join is a hash join (ADR 0022): over a probe that is a part pipeline, the pipeline's
// sink runs behind the operator that prepares its builds (BuildsFirstOperator), whatever the sink
// (the part union, an aggregate, a GROUP BY, either aggregation in two levels, a top-N); over a
// serial probe input, the probe is the HashJoinOperator itself. A plan without a join has no such
// wrapper. The rows match on equal non-NULL keys, a build on either side.
TEST_F(PhysicalPlannerTest, InnerJoinsArePlannedAsHashJoins) {
  const auto table = Table(/*split=*/true);
  const auto scan = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1}});
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto y = Column(1, "y", LogicalType::kBigInt);
  const auto join_on = [&](const plan::BoundColumn& key, plan::BuildSide build,
                           const plan::LogicalNodePtr& left) {
    return Node(plan::JoinNode{.kind = plan::JoinKind::kInner,
                               .left = left,
                               .right = scan,
                               .keys = {plan::JoinKey{.left = key, .right = key}},
                               .residual = {},
                               .build = build,
                               .span = {}});
  };
  const auto root = [&](const plan::LogicalNodePtr& node, std::size_t width) {
    auto op = BuildPhysicalPlan(PlanOf(node, width));
    EXPECT_TRUE(op.ok()) << op.status().ToString();
    return op.ok() ? *std::move(op) : nullptr;
  };
  const auto builds_first = [](const std::unique_ptr<Operator>& op) {
    return dynamic_cast<const BuildsFirstOperator*>(op.get()) != nullptr;
  };
  const auto join = join_on(x, plan::BuildSide::kRight, scan);
  const plan::AggregateCall count{
      .kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt};
  const plan::AggregateCall distinct{
      .kind = plan::AggKind::kCountDistinct, .arg = x, .type = LogicalType::kBigInt};
  EXPECT_TRUE(builds_first(root(join, 4)));
  EXPECT_TRUE(
      builds_first(root(Node(plan::AggregateNode{.input = join, .aggregates = {count}}), 1)));
  EXPECT_TRUE(builds_first(
      root(Node(plan::GroupAggregateNode{.input = join, .keys = {y}, .aggregates = {count}}), 2)));
  // COUNT(DISTINCT) next to another call: in two levels, without keys and with them.
  EXPECT_TRUE(builds_first(
      root(Node(plan::AggregateNode{.input = join, .aggregates = {distinct, count}}), 2)));
  EXPECT_TRUE(builds_first(root(
      Node(plan::GroupAggregateNode{.input = join, .keys = {y}, .aggregates = {distinct, count}}),
      3)));
  EXPECT_TRUE(builds_first(
      root(Node(plan::LimitNode{
               .input = Node(plan::SortNode{.input = join, .keys = {plan::SortKey{.column = x}}}),
               .limit = 2}),
           4)));
  EXPECT_FALSE(builds_first(root(scan, 2)));
  EXPECT_NE(dynamic_cast<const PartUnionOperator*>(root(scan, 2).get()), nullptr);
  // A probe input that is no part pipeline (a sort).
  const auto sorted = Node(plan::SortNode{.input = scan, .keys = {plan::SortKey{.column = x}}});
  EXPECT_NE(dynamic_cast<const HashJoinOperator*>(
                root(join_on(x, plan::BuildSide::kRight, sorted), 4).get()),
            nullptr);
  // x = 0..9 matches itself; y, NULL where x is a multiple of 3, matches 6 rows.
  for (const plan::BuildSide build : {plan::BuildSide::kRight, plan::BuildSide::kLeft}) {
    for (const plan::LogicalNodePtr& left : {scan, sorted}) {
      const auto by_x = Run(PlanOf(join_on(x, build, left), 4));
      ASSERT_NE(by_x, nullptr);
      EXPECT_EQ(Int64Column(*by_x, 0), Int64Column(*by_x, 2));
      EXPECT_EQ(Int64Column(*by_x, 0),
                (std::vector<std::optional<int64_t>>{0, 1, 2, 3, 4, 5, 6, 7, 8, 9}));
      const auto by_y = Run(PlanOf(join_on(y, build, left), 4));
      ASSERT_NE(by_y, nullptr);
      EXPECT_EQ(Int64Column(*by_y, 1),
                (std::vector<std::optional<int64_t>>{10, 20, 40, 50, 70, 80}));
      EXPECT_EQ(Int64Column(*by_y, 3), Int64Column(*by_y, 1));
    }
  }
}

TEST_F(PhysicalPlannerTest, MalformedPlansAreInvalidNotUnsupported) {
  const auto table = Table();
  EXPECT_TRUE(BuildPhysicalPlan(plan::LogicalPlan{}).status().IsInvalid());
  plan::LogicalPlan no_output{.root = Node(plan::RowCountNode{.table = table}), .output = {}};
  EXPECT_TRUE(BuildPhysicalPlan(no_output).status().IsInvalid());
  const std::vector<plan::LogicalNode> broken = {
      plan::RowCountNode{},  plan::ScanNode{},  plan::FilterNode{}, plan::ProjectNode{},
      plan::AggregateNode{}, plan::LimitNode{}, plan::SortNode{},
  };
  for (const plan::LogicalNode& node : broken) {
    const auto status = BuildPhysicalPlan(PlanOf(Node(node))).status();
    EXPECT_TRUE(status.IsInvalid()) << plan::NodeName(node) << ": " << status.ToString();
    EXPECT_EQ(plan::GetSqlError(status), nullptr) << "a malformed plan is a bug, not unsupported";
  }
  // The root's width must match the output columns.
  const auto scan = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1}});
  EXPECT_TRUE(BuildPhysicalPlan(PlanOf(scan, 1)).status().IsInvalid());
  EXPECT_TRUE(BuildPhysicalPlan(PlanOf(scan, 2)).ok());
}

// A dependent join is unsupported, not a malformed plan: the pass of plan::Optimize replaces every
// one or rejects the query, so only a hand-built plan reaches the physical planner. It must carry a
// kUnsupported detail, so that such a plan exits 4 as the query it came from does, and never 70
// (ADR 0023, ADR 0005).
TEST_F(PhysicalPlannerTest, ADependentJoinIsUnsupportedAndNotABug) {
  const auto table = Table();
  const auto scan = [&] {
    return Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1}});
  };
  const SourceSpan span{.offset = 7, .length = 3};
  for (const plan::JoinKind kind :
       {plan::JoinKind::kSemi, plan::JoinKind::kAnti, plan::JoinKind::kOneRow}) {
    const auto root =
        Node(plan::DependentJoinNode{.kind = kind, .left = scan(), .right = scan(), .span = span});
    for (const bool profiled : {false, true}) {
      ProfileNode profile;
      const auto status =
          BuildPhysicalPlan(PlanOf(root, 2), profiled ? &profile : nullptr).status();
      const auto detail = plan::GetSqlError(status);
      ASSERT_NE(detail, nullptr) << plan::ToString(kind) << ": not a bug but unsupported";
      EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kUnsupported);
      EXPECT_EQ(detail->span(), span) << "the subquery's span";
      EXPECT_TRUE(status.IsNotImplemented()) << status.ToString();
    }
  }
  // Below another node, so the rejection does not depend on it being the root.
  const auto below = Node(plan::DependentJoinNode{
      .kind = plan::JoinKind::kOneRow, .left = scan(), .right = scan(), .span = span});
  const auto status =
      BuildPhysicalPlan(PlanOf(Node(plan::LimitNode{.input = below, .limit = 1}), 2)).status();
  ASSERT_NE(plan::GetSqlError(status), nullptr);
  EXPECT_EQ(plan::GetSqlError(status)->kind(), plan::SqlErrorDetail::Kind::kUnsupported);
}

// A union runs each input on its own -- its part pipelines and builds its own -- one after another,
// and every consumer takes it as the serial input it is (ADR 0036): an aggregate, a grouping, a
// sort, a limit, and a hash join on either side.
TEST_F(PhysicalPlannerTest, AUnionAllFeedsEveryConsumer) {
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto y = Column(1, "y", LogicalType::kBigInt);
  // Table()'s x = 0..9, then Repeated()'s x where x >= 2: 2, 2, 2, 4.
  const auto union_all = [&](const std::shared_ptr<MemoryTable>& first,
                             const std::shared_ptr<MemoryTable>& second) {
    return Node(plan::UnionAllNode{
        .inputs = {Node(plan::ScanNode{.table = first, .table_name = "t", .fields = {0, 1}}),
                   Node(plan::FilterNode{
                       .input = Node(
                           plan::ScanNode{.table = second, .table_name = "r", .fields = {0, 1}}),
                       .predicates = {testing::Compare(x, plan::CompareOp::kGe, BigInt(2))}})},
        .columns = {{x, y}, {x, y}},
        .ids = {},
        .span = {}});
  };
  using Values = std::vector<std::optional<int64_t>>;
  const auto rows = Run(PlanOf(union_all(Table(true), Repeated()), 2));
  ASSERT_NE(rows, nullptr);
  EXPECT_EQ(Int64Column(*rows, 0), (Values{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 2, 2, 2, 4}));
  EXPECT_EQ(Int64Column(*rows, 1).back(), -4) << "input 1's own y";

  const plan::AggregateCall count{
      .kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt};
  const auto counted = Run(PlanOf(Node(
      plan::AggregateNode{.input = union_all(Table(true), Repeated()), .aggregates = {count}})));
  ASSERT_NE(counted, nullptr);
  EXPECT_EQ(testing::SingleInt64(*counted), 14);

  const auto grouped = Run(PlanOf(
      Node(plan::SortNode{
          .input = Node(plan::GroupAggregateNode{
              .input = union_all(Table(true), Repeated()), .keys = {x}, .aggregates = {count}}),
          .keys = {plan::SortKey{.column = x}}}),
      2));
  ASSERT_NE(grouped, nullptr);
  EXPECT_EQ(Int64Column(*grouped, 0), (Values{0, 1, 2, 3, 4, 5, 6, 7, 8, 9}));
  EXPECT_EQ(Int64Column(*grouped, 1), (Values{1, 1, 4, 1, 2, 1, 1, 1, 1, 1}));

  const auto sorted =
      Run(PlanOf(Node(plan::SortNode{.input = union_all(Table(true), Repeated()),
                                     .keys = {plan::SortKey{.column = x, .descending = true}}}),
                 2));
  ASSERT_NE(sorted, nullptr);
  EXPECT_EQ(Int64Column(*sorted, 0), (Values{9, 8, 7, 6, 5, 4, 4, 3, 2, 2, 2, 2, 1, 0}));

  // A LIMIT met in input 0 never opens input 1.
  const auto later = Repeated();
  const auto limited =
      Run(PlanOf(Node(plan::LimitNode{.input = union_all(Table(true), later), .limit = 3}), 2));
  ASSERT_NE(limited, nullptr);
  EXPECT_EQ(Int64Column(*limited, 0), (Values{0, 1, 2}));
  EXPECT_EQ(later->scans(), 0);

  // A hash join that builds on the union, and one that probes with it: x = 2 matches four union
  // rows and x = 4 two, every other x one.
  for (const bool union_builds : {true, false}) {
    SCOPED_TRACE(union_builds ? "the union is the build" : "the union is the probe");
    const auto scan =
        Node(plan::ScanNode{.table = Table(true), .table_name = "t", .fields = {0, 1}});
    const auto u = union_all(Table(true), Repeated());
    const auto joined =
        Run(PlanOf(Node(plan::JoinNode{.kind = plan::JoinKind::kInner,
                                       .left = union_builds ? scan : u,
                                       .right = union_builds ? u : scan,
                                       .keys = {plan::JoinKey{.left = x, .right = x}},
                                       .residual = {},
                                       .build = plan::BuildSide::kRight,
                                       .span = {}}),
                   4));
    ASSERT_NE(joined, nullptr);
    EXPECT_EQ(joined->num_rows(), 14);
    EXPECT_EQ(Int64Column(*joined, 0), Int64Column(*joined, 2));
  }

  // Profiled: the union's line, its inputs as its children in order.
  ProfileNode profile;
  auto op = BuildPhysicalPlan(PlanOf(union_all(Table(true), Repeated()), 2), &profile);
  ASSERT_TRUE(op.ok()) << op.status().ToString();
  EXPECT_EQ(profile.name(), "UnionAll");
  ASSERT_EQ(profile.children().size(), 2U);
  for (const ProfileNode* child : profile.children()) {
    EXPECT_FALSE(child->name().empty());
  }
  ExecContext ctx{.pool = arrow::default_memory_pool(), .batch_size = 3};
  auto profiled = Drain(**op, ctx);
  ASSERT_TRUE(profiled.ok()) << profiled.status().ToString();
  EXPECT_EQ((*profiled)->num_rows(), 14);
}

TEST_F(PhysicalPlannerTest, DecimalAverageOverAUnionMergesSumsAndCounts) {
  const auto amount = LogicalType::Decimal(19, 2);
  struct Rows {
    std::vector<std::optional<std::string>> amounts;
    std::vector<std::optional<std::string>> factors;
  };
  const auto average = [&](LogicalType factor, LogicalType result, const Rows& first,
                           const Rows& second) {
    const auto schema = arrow::schema(
        {arrow::field("a", plan::ToArrow(amount)), arrow::field("b", plan::ToArrow(factor))});
    const auto scan = [&](const Rows& rows, std::vector<int> fields) {
      arrow::RecordBatchVector batches;
      if (!rows.amounts.empty()) {
        const auto a = testing::Decimals(amount, rows.amounts);
        batches.push_back(arrow::RecordBatch::Make(schema, a->length(),
                                                   {a, testing::Decimals(factor, rows.factors)}));
      }
      return Node(plan::ScanNode{.table = std::make_shared<MemoryTable>(schema, std::move(batches)),
                                 .fields = std::move(fields)});
    };
    const auto inputs =
        Node(plan::UnionAllNode{.inputs = {scan(first, {0, 1}), scan(second, {1, 0})},
                                .columns = {{Column(0, "a", amount), Column(1, "b", factor)},
                                            {Column(1, "a", amount), Column(0, "b", factor)}}});
    const auto expr = std::make_shared<const plan::Expr>(plan::Expr{
        .node = plan::ArithExpr{.op = result == LogicalType::kDouble ? plan::ArithOp::kDivide
                                                                     : plan::ArithOp::kMultiply,
                                .left = std::make_shared<const plan::Expr>(plan::Expr{
                                    .node = plan::ColumnExpr{.index = 0}, .type = amount}),
                                .right = std::make_shared<const plan::Expr>(plan::Expr{
                                    .node = plan::ColumnExpr{.index = 1}, .type = factor})},
        .type = result,
        .name = "value"});
    return PlanOf(
        Node(plan::AggregateNode{.input = Node(plan::ComputeNode{.input = inputs, .exprs = {expr}}),
                                 .aggregates = {{.kind = plan::AggKind::kAvg,
                                                 .arg = Column(2, "value", result),
                                                 .type = LogicalType::kDouble}}}));
  };
  // Exercise the worker path on the test thread, with two batches in flight.
  class InlineExecutor final : public arrow::internal::Executor {
   public:
    int GetCapacity() override { return 2; }

   protected:
    arrow::Status SpawnReal(arrow::internal::TaskHints /*hints*/,
                            arrow::internal::FnOnce<void()> task, arrow::StopToken /*stop_token*/,
                            StopCallback&& /*stop_callback*/) override {
      std::move(task)();
      return arrow::Status::OK();
    }
  };
  InlineExecutor executor;
  const ExecContext serial{.batch_size = 1};
  const ExecContext workers{.batch_size = 3, .executor = &executor, .threads = 2};
  const auto check = [&](const plan::LogicalPlan& plan, std::optional<double> expected,
                         std::optional<int64_t> partial_batches) {
    ProfileNode profile;
    auto op = BuildPhysicalPlan(plan, &profile);
    ASSERT_TRUE(op.ok()) << op.status();
    ASSERT_EQ(profile.name(), partial_batches ? "ParallelDecimalAverage" : "ScalarAggregate");
    if (partial_batches) {
      ASSERT_EQ(profile.children().size(), 1U);
      const auto* inputs = profile.children()[0];
      EXPECT_EQ(inputs->name(), "UnionAll");
      EXPECT_EQ(inputs->children().size(), 2U);
    }
    const auto values = testing::ArrayOf<arrow::DoubleBuilder>(
        arrow::float64(), std::vector<std::optional<double>>{expected});
    for (const auto* ctx : {&serial, &workers}) {
      SCOPED_TRACE(ctx->batch_size);
      const auto table = Drain(**op, *ctx);
      ASSERT_TRUE(table.ok()) << table.status();
      ASSERT_EQ((*table)->num_rows(), 1);
      ASSERT_EQ((*table)->num_columns(), 1);
      EXPECT_TRUE((*table)->column(0)->chunk(0)->Equals(values));
      if (partial_batches) {
        const auto metrics = profile.metrics();
        const auto found = std::ranges::find(metrics, "partial_batches", &ProfileMetric::name);
        ASSERT_NE(found, metrics.end());
        EXPECT_EQ(found->value, ctx == &serial ? 0 : *partial_batches);
      }
    }
  };

  const auto factor = LogicalType::Decimal(7, 0);
  const auto product = LogicalType::Decimal(26, 2);
  const Rows first{.amounts = {"100", "400", std::nullopt, "250", "300"},
                   .factors = {"2", "2", "2", "2", std::nullopt}};
  const Rows second{.amounts = {"-800"}, .factors = {"2"}};
  // The non-NULL products are 2, 8, 5 and -16. Division returns DOUBLE and stays scalar.
  check(average(factor, product, first, second), -0.25, 3);
  check(average(factor, product, {}, {}), std::nullopt, 0);
  check(average(factor, LogicalType::kDouble, first, second), -0.0625, std::nullopt);

  // Two positive products overflow Int128. With a negative first row the running sum fits,
  // even though a partial sum of the next batch alone would overflow.
  const auto wide = LogicalType::Decimal(19, 0);
  const auto total = LogicalType::Decimal(38, 2);
  const std::string x = "9500000000000000000";
  const Rows negative{.amounts = {"-" + x}, .factors = {x}};
  const Rows positive{.amounts = {x}, .factors = {x}};
  check(average(wide, total, negative, {.amounts = {x, x, "-" + x}, .factors = {x, x, x}}), 0.0, 1);
  const auto overflow =
      average(wide, total, positive, {.amounts = {x, "-" + x, "-" + x}, .factors = {x, x, x}});
  auto op = BuildPhysicalPlan(overflow);
  ASSERT_TRUE(op.ok()) << op.status();
  const auto table = Drain(**op, workers);
  ASSERT_TRUE(table.status().IsExecutionError()) << table.status();
  EXPECT_NE(table.status().message().find("AVG overflow"), std::string::npos);
}

// What a correct plan never holds is Invalid, never unsupported: a union without inputs, a column
// list missing, a column outside its input or of another type than the union's.
TEST_F(PhysicalPlannerTest, MalformedUnionsAreInvalidNotUnsupported) {
  const auto scan = [] {
    return Node(plan::ScanNode{.table = Table(), .table_name = "t", .fields = {0, 1}});
  };
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const std::vector<plan::UnionAllNode> broken = {
      plan::UnionAllNode{.inputs = {}, .columns = {}},
      plan::UnionAllNode{.inputs = {}, .columns = {{x}}},
      plan::UnionAllNode{.inputs = {scan(), scan()}, .columns = {{x}}},
      plan::UnionAllNode{.inputs = {scan(), scan()},
                         .columns = {{x}, {Column(5, "x", LogicalType::kBigInt)}}},
      plan::UnionAllNode{.inputs = {scan(), scan()},
                         .columns = {{x}, {Column(0, "x", LogicalType::kInteger)}}},
      plan::UnionAllNode{.inputs = {scan(), nullptr}, .columns = {{x}, {x}}},
  };
  for (const plan::UnionAllNode& node : broken) {
    const auto status = BuildPhysicalPlan(PlanOf(Node(node))).status();
    EXPECT_TRUE(status.IsInvalid()) << status.ToString();
    EXPECT_EQ(plan::GetSqlError(status), nullptr) << "a malformed plan is a bug, not unsupported";
  }
}

TEST_F(PhysicalPlannerTest, RepeatedUnionsRejectAScanWithoutATable) {
  const auto large = Table();
  large->set_claimed_rows(20'000'000);
  const auto branch = [&](std::uint32_t id, const std::shared_ptr<MemoryTable>& table) {
    const plan::BoundColumn column{.id = plan::ColumnId{id}, .type = LogicalType::kBigInt};
    const auto scan = Node(
        plan::ScanNode{.table = table, .table_name = "small", .fields = {0}, .ids = {column.id}});
    const auto input = Node(plan::ScanNode{
        .table = large, .table_name = "large", .fields = {0}, .ids = {plan::ColumnId{id + 1}}});
    const plan::BoundColumn count{.id = plan::ColumnId{id + 2}, .type = LogicalType::kBigInt};
    const auto aggregate = Node(plan::AggregateNode{
        .input = input, .aggregates = {{.kind = plan::AggKind::kCountStar, .id = count.id}}});
    return Node(plan::UnionAllNode{.inputs = {scan, aggregate},
                                   .columns = {{column}, {count}},
                                   .ids = {plan::ColumnId{id + 3}}});
  };
  const auto x = Column(0, "x", LogicalType::kBigInt);
  // Even when the first member is valid and worth holding, it cannot replace a malformed copy.
  for (const auto& first : {std::shared_ptr<MemoryTable>{}, Table()}) {
    const auto root = Node(plan::UnionAllNode{.inputs = {branch(1, first), branch(10, nullptr)},
                                              .columns = {{x}, {x}}});
    const auto status = BuildPhysicalPlan(PlanOf(root)).status();
    ASSERT_TRUE(status.IsInvalid()) << status.ToString();
    EXPECT_EQ(status.message(), "scan without a table");
  }
}

// A set operation (docs/adr/0039-set-operations.md) over two scans, one of them filtered: each
// input planned on its own, as a union's, its parts read on the consumer's thread. Table()'s x
// minus Repeated()'s, and the ALL form's copies; a malformed formula is Invalid, a bug.
TEST_F(PhysicalPlannerTest, ASetOperationOverTwoScans) {
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto set_operation = [&](plan::SetTermKind kind, std::size_t operands = 2) {
    return Node(plan::SetOperationNode{
        .inputs = {Node(plan::ScanNode{.table = Table(true), .table_name = "t", .fields = {0}}),
                   Node(plan::FilterNode{
                       .input = Node(
                           plan::ScanNode{.table = Repeated(), .table_name = "r", .fields = {0}}),
                       .predicates = {testing::Compare(x, plan::CompareOp::kGe, BigInt(2))}})},
        .columns = {{x}, {x}},
        .ids = {},
        .formula = {plan::SetTerm{.kind = plan::SetTermKind::kInput, .input = 0},
                    plan::SetTerm{.kind = plan::SetTermKind::kInput, .input = 1},
                    plan::SetTerm{.kind = kind, .operands = operands}},
        .span = {}});
  };
  using Values = std::vector<std::optional<int64_t>>;
  const auto sorted = [&](plan::LogicalNodePtr input) {
    return Run(PlanOf(
        Node(plan::SortNode{.input = std::move(input), .keys = {plan::SortKey{.column = x}}})));
  };
  const auto except = sorted(set_operation(plan::SetTermKind::kExcept));
  ASSERT_NE(except, nullptr);
  EXPECT_EQ(Int64Column(*except, 0), (Values{0, 1, 3, 5, 6, 7, 8, 9}));
  const auto intersect = sorted(set_operation(plan::SetTermKind::kIntersect));
  ASSERT_NE(intersect, nullptr);
  EXPECT_EQ(Int64Column(*intersect, 0), (Values{2, 4}));
  // Repeated()'s 2, 2, 2 and 4 EXCEPT ALL nothing of Table()'s: the right side's copies are what an
  // EXCEPT ALL with the inputs the other way round keeps.
  auto reversed = std::get<plan::SetOperationNode>(*set_operation(plan::SetTermKind::kExceptAll));
  std::swap(reversed.inputs[0], reversed.inputs[1]);
  const auto all = sorted(Node(std::move(reversed)));
  ASSERT_NE(all, nullptr);
  EXPECT_EQ(Int64Column(*all, 0), (Values{2, 2}));

  const auto broken = BuildPhysicalPlan(PlanOf(set_operation(plan::SetTermKind::kUnion, 3)));
  EXPECT_TRUE(broken.status().IsInvalid()) << broken.status().ToString();
  EXPECT_EQ(plan::GetSqlError(broken.status()), nullptr);
}

TEST_F(PhysicalPlannerTest, MembershipDropsAnInputDistinctOnlyForPresence) {
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto distinct = [&] {
    return Node(plan::GroupAggregateNode{
        .input = Node(plan::ScanNode{.table = Repeated(), .table_name = "r", .fields = {0}}),
        .keys = {x},
        .key_ids = {},
        .aggregates = {},
        .span = {}});
  };
  for (const auto kind : {plan::SetTermKind::kIntersect, plan::SetTermKind::kIntersectAll,
                          plan::SetTermKind::kExcept}) {
    const auto input = Node(plan::SetOperationNode{
        .inputs = {distinct(), distinct()},
        .columns = {{x}, {x}},
        .ids = {},
        .formula = {plan::SetTerm{.kind = plan::SetTermKind::kInput, .input = 0},
                    plan::SetTerm{.kind = plan::SetTermKind::kInput, .input = 1},
                    plan::SetTerm{.kind = kind, .operands = 2}},
        .span = {}});
    ProfileNode profile;
    auto op = BuildPhysicalPlan(PlanOf(input), &profile);
    ASSERT_TRUE(op.ok()) << op.status().ToString();
    const char* const name =
        kind == plan::SetTermKind::kIntersectAll ? "PartGroupAggregate" : "PartUnion";
    EXPECT_EQ(profile.Child(0)->name(), name);
    EXPECT_EQ(profile.Child(1)->name(), name);
    ExecContext ctx;
    const auto table = Drain(**op, ctx);
    ASSERT_TRUE(table.ok()) << table.status().ToString();
    auto values = Int64Column(**table, 0);
    std::ranges::sort(values);
    if (kind == plan::SetTermKind::kExcept) {
      EXPECT_TRUE(values.empty());
    } else {
      EXPECT_EQ(values, (std::vector<std::optional<int64_t>>{1, 2, 4}));
    }
  }
}

// A hand-built FULL join (ADR 0037's OJ2; no SQL reaches it before OJ3): Table()'s x >= 3 against
// Repeated(), on x. One match (4), six left rows without one (3, 5 .. 9) padded on the right, and
// five right rows without one (1, 1, 2, 2, 2) padded on the left -- twelve rows, every batch size,
// whether the probe is a part pipeline (the RightJoin sink hands its parts' rows on, then the
// unmatched build rows) or a serial input (a Sort, under which the probe emits its own tail: the
// old fallback, flipping the build side, would have recursed forever).
TEST_F(PhysicalPlannerTest, AFullJoinRunsOverPartsAndOverASerialProbe) {
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto filtered = Node(plan::FilterNode{
      .input = Node(plan::ScanNode{.table = Table(true), .table_name = "t", .fields = {0, 1}}),
      .predicates = {testing::Compare(x, plan::CompareOp::kGe, BigInt(3))}});
  const auto sorted = Node(plan::SortNode{.input = filtered, .keys = {plan::SortKey{.column = x}}});
  const auto full_of = [&](const plan::LogicalNodePtr& probe) {
    return Node(plan::JoinNode{
        .kind = plan::JoinKind::kFull,
        .left = probe,
        .right = Node(plan::ScanNode{.table = Repeated(), .table_name = "r", .fields = {0, 1}}),
        .keys = {plan::JoinKey{.left = x, .right = x}},
        .residual = {},
        .build = plan::BuildSide::kRight,
        .span = {}});
  };
  using Pair = std::pair<std::optional<int64_t>, std::optional<int64_t>>;
  const std::optional<int64_t> null;
  std::vector<Pair> expected = {{4, 4},    {3, null}, {5, null}, {6, null}, {7, null}, {8, null},
                                {9, null}, {null, 1}, {null, 1}, {null, 2}, {null, 2}, {null, 2}};
  std::ranges::sort(expected);
  for (const plan::LogicalNodePtr& probe : {filtered, sorted}) {
    const bool parted = probe == filtered;
    SCOPED_TRACE(parted ? "a part pipeline" : "a serial probe");
    for (const int64_t batch_size : {1, 3}) {
      const auto table = Run(PlanOf(full_of(probe), 4), batch_size);
      ASSERT_NE(table, nullptr);
      const auto left = Int64Column(*table, 0);
      const auto right = Int64Column(*table, 2);
      std::vector<Pair> pairs;
      pairs.reserve(left.size());
      for (std::size_t i = 0; i < left.size(); ++i) {
        pairs.emplace_back(left[i], right[i]);
      }
      std::ranges::sort(pairs);
      EXPECT_EQ(pairs, expected) << "batch " << batch_size;
    }
    ProfileNode profile;
    ASSERT_TRUE(BuildPhysicalPlan(PlanOf(full_of(probe), 4), &profile).ok());
    EXPECT_EQ(profile.name(), parted ? "RightJoin" : "HashJoin");
    EXPECT_TRUE(profile.detail().contains("Join FULL build=right")) << profile.detail();
  }
}

TEST_F(PhysicalPlannerTest, FullJoinProvesUniqueBuildOnlyForBothProjectedGroupingKeys) {
  using Values = std::vector<std::optional<int64_t>>;
  const auto scan = [](const Values& a, const Values& b) {
    const auto schema =
        arrow::schema({arrow::field("x", arrow::int64()), arrow::field("y", arrow::int64())});
    auto batch =
        arrow::RecordBatch::Make(schema, Narrow<int64_t>(a.size()), {Int64s(a), Int64s(b)});
    auto table = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{std::move(batch)});
    return Node(plan::ScanNode{.table = std::move(table), .fields = {0, 1}});
  };
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto y = Column(1, "y", LogicalType::kBigInt);
  const std::optional<int64_t> null;
  const auto probe =
      Node(plan::SortNode{.input = scan({1, 1, null}, {2, 1, 4}), .keys = {{.column = x}}});
  const auto grouped =
      Node(plan::GroupAggregateNode{.input = scan({2, 2, 3, 4}, {1, 1, 1, null}), .keys = {x, y}});
  const auto window = Node(plan::WindowNode{
      .input = grouped, .calls = {{.kind = plan::WindowCall::Kind::kRank, .name = "rank"}}});
  // Keep the original x as a payload so we can identify each build row even when keys repeat.
  const auto project = [&](const plan::BoundColumn& second) {
    return plan::ProjectNode{.input = window, .columns = {y, second, x}};
  };
  using Pair = std::pair<std::optional<int64_t>, std::optional<int64_t>>;
  const auto check = [&](const plan::ProjectNode& build, bool proven, std::vector<Pair> expected,
                         bool null_equal = false) {
    SCOPED_TRACE(build.columns[1].name);
    const auto full = Node(plan::JoinNode{
        .kind = plan::JoinKind::kFull,
        .left = probe,
        .right = Node(build),
        .keys = {{.left = x, .right = x, .null_equal = null_equal}, {.left = y, .right = y}}});
    ProfileNode profile;
    auto op = BuildPhysicalPlan(PlanOf(full, 5), &profile);
    ASSERT_TRUE(op.ok()) << op.status();
    ExecContext ctx{.batch_size = 2};
    const auto result = Drain(**op, ctx);
    ASSERT_TRUE(result.ok()) << result.status();
    const auto* hash = profile.Child(1);
    ASSERT_EQ(hash->name(), "HashBuild");
    const auto metrics = hash->metrics();
    const auto found = std::ranges::find(metrics, "proven_unique", &ProfileMetric::name);
    EXPECT_EQ(found != metrics.end() && found->value > 0, proven);
    const auto left = Int64Column(**result, 1);
    const auto right = Int64Column(**result, 4);
    std::vector<Pair> actual;
    actual.reserve(left.size());
    for (std::size_t i = 0; i < left.size(); ++i) {
      actual.emplace_back(left[i], right[i]);
    }
    std::ranges::sort(actual);
    std::ranges::sort(expected);
    EXPECT_EQ(actual, expected);
  };
  // The repeated raw row forms one group. The two (NULL, 4) rows match only with NULL equality.
  check(project(x), true, {{2, 2}, {1, null}, {4, null}, {null, 3}, {null, 4}});
  check(project(x), false, {{2, 2}, {1, null}, {4, 4}, {null, 3}}, /*null_equal=*/true);

  // Repeating y, projecting RANK() OVER () or substituting a constant all map two groups to (1, 1).
  const std::vector<Pair> duplicates{{2, null}, {1, 2}, {1, 3}, {4, null}, {null, 4}};
  check(project(y), false, duplicates);
  check(project(Column(2, "rank", LogicalType::kBigInt)), false, duplicates);
  auto constant = project(x);
  constant.constants = {std::nullopt, BigInt(1), std::nullopt};
  check(constant, false, duplicates);
}

// A union none of whose branches is left is FALSE over a union of its first branch (ADR 0036's
// X7a): above the union, which ends every part pipeline, it reads nothing -- neither the branch's
// parts nor its join's build. FALSE on top of the branch instead still prepares the join's build
// and opens the parts of its probe, which is why the optimizer puts it above the union.
TEST_F(PhysicalPlannerTest, FalseAboveAUnionOfOneInputReadsNothing) {
  const auto x = Column(0, "x", LogicalType::kBigInt);
  // Every part of `table` fails when it is read.
  const auto broken = [](std::shared_ptr<MemoryTable> table) {
    for (int64_t part = 0; part < table->num_parts(); ++part) {
      table->FailPart(part);
    }
    return table;
  };
  const auto join_of = [&](const std::shared_ptr<MemoryTable>& probe,
                           const std::shared_ptr<MemoryTable>& build) {
    return Node(plan::JoinNode{
        .kind = plan::JoinKind::kInner,
        .left = Node(plan::ScanNode{.table = probe, .table_name = "t", .fields = {0, 1}}),
        .right = Node(plan::ScanNode{.table = build, .table_name = "r", .fields = {0, 1}}),
        .keys = {plan::JoinKey{.left = x, .right = x}},
        .build = plan::BuildSide::kRight});
  };
  const auto never = [](plan::LogicalNodePtr input) {
    return Node(
        plan::FilterNode{.input = std::move(input),
                         .predicates = {plan::Predicate{.kind = plan::Predicate::Kind::kFalse}}});
  };
  const auto one_input = [&](plan::LogicalNodePtr input) {
    return Node(plan::UnionAllNode{.inputs = {std::move(input)}, .columns = {{x}}});
  };

  const auto probe = broken(Table(/*split=*/true));
  const auto build = broken(Repeated());
  const auto rows = Run(PlanOf(never(one_input(join_of(probe, build)))));
  ASSERT_NE(rows, nullptr);
  EXPECT_EQ(rows->num_rows(), 0);
  EXPECT_TRUE(probe->scanned_parts().empty());
  EXPECT_TRUE(build->scanned_parts().empty());

  // FALSE on top of the branch: whether running it fails.
  const auto fails_below = [&](const std::shared_ptr<MemoryTable>& probe_table,
                               const std::shared_ptr<MemoryTable>& build_table) {
    auto op = BuildPhysicalPlan(PlanOf(one_input(never(join_of(probe_table, build_table)))));
    EXPECT_TRUE(op.ok()) << op.status().ToString();
    ExecContext ctx{.pool = arrow::default_memory_pool(), .batch_size = 3};
    return op.ok() && !Drain(**op, ctx).ok();
  };
  const auto broken_build = broken(Repeated());
  EXPECT_TRUE(fails_below(Table(/*split=*/true), broken_build)) << "the join's build is prepared";
  EXPECT_FALSE(broken_build->scanned_parts().empty());
  const auto broken_probe = broken(Table(/*split=*/true));
  EXPECT_TRUE(fails_below(broken_probe, Repeated())) << "the probe's parts are opened";
  EXPECT_FALSE(broken_probe->scanned_parts().empty());
}

// The first matching operator of a profile tree, depth first.
const ProfileNode* FindOperator(const ProfileNode& node, std::string_view name) {
  if (node.name() == name) {
    return &node;
  }
  for (const ProfileNode* child : node.children()) {
    if (const ProfileNode* found = FindOperator(*child, name)) {
      return found;
    }
  }
  return nullptr;
}

TEST_F(PhysicalPlannerTest, ReusesOnlyTheMatchingOuterBuildForGroupedMembership) {
  using Restriction = plan::JoinNode::Restriction;
  using Values = std::vector<std::optional<int64_t>>;
  const auto table = [](const Values& keys) {
    const auto schema = arrow::schema({arrow::field("x", arrow::int64())});
    auto batch = arrow::RecordBatch::Make(schema, Narrow<int64_t>(keys.size()), {Int64s(keys)});
    return std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{std::move(batch)});
  };
  const auto scan = [](const std::shared_ptr<MemoryTable>& source, ColumnId id) {
    return Node(plan::ScanNode{.table = source, .fields = {0}, .ids = {id}});
  };
  const auto filtered = [&](const std::shared_ptr<MemoryTable>& source, ColumnId id, int64_t min) {
    const auto keep = testing::Compare({.id = id}, plan::CompareOp::kGe, BigInt(min));
    return Node(plan::FilterNode{.input = scan(source, id), .predicates = {keep}});
  };
  enum class Case { kSafe, kGuarded, kExplicit, kNullEqual, kOtherTable, kOtherFilter, kOtherKey };
  for (const auto test : {Case::kSafe, Case::kGuarded, Case::kExplicit, Case::kNullEqual,
                          Case::kOtherTable, Case::kOtherFilter, Case::kOtherKey}) {
    SCOPED_TRACE(std::to_underlying(test));
    const auto bindings = Repeated();
    bindings->set_stats(false);  // Count every scan independently of part pruning.
    const auto lookup = table({1, 2, std::nullopt});
    const auto outer = Node(
        plan::JoinNode{.left = Node(plan::ScanNode{
                           .table = bindings, .fields = {0, 1}, .ids = {ColumnId{1}, ColumnId{2}}}),
                       .right = filtered(lookup, ColumnId{3}, 1),
                       .keys = {{.left = {.id = ColumnId{1}}, .right = {.id = ColumnId{3}}}}});

    // The clone omits the payload and has fresh IDs. Either side of its equality
    // supplies the same membership key, unless its lookup or restriction changed.
    const auto other = test == Case::kOtherTable ? table({2, std::nullopt}) : lookup;
    const int field = test == Case::kOtherKey ? 1 : 0;  // The other field contains -x.
    const auto copy =
        Node(plan::ScanNode{.table = bindings, .fields = {field}, .ids = {ColumnId{4}}});
    auto clone = Node(
        plan::JoinNode{.left = copy,
                       .right = filtered(other, ColumnId{5}, test == Case::kOtherFilter ? 2 : 1),
                       .keys = {{.left = {.id = ColumnId{4}}, .right = {.id = ColumnId{5}}}}});
    const plan::BoundColumn key{.id = ColumnId{6}};
    const bool remapped = test == Case::kGuarded;
    const auto restriction = remapped ? Restriction::kGuarded : Restriction::kSafe;
    if (remapped) {
      clone = Node(plan::ProjectNode{
          .input = clone, .columns = {{.index = 1, .id = ColumnId{5}}}, .ids = {ColumnId{9}}});
    }
    const plan::BoundColumn member{.id = remapped ? ColumnId{9} : ColumnId{4}};
    const auto semi = Node(plan::JoinNode{
        .kind = plan::JoinKind::kSemi,
        .left = scan(table({1, 1, 2, 3, 4, std::nullopt}), key.id),
        .right = clone,
        .keys = {{.left = key, .right = member, .null_equal = test == Case::kNullEqual}},
        .build = plan::BuildSide::kRight,
        .outer_key_restriction = test == Case::kExplicit ? Restriction::kNone : restriction});
    const auto grouped = Node(plan::GroupAggregateNode{
        .input = semi,
        .keys = {key},
        .key_ids = {ColumnId{7}},
        .aggregates = {{.kind = plan::AggKind::kCountStar, .id = ColumnId{8}}}});
    const auto joined =
        Node(plan::JoinNode{.left = outer,
                            .right = grouped,
                            .keys = {{.left = {.id = ColumnId{1}}, .right = {.id = ColumnId{7}}}},
                            .build = plan::BuildSide::kLeft});
    ProfileNode profile(true);
    auto op = BuildPhysicalPlan(PlanOf(joined, 5), &profile);
    ASSERT_TRUE(op.ok()) << op.status();
    const auto rows = Drain(**op, {.batch_size = 2});
    ASSERT_TRUE(rows.ok()) << rows.status();

    // Duplicates multiply the final rows, never the counts. Keys 3, 4 and NULL
    // must not reach the grouping even though the final join would hide them.
    const bool changed = test == Case::kOtherTable || test == Case::kOtherFilter;
    const auto keys = Int64Column(**rows, 0);
    const auto counts = Int64Column(**rows, 4);
    using Row = std::pair<std::optional<int64_t>, std::optional<int64_t>>;
    std::vector<Row> actual;
    actual.reserve(keys.size());
    for (std::size_t i = 0; i < keys.size(); ++i) {
      actual.emplace_back(keys[i], counts[i]);
    }
    std::ranges::sort(actual);
    const bool empty = test == Case::kOtherKey;
    std::vector<Row> expected;
    if (!empty) {
      expected = {{2, 1}, {2, 1}, {2, 1}};
      if (!changed) {
        expected.insert(expected.begin(), 2, Row{1, 2});
      }
    }
    EXPECT_EQ(actual, expected);
    const auto* group = FindOperator(profile, "PartGroupAggregate");
    ASSERT_NE(group, nullptr);
    EXPECT_EQ(group->rows(), empty ? 0 : (changed ? 1 : 2));
    const bool reuse = test == Case::kSafe || test == Case::kGuarded;
    EXPECT_EQ(bindings->scanned_parts().size(), reuse ? 3U : 6U);
    const auto metrics = group->metrics();
    const auto it = std::ranges::find(metrics, "reused_membership_build", &ProfileMetric::name);
    EXPECT_EQ(it == metrics.end() ? 0 : it->value, reuse ? 1 : 0);
    if (reuse) {
      const auto again = Drain(**op, {.batch_size = 2});
      ASSERT_TRUE(again.ok()) << again.status();
      EXPECT_TRUE((*again)->Equals(**rows));
      EXPECT_EQ(bindings->scanned_parts().size(), 6U);
    }
  }
}

TEST_F(PhysicalPlannerTest, ReusesOnlyCompleteUnmultipliedBuildRowsForGrouping) {
  enum class Case {
    kLeft,
    kRight,
    kDuplicateLookup,
    kDroppedValue,
    kRetainedString,
    kPrunedString,
    kStringLiteral,
    kFilteredGroup,
    kRetry,
    kExposed
  };
  for (const auto test : {Case::kLeft, Case::kRight, Case::kDuplicateLookup, Case::kDroppedValue,
                          Case::kRetainedString, Case::kPrunedString, Case::kStringLiteral,
                          Case::kFilteredGroup, Case::kRetry, Case::kExposed}) {
    SCOPED_TRACE(std::to_underlying(test));
    const bool string_tag = test == Case::kRetainedString || test == Case::kPrunedString;
    const auto schema =
        arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64()),
                       arrow::field("tag", string_tag ? arrow::binary() : arrow::int64())});
    const auto first = arrow::RecordBatch::Make(
        schema, 3,
        {Int64s({1, 2, std::nullopt}), Int64s({10, 20, 30}),
         string_tag ? testing::Strings({"a", std::nullopt, "b"}) : Int64s({90, 91, 92})});
    const auto last = arrow::RecordBatch::Make(
        schema, 3,
        {Int64s({3, 1, 1}), Int64s({40, std::nullopt, 7}),
         string_tag ? testing::Strings({"c", "d", "e"}) : Int64s({93, 94, 95})});
    const auto facts = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{first, last},
                                                     /*split=*/true);
    facts->set_stats(false);  // Count reads independently of part pruning.
    const bool duplicate = test == Case::kDuplicateLookup;
    const auto ids = duplicate ? Int64s({1, 1, 2, std::nullopt}) : Int64s({1, 2, std::nullopt});
    const auto dim = arrow::schema({arrow::field("id", arrow::int64())});
    const auto lookup = std::make_shared<MemoryTable>(
        dim, arrow::RecordBatchVector{arrow::RecordBatch::Make(dim, ids->length(), {ids})});
    const plan::BoundColumn fact_key{.id = ColumnId{1}};
    const auto build = Node(plan::JoinNode{
        .left = Node(plan::ScanNode{
            .table = facts, .fields = {0, 2, 1}, .ids = {fact_key.id, ColumnId{2}, ColumnId{3}}}),
        .right = Node(plan::ScanNode{.table = lookup, .fields = {0}, .ids = {ColumnId{4}}}),
        .keys = {{.left = fact_key, .right = {.id = ColumnId{4}}}}});

    // Both positions differ from the build. Map by table field, even with fresh IDs.
    const plan::BoundColumn value{.id = ColumnId{5}};
    const plan::BoundColumn key{.index = 1, .id = ColumnId{6}};
    auto input = Node(plan::ScanNode{.table = facts, .fields = {1, 0}, .ids = {value.id, key.id}});
    if (test == Case::kFilteredGroup) {
      input = Node(plan::FilterNode{
          .input = input,
          .predicates = {testing::Compare(value, plan::CompareOp::kGt, BigInt(7))}});
    }
    const plan::BoundColumn grouped_key{.id = ColumnId{7}};
    const auto groups = Node(plan::GroupAggregateNode{
        .input = input,
        .keys = {key},
        .key_ids = {grouped_key.id},
        .aggregates = {{.kind = plan::AggKind::kCount, .arg = value, .id = ColumnId{8}},
                       {.kind = plan::AggKind::kSum,
                        .arg = value,
                        .type = LogicalType::kHugeInt,
                        .id = ColumnId{9}}}});
    const bool right = test == Case::kRight;
    plan::JoinNode join{
        .left = right ? groups : build,
        .right = right ? build : groups,
        .keys = {{.left = right ? grouped_key : fact_key, .right = right ? fact_key : grouped_key}},
        .build = right ? plan::BuildSide::kRight : plan::BuildSide::kLeft};
    if (test == Case::kDroppedValue) {
      join.needed_above = {grouped_key.id, ColumnId{8}, ColumnId{9}};
    } else if (test == Case::kPrunedString) {
      join.needed_above = {ColumnId{3}, grouped_key.id, ColumnId{8}, ColumnId{9}};
    }
    const int offset = right ? 0 : 4;
    plan::ProjectNode project{
        .input = Node(std::move(join)),
        .columns = {{.index = offset, .id = grouped_key.id},
                    {.index = offset + 1, .id = ColumnId{8}},
                    {.index = offset + 2, .id = ColumnId{9}, .type = LogicalType::kHugeInt}},
        .ids = {ColumnId{10}, ColumnId{11}, ColumnId{12}}};
    // Both gathers and broadcasts can exceed the binary array limit when groups
    // share one output batch, even though grouping itself reads only integers.
    plan::AggregateCall count{.kind = plan::AggKind::kCountStar, .id = ColumnId{13}};
    if (test == Case::kRetainedString || test == Case::kStringLiteral) {
      count.kind = plan::AggKind::kCount;
      count.arg = plan::BoundColumn{.id = ColumnId{10}, .type = LogicalType::kVarchar};
      if (test == Case::kRetainedString) {
        project.columns.front() = {.index = 1, .id = ColumnId{2}, .type = LogicalType::kVarchar};
      } else {
        project.columns.front() = {.index = -1, .type = LogicalType::kVarchar};
        project.constants = {plan::Constant{.type = LogicalType::kVarchar, .value = "tag"},
                             std::nullopt, std::nullopt};
      }
    }
    const auto output = Node(std::move(project));
    const auto scalar = Node(plan::AggregateNode{
        .input = output,
        .aggregates = {
            count,
            {.kind = plan::AggKind::kMax,
             .arg = plan::BoundColumn{.index = 1, .id = ColumnId{11}},
             .id = ColumnId{14}},
            {.kind = plan::AggKind::kMin,
             .arg =
                 plan::BoundColumn{.index = 2, .id = ColumnId{12}, .type = LogicalType::kHugeInt},
             .type = LogicalType::kHugeInt,
             .id = ColumnId{15}}}});
    auto query = PlanOf(test == Case::kExposed ? output : scalar, 3);
    query.output.back().type = LogicalType::kHugeInt;
    ProfileNode profile(true);
    auto op = BuildPhysicalPlan(query, &profile);
    ASSERT_TRUE(op.ok()) << op.status();
    std::atomic<bool> used = false;
    ExecContext ctx{.batch_size = 2,
                    .multi_part_grouping_used = test == Case::kRetry ? nullptr : &used};
    const auto result = Drain(**op, ctx);
    ASSERT_TRUE(result.ok()) << result.status();

    // Duplicate lookup keys multiply the final matches but never the grouped values.
    if (test == Case::kExposed) {
      ASSERT_EQ((*result)->num_rows(), 4);
    } else {
      ASSERT_EQ((*result)->num_rows(), 1);
      const auto cell = [&](int c) {
        return (*result)->column(c)->GetScalar(0).ValueOrDie()->ToString();
      };
      EXPECT_EQ(cell(0), test == Case::kRetainedString ? "3" : (duplicate ? "7" : "4"));
      EXPECT_EQ(cell(1), test == Case::kFilteredGroup ? "1" : "2");
      EXPECT_EQ(cell(2), test == Case::kFilteredGroup ? "10" : "17");
    }
    const bool reuse = test == Case::kLeft || test == Case::kRight || test == Case::kPrunedString;
    EXPECT_EQ(facts->scanned_parts().size(), reuse ? 2U : 4U);
    const auto* group = FindOperator(profile, "PartGroupAggregate");
    ASSERT_NE(group, nullptr);
    const auto metrics = group->metrics();
    const auto it = std::ranges::find(metrics, "reused_build_rows", &ProfileMetric::name);
    ASSERT_EQ(it != metrics.end(), reuse);
    if (reuse) {
      EXPECT_EQ(it->value, 4);
    }
    if (reuse || test == Case::kExposed) {
      if (test == Case::kExposed) {
        ctx.multi_part_grouping_used = nullptr;
      }
      const auto again = Drain(**op, ctx);
      ASSERT_TRUE(again.ok()) << again.status();
      EXPECT_TRUE((*again)->Equals(**result));
      EXPECT_EQ(facts->scanned_parts().size(), reuse ? 4U : 8U);
    }
  }
}

TEST_F(PhysicalPlannerTest, PreservedCountBuildReusesKeysAndPadsUnmatchedBindings) {
  using Values = std::vector<std::optional<int64_t>>;
  const auto table = [](const Values& keys, const Values& values) {
    const auto schema =
        arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
    auto batch = arrow::RecordBatch::Make(schema, Narrow<int64_t>(keys.size()),
                                          {Int64s(keys), Int64s(values)});
    return std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{std::move(batch)});
  };
  const auto bindings = table({3, std::nullopt, 1, 1, 4}, {1, 2, 3, 4, 5});
  const auto facts = table({1, 1, 2, 4, std::nullopt}, {std::nullopt, 10, 20, std::nullopt, 50});
  const plan::BoundColumn key{.id = ColumnId{4}};
  const plan::BoundColumn value{.index = 1, .id = ColumnId{5}};
  const auto semi = Node(plan::JoinNode{
      .kind = plan::JoinKind::kSemi,
      .left = Node(plan::ScanNode{.table = facts, .fields = {0, 1}, .ids = {key.id, value.id}}),
      .right = Node(plan::ScanNode{.table = bindings, .fields = {0}, .ids = {ColumnId{3}}}),
      .keys = {{.left = key, .right = {.id = ColumnId{3}}}},
      .outer_key_restriction = plan::JoinNode::Restriction::kExact});
  const auto group = Node(plan::GroupAggregateNode{
      .input = semi,
      .keys = {key},
      .key_ids = {ColumnId{6}},
      .aggregates = {{.kind = plan::AggKind::kCountStar, .id = ColumnId{7}},
                     {.kind = plan::AggKind::kCount, .arg = value, .id = ColumnId{8}}}});
  const auto joined = Node(
      plan::JoinNode{.kind = plan::JoinKind::kLeft,
                     .left = Node(plan::ScanNode{
                         .table = bindings, .fields = {0, 1}, .ids = {ColumnId{1}, ColumnId{2}}}),
                     .right = group,
                     .keys = {{.left = {.id = ColumnId{1}}, .right = {.id = ColumnId{6}}}},
                     .build = plan::BuildSide::kLeft});

  // Sort by the binding's payload. Both copies of key 1 see the same counts, and
  // the existing group with no non-NULL values differs from a missing group.
  const auto ordered =
      Node(plan::SortNode{.input = joined, .keys = {{.column = {.index = 1, .id = ColumnId{2}}}}});
  ProfileNode profile(true);
  auto op = BuildPhysicalPlan(PlanOf(ordered, 5), &profile);
  ASSERT_TRUE(op.ok()) << op.status();
  EXPECT_NE(PhysicalDecision(profile, "keep_build", "count_membership"), nullptr);
  for (int run = 1; run <= 2; ++run) {
    const auto rows = Drain(**op, {.batch_size = 2});
    ASSERT_TRUE(rows.ok()) << rows.status();
    EXPECT_EQ(bindings->scans(), run);
    EXPECT_EQ(Int64Column(**rows, 0), (Values{3, std::nullopt, 1, 1, 4}));
    EXPECT_EQ(Int64Column(**rows, 1), (Values{1, 2, 3, 4, 5}));
    EXPECT_EQ(Int64Column(**rows, 2), (Values{std::nullopt, std::nullopt, 1, 1, 4}));
    EXPECT_EQ(Int64Column(**rows, 3), (Values{std::nullopt, std::nullopt, 2, 2, 1}));
    EXPECT_EQ(Int64Column(**rows, 4), (Values{std::nullopt, std::nullopt, 1, 1, 0}));
  }

  // A streaming LIMIT must still see the first binding, even though it has no match.
  const auto limited = Node(plan::LimitNode{.input = joined, .limit = 1});
  ProfileNode fallback(true);
  auto original = BuildPhysicalPlan(PlanOf(limited, 5), &fallback);
  ASSERT_TRUE(original.ok()) << original.status();
  EXPECT_NE(PhysicalDecision(fallback, "build_right", "early_stop"), nullptr);
  const auto first = Drain(**original, {.batch_size = 2});
  ASSERT_TRUE(first.ok()) << first.status();
  EXPECT_EQ(bindings->scans(), 4);
  EXPECT_EQ(Int64Column(**first, 0), (Values{3}));
  EXPECT_EQ(Int64Column(**first, 3), (Values{std::nullopt}));
}

class OrderedSumTest : public PhysicalPlannerTest {
 protected:
  using Values = std::vector<std::optional<int64_t>>;
  struct Part {
    Values keys;
    Values amounts;  // unscaled for DECIMAL
  };
  enum class Path { kOrdered, kFallback, kRetry, kOrdinary, kMissingStats, kVisible, kNullEqual };

  static void Check(const std::vector<Part>& parts, const Values& expected, Path path,
                    LogicalType amount = LogicalType::kBigInt,
                    plan::CompareOp comparison = plan::CompareOp::kGt,
                    std::optional<int64_t> single_batch_rows = std::nullopt) {
    SCOPED_TRACE(plan::ToString(amount));
    const bool decimal = amount == LogicalType::kDecimal;
    const LogicalType total =
        decimal ? LogicalType::Decimal(38, amount.scale()) : LogicalType::kHugeInt;
    // The scan reverses the fields. Key statistics must come from the second table column.
    const auto schema = arrow::schema(
        {arrow::field("amount", plan::ToArrow(amount)), arrow::field("x", arrow::int64())});
    arrow::RecordBatchVector batches;
    for (const auto& [keys, amounts] : parts) {
      ASSERT_EQ(keys.size(), amounts.size());
      std::shared_ptr<arrow::Array> values;
      if (decimal) {
        std::vector<std::optional<std::string>> text;
        for (const auto& value : amounts) {
          text.push_back(value ? std::optional(std::to_string(*value)) : std::nullopt);
        }
        values = testing::Decimals(amount, text);
      } else {
        values = Int64s(amounts);
      }
      batches.push_back(
          arrow::RecordBatch::Make(schema, Narrow<int64_t>(keys.size()), {values, Int64s(keys)}));
    }
    const auto table = std::make_shared<MemoryTable>(schema, std::move(batches), /*split=*/true);
    table->set_stats(path != Path::kMissingStats);
    const auto scan =
        Node(plan::ScanNode{.table = table, .fields = {1, 0}, .ids = {ColumnId{1}, ColumnId{2}}});
    const plan::BoundColumn x{.id = ColumnId{1}, .name = "x"};
    const plan::BoundColumn value{.index = 1, .id = ColumnId{2}, .name = "amount", .type = amount};
    const auto groups = Node(plan::GroupAggregateNode{
        .input = scan,
        .keys = {x},
        .key_ids = {ColumnId{3}},
        .aggregates = {
            {.kind = plan::AggKind::kSum, .arg = value, .type = total, .id = ColumnId{4}}}});
    const plan::BoundColumn sum{.index = 1, .id = ColumnId{4}, .name = "total", .type = total};
    const auto keep = testing::Compare(sum, comparison, {.type = total, .value = Int128{10}});
    const auto filtered = Node(plan::FilterNode{.input = groups, .predicates = {keep}});
    const auto keys = Node(plan::ProjectNode{
        .input = filtered, .columns = {{.id = ColumnId{3}, .name = "x"}}, .ids = {ColumnId{5}}});
    const auto probe =
        Node(plan::ScanNode{.table = Table(/*split=*/true), .fields = {0}, .ids = {ColumnId{6}}});
    const auto join = Node(plan::JoinNode{.kind = plan::JoinKind::kSemi,
                                          .left = probe,
                                          .right = keys,
                                          .keys = {{.left = {.id = ColumnId{6}},
                                                    .right = {.id = ColumnId{5}},
                                                    .null_equal = path == Path::kNullEqual}},
                                          .build = plan::BuildSide::kRight});
    const auto query = PlanOf(path == Path::kVisible ? keys : join);
    for (const int64_t batch_size : {1, 2, 64}) {
      SCOPED_TRACE(batch_size);
      ProfileNode profile(true);
      auto op = BuildPhysicalPlan(query, &profile);
      ASSERT_TRUE(op.ok()) << op.status();
      std::atomic<bool> used = false;
      ExecContext ctx{.batch_size = batch_size,
                      .multi_part_grouping_used = path == Path::kRetry ? nullptr : &used};
      const auto rows = Drain(**op, ctx);
      ASSERT_TRUE(rows.ok()) << rows.status();
      EXPECT_EQ(used.load(), path == Path::kOrdered);
      auto actual = Int64Column(**rows);
      std::ranges::sort(actual);
      EXPECT_EQ(actual, expected);
      const auto* group = FindOperator(profile, "PartGroupAggregate");
      ASSERT_NE(group, nullptr);
      ASSERT_NE(group->choices(), nullptr);
      EXPECT_EQ(group->choices()->group_layout == "ordered_sum_candidate",
                path == Path::kOrdered || path == Path::kFallback || path == Path::kRetry);
      const auto metrics = group->metrics();
      const auto metric = [&metrics](std::string_view name) {
        const auto it = std::ranges::find(metrics, name, &ProfileMetric::name);
        return it == metrics.end() ? 0 : it->value;
      };
      EXPECT_EQ(metric("ordered_sum"), path == Path::kOrdered ? 1 : 0);
      EXPECT_EQ(metric("ordered_sum_fallback"), path == Path::kFallback ? 1 : 0);
      if (single_batch_rows) {
        const auto* build = FindOperator(profile, "HashBuild");
        ASSERT_NE(build, nullptr);
        EXPECT_EQ(build->rows(), *single_batch_rows);
        const auto build_metrics = build->metrics();
        const auto tasks = std::ranges::find(build_metrics, "parts", &ProfileMetric::name);
        ASSERT_NE(tasks, build_metrics.end());
        EXPECT_EQ(tasks->value, 1);
      }
    }
  }
};

TEST_F(OrderedSumTest, CombinesSmallPartsIntoOneJoinBuildTask) {
  // Each part has one interior group. The negative keys all pass HAVING but never match
  // the probe, so check the size of the build as well as the surviving probe rows.
  constexpr int64_t kParts = 128;
  std::vector<Part> parts;
  for (int64_t key = -3 * kParts; key < 0; key += 3) {
    parts.push_back({.keys = {key, key + 1, key + 2}, .amounts = {11, 11, 11}});
  }
  parts.push_back({.keys = {0, 1, 2}, .amounts = {11, 12, 5}});
  parts.push_back({.keys = {2, 3, 4}, .amounts = {6, std::nullopt, 20}});
  parts.push_back({.keys = {4, 5, 6}, .amounts = {-10, 15, 12}});
  const Values expected = {0, 1, 2, 5, 6};
  Check(parts, expected, Path::kOrdered, LogicalType::kBigInt, plan::CompareOp::kGt,
        (3 * kParts) + Narrow<int64_t>(expected.size()));
  Check(parts, expected, Path::kRetry);
}

TEST_F(OrderedSumTest, CompletesBoundaryGroupsBeforeComparingNullableSums) {
  // Key 2 reaches 11 only across four parts. Key 4 falls back to 10 after a negative
  // contribution. Keys 0, 1 and 6 have only NULLs and must fail both comparisons.
  constexpr auto kNull = std::nullopt;
  const std::vector<Part> parts = {
      {.keys = {0, 0, 1, 1, 2}, .amounts = {kNull, kNull, kNull, kNull, 1}},
      {.keys = {2, 2, 2}, .amounts = {2, kNull, 2}},
      {.keys = {2, 2, 2}, .amounts = {kNull, 3, kNull}},
      {.keys = {2, 2, 3, 3, 3, 4}, .amounts = {1, 2, 8, kNull, 2, 20}},
      {.keys = {4, 4, 5, 5, 6}, .amounts = {-10, kNull, 7, 4, kNull}},
      {.keys = {6, 6, 7, 7, 8, 8, 8}, .amounts = {kNull, kNull, 20, -11, 11, kNull, 0}}};
  for (const auto type : {LogicalType(LogicalType::kBigInt), LogicalType::Decimal(8, 2)}) {
    Check(parts, {2, 5, 8}, Path::kOrdered, type);
    Check(parts, {3, 4, 7}, Path::kOrdered, type, plan::CompareOp::kLe);
  }
}

TEST_F(OrderedSumTest, AccumulatesBeyondInt64WithinAndAcrossParts) {
  Check({{.keys = {0, 0, 1}, .amounts = {kTwoTo62, kTwoTo62, kTwoTo62}},
         {.keys = {1, 2}, .amounts = {kTwoTo62, 10}}},
        {0, 1}, Path::kOrdered);
}

TEST_F(OrderedSumTest, RestartsWhenAnAccuratelyBoundedPartIsOutOfOrder) {
  // At batch size two the descent from 4 to 3 is between batches. The second 4
  // brings its sum below the threshold after the first 4 alone would have passed.
  Check({{.keys = {0, 1}, .amounts = {11, 7}},
         {.keys = {1, 2, 2}, .amounts = {4, 7, 2}},
         {.keys = {2, 4, 3, 4, 5}, .amounts = {2, 12, 5, -3, 11}},
         {.keys = {5, 6}, .amounts = {-1, 12}}},
        {0, 1, 2, 6}, Path::kFallback);
}

TEST_F(OrderedSumTest, RequiresNonoverlappingKeyBoundsAndHiddenGroupOrder) {
  const std::vector<Part> ordered = {{.keys = {1, 2}, .amounts = {11, 7}},
                                     {.keys = {2, 3}, .amounts = {4, 12}}};
  Check(ordered, {1, 2, 3}, Path::kVisible);
  Check(ordered, {1, 2, 3}, Path::kRetry);
  Check(ordered, {1, 2, 3}, Path::kMissingStats);
  Check(ordered, {1, 2, 3}, Path::kNullEqual);
  Check({{.keys = {1, 2, 3}, .amounts = {11, 7, 12}}, {.keys = {2, 3, 4}, .amounts = {4, -2, 11}}},
        {1, 2, 4}, Path::kOrdinary);
  Check({{.keys = {1, 2}, .amounts = {11, 7}},
         {.keys = {2, std::nullopt, 3}, .amounts = {4, 13, 12}}},
        {1, 2, 3}, Path::kOrdinary);
}

// The guard between a recorded `needed_above` and a dropped live column (ADR 0020). The set is ids,
// so a consumer has to establish that it describes the node it is holding: if any id in it is not
// one the Filter outputs, the set was recorded against some other shape of this plan and **every**
// column is kept. Without that, an id the set does not mention reads as unneeded, and a column
// dropped on that basis is a NULL in an answer that nothing downstream can notice.
TEST_F(PhysicalPlannerTest, AFilterWhoseRecordedSetNamesAForeignIdKeepsEveryColumn) {
  auto table = Table(/*split=*/true);
  table->set_scan_filter(true);
  const auto scan_of = [&](std::optional<std::vector<plan::ColumnId>> needed_above) {
    auto scan = Node(plan::ScanNode{.table = table,
                                    .table_name = "t",
                                    .fields = {0, 1},
                                    .ids = {plan::ColumnId{1}, plan::ColumnId{2}},
                                    .span = {}});
    // x > 0 over field 0, which nothing above reads: droppable exactly when the set is trusted.
    plan::Predicate greater{
        .kind = plan::Predicate::Kind::kCompare,
        .column = plan::BoundColumn{.index = 0,
                                    .id = plan::ColumnId{1},
                                    .name = "x",
                                    .type = plan::LogicalType::kBigInt},
        .op = plan::CompareOp::kGt,
        .constant = plan::Constant{.type = plan::LogicalType::kBigInt, .value = Int128{0}}};
    return Node(plan::FilterNode{.input = std::move(scan),
                                 .predicates = {std::move(greater)},
                                 .needed_above = std::move(needed_above),
                                 .span = {}});
  };
  // The set as Prune would record it: the second column is read above, the first by the predicate
  // alone. Then the same set with one id this Filter does not output.
  for (const bool foreign : {false, true}) {
    SCOPED_TRACE(foreign ? "an id the Filter does not output" : "a set of its own ids");
    std::vector<plan::ColumnId> needed = {plan::ColumnId{2}};
    if (foreign) {
      needed.push_back(plan::ColumnId{99});
    }
    ProfileNode root;
    auto op = BuildPhysicalPlan(PlanOf(scan_of(needed), 2), &root);
    ASSERT_TRUE(op.ok()) << op.status().ToString();
    ExecContext ctx{.pool = arrow::default_memory_pool(), .batch_size = 64};
    auto rows = Drain(**op, ctx);
    ASSERT_TRUE(rows.ok()) << rows.status().ToString();
    // `y` is read above and carries its values either way -- a dropped live column would show up
    // here as a NULL, which is the failure this guard exists to prevent.
    EXPECT_EQ(Int64Column(**rows, 1),
              (std::vector<std::optional<int64_t>>{10, 20, std::nullopt, 40, 50, std::nullopt, 70,
                                                   80, std::nullopt}));
    // `x` is the predicate's own column: dropped where the set is trusted, carried where it is not.
    const std::vector<std::optional<int64_t>> absent(9, std::nullopt);
    const std::vector<std::optional<int64_t>> present = {1, 2, 3, 4, 5, 6, 7, 8, 9};
    EXPECT_EQ(Int64Column(**rows, 0), foreign ? present : absent);
    const ProfileNode* scan = FindOperator(root, "Scan");
    ASSERT_NE(scan, nullptr);
    int64_t filter_only = 0;
    for (const ProfileMetric& metric : scan->metrics()) {
      if (metric.name == "cols_filter_only") {
        filter_only = metric.value;
      }
    }
    EXPECT_EQ(filter_only, foreign ? 0 : 1)
        << "a foreign id abandons the whole set rather than dropping what it does not mention";
  }
}

}  // namespace
}  // namespace antb1::exec
