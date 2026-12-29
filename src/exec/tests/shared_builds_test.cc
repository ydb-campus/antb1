// Computing a repeated sub-plan once (docs/adr/0030-shared-sub-plans.md, E2).
//
// These bind SQL rather than hand-building plans, which is unusual for an exec test and necessary:
// the pass that finds repeated sub-plans matches columns by where they come from, and that is
// derived from the ColumnIds the binder mints. A hand-built plan leaves them unset, so nothing
// would ever be found to share and the test would pass while testing nothing.

#include "../shared_builds.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/api.h>
#include <gtest/gtest.h>

#include "antb1/common/narrow.h"
#include "antb1/exec/key_filter.h"
#include "antb1/exec/memory_budget.h"
#include "antb1/exec/operator.h"
#include "antb1/exec/physical_planner.h"
#include "antb1/exec/profile.h"
#include "antb1/exec/table_scan.h"
#include "antb1/plan/binder.h"
#include "antb1/plan/catalog.h"
#include "antb1/plan/explain.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/plan_options.h"
#include "antb1/plan/planner_trace.h"
#include "antb1/plan/shared_sub_plans.h"
#include "antb1/sql/parser.h"

#include "../deferred_dimension_join.h"
#include "../group_key_dictionary.h"
#include "../part_operators.h"
#include "exec_test_util.h"
#include "runtime_choice.h"

namespace antb1::exec {
namespace {

using testing::MemoryTable;

// As AggregateFilterTest: the kernels need arrow::compute::Initialize, which ExecTest does.
class SharedBuildsTest : public testing::ExecTest {};

// Three batches of `k` (a BIGINT with repeats, so a GROUP BY reduces) and `v`.
std::shared_ptr<MemoryTable> KeyedTable(bool null_join_key = false, int64_t copies = 1) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  arrow::RecordBatchVector batches;
  for (int64_t part = 0; part < 3; ++part) {
    std::vector<std::optional<int64_t>> keys;
    std::vector<std::optional<int64_t>> values;
    for (int64_t r = 0; r < 20 * copies; ++r) {
      keys.emplace_back(((part * 20) + r) % 7);
      values.emplace_back(null_join_key && part == 0 && r == 0 ? std::nullopt
                                                               : std::optional(r % 20));
    }
    batches.push_back(arrow::RecordBatch::Make(
        schema, 20 * copies, arrow::ArrayVector{testing::Int64s(keys), testing::Int64s(values)}));
  }
  return std::make_shared<MemoryTable>(schema, std::move(batches), /*split=*/true);
}

// The plan of `sql` over `table` registered as "t", optimized as the engine would.
arrow::Result<plan::LogicalPlan> PlanOf(std::string_view sql,
                                        const std::shared_ptr<MemoryTable>& table) {
  plan::Catalog catalog;
  ARROW_RETURN_NOT_OK(catalog.Register("t", table));
  const auto parsed = sql::Parse(sql);
  if (!parsed.has_value()) {
    return arrow::Status::Invalid("parse failed");
  }
  return plan::BindAndOptimize(*parsed, catalog);
}

struct ExecutionResult {
  std::shared_ptr<arrow::Table> rows;
  int parts_scanned = 0;               // how many part scans the base table served
  std::optional<int64_t> shared_rows;  // the profile's count, absent when nothing was shared
  int64_t shared_fallbacks = 0;
};

arrow::Result<ExecutionResult> ExecutePlan(const plan::LogicalPlan& plan,
                                           const std::shared_ptr<MemoryTable>& table) {
  ProfileNode profile;
  ARROW_ASSIGN_OR_RAISE(std::unique_ptr<Operator> op, BuildPhysicalPlan(plan, &profile));
  MemoryBudget budget(int64_t{1024} * 1024 * 1024);
  ExecContext ctx{.pool = arrow::default_memory_pool(), .budget = &budget};
  ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Table> rows, Drain(*op, ctx));
  std::optional<int64_t> shared_rows;
  int64_t shared_fallbacks = 0;
  for (const ProfileMetric& metric : profile.metrics()) {
    if (metric.name == "shared_rows") {
      shared_rows = metric.value;
    } else if (metric.name == "shared_fallbacks") {
      shared_fallbacks = metric.value;
    }
  }
  return ExecutionResult{.rows = std::move(rows),
                         .parts_scanned = static_cast<int>(table->scanned_parts().size()),
                         .shared_rows = shared_rows,
                         .shared_fallbacks = shared_fallbacks};
}

arrow::Result<ExecutionResult> Execute(std::string_view sql,
                                       const std::shared_ptr<MemoryTable>& table) {
  ARROW_ASSIGN_OR_RAISE(const plan::LogicalPlan plan, PlanOf(sql, table));
  return ExecutePlan(plan, table);
}

// Two branches read the same event row groups through different slices of a lookup. Keep
// a double subtotal per original row group, including when a lookup key matches both slices.
struct PeriodSums {
  std::shared_ptr<MemoryTable> events;
  plan::Catalog catalog;

  PeriodSums() {
    const auto schema =
        arrow::schema({arrow::field("account", arrow::int64()), arrow::field("day", arrow::int64()),
                       arrow::field("amount", arrow::float64())});
    arrow::RecordBatchVector parts;
    for (const double leading : {1e16, -1e16}) {
      parts.push_back(arrow::RecordBatch::Make(
          schema, 5,
          {testing::Int64s({0, 0, 1, 2, 3}), testing::Int64s({1, 1, 2, 2, 9}),
           testing::ArrayOf<arrow::DoubleBuilder, double>(arrow::float64(),
                                                          {leading, 1., 2., std::nullopt, 3.})}));
    }
    events = std::make_shared<MemoryTable>(schema, std::move(parts), true);
    const auto lookup =
        arrow::schema({arrow::field("day", arrow::int64()), arrow::field("period", arrow::int64()),
                       arrow::field("weight", arrow::float64())});
    auto rows = arrow::RecordBatch::Make(
        lookup, 5,
        {testing::Int64s({1, 1, 2, 2, 2}), testing::Int64s({5, 7, 5, 7, 5}),
         testing::ArrayOf<arrow::DoubleBuilder, double>(arrow::float64(), {1., 1., 1., 1., 1.})});
    EXPECT_TRUE(catalog.Register("events", events).ok());
    EXPECT_TRUE(catalog
                    .Register("bands", std::make_shared<MemoryTable>(
                                           lookup, arrow::RecordBatchVector{rows}, true))
                    .ok());
  }

  static std::string Branch(int period, std::string_view lookup) {
    return std::format(
        "SELECT e.account AS k, b.period AS p, SUM(e.amount * b.weight) AS amount "
        "FROM events e JOIN {} b ON e.day=b.day WHERE b.period={} GROUP BY e.account,b.period",
        lookup, period);
  }

  arrow::Result<plan::LogicalPlan> Query(std::string_view sql, bool large) const {
    events->set_claimed_rows(large ? 20'000'000 : 100);
    const auto parsed = sql::Parse(sql);
    if (!parsed) {
      return arrow::Status::Invalid("parse failed");
    }
    return plan::BindAndOptimize(*parsed, catalog);
  }

  arrow::Result<plan::LogicalPlan> Plan(int right_period, bool large,
                                        std::string_view lookup = "bands") const {
    return Query(std::format("SELECT a.k AS k, a.amount AS x, b.amount AS y FROM ({}) a JOIN "
                             "({}) b ON a.k=b.k ORDER BY k,x,y",
                             Branch(5, lookup), Branch(right_period, lookup)),
                 large);
  }
};

int64_t MetricSum(const ProfileNode& node, std::string_view name) {
  int64_t result = 0;
  for (const auto& metric : node.metrics()) {
    if (metric.name == name) {
      result += metric.value;
    }
  }
  for (const auto& child : node.children()) {
    result += MetricSum(*child, name);
  }
  return result;
}

bool HasPhysicalChoice(const ProfileNode& node, std::string_view rule, std::string_view reason) {
  if (node.choices() != nullptr &&
      std::ranges::any_of(node.choices()->decisions, [&](const OperatorDecision& event) {
        return event.phase == "physical" && event.rule == rule && event.reason == reason;
      })) {
    return true;
  }
  if (node.shared_producer() != nullptr &&
      HasPhysicalChoice(*node.shared_producer(), rule, reason)) {
    return true;
  }
  return std::ranges::any_of(
      node.children(), [&](const auto* child) { return HasPhysicalChoice(*child, rule, reason); });
}

TEST_F(SharedBuildsTest, TraceExplainsDistinctGroupingAndFilterOnlyColumns) {
  const auto table = KeyedTable();
  const auto plan = PlanOf("SELECT COUNT(DISTINCT k) FROM t WHERE v > 3", table);
  ASSERT_TRUE(plan.ok()) << plan.status();
  ProfileNode trace(true);
  auto op = BuildPhysicalPlan(*plan, &trace);
  ASSERT_TRUE(op.ok()) << op.status();
  EXPECT_TRUE(HasPhysicalChoice(trace, "distinct_argument", "same_column"));
  EXPECT_TRUE(HasPhysicalChoice(trace, "aggregate_path", "group_then_count"));
  EXPECT_TRUE(HasPhysicalChoice(trace, "group_strategy", "adaptive"));
  EXPECT_TRUE(HasPhysicalChoice(trace, "scan_predicate", "pushable"));
  EXPECT_TRUE(HasPhysicalChoice(trace, "filter_only", "predicate_only"));
  const auto filtered = Drain(**op, ExecContext{});
  ASSERT_TRUE(filtered.ok()) << filtered.status();

  table->set_scan_filter(false);
  ProfileNode no_decoder(true);
  auto plain = BuildPhysicalPlan(*plan, &no_decoder);
  ASSERT_TRUE(plain.ok()) << plain.status();
  EXPECT_TRUE(HasPhysicalChoice(no_decoder, "filter_placement", "no_decoder"));
  EXPECT_FALSE(HasPhysicalChoice(no_decoder, "filter_only", "predicate_only"));
  const auto result = Drain(**plain, ExecContext{});
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_TRUE((*filtered)->Equals(**result));
}

TEST_F(SharedBuildsTest, RoutesExclusiveConditionalSumsOnOriginalValues) {
  const auto decimal = plan::ToArrow(plan::LogicalType::Decimal(12, 2));
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("tag", arrow::binary()),
                     arrow::field("amount", decimal)});
  std::vector<std::optional<int64_t>> keys;
  std::vector<std::optional<std::string>> tags;
  std::vector<std::optional<std::string>> amounts;
  for (int i = 0; i < 400; ++i) {
    keys.emplace_back(1);
    tags.emplace_back("x");
    amounts.emplace_back("10");
  }
  keys.insert(keys.end(), {1, 1, 2, 2, 3, 4});
  tags.insert(tags.end(), {"y", "x", "other", std::nullopt, "x", "y"});
  amounts.insert(amounts.end(), {"0", "-15", "100", "200", std::nullopt, "7"});
  const auto batch = arrow::RecordBatch::Make(
      schema, Narrow<int64_t>(keys.size()),
      {testing::Int64s(keys), testing::Strings(tags), testing::Decimals(12, 2, amounts)});
  const auto table = std::make_shared<MemoryTable>(
      schema, arrow::RecordBatchVector{batch->Slice(0, 300), batch->Slice(300)}, /*split=*/true);

  constexpr std::string_view kQuery =
      "SELECT k, SUM(CASE WHEN {} THEN amount ELSE {} END) AS a,"
      " SUM(CASE WHEN tag='y' THEN amount END) AS b FROM t GROUP BY k ORDER BY k";
  auto run = [&](const std::shared_ptr<MemoryTable>& source, int64_t batch_size,
                 std::string_view condition, std::string_view otherwise,
                 ProfileNode& profile) -> arrow::Result<std::shared_ptr<arrow::Table>> {
    ARROW_ASSIGN_OR_RAISE(const auto plan,
                          PlanOf(std::format(kQuery, condition, otherwise), source));
    ARROW_ASSIGN_OR_RAISE(auto op, BuildPhysicalPlan(plan, &profile));
    ExecContext ctx{.batch_size = batch_size};
    return Drain(*op, ctx);
  };
  for (const std::string_view otherwise : {"NULL", "0"}) {
    SCOPED_TRACE(otherwise);
    ProfileNode routed_profile(true);
    ProfileNode control_profile;
    const auto routed = run(table, 1024, "tag='x'", otherwise, routed_profile);
    ASSERT_TRUE(routed.ok()) << routed.status();
    const auto control = run(table, 1024, "tag IN ('x','never')", otherwise, control_profile);
    ASSERT_TRUE(control.ok()) << control.status();
    EXPECT_TRUE((*routed)->Equals(**control));
    EXPECT_EQ(MetricSum(routed_profile, "routed_sums"), otherwise == "NULL" ? 2 : 0);
    EXPECT_EQ(MetricSum(control_profile, "routed_sums"), 0);
    EXPECT_EQ(HasPhysicalChoice(routed_profile, "routed_sums", "disjoint_buckets"),
              otherwise == "NULL");
    EXPECT_FALSE(HasPhysicalChoice(control_profile, "routed_sums", "disjoint_buckets"));
  }

  for (std::size_t i = 0; i < keys.size(); ++i) {
    keys[i] = Narrow<int64_t>(i);
  }
  const auto distinct = batch->SetColumn(0, schema->field(0), testing::Int64s(keys)).ValueOrDie();
  const auto many_groups =
      std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{distinct}, /*split=*/true);
  ProfileNode routed_profile;
  ProfileNode control_profile;
  const auto routed = run(many_groups, 64, "tag='x'", "NULL", routed_profile);
  ASSERT_TRUE(routed.ok()) << routed.status();
  const auto control = run(many_groups, 64, "tag IN ('x','never')", "NULL", control_profile);
  ASSERT_TRUE(control.ok()) << control.status();
  EXPECT_TRUE((*routed)->Equals(**control));
  EXPECT_EQ(MetricSum(routed_profile, "routed_sums"), 2);
  EXPECT_GT(MetricSum(routed_profile, "raw_rows"), 0);
}

TEST_F(SharedBuildsTest, DeclinesConditionalSumsOutsideTheRoutingShape) {
  const auto wide = testing::Decimals(19, 2, {"1", "2", "3"});
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("tag", arrow::binary()),
                     arrow::field("other_tag", arrow::binary()),
                     arrow::field("amount", arrow::int64()), arrow::field("wide", wide->type())});
  const auto batch = arrow::RecordBatch::Make(
      schema, 3,
      {testing::Int64s({1, 1, 2}), testing::Strings({"a", "b", "c"}),
       testing::Strings({"b", "c", "a"}), testing::Int64s({1, 2, 3}), wide});
  const auto table =
      std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, /*split=*/true);
  constexpr std::string_view kFirst = "SUM(CASE WHEN tag='a' THEN amount END)";
  constexpr std::string_view kHugeSums =
      "SUM(CASE WHEN tag='a' THEN CAST(amount AS HUGEINT) END), "
      "SUM(CASE WHEN tag='b' THEN CAST(amount AS HUGEINT) END)";
  const std::vector<std::string> cases{
      std::format("{}, SUM(CASE WHEN tag='a' THEN amount ELSE NULL END)", kFirst),
      std::format("{}, SUM(CASE WHEN other_tag='b' THEN amount END)", kFirst),
      std::format("{}, SUM(CASE WHEN tag='b' THEN k END)", kFirst),
      std::format("{}, SUM(CASE WHEN tag<>'a' THEN amount END)", kFirst),
      "SUM(CASE WHEN tag='a' THEN wide END), SUM(CASE WHEN tag='b' THEN wide END)",
      std::string(kHugeSums),
  };
  auto run = [&](std::string_view sums, int64_t expected_routed) {
    SCOPED_TRACE(sums);
    const auto plan = PlanOf(std::format("SELECT k, {} FROM t GROUP BY k", sums), table);
    ASSERT_TRUE(plan.ok()) << plan.status();
    ProfileNode profile;
    auto op = BuildPhysicalPlan(*plan, &profile);
    ASSERT_TRUE(op.ok()) << op.status();
    ExecContext ctx;
    ASSERT_TRUE(Drain(**op, ctx).ok());
    EXPECT_EQ(MetricSum(profile, "routed_sums"), expected_routed);
  };
  run(std::format("{}, SUM(CASE WHEN tag='b' THEN amount END)", kFirst), 2);
  for (const auto& sums : cases) {
    run(sums, 0);
  }
  std::string sums(kFirst);
  for (const char tag : std::string_view("bcdefghi")) {
    sums += std::format(", SUM(CASE WHEN tag='{}' THEN amount END)", tag);
  }
  run(sums, 0);
}

arrow::Result<std::shared_ptr<arrow::Table>> RunPeriods(const plan::LogicalPlan& plan,
                                                        ProfileNode& profile, MemoryBudget& budget,
                                                        int64_t batch_size = 1,
                                                        std::atomic<bool>* omitted = nullptr) {
  ARROW_ASSIGN_OR_RAISE(auto op, BuildPhysicalPlan(plan, &profile));
  ExecContext ctx{.pool = &budget,
                  .batch_size = batch_size,
                  .budget = &budget,
                  .unused_key_filter_used = omitted};
  return Drain(*op, ctx);
}

const ProfileNode* FindSharedProducer(const ProfileNode& node) {
  if (const auto* producer = node.shared_producer(); producer != nullptr) {
    return producer;
  }
  for (const auto* input : node.children()) {
    if (const auto* producer = FindSharedProducer(*input); producer != nullptr) {
      return producer;
    }
  }
  return nullptr;
}

int64_t PreaggregatedLookupRows(const ProfileNode& node) {
  int64_t result = 0;
  for (const auto* input : node.children()) {
    if (node.name() == "HashJoin" && input->name() == "PartGroupAggregate") {
      result += input->rows();
    }
    result += PreaggregatedLookupRows(*input);
  }
  return result;
}

struct PhysicalPreview final : plan::PlannerTraceSink, plan::PlanningObserver {
  int stop = 0;
  std::vector<plan::TraceEvent> steps;
  std::vector<plan::LogicalNodePtr> roots;
  bool proved_rank_keys = false;
  bool rejected_rank_shift = false;
  void OnEvent(const plan::TraceEvent& event) override {
    if (event.rule == "rank_neighbors" && event.reason == "covers_group_keys") {
      ASSERT_FALSE(steps.empty());
      EXPECT_EQ(steps.back().step, 2);  // Producer eligibility is established during P3.
      proved_rank_keys = true;
    }
    if (event.rule == "rank_neighbors" && event.reason == "rank_shift") {
      EXPECT_EQ(event.outcome, plan::TraceOutcome::kRejected);
      ASSERT_FALSE(steps.empty());
      EXPECT_EQ(steps.back().step, 4);  // After join preparation and before the rank pause.
      rejected_rank_shift = true;
    }
  }
  bool Pause(const plan::TraceEvent& step, const plan::LogicalNodePtr& root) override {
    EXPECT_EQ(step.phase, "physical");
    EXPECT_EQ(step.step, 2 + Narrow<int>(steps.size()));
    steps.push_back(step);
    roots.push_back(root);
    return step.step != stop;
  }
};

int CountReaders(const plan::LogicalNodePtr& node, std::string_view name) {
  if (const auto* scan = std::get_if<plan::ScanNode>(node.get())) {
    return scan->table_name == name ? 1 : 0;
  }
  int count = 0;
  for (const auto& input : plan::InputsOf(*node)) {
    count += CountReaders(input, name);
  }
  return count;
}

TEST_F(SharedBuildsTest, LiveGuardSkipsSchemaProbeAndDoesNotRetryAStoppedCandidate) {
  PeriodSums fixture;
  const auto query = fixture.Plan(7, true);
  ASSERT_TRUE(query.ok()) << query.status();
  for (const int stop : {3, 0}) {
    SCOPED_TRACE(stop);
    ProfileNode profile(true);
    PhysicalPreview preview;
    preview.stop = stop;
    plan::PlannerTrace trace(preview, {}, &preview);
    trace.Start();
    const auto op = BuildPhysicalPlan(*query, &profile, &trace);
    trace.Finish(op.ok());
    if (stop == 0) {
      ASSERT_TRUE(op.ok()) << op.status();
      EXPECT_EQ(profile.name(), "SharedGroupPartitions");
    } else {
      EXPECT_TRUE(op.status().IsCancelled()) << op.status();
      ASSERT_NE(profile.choices(), nullptr);
      EXPECT_TRUE(profile.choices()->declined_guard.empty());
    }
    ASSERT_EQ(preview.steps.size(), stop == 0 ? 4U : 2U);
    EXPECT_EQ(preview.steps[0].reason, "group_partitions");
    EXPECT_EQ(preview.steps[1].outcome, plan::TraceOutcome::kApplied);
    EXPECT_EQ(CountReaders(preview.roots[0], "shared"), 0);
    EXPECT_EQ(CountReaders(preview.roots[1], "shared"), 2);
  }
  EXPECT_EQ(fixture.events->scans(), 0);
  EXPECT_TRUE(fixture.events->scanned_parts().empty());
}

TEST_F(SharedBuildsTest, OneScanKeepsEachPartitionSumNullsAndJoinMultiplicity) {
  PeriodSums fixture;
  MemoryBudget budget(std::nullopt);
  ProfileNode ordinary;
  auto small = fixture.Plan(7, false);
  ASSERT_TRUE(small.ok()) << small.status();
  auto expected = RunPeriods(*small, ordinary, budget);
  ASSERT_TRUE(expected.ok()) << expected.status();
  EXPECT_EQ(fixture.events->scanned_parts().size(), 4U);
  ProfileNode shared;
  auto plan = fixture.Plan(7, true);
  ASSERT_TRUE(plan.ok()) << plan.status();
  ASSERT_TRUE(std::ranges::any_of(plan::MaterializableSubPlans(*plan),
                                  &plan::SharedSubPlan::widens_join_build));
  auto got = RunPeriods(*plan, shared, budget);
  ASSERT_TRUE(got.ok()) << got.status();
  EXPECT_EQ(fixture.events->scanned_parts().size(), 6U);
  EXPECT_EQ(MetricSum(shared, "split_scan_parts"), 2);
  const auto first_rows = MetricSum(shared, "split_rows_0");
  const auto second_rows = MetricSum(shared, "split_rows_1");
  EXPECT_EQ(std::min(first_rows, second_rows), 8);
  EXPECT_EQ(std::max(first_rows, second_rows), 12);
  EXPECT_EQ(MetricSum(shared, "shared_rows"), 6);
  std::vector<const ProfileNode*> readers;
  const auto walk = [&](const auto& self, const ProfileNode& node) -> void {
    if (node.shared_producer() != nullptr) {
      readers.push_back(&node);
    }
    for (const ProfileNode* child : node.children()) {
      self(self, *child);
    }
  };
  walk(walk, shared);
  ASSERT_FALSE(readers.empty());
  const ProfileNode* producer = readers.front()->shared_producer();
  ASSERT_NE(producer, nullptr);
  EXPECT_EQ(producer->rows(), MetricSum(shared, "shared_rows"))
      << "a widened producer is profiled for the rows it retains";
  ASSERT_TRUE((*got)->Equals(**expected));
  // Per-part cancellation gives zero; two matches in the first band count twice.
  const auto combined = (*got)->CombineChunks();
  ASSERT_TRUE(combined.ok()) << combined.status();
  ASSERT_EQ((*combined)->num_rows(), 3);
  const auto& x = static_cast<const arrow::DoubleArray&>(*(*combined)->column(1)->chunk(0));
  const auto& y = static_cast<const arrow::DoubleArray&>(*(*combined)->column(2)->chunk(0));
  EXPECT_EQ(x.Value(0), 0.);
  EXPECT_EQ(y.Value(0), 0.);
  EXPECT_EQ(x.Value(1), 8.);
  EXPECT_EQ(y.Value(1), 4.);
  EXPECT_TRUE(x.IsNull(2));
  EXPECT_TRUE(y.IsNull(2));
}

TEST_F(SharedBuildsTest, SharesExactPartitionsAndChecksTheTopNBoundary) {
  plan::Catalog catalog;
  const auto events_schema =
      arrow::schema({arrow::field("account", arrow::int64()), arrow::field("day", arrow::int64()),
                     arrow::field("amount", plan::ToArrow(plan::LogicalType::Decimal(8, 0)))});
  const auto events_batch = arrow::RecordBatch::Make(
      events_schema, 10,
      {testing::Int64s({1, 2, 2, 3, 1, 2, 1, 3, 2, 3}),
       testing::Int64s({1, 5, 1, 2, 3, 4, std::nullopt, 4, 1, 2}),
       testing::Decimals(8, 0, {"1", "9", "2", "2", "4", "5", "9", std::nullopt, "2", "2"})});
  auto events =
      std::make_shared<MemoryTable>(events_schema, arrow::RecordBatchVector{events_batch}, true);
  ASSERT_TRUE(catalog.Register("events", events).ok());
  const auto int_days = testing::Int32s({1, 5, 1, 2, 3, 4, std::nullopt, 4, 1, 2});
  const auto int_events_schema = events_schema->SetField(1, arrow::field("day", arrow::int32()));
  ASSERT_TRUE(int_events_schema.ok()) << int_events_schema.status();
  auto int_events = std::make_shared<MemoryTable>(
      *int_events_schema,
      arrow::RecordBatchVector{
          arrow::RecordBatch::Make(*int_events_schema, events_batch->num_rows(),
                                   {events_batch->column(0), int_days, events_batch->column(2)})},
      true);
  ASSERT_TRUE(catalog.Register("int_events", int_events).ok());
  const auto bands_schema =
      arrow::schema({arrow::field("day", arrow::int64()), arrow::field("period", arrow::int64())});
  for (const bool duplicate : {false, true}) {
    std::vector<std::optional<int64_t>> days{1, 2, 3, 4};
    std::vector<std::optional<int64_t>> periods{5, 5, 7, 7};
    if (duplicate) {
      days.emplace_back(1);
      periods.emplace_back(5);
    }
    const auto bands = arrow::RecordBatch::Make(bands_schema, Narrow<int64_t>(days.size()),
                                                {testing::Int64s(days), testing::Int64s(periods)});
    ASSERT_TRUE(catalog
                    .Register(duplicate ? "bands_duplicate" : "bands",
                              std::make_shared<MemoryTable>(bands_schema,
                                                            arrow::RecordBatchVector{bands}, true))
                    .ok());
  }
  const auto int_bands_schema = bands_schema->SetField(0, arrow::field("day", arrow::int32()));
  ASSERT_TRUE(int_bands_schema.ok()) << int_bands_schema.status();
  const auto int_bands = arrow::RecordBatch::Make(
      *int_bands_schema, 4, {testing::Int32s({1, 2, 3, 4}), testing::Int64s({5, 5, 7, 7})});
  ASSERT_TRUE(
      catalog
          .Register("int_bands", std::make_shared<MemoryTable>(
                                     *int_bands_schema, arrow::RecordBatchVector{int_bands}, true))
          .ok());
  const auto branch = [](std::string_view events_table, std::string_view lookup,
                         std::string_view value, int period) {
    return std::format(
        "SELECT e.account AS k, b.period AS p, SUM({}) AS total, COUNT(e.amount) AS n "
        "FROM {} e JOIN {} b ON e.day=b.day WHERE b.period IN (5,7) AND b.period={} "
        "GROUP BY e.account,b.period",
        value, events_table, lookup, period);
  };
  const auto query = [&](std::string_view lookup, std::string_view order, std::string_view value,
                         bool large, int64_t limit = 2) -> arrow::Result<plan::LogicalPlan> {
    const bool int_key = lookup == "int_bands";
    const std::string_view events_table = int_key ? "int_events" : "events";
    (int_key ? int_events : events)->set_claimed_rows(large ? 20'000'000 : 10);
    const auto parsed =
        sql::Parse(std::format("SELECT a.k, a.total, b.total, a.n, b.n FROM ({}) a JOIN ({}) b ON "
                               "a.k=b.k ORDER BY {} LIMIT {}",
                               branch(events_table, lookup, value, 5),
                               branch(events_table, lookup, value, 7), order, limit));
    if (!parsed) {
      return arrow::Status::Invalid("parse failed");
    }
    return plan::BindAndOptimize(*parsed, catalog);
  };
  struct Case {
    std::string_view lookup;
    std::string_view order;
    bool fuses;
    std::string_view value = "e.amount";
  };
  for (const auto& c :
       {Case{.lookup = "bands", .order = "a.k", .fuses = true},
        Case{.lookup = "bands", .order = "a.n", .fuses = true},
        Case{.lookup = "int_bands", .order = "a.k", .fuses = true},
        Case{.lookup = "bands_duplicate", .order = "a.k", .fuses = false},
        Case{.lookup = "bands", .order = "a.k", .fuses = false, .value = "b.day"}}) {
    SCOPED_TRACE(c.lookup);
    SCOPED_TRACE(c.order);
    SCOPED_TRACE(c.value);
    auto original = query(c.lookup, c.order, c.value, /*large=*/false);
    ASSERT_TRUE(original.ok()) << original.status();
    ProfileNode original_profile;
    MemoryBudget original_budget(std::nullopt);
    auto expected = RunPeriods(*original, original_profile, original_budget, /*batch_size=*/2);
    ASSERT_TRUE(expected.ok()) << expected.status();
    auto shared = query(c.lookup, c.order, c.value, /*large=*/true);
    ASSERT_TRUE(shared.ok()) << shared.status();
    ProfileNode shared_profile;
    MemoryBudget shared_budget(std::nullopt);
    auto actual = RunPeriods(*shared, shared_profile, shared_budget, /*batch_size=*/2);
    ASSERT_TRUE(actual.ok()) << actual.status();
    EXPECT_EQ((*actual)->num_rows(), 2);
    EXPECT_TRUE((*actual)->Equals(**expected));
    const auto* producer = FindSharedProducer(shared_profile);
    ASSERT_NE(producer, nullptr);
    EXPECT_EQ(MetricSum(*producer, "grouped_lookup_rows"), c.fuses ? 8 : 0);
    EXPECT_EQ(MetricSum(*producer, "one_pass_lookup_rows"),
              c.fuses && c.lookup != "int_bands" ? 8 : 0);
    if (c.order == "a.k") {
      EXPECT_EQ(MetricSum(shared_profile, "shared_rows"), 6);
      EXPECT_EQ(MetricSum(shared_profile, "shared_fallbacks"), 0);
    } else {
      EXPECT_EQ(MetricSum(shared_profile, "shared_fallbacks"), 1);
    }
  }
  // The widened guard may decline when the additional row brings the limit to INT64_MAX.
  constexpr int64_t kLimit = std::numeric_limits<int64_t>::max() - 1;
  const auto ordinary = query("bands", "a.k", "e.amount", /*large=*/false, kLimit);
  ASSERT_TRUE(ordinary.ok()) << ordinary.status();
  MemoryBudget budget(std::nullopt);
  ProfileNode ordinary_profile;
  const auto expected = RunPeriods(*ordinary, ordinary_profile, budget);
  ASSERT_TRUE(expected.ok()) << expected.status();
  const auto guarded = query("bands", "a.k", "e.amount", /*large=*/true, kLimit);
  ASSERT_TRUE(guarded.ok()) << guarded.status();
  ProfileNode guarded_profile;
  const auto actual = RunPeriods(*guarded, guarded_profile, budget);
  ASSERT_TRUE(actual.ok()) << actual.status();
  EXPECT_TRUE((*actual)->Equals(**expected));
  EXPECT_EQ(FindSharedProducer(guarded_profile), nullptr);
}

TEST_F(SharedBuildsTest, FusedLookupKeepsHighCardinalityGroups) {
  constexpr int64_t kAccounts = 40'000;
  const auto schema =
      arrow::schema({arrow::field("account", arrow::int64()), arrow::field("day", arrow::int64())});
  std::vector<std::optional<int64_t>> accounts;
  std::vector<std::optional<int64_t>> days;
  accounts.reserve(2 * kAccounts);
  days.reserve(2 * kAccounts);
  for (int64_t account = 1; account <= kAccounts; ++account) {
    for (const int64_t day : {1, 2}) {
      accounts.emplace_back(account);
      days.emplace_back(day);
    }
  }
  auto events = std::make_shared<MemoryTable>(
      schema,
      arrow::RecordBatchVector{arrow::RecordBatch::Make(
          schema, 2 * kAccounts, {testing::Int64s(accounts), testing::Int64s(days)})},
      true);
  const auto lookup =
      arrow::schema({arrow::field("day", arrow::int64()), arrow::field("period", arrow::int64())});
  auto bands = std::make_shared<MemoryTable>(
      lookup,
      arrow::RecordBatchVector{
          arrow::RecordBatch::Make(lookup, 2, {testing::Int64s({1, 2}), testing::Int64s({5, 7})})},
      true);
  plan::Catalog catalog;
  ASSERT_TRUE(catalog.Register("events", events).ok());
  ASSERT_TRUE(catalog.Register("bands", bands).ok());
  const auto branch = [](int period) {
    return std::format(
        "SELECT e.account AS k, b.period AS p, COUNT(*) AS n "
        "FROM events e JOIN bands b ON e.day=b.day WHERE b.period={} "
        "GROUP BY e.account,b.period",
        period);
  };
  const auto parsed = sql::Parse(
      std::format("SELECT a.k,a.n,b.n FROM ({}) a JOIN ({}) b ON a.k=b.k ORDER BY a.k DESC LIMIT 2",
                  branch(5), branch(7)));
  ASSERT_TRUE(parsed);
  const auto run = [&](int64_t rows, ProfileNode& profile,
                       MemoryBudget& budget) -> arrow::Result<std::shared_ptr<arrow::Table>> {
    events->set_claimed_rows(rows);
    ARROW_ASSIGN_OR_RAISE(const auto optimized, plan::BindAndOptimize(*parsed, catalog));
    return RunPeriods(optimized, profile, budget, /*batch_size=*/4096);
  };
  MemoryBudget budget(std::nullopt);
  ProfileNode independent;
  const auto expected = run(2 * kAccounts, independent, budget);
  ASSERT_TRUE(expected.ok()) << expected.status();
  ProfileNode shared;
  const auto actual = run(20'000'000, shared, budget);
  ASSERT_TRUE(actual.ok()) << actual.status();
  ASSERT_TRUE((*actual)->Equals(**expected));
  ASSERT_EQ((*actual)->num_rows(), 2);
  const auto* producer = FindSharedProducer(shared);
  ASSERT_NE(producer, nullptr);
  EXPECT_EQ(MetricSum(*producer, "one_pass_lookup_rows"), 2 * kAccounts);
  EXPECT_EQ(MetricSum(*producer, "single_local_parts"), 1);
  EXPECT_EQ(MetricSum(shared, "shared_rows"), 2 * kAccounts);
  EXPECT_EQ(MetricSum(shared, "shared_fallbacks"), 0);
}

TEST_F(SharedBuildsTest, EmptyJoinedPartitionsRetryWithTheOriginalScans) {
  PeriodSums fixture;
  const auto bands = std::dynamic_pointer_cast<MemoryTable>(fixture.catalog.Find("bands"));
  ASSERT_NE(bands, nullptr);
  bands->set_stats(false);
  auto plan = fixture.Plan(9, true);
  ASSERT_TRUE(plan.ok()) << plan.status();
  MemoryBudget budget(std::nullopt);
  ProfileNode profile;
  auto rows = RunPeriods(*plan, profile, budget);
  ASSERT_TRUE(rows.ok()) << rows.status();
  EXPECT_EQ((*rows)->num_rows(), 0);
  EXPECT_EQ(MetricSum(profile, "shared_fallbacks"), 1);
}

TEST_F(SharedBuildsTest, MissingLookupPeriodAvoidsTheSharedFactScan) {
  PeriodSums fixture;
  auto plan = fixture.Plan(9, true);
  ASSERT_TRUE(plan.ok()) << plan.status();
  MemoryBudget budget(std::nullopt);
  ProfileNode profile;
  auto rows = RunPeriods(*plan, profile, budget);
  ASSERT_TRUE(rows.ok()) << rows.status();
  EXPECT_EQ((*rows)->num_rows(), 0);
  EXPECT_TRUE(fixture.events->scanned_parts().empty());
  EXPECT_NE(profile.name(), "SharedGroupPartitions");
  EXPECT_EQ(MetricSum(profile, "shared_fallbacks"), 0);
}

TEST_F(SharedBuildsTest, SeparateStatesRetryWhenOnlyIndependentGroupsFit) {
  // Match the independent plan's filter policy on the shared plan's fallback.
  // An unlimited run can omit the serial filter, a bounded run needs the retry flag.
  for (const bool allow_skip : {false, true}) {
    SCOPED_TRACE(allow_skip);
    PeriodSums fixture;
    int64_t original_peak = 0;
    {
      const auto limit = allow_skip ? std::nullopt : std::optional<int64_t>{1024 * 1024 * 1024};
      MemoryBudget budget(limit);
      ProfileNode profile;
      auto original = fixture.Plan(7, false);
      ASSERT_TRUE(original.ok()) << original.status();
      auto rows = RunPeriods(*original, profile, budget);
      ASSERT_TRUE(rows.ok()) << rows.status();
      original_peak = budget.max_memory();
    }
    auto plan = fixture.Plan(7, true);
    ASSERT_TRUE(plan.ok()) << plan.status();
    MemoryBudget budget(original_peak);
    ProfileNode profile;
    std::atomic<bool> omitted = false;
    auto rows = RunPeriods(*plan, profile, budget, 1, allow_skip ? &omitted : nullptr);
    ASSERT_TRUE(rows.ok()) << rows.status();
    EXPECT_EQ(omitted.load(), allow_skip);
    EXPECT_EQ((*rows)->num_rows(), 3);
    ASSERT_EQ(profile.children().size(), 2U);
    EXPECT_EQ(MetricSum(*profile.children().front(), "shared_fallbacks"), 0);
    EXPECT_EQ(MetricSum(profile, "shared_fallbacks"), 1);
  }
}

arrow::Status RegisterWideBands(PeriodSums& fixture) {
  const auto schema =
      arrow::schema({arrow::field("day", arrow::int64()), arrow::field("period", arrow::int64()),
                     arrow::field("weight", arrow::float64())});
  // Each original lookup fits, but the two homogeneous parts together exceed the exact-key cap.
  constexpr int64_t kRows = (KeyFilter::kMaxPublishedKeys / 2) + 1;
  std::vector<std::optional<int64_t>> days;
  days.reserve(kRows);
  for (int64_t i = 0; i < kRows; ++i) {
    days.emplace_back(i);
  }
  const auto keys = testing::Int64s(days);
  ARROW_ASSIGN_OR_RAISE(auto weights, arrow::MakeArrayFromScalar(arrow::DoubleScalar(1.), kRows));
  arrow::RecordBatchVector batches;
  for (const int64_t value : {5, 7}) {
    ARROW_ASSIGN_OR_RAISE(auto period,
                          arrow::MakeArrayFromScalar(arrow::Int64Scalar(value), kRows));
    batches.push_back(arrow::RecordBatch::Make(schema, kRows, {keys, period, weights}));
  }
  return fixture.catalog.Register("wide_bands",
                                  std::make_shared<MemoryTable>(schema, std::move(batches), true));
}

TEST_F(SharedBuildsTest, DeclinedLookupUsesOrdinaryPhysicalRoot) {
  PeriodSums fixture;
  ASSERT_TRUE(RegisterWideBands(fixture).ok());
  const auto plan = fixture.Plan(7, true, "wide_bands");
  ASSERT_TRUE(plan.ok()) << plan.status();
  ASSERT_TRUE(std::ranges::any_of(plan::MaterializableSubPlans(*plan),
                                  &plan::SharedSubPlan::separate_partition_states));
  ProfileNode profile(true);
  auto op = BuildPhysicalPlan(*plan, &profile);
  ASSERT_TRUE(op.ok()) << op.status();
  EXPECT_NE(profile.name(), "SharedGroupPartitions");
  EXPECT_TRUE(HasPhysicalChoice(profile, "group_strategy", "exact_key_limit"));
  MemoryBudget budget(std::nullopt);
  auto rows = Drain(**op, ExecContext{.pool = &budget, .budget = &budget});
  ASSERT_TRUE(rows.ok()) << rows.status();
  EXPECT_EQ((*rows)->num_rows(), 4);
  EXPECT_EQ(MetricSum(profile, "shared_rows"), 0);
  EXPECT_EQ(MetricSum(profile, "split_scan_parts"), 0);
}

TEST_F(SharedBuildsTest, DeclinedLookupKeepsExactSharingAlongsideAnAcceptedSplit) {
  PeriodSums fixture;
  ASSERT_TRUE(RegisterWideBands(fixture).ok());
  // Only the two wide branches outside the union are candidates for a split. Declining that
  // split frees the period-7 group to share with its identical copy inside the union.
  const auto wide = PeriodSums::Branch(7, "wide_bands");
  const auto sql = std::format(
      "SELECT a.amount AS v,b.amount AS w,c.amount AS x,d.amount AS y,e.amount AS z "
      "FROM ({}) a JOIN ({}) b ON a.k=b.k JOIN ({} UNION ALL {}) c ON b.k=c.k "
      "JOIN ({}) d ON c.k=d.k JOIN ({}) e ON d.k=e.k ORDER BY v,w,x,y,z",
      PeriodSums::Branch(5, "wide_bands"), wide, wide, PeriodSums::Branch(9, "wide_bands"),
      PeriodSums::Branch(5, "bands"), PeriodSums::Branch(7, "bands"));
  const auto plan = fixture.Query(sql, true);
  ASSERT_TRUE(plan.ok()) << plan.status();
  ProfileNode profile;
  auto op = BuildPhysicalPlan(*plan, &profile);
  ASSERT_TRUE(op.ok()) << op.status();
  MemoryBudget budget(std::nullopt);
  const auto rows = Drain(**op, ExecContext{.pool = &budget, .budget = &budget});
  ASSERT_TRUE(rows.ok()) << rows.status();
  EXPECT_EQ((*rows)->num_rows(), 3);
  EXPECT_EQ(MetricSum(profile, "split_scan_parts"), 2);
  // The narrow producer emits three groups for each period. The four wide period-7 groups
  // must be materialized once for their two readers.
  EXPECT_EQ(MetricSum(profile, "shared_rows"), 10);
  EXPECT_EQ(fixture.events->scanned_parts().size(), 6U);
  EXPECT_EQ(MetricSum(profile, "shared_fallbacks"), 0);
}

// A CTE referenced twice: the sub-plan is a grouped aggregate, which reduces, so with a table large
// enough to be worth not reading twice the plan computes it once. The control is the *same* plan
// over the *same* rows, differing only in the row count the table claims -- so the two arms differ
// in the sharing and in nothing else.
constexpr std::string_view kTwiceReferencedCte =
    "WITH g AS (SELECT k, COUNT(*) AS n FROM t GROUP BY k) "
    "SELECT COUNT(*) FROM g AS a, g AS b WHERE a.k = b.k";

TEST_F(SharedBuildsTest, SchemaSampleDoesNotReadTheSharingKnobButAnActualRetryDoes) {
  for (const bool retry : {false, true}) {
    // Both alternatives return the same answer. Only the original crosses the cost gate.
    const auto small = KeyedTable();
    const auto large = KeyedTable();
    large->set_claimed_rows(20'000'000);
    auto fast = PlanOf(kTwiceReferencedCte, small);
    auto original = PlanOf(kTwiceReferencedCte, large);
    ASSERT_TRUE(fast.ok()) << fast.status();
    ASSERT_TRUE(original.ok()) << original.status();
    const auto read = std::make_shared<std::atomic<bool>>(false);
    original->shared_subplans = {.disabled = true, .read = read};
    fast->shared_subplans = original->shared_subplans;
    ProfileNode profile(/*trace=*/true);
    auto guarded = MakeDeferredDimensionJoin(*fast, *original, &profile, BuildPhysicalPlan);
    ASSERT_TRUE(guarded.ok()) << guarded.status();
    EXPECT_FALSE(read->load());
    if (retry) {
      small->FailNextPart();
    }
    const auto result = Drain(**guarded, {});
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(read->load(), retry);
    EXPECT_EQ(large->scanned_parts().size(), retry ? 6U : 0U);
    if (retry) {
      ASSERT_NE(profile.choices(), nullptr);
      const auto* fallback = profile.choices()->retry_plan;
      ASSERT_NE(fallback, nullptr);
      ASSERT_NE(fallback->choices(), nullptr);
      EXPECT_TRUE(std::ranges::any_of(fallback->choices()->decisions, [](const auto& decision) {
        return decision.rule == "materialize" && decision.reason == "knob_disabled";
      }));
    }
  }
}

TEST_F(SharedBuildsTest, ComputesARepeatedSubPlanOnceAndKeepsTheAnswer) {
  const auto shared = KeyedTable();
  shared->set_claimed_rows(20'000'000);  // past the gate, while holding 60 rows
  auto with = Execute(kTwiceReferencedCte, shared);
  ASSERT_TRUE(with.ok()) << with.status().ToString();

  const auto control = KeyedTable();  // claims its 60 rows: too cheap to be worth sharing
  auto without = Execute(kTwiceReferencedCte, control);
  ASSERT_TRUE(without.ok()) << without.status().ToString();

  EXPECT_EQ(with->parts_scanned, 3) << "the three parts read once, for one shared result";
  EXPECT_EQ(with->shared_rows, 7) << "and the profile says what was shared: one row a group";
  EXPECT_EQ(without->shared_rows, std::nullopt) << "nothing shared, nothing reported";
  EXPECT_EQ(without->parts_scanned, 6) << "and twice when the sub-plan is recomputed";
  ASSERT_NE(with->rows, nullptr);
  ASSERT_NE(without->rows, nullptr);
  EXPECT_TRUE(with->rows->Equals(*without->rows))
      << "sharing changes what is computed, never what is answered\n"
      << with->rows->ToString() << "\nagainst\n"
      << without->rows->ToString();
}

TEST_F(SharedBuildsTest, SharesIdenticalWindowsAndKeepsAggregateSharingOnRetry) {
  constexpr std::string_view kSql =
      "WITH g AS (SELECT k, COUNT(*) AS n FROM t GROUP BY k), "
      "w AS (SELECT k, AVG(n) OVER () AS mean, RANK() OVER (ORDER BY n) AS r FROM g) "
      "SELECT a.k,a.mean,b.mean,a.r,b.r FROM w a JOIN w b ON a.k=b.k "
      "WHERE a.k>=2 AND b.k<=5 ORDER BY a.k";
  std::shared_ptr<arrow::Table> shared;
  for (const bool enable : {true, false}) {
    SCOPED_TRACE(enable);
    const auto table = KeyedTable();
    table->set_claimed_rows(20'000'000);
    const auto plan = PlanOf(kSql, table);
    ASSERT_TRUE(plan.ok()) << plan.status();
    ProfileNode profile(true);
    auto op = BuildPhysicalPlan(*plan, &profile);
    ASSERT_TRUE(op.ok()) << op.status();
    EXPECT_TRUE(HasPhysicalChoice(profile, "rank_neighbors", "not_ordered_rank"));
    EXPECT_TRUE(HasPhysicalChoice(profile, "rank_neighbors", "unproved_peer_order"));
    std::atomic<bool> used = false;
    ExecContext ctx{.shared_window_used = enable ? &used : nullptr};
    const auto rows = Drain(**op, ctx);
    ASSERT_TRUE(rows.ok()) << rows.status();
    EXPECT_EQ((*rows)->num_rows(), 4);
    EXPECT_EQ(used.load(), enable);
    EXPECT_EQ(table->scanned_parts().size(), 3U);
    const auto* active = enable ? &profile : profile.fallback_plan();
    ASSERT_NE(active, nullptr);
    std::unordered_set<const ProfileNode*> visited;
    const auto windows = [&](const auto& self, const ProfileNode* node) -> int {
      if (node == nullptr || !visited.insert(node).second) {
        return 0;
      }
      int count = node->name() == "Window" && node->instances() != 0 ? 1 : 0;
      count += self(self, node->shared_producer());
      for (const auto* input : node->children()) {
        count += self(self, input);
      }
      return count;
    };
    EXPECT_EQ(windows(windows, active), enable ? 1 : 2);
    if (enable) {
      shared = *rows;
    } else {
      ASSERT_NE(shared, nullptr);
      EXPECT_TRUE(shared->Equals(**rows));
    }
  }
}

TEST_F(SharedBuildsTest, SharedWindowFitsWithManyRankSlices) {
  constexpr int64_t kRows = 6'000;
  arrow::Int64Builder keys;
  ASSERT_TRUE(keys.Reserve(kRows).ok());
  for (int64_t key = 0; key < kRows; ++key) {
    keys.UnsafeAppend(key);
  }
  const auto values = keys.Finish();
  ASSERT_TRUE(values.ok()) << values.status();
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto batch = arrow::RecordBatch::Make(schema, kRows, {*values});
  const auto table = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, true);
  table->set_claimed_rows(20'000'000);
  const auto plan = PlanOf(
      "WITH g AS (SELECT k, COUNT(*) AS n FROM t GROUP BY k), "
      "w AS (SELECT k, RANK() OVER (ORDER BY n,k) AS r FROM g) "
      "SELECT COUNT(*) FROM w a JOIN w b ON a.r=b.r",
      table);
  ASSERT_TRUE(plan.ok()) << plan.status();
  struct Materializations : plan::PlannerTraceSink {
    std::vector<plan::TraceEvent> windows;
    void OnEvent(const plan::TraceEvent& event) override {
      if (event.phase == "physical" && event.rule == "materialize" &&
          event.reason == "shared_window") {
        windows.push_back(event);
      }
    }
  };
  Materializations sink;
  plan::PlannerTrace trace(sink);
  trace.Start();
  ProfileNode profile(true);
  const auto op = BuildPhysicalPlan(*plan, &profile, &trace);
  trace.Finish(op.ok());
  ASSERT_TRUE(op.ok()) << op.status();
  ASSERT_EQ(sink.windows.size(), 1U);
  const auto& event = sink.windows.front();
  EXPECT_EQ(event.outcome, plan::TraceOutcome::kApplied);
  EXPECT_NE(event.node_id, 0U);
  const auto readers = std::ranges::find(event.evidence, "consumers", &plan::TraceNumber::key);
  ASSERT_NE(readers, event.evidence.end());
  EXPECT_EQ(readers->value, 2);
  EXPECT_TRUE(HasPhysicalChoice(profile, "rank_neighbors", "covers_group_keys"));
  EXPECT_TRUE(HasPhysicalChoice(profile, "rank_neighbors", "reader_count"));
  std::atomic<bool> used = false;
  const auto answer = Drain(**op, ExecContext{.batch_size = 1, .shared_window_used = &used});
  ASSERT_TRUE(answer.ok()) << answer.status();
  EXPECT_TRUE(used.load());
  EXPECT_EQ(MetricSum(profile, "shared_fallbacks"), 0);
  EXPECT_EQ((*answer)->column(0)->GetScalar(0).ValueOrDie()->ToString(), "6000");
}

TEST_F(SharedBuildsTest, DecidesWhetherToShareWindowsAfterGrouping) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto batch = arrow::RecordBatch::Make(schema, 4, {testing::Int64s({0, 0, 0, 11'999'999})});
  const auto table =
      std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, /*split=*/true);
  table->set_claimed_rows(12'000'000);
  table->set_stats(false);
  table->set_distinct_count(0, 12'000'000);
  const auto plan = PlanOf(
      "WITH g AS (SELECT k, COUNT(*) AS n FROM t GROUP BY k), "
      "w AS (SELECT k, AVG(n) OVER () AS mean, RANK() OVER (ORDER BY n,k) AS r FROM g) "
      "SELECT a.k,a.mean,b.mean,c.mean,a.r,b.r,c.r FROM w a JOIN w b ON a.k=b.k "
      "JOIN w c ON b.k=c.k WHERE a.k>=0 ORDER BY a.k",
      table);
  ASSERT_TRUE(plan.ok()) << plan.status();
  std::vector<plan::SharedSubPlan> windows;
  const auto groups =
      plan::MaterializableSubPlans(*plan, /*share_filtered_groups=*/false, &windows);
  ASSERT_EQ(groups.size(), 1U);
  EXPECT_FALSE(groups.front().window_result);
  ASSERT_EQ(windows.size(), 1U);
  EXPECT_EQ(windows.front().members.size(), 3U);

  ProfileNode profile(true);
  const auto op = BuildPhysicalPlan(*plan, &profile);
  ASSERT_TRUE(op.ok()) << op.status();
  EXPECT_TRUE(HasPhysicalChoice(profile, "shared_window", "same_materialized_input"));
  EXPECT_TRUE(HasPhysicalChoice(profile, "materialize", "shared_window"));
  std::atomic<bool> used = false;
  ExecContext ctx{.shared_window_used = &used};
  const auto shared = Drain(**op, ctx);
  ASSERT_TRUE(shared.ok()) << shared.status();
  EXPECT_TRUE(used.load());
  EXPECT_EQ((*shared)->num_rows(), 2);
  EXPECT_EQ(table->scanned_parts().size(), 1U);
  EXPECT_EQ(profile.fallback_plan(), nullptr);

  used.store(false);
  ctx.shared_window_retention_limit = 1;
  const auto independent = Drain(**op, ctx);
  ASSERT_TRUE(independent.ok()) << independent.status();
  EXPECT_FALSE(used.load());
  EXPECT_TRUE((*shared)->Equals(**independent));
  EXPECT_EQ(table->scanned_parts().size(), 2U);
  EXPECT_NE(profile.fallback_plan(), nullptr);
  EXPECT_EQ(MetricSum(profile, "shared_window_fallbacks"), 1);
  const auto* fallback_profile = profile.fallback_plan();
  ctx.shared_window_used = nullptr;
  const auto retried = Drain(**op, ctx);
  ASSERT_TRUE(retried.ok()) << retried.status();
  EXPECT_TRUE((*shared)->Equals(**retried));
  EXPECT_EQ(profile.fallback_plan(), fallback_profile);
  EXPECT_EQ(table->scanned_parts().size(), 3U);
  ctx.shared_window_used = &used;
  ctx.shared_window_retention_limit.reset();
  const auto reopened = Drain(**op, ctx);
  ASSERT_TRUE(reopened.ok()) << reopened.status();
  EXPECT_TRUE((*shared)->Equals(**reopened));
  EXPECT_TRUE(used.load());
  EXPECT_EQ(profile.fallback_plan(), nullptr);
}

TEST_F(SharedBuildsTest, DeferredWindowRequiresAnAlreadySharedGroupedInput) {
  // With a wider domain the grouped rows themselves no longer fit. The deferred
  // window cannot use an input that was never selected for materialization.
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto batch = arrow::RecordBatch::Make(schema, 4, {testing::Int64s({0, 0, 0, 39'999'999})});
  const auto table =
      std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, /*split=*/true);
  table->set_claimed_rows(40'000'000);
  table->set_stats(false);
  table->set_distinct_count(0, 40'000'000);
  const auto plan = PlanOf(
      "WITH g AS (SELECT k, COUNT(*) AS n FROM t GROUP BY k), "
      "w AS (SELECT k, RANK() OVER (ORDER BY n,k) AS r FROM g) "
      "SELECT a.k,b.k FROM w a JOIN w b ON a.r=b.r",
      table);
  ASSERT_TRUE(plan.ok()) << plan.status();
  ProfileNode profile(true);
  const auto op = BuildPhysicalPlan(*plan, &profile);
  ASSERT_TRUE(op.ok()) << op.status();
  EXPECT_TRUE(HasPhysicalChoice(profile, "shared_window", "input_boundary"));
  EXPECT_FALSE(HasPhysicalChoice(profile, "materialize", "shared_window"));
  std::atomic<bool> used = false;
  const auto answer = Drain(**op, ExecContext{.shared_window_used = &used});
  ASSERT_TRUE(answer.ok()) << answer.status();
  EXPECT_FALSE(used.load());
  EXPECT_EQ((*answer)->num_rows(), 2);
}

TEST_F(SharedBuildsTest, ReleasesRetainedWindowAfterConsumerExhaustsBudget) {
  constexpr int64_t kBudget = int64_t{32} * 1024 * 1024;
  const auto table = KeyedTable();
  table->set_claimed_rows(20'000'000);
  const auto plan = PlanOf(
      "WITH g AS (SELECT k, COUNT(*) AS n FROM t GROUP BY k), "
      "w AS (SELECT k, RANK() OVER (ORDER BY n,k) AS r FROM g) "
      "SELECT COUNT(*) FROM w a JOIN w b ON a.r=b.r",
      table);
  ASSERT_TRUE(plan.ok()) << plan.status();
  ProfileNode profile;
  const auto op = BuildPhysicalPlan(*plan, &profile);
  ASSERT_TRUE(op.ok()) << op.status();
  MemoryBudget budget(kBudget);
  std::atomic<bool> used = false;
  ExecContext ctx{.pool = &budget, .budget = &budget, .shared_window_used = &used};
  ASSERT_TRUE((*op)->Open(ctx).ok());
  ASSERT_TRUE(used.load());
  ASSERT_GT(budget.bytes_allocated(), 0);
  MemoryReservation held;
  held.Reset(&budget);
  ASSERT_TRUE(held.Resize(kBudget - budget.bytes_allocated()).ok());
  EXPECT_TRUE((*op)->Next().status().IsOutOfMemory());
  ASSERT_TRUE((*op)->Close().ok());
  held.Release();
  EXPECT_EQ(budget.bytes_allocated(), 0);

  ctx.shared_window_used = nullptr;
  const auto answer = Drain(**op, ctx);
  ASSERT_TRUE(answer.ok()) << answer.status();
  ASSERT_NE(profile.fallback_plan(), nullptr);
  EXPECT_EQ((*answer)->column(0)->GetScalar(0).ValueOrDie()->ToString(), "7");
}

// A producer that finishes a real part task before the retention decision.
std::unique_ptr<Operator> ReadingProducer(const std::shared_ptr<arrow::RecordBatch>& batch,
                                          const std::shared_ptr<std::atomic<bool>>& flag) {
  const auto table =
      std::make_shared<MemoryTable>(batch->schema(), arrow::RecordBatchVector{batch}, true);
  const PartPipeline pipeline = [table,
                                 flag](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
    TableScanOperator::KeyScan key{.filter = nullptr, .probe_setting_read = flag};
    return std::make_unique<TableScanOperator>(table, std::vector<int>{0}, part, std::nullopt,
                                               std::vector<plan::Predicate>{}, std::move(key));
  };
  return std::make_unique<PartUnionOperator>(pipeline, 1, batch->schema(), std::nullopt);
}

TEST_F(SharedBuildsTest, ReleasesEarlierDeferredWindowsWhenALaterOneCannotFit) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto batch = arrow::RecordBatch::Make(schema, 1, {testing::Int64s({42})});
  const auto source = [&] {
    return std::make_unique<testing::ScriptedSource>(schema, std::vector<Batch>{{.data = batch}});
  };
  const auto aggregate = std::make_shared<MaterializedTable>(schema);
  const auto earlier = std::make_shared<MaterializedTable>(schema);
  const auto later = std::make_shared<MaterializedTable>(schema);
  const auto base_read = std::make_shared<std::atomic<bool>>(false);
  const auto window_read = std::make_shared<std::atomic<bool>>(false);
  std::vector<SharedBuild> builds;
  builds.push_back({.table = aggregate, .first_producer = ReadingProducer(batch, base_read)});
  builds.push_back({.table = earlier,
                    .first_producer = ReadingProducer(batch, window_read),
                    .window_result = true,
                    .window_input = aggregate,
                    .window_bytes_per_row = 8});
  builds.push_back({.table = later,
                    .first_producer = source(),
                    .window_result = true,
                    .window_input = aggregate,
                    .window_bytes_per_row = MaterializedTable::kMaxBytes});
  SharedBuildsOperator op(source(), std::move(builds), {},
                          [&](ProfileNode*) -> arrow::Result<std::unique_ptr<Operator>> {
                            EXPECT_EQ(aggregate->exact_row_count(), 1);
                            EXPECT_FALSE(earlier->exact_row_count().has_value());
                            EXPECT_FALSE(later->exact_row_count().has_value());
                            return source();
                          });
  ProfileNode profile(true);
  op.set_profile(&profile);
  std::atomic<bool> used = false;
  const auto answer = Drain(op, {.shared_window_used = &used});
  ASSERT_TRUE(answer.ok()) << answer.status();
  EXPECT_EQ(testing::SingleInt64(**answer), 42);
  testing::ExpectRuntimeChoice(profile, "shared_retention", "window_budget",
                               plan::TraceOutcome::kRejected,
                               {{"producer", 2}, {"window", 1}, {"deferred_window", 1}});
  EXPECT_FALSE(used.load());
  EXPECT_TRUE(base_read->load());
  EXPECT_FALSE(window_read->load());
  EXPECT_EQ(MetricSum(profile, "shared_window_fallbacks"), 1);
  EXPECT_EQ(MetricSum(profile, "shared_rows"), 1);
}

constexpr std::string_view kRankReaders =
    "WITH g AS (SELECT k,v,SUM(v) AS payload FROM t GROUP BY k,v), "
    "w AS (SELECT k,v,payload,RANK() OVER (PARTITION BY k ORDER BY v) AS n FROM g) "
    "SELECT m.k,m.v,p.payload,q.payload FROM w m JOIN w p ON m.k=p.k AND m.n=p.n+{} "
    "JOIN w q ON m.k=q.k AND m.n=q.n-1 ORDER BY m.k,m.v";

TEST_F(SharedBuildsTest, LiveRankRefusalReachesTheObserverBeforeTheRankPause) {
  const auto table = KeyedTable();
  table->set_claimed_rows(20'000'000);
  const auto query = PlanOf(std::format(kRankReaders, 2), table);
  ASSERT_TRUE(query.ok()) << query.status();
  for (const bool live : {false, true}) {
    SCOPED_TRACE(live);
    ProfileNode profile(true);
    PhysicalPreview preview;
    plan::PlannerTrace trace(preview, {}, live ? &preview : nullptr);
    trace.Start();
    const auto op = BuildPhysicalPlan(*query, &profile, &trace);
    trace.Finish(op.ok());
    ASSERT_TRUE(op.ok()) << op.status();
    EXPECT_EQ(preview.proved_rank_keys, live);
    EXPECT_EQ(preview.rejected_rank_shift, live);
    // The operator traversal at P6 must not publish the same refusal again.
    EXPECT_EQ(HasPhysicalChoice(profile, "rank_neighbors", "rank_shift"), !live);
    if (live) {
      ASSERT_EQ(preview.steps.size(), 4U);
      EXPECT_EQ(preview.steps.back().outcome, plan::TraceOutcome::kUnchanged);
    }
  }
}

TEST_F(SharedBuildsTest, LiveRankRewriteReplacesThreeReadersBeforeTheRootIsBuilt) {
  const auto table = KeyedTable();
  table->set_claimed_rows(20'000'000);
  auto query = PlanOf(std::format(kRankReaders, 1), table);
  ASSERT_TRUE(query.ok()) << query.status();
  for (const bool disabled : {false, true}) {
    SCOPED_TRACE(disabled);
    query->shared_subplans.disabled = disabled;
    ProfileNode profile(true);
    PhysicalPreview preview;
    plan::PlannerTrace trace(preview, {}, &preview);
    trace.Start();
    const auto op = BuildPhysicalPlan(*query, &profile, &trace);
    trace.Finish(op.ok());
    ASSERT_TRUE(op.ok()) << op.status();
    ASSERT_EQ(preview.steps.size(), 4U);
    EXPECT_EQ(preview.steps[0].reason, disabled ? "knob_disabled" : "shared_subplans");
    EXPECT_EQ(CountReaders(preview.roots[2], "shared"), disabled ? 0 : 3);
    EXPECT_EQ(preview.steps[3].outcome,
              disabled ? plan::TraceOutcome::kSkipped : plan::TraceOutcome::kApplied);
    EXPECT_EQ(CountReaders(preview.roots[3], "rank-neighbors"), disabled ? 0 : 1);
    EXPECT_EQ(CountReaders(preview.roots[3], "shared"), 0);
  }
  EXPECT_EQ(table->scans(), 0);
  EXPECT_TRUE(table->scanned_parts().empty());
}

TEST_F(SharedBuildsTest, RankedNeighborsRequireUniqueRanksAndOrdinaryPartitionEquality) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto rows = arrow::RecordBatch::Make(
      schema, 10,
      {testing::Int64s({1, 1, 1, 1, 1, 2, 2, std::nullopt, std::nullopt, std::nullopt}),
       testing::Int64s({10, 20, 30, 40, std::nullopt, 1, 2, 10, 20, 30})});
  const auto table = std::make_shared<MemoryTable>(
      schema, arrow::RecordBatchVector{rows->Slice(0, 3), rows->Slice(3)}, true);
  table->set_claimed_rows(20'000'000);
  constexpr std::string_view kSql =
      "WITH g AS (SELECT k,v,SUM(v) AS payload FROM t GROUP BY k,v), "
      "w AS (SELECT k,v,payload,RANK() OVER (PARTITION BY k ORDER BY {}) AS n FROM g) "
      "SELECT m.k,m.v,p.payload,q.payload FROM w m JOIN w p ON m.k {} p.k AND m.n=p.n{} "
      "JOIN w q ON m.k {} q.k AND {}.n=q.n{} ORDER BY m.k,m.v";
  // A batch size of one requires three reader batches on each successful neighbor scan.
  // Place the anchor at the middle, first and last rank to cover both signed boundaries.
  for (const auto& [order, equality, first_shift, second_from, second_shift, expected_rows] :
       {std::tuple{"v", "=", "+1", "m", "-1", 3}, std::tuple{"v", "=", "-1", "p", "-1", 3},
        std::tuple{"v", "=", "+1", "p", "+1", 3}, std::tuple{"k", "=", "+1", "m", "-1", 0},
        std::tuple{"v", "IS NOT DISTINCT FROM", "+1", "m", "-1", 4},
        std::tuple{"v", "=", "+1", "m", "+1", 5}, std::tuple{"v", "=", "+2", "m", "-1", 2}}) {
    SCOPED_TRACE(
        std::format("{} {} {} {} {}", order, equality, first_shift, second_from, second_shift));
    const auto plan =
        PlanOf(std::format(kSql, order, equality, first_shift, equality, second_from, second_shift),
               table);
    ASSERT_TRUE(plan.ok()) << plan.status();
    const auto has_neighbor_scan = [](const auto& walk, const ProfileNode& profile) -> bool {
      return (profile.name() == "RankNeighbors" && profile.instances() != 0) ||
             std::ranges::any_of(profile.children(),
                                 [&](const auto* child) { return walk(walk, *child); });
    };
    ProfileNode profile(true);
    auto active = BuildPhysicalPlan(*plan, &profile);
    ASSERT_TRUE(active.ok()) << active.status();
    EXPECT_EQ(HasPhysicalChoice(profile, "rank_neighbors", "adjacent_readers"), expected_rows == 3);
    if (expected_rows == 4) {
      EXPECT_TRUE(HasPhysicalChoice(profile, "rank_neighbors", "rank_or_partition_keys"));
    } else if (expected_rows == 5) {
      // Both readers ask for the same neighbor, so the three ranks are not adjacent.
      EXPECT_TRUE(HasPhysicalChoice(profile, "rank_neighbors", "not_adjacent"));
    } else if (expected_rows == 2) {
      EXPECT_TRUE(HasPhysicalChoice(profile, "rank_neighbors", "rank_shift"));
    }
    std::atomic<bool> used = false;
    const auto actual = Drain(**active, ExecContext{.batch_size = 1, .shared_window_used = &used});
    ASSERT_TRUE(actual.ok()) << actual.status();
    EXPECT_EQ((*actual)->num_rows(), expected_rows);
    EXPECT_EQ(has_neighbor_scan(has_neighbor_scan, profile), expected_rows == 3)
        << plan::Explain(*plan);

    auto independent = BuildPhysicalPlan(*plan);
    ASSERT_TRUE(independent.ok()) << independent.status();
    const auto expected = Drain(**independent, ExecContext{});
    ASSERT_TRUE(expected.ok()) << expected.status();
    const auto named = (*actual)->RenameColumns((*expected)->ColumnNames());
    ASSERT_TRUE(named.ok()) << named.status();
    EXPECT_TRUE((*named)->Equals(**expected));
  }
}

TEST_F(SharedBuildsTest, SharedRankRejectsUnrelatedReadersAndOuterJoins) {
  const auto table = KeyedTable();
  table->set_claimed_rows(20'000'000);
  constexpr std::string_view kSql =
      "WITH g AS (SELECT k, COUNT(*) AS n FROM t GROUP BY k), "
      "w AS (SELECT k, RANK() OVER (ORDER BY n,k) AS r FROM g), "
      "h AS (SELECT v FROM t GROUP BY v) "
      "SELECT COUNT(*) FROM w a JOIN w b ON a.r=b.r {}";
  for (const auto& [extra, reason] :
       {std::pair{"LEFT JOIN t x ON a.r=x.k", "join_shape"},
        std::pair{"JOIN t x ON a.r=x.k", "not_materialized"},
        std::pair{"JOIN h x ON a.r=x.v JOIN h y ON y.v=x.v", "missing_rank_proof"}}) {
    SCOPED_TRACE(reason);
    const auto plan = PlanOf(std::format(kSql, extra), table);
    ASSERT_TRUE(plan.ok()) << plan.status();
    ProfileNode profile(true);
    const auto op = BuildPhysicalPlan(*plan, &profile);
    ASSERT_TRUE(op.ok()) << op.status();
    EXPECT_TRUE(HasPhysicalChoice(profile, "rank_neighbors", reason)) << plan::Explain(*plan);
    EXPECT_FALSE(HasPhysicalChoice(profile, "rank_neighbors", "adjacent_readers"));
  }
}

TEST_F(SharedBuildsTest, SharedRankNeedsThePartitionKeyInItsProjection) {
  const auto table = KeyedTable();
  table->set_claimed_rows(20'000'000);
  const auto plan = PlanOf(
      "WITH g AS (SELECT k,v,COUNT(*) AS n FROM t GROUP BY k,v), "
      "w AS (SELECT RANK() OVER (PARTITION BY k ORDER BY v) AS r FROM g) "
      "SELECT COUNT(*) FROM w a JOIN w b ON a.r=b.r",
      table);
  ASSERT_TRUE(plan.ok()) << plan.status();
  ProfileNode profile(true);
  const auto op = BuildPhysicalPlan(*plan, &profile);
  ASSERT_TRUE(op.ok()) << op.status();
  EXPECT_TRUE(HasPhysicalChoice(profile, "rank_neighbors", "partition_fields"))
      << plan::Explain(*plan);
  EXPECT_FALSE(HasPhysicalChoice(profile, "rank_neighbors", "covers_group_keys"));
}

TEST_F(SharedBuildsTest, ProfilesTheProducerAndPointsEveryReaderAtIt) {
  const auto table = KeyedTable();
  table->set_claimed_rows(20'000'000);
  const auto plan = PlanOf(kTwiceReferencedCte, table);
  ASSERT_TRUE(plan.ok()) << plan.status();
  ProfileNode profile;
  auto op = BuildPhysicalPlan(*plan, &profile);
  ASSERT_TRUE(op.ok()) << op.status();
  MemoryBudget budget(int64_t{1024} * 1024 * 1024);
  ExecContext ctx{.pool = arrow::default_memory_pool(), .budget = &budget};
  const auto rows = Drain(**op, ctx);
  ASSERT_TRUE(rows.ok()) << rows.status();

  std::vector<const ProfileNode*> readers;
  const auto walk = [&](const auto& self, const ProfileNode& node) -> void {
    if (node.name() == "Scan" && node.detail().contains("source=shared")) {
      readers.push_back(&node);
    }
    for (const ProfileNode* child : node.children()) {
      self(self, *child);
    }
  };
  walk(walk, profile);
  ASSERT_EQ(readers.size(), 2U);
  const ProfileNode* producer = readers[0]->shared_producer();
  ASSERT_NE(producer, nullptr);
  EXPECT_EQ(readers[1]->shared_producer(), producer);
  EXPECT_TRUE(readers[0]->detail().contains("source=shared#1"));
  EXPECT_TRUE(readers[1]->detail().contains("source=shared#1"));
  EXPECT_EQ(producer->name(), "Project");
  const ProfileNode* aggregate = nullptr;
  const auto find_aggregate = [&](const auto& self, const ProfileNode& node) -> void {
    if (node.name() == "PartGroupAggregate") {
      aggregate = &node;
    }
    for (const ProfileNode* child : node.children()) {
      self(self, *child);
    }
  };
  find_aggregate(find_aggregate, *producer);
  ASSERT_NE(aggregate, nullptr);
  EXPECT_EQ(aggregate->rows(), 7);
  EXPECT_TRUE(readers[0]->children().empty());
  EXPECT_TRUE(readers[1]->children().empty());
  const auto reachable = [&](const auto& self, const ProfileNode& node) -> bool {
    if (&node == producer) {
      return true;
    }
    return std::ranges::any_of(node.children(),
                               [&](const ProfileNode* child) { return self(self, *child); });
  };
  EXPECT_FALSE(reachable(reachable, profile));
}

TEST_F(SharedBuildsTest, NumbersEachSharedResultSoItsReadersMatch) {
  const auto table = KeyedTable();
  table->set_claimed_rows(20'000'000);
  constexpr std::string_view kSql =
      "WITH g AS (SELECT k, COUNT(*) AS n FROM t GROUP BY k), "
      "h AS (SELECT k, SUM(v) AS s FROM t GROUP BY k) "
      "SELECT COUNT(*) FROM g AS a, g AS b, h AS c, h AS d "
      "WHERE a.k = b.k AND a.k = c.k AND c.k = d.k";
  const auto plan = PlanOf(kSql, table);
  ASSERT_TRUE(plan.ok()) << plan.status();
  ProfileNode profile;
  auto op = BuildPhysicalPlan(*plan, &profile);
  ASSERT_TRUE(op.ok()) << op.status();

  std::vector<const ProfileNode*> readers;
  const auto walk = [&](const auto& self, const ProfileNode& node) -> void {
    if (node.name() == "Scan" && node.detail().contains("source=shared#")) {
      readers.push_back(&node);
    }
    for (const ProfileNode* child : node.children()) {
      self(self, *child);
    }
  };
  walk(walk, profile);
  ASSERT_EQ(readers.size(), 4U);
  std::array<const ProfileNode*, 3> producer_of{};
  std::array<int, 3> scans_of{};
  for (const ProfileNode* reader : readers) {
    const auto at = reader->detail().find("source=shared#");
    ASSERT_NE(at, std::string::npos);
    const int id = reader->detail()[at + std::string_view("source=shared#").size()] - '0';
    ASSERT_GE(id, 1);
    ASSERT_LE(id, 2);
    const ProfileNode* producer = reader->shared_producer();
    ASSERT_NE(producer, nullptr);
    if (producer_of[static_cast<std::size_t>(id)] == nullptr) {
      producer_of[static_cast<std::size_t>(id)] = producer;
    } else {
      EXPECT_EQ(producer_of[static_cast<std::size_t>(id)], producer);
    }
    ++scans_of[static_cast<std::size_t>(id)];
  }
  EXPECT_EQ(scans_of[1], 2);
  EXPECT_EQ(scans_of[2], 2);
  EXPECT_NE(producer_of[1], producer_of[2]);
}

TEST_F(SharedBuildsTest, ReleasesOversizedResultAndReopensWithTheOriginalPlan) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto values =
      testing::Int64s(std::vector<std::optional<int64_t>>(std::size_t{128} * 1024, 7));
  const auto large = arrow::RecordBatch::Make(schema, values->length(), {values});
  const auto small = large->Slice(0, 1);
  // Reuse one buffer behind many batches. The table charges each batch it retains.
  int producer_builds = 0;
  const auto make_producer = [&] {
    ++producer_builds;
    return std::make_unique<testing::ScriptedSource>(schema,
                                                     std::vector<Batch>(257, Batch{.data = large}));
  };
  auto shared_scan = std::make_unique<testing::ScriptedSource>(schema, std::vector<Batch>{});
  const auto* shared_scan_calls = shared_scan.get();
  std::vector<SharedBuild> builds;
  builds.push_back({.table = std::make_shared<MaterializedTable>(schema),
                    .first_producer = make_producer(),
                    .make_producer = make_producer});
  MemoryBudget budget(int64_t{512} * 1024 * 1024);
  int fallback_builds = 0;
  SharedBuildsOperator op(std::move(shared_scan), std::move(builds), [&](ProfileNode*) {
    EXPECT_EQ(budget.bytes_allocated(), 0);
    ++fallback_builds;
    return std::make_unique<testing::ScriptedSource>(schema, std::vector<Batch>{{.data = small}});
  });
  ExecContext ctx{.budget = &budget};
  for (int run = 0; run < 2; ++run) {
    const auto rows = Drain(op, ctx);
    ASSERT_TRUE(rows.ok()) << rows.status();
    EXPECT_EQ(testing::SingleInt64(**rows), 7);
    EXPECT_EQ(budget.bytes_allocated(), 0);
  }
  EXPECT_EQ(producer_builds, 2);
  EXPECT_EQ(shared_scan_calls->opens(), 0);
  EXPECT_EQ(fallback_builds, 1);
}

TEST_F(SharedBuildsTest, FallbackProfileNamesTheOriginalPlan) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto values =
      testing::Int64s(std::vector<std::optional<int64_t>>(std::size_t{128} * 1024, 7));
  const auto large = arrow::RecordBatch::Make(schema, values->length(), {values});
  const auto small = large->Slice(0, 1);
  const auto make_producer = [&] {
    return std::make_unique<testing::ScriptedSource>(schema,
                                                     std::vector<Batch>(257, Batch{.data = large}));
  };
  std::vector<SharedBuild> builds;
  builds.push_back({.table = std::make_shared<MaterializedTable>(schema),
                    .first_producer = make_producer(),
                    .make_producer = make_producer});
  MemoryBudget budget(int64_t{512} * 1024 * 1024);
  ProfileNode profile;
  SharedBuildsOperator op(std::make_unique<testing::ScriptedSource>(schema, std::vector<Batch>{}),
                          std::move(builds), [&](ProfileNode* slot) {
                            if (slot != nullptr) {
                              slot->set_name("ScalarAggregate");
                              slot->set_detail("Aggregate COUNT(*)");
                            }
                            return std::make_unique<testing::ScriptedSource>(
                                schema, std::vector<Batch>{{.data = small}});
                          });
  op.set_profile(&profile);
  const auto rows = Drain(op, ExecContext{.budget = &budget});
  ASSERT_TRUE(rows.ok()) << rows.status();
  EXPECT_EQ(testing::SingleInt64(**rows), 7);
  const ProfileNode* fallback = profile.fallback_plan();
  ASSERT_NE(fallback, nullptr);
  EXPECT_EQ(fallback->name(), "ScalarAggregate");
  EXPECT_EQ(MetricSum(profile, "shared_fallbacks"), 1);
  EXPECT_EQ(profile.children().back(), fallback);
}

TEST_F(SharedBuildsTest, ALaterSuccessfulRunClearsTheFallbackProfile) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  constexpr int64_t kRows = 32;
  const auto values = testing::Int64s(std::vector<std::optional<int64_t>>(kRows, 7));
  const auto batch = arrow::RecordBatch::Make(schema, kRows, {values});
  const auto read = std::make_shared<std::atomic<bool>>(false);
  const auto make_producer = [&] { return ReadingProducer(batch, read); };
  const auto answer = arrow::RecordBatch::Make(schema, 1, {testing::Int64s({9})});
  std::vector<SharedBuild> builds;
  builds.push_back({.table = std::make_shared<MaterializedTable>(schema),
                    .first_producer = make_producer(),
                    .make_producer = make_producer});
  ProfileNode profile;
  SharedBuildsOperator op(std::make_unique<testing::ScriptedSource>(schema, std::vector<Batch>{}),
                          std::move(builds), [&](ProfileNode* slot) {
                            if (slot != nullptr) {
                              slot->set_name("ScalarAggregate");
                            }
                            return std::make_unique<testing::ScriptedSource>(
                                schema, std::vector<Batch>{{.data = answer}});
                          });
  op.set_profile(&profile);
  MemoryBudget tiny(int64_t{1});
  const auto dropped = Drain(op, ExecContext{.budget = &tiny});
  ASSERT_TRUE(dropped.ok()) << dropped.status();
  EXPECT_EQ(testing::SingleInt64(**dropped), 9);
  EXPECT_FALSE(read->load());
  EXPECT_NE(profile.fallback_plan(), nullptr);
  MemoryBudget roomy(int64_t{1024} * 1024);
  const auto kept = Drain(op, ExecContext{.budget = &roomy});
  ASSERT_TRUE(kept.ok()) << kept.status();
  EXPECT_TRUE(read->load());
  EXPECT_EQ(profile.fallback_plan(), nullptr);
  EXPECT_EQ(MetricSum(profile, "shared_rows"), kRows);
}

TEST_F(SharedBuildsTest, ReleasesBothProducersAndTheirReservationsBeforeBudgetFallback) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  constexpr int64_t kRows = 128;
  constexpr int64_t kBatchBytes = kRows * 8;
  constexpr int64_t kLimit = (4 * kBatchBytes) + 1024;
  MemoryBudget budget(kLimit);
  const auto earlier_read = std::make_shared<std::atomic<bool>>(false);
  const auto make_producer = [&](std::size_t batches) -> arrow::Result<std::unique_ptr<Operator>> {
    // The source itself retains its buffer after Close, just as an aggregate can retain its
    // grouper.
    ARROW_ASSIGN_OR_RAISE(auto buffer, arrow::AllocateBuffer(kBatchBytes, &budget));
    std::fill_n(buffer->mutable_data(), kBatchBytes, uint8_t{0});
    auto values = std::make_shared<arrow::Int64Array>(kRows, std::move(buffer));
    const auto batch = arrow::RecordBatch::Make(schema, kRows, {std::move(values)});
    if (batches == 1) {
      return ReadingProducer(batch, earlier_read);
    }
    return std::make_unique<testing::ScriptedSource>(schema,
                                                     std::vector<Batch>(batches, {.data = batch}));
  };
  const auto first_table = std::make_shared<MaterializedTable>(schema);
  const auto second_table = std::make_shared<MaterializedTable>(schema);
  std::vector<SharedBuild> builds;
  builds.push_back({.table = first_table, .make_producer = [&] { return make_producer(1); }});
  builds.push_back({.table = second_table, .make_producer = [&] {
                      EXPECT_EQ(first_table->exact_row_count(), kRows);
                      EXPECT_FALSE(earlier_read->load());
                      EXPECT_GT(budget.bytes_allocated(), 2 * kBatchBytes);
                      return make_producer(2);
                    }});
  auto consumer = std::make_unique<testing::ScriptedSource>(schema, std::vector<Batch>{});
  const auto* consumer_calls = consumer.get();
  int fallbacks = 0;
  SharedBuildsOperator op(std::move(consumer), std::move(builds), [&](ProfileNode*) {
    ++fallbacks;
    // Both buffers and their first table reservations fit. The second table's next
    // reservation is refused, even though each table is well below the per-table cap.
    EXPECT_GE(budget.max_memory(), 4 * kBatchBytes);
    EXPECT_LE(budget.max_memory(), kLimit);
    EXPECT_EQ(budget.bytes_allocated(), 0);
    EXPECT_FALSE(first_table->exact_row_count().has_value());
    EXPECT_FALSE(second_table->exact_row_count().has_value());
    const auto answer = arrow::RecordBatch::Make(schema, 1, {testing::Int64s({42})});
    return std::make_unique<testing::ScriptedSource>(schema, std::vector<Batch>{{.data = answer}});
  });
  const auto rows = Drain(op, ExecContext{.budget = &budget});
  ASSERT_TRUE(rows.ok()) << rows.status();
  EXPECT_EQ(testing::SingleInt64(**rows), 42);
  EXPECT_EQ(consumer_calls->opens(), 0);
  EXPECT_EQ(fallbacks, 1);
  EXPECT_FALSE(earlier_read->load());
  EXPECT_EQ(budget.bytes_allocated(), 0);
}

TEST_F(SharedBuildsTest, UnionsEveryReadersKeyValuesBeforeMaterializing) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto batch = arrow::RecordBatch::Make(
      schema, 6,
      {testing::Int64s({1, 2, 3, 3, 5, std::nullopt}), testing::Int64s({9, 9, 9, 9, 9, 9})});
  const auto table = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, true);
  const std::string query =
      "WITH g AS (SELECT k, COUNT(*) AS n FROM (SELECT k,v FROM t UNION SELECT k,v FROM t) u "
      "GROUP BY k) SELECT a.k,b.k FROM g a JOIN g b ON a.n=b.n WHERE a.k IN (1,3) ";
  for (const auto& [condition, shared_rows] :
       std::vector<std::pair<std::string, int>>{{" AND b.k IN (3,5)", 3}, {"", 5}}) {
    const auto sql = query + condition + " ORDER BY a.k,b.k";
    table->set_claimed_rows(20'000'000);
    const auto shared = Execute(sql, table);
    ASSERT_TRUE(shared.ok()) << shared.status();
    EXPECT_EQ(shared->shared_rows, shared_rows);
    table->set_claimed_rows(6);
    const auto independent = Execute(sql, table);
    ASSERT_TRUE(independent.ok()) << independent.status();
    EXPECT_EQ(independent->shared_rows, std::nullopt);
    EXPECT_TRUE(independent->rows->Equals(*shared->rows));
  }
}

TEST_F(SharedBuildsTest, UnionsFilteredLookupKeysAtTheSharedFactScan) {
  const auto facts_schema =
      arrow::schema({arrow::field("account", arrow::int64()), arrow::field("day", arrow::int64()),
                     arrow::field("amount", arrow::int64())});
  const auto facts = std::make_shared<MemoryTable>(
      facts_schema,
      arrow::RecordBatchVector{
          arrow::RecordBatch::Make(
              facts_schema, 5,
              {testing::Int64s({1, 1, 1, 1, 1}), testing::Int64s({10, 10, 11, 12, std::nullopt}),
               testing::Int64s({2, 3, 7, 13, 17})}),
          arrow::RecordBatch::Make(
              facts_schema, 1,
              {testing::Int64s({2}), testing::Int64s({99}), testing::Int64s({11})})},
      true);
  const auto accounts_schema = arrow::schema(
      {arrow::field("account", arrow::int64()), arrow::field("region", arrow::int64())});
  const auto accounts = std::make_shared<MemoryTable>(
      accounts_schema,
      arrow::RecordBatchVector{arrow::RecordBatch::Make(
          accounts_schema, 2, {testing::Int64s({1, 2}), testing::Int64s({100, 200})})},
      true);
  const auto bands_schema =
      arrow::schema({arrow::field("day", arrow::int64()), arrow::field("period", arrow::int64())});
  const auto bands =
      std::make_shared<MemoryTable>(bands_schema,
                                    arrow::RecordBatchVector{arrow::RecordBatch::Make(
                                        bands_schema, 7,
                                        {testing::Int64s({10, 10, 10, 11, 12, 99, std::nullopt}),
                                         testing::Int64s({1, 1, 2, 2, 3, 4, 1})})},
                                    true);
  plan::Catalog catalog;
  ASSERT_TRUE(catalog.Register("facts", facts).ok());
  ASSERT_TRUE(catalog.Register("accounts", accounts).ok());
  ASSERT_TRUE(catalog.Register("bands", bands).ok());

  constexpr std::string_view kQuery =
      "WITH g AS (SELECT a.region, f.day, COUNT(DISTINCT f.amount) AS total FROM facts f "
      "JOIN accounts a ON f.account=a.account GROUP BY a.region,f.day) "
      "SELECT day,total,branch FROM ("
      "SELECT g.day,g.total,1 AS branch FROM g JOIN bands b ON g.day=b.day WHERE b.period=1 "
      "UNION ALL SELECT g.day,g.total,2 AS branch FROM g JOIN bands b ON g.day=b.day {}) u "
      "ORDER BY branch,day,total";
  for (const auto filtered : {true, false}) {
    SCOPED_TRACE(filtered);
    const auto sql = std::format(kQuery, filtered ? "WHERE b.period=2" : "");
    const auto parsed = sql::Parse(sql);
    ASSERT_TRUE(parsed.has_value());
    const auto execute = [&] -> arrow::Result<ExecutionResult> {
      ARROW_ASSIGN_OR_RAISE(auto optimized, plan::BindAndOptimize(*parsed, catalog));
      return ExecutePlan(optimized, facts);
    };
    facts->set_claimed_rows(20'000'000);
    // Change only the claimed lookup size after optimization. The selected plan,
    // input batches and both readers are identical on either side of the ratio gate.
    const auto optimized = plan::BindAndOptimize(*parsed, catalog);
    ASSERT_TRUE(optimized.ok()) << optimized.status();
    const auto trace_lookup = [&](int64_t rows, std::string_view expected) {
      bands->set_claimed_rows(rows);
      struct Decisions final : plan::PlannerTraceSink {
        std::vector<plan::TraceEvent> records;
        void OnEvent(const plan::TraceEvent& event) override {
          if (event.rule == "fact_filter" || event.rule == "lookup_keys") {
            records.push_back(event);
          }
        }
      } sink;
      plan::PlannerTrace trace(sink);
      trace.Start();
      const auto physical = BuildPhysicalPlan(*optimized, nullptr, &trace);
      trace.Finish(physical.ok());
      ASSERT_TRUE(physical.ok()) << physical.status();
      const auto found = std::ranges::find(sink.records, expected, &plan::TraceEvent::reason);
      ASSERT_NE(found, sink.records.end()) << expected;
      if (!filtered) {
        EXPECT_EQ(found->rule, "lookup_keys");
        EXPECT_TRUE(std::ranges::none_of(
            sink.records, [](const auto& event) { return event.rule == "fact_filter"; }));
        return;
      }
      EXPECT_EQ(found->rule, "fact_filter");
      EXPECT_EQ(found->outcome,
                rows == 312'500 ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected);
      const auto expect = [&](std::string_view name, int64_t value) {
        const auto fact = std::ranges::find(found->evidence, name, &plan::TraceNumber::key);
        ASSERT_NE(fact, found->evidence.end());
        EXPECT_EQ(fact->value, value);
      };
      expect("fact_rows", 20'000'000);
      expect("lookup_rows", 2 * rows);
      expect("min_ratio", 32);
      expect("max_lookup_rows", 625'000);
      EXPECT_NE(
          std::ranges::find(sink.records, rows == 312'500 ? "union_distinct" : "fact_unchanged",
                            &plan::TraceEvent::reason),
          sink.records.end());
    };
    if (filtered) {
      trace_lookup(312'500, "semi_join");
      trace_lookup(312'501, "lookup_too_large");
    } else {
      trace_lookup(7, "requires_filtered_lookup");
    }
    bands->set_claimed_rows(7);
    const auto scanned_parts = Narrow<int>(facts->scanned_parts().size());
    const auto shared = execute();
    ASSERT_TRUE(shared.ok()) << shared.status();
    EXPECT_EQ(shared->shared_rows, filtered ? 2 : 5);
    EXPECT_EQ(shared->shared_fallbacks, 0);
    EXPECT_EQ(shared->parts_scanned - scanned_parts, filtered ? 1 : 2);
    facts->set_claimed_rows(6);
    const auto independent = execute();
    ASSERT_TRUE(independent.ok()) << independent.status();
    EXPECT_EQ(independent->shared_rows, std::nullopt);
    EXPECT_TRUE(shared->rows->Equals(*independent->rows));
    EXPECT_EQ(shared->rows->num_rows(), filtered ? 4 : 8);
  }
}

TEST_F(SharedBuildsTest, SharesFinalPeriodSumsAndRetriesDuplicateLookups) {
  const auto facts_schema =
      arrow::schema({arrow::field("day", arrow::int64()), arrow::field("amount", arrow::int64())});
  const auto facts = std::make_shared<MemoryTable>(
      facts_schema,
      arrow::RecordBatchVector{arrow::RecordBatch::Make(
          facts_schema, 7,
          {testing::Int64s({10, 10, 11, 12, 13, 99, std::nullopt}),
           testing::Int64s({2, 3, -1, std::nullopt, std::nullopt, 100, 200})})},
      true);
  const auto bands_schema =
      arrow::schema({arrow::field("day", arrow::int64()), arrow::field("period", arrow::int64()),
                     arrow::field("cycle", arrow::int64())});
  const auto query = sql::Parse(
      "WITH daily AS (SELECT day,SUM(amount) AS subtotal FROM events GROUP BY day) "
      "SELECT period,cycle,total FROM ("
      "SELECT b.period,b.cycle,SUM(d.subtotal) AS total FROM daily d JOIN bands b ON d.day=b.day "
      "WHERE b.period=1 AND b.cycle=4 GROUP BY b.period,b.cycle UNION ALL "
      "SELECT b.period,b.cycle,SUM(d.subtotal) AS total FROM daily d JOIN bands b ON d.day=b.day "
      "WHERE b.period=2 AND b.cycle=4 GROUP BY b.period,b.cycle) u ORDER BY period");
  ASSERT_TRUE(query.has_value());
  for (const bool duplicate : {false, true}) {
    SCOPED_TRACE(duplicate);
    const auto bands = std::make_shared<MemoryTable>(
        bands_schema,
        arrow::RecordBatchVector{arrow::RecordBatch::Make(
            bands_schema, 5,
            {testing::Int64s({10, 11, 12, 13, duplicate ? 10 : 99}),
             testing::Int64s({1, 1, 2, 2, duplicate ? 1 : 3}), testing::Int64s({4, 4, 4, 4, 4})})},
        true);
    plan::Catalog catalog;
    ASSERT_TRUE(catalog.Register("events", facts).ok());
    ASSERT_TRUE(catalog.Register("bands", bands).ok());
    const auto execute = [&] -> arrow::Result<ExecutionResult> {
      ARROW_ASSIGN_OR_RAISE(auto optimized, plan::BindAndOptimize(*query, catalog));
      return ExecutePlan(optimized, facts);
    };
    facts->set_claimed_rows(20'000'000);
    const int mapped_before = facts->mapped_scans();
    const auto shared = execute();
    ASSERT_TRUE(shared.ok()) << shared.status();
    EXPECT_EQ(shared->shared_fallbacks, duplicate ? 1 : 0);
    EXPECT_EQ(facts->mapped_scans() > mapped_before, !duplicate);
    if (!duplicate) {
      EXPECT_EQ(shared->shared_rows, 2);
    }
    facts->set_claimed_rows(7);
    const auto independent = execute();
    ASSERT_TRUE(independent.ok()) << independent.status();
    EXPECT_EQ(independent->shared_rows, std::nullopt);
    const auto named = shared->rows->RenameColumns(independent->rows->ColumnNames());
    ASSERT_TRUE(named.ok()) << named.status();
    EXPECT_TRUE((*named)->Equals(*independent->rows));
    EXPECT_EQ(shared->rows->num_rows(), 2);
  }
}

TEST_F(SharedBuildsTest, EncodesComputedLookupLabelsBeforeGroupingAndDecodesBeforeTopN) {
  const auto fact_schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto rows = arrow::RecordBatch::Make(
      fact_schema, 5, {testing::Int64s({1, 2, 3, 4, 99}), testing::Int64s({10, 20, 30, 40, 50})});
  const auto facts = std::make_shared<MemoryTable>(
      fact_schema, arrow::RecordBatchVector{rows->Slice(0, 3), rows->Slice(3)}, true);
  const auto lookup_schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("label", arrow::binary())});
  const auto lookup =
      std::make_shared<MemoryTable>(lookup_schema,
                                    arrow::RecordBatchVector{arrow::RecordBatch::Make(
                                        lookup_schema, 5,
                                        {testing::Int64s({1, 2, 2, 3, 4}),
                                         testing::Strings({"z", "a", "a", "Z", std::nullopt})})},
                                    true);
  plan::Catalog catalog;
  ASSERT_TRUE(catalog.Register("facts", facts).ok());
  ASSERT_TRUE(catalog.Register("labels", lookup).ok());
  const auto run = [&](std::string_view argument, int64_t fact_rows,
                       ProfileNode& profile) -> arrow::Result<std::shared_ptr<arrow::Table>> {
    facts->set_claimed_rows(fact_rows);
    const auto parsed =
        sql::Parse(std::format("SELECT d.name,SUM(f.v+1),SUM({}) FROM facts f "
                               "JOIN (SELECT k,upper(label) AS name FROM labels) d ON f.k=d.k "
                               "GROUP BY d.name ORDER BY d.name NULLS FIRST LIMIT 2",
                               argument));
    if (!parsed) {
      return arrow::Status::Invalid("failed to parse test query");
    }
    ARROW_ASSIGN_OR_RAISE(const auto bound, plan::Bind(*parsed, catalog, plan::BindOptions{}));
    ARROW_ASSIGN_OR_RAISE(auto op, BuildPhysicalPlan(bound, &profile));
    return Drain(*op, ExecContext{});
  };
  ProfileNode encoded_profile;
  const auto encoded = run("f.v-1", 10'000, encoded_profile);
  ASSERT_TRUE(encoded.ok()) << encoded.status();
  EXPECT_EQ(MetricSum(encoded_profile, "group_key_dictionary_values"), 2);
  ProfileNode plain_profile;
  const auto plain = run("f.v-1", 5, plain_profile);
  ASSERT_TRUE(plain.ok()) << plain.status();
  EXPECT_EQ(MetricSum(plain_profile, "group_key_dictionary_values"), 0);
  EXPECT_TRUE((*encoded)->Equals(**plain));
  ASSERT_EQ((*encoded)->num_rows(), 2);

  ProfileNode read_profile;
  const auto reads_label = run("strlen(d.name)", 10'000, read_profile);
  ASSERT_TRUE(reads_label.ok()) << reads_label.status();
  EXPECT_EQ(MetricSum(read_profile, "group_key_dictionary_values"), 0);
}

TEST_F(SharedBuildsTest, EncodesLookupTuplesOnEitherBuildSide) {
  const auto fact_schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("bucket", arrow::int64()),
                     arrow::field("v", arrow::int64())});
  const auto facts = std::make_shared<MemoryTable>(
      fact_schema,
      arrow::RecordBatchVector{arrow::RecordBatch::Make(
          fact_schema, 6,
          {testing::Int64s({1, 2, 3, 4, 5, 6}), testing::Int64s({0, 0, 0, 0, 0, 1}),
           testing::Int64s({10, 20, 30, 40, 50, 60})})},
      true);
  const auto label_schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("topic", arrow::binary()),
                     arrow::field("shade", arrow::binary())});
  const auto rows = arrow::RecordBatch::Make(
      label_schema, 6,
      {testing::Int64s({1, 2, 3, 4, 5, 6}),
       testing::Strings({"red", "red", std::nullopt, std::nullopt, "red", "red"}),
       testing::Strings({std::nullopt, std::nullopt, "warm", "warm", "warm", "warm"})});
  const auto labels = std::make_shared<MemoryTable>(
      label_schema, arrow::RecordBatchVector{rows->Slice(0, 1), rows->Slice(1, 2), rows->Slice(3)},
      true);
  labels->set_claimed_rows(2'048);
  plan::Catalog catalog;
  ASSERT_TRUE(catalog.Register("events", facts).ok());
  ASSERT_TRUE(catalog.Register("labels", labels).ok());
  const auto run = [&](std::string_view from, std::string_view argument, int64_t fact_rows,
                       ProfileNode& profile) -> arrow::Result<std::shared_ptr<arrow::Table>> {
    facts->set_claimed_rows(fact_rows);
    const auto parsed =
        sql::Parse(std::format("SELECT d.topic,f.bucket,d.shade,SUM({}) FROM {} ON f.k=d.k "
                               "GROUP BY d.topic,f.bucket,d.shade ORDER BY d.topic NULLS "
                               "FIRST,f.bucket,d.shade NULLS FIRST",
                               argument, from));
    if (!parsed) {
      return arrow::Status::Invalid("failed to parse test query");
    }
    ARROW_ASSIGN_OR_RAISE(const auto bound, plan::Bind(*parsed, catalog, plan::BindOptions{}));
    ARROW_ASSIGN_OR_RAISE(auto op, BuildPhysicalPlan(bound, &profile));
    return Drain(*op, ExecContext{});
  };
  for (const std::string_view from : {"events f JOIN labels d", "labels d JOIN events f"}) {
    SCOPED_TRACE(from);
    ProfileNode encoded_profile(true);
    const auto encoded = run(from, "f.v", 24'000, encoded_profile);
    ASSERT_TRUE(encoded.ok()) << encoded.status();
    EXPECT_EQ(MetricSum(encoded_profile, "tuple_group_key_columns"), 2);
    EXPECT_TRUE(HasPhysicalChoice(encoded_profile, "dictionary_key", "tuple"));
    EXPECT_TRUE(HasPhysicalChoice(encoded_profile, "dictionary_group", "tuples"));
    EXPECT_EQ(MetricSum(encoded_profile, "group_key_dictionary_values"), 3);
    ProfileNode plain_profile(true);
    const auto plain = run(from, "f.v", 8'000, plain_profile);
    ASSERT_TRUE(plain.ok()) << plain.status();
    EXPECT_TRUE((*encoded)->Equals(**plain));
    EXPECT_EQ(MetricSum(plain_profile, "tuple_group_key_columns"), 0);
    EXPECT_TRUE(HasPhysicalChoice(plain_profile, "dictionary_key", "fact_share"));
    EXPECT_EQ((*encoded)->num_rows(), 4);
    ProfileNode read_profile(true);
    const auto reads_label = run(from, "f.v+strlen(d.topic)", 24'000, read_profile);
    ASSERT_TRUE(reads_label.ok()) << reads_label.status();
    EXPECT_EQ(MetricSum(read_profile, "tuple_group_key_columns"), 0);
    EXPECT_TRUE(HasPhysicalChoice(read_profile, "dictionary_key", "other_reader"));
  }
}

TEST_F(SharedBuildsTest, RollupDecodesLookupTuplesBeforeMergingAverages) {
  const auto fact_schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto rows = arrow::RecordBatch::Make(
      fact_schema, 8,
      {testing::Int64s({1, 3, 4, 99, 2, 2, 3, 5}),
       testing::Int64s({10, 60, std::nullopt, 1000, 20, 30, std::nullopt, 80})});
  const auto facts = std::make_shared<MemoryTable>(
      fact_schema, arrow::RecordBatchVector{rows->Slice(0, 4), rows->Slice(4)}, true);
  const auto label_schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("topic", arrow::binary()),
                     arrow::field("shade", arrow::binary())});
  // Keys 1 and 2 have the same tuple across parts. The wide label has no matching fact.
  const auto lookup = arrow::RecordBatch::Make(
      label_schema, 6,
      {testing::Int64s({1, 2, 3, 4, 5, 6}),
       testing::Strings({"red", "red", "red", std::nullopt, std::nullopt, std::string(1024, 'x')}),
       testing::Strings({std::nullopt, std::nullopt, "warm", "warm", std::nullopt, std::nullopt})});
  const auto labels =
      std::make_shared<MemoryTable>(label_schema, arrow::RecordBatchVector{lookup}, true);
  plan::Catalog catalog;
  ASSERT_TRUE(catalog.Register("events", facts).ok());
  ASSERT_TRUE(catalog.Register("labels", labels).ok());
  const auto build =
      [&](std::string_view aggregate, int64_t fact_rows, int64_t label_rows, ProfileNode& profile,
          std::string_view grouping = "ROLLUP") -> arrow::Result<std::unique_ptr<Operator>> {
    facts->set_claimed_rows(fact_rows);
    labels->set_claimed_rows(label_rows);
    const auto parsed = sql::Parse(
        std::format("SELECT d.topic,d.shade,GROUPING(d.topic,d.shade) AS flags,{} "
                    "FROM events f JOIN labels d ON f.k=d.k GROUP BY {}(d.topic,d.shade) "
                    "ORDER BY flags,d.topic NULLS FIRST,d.shade NULLS FIRST",
                    aggregate, grouping));
    if (!parsed) {
      return arrow::Status::Invalid("failed to parse test query");
    }
    ARROW_ASSIGN_OR_RAISE(const auto bound, plan::Bind(*parsed, catalog, plan::BindOptions{}));
    return BuildPhysicalPlan(bound, &profile);
  };
  MemoryBudget budget(std::nullopt);
  ProfileNode encoded_profile(true);
  auto op = build("AVG(f.v)", 10'000'000, 6, encoded_profile);
  ASSERT_TRUE(op.ok()) << op.status();
  const auto encoded = Drain(**op, ExecContext{});
  ASSERT_TRUE(encoded.ok()) << encoded.status();
  EXPECT_EQ(MetricSum(encoded_profile, "tuple_group_key_columns"), 2);
  EXPECT_EQ(MetricSum(encoded_profile, "group_key_dictionary_values"), 5);
  EXPECT_TRUE(HasPhysicalChoice(encoded_profile, "dictionary_group", "rollup"));
  EXPECT_EQ(MetricSum(encoded_profile, "tuple_group_key_fallbacks"), 0);
  // The all-NULL detail, NULL subtotal and grand total have different GROUPING bits.
  // The red subtotal averages four non-NULL inputs, weighting the two groups 3:1.
  const auto averages = testing::ArrayOf<arrow::DoubleBuilder, double>(
      arrow::float64(), {80, std::nullopt, 20, 60, 80, 30, 40});
  EXPECT_TRUE((*encoded)->column(3)->Equals(arrow::ChunkedArray(averages)));
  EXPECT_TRUE(
      (*encoded)->column(2)->Equals(arrow::ChunkedArray(testing::Int64s({0, 0, 0, 0, 1, 1, 3}))));
  ProfileNode plain_profile;
  auto plain_op = build("AVG(f.v)", 8, 6, plain_profile);
  ASSERT_TRUE(plain_op.ok()) << plain_op.status();
  const auto plain = Drain(**plain_op, ExecContext{});
  ASSERT_TRUE(plain.ok()) << plain.status();
  EXPECT_EQ(MetricSum(plain_profile, "tuple_group_key_columns"), 0);
  EXPECT_TRUE((*encoded)->Equals(**plain));

  // A bounded caller without a retry boundary takes the ordinary plan. A later execution
  // can encode again and must release its dictionary when it closes.
  {
    const auto disabled = Drain(**op, {.pool = &budget, .budget = &budget});
    ASSERT_TRUE(disabled.ok()) << disabled.status();
    EXPECT_TRUE((*disabled)->Equals(**plain));
    EXPECT_EQ(MetricSum(encoded_profile, "tuple_group_key_fallbacks"), 1);
  }
  EXPECT_EQ(budget.bytes_allocated(), 0);
  {
    std::atomic<bool> used{false};
    const auto reopened =
        Drain(**op, {.pool = &budget, .budget = &budget, .encoded_lookup_used = &used});
    ASSERT_TRUE(reopened.ok()) << reopened.status();
    EXPECT_TRUE(used.load());
    EXPECT_TRUE((*reopened)->Equals(**plain));
    EXPECT_EQ(MetricSum(encoded_profile, "tuple_group_key_fallbacks"), 1);
  }
  EXPECT_EQ(budget.bytes_allocated(), 0);

  for (const auto* aggregate : {"COUNT(d.topic)", "COUNT(DISTINCT f.v)"}) {
    ProfileNode skipped;
    auto other = build(aggregate, 10'000'000, 6, skipped);
    ASSERT_TRUE(other.ok()) << other.status();
    EXPECT_EQ(MetricSum(skipped, "tuple_group_key_columns"), 0);
  }
  ProfileNode cube_profile;
  auto cube = build("AVG(f.v)", 10'000'000, 6, cube_profile, "CUBE");
  ASSERT_TRUE(cube.ok()) << cube.status();
  EXPECT_EQ(MetricSum(cube_profile, "tuple_group_key_columns"), 0);

  // The sampled width at this lookup size exceeds the dictionary cap. Retry before output.
  ProfileNode fallback_profile;
  auto capped = build("AVG(f.v)", 10'000'000, 1'000'000, fallback_profile);
  ASSERT_TRUE(capped.ok()) << capped.status();
  const auto replayed = Drain(**capped, ExecContext{});
  ASSERT_TRUE(replayed.ok()) << replayed.status();
  EXPECT_EQ(MetricSum(fallback_profile, "tuple_group_key_fallbacks"), 1);
  EXPECT_TRUE((*replayed)->Equals(**plain));
}

arrow::Result<std::unique_ptr<Operator>> BuildLabelRollup(std::string_view query,
                                                          ProfileNode& profile) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("topic", arrow::binary()),
                     arrow::field("shade", arrow::binary())});
  const auto rows = arrow::RecordBatch::Make(
      schema, 3,
      {testing::Int64s({0, 1, 2}), testing::Strings({"blue", "blue", "red"}),
       testing::Strings({"light", "dark", "light"})});
  const auto labels = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{rows}, true);
  plan::Catalog catalog;
  ARROW_RETURN_NOT_OK(catalog.Register("events", KeyedTable()));
  ARROW_RETURN_NOT_OK(catalog.Register("labels", labels));
  const auto parsed = sql::Parse(query);
  if (!parsed) {
    return arrow::Status::Invalid("failed to parse test query");
  }
  ARROW_ASSIGN_OR_RAISE(const auto bound, plan::Bind(*parsed, catalog));
  return BuildPhysicalPlan(bound, &profile);
}

TEST_F(SharedBuildsTest, RollupLookupRequiresAnOrderWithinEverySet) {
  constexpr std::string_view kRollup =
      "SELECT d.topic,d.shade,COUNT(*) AS n FROM events f JOIN labels d ON f.k=d.k "
      "GROUP BY ROLLUP(d.topic,d.shade)";
  // The three detail groups have cancelling values. Changing their encounter order can
  // change the sum. A repeated sort key also leaves ties within the detail set.
  for (const auto& query :
       {std::format("SELECT SUM(CASE WHEN shade IS NULL THEN 0e0 WHEN shade='dark' THEN 1e16 "
                    "WHEN topic='red' THEN -1e16 ELSE 1e0 END) FROM ({}) g",
                    kRollup),
        std::format("{} ORDER BY d.topic,d.topic LIMIT 1", kRollup)}) {
    ProfileNode profile;
    auto op = BuildLabelRollup(query, profile);
    ASSERT_TRUE(op.ok()) << op.status();
    const auto result = Drain(**op, ExecContext{});
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(MetricSum(profile, "tuple_group_key_columns"), 0);
    MemoryBudget budget(std::nullopt);
    const auto plain = Drain(**op, {.pool = &budget, .budget = &budget});
    ASSERT_TRUE(plain.ok()) << plain.status();
    EXPECT_TRUE((*result)->Equals(**plain));
  }
  ProfileNode ordered;
  auto top = BuildLabelRollup(std::format("{} ORDER BY d.shade,d.topic LIMIT 4", kRollup), ordered);
  ASSERT_TRUE(top.ok()) << top.status();
  EXPECT_EQ(MetricSum(ordered, "tuple_group_key_columns"), 2);
}

TEST_F(SharedBuildsTest, RankReusesRollupBucketsForOneLookupLabel) {
  ProfileNode profile;
  auto op = BuildLabelRollup(
      "SELECT topic,shade,amount,RANK() OVER (PARTITION BY topic ORDER BY shade NULLS LAST) AS r "
      "FROM (SELECT d.topic,d.shade,AVG(f.v) AS amount FROM events f JOIN labels d ON f.k=d.k "
      "GROUP BY ROLLUP(d.topic,d.shade)) g ORDER BY topic NULLS LAST,shade NULLS LAST",
      profile);
  ASSERT_TRUE(op.ok()) << op.status();
  const auto result = Drain(**op, ExecContext{});
  ASSERT_TRUE(result.ok()) << result.status();
  // Both blue shades and their subtotal must share a bucket. The grand total ranks alone.
  EXPECT_EQ(MetricSum(profile, "tuple_group_key_columns"), 0);
  EXPECT_EQ(MetricSum(profile, "colocated_sets"), 1);
  EXPECT_GT(MetricSum(profile, "rank_buckets"), 0);
  EXPECT_EQ(testing::Int64Column(**result, 3),
            (std::vector<std::optional<int64_t>>{1, 2, 3, 1, 2, 1}));
}

TEST_F(SharedBuildsTest, CountOverExceptSharesEncodedLookupTuples) {
  const auto labels_schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("topic", arrow::binary()),
                     arrow::field("shade", arrow::binary())});
  const auto labels = std::make_shared<MemoryTable>(
      labels_schema, arrow::RecordBatchVector{arrow::RecordBatch::Make(
                         labels_schema, 5,
                         {testing::Int64s({1, 2, 3, 4, 5}),
                          testing::Strings({"red", "red", std::nullopt, std::nullopt, "red"}),
                          testing::Strings({"warm", "warm", "cool", "cool", std::nullopt})})});
  const auto facts_schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("bucket", arrow::int64())});
  const auto facts = [&](const std::vector<std::optional<int64_t>>& keys,
                         const std::vector<std::optional<int64_t>>& buckets) {
    auto table =
        std::make_shared<MemoryTable>(facts_schema,
                                      arrow::RecordBatchVector{arrow::RecordBatch::Make(
                                          facts_schema, static_cast<int64_t>(keys.size()),
                                          {testing::Int64s(keys), testing::Int64s(buckets)})},
                                      true);
    table->set_claimed_rows(256);
    return table;
  };
  plan::Catalog catalog;
  ASSERT_TRUE(catalog.Register("labels", labels).ok());
  ASSERT_TRUE(catalog.Register("first_events", facts({1, 3, 5, 1, 5}, {0, 0, 0, 1, 0})).ok());
  ASSERT_TRUE(catalog.Register("later_events", facts({2, 4}, {0, 0})).ok());
  ASSERT_TRUE(catalog.Register("last_events", facts({2}, {1})).ok());
  const auto parsed = sql::Parse(
      "SELECT COUNT(*) FROM ("
      "SELECT d.topic,f.bucket,d.shade FROM first_events f JOIN labels d ON f.k=d.k "
      "EXCEPT SELECT d.topic,f.bucket,d.shade FROM later_events f JOIN labels d ON f.k=d.k "
      "EXCEPT SELECT d.topic,f.bucket,d.shade FROM last_events f JOIN labels d ON f.k=d.k"
      ") remaining");
  ASSERT_TRUE(parsed.has_value());
  const auto bound = plan::Bind(*parsed, catalog, plan::BindOptions{});
  ASSERT_TRUE(bound.ok()) << bound.status();
  MemoryBudget budget(std::nullopt);
  ProfileNode profile(true);
  const auto op = BuildPhysicalPlan(*bound, &profile);
  ASSERT_TRUE(op.ok()) << op.status();
  EXPECT_EQ(MetricSum(profile, "shared_lookup_tuple_columns"), 2);
  EXPECT_TRUE(HasPhysicalChoice(profile, "set_dictionary", "compatible_input"));
  EXPECT_TRUE(HasPhysicalChoice(profile, "set_layout", "tuple"));
  EXPECT_TRUE(HasPhysicalChoice(profile, "aggregate_path", "encoded_difference"));
  for (int scans = 1; scans <= 2; ++scans) {
    const auto result = Drain(**op, ExecContext{});
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(testing::SingleInt64(**result), 1);
    EXPECT_EQ(labels->scans(), scans);
    EXPECT_EQ(MetricSum(profile, "reused_lookup_build"), 2 * scans);
  }
  EXPECT_EQ(MetricSum(profile, "count_only_difference"), 1);
  // Without an encoded lookup retry flag, a budgeted run opens the independent
  // build for each operand. Its set operator must also produce just the count.
  {
    const auto fallback = Drain(**op, {.pool = &budget, .budget = &budget});
    ASSERT_TRUE(fallback.ok()) << fallback.status();
    EXPECT_EQ(testing::SingleInt64(**fallback), 1);
    EXPECT_EQ(labels->scans(), 5);
    EXPECT_EQ(MetricSum(profile, "reused_lookup_build"), 4);
    EXPECT_EQ(MetricSum(profile, "count_only_difference"), 2);  // encoded and fallback
  }
  EXPECT_EQ(budget.bytes_allocated(), 0);
  // Reopening after fallback prepares a fresh build and reuses it for the other two operands.
  {
    std::atomic<bool> used{false};
    const auto reopened =
        Drain(**op, {.pool = &budget, .budget = &budget, .encoded_lookup_used = &used});
    ASSERT_TRUE(reopened.ok()) << reopened.status();
    EXPECT_EQ(testing::SingleInt64(**reopened), 1);
    EXPECT_TRUE(used.load());
    EXPECT_EQ(labels->scans(), 6);
    EXPECT_EQ(MetricSum(profile, "reused_lookup_build"), 6);
  }
  EXPECT_EQ(budget.bytes_allocated(), 0);
  for (const bool missing_table : {false, true}) {
    const auto invalidate = [&](const auto& self,
                                const plan::LogicalNodePtr& node) -> plan::LogicalNodePtr {
      if (const auto* scan = std::get_if<plan::ScanNode>(node.get());
          scan && scan->table == labels) {
        auto malformed = *scan;
        if (missing_table) {
          malformed.table.reset();
        } else {
          malformed.fields.back() = labels_schema->num_fields();
        }
        return std::make_shared<const plan::LogicalNode>(std::move(malformed));
      }
      auto inputs = plan::InputsOf(*node);
      for (auto& input : inputs) {
        input = self(self, input);
      }
      return plan::WithInputs(*node, std::move(inputs));
    };
    auto malformed = *bound;
    malformed.root = invalidate(invalidate, malformed.root);
    EXPECT_TRUE(BuildPhysicalPlan(malformed).status().IsInvalid());
  }
}

TEST_F(SharedBuildsTest, EncodedLookupRebuildsForNullEqualJoinKeys) {
  // Both lookup rows encode the same tuple. Only the second join needs the NULL key
  // in its hash table to exclude the first operand's tuple.
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("topic", arrow::binary()),
                     arrow::field("shade", arrow::binary())});
  const auto labels = std::make_shared<MemoryTable>(
      schema, arrow::RecordBatchVector{arrow::RecordBatch::Make(
                  schema, 2,
                  {testing::Int64s({1, std::nullopt}), testing::Strings({"red", "red"}),
                   testing::Strings({"warm", "warm"})})});
  const auto facts = [](std::optional<int64_t> key) {
    const auto fields = arrow::schema({arrow::field("k", arrow::int64())});
    auto table = std::make_shared<MemoryTable>(
        fields,
        arrow::RecordBatchVector{arrow::RecordBatch::Make(fields, 1, {testing::Int64s({key})})},
        /*split=*/true);
    table->set_claimed_rows(256);
    return table;
  };
  plan::Catalog catalog;
  ASSERT_TRUE(catalog.Register("labels", labels).ok());
  ASSERT_TRUE(catalog.Register("first_events", facts(1)).ok());
  ASSERT_TRUE(catalog.Register("later_events", facts(std::nullopt)).ok());
  const auto parsed = sql::Parse(
      "SELECT COUNT(*) FROM ("
      "SELECT d.topic,d.shade FROM first_events f JOIN labels d ON f.k=d.k "
      "EXCEPT SELECT d.topic,d.shade FROM later_events f JOIN labels d "
      "ON f.k IS NOT DISTINCT FROM d.k) remaining");
  ASSERT_TRUE(parsed.has_value());
  const auto bound = plan::Bind(*parsed, catalog);
  ASSERT_TRUE(bound.ok()) << bound.status();
  ProfileNode profile;
  const auto op = BuildPhysicalPlan(*bound, &profile);
  ASSERT_TRUE(op.ok()) << op.status();
  const auto result = Drain(**op, ExecContext{});
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(testing::SingleInt64(**result), 0);
  EXPECT_EQ(labels->scans(), 1);
  EXPECT_EQ(MetricSum(profile, "shared_lookup_tuple_columns"), 2);
  EXPECT_EQ(MetricSum(profile, "reused_lookup_build"), 0);
}

TEST_F(SharedBuildsTest, IntersectDecodesIntegerTuplesWithADifferentKeyBetweenThem) {
  const auto labels_schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("a", arrow::int64()),
                     arrow::field("b", arrow::int64())});
  const auto labels = std::make_shared<MemoryTable>(
      labels_schema, arrow::RecordBatchVector{arrow::RecordBatch::Make(
                         labels_schema, 5,
                         {testing::Int64s({1, 2, 3, 4, 5}),
                          testing::Int64s({9, 9, std::nullopt, std::nullopt, 12}),
                          testing::Int64s({7, 7, 8, 8, 6})})});
  const auto fact_schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("p", arrow::int64())});
  const auto facts = [&](const std::vector<std::optional<int64_t>>& keys,
                         const std::vector<std::optional<int64_t>>& payloads) {
    auto table =
        std::make_shared<MemoryTable>(fact_schema,
                                      arrow::RecordBatchVector{arrow::RecordBatch::Make(
                                          fact_schema, Narrow<int64_t>(keys.size()),
                                          {testing::Int64s(keys), testing::Int64s(payloads)})},
                                      true);
    table->set_claimed_rows(256);
    return table;
  };
  plan::Catalog catalog;
  ASSERT_TRUE(catalog.Register("labels", labels).ok());
  ASSERT_TRUE(catalog.Register("f1", facts({1, 3, 1, 5}, {0, 0, 1, 0})).ok());
  ASSERT_TRUE(catalog.Register("f2", facts({2, 4, 2}, {0, 0, 1})).ok());
  ASSERT_TRUE(catalog.Register("f3", facts({2, 3}, {0, 0})).ok());
  const auto parsed = sql::Parse(
      "SELECT d.a, f.p, d.b FROM f1 f JOIN labels d ON f.k=d.k "
      "INTERSECT SELECT d.a, f.p, d.b FROM f2 f JOIN labels d ON f.k=d.k "
      "INTERSECT SELECT d.a, f.p, d.b FROM f3 f JOIN labels d ON f.k=d.k");
  ASSERT_TRUE(parsed.has_value());
  const auto bound = plan::Bind(*parsed, catalog);
  ASSERT_TRUE(bound.ok()) << bound.status();
  ProfileNode profile;
  const auto op = BuildPhysicalPlan(*bound, &profile);
  ASSERT_TRUE(op.ok()) << op.status();
  EXPECT_EQ(MetricSum(profile, "shared_lookup_tuple_columns"), 2);
  for (int scans = 1; scans <= 2; ++scans) {
    const auto result = Drain(**op, ExecContext{});
    ASSERT_TRUE(result.ok()) << result.status();
    ASSERT_EQ((*result)->num_rows(), 2);
    EXPECT_EQ(testing::Int64Column(**result, 0),
              (std::vector<std::optional<int64_t>>{9, std::nullopt}));
    EXPECT_EQ(testing::Int64Column(**result, 1), (std::vector<std::optional<int64_t>>{0, 0}));
    EXPECT_EQ(testing::Int64Column(**result, 2), (std::vector<std::optional<int64_t>>{7, 8}));
    EXPECT_EQ(labels->scans(), scans);
    EXPECT_EQ(MetricSum(profile, "reused_lookup_build"), 2 * scans);
    EXPECT_EQ(MetricSum(profile, "set_id_rows"), 0);  // the fact column is part of the key
  }
  // Both lookup fields cover the whole output, but the repeated (9, 7) must survive twice.
  const auto all = sql::Parse(
      "SELECT d.a, d.b FROM f1 f JOIN labels d ON f.k=d.k "
      "INTERSECT ALL SELECT d.a, d.b FROM f2 f JOIN labels d ON f.k=d.k");
  ASSERT_TRUE(all.has_value());
  const auto all_plan = plan::Bind(*all, catalog);
  ASSERT_TRUE(all_plan.ok()) << all_plan.status();
  ProfileNode all_profile;
  const auto all_op = BuildPhysicalPlan(*all_plan, &all_profile);
  ASSERT_TRUE(all_op.ok()) << all_op.status();
  const auto repeated = Drain(**all_op, ExecContext{});
  ASSERT_TRUE(repeated.ok()) << repeated.status();
  EXPECT_EQ(testing::Int64Column(**repeated, 0),
            (std::vector<std::optional<int64_t>>{9, 9, std::nullopt}));
  EXPECT_EQ(testing::Int64Column(**repeated, 1), (std::vector<std::optional<int64_t>>{7, 7, 8}));
  EXPECT_EQ(MetricSum(all_profile, "set_id_rows"), 0);

  const auto* set = std::get_if<plan::SetOperationNode>(bound->root.get());
  ASSERT_NE(set, nullptr);
  auto wrong_type = *set;
  for (auto& columns : wrong_type.columns) {
    columns.back().type = plan::LogicalType::kVarchar;
  }
  auto invalid = *bound;
  invalid.root = std::make_shared<const plan::LogicalNode>(std::move(wrong_type));
  EXPECT_TRUE(BuildPhysicalPlan(invalid).status().IsInvalid());
}

TEST_F(SharedBuildsTest, EncodedIntersectionHandlesEmptyInputsAndRetriesAWideLookup) {
  const auto labels_schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("a", arrow::binary()),
                     arrow::field("b", arrow::binary())});
  const std::string first(80, 'a');
  const std::string second(80, 'b');
  const auto fact_schema = arrow::schema({arrow::field("k", arrow::int64())});
  struct Case {
    std::vector<std::optional<int64_t>> left;
    std::vector<std::optional<int64_t>> right;
    bool retry = false;
  };
  const std::array cases{
      Case{.left = {}, .right = {1}},
      Case{.left = {1}, .right = {}},
      Case{.left = {1}, .right = {2}},
      Case{.left = {1}, .right = {1}, .retry = true},
  };
  for (const auto& test : cases) {
    const auto labels = std::make_shared<MemoryTable>(
        labels_schema, arrow::RecordBatchVector{arrow::RecordBatch::Make(
                           labels_schema, 2,
                           {testing::Int64s({1, 2}), testing::Strings({first, second}),
                            testing::Strings({second, first})})});
    if (test.retry) {
      // The sampled encoded lookup crosses its byte cap, while the actual raw build is tiny.
      labels->set_claimed_rows(1'000'000);
    }
    const auto facts = [&](const std::vector<std::optional<int64_t>>& values) {
      auto table = std::make_shared<MemoryTable>(
          fact_schema,
          arrow::RecordBatchVector{arrow::RecordBatch::Make(
              fact_schema, Narrow<int64_t>(values.size()), {testing::Int64s(values)})},
          true);
      table->set_claimed_rows(8'000'000);
      return table;
    };
    plan::Catalog catalog;
    ASSERT_TRUE(catalog.Register("labels", labels).ok());
    ASSERT_TRUE(catalog.Register("left_input", facts(test.left)).ok());
    ASSERT_TRUE(catalog.Register("right_input", facts(test.right)).ok());
    const auto parsed = sql::Parse(
        "SELECT d.a, d.b FROM left_input f JOIN labels d ON f.k=d.k "
        "INTERSECT SELECT d.a, d.b FROM right_input f JOIN labels d ON f.k=d.k");
    ASSERT_TRUE(parsed.has_value());
    const auto bound = plan::Bind(*parsed, catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    ProfileNode profile;
    const auto op = BuildPhysicalPlan(*bound, &profile);
    ASSERT_TRUE(op.ok()) << op.status();
    EXPECT_EQ(MetricSum(profile, "shared_lookup_tuple_columns"), 2);
    const auto result = Drain(**op, ExecContext{});
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(profile.fallback_plan() != nullptr, test.retry);
    EXPECT_EQ(MetricSum(profile, "tuple_id_bitmap"), test.retry ? 0 : 1);
    EXPECT_EQ(MetricSum(profile, "reused_lookup_build"), test.retry ? 0 : 1);
    EXPECT_EQ(MetricSum(profile, "set_id_rows"),
              test.retry ? 0 : Narrow<int64_t>(test.left.size() + test.right.size()));
    ASSERT_EQ((*result)->num_rows(), test.retry ? 1 : 0);
    if (test.retry) {
      EXPECT_TRUE((*result)->column(0)->Equals(arrow::ChunkedArray(testing::Strings({first}))));
      EXPECT_TRUE((*result)->column(1)->Equals(arrow::ChunkedArray(testing::Strings({second}))));
    }
  }
}

TEST_F(SharedBuildsTest, EncodedLookupRetriesIfTheBudgetCannotRetainABatch) {
  const auto schema = arrow::schema({arrow::field("c", arrow::int64())});
  const auto row = arrow::RecordBatch::Make(schema, 1, {testing::Int64s({42})});
  const auto source = [&] {
    return std::make_unique<testing::ScriptedSource>(schema, std::vector<Batch>{{.data = row}});
  };
  auto cache = std::make_shared<EncodedLookupCache>();
  ProfileNode profile;
  int fallbacks = 0;
  WithEncodedLookup count(std::make_unique<ReplayEncodedLookup>(source(), cache), cache,
                          [&](ProfileNode*) -> arrow::Result<std::unique_ptr<Operator>> {
                            ++fallbacks;
                            EXPECT_FALSE(cache->batches.has_value());
                            return source();
                          });
  count.set_profile(&profile);
  std::atomic<bool> used{false};
  MemoryBudget tiny(1);
  const auto fallback =
      Drain(count, {.pool = &tiny, .budget = &tiny, .encoded_lookup_used = &used});
  ASSERT_TRUE(fallback.ok()) << fallback.status();
  EXPECT_EQ(testing::SingleInt64(**fallback), 42);
  EXPECT_NE(profile.fallback_plan(), nullptr);
  EXPECT_EQ(tiny.bytes_allocated(), 0);
  EXPECT_EQ(fallbacks, 1);
  EXPECT_FALSE(used.load());

  MemoryBudget enough(1024);
  const auto reopened =
      Drain(count, {.pool = &enough, .budget = &enough, .encoded_lookup_used = &used});
  ASSERT_TRUE(reopened.ok()) << reopened.status();
  EXPECT_TRUE((*reopened)->Equals(**fallback));
  EXPECT_EQ(profile.fallback_plan(), nullptr);
  EXPECT_EQ(enough.bytes_allocated(), 0);
  EXPECT_EQ(fallbacks, 1);
  EXPECT_TRUE(used.load());
}

TEST_F(SharedBuildsTest, EncodedLookupLeavesUnrelatedOutOfMemoryToItsCaller) {
  const auto schema = arrow::schema({arrow::field("c", arrow::int64())});
  auto source = std::make_unique<testing::ScriptedSource>(schema, std::vector<Batch>{});
  const auto failure = arrow::Status::OutOfMemory("fact scan");
  source->FailAt(0, failure);
  WithEncodedLookup count(std::move(source), std::make_shared<EncodedLookupCache>(),
                          [](ProfileNode*) -> arrow::Result<std::unique_ptr<Operator>> {
                            ADD_FAILURE() << "an unrelated allocation must not retry the lookup";
                            return arrow::Status::Invalid("unexpected fallback");
                          });
  EXPECT_EQ(Drain(count, ExecContext{}).status(), failure);
}

TEST_F(SharedBuildsTest, EncodedLookupFallbackConvertsAllocationExceptionDuringOpen) {
  const auto schema = arrow::schema({arrow::field("c", arrow::int64())});
  WithEncodedLookup count(
      std::make_unique<testing::ScriptedSource>(schema, std::vector<Batch>{}),
      std::make_shared<EncodedLookupCache>(),
      [](ProfileNode*) -> arrow::Result<std::unique_ptr<Operator>> { throw std::bad_alloc(); });
  MemoryBudget budget(1024);
  EXPECT_TRUE(Drain(count, {.pool = &budget, .budget = &budget}).status().IsOutOfMemory());
}

TEST_F(SharedBuildsTest, EncodedLookupRejectsEstimatedWideInputOnItsFirstBatch) {
  const auto schema =
      arrow::schema({arrow::field("a", arrow::binary()), arrow::field("b", arrow::binary())});
  const auto row = arrow::RecordBatch::Make(
      schema, 1,
      {testing::Strings({std::string(80, 'a')}), testing::Strings({std::string(80, 'b')})});
  auto source =
      std::make_unique<testing::ScriptedSource>(schema, std::vector<Batch>{{.data = row}});
  const auto* observed = source.get();
  EncodeLookupTuple encoder(std::move(source), {0, 1}, nullptr, 750'000);
  ExecContext context;
  ASSERT_TRUE(encoder.Open(context).ok());
  const auto result = encoder.Next();
  EXPECT_TRUE(result.status().IsOutOfMemory());
  EXPECT_TRUE(result.status().message().contains("sampled lookup tuple"));
  EXPECT_EQ(observed->pulls(), 1);
  EXPECT_TRUE(encoder.Close().ok());
}

TEST_F(SharedBuildsTest, EncodesTwoLookupTuplesBelowALeftBuild) {
  const auto fact_schema = arrow::schema({arrow::field("topic_key", arrow::int64()),
                                          arrow::field("shop_key", arrow::int64()),
                                          arrow::field("amount", arrow::int64())});
  const auto facts =
      std::make_shared<MemoryTable>(fact_schema,
                                    arrow::RecordBatchVector{arrow::RecordBatch::Make(
                                        fact_schema, 8,
                                        {testing::Int64s({1, 2, 1, 2, 3, 4, 3, 4}),
                                         testing::Int64s({10, 11, 12, 10, 10, 11, 12, 12}),
                                         testing::Int64s({1, 2, 3, 4, 5, 6, 7, 8})})},
                                    true);
  const auto label_schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("label", arrow::binary()),
                     arrow::field("zone", arrow::binary())});
  const auto topic_rows = arrow::RecordBatch::Make(
      label_schema, 4,
      {testing::Int64s({1, 2, 3, 4}), testing::Strings({"red", "red", std::nullopt, std::nullopt}),
       testing::Strings({std::nullopt, std::nullopt, "blue", "blue"})});
  const auto topics =
      std::make_shared<MemoryTable>(label_schema, arrow::RecordBatchVector{topic_rows}, true);
  const auto shops = std::make_shared<MemoryTable>(
      label_schema,
      arrow::RecordBatchVector{arrow::RecordBatch::Make(
          label_schema, 3,
          {testing::Int64s({10, 11, 12}), testing::Strings({"oak", "oak", std::nullopt}),
           testing::Strings({std::nullopt, std::nullopt, "green"})})},
      true);
  topics->set_claimed_rows(2'048);
  const auto parsed = sql::Parse(
      "SELECT t.label,s.label,t.zone,s.zone,SUM(e.amount) "
      "FROM events e JOIN shops s ON e.shop_key=s.k JOIN topics t ON e.topic_key=t.k "
      "GROUP BY t.label,s.label,t.zone,s.zone "
      "ORDER BY t.label NULLS FIRST,s.label NULLS FIRST,t.zone NULLS FIRST,s.zone NULLS FIRST");
  ASSERT_TRUE(parsed.has_value());
  const auto run = [&](int64_t fact_rows, const std::shared_ptr<MemoryTable>& lookup,
                       ProfileNode& profile) -> arrow::Result<std::shared_ptr<arrow::Table>> {
    facts->set_claimed_rows(fact_rows);
    plan::Catalog catalog;
    ARROW_RETURN_NOT_OK(catalog.Register("events", facts));
    ARROW_RETURN_NOT_OK(catalog.Register("topics", lookup));
    ARROW_RETURN_NOT_OK(catalog.Register("shops", shops));
    // This test edits the bound tree directly. Keep DPccp's final order
    // so the small fact table is the control with no dictionary encoding.
    ARROW_ASSIGN_OR_RAISE(
        auto bound, plan::Bind(*parsed, catalog, {.join_order = plan::JoinOrderSearch::kDPccp}));
    // Put the outer lookup on the left so the inner lookup's output slots have a prefix.
    const auto left_build = [](const auto& self,
                               const plan::LogicalNodePtr& node) -> plan::LogicalNodePtr {
      if (const auto* group = std::get_if<plan::GroupAggregateNode>(node.get())) {
        auto join = std::get<plan::JoinNode>(*group->input);
        std::swap(join.left, join.right);
        std::swap(join.keys.front().left, join.keys.front().right);
        join.build = plan::BuildSide::kLeft;
        return plan::WithInputs(*node,
                                {std::make_shared<const plan::LogicalNode>(std::move(join))});
      }
      auto inputs = plan::InputsOf(*node);
      for (auto& input : inputs) {
        input = self(self, input);
      }
      return plan::WithInputs(*node, std::move(inputs));
    };
    bound.root = left_build(left_build, bound.root);
    const auto resolved = plan::ResolvePositions(bound);
    ARROW_ASSIGN_OR_RAISE(auto op, BuildPhysicalPlan(resolved, &profile));
    return Drain(*op, ExecContext{});
  };
  ProfileNode encoded_profile;
  const auto encoded = run(24'000, topics, encoded_profile);
  ASSERT_TRUE(encoded.ok()) << encoded.status();
  EXPECT_EQ(MetricSum(encoded_profile, "tuple_group_key_dictionaries"), 2);
  EXPECT_EQ(MetricSum(encoded_profile, "tuple_group_key_columns"), 4);
  EXPECT_EQ(MetricSum(encoded_profile, "group_key_dictionary_values"), 4);
  ProfileNode plain_profile;
  const auto plain = run(8, topics, plain_profile);
  ASSERT_TRUE(plain.ok()) << plain.status();
  EXPECT_EQ(MetricSum(plain_profile, "tuple_group_key_dictionaries"), 0);
  EXPECT_EQ((*encoded)->num_rows(), 4);
  EXPECT_TRUE((*encoded)->Equals(**plain));

  // An unmatched lookup row crosses the dictionary cap, but its label never reaches grouping.
  constexpr std::size_t kOversized = std::size_t{64} * 1024 * 1024;
  const auto long_label = arrow::MakeArrayFromScalar(
      arrow::BinaryScalar(arrow::Buffer::FromString(std::string(kOversized, 'x'))), 1);
  ASSERT_TRUE(long_label.ok()) << long_label.status();
  const auto overflow = arrow::RecordBatch::Make(
      label_schema, 1, {testing::Int64s({99}), *long_label, testing::Strings({std::nullopt})});
  const auto oversized = std::make_shared<MemoryTable>(
      label_schema, arrow::RecordBatchVector{topic_rows, overflow}, true);
  oversized->set_claimed_rows(2'048);
  ProfileNode fallback_profile;
  const auto replayed = run(24'000, oversized, fallback_profile);
  ASSERT_TRUE(replayed.ok()) << replayed.status();
  EXPECT_EQ(MetricSum(fallback_profile, "tuple_group_key_fallbacks"), 1);
  EXPECT_TRUE((*replayed)->Equals(**plain));
}

TEST_F(SharedBuildsTest, TupleGroupDictionaryRetriesOutOfMemoryBeforeOutput) {
  const auto schema =
      arrow::schema({arrow::field("topic", arrow::binary()), arrow::field("shade", arrow::binary()),
                     arrow::field("shop", arrow::binary()), arrow::field("zone", arrow::binary())});
  auto input = std::make_unique<testing::ScriptedSource>(schema, std::vector<Batch>{});
  input->FailAt(0, arrow::Status::OutOfMemory("tuple build budget"));
  const auto rows =
      arrow::RecordBatch::Make(schema, 1,
                               {testing::Strings({std::nullopt}), testing::Strings({"warm"}),
                                testing::Strings({"oak"}), testing::Strings({std::nullopt})});
  auto first = std::make_shared<GroupKeyDictionary>();
  auto second = std::make_shared<GroupKeyDictionary>();
  first->tuple_values.emplace_back(rows->column(0));
  first->encoding_failed = true;
  second->tuple_values.emplace_back(rows->column(2));
  ProfileNode profile;
  DecodeGroupTuple decoder(
      std::move(input),
      {{.columns = {0, 1}, .dictionary = first}, {.columns = {2, 3}, .dictionary = second}}, schema,
      &profile, [&](ProfileNode*) -> arrow::Result<std::unique_ptr<Operator>> {
        EXPECT_TRUE(first->tuple_values.empty());
        EXPECT_TRUE(second->tuple_values.empty());
        return std::make_unique<testing::ScriptedSource>(schema,
                                                         std::vector<Batch>{{.data = rows}});
      });
  const auto result = Drain(decoder, ExecContext{});
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ((*result)->num_rows(), 1);
  EXPECT_EQ(MetricSum(profile, "tuple_group_key_fallbacks"), 1);
  const auto* fallback_profile = profile.fallback_plan();
  first->encoding_failed = true;
  const auto reopened = Drain(decoder, ExecContext{});
  ASSERT_TRUE(reopened.ok()) << reopened.status();
  EXPECT_TRUE((*result)->Equals(**reopened));
  EXPECT_EQ(profile.fallback_plan(), fallback_profile);
  EXPECT_EQ(MetricSum(profile, "tuple_group_key_fallbacks"), 2);
  EXPECT_TRUE(Drain(decoder, ExecContext{}).status().IsOutOfMemory());
  EXPECT_EQ(MetricSum(profile, "tuple_group_key_fallbacks"), 2);
}

TEST_F(SharedBuildsTest, EncodesOnlySelectedLookupTupleRows) {
  const auto schema = arrow::schema(
      {arrow::field("topic", arrow::binary()), arrow::field("zone", arrow::binary())});
  const auto rows = arrow::RecordBatch::Make(
      schema, 4,
      {testing::Strings({"outside slice", "kept", "filtered", "kept"}),
       testing::Strings({"irrelevant", std::nullopt, "different", std::nullopt})});
  auto input = std::make_unique<testing::ScriptedSource>(
      schema, std::vector<Batch>{
                  {.data = rows->Slice(1), .selection = testing::Bools({true, false, true})}});
  auto dictionary = std::make_shared<GroupKeyDictionary>();
  EncodeLookupTuple encoder(std::move(input), {0, 1}, dictionary);
  const auto encoded = Drain(encoder, ExecContext{});
  ASSERT_TRUE(encoded.ok()) << encoded.status();
  EXPECT_EQ((*encoded)->num_rows(), 2);
  EXPECT_TRUE((*encoded)->column(0)->Equals(arrow::ChunkedArray(testing::Int32s({0, 0}))));
  ASSERT_EQ(dictionary->tuple_values.size(), 2);
  EXPECT_TRUE(dictionary->tuple_values[0].Equals(rows->column(0)->Slice(1, 1)));
  EXPECT_TRUE(dictionary->tuple_values[1].Equals(rows->column(1)->Slice(1, 1)));
}

TEST_F(SharedBuildsTest, DecodesRepeatedWideTupleLabelsInBoundedChunks) {
  const auto source_schema = arrow::schema(
      {arrow::field("tuple_id", arrow::int32()), arrow::field("other_key", arrow::int64())});
  const auto result_schema = arrow::schema({arrow::field("topic", arrow::binary()),
                                            arrow::field("other_key", arrow::int64()),
                                            arrow::field("zone", arrow::binary())});
  const auto rows = arrow::RecordBatch::Make(
      source_schema, 3, {testing::Int32s({0, 0, 0}), testing::Int64s({1, 2, 3})});
  auto input =
      std::make_unique<testing::ScriptedSource>(source_schema, std::vector<Batch>{{.data = rows}});
  const auto label = arrow::MakeArrayFromScalar(
      arrow::BinaryScalar(
          arrow::Buffer::FromString(std::string(std::size_t{9} * 1024 * 1024, 'x'))),
      1);
  ASSERT_TRUE(label.ok()) << label.status();
  auto dictionary = std::make_shared<GroupKeyDictionary>();
  dictionary->tuple_values = {*label, testing::Strings({std::nullopt})};
  DecodeGroupTuple decoder(std::move(input), {{.columns = {0, 2}, .dictionary = dictionary}},
                           result_schema, nullptr, {});
  const auto output = Drain(decoder, ExecContext{});
  ASSERT_TRUE(output.ok()) << output.status();
  ASSERT_EQ((*output)->num_rows(), 3);
  ASSERT_EQ((*output)->column(0)->num_chunks(), 3);
  for (int i = 0; i < 3; ++i) {
    EXPECT_TRUE((*output)->column(0)->chunk(i)->Equals(**label));
  }
  EXPECT_TRUE((*output)->column(1)->Equals(arrow::ChunkedArray(rows->column(1))));
  EXPECT_EQ((*output)->column(2)->null_count(), 3);
}

TEST_F(SharedBuildsTest, PlansDenseJoinWindowsForGroupedLiveColumnCompaction) {
  const auto fact_schema =
      arrow::schema({arrow::field("a", arrow::int64()), arrow::field("b", arrow::int64()),
                     arrow::field("v", arrow::int64())});
  const auto facts = std::make_shared<MemoryTable>(
      fact_schema,
      arrow::RecordBatchVector{arrow::RecordBatch::Make(
          fact_schema, 16,
          {testing::Int64s({1, 2, 3, 3, 1, 2, 3, 3, 1, 2, 3, 3, 1, 2, 3, 4}),
           testing::Int64s({1, 2, 3, 2, 1, 2, 3, 2, 1, 2, 3, 2, 1, 2, 4, 1}),
           testing::Int64s({4, 5, 6, 8, 4, 5, 6, 8, 4, 5, 6, 8, 4, 5, 6, 9})})},
      true);
  const auto labels_schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("label", arrow::binary())});
  const auto table = [&](const std::string& value) {
    return std::make_shared<MemoryTable>(
        labels_schema,
        arrow::RecordBatchVector{arrow::RecordBatch::Make(
            labels_schema, 3,
            {testing::Int64s({1, 2, 3}), testing::Strings({value, value, std::nullopt})})},
        true);
  };
  plan::Catalog catalog;
  ASSERT_TRUE(catalog.Register("facts", facts).ok());
  ASSERT_TRUE(catalog.Register("label_a", table("a")).ok());
  ASSERT_TRUE(catalog.Register("label_b", table("b")).ok());
  constexpr std::string_view kFrom =
      " FROM facts f JOIN label_a la ON f.a=la.k JOIN label_b lb ON f.b=lb.k ";
  const auto grouped = std::format(
      "SELECT la.label,lb.label,SUM(CASE WHEN f.v<5 THEN 1 ELSE 0 END) AS low,"
      "SUM(CASE WHEN f.v>=5 THEN 1 ELSE 0 END) AS high,SUM(f.v) AS total{}"
      "GROUP BY la.label,lb.label ORDER BY la.label,lb.label",
      kFrom);
  const auto run = [&](std::string_view sql, int64_t count, int64_t batch_size,
                       ProfileNode& profile) -> arrow::Result<std::shared_ptr<arrow::Table>> {
    facts->set_claimed_rows(count);
    const auto parsed = sql::Parse(sql);
    if (!parsed) {
      return arrow::Status::Invalid("failed to parse test query");
    }
    ARROW_ASSIGN_OR_RAISE(const auto bound, plan::Bind(*parsed, catalog, plan::BindOptions{}));
    ARROW_ASSIGN_OR_RAISE(auto op, BuildPhysicalPlan(bound, &profile));
    return Drain(*op, ExecContext{.batch_size = batch_size});
  };
  ProfileNode encoded_profile;
  const auto encoded = run(grouped, 10'000, 16, encoded_profile);
  ASSERT_TRUE(encoded.ok()) << encoded.status();
  EXPECT_EQ(MetricSum(encoded_profile, "group_key_dictionaries"), 2);
  // Both joins emit a 16-row masked window. The outer one feeds the compact grouped compute.
  EXPECT_EQ(MetricSum(encoded_profile, "masked_window_rows"), 32);
  ProfileNode plain_profile;
  const auto plain = run(grouped, 16, 1, plain_profile);
  ASSERT_TRUE(plain.ok()) << plain.status();
  EXPECT_EQ(MetricSum(plain_profile, "group_key_dictionaries"), 0);
  EXPECT_EQ(MetricSum(plain_profile, "masked_window_rows"), 0);
  EXPECT_TRUE((*encoded)->Equals(**plain));
  EXPECT_EQ((*encoded)->num_rows(), 3);

  ProfileNode ungrouped_profile;
  const auto ungrouped = run(std::format("SELECT f.v{}", kFrom), 10'000, 16, ungrouped_profile);
  ASSERT_TRUE(ungrouped.ok()) << ungrouped.status();
  EXPECT_EQ((*ungrouped)->num_rows(), 14);
  EXPECT_EQ(MetricSum(ungrouped_profile, "masked_window_rows"), 0);
}

TEST_F(SharedBuildsTest, EncodesLookupStringsAcrossPartsAndRestoresGroupedValues) {
  const auto facts_schema =
      arrow::schema({arrow::field("day", arrow::int64()), arrow::field("account", arrow::int64()),
                     arrow::field("amount", arrow::int64())});
  const auto fact_rows = arrow::RecordBatch::Make(
      facts_schema, 7,
      {testing::Int64s({10, 11, 10, 11, 12, 12, 99}), testing::Int64s({1, 2, 3, 4, 4, 1, 1}),
       testing::Int64s({2, 3, 5, 7, std::nullopt, 11, 99})});
  const auto facts = std::make_shared<MemoryTable>(
      facts_schema, arrow::RecordBatchVector{fact_rows->Slice(0, 3), fact_rows->Slice(3)}, true);
  const auto accounts_schema =
      arrow::schema({arrow::field("id", arrow::int64()), arrow::field("label", arrow::binary())});
  const auto accounts = std::make_shared<MemoryTable>(
      accounts_schema,
      arrow::RecordBatchVector{
          arrow::RecordBatch::Make(accounts_schema, 2,
                                   {testing::Int64s({1, 3}), testing::Strings({"west", ""})}),
          arrow::RecordBatch::Make(
              accounts_schema, 2,
              {testing::Int64s({2, 4}), testing::Strings({"west", std::nullopt})})},
      true);
  const auto bands_schema =
      arrow::schema({arrow::field("day", arrow::int64()), arrow::field("period", arrow::int64())});
  const auto bands = std::make_shared<MemoryTable>(
      bands_schema,
      arrow::RecordBatchVector{arrow::RecordBatch::Make(
          bands_schema, 3, {testing::Int64s({10, 11, 12}), testing::Int64s({1, 1, 2})})},
      true);
  const auto query = sql::Parse(
      "WITH daily AS (SELECT e.day,a.label,SUM(e.amount) AS subtotal FROM events e "
      "JOIN accounts a ON e.account=a.id GROUP BY e.day,a.label) "
      "SELECT label,period,total FROM ("
      "SELECT d.label,b.period,SUM(d.subtotal) AS total FROM daily d JOIN bands b ON d.day=b.day "
      "WHERE b.period=1 GROUP BY d.label,b.period UNION ALL "
      "SELECT d.label,b.period,SUM(d.subtotal) AS total FROM daily d JOIN bands b ON d.day=b.day "
      "WHERE b.period=2 GROUP BY d.label,b.period) u ORDER BY period,label");
  ASSERT_TRUE(query.has_value());
  plan::Catalog catalog;
  ASSERT_TRUE(catalog.Register("events", facts).ok());
  ASSERT_TRUE(catalog.Register("accounts", accounts).ok());
  ASSERT_TRUE(catalog.Register("bands", bands).ok());
  const auto execute = [&](int64_t claimed_rows,
                           ProfileNode& profile) -> arrow::Result<std::shared_ptr<arrow::Table>> {
    facts->set_claimed_rows(claimed_rows);
    ARROW_ASSIGN_OR_RAISE(const auto bound, plan::Bind(*query, catalog, plan::BindOptions{}));
    // Keep the exact fact-side sums in this fixture. With its tiny key ranges logical
    // aggregate placement would add a pre-aggregation ahead of the dimension join.
    ARROW_ASSIGN_OR_RAISE(auto op, BuildPhysicalPlan(bound, &profile));
    return Drain(*op, ExecContext{});
  };
  ProfileNode encoded_profile;
  const auto encoded = execute(20'000'000, encoded_profile);
  ASSERT_TRUE(encoded.ok()) << encoded.status();
  const auto* producer = FindSharedProducer(encoded_profile);
  ASSERT_NE(producer, nullptr);
  EXPECT_EQ(MetricSum(*producer, "group_key_dictionary_values"), 2);
  EXPECT_EQ(MetricSum(encoded_profile, "shared_fallbacks"), 0);
  ProfileNode original_profile;
  const auto original = execute(7, original_profile);
  ASSERT_TRUE(original.ok()) << original.status();
  EXPECT_EQ(FindSharedProducer(original_profile), nullptr);
  const auto renamed = (*encoded)->RenameColumns((*original)->ColumnNames());
  ASSERT_TRUE(renamed.ok()) << renamed.status();
  EXPECT_TRUE((*renamed)->Equals(**original));
  EXPECT_EQ((*encoded)->num_rows(), 5);
}

// Ids for a second batch that interns nothing. FinishDelta already returned these
// ids; its bug is reading offsets[size] and offsets[size + 1]. That read does not
// fault on Arrow 26.0.1: BinaryBuilder reserves one extra offset, and PoolBuffer
// rounds the allocation up to 64 bytes, so both slots stay inside the buffer. A
// guard page at the end of each pool allocation was checked and does not catch it.
// This test checks the ids. It stays green if FinishDelta comes back.
TEST(EncodeLookupKeyTest, RepeatedBatchDoesNotReadPastOffsetBuffer) {
  constexpr int64_t kDistinct = 32;
  std::vector<std::string> labels;
  labels.reserve(static_cast<std::size_t>(kDistinct));
  for (int64_t i = 0; i < kDistinct; ++i) {
    labels.emplace_back(std::format("{:05}", i));
  }
  std::vector<std::optional<std::string>> column(labels.begin(), labels.end());
  const auto schema = arrow::schema({arrow::field("label", arrow::binary())});
  const auto first = arrow::RecordBatch::Make(schema, kDistinct, {testing::Strings(column)});
  const std::vector<std::optional<std::string>> repeated{labels.front(), labels.back(),
                                                         std::nullopt};
  const auto second = arrow::RecordBatch::Make(schema, 3, {testing::Strings(repeated)});
  auto dictionary = std::make_shared<GroupKeyDictionary>();
  EncodeLookupKey encode(
      std::make_unique<testing::ScriptedSource>(
          schema, std::vector<Batch>{Batch{.data = first}, Batch{.data = second}}),
      /*column=*/0, dictionary);
  ASSERT_TRUE(encode.Init().ok());
  ExecContext ctx;
  ASSERT_TRUE(encode.Open(ctx).ok());
  const auto encoded_first = encode.Next();
  ASSERT_TRUE(encoded_first.ok()) << encoded_first.status();
  const auto encoded_second = encode.Next();
  ASSERT_TRUE(encoded_second.ok()) << encoded_second.status();
  const auto end = encode.Next();
  ASSERT_TRUE(end.ok()) << end.status();
  ASSERT_TRUE(end->end());
  ASSERT_NE(dictionary->values, nullptr);
  const auto& dict = static_cast<const arrow::BinaryArray&>(*dictionary->values);
  ASSERT_EQ(dict.length(), kDistinct);
  EXPECT_EQ(dict.GetString(0), labels.front());
  EXPECT_EQ(dict.GetString(kDistinct - 1), labels.back());
  const auto& first_ids = static_cast<const arrow::Int32Array&>(*encoded_first->data->column(0));
  EXPECT_EQ(first_ids.Value(0), 0);
  EXPECT_EQ(first_ids.Value(kDistinct - 1), static_cast<int32_t>(kDistinct - 1));
  const auto& ids = static_cast<const arrow::Int32Array&>(*encoded_second->data->column(0));
  ASSERT_EQ(ids.length(), 3);
  EXPECT_EQ(ids.Value(0), 0);
  EXPECT_EQ(ids.Value(1), static_cast<int32_t>(kDistinct - 1));
  EXPECT_TRUE(ids.IsNull(2));
  ASSERT_TRUE(encode.Close().ok());
}

TEST_F(SharedBuildsTest, KeepsReaderKeyRestrictionsAlongsideLikeAndNotLike) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("tag", arrow::binary())});
  const auto batch = arrow::RecordBatch::Make(
      schema, 5,
      {testing::Int64s({1, 2, 3, 4, 5}),
       testing::Strings({"tag\xff", "other", "tagx", std::nullopt, "more"})});
  const auto table = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, true);
  table->set_claimed_rows(20'000'000);
  const auto run = Execute(
      "WITH labels AS (SELECT k, MAX(tag) AS label, COUNT(*) AS n FROM t GROUP BY k) "
      "SELECT a.k,b.k FROM labels a JOIN labels b ON a.n=b.n "
      "WHERE a.k IN (1,2) AND a.label LIKE 'tag_' AND b.k IN (2,3) AND b.label NOT LIKE 'tag_'",
      table);
  ASSERT_TRUE(run.ok()) << run.status();
  EXPECT_EQ(run->shared_rows, 3);
  ASSERT_EQ(run->rows->num_rows(), 1);
  EXPECT_TRUE(run->rows->column(0)->Equals(arrow::ChunkedArray(testing::Int64s({1}))));
  EXPECT_TRUE(run->rows->column(1)->Equals(arrow::ChunkedArray(testing::Int64s({2}))));
}

TEST_F(SharedBuildsTest, AppliesOnlyShortCombinedListsBeforeGrouping) {
  const auto table = KeyedTable();
  table->set_claimed_rows(20'000'000);
  const std::string query =
      "WITH g AS (SELECT k+1 AS bucket, COUNT(*) AS n FROM t GROUP BY k+1) "
      "SELECT a.bucket,b.bucket FROM g a JOIN g b ON a.n=b.n "
      "WHERE a.bucket IN (1,11,12,13,14) AND b.bucket IN ";
  // Only keys 1 and 2 exist in these lists. One overlap keeps the combined size at nine.
  for (const auto& [list, shared_rows] :
       std::vector<std::pair<std::string, int>>{{"(2,15,16,17,11)", 2},
                                                {"(2,15,16,17,18)", 7},
                                                {"(2,11,12,13,14,15,16,17,18,19)", 7},
                                                {"(2,15,16,17,18) AND b.bucket IN (2,14)", 2}}) {
    SCOPED_TRACE(list);
    const auto run = Execute(query + list, table);
    ASSERT_TRUE(run.ok()) << run.status();
    EXPECT_EQ(run->shared_rows, shared_rows);
  }
}

TEST_F(SharedBuildsTest, CollectsReaderKeysThroughAComputedScoreAndAPostAggregateFilter) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto batch =
      arrow::RecordBatch::Make(schema, 8,
                               {testing::Int64s({1, 1, 3, 3, 7, 7, std::nullopt, std::nullopt}),
                                testing::Int64s({1, 3, 8, std::nullopt, 6, 6, -2, 0})});
  const auto table = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, true);
  const std::string query =
      "WITH scores AS (SELECT k AS band, COUNT(*) AS n, "
      "CASE WHEN AVG(v)>0e0 THEN AVG(v)*2e0 ELSE 0e0 END AS points FROM t GROUP BY k "
      "HAVING STDDEV_POP(v)>=0e0), "
      "published AS (SELECT points AS score, n AS samples, band AS channel FROM scores) "
      "SELECT a.channel,b.channel,a.score,b.score FROM published a JOIN published b "
      "ON a.samples=b.samples WHERE a.channel=1 ";
  struct Case {
    std::string_view right;
    int64_t shared_groups;
    int64_t pairs;
  };
  for (const Case test : {Case{.right = "AND b.channel=3", .shared_groups = 2, .pairs = 1},
                          Case{.right = "AND b.channel>1", .shared_groups = 4, .pairs = 2},
                          Case{.right = "AND b.channel IS NULL", .shared_groups = 4, .pairs = 1},
                          Case{.right = "", .shared_groups = 4, .pairs = 4}}) {
    SCOPED_TRACE(test.right);
    const auto sql = query + std::string(test.right) + " ORDER BY a.channel,b.channel";
    table->set_claimed_rows(20'000'000);
    const auto shared = Execute(sql, table);
    ASSERT_TRUE(shared.ok()) << shared.status();
    EXPECT_EQ(shared->shared_rows, test.shared_groups);
    EXPECT_EQ(shared->shared_fallbacks, 0);
    table->set_claimed_rows(batch->num_rows());
    const auto control = Execute(sql, table);
    ASSERT_TRUE(control.ok()) << control.status();
    EXPECT_EQ(control->shared_rows, std::nullopt);
    EXPECT_EQ(control->rows->num_rows(), test.pairs);
    EXPECT_TRUE(shared->rows->Equals(*control->rows));
  }
}

std::string ReadTwoScores(std::string_view score) {
  return std::format(
      "WITH scores AS (SELECT k, COUNT(*) AS n, {} AS score FROM t GROUP BY k "
      "HAVING STDDEV_POP(v)>=0e0) SELECT a.score,b.score FROM scores a JOIN scores b "
      "ON a.n=b.n WHERE a.k=1 AND b.k=2",
      score);
}

TEST_F(SharedBuildsTest, WidensBothCoalesceFallbacksForASelectedNullAverage) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64()),
                     arrow::field("reserve", arrow::decimal128(38, 2))});
  const auto batch =
      arrow::RecordBatch::Make(schema, 6,
                               {testing::Int64s({1, 1, 2, 2, 3, 3}),
                                testing::Int64s({std::nullopt, std::nullopt, 2, 5, 6, 8}),
                                testing::Decimals(38, 2, {"325", "425", "900", "900", "0", "0"})});
  const auto table = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, true);
  table->set_claimed_rows(20'000'000);
  // The HAVING input is present even in the selected group whose average is NULL.
  const auto shared = Execute(
      "WITH g AS (SELECT k, COUNT(*) AS n, COALESCE(AVG(v),MAX(k)) AS whole, "
      "COALESCE(AVG(v),MAX(reserve)) AS scaled FROM t GROUP BY k HAVING STDDEV_POP(k)>=0e0) "
      "SELECT a.whole,a.scaled,b.whole,b.scaled FROM g a JOIN g b ON a.n=b.n "
      "WHERE a.k=1 AND b.k=2",
      table);
  ASSERT_TRUE(shared.ok()) << shared.status();
  EXPECT_EQ(shared->shared_rows, 2);
  EXPECT_EQ(shared->shared_fallbacks, 0);
  ASSERT_EQ(shared->rows->num_rows(), 1);
  ASSERT_EQ(shared->rows->num_columns(), 4);
  const auto value = [&](int col) { return shared->rows->column(col)->GetScalar(0).ValueOrDie(); };
  EXPECT_TRUE(value(0)->Equals(arrow::DoubleScalar(1.0)));
  EXPECT_TRUE(value(1)->Equals(arrow::DoubleScalar(4.25)));
  EXPECT_TRUE(value(2)->Equals(arrow::DoubleScalar(3.5)));
  EXPECT_TRUE(value(3)->Equals(arrow::DoubleScalar(3.5)));
}

TEST_F(SharedBuildsTest, PreservesSelectedValuesThroughNullableAndWidenedCaseArms) {
  const auto table = KeyedTable();
  struct Case {
    std::string_view score;
    int64_t groups = 2;
  };
  for (const auto& [score, groups] :
       {Case{.score = "CASE WHEN MAX(v) IS NULL THEN 17 ELSE MAX(v) END"},
        // The binder represents IS NOT NULL in an expression as a boolean NOT around IS NULL.
        // General boolean expressions are outside the sharing rule's skip-safety proof.
        Case{.score = "CASE WHEN MAX(v) IS NOT NULL THEN COUNT(*) END", .groups = 7},
        Case{.score = "CASE WHEN MAX(v) IN (2,3) THEN COUNT(*) ELSE NULL END"},
        Case{.score = "CASE WHEN MAX(v) NOT IN (1,2) THEN MAX(v) END"},
        Case{.score = "CASE WHEN MAX(v)>MIN(v) THEN MAX(v) END"},
        Case{.score = "CASE WHEN MAX(v) IS DISTINCT FROM MIN(v) THEN 4 ELSE MAX(k) END"},
        Case{.score = "CASE WHEN MAX(v) IS NOT DISTINCT FROM MIN(v) THEN 4 ELSE MAX(k) END"}}) {
    SCOPED_TRACE(score);
    const auto sql = ReadTwoScores(score);
    table->set_claimed_rows(60);
    const auto control = Execute(sql, table);
    ASSERT_TRUE(control.ok()) << control.status();
    ASSERT_EQ(control->rows->num_rows(), 1);
    table->set_claimed_rows(20'000'000);
    const auto shared = Execute(sql, table);
    ASSERT_TRUE(shared.ok()) << shared.status();
    EXPECT_EQ(shared->shared_rows, groups);
    EXPECT_TRUE(shared->rows->Equals(*control->rows));
  }
}

TEST_F(SharedBuildsTest, AReaderKeyCannotHideACheckedCastInAnUnusedGroup) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto batch = arrow::RecordBatch::Make(
      schema, 3, {testing::Int64s({1, 2, 3}), testing::Int64s({5, 9, 999'999'999})});
  const auto table = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, true);
  // The first conversion is explicit. The second comes from the CASE result type.
  for (const std::string_view score :
       {"CASE WHEN AVG(v)>0e0 THEN CAST(MAX(v) AS SMALLINT) ELSE 0 END",
        "CASE WHEN CAST(MAX(v) AS SMALLINT)>0 THEN 1 ELSE 0 END",
        "CASE WHEN k=3 THEN MAX(v) ELSE CAST(0 AS DECIMAL(38,30)) END"}) {
    SCOPED_TRACE(score);
    const auto query = ReadTwoScores(score);
    table->set_claimed_rows(3);
    const auto control = Execute(query, table);
    ASSERT_FALSE(control.ok());
    ASSERT_TRUE(control.status().message().contains("cast")) << control.status();
    table->set_claimed_rows(20'000'000);
    const auto shared = Execute(query, table);
    ASSERT_FALSE(shared.ok());
    EXPECT_EQ(shared.status(), control.status());
  }
}

TEST_F(SharedBuildsTest, AppliesCommonHavingBeforeRetainingSharedGroups) {
  const auto table = KeyedTable();
  struct Case {
    std::string_view condition;
    int64_t retained;
    int64_t rows;
  };
  for (const auto& c :
       {Case{.condition = "WHERE size >= 9", .retained = 4, .rows = 8},
        Case{.condition = "WHERE size < 9", .retained = 7, .rows = 7},
        Case{.condition = "WHERE size >= 8", .retained = 7, .rows = 11},
        Case{.condition = "", .retained = 7, .rows = 11},
        Case{.condition = "WHERE size >= 9 AND size <= 20", .retained = 4, .rows = 8}}) {
    SCOPED_TRACE(c.condition);
    // The two readers project the group count at different positions.
    const auto sql = std::format(
        "WITH grouped AS (SELECT k, COUNT(*) AS n FROM t GROUP BY k) "
        "SELECT k FROM (SELECT k FROM grouped WHERE n >= 9 UNION ALL "
        "SELECT k FROM (SELECT n AS size, k FROM grouped) r {}) u ORDER BY k",
        c.condition);
    table->set_claimed_rows(60);
    const auto control = Execute(sql, table);
    ASSERT_TRUE(control.ok()) << control.status();
    table->set_claimed_rows(20'000'000);
    const auto shared = Execute(sql, table);
    ASSERT_TRUE(shared.ok()) << shared.status();
    EXPECT_EQ(shared->shared_rows, c.retained);
    EXPECT_EQ(shared->shared_fallbacks, 0);
    EXPECT_EQ(shared->rows->num_rows(), c.rows);
    EXPECT_TRUE(shared->rows->Equals(*control->rows));
  }
}

TEST_F(SharedBuildsTest, AppliesExactHavingLiteralsToTypedAndNullableGroups) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64()),
                     arrow::field("d", arrow::date32())});
  const auto batch = arrow::RecordBatch::Make(
      schema, 6,
      {testing::Int64s({std::nullopt, std::nullopt, 1, 1, 2, 3}),
       testing::Int64s({7, 8, 4, 5, 9, 2}), testing::Dates({7, 8, 4, 5, 9, 2})});
  const auto table = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, true);
  struct Case {
    std::string_view aggregate;
    std::string_view literal;
    int64_t groups;
  };
  for (const auto& c :
       {Case{.aggregate = "MIN(d)", .literal = "DATE '1970-01-05'", .groups = 3},
        Case{.aggregate = "MIN(CAST(v AS DECIMAL(8, 2)))", .literal = "4.01", .groups = 2},
        Case{.aggregate = "SUM(v)", .literal = "9", .groups = 3}}) {
    const auto sql = std::format(
        "WITH g AS (SELECT k, {} AS m FROM t GROUP BY k) "
        "SELECT k FROM (SELECT k FROM g WHERE m >= {} UNION ALL "
        "SELECT k FROM g WHERE m >= {}) u ORDER BY k",
        c.aggregate, c.literal, c.literal);
    SCOPED_TRACE(sql);
    table->set_claimed_rows(6);
    const auto control = Execute(sql, table);
    ASSERT_TRUE(control.ok()) << control.status();
    table->set_claimed_rows(20'000'000);
    const auto shared = Execute(sql, table);
    ASSERT_TRUE(shared.ok()) << shared.status();
    EXPECT_EQ(shared->shared_rows, c.groups);
    EXPECT_EQ(shared->rows->num_rows(), 2 * c.groups);
    EXPECT_EQ(shared->rows->column(0)->null_count(), 2);
    EXPECT_TRUE(shared->rows->Equals(*control->rows));
  }
}

TEST_F(SharedBuildsTest, ProfilesTheHavingFilterOnAProducerSharedAcrossAJoin) {
  const auto table = KeyedTable();
  table->set_claimed_rows(20'000'000);
  const auto plan = PlanOf(
      "WITH g AS (SELECT k, COUNT(*) AS n FROM t GROUP BY k) "
      "SELECT a.k FROM g a JOIN g b ON a.k = b.k WHERE a.n >= 9 AND b.n >= 9",
      table);
  ASSERT_TRUE(plan.ok()) << plan.status();
  ProfileNode profile;
  const auto op = BuildPhysicalPlan(*plan, &profile);
  ASSERT_TRUE(op.ok()) << op.status();
  const auto count_readers = [&](const auto& self, const ProfileNode& node) -> int {
    int readers = 0;
    if (const auto* producer = node.shared_producer(); producer != nullptr) {
      EXPECT_EQ(producer->name(), "Filter");
      ++readers;
    }
    for (const ProfileNode* child : node.children()) {
      readers += self(self, *child);
    }
    return readers;
  };
  EXPECT_EQ(count_readers(count_readers, profile), 2);
}

TEST_F(SharedBuildsTest, ReaderKeysAboveAnOrderedLimitCannotChangeItsFirstGroups) {
  const auto table = KeyedTable();  // Keys 0 through 6.
  table->set_claimed_rows(20'000'000);
  const auto shared = Execute(
      "WITH first_two AS (SELECT k, COUNT(*) AS n FROM t GROUP BY k ORDER BY k LIMIT 2) "
      "SELECT a.n,b.n FROM first_two a JOIN first_two b ON a.k=b.k WHERE a.k=5 AND b.k=5",
      table);
  ASSERT_TRUE(shared.ok()) << shared.status();
  EXPECT_EQ(shared->shared_rows, 7);
  EXPECT_EQ(shared->rows->num_rows(), 0);
}

TEST_F(SharedBuildsTest, RejectsIncompleteUnionColumnMapsBeforeSharing) {
  const auto table = KeyedTable();
  table->set_claimed_rows(20'000'000);
  for (const std::string_view op : {"UNION", "UNION ALL"}) {
    const auto valid = PlanOf(
        std::format("WITH g AS (SELECT k, COUNT(*) AS n FROM (SELECT k,v FROM t {} SELECT k,v "
                    "FROM t) u GROUP BY k) SELECT a.k,b.k FROM g a JOIN g b ON a.n=b.n "
                    "WHERE a.k IN (1,3) AND b.k IN (3,5)",
                    op),
        table);
    ASSERT_TRUE(valid.ok()) << valid.status();
    const auto groups = plan::SharedSubPlans(*valid);
    ASSERT_FALSE(groups.empty());
    ASSERT_TRUE(plan::WorthSharing(groups.front()));

    for (const bool missing_list : {true, false}) {
      SCOPED_TRACE(std::format("{} missing list={}", op, missing_list));
      const auto omit = [&](const auto& self,
                            const plan::LogicalNodePtr& node) -> plan::LogicalNodePtr {
        const auto omit_columns = [&](auto set) {
          if (missing_list) {
            set.columns.pop_back();
          } else {
            set.columns.back().clear();
          }
          return std::make_shared<const plan::LogicalNode>(std::move(set));
        };
        if (const auto* set = std::get_if<plan::SetOperationNode>(node.get())) {
          return omit_columns(*set);
        }
        if (const auto* set = std::get_if<plan::UnionAllNode>(node.get())) {
          return omit_columns(*set);
        }
        auto inputs = plan::InputsOf(*node);
        for (auto& input : inputs) {
          input = self(self, input);
        }
        return plan::WithInputs(*node, std::move(inputs));
      };
      auto malformed = *valid;
      malformed.root = omit(omit, malformed.root);
      const auto result = BuildPhysicalPlan(malformed);
      ASSERT_TRUE(result.status().IsInvalid()) << result.status();
      EXPECT_TRUE(
          result.status().message().contains(missing_list ? "column lists for" : "columns for"))
          << result.status();
    }
  }
}

TEST_F(SharedBuildsTest, SharedKeyRestrictionPreservesOverflowInAnUnusedGroup) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto batch = arrow::RecordBatch::Make(
      schema, 3, {testing::Int64s({1, 2, 3}), testing::Int64s({2, 3, INT64_MAX})});
  const auto table = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, true);
  table->set_claimed_rows(20'000'000);
  const auto result = Execute(
      "WITH g AS (SELECT k, MAX(x) AS n FROM (SELECT k,v+1 AS x FROM t UNION "
      "SELECT k,v FROM t) u GROUP BY k) SELECT a.k,b.k FROM g a JOIN g b ON a.n=b.n "
      "WHERE a.k=1 AND b.k=2",
      table);
  ASSERT_FALSE(result.ok());
  const auto message = result.status().message();
  EXPECT_TRUE(message.contains("overflow") || message.contains("Overflow")) << result.status();
}

// A reducing shape alone does not make its output small. Sparse, multi-column key domains can
// predict a result beyond the materialization cap, without allocating a large test table.
TEST_F(SharedBuildsTest, RecomputesWhenTheGroupEstimateExceedsTheSharedResultCap) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  std::vector<std::optional<int64_t>> keys;
  keys.reserve(8192);
  for (int i = 0; i < 8192; ++i) {
    keys.emplace_back(i % 2 == 0 ? 0 : 100'000'000);
  }
  auto table = std::make_shared<MemoryTable>(
      schema,
      arrow::RecordBatchVector{arrow::RecordBatch::Make(
          schema, 8192, arrow::ArrayVector{testing::Int64s(keys), testing::Int64s(keys)})},
      /*split=*/true);
  table->set_claimed_rows(100'000'000);
  auto run = Execute(
      "WITH g AS (SELECT k, v, COUNT(*) AS n FROM t GROUP BY k, v) "
      "SELECT COUNT(*) FROM g AS a, g AS b WHERE a.k = b.k AND a.v = b.v",
      table);
  ASSERT_TRUE(run.ok()) << run.status().ToString();
  EXPECT_EQ(run->shared_rows, std::nullopt);
  EXPECT_EQ(run->parts_scanned, 2);
  ASSERT_NE(run->rows, nullptr);
  ASSERT_EQ(run->rows->num_rows(), 1);
  EXPECT_EQ(static_cast<const arrow::Int64Array&>(*run->rows->column(0)->chunk(0)).Value(0), 2);
}

TEST_F(SharedBuildsTest, SpendsOneRefinementBudgetAcrossRepeatedAggregates) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  std::vector<std::optional<int64_t>> values(8192, 0);
  values.back() = 100'000'000;
  const auto keys = testing::Int64s(values);
  const auto batch = arrow::RecordBatch::Make(schema, keys->length(), {keys, keys});

  // Each disjunction fits the per-filter budget, but eight of them exceed the stage budget.
  std::string filter = "k = 0";
  for (int i = 1; i <= 12; ++i) {
    filter += std::format(" OR (v = {0} AND k <> {0})", i);
  }
  plan::Catalog catalog;
  std::vector<std::shared_ptr<MemoryTable>> tables;
  std::string ctes;
  std::string joins;
  for (int i = 0; i < 8; ++i) {
    auto table = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, true);
    table->set_claimed_rows(100'000'000);
    ASSERT_TRUE(catalog.Register(std::format("t{}", i), table).ok());
    tables.push_back(std::move(table));
    if (i > 0) {
      ctes += ", ";
      joins += std::format(" JOIN g{0} a{0} ON a0.k = a{0}.k", i);
    } else {
      joins = "g0 a0";
    }
    ctes += std::format("g{0} AS (SELECT k, v FROM t{0} WHERE {1} GROUP BY k, v)", i, filter);
    joins += std::format(" JOIN g{0} b{0} ON a{0}.k = b{0}.k", i);
  }
  const auto parsed = sql::Parse(std::format("WITH {} SELECT COUNT(*) FROM {}", ctes, joins));
  ASSERT_TRUE(parsed.has_value());
  const auto bound = plan::Bind(*parsed, catalog, plan::BindOptions{});
  ASSERT_TRUE(bound.ok()) << bound.status().ToString();
  const auto groups = plan::SharedSubPlans(*bound);
  ASSERT_EQ(groups.size(), tables.size());
  for (const auto& group : groups) {
    int exhausted = 0;
    ASSERT_FALSE(plan::WorthSharing(group, exhausted));
    ASSERT_TRUE(plan::WorthSharing(group)) << "every candidate would fit with a fresh budget";
  }
  const auto run = ExecutePlan(*bound, tables.front());
  ASSERT_TRUE(run.ok()) << run.status().ToString();
  EXPECT_EQ(tables.front()->scanned_parts().size(), 1U) << "the first aggregate was shared";
  EXPECT_EQ(tables.back()->scanned_parts().size(), 2U) << "the last aggregate was recomputed";
}

TEST_F(SharedBuildsTest, SharedCostDoesNotExposeOverflowInExcludedGroups) {
  const auto schema = arrow::schema(
      {arrow::field("k", arrow::int64()), arrow::field("v", arrow::decimal128(38, 0))});
  const std::string largest(38, '9');
  const auto batch = arrow::RecordBatch::Make(
      schema, 4,
      arrow::ArrayVector{testing::Int64s({1, 2, 3, 3}),
                         testing::Decimals(38, 0, {"1", "1", largest, largest})});
  const auto table = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch});
  constexpr std::string_view kFiltered =
      "WITH g AS (SELECT k, SUM(v) AS n FROM t GROUP BY k) "
      "SELECT a.k, b.k FROM g AS a JOIN g AS b ON a.n = b.n WHERE a.k = 1 AND b.k = ";
  for (const int64_t claimed : {4, 20'000'000}) {
    table->set_claimed_rows(claimed);
    auto run = Execute(std::string(kFiltered) + "2", table);
    ASSERT_TRUE(run.ok()) << run.status().ToString();
    ASSERT_EQ(run->rows->num_rows(), 1);
    EXPECT_EQ(static_cast<const arrow::Int64Array&>(*run->rows->column(0)->chunk(0)).Value(0), 1);
    EXPECT_EQ(static_cast<const arrow::Int64Array&>(*run->rows->column(1)->chunk(0)).Value(0), 2);
    auto overflow = Execute(std::string(kFiltered) + "3", table);
    ASSERT_FALSE(overflow.ok());
    EXPECT_NE(overflow.status().ToString().find("overflow"), std::string::npos);

    // IN lists stay on the readers. Pushing their union through SUM would hide key 3's overflow.
    const auto unused = Execute(
        "WITH g AS (SELECT k, SUM(v) AS n FROM t GROUP BY k) "
        "SELECT a.k,b.k FROM g a JOIN g b ON a.n=b.n WHERE a.k IN (1,4) AND b.k IN (2,5)",
        table);
    ASSERT_FALSE(unused.ok());
    EXPECT_TRUE(unused.status().message().contains("SUM overflow")) << unused.status();
  }
}

TEST_F(SharedBuildsTest, SharedCostDoesNotReadAPrunedUnionBranch) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto batch =
      arrow::RecordBatch::Make(schema, 1, arrow::ArrayVector{testing::Int64s({4'000'000'000})});
  const auto table =
      std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, /*split=*/true);
  table->set_claimed_rows(20'000'000);
  auto run = Execute(
      "WITH g AS (SELECT tag, MAX(v) AS n FROM (SELECT 1 AS tag, k AS v FROM t "
      "UNION ALL SELECT 2 AS tag, k AS v FROM t UNION ALL SELECT 3 AS tag, k*k AS v FROM t) u "
      "GROUP BY tag) SELECT a.tag, b.tag FROM g a JOIN g b ON a.n = b.n "
      "WHERE a.tag = 1 AND b.tag = 2",
      table);
  ASSERT_TRUE(run.ok()) << run.status().ToString();
  EXPECT_EQ(run->rows->num_rows(), 1);
  EXPECT_EQ(run->parts_scanned, 2) << "only the two selected constant-tag branches run";
}

// The gate's second half, which the measurement had to teach: a sub-plan must be *dear* as well as
// reducing. Reading little is cheaper to do twice than to hold -- measured at 1.017x on the one
// query of the workload whose shared join read about a million rows.
TEST_F(SharedBuildsTest, RefusesASubPlanTooCheapToBeWorthHolding) {
  const auto table = KeyedTable();
  table->set_claimed_rows(1'000);
  auto run = Execute(kTwiceReferencedCte, table);
  ASSERT_TRUE(run.ok()) << run.status().ToString();
  EXPECT_EQ(run->parts_scanned, 6) << "read twice: holding this would cost more than it saves";
}

// And the first half: a sub-plan that does not reduce. Two references to a bare table repeat a
// scan, and holding its rows to avoid reading them is the trade the gate exists to refuse -- the
// shape that would otherwise hold 379 million rows of the workload's largest query.
TEST_F(SharedBuildsTest, RefusesARepeatedSubPlanThatDoesNotReduce) {
  const auto table = KeyedTable();
  table->set_claimed_rows(20'000'000);
  auto run = Execute("SELECT COUNT(*) FROM t AS a, t AS b WHERE a.k = b.k", table);
  ASSERT_TRUE(run.ok()) << run.status().ToString();
  EXPECT_EQ(run->parts_scanned, 6) << "a scan is not a sub-plan worth holding the output of";
}

// **The wrong answer this pass once gave.** Two sub-plans over one self-join, one grouping by
// `a.k` and the other by `b.k`, compute different groups -- but a table's field was one origin
// wherever it was read, so they keyed as one, and the second was answered from the first's result:
// SUM(s2.n) came out 72 where it is 48. Each reference's path now tells the two sides apart; what
// the two sub-plans really repeat is the join under them, which reduces nothing and is not held.
TEST_F(SharedBuildsTest, AnswersTwoSidesOfASelfJoinEachFromItsOwnRows) {
  constexpr std::string_view kQuery =
      "SELECT COUNT(*), SUM(s1.n), SUM(s2.n) FROM "
      "(SELECT a.k AS g, COUNT(*) AS n FROM t AS a, t AS b WHERE a.k = b.v AND b.v > 3 "
      "GROUP BY a.k) AS s1, "
      "(SELECT b.k AS g, COUNT(*) AS n FROM t AS a, t AS b WHERE a.k = b.v AND b.v > 3 "
      "GROUP BY b.k) AS s2 "
      "WHERE s1.g = s2.g";
  const auto shared = KeyedTable();
  shared->set_claimed_rows(20'000'000);  // past the gate, while holding 60 rows
  auto with = Execute(kQuery, shared);
  ASSERT_TRUE(with.ok()) << with.status().ToString();
  auto without = Execute(kQuery, KeyedTable());
  ASSERT_TRUE(without.ok()) << without.status().ToString();
  ASSERT_NE(with->rows, nullptr);
  ASSERT_NE(without->rows, nullptr);
  EXPECT_EQ(with->shared_rows, std::nullopt) << "the two sub-plans differ; their join is a join";
  EXPECT_TRUE(with->rows->Equals(*without->rows)) << with->rows->ToString() << "\nagainst\n"
                                                  << without->rows->ToString();
  const auto& sums = static_cast<const arrow::Decimal128Array&>(*with->rows->column(2)->chunk(0));
  EXPECT_EQ(sums.FormatValue(0), "48") << "SUM(s2.n): each b row with v in 4..6 meets 8 a rows";
}

// Nothing shared, nothing changed: the plan of a query with no repetition is the plan it was.
TEST_F(SharedBuildsTest, LeavesAPlanWithNoRepetitionAlone) {
  const auto table = KeyedTable();
  table->set_claimed_rows(20'000'000);
  auto run = Execute("SELECT k, COUNT(*) AS n FROM t GROUP BY k", table);
  ASSERT_TRUE(run.ok()) << run.status().ToString();
  EXPECT_EQ(run->parts_scanned, 3);
}

// ---- UnionAll (ADR 0036): hand-built, since no query reaches a union before its binder does ----

plan::LogicalNodePtr Node(plan::LogicalNode node) {
  return std::make_shared<const plan::LogicalNode>(std::move(node));
}

plan::BoundColumn Bigint(plan::ColumnId id) {
  return plan::BoundColumn{.id = id, .name = "c", .type = plan::LogicalType::kBigInt};
}

plan::ColumnId Id(std::uint32_t id) { return plan::ColumnId{id}; }

// GROUP BY k of `table` with COUNT(*), or MIN(v) with `min`, under a Project: an aggregate-topped
// sub-plan, the shape the gate admits. Its columns are minted from `first` on.
plan::LogicalNodePtr Grouped(const std::shared_ptr<MemoryTable>& table, std::uint32_t first,
                             bool min = false) {
  const plan::AggregateCall call =
      min ? plan::AggregateCall{.kind = plan::AggKind::kMin,
                                .arg = Bigint(Id(first + 1)),
                                .type = plan::LogicalType::kBigInt,
                                .id = Id(first + 3)}
          : plan::AggregateCall{.kind = plan::AggKind::kCountStar, .id = Id(first + 3)};
  return Node(
      plan::ProjectNode{.input = Node(plan::GroupAggregateNode{
                            .input = Node(plan::ScanNode{.table = table,
                                                         .table_name = "t",
                                                         .fields = {0, 1},
                                                         .ids = {Id(first), Id(first + 1)}}),
                            .keys = {Bigint(Id(first))},
                            .key_ids = {Id(first + 2)},
                            .aggregates = {call}}),
                        .columns = {Bigint(Id(first + 2)), Bigint(Id(first + 3))},
                        .constants = {},
                        .ids = {Id(first + 4), Id(first + 5)}});
}

TEST_F(SharedBuildsTest, AReaderAliasThatReadsTheCountKeepsEveryMatchingGroup) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto keys = testing::Int64s({1, 1, 2, 3});
  auto table = std::make_shared<MemoryTable>(
      schema, arrow::RecordBatchVector{arrow::RecordBatch::Make(schema, 4, {keys, keys})}, true);
  const auto group = [&](std::uint32_t first) {
    return std::get<plan::ProjectNode>(*Grouped(table, first)).input;
  };
  const auto select_one = [](plan::LogicalNodePtr input, plan::ColumnId id) {
    return Node(plan::FilterNode{
        .input = std::move(input),
        .predicates = {{.column = Bigint(id),
                        .constant = {.type = plan::LogicalType::kBigInt, .value = Int128{1}},
                        .span = {}}}});
  };
  auto alias = Bigint(Id(12));  // The ID names k, but the physical slot reads COUNT(*).
  alias.index = 1;
  const auto projected =
      Node(plan::ProjectNode{.input = group(10), .columns = {alias}, .ids = {Id(14)}});
  const auto join = Node(plan::JoinNode{.kind = plan::JoinKind::kInner,
                                        .left = select_one(projected, Id(14)),
                                        .right = select_one(group(20), Id(22)),
                                        .keys = {{.left = Bigint(Id(14)), .right = Bigint(Id(22))}},
                                        .build = plan::BuildSide::kRight});
  const auto root =
      Node(plan::ProjectNode{.input = join, .columns = {Bigint(Id(14))}, .ids = {Id(30)}});
  const plan::LogicalPlan query{.root = root, .output = {{.name = "alias", .id = Id(30)}}};
  const auto control = ExecutePlan(query, table);
  ASSERT_TRUE(control.ok()) << control.status();
  ASSERT_EQ(control->rows->num_rows(), 2);  // Keys 2 and 3 each occur once.
  table->set_claimed_rows(20'000'000);
  const auto shared = ExecutePlan(query, table);
  ASSERT_TRUE(shared.ok()) << shared.status();
  EXPECT_EQ(shared->shared_rows, 3);
  EXPECT_TRUE(shared->rows->Equals(*control->rows));
}

// The union of `a` and `b`, its two columns #first and #first + 1.
plan::LogicalNodePtr UnionOf(const plan::LogicalNodePtr& a, const plan::LogicalNodePtr& b,
                             std::uint32_t first) {
  plan::UnionAllNode node{.inputs = {a, b}, .columns = {}, .ids = {Id(first), Id(first + 1)}};
  for (const plan::LogicalNodePtr& input : node.inputs) {
    std::vector<plan::BoundColumn>& columns = node.columns.emplace_back();
    for (const plan::ColumnId id : plan::OutputIds(*input)) {
      columns.push_back(Bigint(id));
    }
  }
  return Node(std::move(node));
}

// `node` sorted by its first column: a node with no key, which a shared sub-plan never holds.
plan::LogicalNodePtr Sorted(const plan::LogicalNodePtr& node) {
  return Node(plan::SortNode{
      .input = node, .keys = {plan::SortKey{.column = Bigint(plan::OutputIds(*node).front())}}});
}

// COUNT(*) of `left` joined to `right` on their first columns.
plan::LogicalPlan Joined(const plan::LogicalNodePtr& left, const plan::LogicalNodePtr& right) {
  const auto join =
      Node(plan::JoinNode{.kind = plan::JoinKind::kInner,
                          .left = left,
                          .right = right,
                          .keys = {plan::JoinKey{.left = Bigint(plan::OutputIds(*left).front()),
                                                 .right = Bigint(plan::OutputIds(*right).front())}},
                          .build = plan::BuildSide::kRight});
  const auto count = Node(plan::AggregateNode{
      .input = join,
      .aggregates = {plan::AggregateCall{.kind = plan::AggKind::kCountStar, .id = Id(900)}}});
  return plan::ResolvePositions(
      plan::LogicalPlan{.root = count,
                        .output = {plan::OutputColumn{
                            .name = "n", .type = plan::LogicalType::kBigInt, .id = Id(900)}}});
}

TEST_F(SharedBuildsTest, CommonHavingFollowsPhysicalProjectionSlot) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto keys = testing::Int64s({1, 1, 2, 3});
  auto table = std::make_shared<MemoryTable>(
      schema, arrow::RecordBatchVector{arrow::RecordBatch::Make(schema, 4, {keys, keys})}, true);
  const auto group = [&](std::uint32_t first) {
    return std::get<plan::ProjectNode>(*Grouped(table, first)).input;
  };
  const auto where = [](plan::LogicalNodePtr input, plan::BoundColumn column) {
    return Node(plan::FilterNode{
        .input = std::move(input),
        .predicates = {{.column = column,
                        .op = plan::CompareOp::kGt,
                        .constant = {.type = plan::LogicalType::kBigInt, .value = Int128{1}}}}});
  };
  const auto select = [](plan::LogicalNodePtr input, plan::ColumnId id, plan::ColumnId alias) {
    return Node(
        plan::ProjectNode{.input = std::move(input), .columns = {Bigint(id)}, .ids = {alias}});
  };
  auto count = Bigint(Id(13));
  count.index = 1;
  const auto projected = Node(plan::ProjectNode{
      .input = group(10), .columns = {Bigint(Id(12)), count}, .ids = {Id(14), Id(14)}});
  auto reader = Bigint(Id(14));
  reader.index = 1;
  const auto left = select(where(projected, reader), Id(14), Id(15));
  const auto right = select(where(group(20), Bigint(Id(22))), Id(22), Id(25));
  const auto root = UnionOf(left, right, 30);
  const plan::LogicalPlan query{.root = root, .output = {{.name = "k", .id = Id(30)}}};
  const auto control = ExecutePlan(query, table);
  ASSERT_TRUE(control.ok()) << control.status();
  ASSERT_EQ(control->rows->num_rows(), 3);
  table->set_claimed_rows(20'000'000);
  const auto shared = ExecutePlan(query, table);
  ASSERT_TRUE(shared.ok()) << shared.status();
  EXPECT_EQ(shared->rows->num_rows(), 3);
  EXPECT_TRUE(shared->rows->Equals(*control->rows));
}

TEST_F(SharedBuildsTest, ASharedAggregateProbeKeepsASemiOrAntiJoinsLeftBuild) {
  for (const plan::JoinKind kind : {plan::JoinKind::kSemi, plan::JoinKind::kAnti}) {
    SCOPED_TRACE(static_cast<int>(kind));
    const auto table = KeyedTable();
    table->set_claimed_rows(20'000'000);  // sharing is worth it, while the fixture holds 60 rows
    const auto schema =
        arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
    const auto outer = std::make_shared<MemoryTable>(
        schema, arrow::RecordBatchVector{arrow::RecordBatch::Make(
                    schema, 5,
                    arrow::ArrayVector{testing::Int64s({0, 0, 6, 7, std::nullopt}),
                                       testing::Int64s({10, 11, 60, 70, 99})})});
    const auto scan = Node(plan::ScanNode{
        .table = outer, .table_name = "outer", .fields = {0, 1}, .ids = {Id(100), Id(101)}});
    const auto join = [kind](const plan::LogicalNodePtr& input, const plan::LogicalNodePtr& probe) {
      return Node(
          plan::JoinNode{.kind = kind,
                         .left = input,
                         .right = probe,
                         .keys = {plan::JoinKey{.left = Bigint(Id(100)),
                                                .right = Bigint(plan::OutputIds(*probe).front())}},
                         .build = plan::BuildSide::kLeft});
    };
    const auto root = join(join(scan, Grouped(table, 1)), Grouped(table, 11));
    const auto logical_plan = plan::ResolvePositions(plan::LogicalPlan{
        .root = root,
        .output = {{.name = "k", .type = plan::LogicalType::kBigInt, .id = Id(100)},
                   {.name = "v", .type = plan::LogicalType::kBigInt, .id = Id(101)}}});
    ProfileNode profile;
    auto op = BuildPhysicalPlan(logical_plan, &profile);
    ASSERT_TRUE(op.ok()) << op.status().ToString();
    int left_builds = 0;
    const auto inspect = [&left_builds](const ProfileNode& node, auto&& self) -> void {
      if (node.name() == "RightJoin") {
        EXPECT_TRUE(node.detail().contains("build=left"));
        ++left_builds;
      }
      for (const ProfileNode* child : node.children()) {
        self(*child, self);
      }
    };
    inspect(profile, inspect);
    EXPECT_EQ(left_builds, 2) << "normalize after aggregation probes become shared scans";

    MemoryBudget budget(int64_t{1024} * 1024 * 1024);
    ExecContext ctx{.pool = arrow::default_memory_pool(), .budget = &budget};
    const auto rows = Drain(**op, ctx);
    ASSERT_TRUE(rows.ok()) << rows.status().ToString();
    std::optional<int64_t> shared_rows;
    for (const ProfileMetric& metric : profile.metrics()) {
      if (metric.name == "shared_rows") {
        shared_rows = metric.value;
      }
    }
    EXPECT_EQ(shared_rows, 7);
    EXPECT_EQ(table->scanned_parts().size(), 3U) << "the repeated aggregation is computed once";

    const auto keys = testing::Int64Column(**rows, 0);
    const auto values = testing::Int64Column(**rows, 1);
    using Row = std::pair<std::optional<int64_t>, std::optional<int64_t>>;
    std::vector<Row> actual;
    actual.reserve(keys.size());
    for (std::size_t i = 0; i < keys.size(); ++i) {
      actual.emplace_back(keys[i], values[i]);
    }
    std::vector<Row> expected = kind == plan::JoinKind::kSemi
                                    ? std::vector<Row>{{0, 10}, {0, 11}, {6, 60}}
                                    : std::vector<Row>{{7, 70}, {std::nullopt, 99}};
    std::ranges::sort(actual);
    std::ranges::sort(expected);
    EXPECT_EQ(actual, expected);
  }
}

TEST_F(SharedBuildsTest, SharesEligibleProducersInsideUnionBranches) {
  const auto table = KeyedTable();
  table->set_claimed_rows(20'000'000);  // past the gate, while holding 60 rows
  auto control = ExecutePlan(Joined(Grouped(table, 1), Grouped(table, 11)), table);
  ASSERT_TRUE(control.ok()) << control.status().ToString();
  EXPECT_EQ(control->shared_rows, 7) << "outside a union the sub-plan is shared";
  ASSERT_NE(control->rows, nullptr);
  EXPECT_EQ(testing::SingleInt64(*control->rows), 7);

  struct Case {
    std::string name;
    plan::LogicalPlan plan;
  };
  const std::vector<Case> cases = {
      {.name = "repeated whole",
       .plan = Joined(UnionOf(Grouped(table, 100), Grouped(table, 110, true), 120),
                      UnionOf(Grouped(table, 200), Grouped(table, 210, true), 220))},
      {.name = "the branches in another order",
       .plan = Joined(UnionOf(Grouped(table, 100), Grouped(table, 110, true), 120),
                      UnionOf(Grouped(table, 210, true), Grouped(table, 200), 220))},
      {.name = "a branch under a node without a key",
       .plan = Joined(UnionOf(Sorted(Grouped(table, 100)), Grouped(table, 110, true), 120),
                      UnionOf(Sorted(Grouped(table, 200)), Grouped(table, 210, true), 220))},
  };
  for (const Case& c : cases) {
    SCOPED_TRACE(c.name);
    auto run = ExecutePlan(c.plan, table);
    ASSERT_TRUE(run.ok()) << run.status().ToString();
    EXPECT_EQ(run->shared_rows, 14);
    ASSERT_NE(run->rows, nullptr);
    EXPECT_EQ(testing::SingleInt64(*run->rows), 28) << "each key twice on either side";
  }
}

// The union of `a` alone, its two columns #first and #first + 1: a union whose other branches the
// conditions on it ruled out (ADR 0036's X7a).
plan::LogicalNodePtr UnionOfOne(const plan::LogicalNodePtr& a, std::uint32_t first) {
  plan::UnionAllNode node{.inputs = {a}, .columns = {{}}, .ids = {Id(first), Id(first + 1)}};
  for (const plan::ColumnId id : plan::OutputIds(*a)) {
    node.columns[0].push_back(Bigint(id));
  }
  return Node(std::move(node));
}

TEST_F(SharedBuildsTest, SharesAUnionOfOneInputOrItsRepeatedBranch) {
  const auto table = KeyedTable();
  table->set_claimed_rows(20'000'000);
  for (const plan::LogicalPlan& plan :
       {Joined(UnionOfOne(Grouped(table, 100), 120), UnionOfOne(Grouped(table, 200), 220)),
        Joined(UnionOfOne(Grouped(table, 100), 120), Grouped(table, 200))}) {
    auto run = ExecutePlan(plan, table);
    ASSERT_TRUE(run.ok()) << run.status().ToString();
    EXPECT_EQ(run->shared_rows, 7);
    ASSERT_NE(run->rows, nullptr);
    EXPECT_EQ(testing::SingleInt64(*run->rows), 7) << "each key once on either side";
  }
}

TEST_F(SharedBuildsTest, ThePrunedReferencesOfAUnionCteShareTheirSurvivingBranch) {
  const auto table = KeyedTable();
  table->set_claimed_rows(20'000'000);
  auto run = Execute(
      "WITH v AS (SELECT k, 'a' AS tag FROM t GROUP BY k UNION ALL SELECT k, 'b' AS tag FROM t "
      "GROUP BY k) SELECT COUNT(*) FROM v AS p, v AS q WHERE p.k = q.k AND p.tag = 'a' AND "
      "q.tag = 'a'",
      table);
  ASSERT_TRUE(run.ok()) << run.status().ToString();
  EXPECT_EQ(run->shared_rows, 7);
  EXPECT_EQ(run->parts_scanned, 3);
  ASSERT_NE(run->rows, nullptr);
  EXPECT_EQ(testing::SingleInt64(*run->rows), 7);
}

TEST_F(SharedBuildsTest, SharesAnIntersectJoinAndScalarAggregateAcrossUnionBranches) {
  constexpr std::string_view kQuery =
      "WITH m AS (SELECT k FROM t INTERSECT SELECT v FROM t), "
      "g AS (SELECT d.k FROM d JOIN m ON d.k = m.k), "
      "s AS (SELECT MAX(v) AS cutoff FROM t) "
      "SELECT g.k FROM g, s WHERE g.k < s.cutoff "
      "UNION ALL SELECT g.k FROM g, s WHERE g.k >= s.cutoff";
  const auto parsed = sql::Parse(kQuery);
  ASSERT_TRUE(parsed.has_value());

  const auto run = [&](const std::shared_ptr<MemoryTable>& fact) -> arrow::Result<ExecutionResult> {
    plan::Catalog catalog;
    ARROW_RETURN_NOT_OK(catalog.Register("t", fact));
    ARROW_RETURN_NOT_OK(catalog.Register("d", KeyedTable()));
    ARROW_ASSIGN_OR_RAISE(const auto optimized, plan::BindAndOptimize(*parsed, catalog));
    return ExecutePlan(optimized, fact);
  };
  const auto fact = KeyedTable();
  fact->set_claimed_rows(100'000'000);
  const auto shared = run(fact);
  const auto control = run(KeyedTable());
  ASSERT_TRUE(shared.ok()) << shared.status();
  ASSERT_TRUE(control.ok()) << control.status();
  EXPECT_EQ(shared->shared_rows, 61);  // 60 projected dimension rows and one scalar
  EXPECT_EQ(shared->parts_scanned, 9);
  EXPECT_EQ(control->parts_scanned, 18);
  auto shared_keys = testing::Int64Column(*shared->rows, 0);
  auto control_keys = testing::Int64Column(*control->rows, 0);
  std::ranges::sort(shared_keys);
  std::ranges::sort(control_keys);
  EXPECT_EQ(shared_keys, control_keys);
}

constexpr std::string_view kJoinedReaders =
    "WITH j AS (SELECT d.label, t.k AS v FROM t JOIN d ON t.v = d.k WHERE d.active = 1) "
    "SELECT label, score FROM (SELECT label, AVG(v) AS score FROM j GROUP BY label "
    "UNION ALL SELECT NULL, AVG(v) FROM j) AS readers";

std::string JoinedReaderSql(std::string_view join, std::string_view key,
                            std::string_view aggregate) {
  return std::format(
      "WITH j AS (SELECT d.label, d.weight, t.k AS v FROM {}) "
      "SELECT {}, score FROM (SELECT {}, {} AS score FROM j GROUP BY {} "
      "UNION ALL SELECT NULL, {} FROM j) AS readers ORDER BY {} LIMIT 10",
      join, key, key, aggregate, key, aggregate, key);
}

struct JoinDimension {
  int64_t key = 0;
  std::optional<std::string> label = "west";
};

arrow::Result<plan::LogicalPlan> JoinedReaders(std::string_view sql,
                                               const std::shared_ptr<MemoryTable>& fact,
                                               const JoinDimension& values = {}) {
  const auto decimal = plan::ToArrow(plan::LogicalType::Decimal(12, 2));
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("active", arrow::int64()),
                     arrow::field("label", arrow::binary()),
                     arrow::field("weight", arrow::float64()), arrow::field("amount", decimal)});
  const auto dimension = std::make_shared<MemoryTable>(
      schema,
      arrow::RecordBatchVector{arrow::RecordBatch::Make(
          schema, 2,
          {testing::Int64s({values.key, 100}), testing::Int64s({1, 0}),
           testing::Strings({values.label, "east"}),
           testing::ArrayOf<arrow::DoubleBuilder, double>(arrow::float64(), {1.5, 2.5}),
           testing::Decimals(12, 2, {"250", "550"})})},
      /*split=*/true);
  plan::Catalog catalog;
  ARROW_RETURN_NOT_OK(catalog.Register("t", fact));
  ARROW_RETURN_NOT_OK(catalog.Register("d", dimension));
  const auto parsed = sql::Parse(sql);
  if (!parsed.has_value()) {
    return arrow::Status::Invalid("parse failed");
  }
  return plan::BindAndOptimize(*parsed, catalog);
}

TEST_F(SharedBuildsTest, SharesASelectiveJoinAcrossOrderedAggregateBranches) {
  const auto fact = KeyedTable();
  fact->set_claimed_rows(20'000'000);
  const auto sql = std::format("{} ORDER BY label LIMIT 10", kJoinedReaders);
  const auto optimized = JoinedReaders(sql, fact);
  ASSERT_TRUE(optimized.ok()) << optimized.status();
  const auto control_plan = JoinedReaders(sql, KeyedTable());
  ASSERT_TRUE(control_plan.ok()) << control_plan.status();

  ProfileNode profile;
  MemoryBudget budget(std::nullopt);
  const auto shared = RunPeriods(*optimized, profile, budget);
  ASSERT_TRUE(shared.ok()) << shared.status();
  EXPECT_EQ(profile.name(), "SharedJoinedInput");
  EXPECT_EQ(fact->scanned_parts(), (std::vector<int64_t>{0, 1, 2}));
  EXPECT_EQ(MetricSum(profile, "shared_rows"), 3);
  EXPECT_EQ(MetricSum(profile, "shared_fallbacks"), 0);

  auto unshared = *optimized;
  unshared.shared_subplans = {.disabled = true, .read = std::make_shared<std::atomic<bool>>(false)};
  ProfileNode disabled;
  const auto independent = RunPeriods(unshared, disabled, budget);
  ASSERT_TRUE(independent.ok()) << independent.status();
  EXPECT_TRUE(unshared.shared_subplans.read->load());
  EXPECT_TRUE((*independent)->Equals(**shared));
  EXPECT_NE(disabled.name(), "SharedJoinedInput");
  EXPECT_EQ(MetricSum(disabled, "shared_rows"), 0);
  EXPECT_EQ(fact->scanned_parts().size(), 9U);

  ProfileNode ordinary;
  const auto control = RunPeriods(*control_plan, ordinary, budget);
  ASSERT_TRUE(control.ok()) << control.status();
  EXPECT_TRUE((*control)->Equals(**shared));
  EXPECT_EQ(MetricSum(ordinary, "shared_rows"), 0);
}

std::string NestedSharedJoinQuery(std::string_view totals = "COUNT(*)",
                                  std::string_view sizes = "COUNT(*)",
                                  std::string_view membership = "k IN (SELECT k FROM enabled)",
                                  std::string_view tail = "ORDER BY e.label, e.hits LIMIT 8",
                                  std::string_view join_keys = "totals.k = d.k") {
  return std::format(
      "WITH totals AS (SELECT k, {} AS hits FROM t GROUP BY k), "
      "enabled AS (SELECT totals.k, totals.hits, d.label FROM totals "
      "JOIN d ON {} WHERE d.active = 1), "
      "sizes AS (SELECT k, {} AS n FROM totals WHERE {} GROUP BY k) "
      "SELECT e.label, e.hits FROM enabled e JOIN sizes s ON e.k = s.k "
      "WHERE e.hits >= s.n {}",
      totals, join_keys, sizes, membership, tail);
}

TEST_F(SharedBuildsTest, ExplainsTopNBuildReuseAndMembershipRefusal) {
  auto fact = KeyedTable();
  fact->set_claimed_rows(12'000'000);
  const auto observe = [&](std::string_view membership, std::string_view expected) {
    const auto optimized =
        JoinedReaders(NestedSharedJoinQuery("COUNT(*)", "COUNT(*)", membership), fact);
    ASSERT_TRUE(optimized.ok()) << optimized.status();
    struct Decisions final : plan::PlannerTraceSink {
      std::vector<plan::TraceEvent> records;
      void OnEvent(const plan::TraceEvent& event) override {
        if (event.phase == "sharing" && event.rule == "topn_build") {
          records.push_back(event);
        }
      }
    };
    Decisions sink;
    plan::PlannerTrace trace(sink, {.rule = "topn_build"});
    trace.Start();
    ProfileNode profile(true);
    const auto op = BuildPhysicalPlan(*optimized, &profile, &trace);
    trace.Finish(op.ok());
    ASSERT_TRUE(op.ok()) << op.status();
    ASSERT_FALSE(sink.records.empty());
    const auto& decision = sink.records.back();
    EXPECT_EQ(decision.reason, expected);
    EXPECT_EQ(decision.outcome, expected == "reuse_build" ? plan::TraceOutcome::kApplied
                                                          : plan::TraceOutcome::kRejected);
    if (expected == "reuse_build") {
      const auto dependency =
          std::ranges::find(decision.evidence, "dependency", &plan::TraceNumber::key);
      ASSERT_NE(dependency, decision.evidence.end());
      EXPECT_GT(dependency->value, 0);
    }
  };
  observe("k IN (SELECT k FROM enabled)", "reuse_build");
  observe("k IN (SELECT totals.k FROM totals JOIN d ON totals.k = d.k WHERE d.active = 0)",
          "different_membership");
}

TEST_F(SharedBuildsTest, SharesAJoinBuildThatReadsAnAlreadySharedAggregate) {
  const auto query = NestedSharedJoinQuery();
  auto fact = KeyedTable();
  fact->set_claimed_rows(12'000'000);
  const auto optimized = JoinedReaders(query, fact);
  ASSERT_TRUE(optimized.ok()) << optimized.status();
  const auto groups = plan::MaterializableSubPlans(*optimized);
  ASSERT_EQ(groups.size(), 2U) << plan::Explain(*optimized);
  EXPECT_EQ(groups[0].members.size(), 3U);
  EXPECT_EQ(groups[0].parallel_decimal_columns, std::vector<int>{});
  EXPECT_TRUE(groups[1].joined_input);
  EXPECT_EQ(groups[1].members.size(), 2U);

  const auto partial_order =
      JoinedReaders(NestedSharedJoinQuery("COUNT(*)", "COUNT(*)", "k IN (SELECT k FROM enabled)",
                                          "ORDER BY e.label LIMIT 8"),
                    fact);
  ASSERT_TRUE(partial_order.ok()) << partial_order.status();
  EXPECT_EQ(plan::MaterializableSubPlans(*partial_order).size(), 1U);

  const auto independent = JoinedReaders(query, KeyedTable());
  ASSERT_TRUE(independent.ok()) << independent.status();
  ProfileNode shared;
  ProfileNode control;
  MemoryBudget budget(std::nullopt);
  const auto expected = RunPeriods(*independent, control, budget);
  ASSERT_TRUE(expected.ok()) << expected.status();
  const auto actual = RunPeriods(*optimized, shared, budget);
  ASSERT_TRUE(actual.ok()) << actual.status();
  EXPECT_TRUE((*expected)->Equals(**actual));
  EXPECT_EQ(shared.name(), "SharedJoinedInput");
  EXPECT_EQ(MetricSum(shared, "shared_rows"), 8);
  EXPECT_EQ(MetricSum(shared, "shared_fallbacks"), 0);
  EXPECT_EQ(fact->scanned_parts(), (std::vector<int64_t>{0, 1, 2}));
}

TEST_F(SharedBuildsTest, NestedShareKeepsTheMembershipReadersFilterColumn) {
  constexpr std::string_view kQuery =
      "WITH totals AS (SELECT k, COUNT(*) AS hits FROM t GROUP BY k), "
      "enabled AS (SELECT totals.k, totals.hits, d.label FROM totals "
      "JOIN d ON totals.k = d.k WHERE d.active >= 1), "
      "sizes AS (SELECT k, COUNT(*) AS n FROM totals WHERE k IN ("
      "SELECT d.active FROM totals JOIN d ON totals.k = d.k WHERE d.active >= 1) GROUP BY k) "
      "SELECT e.label, e.hits FROM enabled e JOIN sizes s ON e.k = s.k "
      "WHERE e.hits >= s.n ORDER BY e.label, e.hits LIMIT 8";
  auto fact = KeyedTable();
  fact->set_claimed_rows(12'000'000);
  const auto plan = JoinedReaders(kQuery, fact, {.key = 1});
  const auto independent = JoinedReaders(kQuery, KeyedTable(), {.key = 1});
  ASSERT_TRUE(plan.ok()) << plan.status();
  ASSERT_TRUE(independent.ok()) << independent.status();
  MemoryBudget budget(std::nullopt);
  ProfileNode shared;
  ProfileNode ordinary;
  const auto expected = RunPeriods(*independent, ordinary, budget);
  const auto actual = RunPeriods(*plan, shared, budget);
  ASSERT_TRUE(expected.ok()) << expected.status();
  ASSERT_TRUE(actual.ok()) << actual.status();
  ASSERT_EQ((*expected)->num_rows(), 1);
  EXPECT_TRUE((*expected)->Equals(**actual));
  EXPECT_EQ(shared.name(), "SharedJoinedInput");
  EXPECT_EQ(MetricSum(shared, "shared_fallbacks"), 0);
}

// The cheaper scan of d admits key 0, which never survives a JOIN d. UNION ALL preserves
// the order of the four groups while making the probe large enough for a key restriction.
void CheckExtraMembershipKey(std::string_view query,
                             const std::vector<std::optional<int64_t>>& expected) {
  const auto table = [](const std::vector<std::optional<int64_t>>& keys,
                        const std::shared_ptr<arrow::Array>& values) {
    const auto schema =
        arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", values->type())});
    const auto batch =
        arrow::RecordBatch::Make(schema, values->length(), {testing::Int64s(keys), values});
    return std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, /*split=*/true);
  };
  std::vector<std::optional<int64_t>> keys{1, 2, 3};
  keys.resize(20, 4);
  std::vector<std::optional<int64_t>> values{1, 1, 40'000};
  values.resize(20, 1);
  plan::Catalog catalog;
  ASSERT_TRUE(catalog.Register("a", table(keys, testing::Int64s(values))).ok());
  ASSERT_TRUE(catalog.Register("d", table({0, 1, 2, 3}, testing::Int64s({1, 1, 1, 1}))).ok());
  std::vector<std::optional<int64_t>> probe_keys{0, 1, 2, 3};
  probe_keys.resize(50, 0);
  std::vector<std::optional<std::string>> rates(probe_keys.size(), "1");
  rates.front() = "10000";
  ASSERT_TRUE(catalog.Register("x", table(probe_keys, testing::Decimals(4, 2, rates))).ok());
  const auto parsed = sql::Parse(query);
  ASSERT_TRUE(parsed.has_value());
  const auto optimized = plan::BindAndOptimize(*parsed, catalog);
  ASSERT_TRUE(optimized.ok()) << optimized.status();
  ProfileNode profile;
  MemoryBudget budget(std::nullopt);
  const auto rows = RunPeriods(*optimized, profile, budget, /*batch_size=*/2);
  ASSERT_TRUE(rows.ok()) << rows.status();
  EXPECT_TRUE((*rows)->column(0)->Equals(arrow::ChunkedArray(testing::Int64s(expected))));
}

TEST_F(SharedBuildsTest, KeepsMembershipProbeBatchesForACheckedCastBeforeLimit) {
  // With key 0, the second probe window contains both 2 and 3. Evaluating it to
  // reach the second match would cast 40000 before LIMIT can stop execution.
  CheckExtraMembershipKey(
      "WITH p AS (SELECT a.k, a.v FROM a JOIN d ON a.k = d.k WHERE "
      "(SELECT MAX(m.k) FROM (SELECT k FROM x UNION ALL SELECT k FROM x) m WHERE m.k = d.k) >= 0) "
      "SELECT k FROM p WHERE CAST(v AS SMALLINT) > 0 LIMIT 2",
      {1, 2});
}

TEST_F(SharedBuildsTest, KeepsUnmatchedMembershipKeysOutOfDecimalWidening) {
  // The unscaled 10000 on key 0 exceeds the declared precision. Even a nominal
  // widening to DECIMAL(5,3) checks that the rescaled value fits.
  CheckExtraMembershipKey(
      "SELECT COUNT(*) FROM a JOIN d ON a.k = d.k WHERE "
      "(SELECT CAST(MAX(m.v) AS DECIMAL(5,3)) FROM "
      "(SELECT k, v FROM x UNION ALL SELECT k, v FROM x) m WHERE m.k = d.k) > 0",
      {3});
}

// Change only the outer join's build side, keeping the semi join and its inputs intact.
plan::LogicalPlan NestedWithGroupedBuild(plan::LogicalPlan plan) {
  const auto replace = [](const auto& self,
                          const plan::LogicalNodePtr& node) -> plan::LogicalNodePtr {
    if (const auto* join = std::get_if<plan::JoinNode>(node.get())) {
      auto changed = *join;
      changed.build = plan::BuildSide::kRight;
      return std::make_shared<const plan::LogicalNode>(std::move(changed));
    }
    return plan::WithInputs(*node, {self(self, plan::InputsOf(*node).at(0))});
  };
  plan.root = replace(replace, plan.root);
  return plan;
}

TEST_F(SharedBuildsTest, ReplacesOnlyOptionalMembershipAfterProvingParallelReaders) {
  constexpr std::string_view kQuery =
      "WITH totals AS (SELECT t.k, t.v, COUNT(*) AS hits FROM t "
      "JOIN t x ON t.v = x.v GROUP BY t.k, t.v) "
      "SELECT d.label, a.hits FROM totals a JOIN d ON a.k = d.k "
      "WHERE d.active = 1 AND a.v >= (SELECT MAX(b.v) FROM totals b WHERE b.k = {}) "
      "ORDER BY d.label, a.hits LIMIT 8";
  for (const auto& [key, by_label, mixed, answer_rows] :
       {std::tuple{0, false, false, 1}, std::tuple{9, false, false, 0},
        std::tuple{0, true, false, 1}, std::tuple{0, true, true, 4}}) {
    SCOPED_TRACE(key);
    SCOPED_TRACE(by_label);
    SCOPED_TRACE(mixed);
    const auto parsed = sql::Parse(std::format(kQuery, by_label ? "d.label" : "a.k"));
    ASSERT_TRUE(parsed.has_value());
    auto fact = KeyedTable();
    fact->set_claimed_rows(12'000'000);
    const auto schema =
        arrow::schema({arrow::field("k", arrow::int64()), arrow::field("active", arrow::int64()),
                       arrow::field("label", arrow::int64())});
    // In the mixed case the outer join needs keys {0, 1} and the aggregate needs {0, 6}.
    // Keeping either set alone loses answers while key 0 still prevents an empty-result retry.
    const auto active = testing::Int64s({1, mixed ? 1 : 2, 3, 4, 5, 6, 7, 8});
    const auto labels = testing::Int64s({0, mixed ? 6 : 1, 2, 3, 4, 5, 6, 7});
    const auto batch = arrow::RecordBatch::Make(
        schema, 8, {testing::Int64s({key, 1, 2, 3, 4, 5, 6, 7}), active, labels});
    auto dimension =
        std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, /*split=*/true);
    plan::Catalog catalog;
    ASSERT_TRUE(catalog.Register("t", fact).ok());
    ASSERT_TRUE(catalog.Register("d", dimension).ok());
    struct Decisions final : plan::PlannerTraceSink {
      bool cheaper = false;
      bool prefiltered = false;
      std::string action;
      void OnEvent(const plan::TraceEvent& event) override {
        if (event.phase == "unnest" && event.rule == "key_restriction") {
          action = event.reason;
        }
        cheaper |= event.phase == "physical" && event.rule == "key_restriction" &&
                   event.reason == "cheaper_domain";
        prefiltered |= event.phase == "sharing" && event.rule == "fact_filter" &&
                       event.reason == "semi_join" && event.outcome == plan::TraceOutcome::kApplied;
      }
    };
    Decisions sink;
    plan::PlannerTrace trace(sink);
    trace.Start();
    const auto optimized = plan::BindAndOptimize(*parsed, catalog, {.trace = &trace});
    ASSERT_TRUE(optimized.ok()) << optimized.status();
    ASSERT_EQ(sink.action, "clone_outer");
    const auto candidate = NestedWithGroupedBuild(*optimized);
    auto independent = candidate;
    independent.shared_subplans = {.disabled = true,
                                   .read = std::make_shared<std::atomic<bool>>(false)};
    MemoryBudget budget(std::nullopt);
    ProfileNode control;
    const auto expected = RunPeriods(independent, control, budget);
    ASSERT_TRUE(expected.ok()) << expected.status();
    ASSERT_EQ((*expected)->num_rows(), answer_rows);

    dimension->set_track_scan_contexts(true);
    ProfileNode profile(true);
    auto op = BuildPhysicalPlan(candidate, &profile, &trace);
    trace.Finish(op.ok());
    ASSERT_TRUE(op.ok()) << op.status();
    EXPECT_EQ(profile.name(), "ParallelSharedReaders") << plan::Explain(candidate);
    EXPECT_TRUE(sink.cheaper) << plan::Explain(candidate);
    EXPECT_TRUE(sink.prefiltered) << plan::Explain(candidate);
    ExecContext ctx{.pool = &budget, .batch_size = 1, .budget = &budget};
    const auto actual = Drain(**op, ctx);
    ASSERT_TRUE(actual.ok()) << actual.status();
    EXPECT_TRUE((*expected)->Equals(**actual));
    EXPECT_EQ(MetricSum(profile, "shared_fallbacks"), key == 0 ? 0 : 1);
    if (key == 0) {
      // KeyedTable contributes nine groups each for keys 0 and 1 and eight for key 6.
      EXPECT_EQ(MetricSum(profile, "shared_rows"), mixed ? 26 : 9);
      // The producer finishes its own lookup scans before the two consumers open.
      // Check the membership scan itself, even if a prefilter reads the same fields.
      const auto scans = dimension->scan_calls();
      ASSERT_EQ(scans.size(), 4U);  // Two live lookups, each read once more by the producer.
      const auto consumers = std::span(scans).last<2>();
      const std::array fields{1, by_label ? 2 : 0};
      EXPECT_TRUE(std::ranges::any_of(consumers, [&](const auto& scan) {
        return std::ranges::is_permutation(scan.fields, fields);
      }));
      EXPECT_TRUE(std::ranges::any_of(consumers, [](const auto& scan) {
        return std::ranges::is_permutation(scan.fields, std::array{0, 1, 2});
      }));
    } else {
      ASSERT_NE(profile.choices(), nullptr);
      EXPECT_EQ(profile.choices()->retry_reason, "empty_key_restriction");
      ASSERT_NE(profile.choices()->retry_plan, nullptr);
      EXPECT_EQ(MetricSum(*profile.choices()->retry_plan, "shared_rows"), 60);
    }
  }
}

TEST_F(SharedBuildsTest, NestedShareRetriesWhenTheParallelDecimalBoundFails) {
  const auto schema = arrow::schema(
      {arrow::field("k", arrow::int64()), arrow::field("v", arrow::decimal64(18, 0))});
  const auto make_fact = [&] {
    constexpr int64_t kRows = 140;
    std::vector<std::optional<int64_t>> keys;
    keys.reserve(kRows);
    for (int64_t row = 0; row < kRows; ++row) {
      keys.emplace_back(row % 7);
    }
    const std::vector<std::optional<std::string>> values(keys.size(), "900000000000000000");
    const auto batch = arrow::RecordBatch::Make(
        schema, kRows, {testing::Int64s(keys), testing::Decimals(18, 0, values)});
    return std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, /*split=*/true);
  };
  const auto query = NestedSharedJoinQuery("SUM(v)", "AVG(hits)");
  const auto fact = make_fact();
  fact->set_claimed_rows(12'000'000);
  const auto plan = JoinedReaders(query, fact);
  const auto independent = JoinedReaders(query, make_fact());
  ASSERT_TRUE(plan.ok()) << plan.status();
  ASSERT_TRUE(independent.ok()) << independent.status();
  const auto groups = plan::MaterializableSubPlans(*plan);
  ASSERT_EQ(groups.size(), 2U) << plan::Explain(*plan);
  EXPECT_TRUE(groups.front().parallel_decimal_columns);
  MemoryBudget budget(std::nullopt);
  ProfileNode shared(true);
  ProfileNode ordinary;
  const auto expected = RunPeriods(*independent, ordinary, budget);
  const auto actual = RunPeriods(*plan, shared, budget);
  ASSERT_TRUE(expected.ok()) << expected.status();
  ASSERT_TRUE(actual.ok()) << actual.status();
  EXPECT_EQ((*expected)->num_rows(), 1);
  EXPECT_TRUE((*expected)->Equals(**actual));
  EXPECT_EQ(MetricSum(shared, "shared_fallbacks"), 1);

  const auto mirrored = NestedWithGroupedBuild(*plan);
  ProfileNode readers(true);
  const auto replayed = RunPeriods(mirrored, readers, budget);
  ASSERT_TRUE(replayed.ok()) << replayed.status();
  EXPECT_EQ(readers.name(), "ParallelSharedReaders");
  EXPECT_EQ(MetricSum(readers, "shared_fallbacks"), 1);
  EXPECT_TRUE((*expected)->Equals(**replayed));
  for (const auto* profile : {&shared, &readers}) {
    ASSERT_EQ(profile->children().size(), 2U);
    testing::ExpectRuntimeChoice(*profile->children().front(), "shared_retention", "decimal_bound",
                                 plan::TraceOutcome::kRejected);
    ASSERT_NE(profile->choices(), nullptr);
    EXPECT_EQ(profile->choices()->retry_reason, "decimal_bound");
  }
}

TEST_F(SharedBuildsTest, ParallelNestedReuseRequiresExactMerges) {
  auto fact = KeyedTable();
  fact->set_claimed_rows(12'000'000);
  for (const std::string_view aggregate :
       {"AVG(hits)", "AVG(hits) + SUM(hits)", "STDDEV_POP(hits)", "COUNT(DISTINCT hits)"}) {
    SCOPED_TRACE(aggregate);
    auto plan =
        JoinedReaders(NestedSharedJoinQuery("SUM(CAST(v AS DECIMAL(12, 0)))", aggregate), fact);
    ASSERT_TRUE(plan.ok()) << plan.status();
    const auto groups = plan::MaterializableSubPlans(*plan);
    ASSERT_EQ(groups.size(), 2U) << plan::Explain(*plan);
    ASSERT_TRUE(groups[1].joined_input);
    const bool exact = aggregate.starts_with("AVG");
    EXPECT_EQ(groups[0].parallel_decimal_columns.has_value(), exact);
    const auto mirrored = plan::MaterializableSubPlans(NestedWithGroupedBuild(*plan));
    ASSERT_EQ(mirrored.size(), 1U);
    EXPECT_EQ(mirrored.front().parallel_decimal_columns, groups[0].parallel_decimal_columns);
    if (const auto& columns = groups[0].parallel_decimal_columns; columns) {
      EXPECT_EQ(*columns, (std::vector<int>{1})) << "the total follows the grouping key";
    }
  }
  const auto huge = JoinedReaders(NestedSharedJoinQuery("SUM(v)", "AVG(hits)"), fact);
  ASSERT_TRUE(huge.ok()) << huge.status();
  const auto groups = plan::MaterializableSubPlans(*huge);
  ASSERT_EQ(groups.size(), 2U) << plan::Explain(*huge);
  EXPECT_FALSE(groups[0].parallel_decimal_columns);

  auto floating_key = NestedSharedJoinQuery("AVG(v)");
  constexpr std::string_view kGroup = "GROUP BY k) SELECT e.label";
  floating_key.replace(floating_key.find(kGroup), kGroup.size(),
                       "GROUP BY k, hits) SELECT e.label");
  const auto floating = JoinedReaders(floating_key, fact);
  ASSERT_TRUE(floating.ok()) << floating.status();
  const auto floating_groups = plan::MaterializableSubPlans(*floating);
  ASSERT_EQ(floating_groups.size(), 2U) << plan::Explain(*floating);
  EXPECT_FALSE(floating_groups.front().parallel_decimal_columns);
}

TEST_F(SharedBuildsTest, NestedReuseRequiresATopNAndMatchingMembershipInput) {
  auto fact = KeyedTable();
  fact->set_claimed_rows(12'000'000);
  for (const std::string_view tail :
       {"", "LIMIT 8", "ORDER BY e.label, e.hits", "ORDER BY e.label, e.hits LIMIT 0",
        "ORDER BY e.label, e.hits OFFSET 1"}) {
    SCOPED_TRACE(tail);
    const auto plan = JoinedReaders(
        NestedSharedJoinQuery("COUNT(*)", "COUNT(*)", "k IN (SELECT k FROM enabled)", tail), fact);
    ASSERT_TRUE(plan.ok()) << plan.status();
    EXPECT_TRUE(std::ranges::none_of(plan::MaterializableSubPlans(*plan),
                                     &plan::SharedSubPlan::joined_input));
  }
  for (const std::string_view membership :
       {"k NOT IN (SELECT k FROM enabled)", "k IN (SELECT k FROM totals)",
        "EXISTS (SELECT 1 FROM enabled e WHERE e.k = totals.k AND e.hits > totals.hits)",
        "k IN (SELECT totals.k FROM totals JOIN d ON totals.k = d.k WHERE d.active = 0)"}) {
    SCOPED_TRACE(membership);
    const auto plan =
        JoinedReaders(NestedSharedJoinQuery("COUNT(*)", "COUNT(*)", membership), fact);
    ASSERT_TRUE(plan.ok()) << plan.status();
    const auto groups = plan::MaterializableSubPlans(*plan);
    EXPECT_TRUE(std::ranges::none_of(groups, &plan::SharedSubPlan::joined_input))
        << plan::Explain(*plan);
  }

  auto different_probe = NestedSharedJoinQuery();
  constexpr std::string_view kProbe = "FROM totals WHERE";
  different_probe.replace(different_probe.find(kProbe), kProbe.size(),
                          "FROM (SELECT k, COUNT(v) AS hits FROM t GROUP BY k) other WHERE");
  const auto different = JoinedReaders(different_probe, fact);
  ASSERT_TRUE(different.ok()) << different.status();
  const auto groups = plan::MaterializableSubPlans(*different);
  ASSERT_EQ(groups.size(), 1U) << plan::Explain(*different);
  EXPECT_EQ(groups.front().members.size(), 2U);
  EXPECT_FALSE(groups.front().joined_input);

  const auto large_limit =
      NestedSharedJoinQuery("COUNT(*)", "COUNT(*)", "k IN (SELECT k FROM enabled)",
                            "ORDER BY e.label, e.hits LIMIT 1000000000");
  const auto bounded = JoinedReaders(large_limit, fact);
  ASSERT_TRUE(bounded.ok()) << bounded.status();
  EXPECT_TRUE(std::ranges::any_of(plan::MaterializableSubPlans(*bounded),
                                  &plan::SharedSubPlan::joined_input));
  fact->set_stats(false);
  const auto unbounded = JoinedReaders(large_limit, fact);
  ASSERT_TRUE(unbounded.ok()) << unbounded.status();
  EXPECT_TRUE(std::ranges::none_of(plan::MaterializableSubPlans(*unbounded),
                                   &plan::SharedSubPlan::joined_input));

  const auto residual =
      JoinedReaders(NestedSharedJoinQuery("COUNT(*)", "COUNT(*)", "k IN (SELECT k FROM enabled)",
                                          "ORDER BY e.label, e.hits LIMIT 8",
                                          "totals.k = d.k AND totals.hits >= d.active"),
                    fact);
  ASSERT_TRUE(residual.ok()) << residual.status();
  EXPECT_TRUE(std::ranges::none_of(plan::MaterializableSubPlans(*residual),
                                   &plan::SharedSubPlan::joined_input));
}

TEST_F(SharedBuildsTest, NestedReuseLooksThroughTheFilterAboveTheOrderedInnerJoin) {
  auto fact = KeyedTable();
  fact->set_claimed_rows(12'000'000);
  const auto seed = JoinedReaders(NestedSharedJoinQuery(), fact);
  ASSERT_TRUE(seed.ok()) << seed.status();
  const auto& output = std::get<plan::ProjectNode>(*seed->root);
  const auto& limit = std::get<plan::LimitNode>(*output.input);
  const auto& sort = std::get<plan::SortNode>(*limit.input);
  const auto& join = std::get<plan::JoinNode>(*sort.input);
  const auto replace = [&](plan::LogicalNodePtr order_input) {
    return plan::LogicalPlan{
        .root = plan::WithInputs(
            *seed->root,
            {plan::WithInputs(*output.input,
                              {plan::WithInputs(*limit.input, {std::move(order_input)})})}),
        .output = seed->output};
  };
  const auto filtered = replace(std::make_shared<const plan::LogicalNode>(
      plan::FilterNode{.input = sort.input, .predicates = {}}));
  EXPECT_EQ(plan::FullyOrderedJoin(filtered), nullptr);
  EXPECT_NE(plan::FullyOrderedJoin(filtered, /*allow_filters=*/true), nullptr);
  EXPECT_TRUE(std::ranges::any_of(plan::MaterializableSubPlans(filtered),
                                  &plan::SharedSubPlan::joined_input));

  auto left = join;
  left.kind = plan::JoinKind::kLeft;
  const auto outer = replace(std::make_shared<const plan::LogicalNode>(std::move(left)));
  EXPECT_TRUE(std::ranges::none_of(plan::MaterializableSubPlans(outer),
                                   &plan::SharedSubPlan::joined_input));

  // With the grouped branch on the build side, the two selective joins stay separate.
  // Their input and the semi join's probe can still read the same aggregate in parts.
  const auto right = NestedWithGroupedBuild(*seed);
  const auto groups = plan::MaterializableSubPlans(right);
  ASSERT_EQ(groups.size(), 1U) << plan::Explain(right);
  EXPECT_FALSE(groups.front().joined_input);
  EXPECT_EQ(groups.front().members.size(), 3U);
  EXPECT_EQ(groups.front().parallel_decimal_columns, std::vector<int>{});
  EXPECT_EQ(groups.front().parallel_restriction, nullptr);  // Explicit IN must remain exact.

  auto independent = right;
  independent.shared_subplans = {.disabled = true,
                                 .read = std::make_shared<std::atomic<bool>>(false)};
  MemoryBudget budget(std::nullopt);
  ProfileNode control;
  ProfileNode shared;
  const auto expected = RunPeriods(independent, control, budget);
  ASSERT_TRUE(expected.ok()) << expected.status();
  ASSERT_EQ((*expected)->num_rows(), 1);
  EXPECT_EQ(MetricSum(control, "shared_rows"), 0);
  const auto actual = RunPeriods(right, shared, budget);
  ASSERT_TRUE(actual.ok()) << actual.status();
  EXPECT_TRUE((*expected)->Equals(**actual));
  EXPECT_EQ(shared.name(), "ParallelSharedReaders");
  EXPECT_EQ(MetricSum(shared, "shared_rows"), 7);
  EXPECT_EQ(MetricSum(shared, "shared_fallbacks"), 0);

  auto reversed = join;
  std::swap(reversed.left, reversed.right);
  for (auto& key : reversed.keys) {
    std::swap(key.left, key.right);
  }
  reversed.build = plan::BuildSide::kRight;
  const auto flipped = plan::ResolvePositions(
      replace(std::make_shared<const plan::LogicalNode>(std::move(reversed))));
  EXPECT_TRUE(std::ranges::any_of(plan::MaterializableSubPlans(flipped),
                                  &plan::SharedSubPlan::joined_input));

  auto cross = join;
  cross.keys.clear();
  const auto keyless = replace(std::make_shared<const plan::LogicalNode>(std::move(cross)));
  EXPECT_TRUE(std::ranges::none_of(plan::MaterializableSubPlans(keyless),
                                   &plan::SharedSubPlan::joined_input));

  const auto change_build = [](const auto& self, const plan::LogicalNodePtr& node,
                               bool verify) -> plan::LogicalNodePtr {
    if (const auto* project = std::get_if<plan::ProjectNode>(node.get())) {
      return plan::WithInputs(*node, {self(self, project->input, verify)});
    }
    auto nested = std::get<plan::JoinNode>(*node);
    if (verify) {
      nested.verify_dimension_business_field = 0;
    } else {
      nested.build =
          nested.build == plan::BuildSide::kLeft ? plan::BuildSide::kRight : plan::BuildSide::kLeft;
    }
    return std::make_shared<const plan::LogicalNode>(std::move(nested));
  };
  for (const bool verify : {false, true}) {
    SCOPED_TRACE(verify);
    auto changed = join;
    changed.left = change_build(change_build, join.left, verify);
    const auto plan = replace(std::make_shared<const plan::LogicalNode>(changed));
    EXPECT_TRUE(std::ranges::none_of(plan::MaterializableSubPlans(plan),
                                     &plan::SharedSubPlan::joined_input));
    changed.build = plan::BuildSide::kRight;
    const auto mirrored = replace(std::make_shared<const plan::LogicalNode>(std::move(changed)));
    const auto serial = plan::MaterializableSubPlans(mirrored);
    ASSERT_EQ(serial.size(), 1U) << plan::Explain(mirrored);
    EXPECT_FALSE(serial.front().joined_input);
    EXPECT_FALSE(serial.front().parallel_decimal_columns);
  }

  const auto& summary = std::get<plan::ProjectNode>(*join.right);
  const auto& grouped = std::get<plan::GroupAggregateNode>(*summary.input);
  const auto& membership = std::get<plan::JoinNode>(*grouped.input);
  const auto replace_membership = [&](plan::JoinNode replacement) {
    auto changed = join;
    changed.right = plan::WithInputs(
        *join.right,
        {plan::WithInputs(*summary.input,
                          {std::make_shared<const plan::LogicalNode>(std::move(replacement))})});
    return replace(std::make_shared<const plan::LogicalNode>(std::move(changed)));
  };
  auto left_membership = membership;
  left_membership.build = plan::BuildSide::kLeft;
  EXPECT_TRUE(std::ranges::none_of(
      plan::MaterializableSubPlans(replace_membership(std::move(left_membership))),
      &plan::SharedSubPlan::joined_input));
  auto verified_membership = membership;
  verified_membership.right = change_build(change_build, membership.right, true);
  EXPECT_TRUE(std::ranges::none_of(
      plan::MaterializableSubPlans(replace_membership(std::move(verified_membership))),
      &plan::SharedSubPlan::joined_input));
}

TEST_F(SharedBuildsTest, ParallelReaderRetryKeepsSharingWithAUniqueJoinBuild) {
  // The full key domain exceeds the sharing budget. A unique build limits each key to
  // the two days seen in the fact table, so the serial retry can still share totals.
  constexpr int64_t kKeys = 200;
  constexpr int64_t kBuckets = 60'000;
  const auto table = [](const std::shared_ptr<arrow::Schema>& schema, arrow::ArrayVector columns) {
    const auto rows = columns.front()->length();
    auto batch = arrow::RecordBatch::Make(schema, rows, std::move(columns));
    return std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, /*split=*/true);
  };
  std::vector<std::optional<int64_t>> keys;
  std::vector<std::optional<int64_t>> days;
  for (int64_t row = 0; row < 20 * kKeys; ++row) {
    keys.emplace_back(row % kKeys);
    days.emplace_back(row % 2);
  }
  const std::vector<std::optional<std::string>> values(keys.size(), "900000000000000000");
  const auto fact =
      table(arrow::schema({arrow::field("k", arrow::int64()), arrow::field("day", arrow::int64()),
                           arrow::field("v", arrow::decimal64(18, 0))}),
            {testing::Int64s(keys), testing::Int64s(days), testing::Decimals(18, 0, values)});
  fact->set_claimed_rows(200'000'000);
  std::vector<std::optional<int64_t>> buckets;
  buckets.reserve(kBuckets);
  for (int64_t row = 0; row < kBuckets; ++row) {
    buckets.emplace_back(row);
  }
  const auto ids = testing::Int64s(buckets);
  const auto lookup = table(
      arrow::schema({arrow::field("day", arrow::int64()), arrow::field("bucket", arrow::int64())}),
      {ids, ids});
  const auto labels = testing::Int64s({0, 1, 2, 3, 4, 5, 6, 7});
  const auto dimension = table(
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("active", arrow::int64()),
                     arrow::field("label", arrow::int64())}),
      {labels, testing::Int64s({1, 0, 2, 3, 4, 5, 6, 7}), labels});
  plan::Catalog catalog;
  ASSERT_TRUE(catalog.Register("t", fact).ok());
  ASSERT_TRUE(catalog.Register("b", lookup).ok());
  ASSERT_TRUE(catalog.Register("d", dimension).ok());
  const auto parsed = sql::Parse(
      "WITH totals AS (SELECT t.k, SUM(t.v + b.bucket) AS hits FROM t JOIN b ON t.day=b.day "
      "GROUP BY b.bucket,t.k), enabled AS (SELECT totals.k, totals.hits, d.label FROM totals "
      "JOIN d ON totals.k=d.k WHERE d.active=1), sizes AS (SELECT k, AVG(hits) AS n FROM totals "
      "WHERE k IN (SELECT k FROM enabled) GROUP BY k) SELECT e.label, e.hits FROM enabled e "
      "JOIN sizes s ON e.k=s.k WHERE e.hits >= s.n ORDER BY e.label,e.hits LIMIT 8");
  ASSERT_TRUE(parsed.has_value());
  const auto optimized = plan::BindAndOptimize(*parsed, catalog);
  ASSERT_TRUE(optimized.ok()) << optimized.status();
  const auto mirrored = NestedWithGroupedBuild(*optimized);
  const auto groups = plan::MaterializableSubPlans(mirrored);
  ASSERT_EQ(groups.size(), 1U) << plan::Explain(mirrored);
  EXPECT_TRUE(groups.front().require_unique_join_build);
  EXPECT_TRUE(groups.front().parallel_decimal_columns);

  MemoryBudget budget(std::nullopt);
  ProfileNode profile;
  const auto result = RunPeriods(mirrored, profile, budget, /*batch_size=*/4096);
  ASSERT_TRUE(result.ok()) << result.status();
  ASSERT_EQ((*result)->num_rows(), 1);
  EXPECT_EQ((*result)->column(0)->GetScalar(0).ValueOrDie()->ToString(), "0");
  EXPECT_EQ((*result)->column(1)->GetScalar(0).ValueOrDie()->ToString(), "18000000000000000000");
  EXPECT_EQ(MetricSum(profile, "shared_fallbacks"), 1);
  EXPECT_EQ(MetricSum(profile, "shared_rows"), kKeys);
  EXPECT_EQ(fact->scanned_parts().size(), 2U);  // One rejected attempt and one shared retry.
}

TEST_F(SharedBuildsTest, SizesSharedGroupsUsingTheRangeOfAUniqueJoinBuild) {
  constexpr std::string_view kSql =
      "WITH g AS (SELECT f.shop, d.bucket, SUM(f.shop + d.bucket) AS total "
      "FROM f {} d ON {} GROUP BY {}) "
      "SELECT a.shop,a.bucket,a.total,b.total FROM g a JOIN g b "
      "ON a.shop=b.shop AND a.bucket=b.bucket ORDER BY a.shop,a.bucket";
  constexpr int64_t kShops = 200;
  constexpr int64_t kDimensionRows = 60'000;
  const auto fact_schema =
      arrow::schema({arrow::field("shop", arrow::int64()), arrow::field("day", arrow::int64())});
  const auto dimension_schema =
      arrow::schema({arrow::field("day", arrow::int64()), arrow::field("bucket", arrow::int64())});
  std::vector<std::optional<int64_t>> shops;
  std::vector<std::optional<int64_t>> days;
  for (int64_t shop = 0; shop < kShops; ++shop) {
    shops.emplace_back(shop);
    days.emplace_back(shop % 2);
  }
  const auto fact_batch = arrow::RecordBatch::Make(fact_schema, kShops,
                                                   {testing::Int64s(shops), testing::Int64s(days)});
  for (bool duplicate_key : {false, true}) {
    SCOPED_TRACE(duplicate_key);
    std::vector<std::optional<int64_t>> keys;
    std::vector<std::optional<int64_t>> buckets;
    for (int64_t row = 0; row < kDimensionRows; ++row) {
      keys.emplace_back(duplicate_key && row == 2 ? 0 : row);
      buckets.emplace_back(row);
    }
    const auto dimension_batch = arrow::RecordBatch::Make(
        dimension_schema, kDimensionRows, {testing::Int64s(keys), testing::Int64s(buckets)});
    const auto dimension = std::make_shared<MemoryTable>(
        dimension_schema, arrow::RecordBatchVector{dimension_batch}, /*split=*/true);
    auto run = [&](std::string_view query, bool large,
                   bool expect_unique_guard) -> arrow::Result<ExecutionResult> {
      const auto parsed = sql::Parse(query);
      if (!parsed) {
        return arrow::Status::Invalid("parse failed");
      }
      const auto fact = std::make_shared<MemoryTable>(
          fact_schema, arrow::RecordBatchVector{fact_batch}, /*split=*/true);
      if (large) {
        fact->set_claimed_rows(20'000'000);
      }
      plan::Catalog catalog;
      ARROW_RETURN_NOT_OK(catalog.Register("f", fact));
      ARROW_RETURN_NOT_OK(catalog.Register("d", dimension));
      ARROW_ASSIGN_OR_RAISE(const auto optimized, plan::BindAndOptimize(*parsed, catalog));
      EXPECT_EQ(std::ranges::any_of(plan::MaterializableSubPlans(optimized),
                                    &plan::SharedSubPlan::require_unique_join_build),
                expect_unique_guard);
      return ExecutePlan(optimized, fact);
    };
    const auto query = std::format(kSql, "JOIN", "f.day=d.day", "d.bucket,f.shop");
    const auto actual = run(query, true, true);
    ASSERT_TRUE(actual.ok()) << actual.status();
    const auto independent = run(query, false, false);
    ASSERT_TRUE(independent.ok()) << independent.status();
    EXPECT_TRUE(actual->rows->Equals(*independent->rows));
    EXPECT_EQ(independent->parts_scanned, 2);
    EXPECT_EQ(actual->parts_scanned, duplicate_key ? 2 : 1);
    EXPECT_EQ(actual->shared_fallbacks, duplicate_key ? 1 : 0);
    if (!duplicate_key) {
      EXPECT_EQ(actual->shared_rows, kShops);
      for (const auto& rejected :
           {std::format(kSql, "LEFT JOIN", "f.day=d.day", "f.shop,d.bucket"),
            std::format(kSql, "JOIN", "f.day IS NOT DISTINCT FROM d.day", "f.shop,d.bucket"),
            std::format(kSql, "JOIN", "f.day=d.day AND f.shop<>d.bucket", "f.shop,d.bucket"),
            std::format(kSql, "JOIN", "f.day=d.day", "f.shop,d.bucket,f.day")}) {
        SCOPED_TRACE(rejected);
        const auto declined = run(rejected, true, false);
        ASSERT_TRUE(declined.ok()) << declined.status();
      }
    }
  }
}

TEST_F(SharedBuildsTest, PreaggregatesExactConditionalSumsBeforeTheLookup) {
  constexpr std::string_view kSql =
      "WITH g AS (SELECT f.site, d.cohort, "
      "SUM(CASE WHEN d.kind='a' THEN f.amount END) AS a, "
      "SUM(CASE WHEN d.kind='b' THEN f.amount ELSE NULL END) AS b "
      "FROM f JOIN d ON f.code=d.code GROUP BY f.site,d.cohort) "
      "SELECT x.site,x.cohort,x.a,x.b,y.a,y.b FROM g x JOIN g y "
      "ON x.site IS NOT DISTINCT FROM y.site AND x.cohort=y.cohort ORDER BY x.site,x.cohort";
  std::vector<std::optional<int64_t>> sites{0, 0, 0, 0, 0, 0, 199, std::nullopt, 0};
  std::vector<std::optional<int64_t>> fact_codes{0, 1, 0, 2, 3, 4, 0, 1, std::nullopt};
  constexpr int64_t kAmount = 900'000'000'000'000'000;
  std::vector<std::optional<int64_t>> amounts{kAmount, 2, kAmount, 7, 8, 9, std::nullopt, 10, -11};
  // Both a matched and an unmatched subtotal need more than int64, in both value types.
  for (int i = 0; i < 11; ++i) {
    sites.insert(sites.end(), {0, 0});
    fact_codes.insert(fact_codes.end(), {0, 4});
    amounts.insert(amounts.end(), {kAmount, kAmount});
  }
  for (int64_t site = 1; site < 199; ++site) {
    sites.emplace_back(site);
    fact_codes.emplace_back(site % 2);
    amounts.emplace_back(1);
  }
  constexpr int64_t kDimensionRows = 60'000;
  MemoryBudget budget(std::nullopt);
  struct Case {
    bool decimal = false;
    bool duplicate = false;
    bool doubles = false;
  };
  for (const auto [decimal, duplicate, doubles] :
       {Case{.decimal = true}, Case{}, Case{.duplicate = true}, Case{.doubles = true}}) {
    SCOPED_TRACE(decimal);
    SCOPED_TRACE(duplicate);
    SCOPED_TRACE(doubles);
    auto values = testing::Int64s(amounts);
    if (decimal) {
      std::vector<std::optional<std::string>> unscaled;
      unscaled.reserve(amounts.size());
      for (auto amount : amounts) {
        unscaled.push_back(amount.transform([](int64_t n) { return std::to_string(n); }));
      }
      values = testing::Decimals(18, 2, unscaled);
    }
    const auto fact_schema =
        arrow::schema({arrow::field("site", arrow::int64()), arrow::field("code", arrow::int64()),
                       arrow::field("amount", values->type())});
    const auto fact_batch = arrow::RecordBatch::Make(
        fact_schema, Narrow<int64_t>(sites.size()),
        {testing::Int64s(sites), testing::Int64s(fact_codes), std::move(values)});
    std::vector<std::optional<int64_t>> codes;
    std::vector<std::optional<int64_t>> cohorts;
    std::vector<std::optional<std::string>> kinds;
    for (int64_t row = 0; row < kDimensionRows; ++row) {
      codes.emplace_back(row);
      cohorts.emplace_back(row < 4 ? 0 : row);
      kinds.emplace_back(row < 2 ? "a" : "other");
    }
    // Leave code 4 unmatched. The duplicate case builds two rows for code 0.
    codes[4] = duplicate ? 0 : 5;
    codes[5] = kDimensionRows;
    kinds[2] = "b";
    kinds[3] = std::nullopt;
    auto cohort_values = testing::Int64s(cohorts);
    if (doubles) {
      std::vector<std::optional<double>> double_cohorts;
      double_cohorts.reserve(cohorts.size());
      for (int64_t row = 0; row < kDimensionRows; ++row) {
        double_cohorts.emplace_back(row < 4 ? 0.0 : static_cast<double>(row));
      }
      double_cohorts.front() = -0.0;
      cohort_values = testing::ArrayOf<arrow::DoubleBuilder>(arrow::float64(), double_cohorts);
    }
    const auto dimension_schema = arrow::schema({arrow::field("code", arrow::int64()),
                                                 arrow::field("cohort", cohort_values->type()),
                                                 arrow::field("kind", arrow::binary())});
    const auto dimension_batch = arrow::RecordBatch::Make(
        dimension_schema, kDimensionRows,
        {testing::Int64s(codes), std::move(cohort_values), testing::Strings(kinds)});
    const auto dimension = std::make_shared<MemoryTable>(
        dimension_schema, arrow::RecordBatchVector{dimension_batch}, /*split=*/true);
    if (doubles) {
      dimension->set_distinct_count(1, kDimensionRows - 3);
    }
    auto run = [&](bool large,
                   ProfileNode& profile) -> arrow::Result<std::shared_ptr<arrow::Table>> {
      const auto fact = std::make_shared<MemoryTable>(
          fact_schema, arrow::RecordBatchVector{fact_batch->Slice(0, 2), fact_batch->Slice(2)},
          /*split=*/true);
      // Retain the unmatched rows through the subtotal stage to exercise their widening.
      fact->set_scan_filter(false);
      if (large) {
        fact->set_claimed_rows(20'000'000);
      }
      plan::Catalog catalog;
      ARROW_RETURN_NOT_OK(catalog.Register("f", fact));
      ARROW_RETURN_NOT_OK(catalog.Register("d", dimension));
      const auto parsed = sql::Parse(kSql);
      if (!parsed) {
        return arrow::Status::Invalid("parse failed");
      }
      ARROW_ASSIGN_OR_RAISE(const auto optimized, plan::BindAndOptimize(*parsed, catalog));
      EXPECT_EQ(std::ranges::any_of(plan::MaterializableSubPlans(optimized),
                                    &plan::SharedSubPlan::require_unique_join_build),
                large);
      ARROW_ASSIGN_OR_RAISE(auto rows, RunPeriods(optimized, profile, budget, 1024));
      EXPECT_EQ(fact->scanned_parts().size(), large && !duplicate ? 2U : 4U);
      return rows;
    };
    ProfileNode shared(true);
    ProfileNode ordinary;
    const auto actual = run(true, shared);
    const auto control = run(false, ordinary);
    ASSERT_TRUE(actual.ok()) << actual.status();
    ASSERT_TRUE(control.ok()) << control.status();
    EXPECT_TRUE((*actual)->Equals(**control));
    EXPECT_EQ(MetricSum(shared, "shared_fallbacks"), duplicate ? 1 : 0);
    const auto* producer = FindSharedProducer(shared);
    ASSERT_NE(producer, nullptr);
    EXPECT_EQ(HasPhysicalChoice(shared, "conditional_sums", "factor_subtotals"), !doubles);
    EXPECT_EQ(HasPhysicalChoice(shared, "subtotal_domains", "within_limit"), !doubles);
    if (duplicate || doubles) {
      EXPECT_EQ(PreaggregatedLookupRows(*producer), 0);
    } else {
      EXPECT_EQ(PreaggregatedLookupRows(*producer), 206);
    }
    if (!duplicate) {
      EXPECT_EQ(MetricSum(shared, "shared_rows"), 201);
      EXPECT_EQ(MetricSum(*producer, "routed_sums"), doubles ? 2 : 0);
      EXPECT_EQ(MetricSum(ordinary, "routed_sums"), 4);
      const auto value = (*actual)->column(2)->GetScalar(0);
      ASSERT_TRUE(value.ok()) << value.status();
      ASSERT_EQ((*value)->type->id(), arrow::Type::DECIMAL128);
      const auto& sum = static_cast<const arrow::Decimal128Scalar&>(**value);
      EXPECT_EQ(sum.value.ToIntegerString(), "11700000000000000002");
    }
    if (doubles) {
      const auto& result = static_cast<const arrow::DoubleArray&>(*(*actual)->column(1)->chunk(0));
      EXPECT_TRUE(std::signbit(result.Value(0)));
    }
  }
}

TEST_F(SharedBuildsTest, RequiresDrainingOrderedReadersAndPartitionIndependentAggregates) {
  constexpr std::string_view kJoin = "t JOIN d ON t.v = d.k WHERE d.active = 1";
  constexpr std::string_view kScans =
      "SELECT k, score FROM (SELECT k, AVG(v) AS score FROM t GROUP BY k"
      " UNION ALL SELECT NULL, AVG(v) FROM t) AS readers ORDER BY k LIMIT 10";
  const std::vector<std::string> queries{
      std::format("{} LIMIT 1", kJoinedReaders),
      std::format("{} ORDER BY score LIMIT 1", kJoinedReaders),
      JoinedReaderSql(kJoin, "label", "AVG(weight)"),
      JoinedReaderSql(kJoin, "weight", "AVG(v)"),
      JoinedReaderSql(kJoin, "label", "COUNT(DISTINCT v)"),
      std::string(kScans),
  };
  for (const auto& sql : queries) {
    SCOPED_TRACE(sql);
    const auto fact = KeyedTable();
    fact->set_claimed_rows(20'000'000);
    const auto optimized = JoinedReaders(sql, fact);
    ASSERT_TRUE(optimized.ok()) << optimized.status();
    ProfileNode profile;
    MemoryBudget budget(std::nullopt);
    const auto result = RunPeriods(*optimized, profile, budget);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_NE(profile.name(), "SharedJoinedInput");
  }
}

TEST_F(SharedBuildsTest, SharesExactAggregatesOverTheJoinedRows) {
  const std::vector<std::pair<std::string_view, int64_t>> aggregates{
      {"COUNT(*)", 3}, {"COUNT(v)", 3}, {"MIN(v)", 0}, {"MAX(v)", 6}};
  for (const auto& [aggregate, expected] : aggregates) {
    SCOPED_TRACE(aggregate);
    const auto fact = KeyedTable();
    fact->set_claimed_rows(20'000'000);
    const auto optimized = JoinedReaders(
        JoinedReaderSql("t JOIN d ON t.v = d.k WHERE d.active = 1", "label", aggregate), fact);
    ASSERT_TRUE(optimized.ok()) << optimized.status();
    ProfileNode profile;
    MemoryBudget budget(std::nullopt);
    const auto result = RunPeriods(*optimized, profile, budget);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(profile.name(), "SharedJoinedInput");
    EXPECT_EQ(testing::Int64Column(**result, 1),
              (std::vector<std::optional<int64_t>>{expected, expected}));
  }
}

TEST_F(SharedBuildsTest, SharesIntegerSumAndNarrowDecimalSumAndAverage) {
  constexpr std::string_view kSql =
      "WITH j AS (SELECT d.label, d.amount, t.k AS v FROM t JOIN d ON t.v = d.k "
      "WHERE d.active = 1) SELECT * FROM "
      "(SELECT label, SUM(v) AS units, SUM(amount) AS total, AVG(amount) AS mean "
      "FROM j GROUP BY label UNION ALL SELECT NULL, SUM(v), SUM(amount), AVG(amount) FROM j) "
      "AS readers ORDER BY label LIMIT 10";
  const auto fact = KeyedTable();
  fact->set_claimed_rows(20'000'000);
  const auto plan = JoinedReaders(kSql, fact);
  ASSERT_TRUE(plan.ok()) << plan.status();
  const auto independent = JoinedReaders(kSql, KeyedTable());
  ASSERT_TRUE(independent.ok()) << independent.status();
  MemoryBudget budget(std::nullopt);
  ProfileNode shared;
  ProfileNode ordinary;
  const auto result = RunPeriods(*plan, shared, budget);
  const auto control = RunPeriods(*independent, ordinary, budget);
  ASSERT_TRUE(result.ok()) << result.status();
  ASSERT_TRUE(control.ok()) << control.status();
  EXPECT_EQ(MetricSum(shared, "shared_rows"), 3);
  EXPECT_EQ(fact->scanned_parts(), (std::vector<int64_t>{0, 1, 2}));
  EXPECT_TRUE((*result)->field(1)->type()->Equals(*plan::ToArrow(plan::LogicalType::kHugeInt)));
  EXPECT_TRUE((*control)->Equals(**result));
}

TEST_F(SharedBuildsTest, NullGroupWinsATopNTieAndAnEmptyJoinStillHasAGlobalCount) {
  constexpr std::string_view kSql =
      "WITH j AS (SELECT d.label FROM t JOIN d ON t.v = d.k WHERE d.active = 1) "
      "SELECT label, branch, n FROM "
      "(SELECT label, 1 AS branch, COUNT(*) AS n FROM j GROUP BY label "
      "UNION ALL SELECT NULL, 2, COUNT(*) FROM j) AS readers ORDER BY label LIMIT 1";
  const std::array cases{JoinDimension{.key = 0, .label = std::nullopt},
                         JoinDimension{.key = 101, .label = std::nullopt}};
  for (const auto& dimension : cases) {
    SCOPED_TRACE(dimension.key);
    const bool empty = dimension.key == 101;
    const auto fact = KeyedTable(/*null_join_key=*/true);
    fact->set_claimed_rows(20'000'000);
    const auto plan = JoinedReaders(kSql, fact, dimension);
    ASSERT_TRUE(plan.ok()) << plan.status();
    const auto independent = JoinedReaders(kSql, KeyedTable(/*null_join_key=*/true), dimension);
    ASSERT_TRUE(independent.ok()) << independent.status();
    MemoryBudget budget(std::nullopt);
    ProfileNode shared;
    ProfileNode ordinary;
    const auto result = RunPeriods(*plan, shared, budget);
    const auto control = RunPeriods(*independent, ordinary, budget);
    ASSERT_TRUE(result.ok()) << result.status();
    ASSERT_TRUE(control.ok()) << control.status();
    EXPECT_EQ(shared.name(), "SharedJoinedInput");
    EXPECT_EQ(MetricSum(shared, "shared_fallbacks"), 0);
    EXPECT_EQ(MetricSum(shared, "shared_rows"), empty ? 0 : 2);
    ASSERT_EQ((*result)->num_rows(), 1);
    EXPECT_EQ((*result)->column(0)->null_count(), 1);
    EXPECT_EQ(testing::Int64Column(**result, 2),
              (std::vector<std::optional<int64_t>>{empty ? 0 : 2}));
    EXPECT_TRUE((*control)->Equals(**result));
  }
}

plan::LogicalNodePtr ChangeJoinEstimate(const plan::LogicalNodePtr& node,
                                        std::optional<int64_t> rows) {
  if (const auto* join = std::get_if<plan::JoinNode>(node.get())) {
    auto copy = *join;
    copy.estimate = rows;
    return Node(std::move(copy));
  }
  auto inputs = plan::InputsOf(*node);
  for (auto& input : inputs) {
    input = ChangeJoinEstimate(input, rows);
  }
  return inputs.empty() ? node : plan::WithInputs(*node, std::move(inputs));
}

TEST_F(SharedBuildsTest, RequiresAnEstimateForASmallJoinedResult) {
  const auto fact = KeyedTable();
  fact->set_claimed_rows(100'000'000);
  const auto optimized =
      JoinedReaders(std::format("{} ORDER BY label LIMIT 10", kJoinedReaders), fact);
  ASSERT_TRUE(optimized.ok()) << optimized.status();

  // Five million rows are selective enough, but the widest rows with strings exceed the cap.
  for (const auto rows : {std::optional<int64_t>{}, std::optional<int64_t>{20'000'000},
                          std::optional<int64_t>{5'000'000}}) {
    SCOPED_TRACE(rows.value_or(-1));
    auto changed = *optimized;
    changed.root = ChangeJoinEstimate(changed.root, rows);
    ProfileNode profile;
    MemoryBudget budget(std::nullopt);
    const auto result = RunPeriods(changed, profile, budget);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ((*result)->num_rows(), 2);
    EXPECT_NE(profile.name(), "SharedJoinedInput");
  }
}

TEST_F(SharedBuildsTest, RequiresPlainInnerEquijoinsEvenWithASmallEstimate) {
  for (const std::string_view join :
       {"t LEFT JOIN d ON t.v = d.k AND d.active = 1", "t, d WHERE d.active = 1",
        "t JOIN d ON t.v = d.k AND t.k > d.active WHERE d.active = 1",
        "t JOIN (SELECT label, weight, k + 1 AS shifted FROM d WHERE active = 1) AS d "
        "ON t.v = d.shifted"}) {
    SCOPED_TRACE(join);
    const auto fact = KeyedTable();
    fact->set_claimed_rows(20'000'000);
    auto optimized = JoinedReaders(JoinedReaderSql(join, "label", "AVG(v)"), fact);
    ASSERT_TRUE(optimized.ok()) << optimized.status();
    optimized->root = ChangeJoinEstimate(optimized->root, 1);
    ProfileNode profile;
    MemoryBudget budget(std::nullopt);
    const auto result = RunPeriods(*optimized, profile, budget);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_NE(profile.name(), "SharedJoinedInput");
  }
}

TEST_F(SharedBuildsTest, RetriesTheIndependentReadersAfterASharedJoinReadFails) {
  const auto fact = KeyedTable();
  fact->set_claimed_rows(20'000'000);
  fact->FailNextPart();
  const auto sql = std::format("{} ORDER BY label LIMIT 10", kJoinedReaders);
  const auto optimized = JoinedReaders(sql, fact);
  ASSERT_TRUE(optimized.ok()) << optimized.status();
  const auto control_plan = JoinedReaders(sql, KeyedTable());
  ASSERT_TRUE(control_plan.ok()) << control_plan.status();

  ProfileNode profile;
  MemoryBudget budget(std::nullopt);
  const auto result = RunPeriods(*optimized, profile, budget);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(profile.name(), "SharedJoinedInput");
  EXPECT_EQ(MetricSum(profile, "shared_fallbacks"), 1);
  ProfileNode ordinary;
  const auto control = RunPeriods(*control_plan, ordinary, budget);
  ASSERT_TRUE(control.ok()) << control.status();
  EXPECT_TRUE((*control)->Equals(**result));
}

TEST_F(SharedBuildsTest, RetriesAfterTheJoinedRowsFitButTheConsumerRunsOutOfBudget) {
  const auto sql = std::format("{} ORDER BY label LIMIT 10", kJoinedReaders);
  const auto control_plan = JoinedReaders(sql, KeyedTable());
  ASSERT_TRUE(control_plan.ok()) << control_plan.status();
  ProfileNode ordinary;
  MemoryBudget ordinary_budget(std::nullopt);
  const auto control = RunPeriods(*control_plan, ordinary, ordinary_budget);
  ASSERT_TRUE(control.ok()) << control.status();

  const auto fact = KeyedTable();
  fact->set_claimed_rows(20'000'000);
  const auto plan = JoinedReaders(sql, fact);
  ASSERT_TRUE(plan.ok()) << plan.status();
  ProfileNode profile;
  MemoryBudget budget(ordinary_budget.max_memory());
  const auto result = RunPeriods(*plan, profile, budget);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_TRUE((*control)->Equals(**result));
  ASSERT_EQ(profile.children().size(), 2U);
  EXPECT_EQ(MetricSum(*profile.children().front(), "shared_rows"), 3);
  EXPECT_EQ(MetricSum(*profile.children().front(), "shared_fallbacks"), 0);
  EXPECT_EQ(MetricSum(profile, "shared_fallbacks"), 1);
}

TEST_F(SharedBuildsTest, RetriesWhenRetainingTheJoinedRowsExceedsTheBudget) {
  constexpr int64_t kCopies = 128;
  const auto make_fact = [] {
    const auto table = KeyedTable(/*null_join_key=*/false, kCopies);
    table->set_scan_filter(false);
    return table;
  };
  const auto sql = std::format("{} ORDER BY label LIMIT 10", kJoinedReaders);
  const auto control_plan = JoinedReaders(sql, make_fact());
  ASSERT_TRUE(control_plan.ok()) << control_plan.status();
  ProfileNode ordinary;
  MemoryBudget ordinary_budget(std::nullopt);
  const auto control = RunPeriods(*control_plan, ordinary, ordinary_budget);
  ASSERT_TRUE(control.ok()) << control.status();

  const auto fact = make_fact();
  fact->set_claimed_rows(20'000'000);
  const auto plan = JoinedReaders(sql, fact);
  ASSERT_TRUE(plan.ok()) << plan.status();
  ProfileNode profile;
  MemoryBudget budget(ordinary_budget.max_memory());
  const auto result = RunPeriods(*plan, profile, budget);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_TRUE((*control)->Equals(**result));
  ASSERT_EQ(profile.children().size(), 2U);
  EXPECT_EQ(MetricSum(*profile.children().front(), "shared_rows"), 0);
  EXPECT_EQ(MetricSum(*profile.children().front(), "shared_fallbacks"), 0);
  EXPECT_EQ(MetricSum(profile, "shared_fallbacks"), 1);
}

TEST_F(SharedBuildsTest, SharedReadersProjectOneSliceAndKeepTheirSnapshotCharged) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto batch = arrow::RecordBatch::Make(schema, 3, {testing::Int64s({1, 2, 3})});
  MemoryBudget budget(std::nullopt);
  MaterializedTable table(schema);
  table.Reset(&budget);
  const auto refused = table.TryAppend(batch, /*max_bytes=*/1);
  ASSERT_TRUE(refused.ok()) << refused.status();
  EXPECT_EQ(*refused, MaterializedTable::AppendResult::kRetentionLimit);
  const auto appended = table.TryAppend(batch);
  ASSERT_TRUE(appended.ok()) << appended.status();
  ASSERT_EQ(*appended, MaterializedTable::AppendResult::kAppended);
  table.Finish();
  const int64_t retained = budget.bytes_allocated();
  EXPECT_GT(retained, 3 * static_cast<int64_t>(sizeof(int64_t)));

  auto first = table.Scan({0}, 1, &budget);
  auto second = table.Scan({0}, 2, &budget);
  ASSERT_TRUE(first.ok()) << first.status();
  ASSERT_TRUE(second.ok()) << second.status();
  EXPECT_EQ(budget.bytes_allocated(), retained);
  table.Release();
  EXPECT_EQ(budget.bytes_allocated(), retained);
  const auto one = (*first)->Next();
  const auto two = (*second)->Next();
  ASSERT_TRUE(one.ok()) << one.status();
  ASSERT_TRUE(two.ok()) << two.status();
  ASSERT_NE(*one, nullptr);
  ASSERT_NE(*two, nullptr);
  EXPECT_EQ((*one)->num_rows(), 1);
  EXPECT_EQ((*two)->num_rows(), 2);
  EXPECT_TRUE((*one)->column(0)->Equals(*batch->column(0)->Slice(0, 1)));
  EXPECT_TRUE((*two)->column(0)->Equals(*batch->column(0)->Slice(0, 2)));
  first->reset();
  EXPECT_EQ(budget.bytes_allocated(), retained);
  second->reset();
  EXPECT_EQ(budget.bytes_allocated(), 0);
}

TEST_F(SharedBuildsTest, ParallelSharedReadersCoverTheSnapshotInBatchOrder) {
  const auto schema = arrow::schema({arrow::field("k", arrow::decimal128(38, 0))});
  MaterializedTable table(schema, std::vector<int>{0});
  EXPECT_EQ(table.num_parts(), 16);
  EXPECT_FALSE(table.ScanPart(0, {0}, 1).ok());
  table.Reset(nullptr);
  const auto append = [&](const std::string& value, bool fits) {
    const auto kept =
        table.TryAppend(arrow::RecordBatch::Make(schema, 1, {testing::Decimals(38, 0, {value})}));
    ASSERT_TRUE(kept.ok()) << kept.status();
    EXPECT_EQ(*kept, fits ? MaterializedTable::AppendResult::kAppended
                          : MaterializedTable::AppendResult::kDecimalBound);
  };
  append("9223372036854775808", false);
  append("-9223372036854775809", false);
  append("-9223372036854775808", true);
  append("9223372036854775807", true);
  table.Finish();

  const auto whole = table.Scan({0}, 1);
  ASSERT_TRUE(whole.ok()) << whole.status();
  for (int64_t part = 0; part < table.num_parts(); ++part) {
    const auto reader = table.ScanPart(part, {0}, 1);
    ASSERT_TRUE(reader.ok()) << reader.status();
    const auto batch = (*reader)->Next();
    ASSERT_TRUE(batch.ok()) << batch.status();
    if (part < 2) {
      const auto expected = (*whole)->Next();
      ASSERT_TRUE(expected.ok()) << expected.status();
      ASSERT_NE(*batch, nullptr);
      EXPECT_TRUE((*batch)->Equals(**expected));
    } else {
      EXPECT_EQ(*batch, nullptr);
    }
    const auto end = (*reader)->Next();
    ASSERT_TRUE(end.ok()) << end.status();
    EXPECT_EQ(*end, nullptr);
  }
  EXPECT_FALSE(table.ScanPart(table.num_parts(), {0}, 1).ok());

  table.Reset(nullptr);
  for (int64_t batch = 0; batch < 19; ++batch) {
    append(std::to_string(batch), true);
  }
  table.Finish();
  const auto uneven = table.Scan({0}, 1);
  ASSERT_TRUE(uneven.ok()) << uneven.status();
  for (int64_t part = 0; part < table.num_parts(); ++part) {
    const auto reader = table.ScanPart(part, {0}, 1);
    ASSERT_TRUE(reader.ok()) << reader.status();
    for (int64_t count = 0; count < (part < 3 ? 2 : 1); ++count) {
      const auto batch = (*reader)->Next();
      const auto expected = (*uneven)->Next();
      ASSERT_TRUE(batch.ok()) << batch.status();
      ASSERT_TRUE(expected.ok()) << expected.status();
      ASSERT_NE(*batch, nullptr);
      ASSERT_NE(*expected, nullptr);
      EXPECT_TRUE((*batch)->Equals(**expected));
    }
    const auto end = (*reader)->Next();
    ASSERT_TRUE(end.ok()) << end.status();
    EXPECT_EQ(*end, nullptr);
  }
  const auto end = (*uneven)->Next();
  ASSERT_TRUE(end.ok()) << end.status();
  EXPECT_EQ(*end, nullptr);
}

TEST_F(SharedBuildsTest, LimitStopsBeforeALaterBatchWithAFailingCast) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto batch = arrow::RecordBatch::Make(schema, 2, {testing::Int64s({7, 100'000})});
  const auto table =
      std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, /*split=*/true);
  table->set_claimed_rows(20'000'000);
  constexpr std::string_view kQuery =
      "WITH g AS (SELECT MIN(k) AS v FROM t UNION ALL SELECT MAX(k) AS v FROM t) "
      "SELECT n FROM (SELECT CAST(v AS SMALLINT) AS n FROM g UNION ALL SELECT v FROM g) u";
  const auto limited = Execute(std::string(kQuery) + " LIMIT 1", table);
  ASSERT_TRUE(limited.ok()) << limited.status();
  EXPECT_EQ(testing::SingleInt64(*limited->rows), 7);
  EXPECT_EQ(limited->parts_scanned, 1);

  // Reading the second batch really does evaluate the narrowing cast.
  const auto unlimited = Execute(kQuery, table);
  ASSERT_FALSE(unlimited.ok());
  EXPECT_TRUE(unlimited.status().message().contains("out of range")) << unlimited.status();
}

TEST_F(SharedBuildsTest, LimitSkipsCheckedCastsInReadersOfTheSameHavingFilter) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto batch =
      arrow::RecordBatch::Make(schema, 2, {testing::Int64s({7, 8}), testing::Int64s({7, 100'000})});
  const auto table = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, true);
  table->set_claimed_rows(20'000'000);
  constexpr std::string_view kQuery =
      "WITH g AS (SELECT k, MIN(v) AS n FROM t GROUP BY k) "
      "SELECT x FROM (SELECT k AS x FROM t UNION ALL "
      "SELECT CAST(n AS SMALLINT) FROM g WHERE n > 0 UNION ALL "
      "SELECT n FROM g WHERE n > 0) u";
  const auto limited = Execute(std::string(kQuery) + " LIMIT 1", table);
  ASSERT_TRUE(limited.ok()) << limited.status();
  EXPECT_EQ(testing::SingleInt64(*limited->rows), 7);
  EXPECT_EQ(limited->parts_scanned, 1);
  const auto unlimited = Execute(kQuery, table);
  ASSERT_FALSE(unlimited.ok());
  EXPECT_TRUE(unlimited.status().message().contains("out of range")) << unlimited.status();
}

TEST_F(SharedBuildsTest, LimitLeavesSharedProducersInLaterUnionBranchesUnopened) {
  const auto table = KeyedTable();
  table->set_claimed_rows(20'000'000);
  table->set_track_scan_contexts(true);
  constexpr std::string_view kQuery =
      "WITH g AS (SELECT k, MAX(v) AS n FROM t GROUP BY k) "
      "SELECT k FROM (SELECT k FROM t UNION ALL SELECT k FROM g WHERE n > 0 "
      "UNION ALL SELECT k FROM g WHERE n < 0) u";
  const auto limited = Execute(std::string(kQuery) + " LIMIT 1", table);
  ASSERT_TRUE(limited.ok()) << limited.status();
  ASSERT_EQ(limited->rows->num_rows(), 1);
  ASSERT_FALSE(table->scan_calls().empty());
  for (const auto& scan : table->scan_calls()) {
    EXPECT_EQ(scan.fields, std::vector<int>({0})) << "only the first branch may open its scans";
  }

  // Even an ordered LIMIT 0 can skip the sort and every input it would read.
  table->ClearScanCalls();
  const auto empty = Execute(std::string(kQuery) + " ORDER BY k LIMIT 0", table);
  ASSERT_TRUE(empty.ok()) << empty.status();
  EXPECT_EQ(empty->rows->num_rows(), 0);
  EXPECT_TRUE(table->scan_calls().empty());

  // A positive ordered limit needs every union branch to determine its first row.
  const auto ordered = Execute(std::string(kQuery) + " ORDER BY k LIMIT 1", table);
  ASSERT_TRUE(ordered.ok()) << ordered.status();
  EXPECT_EQ(ordered->shared_rows, 7);
}

TEST_F(SharedBuildsTest, OnlyADemandedUnionBranchCanReportItsOverflow) {
  const auto schema = arrow::schema(
      {arrow::field("k", arrow::int64()), arrow::field("v", arrow::decimal128(38, 0))});
  const std::string largest(38, '9');
  const auto batch = arrow::RecordBatch::Make(
      schema, 2, {testing::Int64s({7, 7}), testing::Decimals(38, 0, {largest, largest})});
  const auto table =
      std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, /*split=*/true);
  table->set_claimed_rows(20'000'000);
  constexpr std::string_view kQuery =
      "WITH g AS (SELECT k, SUM(v) AS n FROM t GROUP BY k) "
      "SELECT k FROM (SELECT k FROM t UNION ALL SELECT k FROM g WHERE n > 0 "
      "UNION ALL SELECT k FROM g WHERE n < 0) u";
  const auto limited = Execute(std::string(kQuery) + " LIMIT 1", table);
  ASSERT_TRUE(limited.ok()) << limited.status();
  EXPECT_EQ(testing::SingleInt64(*limited->rows), 7);
  EXPECT_EQ(limited->shared_fallbacks, 0);
  EXPECT_EQ(limited->parts_scanned, 1);
  const auto unlimited = Execute(kQuery, table);
  ASSERT_FALSE(unlimited.ok());
  EXPECT_TRUE(unlimited.status().message().contains("overflow"));
}

}  // namespace
}  // namespace antb1::exec
