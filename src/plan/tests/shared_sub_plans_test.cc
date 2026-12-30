#include "antb1/plan/shared_sub_plans.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/api.h>
#include <gtest/gtest.h>

#include "antb1/common/narrow.h"
#include "antb1/plan/catalog.h"
#include "antb1/plan/explain.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/planner_trace.h"
#include "antb1/plan/table.h"
#include "antb1/plan/types.h"

#include "../predicate_domain.h"
#include "plan_test_util.h"
#include "trace_test_util.h"

namespace antb1::plan {
namespace {

using testing::BindSql;
using testing::MakeCatalog;
using testing::PlanSql;

LogicalPlan Planned(std::string_view sql) {
  static const Catalog catalog = MakeCatalog();
  auto plan = PlanSql(sql, catalog);
  EXPECT_TRUE(plan.ok()) << plan.status().ToString();
  return plan.ok() ? *std::move(plan) : LogicalPlan{};
}

TEST(SharedSubPlansTest, TopNPartitionGuardNeedsProjectedComparableKeysAndAnExtraRow) {
  const auto catalog = MakeCatalog();
  struct Case {
    std::string_view projection;
    std::string_view order;
    std::string_view limit;
    std::vector<int> slots;
    int64_t count = 2;
  };
  for (const auto& c :
       {Case{.projection = "x.s,x.i16,x.dt",
             .order = "x.i16,x.dt",
             .limit = "LIMIT 2",
             .slots = {1, 2}},
        Case{.projection = "x.s,x.i16", .order = "x.s", .limit = "LIMIT 2", .slots = {0}},
        Case{.projection = "x.i16", .order = "x.s", .limit = "LIMIT 2", .slots = {}},
        Case{.projection = "x.i16,x.d", .order = "x.d", .limit = "LIMIT 2", .slots = {}},
        Case{.projection = "x.i16", .order = "x.i16", .limit = "LIMIT 0", .slots = {}},
        Case{.projection = "x.i16", .order = "x.i16", .limit = "LIMIT 2 OFFSET 1", .slots = {}},
        Case{.projection = "x.i16",
             .order = "x.i16",
             .limit = "LIMIT 9223372036854775806",
             .slots = {0},
             .count = std::numeric_limits<int64_t>::max() - 1},
        Case{.projection = "x.i16",
             .order = "x.i16",
             .limit = "LIMIT 9223372036854775807",
             .slots = {}},
        Case{.projection = "x.i16", .order = "x.i16", .limit = "", .slots = {}}}) {
    SCOPED_TRACE(c.limit);
    const auto plan = BindSql(std::format("SELECT {} FROM t x JOIN t y ON x.i16=y.i16 "
                                          "ORDER BY {} {}",
                                          c.projection, c.order, c.limit),
                              catalog);
    ASSERT_TRUE(plan.ok()) << plan.status();
    const auto optimized = Optimized(*plan);
    testing::TraceRecorder events;
    PlannerTrace trace(events);
    trace.Start();
    const auto guard = SharedPartitionTopN(optimized, &trace);
    trace.Finish(true);
    const auto* decision = events.Find("partition_order");
    ASSERT_NE(decision, nullptr);
    EXPECT_EQ(decision->outcome, guard ? TraceOutcome::kApplied : TraceOutcome::kRejected);
    EXPECT_EQ(decision->reason == "verify_boundary", guard.has_value());
    EXPECT_NE(decision->node_id, 0U);
    EXPECT_EQ(guard.has_value(), SharedPartitionTopN(optimized).has_value());
    if (c.slots.empty()) {
      EXPECT_FALSE(guard);
    } else if (guard) {
      EXPECT_EQ(guard->limit, c.count);
      EXPECT_EQ(guard->keys, c.slots);
    } else {
      ADD_FAILURE() << "expected a Top-N guard";
    }
  }
}

TEST(SharedSubPlansTest, RejectsTopNKeysThatCannotBeReadFromItsProjection) {
  const auto plan =
      Planned("SELECT x.i16,x.s FROM t x JOIN t y ON x.i16=y.i16 ORDER BY x.i16 LIMIT 2");
  ASSERT_TRUE(SharedPartitionTopN(plan));
  const auto source = std::get<ProjectNode>(*plan.root);
  auto with_constant = source;
  with_constant.constants.resize(with_constant.columns.size());
  with_constant.constants.back() =
      Constant{.type = LogicalType::kVarchar, .value = std::string("constant")};
  EXPECT_TRUE(SharedPartitionTopN(
      {.root = std::make_shared<LogicalNode>(std::move(with_constant)), .output = plan.output}));
  const auto test = [&](auto mutate) {
    auto project = source;
    auto limit = std::get<LimitNode>(*project.input);
    auto sort = std::get<SortNode>(*limit.input);
    mutate(project, sort);
    limit.input = std::make_shared<LogicalNode>(std::move(sort));
    project.input = std::make_shared<LogicalNode>(std::move(limit));
    EXPECT_FALSE(SharedPartitionTopN(
        {.root = std::make_shared<LogicalNode>(std::move(project)), .output = plan.output}));
  };
  test([](auto&, auto& sort) { sort.keys.clear(); });
  test([](auto&, auto& sort) { sort.input = std::get<JoinNode>(*sort.input).left; });
  test([](auto& project, auto&) { project.columns.front().type = LogicalType::kBigInt; });
  test([](auto& project, auto& sort) {
    project.columns.front().id = kNoColumnId;
    sort.keys.front().column.id = kNoColumnId;
  });
  test([](auto& project, auto&) {
    project.constants = {Constant{.type = LogicalType::kBigInt, .value = Int128{1}}};
  });
  test([](auto& project, auto&) {
    project.constants.resize(project.columns.size());
    project.constants.front() = Constant{.type = LogicalType::kBigInt, .value = Int128{1}};
  });
}

// Which node heads each group, with how many members and how many fields: "Join 2x3". The head is
// what matters as much as the count -- two references to one table almost always repeat their
// *scan*, so a test that only counted groups would pass while the node it cares about went
// unshared.
std::vector<std::string> GroupsOf(const LogicalPlan& plan) {
  std::vector<std::string> out;
  for (const SharedSubPlan& shared : SharedSubPlans(plan)) {
    const std::string line = ExplainNode(*shared.members.front());
    out.push_back(line.substr(0, line.find(' ')) + " " + std::to_string(shared.members.size()) +
                  "x" + std::to_string(shared.fields));
  }
  return out;
}

std::vector<std::string> Groups(std::string_view sql) { return GroupsOf(Planned(sql)); }

// A CTE referenced twice is bound twice (ADR 0022), so the plan holds the subtree twice and this
// finds it, outermost node first. The shape ADR 0030 is built around.
TEST(SharedSubPlansTest, FindsTheSubPlanTwoCteReferencesRepeat) {
  EXPECT_EQ(Groups("WITH g AS (SELECT i64 AS k, COUNT(*) AS n FROM t GROUP BY i64) "
                   "SELECT COUNT(*) FROM g AS a, g AS b WHERE a.k = b.k"),
            (std::vector<std::string>{"Project 2x1"}))
      << "the Project heads it, not the Scan or the GroupAggregate inside it";
}

TEST(SharedDiscoveryTraceTest, LinksTheTwoReadersAndDistinguishesStructuralFromPhysicalReuse) {
  const auto plan = Planned(
      "WITH g AS (SELECT i64 AS k, COUNT(*) AS n FROM t GROUP BY i64) "
      "SELECT COUNT(*) FROM g a JOIN g b ON a.k = b.k");
  const auto control = SharedSubPlans(plan);
  ASSERT_EQ(control.size(), 1U);
  testing::TraceRecorder events;
  PlannerTrace trace(events);
  trace.Start();
  const auto structural = SharedSubPlans(plan, &trace);
  const auto physical = MaterializableSubPlans(plan, false, nullptr, &trace);
  ASSERT_EQ(structural.size(), 1U);
  EXPECT_EQ(structural.front().members, control.front().members);
  ASSERT_EQ(structural.front().members.size(), 2U);
  const auto first = trace.NodeId(structural.front().members.front());
  const auto second = trace.NodeId(structural.front().members.back());
  trace.Finish(true);
  EXPECT_TRUE(physical.empty());
  const auto* selected = events.Find("select_producer", "structural");
  ASSERT_NE(selected, nullptr);
  EXPECT_EQ(selected->node_id, first);
  EXPECT_EQ(testing::Fact(*selected, "members"), 2);
  EXPECT_TRUE(std::ranges::any_of(events.events, [&](const TraceEvent& event) {
    return event.rule == "collect" && event.reason == "equivalent" && event.node_id == second &&
           testing::Fact(event, "representative") == Narrow<int64_t>(first);
  }));
  EXPECT_NE(events.Find("result", "small_input"), nullptr);
  EXPECT_NE(events.Find("select_producer", "no_strategy"), nullptr);
  EXPECT_NE(events.Find("topn_build", "no_dependency"), nullptr);
}

TEST(SharedDiscoveryTraceTest, ExplainsStreamingLimitsAndHonorsRuleAndSummarySelection) {
  const auto plan =
      Planned("SELECT i64 FROM (SELECT i64 FROM t UNION ALL SELECT i64 FROM t) q LIMIT 3");
  for (const auto level : {TraceLevel::kDecisions, TraceLevel::kSummary}) {
    testing::TraceRecorder events;
    PlannerTrace trace(events, {.level = level, .rule = "collect"});
    trace.Start();
    EXPECT_TRUE(MaterializableSubPlans(plan, false, nullptr, &trace).empty());
    trace.Finish(true);
    EXPECT_EQ(events.Find("collect", "streaming_limit") != nullptr,
              level == TraceLevel::kDecisions);
    EXPECT_EQ(events.Find("discovery"), nullptr);
    EXPECT_EQ(events.Find("equivalence"), nullptr);
    EXPECT_EQ(events.Find("topn_build"), nullptr);
    EXPECT_EQ(events.events.back().reason, "completed");
  }
}

// The case exact structural equality misses, and the one this ADR was amended for: two sub-plans
// whose scans read different fields. Selecting fields does not change which rows a scan returns, so
// they compute the same rows and the shared one reads the union.
//
// `a.j` is used by the outer query and `b` has no such column, so projection pruning leaves a's
// scan of t reading two fields and b's reading one -- the difference is driven from *outside* the
// repeated sub-plan, which is exactly how it arises in the queries the ADR measures.
TEST(SharedSubPlansTest, FindsASubPlanWhoseScansReadDifferentFields) {
  EXPECT_EQ(Groups("SELECT COUNT(*) FROM "
                   "(SELECT t.i64 AS k, t.i32 AS j FROM t, u WHERE t.i64 = u.i64) AS a, "
                   "(SELECT t.i64 AS k FROM t, u WHERE t.i64 = u.i64) AS b "
                   "WHERE a.k = b.k AND a.j > 0"),
            (std::vector<std::string>{"Join 2x3"}))
      << "the join is shared though one side's scan of t reads a field the other's does not: "
         "two fields of t and one of u";
}

// The half that keeps answers right. In each of these the nodes that differ must not be shared --
// but the scans below them still repeat, and reporting those is correct, so what is asserted is
// *which* node heads the group rather than that there is none.
TEST(SharedSubPlansTest, SharesNoNodeWhoseContentDiffers) {
  EXPECT_EQ(Groups("SELECT COUNT(*) FROM (SELECT i64 FROM t WHERE i32 > 0) AS a, "
                   "(SELECT i64 FROM t WHERE i32 > 1) AS b WHERE a.i64 = b.i64"),
            (std::vector<std::string>{"Scan 2x2"}))
      << "a different constant: the filters are not shared, the scans under them are";
  EXPECT_TRUE(Groups("SELECT COUNT(*) FROM (SELECT i64 FROM t WHERE i32 > 0) AS a, "
                     "(SELECT i64 FROM t WHERE i16 > 0) AS b WHERE a.i64 = b.i64")
                  .empty())
      << "a different column, and nothing at all is reported: the filters differ, and the scans "
         "below them read {i64, i32} and {i64, i16} -- overlapping but neither inside the other, "
         "so no one member's result could serve both and the group is not reported";
  EXPECT_TRUE(Groups("SELECT COUNT(*) FROM t AS a, u AS b WHERE a.i64 = b.i64").empty())
      << "a different table shares nothing at all";
  // A DECIMAL constant against the column's own type and a DOUBLE one, which ADR 0021 rule 11
  // compares differently. These two are told apart by their text alone (ToString renders them
  // "1.50" and "1.5"), so this pins the behaviour without exercising ConstantKey's type component
  // -- see the comment on ConstantKey for why that component is there regardless. No SQL of this
  // subset spells one literal at two types, so the case it guards is not reachable to write a test
  // for: a predicate's constant is typed as its column, and an integer literal has one type.
  EXPECT_EQ(Groups("SELECT COUNT(*) FROM (SELECT p FROM dec WHERE p > 1.5) AS a, "
                   "(SELECT p FROM dec WHERE p > 1.5e0) AS b WHERE a.p = b.p"),
            (std::vector<std::string>{"Scan 2x1"}))
      << "two constants of different types must not be shared";
  // Casts of one column to DECIMALs that differ only in scale or width compute different values
  // (ADR 0037's CT2 rounds); an expression's key is its full type, not the type's kind.
  EXPECT_EQ(
      Groups("SELECT COUNT(*) FROM "
             "(SELECT CAST(p AS DECIMAL(15,1)) AS x, COUNT(*) AS n FROM dec GROUP BY 1) AS a, "
             "(SELECT CAST(p AS DECIMAL(15,0)) AS x, COUNT(*) AS n FROM dec GROUP BY 1) AS b "
             "WHERE a.n = b.n"),
      (std::vector<std::string>{"Scan 2x1"}))
      << "casts to DECIMAL(15,1) and DECIMAL(15,0) must not be shared";
  EXPECT_EQ(
      Groups("SELECT COUNT(*) FROM "
             "(SELECT CAST(p AS DECIMAL(16,2)) AS x, COUNT(*) AS n FROM dec GROUP BY 1) AS a, "
             "(SELECT CAST(p AS DECIMAL(17,2)) AS x, COUNT(*) AS n FROM dec GROUP BY 1) AS b "
             "WHERE a.n = b.n"),
      (std::vector<std::string>{"Scan 2x1"}))
      << "nor casts to DECIMAL(16,2) and DECIMAL(17,2)";
}

// An ordered or limited sub-plan is never a member: a shared result cannot hand two consumers an
// order without deciding whose wins. The scans below them repeat and are reported, which is the
// point -- refusing the Sort costs the report nothing it could have used.
TEST(SharedSubPlansTest, SharesNoOrderedOrLimitedSubPlan) {
  const std::vector<std::string> groups = Groups(
      "SELECT COUNT(*) FROM (SELECT i64 FROM t ORDER BY i64 LIMIT 5) AS a, "
      "(SELECT i64 FROM t ORDER BY i64 LIMIT 5) AS b WHERE a.i64 = b.i64");
  EXPECT_EQ(groups, (std::vector<std::string>{"Scan 2x1"}));
  for (const std::string& group : groups) {
    EXPECT_EQ(group.find("Sort"), std::string::npos);
    EXPECT_EQ(group.find("Limit"), std::string::npos);
  }
}

TEST(SharedSubPlansTest, WindowSharingRequiresMatchingPeerAndPartitionRules) {
  constexpr std::string_view kPair =
      "WITH g AS (SELECT i64,i32,i16,SUM(d) AS d,MAX(s) AS s FROM t GROUP BY i64,i32,i16) "
      "SELECT a.r,b.r FROM (SELECT i64, {} AS r FROM g) a "
      "JOIN (SELECT i64, {} AS r FROM g) b ON a.i64=b.i64";
  constexpr std::string_view kRank = "RANK() OVER (PARTITION BY i32 ORDER BY i64 NULLS LAST)";
  const auto schema = testing::AllTypesSchema();
  constexpr int64_t kRows = 20'000'000;
  auto table = std::make_shared<testing::FakeTable>(schema, kRows);
  for (const std::string& field : {std::string("i64"), std::string("i32"), std::string("i16")}) {
    table->WithStats(0, schema->GetFieldIndex(field), {.min = 0, .max = 10, .rows = kRows});
  }
  Catalog catalog;
  ASSERT_TRUE(catalog.Register("t", table).ok());
  const auto shares_window = [&](std::string_view a, std::string_view b) {
    const auto bound = BindSql(std::format(kPair, a, b), catalog);
    EXPECT_TRUE(bound.ok()) << bound.status();
    return bound.ok() && std::ranges::any_of(MaterializableSubPlans(Optimized(*bound)),
                                             &SharedSubPlan::window_result);
  };
  EXPECT_TRUE(shares_window(kRank, kRank));
  EXPECT_FALSE(shares_window(kRank, "RANK() OVER (PARTITION BY i32 ORDER BY i64 NULLS FIRST)"));
  EXPECT_FALSE(shares_window(kRank, "RANK() OVER (PARTITION BY i32 ORDER BY i64 DESC)"));
  EXPECT_FALSE(shares_window(kRank, "RANK() OVER (PARTITION BY i16 ORDER BY i64)"));
  constexpr std::string_view kPrefix =
      "SUM(i32) OVER (ORDER BY i64 ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW)";
  EXPECT_FALSE(shares_window(kPrefix, kPrefix));
  EXPECT_FALSE(shares_window("AVG(d) OVER ()", "AVG(d) OVER ()"));
  constexpr std::string_view kWideSum = "SUM(CAST(i64 AS HUGEINT)) OVER ()";
  EXPECT_FALSE(shares_window(kWideSum, kWideSum));
  for (const std::string_view eligible :
       {"COUNT(*) OVER ()", "MIN(i64) OVER ()", "MAX(i16) OVER ()",
        "AVG(CAST(i16 AS DECIMAL(9,2))) OVER ()"}) {
    EXPECT_TRUE(shares_window(eligible, eligible)) << eligible;
  }
  for (const std::string_view ineligible :
       {"MIN(d) OVER ()", "MAX(d) OVER ()", "AVG(CAST(i64 AS DECIMAL(38,2))) OVER ()",
        "MAX(s) OVER ()"}) {
    EXPECT_FALSE(shares_window(ineligible, ineligible)) << ineligible;
  }
  EXPECT_FALSE(shares_window("RANK() OVER (PARTITION BY i32,i16 ORDER BY i64)",
                             "RANK() OVER (PARTITION BY i16,i32 ORDER BY i64)"));
}

TEST(SharedEquivalenceTraceTest, WindowProofsBelongToTheWindowBeingCompared) {
  const auto catalog = MakeCatalog();
  struct Case {
    std::string_view expression;
    std::string_view reason;
    TraceOutcome outcome;
  };
  for (const auto& test :
       {Case{.expression = "RANK() OVER (PARTITION BY i32 ORDER BY i64)",
             .reason = "rank",
             .outcome = TraceOutcome::kApplied},
        Case{
            .expression = "COUNT(*) OVER ()", .reason = "count", .outcome = TraceOutcome::kApplied},
        Case{.expression = "SUM(i32) OVER ()",
             .reason = "narrow_summand",
             .outcome = TraceOutcome::kApplied},
        Case{.expression = "AVG(d) OVER ()",
             .reason = "unsafe_accumulation",
             .outcome = TraceOutcome::kRejected},
        Case{.expression = "MIN(d) OVER ()",
             .reason = "floating_extremum",
             .outcome = TraceOutcome::kRejected},
        Case{.expression = "MAX(s) OVER ()",
             .reason = "string_extremum",
             .outcome = TraceOutcome::kRejected},
        Case{.expression =
                 "SUM(i32) OVER (ORDER BY i64 ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW)",
             .reason = "requires_implicit_partition",
             .outcome = TraceOutcome::kRejected},
        Case{.expression = "COUNT(*) OVER ()",
             .reason = "windows_disabled",
             .outcome = TraceOutcome::kSkipped}}) {
    SCOPED_TRACE(test.expression);
    const auto plan = BindSql(std::format("SELECT {} AS w FROM t", test.expression), catalog);
    ASSERT_TRUE(plan.ok()) << plan.status();
    testing::TraceRecorder sink;
    PlannerTrace trace(sink);
    trace.Start();
    const bool enabled = test.outcome != TraceOutcome::kSkipped;
    EXPECT_TRUE(MaterializableIndependentSubPlans(*plan, {}, enabled, &trace).empty());
    trace.Finish(true);
    const auto* proof = sink.Find("window_eligibility", test.reason);
    ASSERT_NE(proof, nullptr);
    EXPECT_EQ(proof->phase, "sharing");
    EXPECT_EQ(proof->outcome, test.outcome);
    EXPECT_NE(proof->node_id, 0U);
    if (enabled) {
      EXPECT_EQ(testing::Fact(*proof, "call"), 0);
      EXPECT_GT(testing::Fact(*proof, "input_node_id").value_or(0), 0);
      const auto* key =
          sink.Find("equivalence", test.outcome == TraceOutcome::kApplied ? "window_origins"
                                                                          : "ineligible_window");
      ASSERT_NE(key, nullptr);
      EXPECT_EQ(key->node_id, proof->node_id);
      EXPECT_EQ(key->outcome, test.outcome);
    }
  }
}

// Three references give one group of three, not three groups of two.
TEST(SharedSubPlansTest, GroupsEveryMemberTogether) {
  EXPECT_EQ(Groups("WITH g AS (SELECT i64 AS k, COUNT(*) AS n FROM t GROUP BY i64) "
                   "SELECT COUNT(*) FROM g AS a, g AS b, g AS c "
                   "WHERE a.k = b.k AND b.k = c.k"),
            (std::vector<std::string>{"Project 3x1"}));
}

TEST(SharedSubPlansTest, CostsRepeatedAggregatesByTheInputWorkTheyAvoid) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  constexpr std::string_view kTwoReaders =
      "WITH g AS (SELECT k, COUNT(*) AS n FROM t GROUP BY k) "
      "SELECT a.n, b.n FROM g a JOIN g b ON a.k = b.k";
  constexpr std::string_view kThreeReaders =
      "WITH g AS (SELECT k, COUNT(*) AS n FROM t GROUP BY k) "
      "SELECT a.n, b.n, c.n FROM g a JOIN g b ON a.k = b.k JOIN g c ON b.k = c.k";
  for (const int64_t rows : {4'999'999, 5'000'000, 10'000'000}) {
    SCOPED_TRACE(rows);
    auto table = std::make_shared<testing::FakeTable>(schema, rows);
    table->WithStats(0, 0, PartStats{.min = 1, .max = 100, .rows = rows});
    Catalog catalog;
    ASSERT_TRUE(catalog.Register("t", table).ok());
    const auto two = PlanSql(kTwoReaders, catalog);
    ASSERT_TRUE(two.ok()) << two.status();
    const auto three = PlanSql(kThreeReaders, catalog);
    ASSERT_TRUE(three.ok()) << three.status();
    EXPECT_EQ(MaterializableSubPlans(*two).size(), rows >= 10'000'000 ? 1U : 0U);
    const auto shared = MaterializableSubPlans(*three);
    ASSERT_EQ(shared.size(), rows >= 5'000'000 ? 1U : 0U);
    testing::TraceRecorder sink;
    PlannerTrace trace(sink);
    trace.Start();
    const auto traced = MaterializableSubPlans(*three, false, nullptr, &trace);
    trace.Finish(true);
    ASSERT_EQ(traced.size(), shared.size());
    const auto* result = sink.Find("result", shared.empty() ? "small_input" : "fits");
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->phase, "sharing");
    EXPECT_EQ(testing::Fact(*result, "members"), 3);
    EXPECT_EQ(testing::Fact(*result, "avoided"), 2);
    EXPECT_EQ(testing::Fact(*result, "min_rows"), 5'000'000);
    EXPECT_EQ(testing::Fact(*result, "input_rows"), rows);
    if (!shared.empty()) {
      EXPECT_EQ(shared.front().members.size(), 3U);
      EXPECT_EQ(traced.front().members, shared.front().members);
      const auto* bounds = sink.Find("bounds", "direct_fit");
      ASSERT_NE(bounds, nullptr);
      EXPECT_EQ(bounds->node_id, result->node_id);
      EXPECT_EQ(testing::Fact(*bounds, "max_bytes"), kMaxSharedResultBytes);
    } else {
      EXPECT_EQ(sink.Find("bounds"), nullptr);
    }
  }
}

TEST(SharedSubPlansTest, CostsARepeatedIntersectionAgainstItsFullInput) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto small = std::make_shared<testing::FakeTable>(schema, 11'000'000);
  for (const int64_t large_rows : {int64_t{100'000'000}, std::numeric_limits<int64_t>::max()}) {
    SCOPED_TRACE(large_rows);
    Catalog catalog;
    ASSERT_TRUE(catalog.Register("s", small).ok());
    ASSERT_TRUE(
        catalog.Register("l", std::make_shared<testing::FakeTable>(schema, large_rows)).ok());
    const auto bound = BindSql(
        "WITH common_keys AS (SELECT k FROM s INTERSECT SELECT k FROM l) "
        "SELECT a.k FROM common_keys AS a JOIN common_keys AS b ON a.k = b.k",
        catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    const auto plan = Optimized(*bound);
    const auto groups = MaterializableSubPlans(plan);
    ASSERT_EQ(groups.size(), 1U) << "the 11-million-row bound fits for one BIGINT column";
    EXPECT_EQ(groups.front().members.size(), 2U);
    testing::TraceRecorder sink;
    PlannerTrace trace(sink, {.rule = "compound"});
    trace.Start();
    const auto traced = MaterializableSubPlans(plan, false, nullptr, &trace);
    trace.Finish(true);
    ASSERT_EQ(traced.size(), groups.size());
    EXPECT_EQ(traced.front().members, groups.front().members);
    const auto* compound = sink.Find("compound", "fits");
    ASSERT_NE(compound, nullptr);
    EXPECT_EQ(testing::Fact(*compound, "row_bytes"), 9);
    EXPECT_EQ(testing::Fact(*compound, "max_rows"), kMaxSharedResultBytes / 9);
    EXPECT_EQ(testing::Fact(*compound, "rows"), 11'000'000);
    EXPECT_EQ(sink.Find("result"), nullptr);
  }
}

TEST(SharedSelectionCostTraceTest, JoinRequiresReductionAndRoomForTheWidestOutput) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  Catalog catalog;
  for (const auto* name : {"f", "d"}) {
    ASSERT_TRUE(
        catalog.Register(name, std::make_shared<testing::FakeTable>(schema, 80'000'000)).ok());
  }
  const auto optimized = PlanSql(
      "SELECT n FROM (SELECT MIN(f.k) AS n FROM f JOIN d ON f.k=d.k UNION ALL "
      "SELECT MAX(f.k) AS n FROM f JOIN d ON f.k=d.k) AS q ORDER BY n LIMIT 1",
      catalog);
  ASSERT_TRUE(optimized.ok()) << optimized.status();
  // Isolate both gates from changes to the join estimator. Two BIGINTs with validity
  // consume 18 bytes per row. The reduction gate permits up to 20 million rows.
  constexpr int64_t kMaxRows = kMaxSharedResultBytes / 18;
  for (const auto rows : {kMaxRows, kMaxRows + 1, int64_t{20'000'001}}) {
    SCOPED_TRACE(rows);
    const auto estimate = [&](const auto& self, const LogicalNodePtr& node) -> LogicalNodePtr {
      if (const auto* join = std::get_if<JoinNode>(node.get())) {
        auto copy = *join;
        copy.estimate = rows;
        return std::make_shared<const LogicalNode>(std::move(copy));
      }
      auto inputs = InputsOf(*node);
      for (auto& input : inputs) {
        input = self(self, input);
      }
      return inputs.empty() ? node : WithInputs(*node, std::move(inputs));
    };
    auto plan = *optimized;
    plan.root = estimate(estimate, plan.root);
    testing::TraceRecorder sink;
    PlannerTrace trace(sink, {.rule = "join"});
    trace.Start();
    const auto groups = MaterializableSubPlans(plan, false, nullptr, &trace);
    trace.Finish(true);
    EXPECT_EQ(std::ranges::any_of(groups, &SharedSubPlan::joined_input), rows == kMaxRows);
    const auto* join = sink.Find("join");
    ASSERT_NE(join, nullptr) << Explain(plan);
    EXPECT_EQ(join->phase, "sharing");
    EXPECT_EQ(testing::Fact(*join, "rows"), rows);
    EXPECT_EQ(testing::Fact(*join, "reduction_limit"), 20'000'000);
    if (rows > 20'000'000) {
      EXPECT_EQ(join->reason, "insufficient_reduction");
    } else {
      EXPECT_EQ(join->reason, rows == kMaxRows ? "fits" : "result_too_large");
      EXPECT_EQ(testing::Fact(*join, "max_rows"), kMaxRows);
      EXPECT_EQ(testing::Fact(*join, "row_bytes"), 18);
    }
  }
}

TEST(SharedSubPlansTest, BoundsUniqueJoinSharingByTheOverlapOfBigIntKeys) {
  constexpr auto kLowest = std::numeric_limits<int64_t>::min();
  constexpr auto kHighest = std::numeric_limits<int64_t>::max();
  constexpr int64_t kFactRows = 20'000'000;
  constexpr int64_t kLookupRows = 60'000;
  enum class Shape { kBothScans, kFactOnly, kLookupOnly, kTwoJoinKeys };
  struct Case {
    int64_t probe_min = kLowest;
    int64_t probe_max = kLowest + 1;
    int64_t lookup_min = kLowest;
    int64_t lookup_max = kLowest + kLookupRows - 1;
    int64_t nulls = 0;
    bool stats = true;
    bool lookup_stats = true;
    bool narrow_probe = false;
    bool narrow_lookup = false;
    bool reverse_build = false;
    Shape shape = Shape::kBothScans;
    bool accepts = true;
  };
  for (const auto& test :
       {Case{.nulls = 10}, Case{.reverse_build = true},
        Case{.probe_min = kHighest - 1,
             .probe_max = kHighest,
             .lookup_min = kHighest - kLookupRows + 1,
             .lookup_max = kHighest},
        Case{.probe_min = kHighest - 1, .probe_max = kHighest},
        Case{.stats = false, .accepts = false}, Case{.lookup_stats = false, .accepts = false},
        Case{.nulls = kFactRows, .accepts = false},
        Case{.probe_min = 0,
             .probe_max = 1,
             .lookup_min = 0,
             .lookup_max = kLookupRows - 1,
             .narrow_lookup = true,
             .accepts = false},
        Case{.probe_min = 0,
             .probe_max = 1,
             .lookup_min = 0,
             .lookup_max = kLookupRows - 1,
             .narrow_probe = true,
             .accepts = false},
        Case{.probe_min = 0,
             .probe_max = 1,
             .lookup_min = 0,
             .lookup_max = kLookupRows - 1,
             .narrow_probe = true,
             .narrow_lookup = true,
             .accepts = false},
        Case{.shape = Shape::kFactOnly, .accepts = false},
        Case{.shape = Shape::kLookupOnly, .accepts = false},
        Case{.shape = Shape::kTwoJoinKeys, .accepts = false},
        Case{.probe_min = kLowest, .probe_max = kHighest, .accepts = false}}) {
    SCOPED_TRACE(std::format("{}..{} x {}..{} stats={}/{} narrow={}/{} left={} shape={}",
                             test.probe_min, test.probe_max, test.lookup_min, test.lookup_max,
                             test.stats, test.lookup_stats, test.narrow_probe, test.narrow_lookup,
                             test.reverse_build, std::to_underlying(test.shape)));
    auto fact = std::make_shared<testing::FakeTable>(
        arrow::schema({arrow::field("site", arrow::int64()),
                       arrow::field("code", test.narrow_probe ? arrow::int32() : arrow::int64()),
                       arrow::field("extra", arrow::int64())}),
        kFactRows);
    auto lookup = std::make_shared<testing::FakeTable>(
        arrow::schema({arrow::field("code", test.narrow_lookup ? arrow::int32() : arrow::int64()),
                       arrow::field("sector", arrow::int64()),
                       arrow::field("extra", arrow::int64())}),
        kLookupRows);
    fact->WithStats(0, 0, {.min = 0, .max = 199, .rows = kFactRows});
    fact->WithStats(0, 2, {.min = 0, .max = kLookupRows - 1, .rows = kFactRows});
    if (test.stats) {
      fact->WithStats(0, 1,
                      {.min = test.probe_min,
                       .max = test.probe_max,
                       .null_count = test.nulls,
                       .rows = kFactRows});
    }
    if (test.lookup_stats) {
      lookup->WithStats(0, 0,
                        {.min = test.lookup_min, .max = test.lookup_max, .rows = kLookupRows});
    }
    lookup->WithStats(0, 1, {.min = 0, .max = kLookupRows - 1, .rows = kLookupRows});
    lookup->WithStats(0, 2, {.min = 0, .max = kLookupRows - 1, .rows = kLookupRows});
    Catalog catalog;
    ASSERT_TRUE(catalog.Register("f", fact).ok());
    ASSERT_TRUE(catalog.Register("d", lookup).ok());
    const std::string_view first_key = test.shape == Shape::kLookupOnly ? "d.extra" : "f.site";
    const std::string_view second_key = test.shape == Shape::kFactOnly ? "f.extra" : "d.sector";
    const std::string_view join_extra =
        test.shape == Shape::kTwoJoinKeys ? " AND f.extra=d.extra" : "";
    auto bound =
        BindSql(std::format("WITH g AS (SELECT {0} AS k, {1} AS j, SUM(f.site+d.sector) AS n "
                            "FROM f JOIN d ON f.code=d.code{2} GROUP BY {0},{1}) "
                            "SELECT a.k,a.j,a.n,b.n FROM g a JOIN g b "
                            "ON a.k=b.k AND a.j=b.j ORDER BY a.k,a.j",
                            first_key, second_key, join_extra),
                catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    auto plan = Optimized(*bound);
    // Exercise this bound independently of the row estimate for each test's join.
    const auto fix_join_estimates = [&](const auto& self,
                                        const LogicalNodePtr& node) -> LogicalNodePtr {
      if (const auto* join = std::get_if<JoinNode>(node.get());
          join && std::holds_alternative<ScanNode>(*join->left) &&
          std::holds_alternative<ScanNode>(*join->right)) {
        auto rated = *join;
        rated.estimate = kFactRows;
        if (test.reverse_build) {
          rated.build = rated.build == BuildSide::kRight ? BuildSide::kLeft : BuildSide::kRight;
        }
        return std::make_shared<const LogicalNode>(std::move(rated));
      }
      auto inputs = InputsOf(*node);
      for (auto& input : inputs) {
        input = self(self, input);
      }
      return inputs.empty() ? node : WithInputs(*node, std::move(inputs));
    };
    plan.root = fix_join_estimates(fix_join_estimates, plan.root);
    EXPECT_EQ(std::ranges::any_of(MaterializableSubPlans(plan),
                                  &SharedSubPlan::require_unique_join_build),
              test.accepts);
    testing::TraceRecorder sink;
    PlannerTrace trace(sink, {.rule = "bounds"});
    trace.Start();
    const auto shared = MaterializableSubPlans(plan, false, nullptr, &trace);
    trace.Finish(true);
    EXPECT_EQ(std::ranges::any_of(shared, &SharedSubPlan::require_unique_join_build), test.accepts);
    EXPECT_EQ(sink.Find("bounds", "unique_build") != nullptr, test.accepts);
  }
}

std::string BandCount(std::string_view predicate, std::string_view key = "p.band",
                      std::string_view aggregate = "COUNT(*)",
                      std::string_view from = "packets p") {
  return std::format(
      "SELECT p.slot, {} AS band_key, {} AS n FROM {} WHERE {} "
      "GROUP BY p.slot, {}",
      key, aggregate, from, predicate, key);
}

class SharedSubPlansFilteredGroupsTest : public ::testing::Test {
 protected:
  static constexpr int64_t kRows = 100'000'000;

  void SetUp() override {
    const auto schema = arrow::schema(
        {arrow::field("slot", arrow::int64()), arrow::field("band", arrow::int64()),
         arrow::field("voltage", arrow::float64()), arrow::field("label", arrow::binary())});
    packets_ = std::make_shared<testing::FakeTable>(schema, kRows);
    packets_->WithStats(0, 0, PartStats{.min = 1, .max = 100, .rows = kRows});
    ASSERT_TRUE(catalog_.Register("packets", packets_).ok());
  }

  std::vector<SharedSubPlan> Combined(std::string_view sql, bool enabled = true) const {
    const auto bound = BindSql(sql, catalog_);
    EXPECT_TRUE(bound.ok()) << bound.status() << " with " << sql;
    if (!bound.ok()) {
      return {};
    }
    auto groups = MaterializableSubPlans(*bound, enabled);
    std::erase_if(groups, [](const auto& group) { return group.combined_producer == nullptr; });
    return groups;
  }

  bool SharesFactScan(std::string_view sql) const {
    const auto plan = PlanSql(sql, catalog_);
    EXPECT_TRUE(plan.ok()) << plan.status();
    return plan.ok() && std::ranges::any_of(MaterializableSubPlans(*plan),
                                            &SharedSubPlan::separate_partition_states);
  }

  Catalog catalog_;
  std::shared_ptr<testing::FakeTable> packets_;
};

// Both readers bind their own two-key aggregate. Each needs its own floating-point progress
// within a fact part and the same partition emission order it had as an independent aggregate.
std::string BandSum(int band) {
  return BandCount(std::format("d.band={}", band), "d.band", "SUM(p.voltage*d.voltage)",
                   "packets p JOIN lookup d ON p.slot=d.slot");
}

TEST_F(SharedSubPlansFilteredGroupsTest, TraceSeparatesScanOverlapFromProducerBudget) {
  constexpr int64_t kLow = 713'283'923;
  constexpr int64_t kHigh = kLow + 1;
  const auto query = BandCount(std::format("p.band={}", kLow)) + " UNION ALL " +
                     BandCount(std::format("p.band={}", kHigh));
  constexpr int64_t kPart = kRows / 2;
  packets_->WithParts({kPart, kPart}).WithStats(1, 1, {.min = kHigh, .max = kHigh, .rows = kPart});
  for (const auto& [overlap, fits] :
       {std::pair{false, true}, std::pair{true, false}, std::pair{true, true}}) {
    packets_->WithStats(0, 1, {.min = kLow, .max = overlap ? kHigh : kLow, .rows = kPart});
    for (int part = 0; part < 2; ++part) {
      packets_->WithStats(part, 0, {.min = 1, .max = fits ? 100 : kPart, .rows = kPart});
    }
    const auto plan = BindSql(query, catalog_);
    ASSERT_TRUE(plan.ok()) << plan.status();
    const auto baseline = MaterializableSubPlans(*plan, true);
    testing::TraceRecorder events;
    PlannerTrace trace(events);
    trace.Start();
    const auto groups = MaterializableSubPlans(*plan, true, nullptr, &trace);
    if (overlap && fits) {
      const auto* selection = events.Find("select_producer", "combined_partitions");
      ASSERT_NE(selection, nullptr);
      ASSERT_FALSE(groups.empty());
      const auto& group = groups.front();
      ASSERT_NE(group.combined_producer, nullptr);
      const auto producer = testing::Fact(*selection, "producer");
      EXPECT_EQ(producer, Narrow<int64_t>(trace.NodeId(group.combined_producer)));
      EXPECT_NE(producer, Narrow<int64_t>(trace.NodeId(group.members[group.widest])));
    }
    trace.Finish(true);
    EXPECT_EQ(groups.size(), baseline.size());
    EXPECT_EQ(std::ranges::any_of(
                  groups, [](const auto& group) { return group.combined_producer != nullptr; }),
              overlap && fits);
    EXPECT_NE(events.Find("partition_pruning", "direct_scan"), nullptr);
    const auto* readers =
        events.Find("reader_parts", overlap ? "possible_overlap" : "disjoint_parts");
    ASSERT_NE(readers, nullptr);
    EXPECT_EQ(testing::Fact(*readers, "distinct_values"), 2);
    EXPECT_EQ(testing::Fact(*readers, "lookup"), 0);
    const auto* budget = events.Find("partition_budget");
    ASSERT_NE(budget, nullptr);
    EXPECT_NE(budget->node_id, 0U);
    EXPECT_EQ(budget->node_id, readers->node_id);
    EXPECT_EQ(testing::Fact(*budget, "max_bytes"), kMaxSharedResultBytes);
    EXPECT_EQ(testing::Fact(*budget, "row_bytes"), 27);
    if (overlap) {
      const auto* scan = events.Find("partition_scan", fits ? "within_budget" : "exhausted");
      ASSERT_NE(scan, nullptr);
      EXPECT_EQ(testing::Fact(*scan, "remaining_groups"),
                testing::Fact(*budget, "remaining_groups"));
      EXPECT_EQ(budget->reason, fits ? "fits" : "result_too_large");
    } else {
      EXPECT_EQ(budget->reason, "reader_parts");
    }
    EXPECT_EQ(events.Find("partition_candidate", "combined") != nullptr, overlap && fits);
    for (const auto& event : events.events) {
      for (const auto& fact : event.evidence) {
        EXPECT_NE(fact.value, kLow);
        EXPECT_NE(fact.value, kHigh);
      }
    }
  }
}

TEST_F(SharedSubPlansFilteredGroupsTest, TraceExplainsIndependentSumsAndLookupCoverage) {
  const auto lookup = std::make_shared<testing::FakeTable>(packets_->schema(), 20);
  ASSERT_TRUE(catalog_.Register("lookup", lookup).ok());
  const auto query = std::format(
      "SELECT a.n AS x,b.n AS y FROM ({}) a JOIN ({}) b "
      "ON a.slot=b.slot ORDER BY x,y",
      BandSum(4), BandSum(7));
  for (const bool both : {false, true}) {
    lookup->WithStats(0, 1, {.min = 4, .max = both ? 7 : 6, .rows = 20});
    const auto plan = BindSql(query, catalog_);
    ASSERT_TRUE(plan.ok()) << plan.status();
    testing::TraceRecorder events;
    PlannerTrace trace(events);
    trace.Start();
    const auto groups = MaterializableSubPlans(*plan, false, nullptr, &trace);
    trace.Finish(true);
    EXPECT_EQ(std::ranges::any_of(groups, &SharedSubPlan::separate_partition_states), both);
    const auto* states = events.Find("separate_states", "independent_sums");
    ASSERT_NE(states, nullptr);
    EXPECT_EQ(testing::Fact(*states, "fact_rows"), kRows);
    const auto* readers =
        events.Find("reader_parts", both ? "all_readers_possible" : "missing_reader");
    ASSERT_NE(readers, nullptr);
    EXPECT_EQ(testing::Fact(*readers, "lookup"), 1);
    EXPECT_EQ(readers->outcome, both ? TraceOutcome::kApplied : TraceOutcome::kRejected);
  }
}

TEST_F(SharedSubPlansFilteredGroupsTest, TraceExplainsExactPartitionsAndRollupSafety) {
  const auto lookup = std::make_shared<testing::FakeTable>(packets_->schema(), 20);
  lookup->WithStats(0, 0, {.min = 1, .max = 20, .rows = 20})
      .WithStats(0, 1, {.min = 1, .max = 20, .rows = 20});
  ASSERT_TRUE(catalog_.Register("lookup", lookup).ok());
  for (const bool exact : {false, true}) {
    const auto branch = [&](int band) {
      return BandCount(std::format("d.band={}", band), "d.band",
                       exact ? "COUNT(*)" : "SUM(p.voltage)",
                       "packets p JOIN lookup d ON p.slot=d.slot");
    };
    const auto query = std::format(
        "SELECT a.slot,a.n,b.n FROM ({}) a JOIN ({}) b "
        "ON a.slot=b.slot ORDER BY a.slot LIMIT 2",
        branch(4), branch(7));
    const auto bound = BindSql(query, catalog_);
    ASSERT_TRUE(bound.ok()) << bound.status();
    const auto plan = Optimized(*bound);
    testing::TraceRecorder events;
    PlannerTrace trace(events);
    trace.Start();
    const auto groups = MaterializableSubPlans(plan, false, nullptr, &trace);
    trace.Finish(true);
    EXPECT_EQ(std::ranges::any_of(
                  groups, [](const auto& group) { return group.combined_producer != nullptr; }),
              exact);
    EXPECT_NE(events.Find("exact_partitions", exact ? "exact_states" : "unsafe_aggregate"),
              nullptr);
    const auto* rollup = events.Find("rollup");
    ASSERT_NE(rollup, nullptr);
    EXPECT_EQ(rollup->outcome, exact ? TraceOutcome::kApplied : TraceOutcome::kRejected);
  }
}

TEST_F(SharedSubPlansFilteredGroupsTest, OrderedJoinSharesTwoLookupBandsWithIndependentSums) {
  ASSERT_TRUE(
      catalog_.Register("lookup", std::make_shared<testing::FakeTable>(packets_->schema(), 20))
          .ok());
  const auto from =
      std::format(" FROM ({}) AS a JOIN ({}) AS b ON a.slot=b.slot", BandSum(4), BandSum(7));
  const auto sql = "SELECT a.n AS x,b.n AS y" + from;
  const auto bound = BindSql(sql + " ORDER BY x,y LIMIT 3", catalog_);
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto plan = Optimized(*bound);
  const auto groups = MaterializableSubPlans(plan);
  const auto matched = std::ranges::find(groups, true, &SharedSubPlan::separate_partition_states);
  ASSERT_NE(matched, groups.end());
  EXPECT_TRUE(matched->widens_join_build);
  ASSERT_EQ(matched->reader_predicates.size(), 2U);
  EXPECT_EQ(std::get<Int128>(matched->reader_predicates[0].constant.value), 4);
  EXPECT_EQ(std::get<Int128>(matched->reader_predicates[1].constant.value), 7);
  auto projection = std::get<ProjectNode>(*plan.root);
  projection.columns.front().index = projection.columns.back().index;
  const LogicalPlan stale{.root = std::make_shared<LogicalNode>(std::move(projection)),
                          .output = plan.output};
  EXPECT_TRUE(PositionMismatch(stale));
  const auto invalid = MaterializableSubPlans(stale);
  EXPECT_FALSE(std::ranges::any_of(invalid, &SharedSubPlan::separate_partition_states));
  for (const auto& tail : {"", " LIMIT 3", " ORDER BY x", " ORDER BY x,y LIMIT 0"}) {
    EXPECT_TRUE(Combined(sql + tail, false).empty()) << tail;
  }
}

TEST_F(SharedSubPlansFilteredGroupsTest, DeferredLookupSplitsExactlyTwoDoubleSums) {
  const auto lookup = std::make_shared<testing::FakeTable>(packets_->schema(), 20);
  ASSERT_TRUE(catalog_.Register("lookup", lookup).ok());
  const auto pair = std::format("SELECT a.n AS x,b.n AS y FROM ({}) a JOIN ({}) b ON a.slot=b.slot",
                                BandSum(4), BandSum(7));
  const auto groups = Combined(pair + " ORDER BY x,y");
  ASSERT_EQ(groups.size(), 1U);
  EXPECT_TRUE(groups.front().separate_partition_states);
  EXPECT_TRUE(groups.front().widens_join_build);
  const auto third = std::format(" JOIN ({}) c ON b.slot=c.slot", BandSum(8));
  EXPECT_TRUE(Combined(pair + third + " ORDER BY x,y").empty());
  lookup->WithStats(0, 1, {.min = 1, .max = 5, .rows = 20});
  EXPECT_TRUE(Combined(pair + " ORDER BY x,y").empty());
}

TEST_F(SharedSubPlansFilteredGroupsTest, PartialTopNSharesOnlyExactScanLookupGroups) {
  auto lookup = std::make_shared<testing::FakeTable>(packets_->schema(), 20);
  lookup->WithStats(0, 0, {.min = 1, .max = 20, .rows = 20})
      .WithStats(0, 1, {.min = 1, .max = 20, .rows = 20});
  ASSERT_TRUE(catalog_.Register("lookup", lookup).ok());
  struct Case {
    std::string_view from = "packets p JOIN lookup d ON p.slot=d.slot";
    std::string_view predicate = "d.band={}";
    std::string_view output = "p.slot, d.band, COUNT(*) AS n";
    std::string_view keys = "p.slot, d.band";
    bool shares = false;
  };
  for (const auto& c : {
           Case{.shares = true},
           Case{.output = "p.slot, d.band, p.slot AS n"},
           Case{.output = "p.slot, d.band, p.band, COUNT(*) AS n",
                .keys = "p.slot, d.band, p.band"},
           Case{.output = "p.slot, d.band, SUM(p.voltage) AS n"},
           Case{.output = "p.slot, d.band, MIN(p.label) AS n"},
           Case{.from = "packets p LEFT JOIN lookup d ON p.slot=d.slot AND d.band>0",
                .predicate = "p.band={}",
                .output = "p.slot, p.band, COUNT(*) AS n",
                .keys = "p.slot,p.band"},
           Case{.from = "packets p JOIN lookup d ON p.slot IS NOT DISTINCT FROM d.slot"},
           Case{.from = "packets p JOIN lookup d ON p.slot=d.slot AND p.band=d.band"},
           Case{.from = "packets p JOIN lookup d ON p.slot=d.slot AND p.voltage<d.voltage"},
           Case{.predicate = "d.band={} AND p.slot>0"},
           Case{.predicate = "p.band={}",
                .output = "p.slot, p.band, COUNT(*) AS n",
                .keys = "p.slot,p.band"},
           Case{.predicate = "d.band={} AND d.voltage > d.band"},
       }) {
    SCOPED_TRACE(std::format("{} | {} | {}", c.from, c.predicate, c.output));
    const auto branch = [&](int band) {
      return std::format("SELECT {} FROM {} WHERE {} GROUP BY {}", c.output, c.from,
                         std::vformat(c.predicate, std::make_format_args(band)), c.keys);
    };
    const auto bound =
        BindSql(std::format("SELECT a.slot,a.n,b.n FROM ({}) a JOIN ({}) b ON a.slot=b.slot "
                            "ORDER BY a.slot LIMIT 2",
                            branch(4), branch(7)),
                catalog_);
    ASSERT_TRUE(bound.ok()) << bound.status();
    const auto groups = MaterializableSubPlans(Optimized(*bound));
    EXPECT_EQ(std::ranges::any_of(groups,
                                  [](const auto& group) {
                                    return group.combined_producer &&
                                           !group.separate_partition_states;
                                  }),
              c.shares);
  }
}

TEST_F(SharedSubPlansFilteredGroupsTest, EachLookupValueNeedsAPossiblePartForSeparateSums) {
  const auto lookup = std::make_shared<testing::FakeTable>(packets_->schema(), 20);
  ASSERT_TRUE(catalog_.Register("lookup", lookup).ok());
  const auto sql = std::format(
      "SELECT a.n AS x,b.n AS y FROM ({}) a JOIN ({}) b "
      "ON a.slot=b.slot ORDER BY x,y",
      BandSum(4), BandSum(7));
  lookup->WithParts({5, 5, 10})
      .WithStats(0, 1, {.min = 3, .max = 5, .rows = 5})
      .WithStats(1, 1, {.min = 8, .max = 10, .rows = 5});
  EXPECT_EQ(Combined(sql, false).size(), 1U) << "the last part has unknown bounds";
  lookup->WithStats(2, 1, {.null_count = 10, .rows = 10});
  EXPECT_TRUE(Combined(sql, false).empty()) << "the gap between parts excludes 7";
  lookup->WithStats(1, 1, {.min = 7, .max = 10, .rows = 5});
  EXPECT_EQ(Combined(sql, false).size(), 1U) << "the two values can come from different parts";
  lookup->WithStats(0, 1, {.min = 5, .max = 6, .rows = 5});
  EXPECT_TRUE(Combined(sql, false).empty()) << "the first reader has no eligible part";
  lookup->WithStats(0, 1, {.min = 5, .max = 3, .rows = 5});
  EXPECT_EQ(Combined(sql, false).size(), 1U) << "reversed bounds cannot exclude a reader";
}

TEST_F(SharedSubPlansFilteredGroupsTest, SeparateSumsRequireBothReadersForANonemptyResult) {
  ASSERT_TRUE(
      catalog_.Register("lookup", std::make_shared<testing::FakeTable>(packets_->schema(), 20))
          .ok());
  const auto left = BandSum(4);
  const auto right = BandSum(7);
  for (const auto& query :
       {std::format(
            "SELECT a.n AS x,b.n AS y FROM ({}) a LEFT JOIN ({}) b ON a.slot=b.slot ORDER BY x,y",
            left, right),
        std::format("SELECT a.n AS x,b.n AS y FROM ({}) a JOIN ({} UNION ALL {}) b ON "
                    "a.slot=b.slot ORDER BY x,y",
                    left, right, BandSum(8)),
        std::format("SELECT a.n AS x,b.n AS y FROM ({}) a JOIN (SELECT COUNT(*) AS n FROM ({} ) z) "
                    "b ON a.slot=b.n ORDER BY x,y",
                    left, right),
        std::format("SELECT a.n AS x,b.n AS y,c.n AS z FROM ({}) a JOIN ({}) b ON a.slot=b.slot "
                    "JOIN ({}) c ON b.slot=c.slot ORDER BY x,y,z",
                    left, right, BandSum(8))}) {
    EXPECT_TRUE(Combined(query, false).empty()) << query;
  }
}

TEST_F(SharedSubPlansFilteredGroupsTest, PricesTheFinalOrderedOutputBeforeSharingAFactScan) {
  // Each grouped reader fixes the period, even when the lookup has no distinct-count hint.
  ASSERT_TRUE(
      catalog_.Register("lookup", std::make_shared<testing::FakeTable>(packets_->schema(), 100'000))
          .ok());
  ASSERT_TRUE(
      catalog_
          .Register("copies", std::make_shared<testing::FakeTable>(packets_->schema(), 20'000'000))
          .ok());
  const auto pair =
      std::format(" FROM ({}) a JOIN ({}) b ON a.slot=b.slot", BandSum(4), BandSum(7));
  const auto expanded = pair + " JOIN copies c ON a.band_key=c.band";
  const std::string fixed = "SELECT a.n AS x,b.n AS y";
  // Repeated matches in the third table can overflow the final output cap even when the two
  // producer results are tiny. A top-N of the same join still fits.
  EXPECT_TRUE(SharesFactScan(fixed + pair + " ORDER BY x,y"));
  EXPECT_TRUE(SharesFactScan(fixed + pair + " ORDER BY x,y LIMIT 20000000"));
  EXPECT_FALSE(SharesFactScan(fixed + expanded + " ORDER BY x,y"));
  EXPECT_TRUE(SharesFactScan(fixed + expanded + " ORDER BY x,y LIMIT 3"));
  EXPECT_FALSE(SharesFactScan(fixed + expanded + " ORDER BY x,y LIMIT 20000000"));
  const auto text = "SELECT a.n AS x,b.n AS y,c.label AS z" + expanded + " ORDER BY x,y,z";
  EXPECT_FALSE(SharesFactScan(text));
  EXPECT_TRUE(SharesFactScan(text + " LIMIT 3"));
  const auto check_bound = [&](const std::string& sql, std::string_view reason, bool expected) {
    const auto plan = PlanSql(sql, catalog_);
    ASSERT_TRUE(plan.ok()) << plan.status();
    testing::TraceRecorder events;
    PlannerTrace trace(events, {.rule = "ordered_output"});
    trace.Start();
    const auto groups = MaterializableSubPlans(*plan, false, nullptr, &trace);
    trace.Finish(true);
    EXPECT_EQ(std::ranges::any_of(groups, &SharedSubPlan::separate_partition_states), expected);
    const auto* decision = events.Find("ordered_output", reason);
    ASSERT_NE(decision, nullptr) << reason;
    EXPECT_EQ(decision->outcome, expected ? TraceOutcome::kApplied : TraceOutcome::kRejected);
    EXPECT_EQ(testing::Fact(*decision, "byte_cap"), kMaxSharedResultBytes);
    EXPECT_GT(testing::Fact(*decision, "width").value_or(0), 0);
  };
  check_bound(fixed + pair + " ORDER BY x,y", "bound_fits", true);
  check_bound(fixed + expanded + " ORDER BY x,y", "row_budget", false);
  check_bound(text, "unbounded_variable_width", false);
  check_bound(text + " LIMIT 3", "limit_fits", true);
  // The payload of a string constant is known. Count it even for a bounded result.
  const auto literal = std::format("SELECT a.n AS x,b.n AS y,'{}' AS z", std::string(4096, 'a'));
  EXPECT_TRUE(SharesFactScan(literal + expanded + " ORDER BY x,y LIMIT 3"));
  EXPECT_FALSE(SharesFactScan(literal + expanded + " ORDER BY x,y LIMIT 100000"));
}

TEST_F(SharedSubPlansFilteredGroupsTest, SeparateSumsNeedALargeProbeAndOneLookupEquality) {
  ASSERT_TRUE(
      catalog_.Register("lookup", std::make_shared<testing::FakeTable>(packets_->schema(), 20))
          .ok());
  const auto small = std::make_shared<testing::FakeTable>(packets_->schema(), 4'000);
  ASSERT_TRUE(catalog_.Register("small", small).ok());
  const auto count = [&](std::string_view input, std::string_view aggregate, std::string_view key,
                         std::string_view conditions, std::string_view extra_filter) {
    const auto member = [&](int band) {
      return BandCount(std::format("d.band={} {}", band, extra_filter), key, aggregate,
                       std::format("{} p JOIN lookup d ON {}", input, conditions));
    };
    return Combined(std::format("SELECT a.n AS x,b.n AS y FROM ({}) a JOIN ({}) b "
                                "ON a.slot=b.slot ORDER BY x,y",
                                member(4), member(7)),
                    false)
        .size();
  };
  EXPECT_EQ(count("packets", "SUM(p.voltage)", "d.band", "p.slot=d.slot", ""), 1U);
  EXPECT_EQ(count("small", "SUM(p.voltage)", "d.band", "p.slot=d.slot", ""), 0U);
  EXPECT_EQ(count("packets", "MAX(p.voltage)", "d.band", "p.slot=d.slot", ""), 0U);
  EXPECT_EQ(count("packets", "SUM(p.slot)", "d.band", "p.slot=d.slot", ""), 0U);
  EXPECT_EQ(count("packets", "SUM(p.voltage)", "p.band", "p.slot=d.slot", ""), 0U);
  EXPECT_EQ(count("packets", "SUM(p.voltage)", "d.band", "p.slot=d.slot AND p.band=d.band", ""),
            0U);
  EXPECT_EQ(count("packets", "SUM(p.voltage)", "d.band", "p.slot=d.slot", "AND d.slot>4"), 0U);
}

TEST_F(SharedSubPlansFilteredGroupsTest, AConstantJoinKeyDoesNotFixItsProjectPlaceholder) {
  ASSERT_TRUE(
      catalog_.Register("lookup", std::make_shared<testing::FakeTable>(packets_->schema(), 20))
          .ok());
  const auto bound = BindSql(std::format("SELECT a.slot AS k,a.n AS x,b.n AS y FROM ({}) a "
                                         "JOIN ({}) b ON a.slot=b.slot ORDER BY k,x,y",
                                         BandSum(4), BandSum(7)),
                             catalog_);
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto pair = Optimized(*bound);
  const auto* order = FullyOrderedJoin(pair);
  ASSERT_NE(order, nullptr);
  const auto table = std::make_shared<testing::FakeTable>(packets_->schema(), 20'000'000);
  const auto next = std::to_underlying(MaxColumnId(*pair.root)) + 1;
  const BoundColumn input_key{.id = ColumnId{next}, .name = "slot"};
  const BoundColumn group_key{.id = ColumnId{next + 1}, .name = "slot"};
  const ColumnId literal{next + 2};
  const auto scan = std::make_shared<LogicalNode>(
      ScanNode{.table = table, .table_name = "copies", .fields = {0}, .ids = {input_key.id}});
  const auto groups = std::make_shared<LogicalNode>(
      GroupAggregateNode{.input = scan, .keys = {input_key}, .key_ids = {group_key.id}});
  // Only the first output is a literal; its placeholder happens to name the grouped input.
  const auto projected = std::make_shared<LogicalNode>(
      ProjectNode{.input = groups,
                  .columns = {group_key, group_key},
                  .constants = {Constant{.type = LogicalType::kBigInt, .value = Int128{1}}},
                  .ids = {literal, group_key.id}});
  for (const bool join_literal : {false, true}) {
    const BoundColumn key{.index = join_literal ? 0 : 1,
                          .id = join_literal ? literal : group_key.id};
    auto sort = *order;
    sort.input = std::make_shared<LogicalNode>(
        JoinNode{.kind = JoinKind::kInner,
                 .left = order->input,
                 .right = projected,
                 .keys = {JoinKey{.left = sort.keys.front().column, .right = key}}});
    auto output = std::get<ProjectNode>(*pair.root);
    output.input = std::make_shared<LogicalNode>(std::move(sort));
    const LogicalPlan plan{.root = std::make_shared<LogicalNode>(std::move(output)),
                           .output = pair.output};
    ASSERT_FALSE(PositionMismatch(plan)) << Explain(plan);
    EXPECT_EQ(std::ranges::any_of(MaterializableSubPlans(plan),
                                  &SharedSubPlan::separate_partition_states),
              !join_literal)
        << "only joining the actual grouping key proves one match per row";
  }
}

TEST_F(SharedSubPlansFilteredGroupsTest, BoundsFanoutAcrossUnionFilterAndComputedKeys) {
  ASSERT_TRUE(
      catalog_.Register("lookup", std::make_shared<testing::FakeTable>(packets_->schema(), 20))
          .ok());
  const auto pair = std::format(
      "SELECT a.n AS x,b.n AS y FROM ({}) a JOIN ({}) b ON a.slot=b.slot ", BandSum(4), BandSum(7));
  for (const std::optional<int64_t> rows : {std::optional<int64_t>{20}, std::optional<int64_t>{}}) {
    const char* name = rows ? "small_copies" : "unknown_copies";
    ASSERT_TRUE(
        catalog_.Register(name, std::make_shared<testing::FakeTable>(packets_->schema(), rows))
            .ok());
    const auto extra = std::format(
        "JOIN (SELECT slot+1 AS m FROM {} WHERE band>0 UNION ALL "
        "SELECT slot+2 AS m FROM {} WHERE band<0) c ON a.slot=c.m ORDER BY x,y",
        name, name);
    EXPECT_EQ(SharesFactScan(pair + extra), rows.has_value());
    EXPECT_TRUE(SharesFactScan(pair + extra + " LIMIT 10"));
  }
}

TEST_F(SharedSubPlansFilteredGroupsTest, BoundsGroupsWithinTheEstimatorKeyLimit) {
  ASSERT_TRUE(
      catalog_.Register("lookup", std::make_shared<testing::FakeTable>(packets_->schema(), 20))
          .ok());
  constexpr int kFields = static_cast<int>(kMaxPredicateDomainKeys) + 1;
  arrow::FieldVector fields;
  fields.reserve(kFields);
  for (int i = 0; i < kFields; ++i) {
    fields.push_back(arrow::field(std::format("v{}", i), arrow::int64()));
  }
  const auto copies = std::make_shared<testing::FakeTable>(arrow::schema(std::move(fields)), kRows);
  for (int i = 0; i < kFields; ++i) {
    copies->WithStats(0, i, {.min = 1, .max = 1, .rows = kRows});
  }
  ASSERT_TRUE(catalog_.Register("copies", copies).ok());
  const auto pair = std::format(
      "SELECT a.n AS x,b.n AS y FROM ({}) a JOIN ({}) b ON a.slot=b.slot ", BandSum(4), BandSum(7));
  for (const int count : {kFields - 1, kFields}) {
    std::string keys = "v0";
    for (int i = 1; i < count; ++i) {
      keys += std::format(",v{}", i);
    }
    const auto query = std::format(
        "{}JOIN (SELECT v0 FROM copies GROUP BY {}) c ON a.slot=c.v0 ORDER BY x,y", pair, keys);
    EXPECT_EQ(SharesFactScan(query), count < kFields) << query;
    EXPECT_TRUE(SharesFactScan(query + " LIMIT 10"));
  }
}

TEST_F(SharedSubPlansFilteredGroupsTest, IndependentPlanRediscoversAnOverlappingExactAggregate) {
  ASSERT_TRUE(
      catalog_.Register("lookup", std::make_shared<testing::FakeTable>(packets_->schema(), 20))
          .ok());
  // Only a and b are required by every output row. An ordinary plan instead shares b with
  // its identical copy in the union. Simply dropping the combined a/b group would lose it.
  const auto sql = std::format(
      "SELECT a.n AS x,b.n AS y,c.n AS z FROM ({}) a JOIN ({}) b ON a.slot=b.slot "
      "JOIN ({} UNION ALL {}) c ON b.slot=c.slot ORDER BY x,y,z",
      BandSum(4), BandSum(7), BandSum(7), BandSum(9));
  // Inspect the binder's final order before pruning or producer rewrites.
  const auto plan = BindSql(sql, catalog_, {.join_order = JoinOrderSearch::kDPccp});
  ASSERT_TRUE(plan.ok()) << plan.status();
  const auto combined = MaterializableSubPlans(*plan);
  ASSERT_EQ(combined.size(), 1U);
  EXPECT_TRUE(combined.front().separate_partition_states);
  const auto independent = MaterializableIndependentSubPlans(*plan);
  ASSERT_EQ(independent.size(), 1U);
  EXPECT_EQ(independent.front().combined_producer, nullptr);
  EXPECT_EQ(independent.front().members.size(), 2U);

  testing::TraceRecorder events;
  PlannerTrace trace(events);
  trace.Start();
  const auto excluded =
      MaterializableIndependentSubPlans(*plan, combined.front().members, true, &trace);
  trace.Finish(true);
  EXPECT_TRUE(excluded.empty());
  EXPECT_NE(events.Find("collect", "already_selected"), nullptr);
  EXPECT_NE(events.Find("collect", "overlap"), nullptr);
}

TEST_F(SharedSubPlansFilteredGroupsTest, MapsEachReaderToItsOwnOutputKeyAndLiteral) {
  const auto query = BandCount("p.band = 7") + " UNION ALL " + BandCount("p.band = 3") +
                     " UNION ALL " + BandCount("p.band = 5");
  EXPECT_TRUE(Combined(query, /*enabled=*/false).empty());
  const auto groups = Combined(query);
  ASSERT_EQ(groups.size(), 1U);
  const auto& group = groups.front();
  ASSERT_EQ(group.members.size(), 3U);
  ASSERT_EQ(group.reader_predicates.size(), group.members.size());
  const auto& producer = std::get<GroupAggregateNode>(*group.combined_producer);
  const auto* input = std::get_if<FilterNode>(producer.input.get());
  ASSERT_NE(input, nullptr);
  ASSERT_EQ(input->predicates.size(), 1U);
  const auto& combined = input->predicates.front();
  ASSERT_EQ(combined.kind, Predicate::Kind::kIn);
  EXPECT_EQ(combined.column.value_or(BoundColumn{}).id, producer.keys.at(1).id);
  std::vector<std::string> values;
  values.reserve(combined.values.size());
  for (const auto& value : combined.values) {
    values.push_back(ToString(value));
  }
  EXPECT_EQ(values, (std::vector<std::string>{"3", "5", "7"}));
  values.clear();
  for (std::size_t i = 0; i < group.members.size(); ++i) {
    const auto& reader = group.reader_predicates[i];
    ASSERT_TRUE(IsIntegerOrDateEquality(reader));
    const auto& member = std::get<GroupAggregateNode>(*group.members[i]);
    const auto column = reader.column.value_or(BoundColumn{});
    EXPECT_EQ(column.index, 1);
    EXPECT_EQ(column.id, member.key_ids.at(1));
    EXPECT_NE(column.id, member.keys.at(1).id);
    EXPECT_EQ(group.columns.at(i), (std::vector<int>{0, 1, 2}));
    values.push_back(ToString(reader.constant));
  }
  EXPECT_EQ(values, (std::vector<std::string>{"7", "3", "5"}));
}

TEST_F(SharedSubPlansFilteredGroupsTest, BoundsTheCombinedKeysIncludingOneNullableGroup) {
  const auto query = BandCount("p.band = 1") + " UNION ALL " + BandCount("p.band = 2");
  // Two band values and three BIGINT outputs, including validity for each. The additional
  // NULL slot can occur once in each band; no NULL band can pass the combined predicate.
  constexpr int64_t kSlots = kMaxSharedResultBytes / (int64_t{2} * 27);
  packets_->WithStats(0, 0, PartStats{.min = 1, .max = kSlots, .rows = kRows});
  EXPECT_EQ(Combined(query).size(), 1U);
  packets_->WithStats(0, 0, PartStats{.min = 1, .max = kSlots, .null_count = 1, .rows = kRows});
  EXPECT_TRUE(Combined(query).empty());
}

TEST_F(SharedSubPlansFilteredGroupsTest, KeepsTheDateTypeAndOtherFixedKeyForEachAggregate) {
  const auto days = std::make_shared<testing::FakeTable>(
      arrow::schema({arrow::field("slot", arrow::int64()), arrow::field("band", arrow::date32())}),
      kRows);
  days->WithStats(0, 0, PartStats{.min = 1, .max = 10, .rows = kRows});
  ASSERT_TRUE(catalog_.Register("days", days).ok());
  for (const std::string_view aggregate : {"COUNT(p.slot)", "MIN(p.slot)", "MAX(p.slot)"}) {
    SCOPED_TRACE(aggregate);
    const auto query =
        BandCount("p.slot=1 AND p.band=DATE '2025-01-03'", "p.band", aggregate, "days p") +
        " UNION ALL " +
        BandCount("p.slot=1 AND p.band=DATE '2025-01-07'", "p.band", aggregate, "days p");
    const auto groups = Combined(query);
    ASSERT_EQ(groups.size(), 1U);
    const auto& group = groups.front();
    const auto& input =
        std::get<FilterNode>(*std::get<GroupAggregateNode>(*group.combined_producer).input);
    ASSERT_EQ(input.predicates.size(), 2U);
    EXPECT_EQ(ToString(input.predicates[0].constant), "1");
    ASSERT_EQ(input.predicates[1].kind, Predicate::Kind::kIn);
    ASSERT_EQ(input.predicates[1].values.size(), 2U);
    for (const auto& value : input.predicates[1].values) {
      EXPECT_EQ(value.type, LogicalType::kDate);
    }
    ASSERT_EQ(group.reader_predicates.size(), 2U);
    EXPECT_EQ(ToString(group.reader_predicates[0].constant), "DATE '2025-01-03'");
    EXPECT_EQ(ToString(group.reader_predicates[1].constant), "DATE '2025-01-07'");
  }
}

TEST_F(SharedSubPlansFilteredGroupsTest, RequiresEnoughInputToAmortizeACombinedBuild) {
  for (const int64_t rows : {9'999'999, 10'000'000}) {
    const auto source = std::make_shared<testing::FakeTable>(packets_->schema(), rows);
    source->WithStats(0, 0, PartStats{.min = 1, .max = 100, .rows = rows});
    const auto name = std::format("source_{}", rows);
    ASSERT_TRUE(catalog_.Register(name, source).ok());
    const auto from = name + " p";
    const auto query = BandCount("p.band=1", "p.band", "COUNT(*)", from) + " UNION ALL " +
                       BandCount("p.band=2", "p.band", "COUNT(*)", from);
    EXPECT_EQ(Combined(query).size(), rows == 10'000'000 ? 1U : 0U);
  }
}

TEST_F(SharedSubPlansFilteredGroupsTest, RequiresOverlappingPrunedPartsOfADirectScan) {
  constexpr int64_t kPartRows = kRows / 4;
  packets_->WithParts({kPartRows, kPartRows, kPartRows, kPartRows});
  for (int part = 0; part < 4; ++part) {
    packets_->WithStats(part, 0, {.min = 1, .max = 100, .rows = kPartRows});
  }
  packets_->WithStats(0, 1, {.min = 0, .max = 1, .rows = kPartRows})
      .WithStats(1, 1, {.min = 1, .max = 2, .rows = kPartRows})
      .WithStats(2, 1, {.null_count = kPartRows, .rows = kPartRows});
  const auto a = BandCount("p.band=0");
  const auto query = a + " UNION ALL " + BandCount("p.band=2");
  // Missing stats on the last part leave it eligible for both readers.
  EXPECT_EQ(Combined(query).size(), 1U);
  packets_->WithStats(3, 1, {.min = 5, .max = 6, .rows = kPartRows});
  EXPECT_TRUE(Combined(query).empty());
  // Distinct projections keep the two readers from sharing a larger exact subtree first.
  const auto reversed = [](int band) {
    return std::format("SELECT band,slot,COUNT(*) FROM packets WHERE band={} GROUP BY slot,band",
                       band);
  };
  EXPECT_EQ(Combined(query + " UNION ALL " + reversed(0)).size(), 1U);
  const auto absent = BandCount("p.band=8");
  EXPECT_TRUE(Combined(query + " UNION ALL " + absent + " UNION ALL " + reversed(8)).empty());
  packets_->WithStats(3, 1, {.min = 0, .max = 2, .rows = kPartRows});
  EXPECT_EQ(Combined(query).size(), 1U);
}

TEST_F(SharedSubPlansFilteredGroupsTest, DisjointScanPartsCanStillShareLookupWork) {
  packets_->WithParts({kRows / 2, kRows / 2});
  for (int part = 0; part < 2; ++part) {
    packets_->WithStats(part, 0, {.min = 1, .max = 100, .rows = kRows / 2})
        .WithStats(part, 1, {.min = part, .max = part, .rows = kRows / 2});
  }
  const auto member = [](int band) {
    const auto from = std::format("packets p JOIN packets d ON p.slot=d.slot AND d.band={}", band);
    return BandCount("p.slot IS NOT NULL", "d.band", "COUNT(*)", from);
  };
  EXPECT_EQ(Combined(member(0) + " UNION ALL " + member(1)).size(), 1U);
}

TEST_F(SharedSubPlansFilteredGroupsTest, TracksWhichSideOfALookupChanges) {
  // The lookup stays smaller even after the fact table's equality filter.
  const auto lookup = std::make_shared<testing::FakeTable>(packets_->schema(), 100);
  ASSERT_TRUE(catalog_.Register("lookup", lookup).ok());
  for (const std::string_view band : {"p.band", "d.band"}) {
    const auto member = [&](int value) {
      const auto from =
          std::format("packets p JOIN lookup d ON p.slot=d.slot AND {}={}", band, value);
      return BandCount("p.slot IS NOT NULL", band, "COUNT(*)", from);
    };
    const auto groups = Combined(member(0) + " UNION ALL " + member(1));
    ASSERT_EQ(groups.size(), 1U) << band;
    EXPECT_EQ(groups.front().widens_join_build, band == "d.band") << band;
  }
}

TEST_F(SharedSubPlansFilteredGroupsTest, CapsOtherRetainedKeysAtTheirCommonEquality) {
  const auto readings = std::make_shared<testing::FakeTable>(
      arrow::schema({arrow::field("slot", arrow::int64()), arrow::field("band", arrow::int64()),
                     arrow::field("region", arrow::int64())}),
      kRows);
  readings->WithStats(0, 0, {.min = 1, .max = 257, .rows = kRows})
      .WithStats(0, 2, {.min = 0, .max = kRows, .rows = kRows});
  ASSERT_TRUE(catalog_.Register("readings", readings).ok());
  const auto member = [](int band, std::string_view region) {
    return std::format(
        "SELECT slot,band,region,COUNT(*) FROM readings WHERE band={} {} GROUP BY slot,band,region",
        band, region);
  };
  EXPECT_TRUE(Combined(member(0, "") + " UNION ALL " + member(1, "")).empty());
  const auto shared =
      Combined(member(0, "AND region=0") + " UNION ALL " + member(1, "AND region=0"));
  ASSERT_EQ(shared.size(), 1U);  // at most 257 slots x 2 bands x 1 region
  const auto& group = std::get<GroupAggregateNode>(*shared.front().combined_producer);
  const auto& predicates = std::get<FilterNode>(*group.input).predicates;
  ASSERT_EQ(predicates.size(), 2U);
  EXPECT_EQ(predicates[0].kind, Predicate::Kind::kIn);
  EXPECT_TRUE(IsIntegerOrDateEquality(predicates[1]));
  EXPECT_TRUE(
      Combined(member(0, "AND region=0") + " UNION ALL " + member(1, "AND region=1")).empty());
}

TEST_F(SharedSubPlansFilteredGroupsTest, WidensOnlyAnEqualityOnACommonRetainedKey) {
  const auto refuses = [&](const std::string& first, const std::string& second) {
    const auto query = first + " UNION ALL " + second;
    EXPECT_TRUE(Combined(query).empty()) << query;
  };
  refuses(BandCount("p.band = 1 AND p.slot > 2"), BandCount("p.band = 2 AND p.slot > 3"));
  refuses(BandCount("p.band >= 1"), BandCount("p.band >= 2"));
  refuses(BandCount("p.band = 1", "p.band+1"), BandCount("p.band = 2", "p.band+1"));
  refuses(BandCount("p.band = 1", "p.band", "SUM(p.voltage)"),
          BandCount("p.band = 2", "p.band", "SUM(p.voltage)"));
  for (const std::string_view aggregate : {"MIN(p.label)", "COUNT(DISTINCT p.slot)"}) {
    refuses(BandCount("p.band=1", "p.band", aggregate), BandCount("p.band=2", "p.band", aggregate));
  }
  for (const std::string_view join : {"JOIN", "LEFT JOIN"}) {
    // An unmatched row still forms a NULL band in the outer query, outside either equality.
    const auto branch = [join](int band) {
      const auto from =
          std::format("packets p {} packets d ON p.slot=d.slot AND d.band={}", join, band);
      return BandCount("p.slot IS NOT NULL", "d.band", "COUNT(*)", from);
    };
    const auto query = branch(1) + " UNION ALL " + branch(2);
    EXPECT_EQ(Combined(query).size(), join == "JOIN" ? 1U : 0U) << query;
  }
  constexpr std::string_view kTwoJoins =
      "packets p JOIN packets d ON p.slot=d.slot JOIN packets e ON d.slot=e.slot";
  refuses(BandCount("d.band=1", "d.band", "COUNT(*)", kTwoJoins),
          BandCount("d.band=2", "d.band", "COUNT(*)", kTwoJoins));
}

TEST_F(SharedSubPlansFilteredGroupsTest, RequiresBoundedRawGroupingKeysForEveryMember) {
  // The band equality is a retained raw key in every pair. The remaining key must also have a
  // bounded width and a source table, and there is a bound on the number of keys to cost.
  for (const std::string_view other :
       {"p.voltage", "p.label", "p.slot+1",
        "p.slot, p.slot+1, p.slot+2, p.slot+3, p.slot+4, p.slot+5, p.slot+6, p.slot+7"}) {
    const auto branch = [other](int band) {
      return std::format(
          "SELECT p.band, COUNT(*) AS n FROM packets p WHERE p.band={} "
          "GROUP BY p.band, {}",
          band, other);
    };
    EXPECT_TRUE(Combined(branch(1) + " UNION ALL " + branch(2)).empty()) << other;
  }
  const auto nested = [](int band) {
    return std::format(
        "SELECT q.band, COUNT(*) FROM (SELECT p.band, p.slot, COUNT(*) AS n "
        "FROM packets p GROUP BY p.band,p.slot) AS q WHERE q.band={} "
        "GROUP BY q.band",
        band);
  };
  EXPECT_TRUE(Combined(nested(1) + " UNION ALL " + nested(2)).empty());
}

TEST_F(SharedSubPlansFilteredGroupsTest, UsesPerPartCountsForTheUnrestrictedKey) {
  packets_->WithParts({kRows / 2, kRows / 2});
  for (int part = 0; part < 2; ++part) {
    // The limited key's full domain and the disjoint slot domains together exceed the cap.
    packets_->WithDistinctCount(part, 0, 1'500'000).WithDistinctCount(part, 1, 2'000'000);
  }
  const auto query = BandCount("p.band=1") + " UNION ALL " + BandCount("p.band=2");
  EXPECT_EQ(Combined(query).size(), 1U);
  for (int part = 0; part < 2; ++part) {
    packets_->WithDistinctCount(part, 0, 4'000'000);
  }
  EXPECT_TRUE(Combined(query).empty());
}

TEST_F(SharedSubPlansFilteredGroupsTest, BoundsTheNumberOfDistinctBands) {
  auto query = BandCount("p.band = 1");
  for (int band = 2; band <= 9; ++band) {
    query += " UNION ALL " + BandCount(std::format("p.band = {}", band));
  }
  const auto nine = Combined(query);
  ASSERT_EQ(nine.size(), 1U);
  EXPECT_EQ(nine.front().members.size(), 9U);
  EXPECT_TRUE(Combined(query + " UNION ALL " + BandCount("p.band = 10")).empty());
}

TEST(SharedSubPlansTest, CostsTheJointDomainOfFilteredGroupingKeys) {
  constexpr int64_t kTickets = kMaxSharedResultBytes / (int64_t{5} * 36);
  auto readings =
      std::make_shared<testing::FakeTable>(arrow::schema({arrow::field("ticket", arrow::int64()),
                                                          arrow::field("sensor", arrow::int64())}),
                                           2'000'000'000);
  readings->WithStats(0, 0, PartStats{.min = 1, .max = kTickets, .rows = 2'000'000'000});
  auto sensors = std::make_shared<testing::FakeTable>(
      arrow::schema({arrow::field("id", arrow::int64()), arrow::field("band", arrow::int64()),
                     arrow::field("slot", arrow::int64())}),
      1000);
  sensors->WithStats(0, 0, PartStats{.min = 1, .max = 1000, .rows = 1000})
      .WithStats(0, 1, PartStats{.min = 1, .max = 100, .rows = 1000});
  Catalog catalog;
  ASSERT_TRUE(catalog.Register("readings", readings).ok());
  ASSERT_TRUE(catalog.Register("sensors", sensors).ok());

  // One band admits any of four slots; another admits only one. Five pairs fit the cap
  // with 32 bytes of values and four bytes reserved for validity per group.
  // A sixth pair or one more ticket pushes the result past the admission limit.
  constexpr std::string_view kFivePairs = "d.band = 2 OR (d.band = 4 AND d.slot = 3)";
  constexpr std::string_view kInner = "readings AS r JOIN sensors AS d ON r.sensor = d.id";
  const auto expect_sharing = [&](std::string_view from, std::string_view filter,
                                  int64_t null_slots, bool expected) {
    SCOPED_TRACE(std::format("{} with filter={}, NULL slots={}", from, filter, null_slots));
    sensors->WithStats(0, 2, PartStats{.min = 1, .max = 4, .null_count = null_slots, .rows = 1000});
    const auto bound = BindSql(
        std::format("WITH g AS (SELECT r.ticket, d.band, d.slot, COUNT(*) AS n FROM {} AND ({}) "
                    "GROUP BY r.ticket, d.band, d.slot) "
                    "SELECT a.ticket, a.band, a.slot, a.n, b.n, c.n FROM g AS a "
                    "JOIN g AS b ON a.ticket = b.ticket JOIN g AS c ON a.ticket = c.ticket",
                    from, filter),
        catalog);
    ASSERT_TRUE(bound.ok()) << bound.status().ToString();
    const auto groups = SharedSubPlans(*bound);
    ASSERT_EQ(groups.size(), 1U) << Explain(*bound);
    ASSERT_EQ(groups.front().members.size(), 3U);
    int exhausted = 0;
    EXPECT_FALSE(WorthSharing(groups.front(), exhausted))
        << "the original group estimate exceeds the byte cap";
    EXPECT_EQ(WorthSharing(groups.front()), expected) << Explain(*bound);
  };
  expect_sharing(kInner, kFivePairs, 0, true);
  expect_sharing(kInner, kFivePairs, 1, false);  // NULL in the first arm admits a sixth pair.
  expect_sharing(kInner, "d.band = 2 OR d.slot = 3", 0, false);  // Every band can match.
  expect_sharing("readings AS r LEFT JOIN sensors AS d ON r.sensor = d.id", kFivePairs, 0, false);
  // Padding on a sibling branch can similarly add a NULL ticket.
  expect_sharing(
      "sensors AS p LEFT JOIN readings AS r ON p.id = r.sensor "
      "JOIN sensors AS d ON p.id = d.id",
      kFivePairs, 0, false);
  readings->WithStats(
      0, 0, PartStats{.min = 1, .max = kTickets, .null_count = 10, .rows = 2'000'000'000});
  expect_sharing(kInner, kFivePairs, 0, false);
}

TEST(SharedSubPlansTest, RequiresATableWideBoundForKeysOutsideTheFilter) {
  constexpr int64_t kPartRows = 1'000'000;
  constexpr int kParts = 20;
  auto tickets = std::make_shared<testing::FakeTable>(
      arrow::schema({arrow::field("id", arrow::int64()), arrow::field("label", arrow::int64()),
                     arrow::field("region", arrow::int64())}),
      kPartRows * kParts);
  tickets->WithParts(std::vector<int64_t>(kParts, kPartRows));
  for (int part = 0; part < kParts; ++part) {
    // The twenty parts may have disjoint IDs.
    tickets->WithDistinctCount(part, 0, kPartRows).WithDistinctCount(part, 2, 1);
  }
  auto labels = std::make_shared<testing::FakeTable>(
      arrow::schema({arrow::field("id", arrow::int64()), arrow::field("band", arrow::int64())}),
      20'000'000);
  labels->WithStats(0, 1, PartStats{.min = 1, .max = 100, .rows = 20'000'000});
  Catalog catalog;
  ASSERT_TRUE(catalog.Register("tickets", tickets).ok());
  ASSERT_TRUE(catalog.Register("labels", labels).ok());
  const auto bound = BindSql(
      "WITH g AS (SELECT t.id, t.region, d.band, COUNT(*) AS n FROM tickets t JOIN labels d "
      "ON t.label = d.id AND d.band = 1 GROUP BY t.id, t.region, d.band) "
      "SELECT a.id, a.region, a.band, a.n, b.n FROM g a JOIN g b ON a.id = b.id",
      catalog);
  ASSERT_TRUE(bound.ok()) << bound.status().ToString();
  const auto groups = SharedSubPlans(*bound);
  ASSERT_EQ(groups.size(), 1U);
  int exhausted = 0;
  ASSERT_FALSE(WorthSharing(groups.front(), exhausted)) << "the initial estimate exceeds the cap";
  EXPECT_FALSE(WorthSharing(groups.front()));
  // Each part now contributes at most (150,000 + NULL) IDs times (one region + NULL).
  // Both keys come from the same row, so there are twenty sets of tuples.
  for (int part = 0; part < kParts; ++part) {
    tickets->WithDistinctCount(part, 0, 150'000);
  }
  EXPECT_FALSE(WorthSharing(groups.front(), exhausted));
  EXPECT_TRUE(WorthSharing(groups.front()));
}

TEST(SharedSubPlansTest, ReservesValidityBytesForNullableAggregateResults) {
  constexpr int64_t kRows = 100'000'000;
  constexpr int64_t kGroups = kMaxSharedResultBytes / 32;
  auto table = std::make_shared<testing::FakeTable>(
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("band", arrow::int64()),
                     arrow::field("v", arrow::int64())}),
      kRows);
  table->WithStats(0, 1, PartStats{.min = 1, .max = 100, .rows = kRows})
      .WithStats(0, 2, PartStats{.min = 1, .max = 10, .null_count = kRows / 2, .rows = kRows});
  Catalog catalog;
  ASSERT_TRUE(catalog.Register("t", table).ok());
  const auto bound = BindSql(
      "WITH g AS (SELECT k, band, MIN(v) AS lo, MAX(v) AS hi FROM t WHERE band = 1 "
      "GROUP BY k, band) SELECT a.k, a.band, a.lo, a.hi, b.lo FROM g a JOIN g b ON a.k = b.k",
      catalog);
  ASSERT_TRUE(bound.ok()) << bound.status().ToString();
  const auto groups = SharedSubPlans(*bound);
  ASSERT_EQ(groups.size(), 1U);
  // The four BIGINT value buffers alone can fill the cap. A group with only NULL v values
  // and another with a value require validity bitmaps for MIN and MAX.
  table->WithStats(0, 0, PartStats{.min = 1, .max = kGroups, .rows = kRows});
  EXPECT_FALSE(WorthSharing(groups.front()));
  table->WithStats(0, 0, PartStats{.min = 1, .max = kGroups / 2, .rows = kRows});
  int exhausted = 0;
  EXPECT_FALSE(WorthSharing(groups.front(), exhausted));
  EXPECT_TRUE(WorthSharing(groups.front())) << "the smaller filtered result fits with validity";
  testing::TraceRecorder sink;
  PlannerTrace trace(sink);
  trace.Start();
  int remaining = kSharingEstimateBudget;
  EXPECT_FALSE(WorthSharing(groups.front(), exhausted, &trace));
  EXPECT_TRUE(WorthSharing(groups.front(), remaining, &trace));
  trace.Finish(true);
  EXPECT_NE(sink.Find("bounds", "budget_exhausted"), nullptr);
  const auto* filtered = sink.Find("bounds", "filtered_groups");
  ASSERT_NE(filtered, nullptr);
  EXPECT_EQ(testing::Fact(*filtered, "max_groups"), kGroups);
  EXPECT_EQ(testing::Fact(*filtered, "refined_max_groups"), kMaxSharedResultBytes / 36);
}

TEST(SharedSubPlansTest, RequiresTheWholeDisjunctionWithinThePlanningBudget) {
  const auto catalog = MakeCatalog();
  for (const bool restrict_both_arms : {false, true}) {
    const std::string query =
        "SELECT i64 FROM t WHERE i64 = 17 OR " +
        std::string(restrict_both_arms ? "(i32 IS NULL AND i64 IN (26, 27))" : "i32 IS NULL");
    const auto bound = BindSql(query, catalog);
    ASSERT_TRUE(bound.ok()) << bound.status().ToString();
    const auto* project = std::get_if<ProjectNode>(bound->root.get());
    ASSERT_NE(project, nullptr) << Explain(*bound);
    const auto* filter = std::get_if<FilterNode>(project->input.get());
    ASSERT_NE(filter, nullptr) << Explain(*bound);
    const std::vector keys{
        PredicateDomainKey{.id = project->columns.front().id, .max_values = std::nullopt}};
    testing::TraceRecorder sink;
    PlannerTrace trace(sink);
    trace.Start();
    int budget = 2;
    EXPECT_EQ(PredicateTupleBound(*filter, keys, budget, &trace), std::nullopt);
    EXPECT_NE(sink.Find("domain_bound", "budget_exhausted"), nullptr);
    EXPECT_EQ(budget, 0);
    budget = kPredicateDomainNodeBudget;
    EXPECT_EQ(PredicateTupleBound(*filter, keys, budget, &trace),
              restrict_both_arms ? std::optional<int64_t>(3) : std::nullopt)
        << Explain(*bound);
    trace.Finish(true);
    EXPECT_NE(sink.Find("domain_bound", restrict_both_arms ? "tighter_bound" : "no_reduction"),
              nullptr);
    EXPECT_NE(sink.Find("domain_key", "restricted"), nullptr);
    EXPECT_NE(sink.Find("domain_combine", "union_of_arms"), nullptr);
  }
}

// A bare repeated scan is reported. Whether it is worth materialising is the cost gate's question,
// and the cost gate is E2's: a pass that reports must not also decide.
TEST(SharedSubPlansTest, ReportsABareRepeatedScan) {
  EXPECT_EQ(Groups("SELECT COUNT(*) FROM t AS a, t AS b WHERE a.i64 = b.i64"),
            (std::vector<std::string>{"Scan 2x1"}));
}

TEST(SharedSubPlansTest, FindsNothingWhereNothingRepeats) {
  EXPECT_TRUE(Groups("SELECT i64 FROM t WHERE i32 > 0").empty());
  EXPECT_TRUE(Groups("SELECT COUNT(*) FROM t").empty());
  EXPECT_TRUE(SharedSubPlans(LogicalPlan{}).empty()) << "and no root at all";
}

LogicalNodePtr Node(LogicalNode node) {
  return std::make_shared<const LogicalNode>(std::move(node));
}

class MembershipBuildTest : public ::testing::Test {
 protected:
  std::shared_ptr<Table> table_ = std::make_shared<testing::FakeTable>(
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())}), 12);

  LogicalNodePtr Scan(std::uint32_t id) const {
    return Node(
        ScanNode{.table = table_, .fields = {0, 1}, .ids = {ColumnId{id}, ColumnId{id + 1}}});
  }

  JoinNode semi_{.kind = JoinKind::kSemi,
                 .left = Scan(1),
                 .right = Scan(20),
                 .keys = {{.left = {.id = ColumnId{1}}, .right = {.id = ColumnId{20}}}},
                 .outer_key_restriction = JoinNode::Restriction::kSafe};
  GroupAggregateNode group_{
      .keys = {{.id = ColumnId{1}}}, .key_ids = {ColumnId{3}}, .aggregates = {{.id = ColumnId{4}}}};
  JoinNode parent_{.left = Scan(10),
                   .keys = {{.left = {.id = ColumnId{10}}, .right = {.id = ColumnId{3}}}},
                   .build = BuildSide::kLeft};

  bool Matches(const LogicalNodePtr& outer, const LogicalNodePtr& clone) const {
    auto semi = semi_;
    semi.right = clone;
    auto group = group_;
    group.input = Node(std::move(semi));
    auto parent = parent_;
    parent.left = outer;
    parent.right = Node(std::move(group));
    if (parent.build == BuildSide::kRight) {
      std::swap(parent.left, parent.right);
      std::swap(parent.keys.front().left, parent.keys.front().right);
    }
    return CanReuseMembershipBuild(parent);
  }

  bool Matches() const { return Matches(parent_.left, semi_.right); }
};

TEST_F(MembershipBuildTest, PreservedBuildRequiresAnExactRestrictionAndPlainCounts) {
  parent_.kind = JoinKind::kLeft;
  EXPECT_FALSE(Matches());
  semi_.outer_key_restriction = JoinNode::Restriction::kExact;
  EXPECT_TRUE(Matches());
  group_.aggregates.push_back({.kind = AggKind::kCount,
                               .arg = BoundColumn{.index = 1, .id = ColumnId{2}},
                               .id = ColumnId{5}});
  EXPECT_TRUE(Matches());
  parent_.build = BuildSide::kRight;
  EXPECT_FALSE(Matches());
  parent_.build = BuildSide::kLeft;
  parent_.kind = JoinKind::kInner;
  EXPECT_FALSE(Matches());
  parent_.kind = JoinKind::kLeft;
  group_.aggregates.back().kind = AggKind::kMin;
  EXPECT_FALSE(Matches());
  group_.aggregates.clear();
  EXPECT_FALSE(Matches());
}

TEST_F(MembershipBuildTest, RequiresAnExactKeyAcrossTheJoinAndGroup) {
  parent_.build = BuildSide::kRight;
  ASSERT_TRUE(Matches());
  const auto original = semi_;
  semi_.build = BuildSide::kLeft;
  EXPECT_FALSE(Matches());
  semi_ = original;
  semi_.keys.front().right.index = 1;  // A stale position, then a different field at that position.
  EXPECT_FALSE(Matches());
  semi_.keys.front().right.id = ColumnId{21};
  EXPECT_FALSE(Matches());
  semi_.keys.front().right.id = kNoColumnId;
  EXPECT_FALSE(Matches());
  semi_ = original;
  semi_.keys.front().left = {.index = 1, .id = ColumnId{2}};
  EXPECT_FALSE(Matches());
  semi_.keys.front().right.type = LogicalType::kInteger;
  EXPECT_FALSE(Matches());
  semi_.keys.front().left = {.id = ColumnId{1}, .type = LogicalType::kInteger};
  EXPECT_FALSE(Matches());
  semi_ = original;
  parent_.keys.front().right.id = ColumnId{4};  // The aggregate result.
  EXPECT_FALSE(Matches());
  parent_.keys.front().right.id = ColumnId{3};
  group_.keys.front().type = LogicalType::kInteger;
  EXPECT_FALSE(Matches());
}

TEST_F(MembershipBuildTest, KeepsUnsupportedGroupsAndJoinsIndependent) {
  const auto group = group_;
  group_.keys.clear();
  EXPECT_FALSE(Matches());
  group_ = group;
  group_.key_ids.clear();
  EXPECT_FALSE(Matches());
  group_ = group;
  group_.aggregates.front().kind = AggKind::kCountDistinct;
  EXPECT_FALSE(Matches());
  group_ = group;
  const auto parent = parent_;
  parent_.build_row_limit = 10;
  EXPECT_FALSE(Matches());
  parent_ = parent;
  parent_.probe_row_filter = std::make_shared<ProbeRowFilterBinding>();
  EXPECT_FALSE(Matches());
  parent_ = parent;
  parent_.keys.push_back(
      {.left = {.index = 1, .id = ColumnId{11}}, .right = {.index = 1, .id = ColumnId{4}}});
  EXPECT_FALSE(Matches());
  parent_ = parent;
  parent_.residual.push_back(std::make_shared<Expr>());
  EXPECT_FALSE(Matches());
}

TEST_F(MembershipBuildTest, MatchesAliasesAndScanFieldsByOrigin) {
  const auto project = [](LogicalNodePtr input) {
    return Node(ProjectNode{
        .input = std::move(input), .columns = {{.id = ColumnId{12}}}, .ids = {ColumnId{10}}});
  };
  const auto narrow = Node(ScanNode{.table = table_, .fields = {0}, .ids = {ColumnId{12}}});
  const auto copy = Node(ScanNode{.table = table_, .fields = {0}, .ids = {ColumnId{20}}});
  EXPECT_TRUE(Matches(project(narrow), copy));
  EXPECT_FALSE(Matches(project(narrow), Scan(20)));  // The copy also reads the payload.
  EXPECT_FALSE(Matches(Scan(10), Node(LimitNode{.input = copy})));
  EXPECT_FALSE(Matches(Node(LimitNode{.input = Scan(10)}), copy));
  auto absent = std::get<ScanNode>(*narrow);
  absent.table.reset();
  EXPECT_FALSE(Matches(project(Node(absent)), copy));
}

TEST_F(MembershipBuildTest, ChecksBothInputsOfEveryInnerJoin) {
  const auto join = [&](std::uint32_t id) {
    return JoinNode{.left = Scan(id),
                    .right = Scan(id + 2),
                    .keys = {{.left = {.id = ColumnId{id}}, .right = {.id = ColumnId{id + 2}}}}};
  };
  const auto outer = Node(join(10));
  const auto copy = Node(join(20));
  EXPECT_TRUE(Matches(outer, copy));
  EXPECT_FALSE(Matches(outer, Scan(20)));
  for (const bool change_outer : {false, true}) {
    auto changed = join(change_outer ? 10U : 20U);
    const auto matches = [&] {
      return change_outer ? Matches(Node(changed), copy) : Matches(outer, Node(changed));
    };
    changed.kind = JoinKind::kLeft;
    EXPECT_FALSE(matches());
    changed.kind = JoinKind::kInner;
    changed.keys.front().null_equal = true;
    EXPECT_FALSE(matches());
  }
  auto changed = join(20);
  changed.build = BuildSide::kLeft;
  EXPECT_FALSE(Matches(outer, Node(changed)));
  changed = join(20);
  changed.keys.front().right = {.index = 1, .id = ColumnId{23}};
  EXPECT_FALSE(Matches(outer, Node(changed)));
  changed.left = Node(LimitNode{.input = Scan(20)});
  EXPECT_FALSE(Matches(outer, Node(changed)));
}

TEST_F(MembershipBuildTest, RequiresMatchingTotalFiltersOnBothBuilds) {
  using Kind = Predicate::Kind;
  const auto filtered = [&](std::uint32_t id, const Predicate& p) {
    return Node(FilterNode{.input = Scan(id), .predicates = {p}});
  };
  const auto matches = [&](const Predicate& a, const Predicate& b) {
    return Matches(filtered(10, a), filtered(20, b));
  };
  const BoundColumn key{.id = ColumnId{10}};
  const BoundColumn copy{.id = ColumnId{20}};
  const BoundColumn value{.index = 1, .id = ColumnId{11}};
  const BoundColumn other{.index = 1, .id = ColumnId{21}};
  const Predicate a{.kind = Kind::kCompareColumns, .column = key, .other = value};
  const Predicate b{.kind = Kind::kCompareColumns, .column = copy, .other = other};
  EXPECT_TRUE(matches(a, b));
  EXPECT_FALSE(Matches(filtered(10, a), Scan(20)));
  EXPECT_FALSE(matches(a, {.kind = Kind::kCompareColumns, .column = other, .other = other}));
  EXPECT_FALSE(matches(a, {.kind = Kind::kCompareColumns, .column = copy, .other = copy}));
  EXPECT_FALSE(matches(
      a, {.kind = Kind::kCompareColumns, .column = copy, .other = other, .op = CompareOp::kLt}));
  EXPECT_FALSE(matches(a, {.kind = Kind::kIsDistinct, .column = copy, .other = other}));

  // A mixed-type comparison on either side lacks the proof that it can be skipped.
  const auto mixed = [](Predicate predicate, BoundColumn rhs) {
    rhs.type = LogicalType::kDouble;
    predicate.other = rhs;
    return predicate;
  };
  EXPECT_FALSE(matches(mixed(a, value), b));
  EXPECT_FALSE(matches(a, mixed(b, other)));

  // A folded false predicate can retain the column it was folded from.
  EXPECT_FALSE(matches({.kind = Kind::kFalse, .column = value}, {.kind = Kind::kFalse}));
  EXPECT_FALSE(matches({.kind = Kind::kFalse}, {.kind = Kind::kFalse, .column = other}));
  auto wrong_type = other;
  wrong_type.type = LogicalType::kInteger;
  EXPECT_FALSE(matches({.kind = Kind::kIsNull, .column = value},
                       {.kind = Kind::kIsNull, .column = wrong_type}));

  const Constant one{.value = Int128{1}};
  const Constant two{.value = Int128{2}};
  const Predicate list{.kind = Kind::kIn, .column = value, .values = {one, two}};
  EXPECT_TRUE(matches(list, {.kind = Kind::kIn, .column = other, .values = {one, two}}));
  EXPECT_FALSE(matches(list, {.kind = Kind::kIn, .column = other, .values = {one, one}}));

  // A decimal comparison in DOUBLE can round differently from an exact comparison.
  auto x = value;
  auto y = other;
  x.type = y.type = LogicalType::Decimal(18, 0);
  const Constant exact{.type = x.type, .value = Int128{9007199254740993}};
  const Constant rounded{.type = LogicalType::kDouble, .value = 9007199254740992.0};
  EXPECT_FALSE(matches({.column = x, .constant = exact}, {.column = y, .constant = rounded}));
}

class GroupedBuildTest : public ::testing::Test {
 protected:
  std::shared_ptr<Table> table_ = std::make_shared<testing::FakeTable>(
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64()),
                     arrow::field("x", arrow::int64())}),
      12);
  JoinNode lookup_{
      .left = Node(ScanNode{.table = table_, .fields = {0, 1}, .ids = {ColumnId{1}, ColumnId{2}}}),
      .right = Node(ScanNode{.table = table_, .fields = {0, 2}, .ids = {ColumnId{3}, ColumnId{4}}}),
      .keys = {{.left = {.id = ColumnId{1}}, .right = {.id = ColumnId{3}}}}};
  GroupAggregateNode group_{
      .input = Node(ScanNode{.table = table_, .fields = {1, 0}, .ids = {ColumnId{5}, ColumnId{6}}}),
      .keys = {{.index = 1, .id = ColumnId{6}}},
      .key_ids = {ColumnId{7}},
      .aggregates = {{.kind = AggKind::kAvg,
                      .arg = BoundColumn{.id = ColumnId{5}},
                      .type = LogicalType::kDouble,
                      .id = ColumnId{8}}}};
  JoinNode parent_{.keys = {{.left = {.id = ColumnId{1}}, .right = {.id = ColumnId{7}}}},
                   .build = BuildSide::kLeft};
  std::vector<AggregateCall> scalar_{{.kind = AggKind::kCountStar}};

  std::optional<std::vector<int>> Columns(const LogicalNodePtr& probe = nullptr) const {
    auto parent = parent_;
    parent.left = Node(lookup_);
    parent.right = probe ? probe : Node(group_);
    if (parent.build == BuildSide::kRight) {
      std::swap(parent.left, parent.right);
      std::swap(parent.keys.front().left, parent.keys.front().right);
    }
    return GroupedBuildColumns(parent, scalar_);
  }
};

TEST_F(GroupedBuildTest, OnlyReordersGroupsBelowAnOrderIndependentScalarAggregate) {
  scalar_.push_back({.kind = AggKind::kSum, .arg = BoundColumn{.type = LogicalType::kDouble}});
  EXPECT_FALSE(Columns());
  scalar_.clear();
  EXPECT_FALSE(Columns());
}

TEST_F(GroupedBuildTest, MapsTheGroupedScanByFieldAndUsesEitherRetainedKey) {
  EXPECT_EQ(Columns(), (std::vector<int>{1, 0}));
  parent_.build = BuildSide::kRight;
  parent_.keys.front().left = {.index = 2, .id = ColumnId{3}};
  EXPECT_EQ(Columns(), (std::vector<int>{1, 2}));
  parent_.keys.front().left = {.index = 1, .id = ColumnId{2}};
  EXPECT_FALSE(Columns());
}

TEST_F(GroupedBuildTest, RejectsStringExtremaAcrossRebatchedGroups) {
  const auto strings = std::make_shared<testing::FakeTable>(
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("s", arrow::binary())}), 12);
  lookup_.left =
      Node(ScanNode{.table = strings, .fields = {0, 1}, .ids = {ColumnId{1}, ColumnId{2}}});
  group_.input =
      Node(ScanNode{.table = strings, .fields = {1, 0}, .ids = {ColumnId{5}, ColumnId{6}}});
  for (const auto kind : {AggKind::kMin, AggKind::kMax}) {
    group_.aggregates.front() = {
        .kind = kind,
        .arg = BoundColumn{.id = ColumnId{5}, .type = LogicalType::kVarchar},
        .type = LogicalType::kVarchar,
        .id = ColumnId{8}};
    EXPECT_FALSE(Columns()) << ToString(kind);
  }
}

TEST_F(GroupedBuildTest, RejectsComputedStringsEvenInsideFixedWidthResults) {
  // Both CASE and strlen(CASE ...) materialize a string array for the new batch.
  const auto key = std::make_shared<Expr>(Expr{.node = ColumnExpr{.id = ColumnId{7}}});
  const auto positive = std::make_shared<Expr>(
      Expr{.node = PredicateExpr{.predicate = {.column = BoundColumn{},
                                               .op = CompareOp::kGt,
                                               .constant = {.value = Int128{0}}},
                                 .operands = {key}},
           .type = LogicalType::kBoolean});
  const Constant label{.type = LogicalType::kVarchar, .value = std::string("positive")};
  const auto text =
      std::make_shared<Expr>(Expr{.node = ConstantExpr{.value = label}, .type = label.type});
  const auto conditional = std::make_shared<Expr>(
      Expr{.node = CaseExpr{.whens = {positive}, .thens = {text}}, .type = label.type});
  ComputeNode compute{.input = Node(group_), .exprs = {conditional}, .ids = {ColumnId{9}}};
  EXPECT_FALSE(Columns(Node(compute)));
  compute.exprs.front() = std::make_shared<Expr>(
      Expr{.node = FunctionExpr{.function = Function::kStrlen, .args = {conditional}}});
  EXPECT_FALSE(Columns(Node(compute)));
}

TEST_F(GroupedBuildTest, FollowsAliasesAcrossOnlyTotalComputations) {
  const auto value = std::make_shared<Expr>(
      Expr{.node = ColumnExpr{.index = 1, .id = ColumnId{8}}, .type = LogicalType::kDouble});
  ComputeNode compute{
      .input = Node(group_),
      .exprs = {std::make_shared<Expr>(
          Expr{.node = ArithExpr{.op = ArithOp::kMultiply, .left = value, .right = value},
               .type = LogicalType::kDouble})},
      .ids = {ColumnId{9}}};
  ProjectNode project{.input = Node(compute),
                      .columns = {{.index = 2, .id = ColumnId{9}, .type = LogicalType::kDouble},
                                  {.id = ColumnId{7}}},
                      .ids = {ColumnId{10}, ColumnId{11}}};
  parent_.keys.front().right = {.index = 1, .id = ColumnId{11}};
  EXPECT_EQ(Columns(Node(project)), (std::vector<int>{1, 0}));
  compute.exprs.front() = std::make_shared<Expr>(Expr{.node = CastExpr{.operand = value}});
  project.input = Node(compute);
  project.columns.front().type = LogicalType::kBigInt;
  EXPECT_FALSE(Columns(Node(project)));
  parent_.keys.front().right = {.index = 2, .id = ColumnId{9}};
  compute.exprs.front() = std::make_shared<Expr>(Expr{.node = ColumnExpr{.id = ColumnId{7}}});
  EXPECT_FALSE(Columns(Node(compute)));
}

TEST_F(GroupedBuildTest, RequiresTheSameBareScanAndTheSameGroupKey) {
  auto scan = std::get<ScanNode>(*group_.input);
  scan.fields.front() = 2;  // Available on the other side of the self join only.
  group_.input = Node(scan);
  EXPECT_FALSE(Columns());
  scan.fields = {0, 1};
  group_.input = Node(scan);
  EXPECT_FALSE(Columns());
  scan.fields = {1, 0};
  scan.table = std::make_shared<testing::FakeTable>(table_->schema(), 12);
  group_.input = Node(scan);
  EXPECT_FALSE(Columns());
  scan.table = table_;
  group_.input = Node(FilterNode{.input = Node(scan)});
  EXPECT_FALSE(Columns());
  group_.input = Node(scan);
  lookup_.left = Node(FilterNode{.input = lookup_.left});
  EXPECT_FALSE(Columns());
}

TEST_F(GroupedBuildTest, RejectsStalePositionsAndAmbiguousIds) {
  group_.keys.front().index = 0;
  EXPECT_FALSE(Columns());
  group_.keys.front().index = 1;
  group_.aggregates.front().id = ColumnId{2};
  EXPECT_FALSE(Columns());
}

TEST_F(GroupedBuildTest, RejectsUnsafeAggregatesAndNonLookupJoins) {
  auto& arg = group_.aggregates.front().arg;
  ASSERT_TRUE(arg.has_value());
  const auto original = arg;
  arg = BoundColumn{.id = ColumnId{5}, .type = LogicalType::kDouble};
  EXPECT_FALSE(Columns());
  arg = BoundColumn{.id = ColumnId{5}, .type = LogicalType::Decimal(30, 2)};
  EXPECT_FALSE(Columns());
  arg = original;
  const auto lookup = lookup_;
  lookup_.build = BuildSide::kLeft;
  EXPECT_FALSE(Columns());
  lookup_ = lookup;
  lookup_.kind = JoinKind::kLeft;
  EXPECT_FALSE(Columns());
  lookup_ = lookup;
  lookup_.keys.front().null_equal = true;
  EXPECT_FALSE(Columns());
  lookup_ = lookup;
  lookup_.residual.push_back(std::make_shared<Expr>());
  EXPECT_FALSE(Columns());
  lookup_ = lookup;
  lookup_.outer_key_restriction = JoinNode::Restriction::kGuarded;
  EXPECT_FALSE(Columns());
  lookup_ = lookup;
  parent_.build_row_limit = 10;
  EXPECT_FALSE(Columns());
}

// ---- UnionAll (ADR 0036) ----

// GROUP BY field 2 of `table` with COUNT(*), its columns minted from `first`: a union's branch.
LogicalNodePtr Grouped(const std::string& table, std::uint32_t first) {
  return Node(GroupAggregateNode{
      .input = Node(
          ScanNode{.table = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 100),
                   .table_name = table,
                   .fields = {2},
                   .ids = {ColumnId{first}},
                   .span = {}}),
      .keys = {BoundColumn{.id = ColumnId{first}, .name = "i64", .type = LogicalType::kBigInt}},
      .key_ids = {ColumnId{first + 1}},
      .aggregates = {AggregateCall{.kind = AggKind::kCountStar, .id = ColumnId{first + 2}}},
      .span = {}});
}

// The union of a branch over t and one over u (u's first with `swapped`), its columns minted from
// `first`: what a CTE whose body is a UNION ALL binds to at each reference.
LogicalNodePtr UnionOfGroups(std::uint32_t first, bool swapped, bool sorted) {
  std::vector<LogicalNodePtr> inputs = {Grouped("t", first), Grouped("u", first + 10)};
  if (sorted) {
    // A Sort has no key, so neither has the union above it.
    inputs[0] =
        Node(SortNode{.input = inputs[0],
                      .keys = {SortKey{.column = BoundColumn{.id = ColumnId{first + 1},
                                                             .type = LogicalType::kBigInt}}},
                      .span = {}});
  }
  if (swapped) {
    std::swap(inputs[0], inputs[1]);
  }
  UnionAllNode node{.inputs = inputs, .columns = {}, .ids = {}, .span = {}};
  for (const LogicalNodePtr& input : inputs) {
    std::vector<BoundColumn>& columns = node.columns.emplace_back();
    for (const ColumnId id : OutputIds(*input)) {
      columns.push_back(BoundColumn{.id = id, .name = "c", .type = LogicalType::kBigInt});
    }
  }
  node.ids = {ColumnId{first + 20}, ColumnId{first + 21}};
  return Node(std::move(node));
}

// Two references to such a CTE, joined on their first columns.
LogicalPlan JoinOfUnions(bool swapped, bool sorted = false) {
  const LogicalNodePtr join = Node(JoinNode{
      .kind = JoinKind::kInner,
      .left = UnionOfGroups(100, false, sorted),
      .right = UnionOfGroups(200, swapped, sorted),
      .keys = {JoinKey{.left = BoundColumn{.id = ColumnId{120}, .type = LogicalType::kBigInt},
                       .right = BoundColumn{.id = ColumnId{220}, .type = LogicalType::kBigInt}}},
      .span = {}});
  std::vector<OutputColumn> output;
  for (const ColumnId id : OutputIds(*join)) {
    output.push_back(OutputColumn{.name = "c", .type = LogicalType::kBigInt, .id = id});
  }
  return ResolvePositions(LogicalPlan{.root = join, .output = std::move(output)});
}

// The structural report groups the repeated union as a whole. Its physical eligibility is
// decided separately by MaterializableSubPlans.
TEST(SharedSubPlansTest, AUnionRepeatedWholeIsOneGroupAndItsBranchesAreNotShared) {
  EXPECT_EQ(GroupsOf(JoinOfUnions(/*swapped=*/false)), (std::vector<std::string>{"UnionAll 2x2"}));
}

// A union's rows come in its inputs' order, so the same branches in another order are not the same
// sub-plan: the unions are not grouped -- and the branches, which do repeat, are not either, since
// nothing under a union is a member.
TEST(SharedSubPlansTest, UnionsOfTheSameBranchesInAnotherOrderAreNotGrouped) {
  EXPECT_TRUE(GroupsOf(JoinOfUnions(/*swapped=*/true)).empty());
}

// A union whose branch holds a node without a key has no key itself, and its branches are still no
// members: what keeps them unshared is where they are, not what the union above them holds.
TEST(SharedSubPlansTest, NothingUnderAUnionWithoutAKeyIsAMember) {
  EXPECT_TRUE(GroupsOf(JoinOfUnions(/*swapped=*/false, /*sorted=*/true)).empty());
}

// A union of one input, as the optimizer leaves a union whose other branches the conditions on it
// rule out (ADR 0036's X7a), columns minted from `first`.
LogicalNodePtr UnionOfOneGroup(std::uint32_t first) {
  const LogicalNodePtr branch = Grouped("t", first);
  UnionAllNode node{.inputs = {branch}, .columns = {{}}, .ids = {}, .span = {}};
  for (const ColumnId id : OutputIds(*branch)) {
    node.columns[0].push_back(BoundColumn{.id = id, .name = "c", .type = LogicalType::kBigInt});
  }
  node.ids = {ColumnId{first + 20}, ColumnId{first + 21}};
  return Node(std::move(node));
}

LogicalPlan JoinOf(LogicalNodePtr left, LogicalNodePtr right, ColumnId left_key,
                   ColumnId right_key) {
  const LogicalNodePtr join = Node(JoinNode{
      .kind = JoinKind::kInner,
      .left = std::move(left),
      .right = std::move(right),
      .keys = {JoinKey{.left = BoundColumn{.id = left_key, .type = LogicalType::kBigInt},
                       .right = BoundColumn{.id = right_key, .type = LogicalType::kBigInt}}},
      .span = {}});
  std::vector<OutputColumn> output;
  for (const ColumnId id : OutputIds(*join)) {
    output.push_back(OutputColumn{.name = "c", .type = LogicalType::kBigInt, .id = id});
  }
  return ResolvePositions(LogicalPlan{.root = join, .output = std::move(output)});
}

// A union pruned to one branch stays a union, so two references of a CTE that keep the same branch
// are still reported as one group headed by the union.
TEST(SharedSubPlansTest, AUnionOfOneInputIsStillTheGroupsHead) {
  EXPECT_EQ(
      GroupsOf(JoinOf(UnionOfOneGroup(100), UnionOfOneGroup(200), ColumnId{120}, ColumnId{220})),
      (std::vector<std::string>{"UnionAll 2x1"}));
}

// The same aggregate-topped branch outside any union is a sub-plan of its own, never one group with
// the branch under a union of one input.
TEST(SharedSubPlansTest, ABranchUnderAUnionOfOneInputIsNoMember) {
  EXPECT_TRUE(
      GroupsOf(JoinOf(UnionOfOneGroup(100), Grouped("t", 200), ColumnId{120}, ColumnId{201}))
          .empty());
  // The control: outside any union, the two are one group.
  EXPECT_FALSE(
      GroupsOf(JoinOf(Grouped("t", 100), Grouped("t", 200), ColumnId{101}, ColumnId{201})).empty());
}

LogicalNodePtr ScanOf(const std::string& table, std::uint32_t id) {
  return Node(
      ScanNode{.table = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 100),
               .table_name = table,
               .fields = {2},
               .ids = {ColumnId{id}},
               .span = {}});
}

// An inner join of `left` and `right` on their first columns.
LogicalNodePtr JoinedOnFirst(const LogicalNodePtr& left, const LogicalNodePtr& right) {
  return Node(JoinNode{
      .kind = JoinKind::kInner,
      .left = left,
      .right = right,
      .keys = {JoinKey{
          .left = BoundColumn{.id = OutputIds(*left).front(), .type = LogicalType::kBigInt},
          .right = BoundColumn{.id = OutputIds(*right).front(), .type = LogicalType::kBigInt}}},
      .span = {}});
}

TEST(SharedEquivalenceTraceTest, IneligibleChildExplainsTheParentRefusal) {
  const auto plan = JoinOfUnions(/*swapped=*/false, /*sorted=*/true);
  testing::TraceRecorder sink;
  PlannerTrace trace(sink, {.rule = "equivalence"});
  trace.Start();
  EXPECT_EQ(MaterializableIndependentSubPlans(plan, {}, true, &trace).size(),
            MaterializableIndependentSubPlans(plan).size());
  trace.Finish(true);
  const auto* barrier = sink.Find("equivalence", "ordered_output");
  const auto* parent = sink.Find("equivalence", "ineligible_input");
  ASSERT_NE(barrier, nullptr);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->outcome, TraceOutcome::kRejected);
  EXPECT_TRUE(
      std::cmp_equal(testing::Fact(*parent, "input_node_id").value_or(-1), barrier->node_id));
  EXPECT_NE(parent->node_id, barrier->node_id);
  EXPECT_NE(sink.Find("equivalence", "group_origins"), nullptr);
  EXPECT_EQ(sink.Find("group_mapping"), nullptr);
}

TEST(SharedEquivalenceTraceTest, MapsNarrowReadersAndReportsNonNestedOutputs) {
  for (const bool nested : {true, false}) {
    SCOPED_TRACE(nested);
    auto left = std::get<ScanNode>(*ScanOf("private_source", 10));
    auto right = left;
    right.fields = {1, 2};
    right.ids = {ColumnId{20}, ColumnId{21}};
    if (!nested) {
      left.fields.push_back(0);
      left.ids.push_back(ColumnId{11});
    }
    const auto plan =
        JoinOf(Node(std::move(left)), Node(std::move(right)), ColumnId{10}, ColumnId{21});
    testing::TraceRecorder sink;
    PlannerTrace trace(sink, {.rule = "group_mapping"});
    trace.Start();
    EXPECT_TRUE(MaterializableIndependentSubPlans(plan, {}, true, &trace).empty());
    trace.Finish(true);
    const auto* producer = sink.Find("group_mapping", "widest");
    if (!nested) {
      EXPECT_EQ(producer, nullptr);
      const auto* missing = sink.Find("group_mapping", "missing_output");
      ASSERT_NE(missing, nullptr);
      EXPECT_EQ(missing->outcome, TraceOutcome::kRejected);
      EXPECT_EQ(testing::Fact(*missing, "widest"), 0);
      EXPECT_EQ(testing::Fact(*missing, "member"), 1);
      EXPECT_EQ(testing::Fact(*missing, "slot"), 0);
      continue;
    }
    ASSERT_NE(producer, nullptr);
    EXPECT_EQ(testing::Fact(*producer, "widest"), 1);
    EXPECT_EQ(testing::Fact(*producer, "width"), 2);
    EXPECT_EQ(testing::Fact(*producer, "fields"), 2);
    const auto* slot = sink.Find("group_mapping", "remapped_slot");
    ASSERT_NE(slot, nullptr);
    EXPECT_NE(slot->node_id, producer->node_id);
    EXPECT_TRUE(
        std::cmp_equal(testing::Fact(*slot, "producer_node_id").value_or(-1), producer->node_id));
    EXPECT_EQ(testing::Fact(*slot, "slot"), 0);
    EXPECT_EQ(testing::Fact(*slot, "producer_slot"), 1);
    EXPECT_EQ(sink.Find("equivalence"), nullptr);
  }
}

enum class PeriodVariant {
  kDefault,
  kNoFilter,
  kEmptyFilter,
  kUnsafeFilter,
  kUnknownLookup,
  kLookupRowsOverflow,
  kNegativeLookup,
  kMissingLookupTable,
  kProjectedLookup,
  kSmallFact,
  kUnknownFact,
  kMissingFactTable,
  kAddressJoin,
  kAddressLeftBuild,
  kAddressFirst,
  kAddressLeftJoin,
  kSortedAddress,
  kNullEqualAddress,
  kDateFromAddress,
  kComputedFact,
  kUnsafeFactCompute,
  kFilteredFact,
  kOuterJoin,
  kNullEqual,
  kCompositeJoin,
  kLookupFirst,
  kAlias,
  kStaleAlias,
  kStaleProbeKey,
  kStaleLookupKey,
  kOtherDailyKey,
  kSamePeriod,
  kRangeOnly,
  kDifferentYear,
  kYearRange,
  kDateKey,
  kIntegerDateKey,
  kDoubleKey,
  kHugeDateKey,
  kSmallPeriod,
  kWideSum,
  kDecimalSum,
  kApproximateSum,
  kDailyDistinct,
  kReorderedDailyKeys,
  kUnaggregatedReader,
  kCountSubtotal,
  kFinalCount,
  kFinalCountStar,
  kMultipleFinalAggregates,
  kDifferentSumArg,
  kDifferentSumType,
  kDifferentArgumentType,
  kIncompatibleJoinKey,
  kGroupByDailyKey,
  kGroupByLookupKey,
  kGroupByDouble,
  kExtraGroupingKey,
  kMissingGroupingOutput,
  kUnknownGroupingKey,
  kDifferentGroupingSource,
  kNoRegroup,
  kJoinOnSubtotal,
};

struct PeriodBranch {
  LogicalNodePtr daily;
  LogicalNodePtr reader;
};

PeriodBranch MakePeriodBranch(std::uint32_t first, int period, PeriodVariant variant) {
  using enum PeriodVariant;
  const auto column = [first](std::uint32_t id, int index = 0,
                              LogicalType type = LogicalType::kBigInt) {
    return BoundColumn{.index = index, .id = ColumnId{first + id}, .type = type};
  };
  const auto filter = [](const BoundColumn& key, Int128 value, CompareOp op = CompareOp::kEq) {
    return Predicate{.column = key, .op = op, .constant = {.type = key.type, .value = value}};
  };
  LogicalType date_type = LogicalType::kBigInt;
  if (variant == kDateKey) {
    date_type = LogicalType::kDate;
  } else if (variant == kIntegerDateKey) {
    date_type = LogicalType::kInteger;
  } else if (variant == kDoubleKey) {
    date_type = LogicalType::kDouble;
  } else if (variant == kHugeDateKey) {
    date_type = LogicalType::kHugeInt;
  }
  LogicalType amount_type = LogicalType::kBigInt;
  LogicalType total_type = LogicalType::kHugeInt;
  if (variant == kDecimalSum) {
    amount_type = LogicalType::Decimal(12, 2);
    total_type = LogicalType::Decimal(38, 2);
  } else if (variant == kApproximateSum) {
    amount_type = LogicalType::kDouble;
    total_type = LogicalType::kDouble;
  } else if (variant == kWideSum) {
    amount_type = LogicalType::kHugeInt;
  }
  const auto period_type = variant == kSmallPeriod ? LogicalType::kSmallInt : LogicalType::kBigInt;
  const auto scan = [&](const std::string& name, std::uint32_t id, std::optional<int64_t> rows) {
    auto schema = arrow::schema(
        {arrow::field("day", ToArrow(date_type)),
         arrow::field("code", ToArrow(name == "bands" ? period_type : LogicalType::kBigInt)),
         arrow::field("amount", ToArrow(name == "facts" ? amount_type : LogicalType::kBigInt))});
    return Node(ScanNode{.table = std::make_shared<testing::FakeTable>(std::move(schema), rows),
                         .table_name = name,
                         .fields = {0, 1, 2},
                         .ids = {column(id).id, column(id + 1).id, column(id + 2).id}});
  };

  const auto day = column(1, 0, date_type);
  const auto account = column(2, 1);
  std::optional<int64_t> fact_rows = 20'000'000;
  if (variant == kUnknownFact) {
    fact_rows.reset();
  } else if (variant == kSmallFact) {
    fact_rows = 500;
  }
  auto facts = scan("facts", 1, fact_rows);
  if (variant == kMissingFactTable) {
    auto scan_without_table = std::get<ScanNode>(*facts);
    scan_without_table.table.reset();
    facts = Node(std::move(scan_without_table));
  }
  if (variant == kAddressJoin || variant == kAddressLeftBuild || variant == kAddressFirst ||
      variant == kAddressLeftJoin || variant == kSortedAddress || variant == kNullEqualAddress ||
      variant == kDateFromAddress) {
    auto accounts = ScanOf("accounts", first + 4);
    if (variant == kSortedAddress) {
      accounts = Node(SortNode{.input = accounts, .keys = {{.column = column(4)}}});
    }
    auto join = JoinNode{
        .kind = variant == kAddressLeftJoin ? JoinKind::kLeft : JoinKind::kInner,
        .left = facts,
        .right = std::move(accounts),
        .keys = {{.left = account, .right = column(4), .null_equal = variant == kNullEqualAddress}},
        .build = variant == kAddressLeftBuild ? BuildSide::kLeft : BuildSide::kRight};
    if (variant == kAddressFirst) {
      std::swap(join.left, join.right);
      std::swap(join.keys.front().left, join.keys.front().right);
      join.build = BuildSide::kLeft;
    }
    facts = Node(std::move(join));
  } else if (variant == kUnsafeFactCompute) {
    auto read_account = std::make_shared<const Expr>(
        Expr{.node = ColumnExpr{.index = account.index, .id = account.id}, .type = account.type});
    facts = Node(ComputeNode{
        .input = facts,
        .exprs = {std::make_shared<const Expr>(Expr{
            .node = CastExpr{.operand = std::move(read_account)}, .type = LogicalType::kInteger})},
        .ids = {column(4).id}});
  } else if (variant == kComputedFact) {
    facts = Node(ComputeNode{
        .input = facts,
        .exprs = {std::make_shared<const Expr>(
            Expr{.node = ConstantExpr{.value = {.type = LogicalType::kBigInt, .value = Int128{0}}},
                 .type = LogicalType::kBigInt})},
        .ids = {column(4).id}});
  } else if (variant == kFilteredFact) {
    facts = Node(FilterNode{.input = facts, .predicates = {filter(account, 0, CompareOp::kGe)}});
  }
  const int fact_offset = variant == kAddressFirst ? 1 : 0;
  const auto amount = column(3, 2 + fact_offset, amount_type);
  const auto subtotal =
      column(13, 2, variant == kCountSubtotal ? LogicalType::kBigInt : total_type);
  GroupAggregateNode intermediate{
      .input = facts,
      .keys = {variant == kDateFromAddress ? column(4, 3) : column(1, fact_offset, date_type),
               column(2, 1 + fact_offset)},
      .key_ids = {column(11).id, column(12).id}};
  if (variant != kDailyDistinct) {
    intermediate.aggregates.push_back(
        {.kind = variant == kCountSubtotal ? AggKind::kCount : AggKind::kSum,
         .arg = amount,
         .type = subtotal.type,
         .id = subtotal.id});
  }
  const bool reordered = variant == kReorderedDailyKeys;
  if (reordered) {
    std::swap(intermediate.keys[0], intermediate.keys[1]);
    std::swap(intermediate.key_ids[0], intermediate.key_ids[1]);
  }
  const auto daily = variant == kUnaggregatedReader ? facts : Node(std::move(intermediate));
  auto reader_day = variant == kUnaggregatedReader ? day : column(11, reordered ? 1 : 0, date_type);
  auto reader_account = variant == kUnaggregatedReader ? account : column(12, reordered ? 0 : 1);
  auto reader_subtotal = variant == kUnaggregatedReader ? amount : subtotal;
  LogicalNodePtr probe = daily;
  if (variant == kAlias || variant == kStaleAlias) {
    probe = Node(
        ProjectNode{.input = daily,
                    .columns = {reader_account,
                                column(11, variant == kStaleAlias ? 1 : 0, date_type), subtotal},
                    .ids = {column(14).id, column(15).id, column(16).id}});
    reader_account = column(14);
    reader_day = column(15, 1, date_type);
    reader_subtotal = column(16, 2, subtotal.type);
  }

  const auto date = column(21, 0, date_type);
  const auto band = column(22, 1, period_type);
  const auto year = column(23, 2);
  std::optional<int64_t> lookup_rows = 100;
  if (variant == kUnknownLookup) {
    lookup_rows.reset();
  } else if (variant == kNegativeLookup) {
    lookup_rows = -1;
  } else if (variant == kLookupRowsOverflow) {
    lookup_rows = std::numeric_limits<int64_t>::max();
  }
  auto lookup = scan("bands", 21, lookup_rows);
  if (variant == kMissingLookupTable) {
    auto scan_without_table = std::get<ScanNode>(*lookup);
    scan_without_table.table.reset();
    lookup = Node(std::move(scan_without_table));
  } else if (variant == kProjectedLookup) {
    lookup = Node(ProjectNode{
        .input = lookup, .columns = {date, band, year}, .ids = {date.id, band.id, year.id}});
  }
  if (variant != kNoFilter) {
    std::vector<Predicate> predicates;
    if (variant != kEmptyFilter) {
      predicates.push_back(filter(band, variant == kSamePeriod ? 1 : period,
                                  variant == kRangeOnly ? CompareOp::kGe : CompareOp::kEq));
      predicates.push_back(filter(year, variant == kDifferentYear ? 7 : 4,
                                  variant == kYearRange ? CompareOp::kGe : CompareOp::kEq));
    }
    if (variant == kUnsafeFilter) {
      predicates.front().constant.type = LogicalType::kDouble;
      predicates.front().constant.value = 1.0;
    }
    lookup = Node(FilterNode{.input = lookup, .predicates = std::move(predicates)});
  }

  auto left_key = variant == kOtherDailyKey ? reader_account : reader_day;
  auto right_key = date;
  if (variant == kJoinOnSubtotal) {
    left_key = reader_subtotal;
    left_key.type = right_key.type;
  }
  if (variant == kIncompatibleJoinKey) {
    right_key.type = LogicalType::kInteger;
  }
  if (variant == kStaleProbeKey) {
    left_key.index = 2;
  }
  if (variant == kStaleLookupKey) {
    right_key.index = 2;
  }
  const bool lookup_first = variant == kLookupFirst;
  auto join = JoinNode{.kind = variant == kOuterJoin ? JoinKind::kLeft : JoinKind::kInner,
                       .left = lookup_first ? lookup : probe,
                       .right = lookup_first ? probe : lookup,
                       .keys = {{.left = lookup_first ? right_key : left_key,
                                 .right = lookup_first ? left_key : right_key,
                                 .null_equal = variant == kNullEqual}}};
  if (variant == kCompositeJoin) {
    join.keys.push_back({.left = reader_account, .right = year});
  }
  auto joined = Node(std::move(join));
  if (variant == kNoRegroup) {
    return {.daily = daily, .reader = std::move(joined)};
  }
  auto keys = std::vector<BoundColumn>{band, year, reader_account};
  if (variant == kGroupByDailyKey || variant == kGroupByLookupKey) {
    keys.back() = variant == kGroupByDailyKey ? reader_day : date;
  } else if (variant == kGroupByDouble) {
    keys.back().type = LogicalType::kDouble;
  } else if (variant == kDifferentGroupingSource) {
    keys.back() = band;
  } else if (variant == kExtraGroupingKey) {
    keys.pop_back();
  } else if (variant == kUnknownGroupingKey) {
    keys.back() = column(24, 5);
  }
  std::vector<ColumnId> key_ids;
  key_ids.reserve(keys.size());
  for (std::size_t k = 0; k < keys.size(); ++k) {
    key_ids.push_back(column(31 + Narrow<std::uint32_t>(k)).id);
  }
  if (variant == kMissingGroupingOutput) {
    key_ids.pop_back();
  }
  if (variant == kDifferentArgumentType) {
    reader_subtotal.type = LogicalType::kBigInt;
  }
  AggregateCall final_sum{.kind = AggKind::kSum,
                          .arg = variant == kDifferentSumArg || variant == kDailyDistinct
                                     ? reader_account
                                     : reader_subtotal,
                          .type = variant == kDifferentSumType ? LogicalType::kBigInt : total_type,
                          .id = column(34).id};
  if (variant == kFinalCount || variant == kFinalCountStar) {
    final_sum.kind = variant == kFinalCount ? AggKind::kCount : AggKind::kCountStar;
    final_sum.type = LogicalType::kBigInt;
    if (variant == kFinalCountStar) {
      final_sum.arg.reset();
    }
  }
  std::vector<AggregateCall> aggregates{std::move(final_sum)};
  if (variant == kMultipleFinalAggregates) {
    aggregates.push_back({.kind = AggKind::kCountStar, .id = column(35).id});
  }
  return {.daily = daily,
          .reader = Node(GroupAggregateNode{.input = std::move(joined),
                                            .keys = std::move(keys),
                                            .key_ids = std::move(key_ids),
                                            .aggregates = std::move(aggregates)})};
}

TEST(SharedSubPlansTest, CompactsOnlyCompatibleFilteredPeriodReaders) {
  using enum PeriodVariant;
  struct Case {
    PeriodVariant first = kDefault;
    PeriodVariant second;
    bool compact = false;
    bool pushed = false;
  };
  const std::vector<Case> cases = {
      {.second = kDefault, .compact = true, .pushed = true},
      {.first = kAddressJoin, .second = kAddressJoin, .compact = true, .pushed = true},
      {.first = kAddressLeftBuild, .second = kAddressLeftBuild},
      {.first = kAddressFirst, .second = kAddressFirst, .pushed = true},
      {.first = kAddressLeftJoin, .second = kAddressLeftJoin},
      {.first = kSortedAddress, .second = kSortedAddress},
      {.first = kNullEqualAddress, .second = kNullEqualAddress},
      {.first = kDateFromAddress, .second = kDateFromAddress},
      {.first = kComputedFact, .second = kComputedFact, .pushed = true},
      {.first = kUnsafeFactCompute, .second = kUnsafeFactCompute},
      {.first = kFilteredFact, .second = kFilteredFact, .pushed = true},
      {.first = kSmallFact, .second = kSmallFact},
      {.first = kUnknownFact, .second = kUnknownFact},
      {.first = kMissingFactTable, .second = kMissingFactTable},
      {.first = kDateKey, .second = kDateKey, .compact = true, .pushed = true},
      {.first = kIntegerDateKey, .second = kIntegerDateKey, .compact = true, .pushed = true},
      {.first = kSmallPeriod, .second = kSmallPeriod, .compact = true, .pushed = true},
      {.first = kDoubleKey, .second = kDoubleKey},
      {.first = kHugeDateKey, .second = kHugeDateKey},
      {.first = kWideSum, .second = kWideSum},
      {.first = kDecimalSum, .second = kDecimalSum, .compact = true, .pushed = true},
      {.first = kApproximateSum, .second = kApproximateSum, .pushed = true},
      {.first = kDailyDistinct, .second = kDailyDistinct, .pushed = true},
      {.first = kUnaggregatedReader, .second = kUnaggregatedReader},
      {.first = kCountSubtotal, .second = kCountSubtotal, .pushed = true},
      {.second = kLookupFirst, .compact = true, .pushed = true},
      {.second = kAlias, .compact = true, .pushed = true},
      {.second = kReorderedDailyKeys, .pushed = true},
      {.second = kIntegerDateKey},
      {.second = kDecimalSum, .pushed = true},
      {.second = kStaleAlias},
      {.second = kNoFilter},
      {.second = kEmptyFilter},
      {.second = kUnsafeFilter},
      {.second = kUnknownLookup},
      {.second = kLookupRowsOverflow},
      {.second = kNegativeLookup},
      {.second = kMissingLookupTable},
      {.second = kProjectedLookup},
      {.second = kOuterJoin},
      {.second = kNullEqual},
      {.second = kCompositeJoin},
      {.second = kStaleProbeKey},
      {.second = kStaleLookupKey},
      {.second = kOtherDailyKey},
      {.first = kJoinOnSubtotal, .second = kJoinOnSubtotal},
      {.second = kIncompatibleJoinKey},
      {.second = kSamePeriod, .pushed = true},
      {.second = kRangeOnly, .pushed = true},
      {.second = kDifferentYear, .compact = true, .pushed = true},
      {.second = kYearRange, .compact = true, .pushed = true},
      {.first = kYearRange, .second = kDefault, .compact = true, .pushed = true},
      {.second = kFinalCount, .pushed = true},
      {.second = kFinalCountStar, .pushed = true},
      {.second = kMultipleFinalAggregates, .pushed = true},
      {.second = kDifferentSumArg, .pushed = true},
      {.second = kDifferentSumType, .pushed = true},
      {.second = kDifferentArgumentType, .pushed = true},
      {.second = kGroupByDailyKey, .pushed = true},
      {.second = kGroupByLookupKey, .pushed = true},
      {.second = kGroupByDouble, .pushed = true},
      {.second = kExtraGroupingKey, .pushed = true},
      {.second = kMissingGroupingOutput, .pushed = true},
      {.second = kUnknownGroupingKey, .pushed = true},
      {.second = kSmallPeriod, .pushed = true},
      {.second = kDifferentGroupingSource, .pushed = true},
      {.second = kNoRegroup, .pushed = true},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(std::format("period variants {}, {}", static_cast<int>(test.first),
                             static_cast<int>(test.second)));
    const auto first = MakePeriodBranch(100, 1, test.first);
    const auto second = MakePeriodBranch(200, 2, test.second);
    const auto root = Node(UnionAllNode{.inputs = {first.reader, second.reader}});
    const SharedConsumerFilters filters({.root = root, .output = {}});
    const auto columns = test.first == kDailyDistinct ? std::vector{0, 1} : std::vector{0, 1, 2};
    const auto second_columns = test.second == kReorderedDailyKeys ? std::vector{1, 0, 2} : columns;
    const SharedSubPlan shared{.members = {first.daily, second.daily},
                               .columns = {columns, second_columns}};
    EXPECT_EQ(filters.CompactPeriods(shared).has_value(), test.compact);
    EXPECT_EQ(filters.Producer(shared) != first.daily, test.pushed);
  }
  const auto branch = MakePeriodBranch(100, 1, kDefault);
  const SharedConsumerFilters filters({.root = branch.reader, .output = {}});
  EXPECT_FALSE(filters.CompactPeriods(SharedSubPlan{}).has_value());
  EXPECT_FALSE(
      filters.CompactPeriods(SharedSubPlan{.members = {branch.daily, branch.daily}}).has_value());
  EXPECT_FALSE(filters
                   .CompactPeriods(SharedSubPlan{.members = {branch.daily, branch.daily},
                                                 .widest = 3,
                                                 .columns = {{0, 1, 2}, {0, 1, 2}}})
                   .has_value());
  EXPECT_FALSE(
      filters.CompactPeriods(SharedSubPlan{.combined_producer = branch.daily}).has_value());
}

TEST(SharedSubPlansTest, TraceDistinguishesPeriodRoutingFromCarryingLookupKeys) {
  using enum PeriodVariant;
  struct Case {
    PeriodVariant first;
    PeriodVariant second;
    std::string_view skipped;
  };
  constexpr int kPeriod = 741'093;
  for (const auto& test :
       {Case{.first = kDefault, .second = kAlias, .skipped = {}},
        Case{.first = kAddressJoin, .second = kAddressJoin, .skipped = {}},
        Case{.first = kDefault, .second = kDifferentYear, .skipped = "different_fixed_key"},
        Case{.first = kDefault, .second = kYearRange, .skipped = "missing_fixed_key"},
        Case{.first = kDateKey, .second = kDateKey, .skipped = "unsupported_route_type"}}) {
    SCOPED_TRACE(test.skipped);
    const auto first = MakePeriodBranch(100, kPeriod, test.first);
    const auto second = MakePeriodBranch(200, kPeriod + 1, test.second);
    const SharedConsumerFilters filters(
        {.root = Node(UnionAllNode{.inputs = {first.reader, second.reader}}), .output = {}});
    const SharedSubPlan shared{.members = {first.daily, second.daily},
                               .columns = {{0, 1, 2}, {0, 1, 2}}};
    const auto baseline = filters.CompactPeriods(shared);
    testing::TraceRecorder events;
    PlannerTrace trace(events);
    trace.Start();
    const auto result = filters.CompactPeriods(shared, &trace);
    if (!baseline || !result) {
      FAIL() << "expected both calls to compact the same periods";
    }
    const auto producer = trace.NodeId(result->combined_producer);
    trace.Finish(true);
    EXPECT_EQ(result->columns, baseline->columns);
    EXPECT_EQ(result->members, baseline->members);
    const bool routed = test.skipped.empty();
    if (!routed) {
      const auto* skipped = events.Find("compact_periods", test.skipped);
      ASSERT_NE(skipped, nullptr);
      EXPECT_EQ(skipped->outcome, TraceOutcome::kSkipped);
    }
    const auto* compact =
        events.Find("compact_periods", routed ? "route_period" : "carry_lookup_keys");
    ASSERT_NE(compact, nullptr);
    EXPECT_EQ(compact->outcome, TraceOutcome::kApplied);
    EXPECT_EQ(testing::Fact(*compact, "producer_id"), Narrow<int64_t>(producer));
    EXPECT_EQ(testing::Fact(*compact, "reader_predicates"), 2);
    EXPECT_EQ(testing::Fact(*compact, "fixed_keys"), routed ? 1 : 0);
    EXPECT_EQ(testing::Fact(*compact, "lookup_width"), routed ? 2 : 3);
    const bool address = test.first == kAddressJoin;
    const auto* lookup =
        events.Find("period_lookup", address ? "join_below_address" : "join_before_grouping");
    ASSERT_NE(lookup, nullptr);
    EXPECT_EQ(testing::Fact(*lookup, "lookup_rows"), 200);
    EXPECT_EQ(testing::Fact(*lookup, "route"), routed ? 1 : 0);
    const auto* restore = std::get_if<ProjectNode>(result->combined_producer.get());
    ASSERT_EQ(restore != nullptr, routed);
    const auto& group = std::get<GroupAggregateNode>(
        *(restore != nullptr ? restore->input : result->combined_producer));
    const auto& input = std::get<JoinNode>(*group.input);
    const auto& join = address ? std::get<JoinNode>(*input.left) : input;
    EXPECT_TRUE(join.shared_group_prefilter);
    EXPECT_EQ(join.routes_periods, routed);
    for (const auto& event : events.events) {
      for (const auto& fact : event.evidence) {
        EXPECT_NE(fact.value, kPeriod);
        EXPECT_NE(fact.value, kPeriod + 1);
      }
    }
  }
}

TEST(SharedSubPlansTest, TraceIdentifiesIncompatiblePeriodReadersAndLookupCosts) {
  using enum PeriodVariant;
  struct Case {
    PeriodVariant variant;
    std::string_view reason;
    std::string_view detail;
  };
  for (const auto& test :
       {Case{.variant = kSamePeriod, .reason = "no_disjoint_period", .detail = "periods_overlap"},
        Case{.variant = kRangeOnly,
             .reason = "no_disjoint_period",
             .detail = "missing_period_equality"},
        Case{.variant = kDifferentGroupingSource, .reason = "different_group_slots", .detail = {}},
        Case{.variant = kSmallPeriod, .reason = "different_group_types", .detail = {}},
        Case{.variant = kNoRegroup, .reason = "invalid_regroup", .detail = {}},
        Case{.variant = kApproximateSum, .reason = "unsafe_subtotal", .detail = {}},
        Case{.variant = kUnknownLookup, .reason = "unproved_filtered_lookup", .detail = {}},
        Case{.variant = kLookupRowsOverflow, .reason = "lookup_rows_overflow", .detail = {}}}) {
    SCOPED_TRACE(test.reason);
    const auto first = MakePeriodBranch(100, 1, kDefault);
    const auto second = MakePeriodBranch(200, 2, test.variant);
    const SharedConsumerFilters filters(
        {.root = Node(UnionAllNode{.inputs = {first.reader, second.reader}}), .output = {}});
    const SharedSubPlan shared{.members = {first.daily, second.daily},
                               .columns = {{0, 1, 2}, {0, 1, 2}}};
    testing::TraceRecorder events;
    PlannerTrace trace(events);
    trace.Start();
    EXPECT_FALSE(filters.CompactPeriods(shared, &trace));
    trace.Finish(true);
    const auto* rejected = events.Find("compact_periods", test.reason);
    ASSERT_NE(rejected, nullptr);
    EXPECT_EQ(rejected->outcome, TraceOutcome::kRejected);
    EXPECT_EQ(testing::Fact(*rejected, "readers"), 2);
    if (test.detail.empty()) {
      EXPECT_EQ(testing::Fact(*rejected, "reader"), 1);
    } else {
      EXPECT_NE(events.Find("compact_periods", test.detail), nullptr);
    }
    EXPECT_EQ(events.Find("period_lookup"), nullptr);
  }
  const auto first = MakePeriodBranch(100, 1, kSmallFact);
  const auto second = MakePeriodBranch(200, 2, kSmallFact);
  const SharedConsumerFilters filters(
      {.root = Node(UnionAllNode{.inputs = {first.reader, second.reader}}), .output = {}});
  const SharedSubPlan shared{.members = {first.daily, second.daily},
                             .columns = {{0, 1, 2}, {0, 1, 2}}};
  testing::TraceRecorder events;
  PlannerTrace trace(events, {.rule = "period_lookup"});
  trace.Start();
  EXPECT_FALSE(filters.CompactPeriods(shared, &trace));
  trace.Finish(true);
  EXPECT_EQ(events.Find("compact_periods"), nullptr);
  const auto* lookup = events.Find("period_lookup", "lookup_too_large");
  ASSERT_NE(lookup, nullptr);
  EXPECT_EQ(lookup->outcome, TraceOutcome::kRejected);
  EXPECT_EQ(testing::Fact(*lookup, "fact_rows"), 500);
  EXPECT_EQ(testing::Fact(*lookup, "lookup_rows"), 200);
  EXPECT_EQ(testing::Fact(*lookup, "min_ratio"), 32);
}

TEST(SharedSubPlansTest, LeavesPeriodReadersIndependentWhenNoColumnIdsRemain) {
  const auto first = MakePeriodBranch(100, 1, PeriodVariant::kDefault);
  const auto second =
      MakePeriodBranch(std::numeric_limits<std::uint32_t>::max() - 34, 2, PeriodVariant::kDefault);
  const SharedConsumerFilters filters(
      {.root = Node(UnionAllNode{.inputs = {first.reader, second.reader}}), .output = {}});
  const SharedSubPlan shared{.members = {first.daily, second.daily},
                             .columns = {{0, 1, 2}, {0, 1, 2}}};
  EXPECT_FALSE(filters.CompactPeriods(shared).has_value());
}

TEST(SharedSubPlansTest, MapsSharedHavingToTheProducerCountSlot) {
  const auto left = Grouped("t", 10);
  const auto right = Grouped("t", 20);
  const auto reader = [](const LogicalNodePtr& group, std::uint32_t first, bool reordered,
                         bool computed = false) {
    const auto ids = OutputIds(*group);
    ProjectNode project{.input = group,
                        .columns = {{.index = 0, .id = ids.at(0)}, {.index = 1, .id = ids.at(1)}},
                        .ids = {ColumnId{first}, ColumnId{first + 1}}};
    if (reordered) {
      std::swap(project.columns.front(), project.columns.back());
    }
    const int index = reordered ? 0 : 1;
    BoundColumn column{.index = index, .id = project.ids.at(Narrow<std::size_t>(index))};
    auto input = Node(std::move(project));
    if (computed) {
      column = BoundColumn{.index = 2, .id = ColumnId{first + 2}};
      auto literal = std::make_shared<const Expr>(
          Expr{.node = ConstantExpr{.value = {.type = LogicalType::kBigInt, .value = Int128{9}}},
               .type = LogicalType::kBigInt});
      input = Node(ComputeNode{.input = input, .exprs = {literal}, .ids = {column.id}});
    }
    const Predicate having{.column = column,
                           .op = CompareOp::kGe,
                           .constant = {.type = LogicalType::kBigInt, .value = Int128{9}}};
    return Node(FilterNode{.input = std::move(input), .predicates = {having}});
  };
  const auto root = JoinedOnFirst(reader(left, 30, false), reader(right, 40, true));
  const SharedConsumerFilters filters({.root = root, .output = {}});
  SharedSubPlan shared{.members = {left, right}, .columns = {{0, 1}, {0, 1}}};
  const auto producer = filters.Producer(shared);
  const auto* filter = std::get_if<FilterNode>(producer.get());
  ASSERT_NE(filter, nullptr);
  EXPECT_EQ(filter->input, left);
  ASSERT_EQ(filter->predicates.size(), 1U);
  const auto& having = filter->predicates.front();
  ASSERT_TRUE(having.column.has_value());
  const auto column = having.column.value_or(BoundColumn{});
  EXPECT_EQ(column.index, 1);
  EXPECT_EQ(column.id, OutputIds(*left).at(1));
  EXPECT_EQ(having.op, CompareOp::kGe);
  EXPECT_EQ(std::get<Int128>(having.constant.value), 9);
  const auto with_compute = JoinedOnFirst(reader(left, 30, false), reader(right, 40, true, true));
  EXPECT_EQ(SharedConsumerFilters({.root = with_compute, .output = {}}).Producer(shared), left);
  for (const int invalid : {-1, 2}) {
    shared.columns[1][1] = invalid;
    testing::TraceRecorder sink;
    PlannerTrace trace(sink);
    trace.Start();
    EXPECT_EQ(filters.Producer(shared, &trace), left);
    trace.Finish(true);
    const auto* blocked = sink.Find("common_filter", "invalid_slot");
    ASSERT_NE(blocked, nullptr);
    EXPECT_EQ(testing::Fact(*blocked, "reader"), 1);
    EXPECT_EQ(sink.Find("group_key_union"), nullptr);
  }
  shared.columns[1].pop_back();
  EXPECT_EQ(filters.Producer(shared), left);
}

TEST(SharedFilterTraceTest, CommonFilterRequiresTheSameMappedComparisonInEveryReader) {
  const auto left = Grouped("t", 10);
  const auto right = Grouped("t", 20);
  const SharedSubPlan shared{.members = {left, right}, .columns = {{0, 1}, {0, 1}}};
  const auto reader = [](const LogicalNodePtr& group, int bound) {
    const Predicate having{.column = BoundColumn{.index = 1, .id = OutputIds(*group).back()},
                           .op = CompareOp::kGe,
                           .constant = {.type = LogicalType::kBigInt, .value = Int128{bound}}};
    return Node(FilterNode{.input = group, .predicates = {having}});
  };
  for (const bool same : {true, false}) {
    SCOPED_TRACE(same);
    const auto root = JoinedOnFirst(reader(left, 924718), reader(right, same ? 924718 : 924719));
    const SharedConsumerFilters filters({.root = root, .output = {}});
    testing::TraceRecorder sink;
    PlannerTrace trace(sink, {.rule = "common_filter"});
    trace.Start();
    const auto producer = filters.Producer(shared, &trace);
    const auto id = trace.NodeId(producer);
    trace.Finish(true);
    EXPECT_EQ(std::holds_alternative<FilterNode>(*producer), same);
    EXPECT_EQ(sink.Find("group_key_union"), nullptr);
    const auto* mapped = sink.Find("common_filter", "mapped");
    ASSERT_NE(mapped, nullptr);
    EXPECT_EQ(testing::Fact(*mapped, "slot"), 1);
    EXPECT_EQ(testing::Fact(*mapped, "producer_slot"), 1);
    EXPECT_EQ(testing::Fact(*mapped, "comparison"), std::to_underlying(CompareOp::kGe));
    const auto* result =
        sink.Find("common_filter", same ? "after_grouping" : "comparison_not_shared");
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->phase, "sharing");
    EXPECT_EQ(result->outcome, same ? TraceOutcome::kApplied : TraceOutcome::kRejected);
    if (same) {
      EXPECT_EQ(result->node_id, id);
      EXPECT_EQ(testing::Fact(*result, "predicates"), 1);
      EXPECT_EQ(testing::Fact(*result, "readers"), 2);
    } else {
      EXPECT_EQ(testing::Fact(*result, "reader"), 1);
      EXPECT_EQ(testing::Fact(*result, "producer_slot"), 1);
      EXPECT_EQ(producer, left);
    }
    for (const auto& event : sink.events) {
      for (const auto& fact : event.evidence) {
        EXPECT_NE(fact.value, 924718);
        EXPECT_NE(fact.value, 924719);
      }
    }
  }
}

TEST(SharedFilterTraceTest, LimitsTheDistinctUnionOfReaderKeysBeforeGrouping) {
  const auto left = Grouped("t", 10);
  const auto right = Grouped("t", 20);
  const SharedSubPlan shared{.members = {left, right}, .columns = {{0, 1}, {0, 1}}};
  const auto reader = [](const LogicalNodePtr& group, int start) {
    Predicate keys{.kind = Predicate::Kind::kIn,
                   .column = BoundColumn{.id = OutputIds(*group).front()}};
    for (int i = 0; i < 5; ++i) {
      keys.values.push_back({.type = LogicalType::kBigInt, .value = Int128{start + i}});
    }
    return Node(FilterNode{.input = group, .predicates = {keys}});
  };
  for (const bool overlaps : {true, false}) {
    SCOPED_TRACE(overlaps);
    const auto root = JoinedOnFirst(reader(left, 1000), reader(right, overlaps ? 1004 : 1005));
    const SharedConsumerFilters filters({.root = root, .output = {}});
    testing::TraceRecorder sink;
    PlannerTrace trace(sink);
    trace.Start();
    const auto producer = filters.Producer(shared, &trace);
    trace.Finish(true);
    EXPECT_EQ(producer != left, overlaps);
    const auto* merged = sink.Find("group_key_union", overlaps ? "merged" : "too_many_values");
    ASSERT_NE(merged, nullptr);
    EXPECT_EQ(merged->phase, "sharing");
    EXPECT_EQ(merged->outcome, overlaps ? TraceOutcome::kApplied : TraceOutcome::kRejected);
    EXPECT_EQ(testing::Fact(*merged, "reader"), 1);
    EXPECT_EQ(testing::Fact(*merged, "producer_slot"), 0);
    EXPECT_EQ(testing::Fact(*merged, "distinct_values"), overlaps ? 9 : 10);
    EXPECT_EQ(testing::Fact(*merged, "max_values"), 9);
    EXPECT_EQ(sink.Find("group_key_union", "before_grouping") != nullptr, overlaps);
    EXPECT_EQ(sink.Find("common_filter", "after_grouping"), nullptr);
  }
}

TEST(SharedSubPlansTest, MapsOnlyAliasesOfAGroupingKeyToTheUnderlyingScan) {
  const auto left = Grouped("t", 10);
  const auto right = Grouped("t", 20);
  const SharedSubPlan shared{.members = {left, right}, .columns = {{0, 1}, {0, 1}}};
  enum class Alias { kGroupKey, kLiteral, kComputed, kStaleFilter, kStaleProjection };
  // Both projects put the group count first and the filtered output second.
  const auto reader = [](const LogicalNodePtr& group, std::uint32_t first, int value, Alias alias) {
    const auto ids = OutputIds(*group);
    const Constant constant{.type = LogicalType::kBigInt, .value = Int128{value}};
    ProjectNode project{.input = group,
                        .columns = {{.index = 1, .id = ids.at(1)}, {.index = 0, .id = ids.at(0)}},
                        .ids = {ColumnId{first}, ColumnId{first + 1}},
                        .span = {}};
    if (alias == Alias::kLiteral) {
      project.constants = {std::nullopt, constant};
    } else if (alias == Alias::kStaleProjection) {
      project.columns.back().index = 1;  // physically reads the count, but named the key
    }
    BoundColumn column{.index = alias == Alias::kStaleFilter ? 0 : 1, .id = project.ids.back()};
    auto input = Node(std::move(project));
    if (alias == Alias::kComputed) {
      // This id is introduced above the project; it cannot refer to a slot below it.
      column = BoundColumn{.index = 2, .id = ColumnId{first + 2}};
      const auto expr = std::make_shared<const Expr>(
          Expr{.node = ConstantExpr{.value = constant}, .type = constant.type});
      input = Node(ComputeNode{.input = input, .exprs = {expr}, .ids = {column.id}, .span = {}});
    }
    const Predicate equality{.column = column, .constant = constant, .span = {}};
    return Node(FilterNode{.input = input, .predicates = {equality}, .span = {}});
  };
  for (const Alias alias : {Alias::kGroupKey, Alias::kLiteral, Alias::kComputed,
                            Alias::kStaleFilter, Alias::kStaleProjection}) {
    const auto root =
        JoinedOnFirst(reader(left, 30, 4, Alias::kGroupKey), reader(right, 40, 9, alias));
    const auto producer = SharedConsumerFilters({.root = root, .output = {}}).Producer(shared);
    if (alias != Alias::kGroupKey) {
      EXPECT_EQ(producer, left);
      continue;
    }
    const auto& group = std::get<GroupAggregateNode>(*producer);
    const auto* filter = std::get_if<FilterNode>(group.input.get());
    ASSERT_NE(filter, nullptr);
    ASSERT_TRUE(std::holds_alternative<ScanNode>(*filter->input));
    ASSERT_EQ(filter->predicates.size(), 1U);
    const auto& predicate = filter->predicates.front();
    ASSERT_EQ(predicate.kind, Predicate::Kind::kIn);
    EXPECT_EQ(predicate.column.value_or(BoundColumn{}).id, group.keys.front().id);
    ASSERT_EQ(predicate.values.size(), 2U);
    EXPECT_EQ(std::get<Int128>(predicate.values[0].value), 4);
    EXPECT_EQ(std::get<Int128>(predicate.values[1].value), 9);
  }
  const auto same_key =
      JoinedOnFirst(reader(left, 30, 4, Alias::kGroupKey), reader(right, 40, 4, Alias::kGroupKey));
  testing::TraceRecorder sink;
  PlannerTrace trace(sink);
  trace.Start();
  const auto producer =
      SharedConsumerFilters({.root = same_key, .output = {}}).Producer(shared, &trace);
  trace.Finish(true);
  const auto* skipped = sink.Find("common_filter", "already_pushed");
  ASSERT_NE(skipped, nullptr);
  EXPECT_EQ(skipped->outcome, TraceOutcome::kSkipped);
  EXPECT_EQ(testing::Fact(*skipped, "producer_slot"), 0);
  const auto* group = std::get_if<GroupAggregateNode>(producer.get());
  ASSERT_NE(group, nullptr);
  const auto* below = std::get_if<FilterNode>(group->input.get());
  ASSERT_NE(below, nullptr);
  ASSERT_EQ(below->predicates.size(), 1U);
  ASSERT_EQ(below->predicates.front().values.size(), 1U);
  EXPECT_EQ(std::get<Int128>(below->predicates.front().values.front().value), 4);
}

TEST(SharedSubPlansTest, PreservesTheSlotOfAProjectedKeyInsideTheProducer) {
  const auto member = [](std::uint32_t first, bool stale) {
    const auto group = Grouped("t", first);
    return Node(ProjectNode{.input = group,
                            .columns = {{.index = stale ? 1 : 0, .id = OutputIds(*group).front()}},
                            .ids = {ColumnId{first + 5}},
                            .span = {}});
  };
  const auto reader = [](const LogicalNodePtr& project, int value) {
    const Predicate p{.column = BoundColumn{.index = 0, .id = OutputIds(*project).front()},
                      .constant = {.type = LogicalType::kBigInt, .value = Int128{value}},
                      .span = {}};
    return Node(FilterNode{.input = project, .predicates = {p}, .span = {}});
  };
  for (const bool stale : {false, true}) {
    const auto left = member(10, stale);
    const auto right = member(20, stale);
    const SharedSubPlan shared{.members = {left, right}, .columns = {{0}, {0}}};
    const auto root = JoinedOnFirst(reader(left, 3), reader(right, 7));
    testing::TraceRecorder events;
    PlannerTrace trace(events);
    trace.Start();
    const auto producer =
        SharedConsumerFilters({.root = root, .output = {}}).Producer(shared, &trace);
    const auto result_id = trace.NodeId(producer);
    trace.Finish(true);
    EXPECT_EQ(producer == left, stale);
    const auto* decision =
        events.Find("push_group_key", stale ? "no_group_crossed" : "below_group");
    ASSERT_NE(decision, nullptr);
    EXPECT_EQ(testing::Fact(*decision, "producer"), Narrow<int64_t>(result_id));
    EXPECT_EQ(testing::Fact(*decision, "values"), 2);
    EXPECT_EQ(testing::Fact(*decision, "group_keys"), stale ? 0 : 1);
    EXPECT_NE(events.Find("key_safety", stale ? "unmapped_projection" : "group_key"), nullptr);
  }
}

TEST(SharedSubPlansTest, KeepsLowerReaderRestrictionsOnlyAfterTheirSelectionWasMaterialized) {
  const auto left = Grouped("t", 10);
  const auto right = Grouped("t", 20);
  const SharedSubPlan shared{.members = {left, right}, .columns = {{0, 1}, {0, 1}}};
  const auto filter_key = [](const LogicalNodePtr& input, int value) {
    const Predicate p{.column = BoundColumn{.id = OutputIds(*input).front()},
                      .constant = {.type = LogicalType::kBigInt, .value = Int128{value}},
                      .span = {}};
    return Node(FilterNode{.input = input, .predicates = {p}, .span = {}});
  };
  const auto a = filter_key(left, 4);
  const Constant zero{.type = LogicalType::kDouble, .value = 0.0};
  const auto literal =
      std::make_shared<const Expr>(Expr{.node = ConstantExpr{.value = zero}, .type = zero.type});
  const auto tagged =
      Node(ComputeNode{.input = right, .exprs = {literal}, .ids = {ColumnId{30}}, .span = {}});
  const auto selected = filter_key(tagged, 9);
  const auto ids = OutputIds(*selected);
  const auto project = Node(ProjectNode{
      .input = selected,
      .columns = {{.index = 1, .id = ids[1]}, {.index = 2, .id = ids[2], .type = zero.type}},
      .ids = {ColumnId{40}, ColumnId{41}},
      .span = {}});
  const auto compute =
      Node(ComputeNode{.input = selected, .exprs = {literal}, .ids = {ColumnId{42}}, .span = {}});
  for (const auto& middle : {selected, project, compute}) {
    const int count = middle == project ? 0 : 1;
    const auto outputs = OutputIds(*middle);
    const Predicate mixed{
        .kind = Predicate::Kind::kCompareColumns,
        .column = BoundColumn{.index = count, .id = outputs.at(Narrow<std::size_t>(count))},
        .other = BoundColumn{.index = count + 1,
                             .id = outputs.at(Narrow<std::size_t>(count + 1)),
                             .type = zero.type},
        .op = CompareOp::kGt,
        .span = {}};
    const auto b = Node(FilterNode{.input = middle, .predicates = {mixed}, .span = {}});
    const auto root = JoinedOnFirst(a, b);
    testing::TraceRecorder events;
    PlannerTrace trace(events, {.rule = "reader_filter"});
    trace.Start();
    const auto producer =
        SharedConsumerFilters({.root = root, .output = {}}).Producer(shared, &trace);
    trace.Finish(true);
    EXPECT_EQ(producer == left, middle == selected);
    const auto* barrier = events.Find("reader_filter", "unsafe_filter");
    ASSERT_NE(barrier, nullptr);
    EXPECT_EQ(testing::Fact(*barrier, "retained"), middle == selected ? 0 : 1);
    EXPECT_EQ(testing::Fact(*barrier, "discarded"), middle == selected ? 1 : 0);
    EXPECT_EQ(events.Find("push_group_key"), nullptr);
  }
}

TEST(SharedSubPlansTest, EveryUseOfTheGroupedOutputMustHaveASafeKeyRestriction) {
  const auto left = Grouped("t", 10);
  const auto right = Grouped("t", 20);
  const SharedSubPlan shared{.members = {left, right}, .columns = {{0, 1}, {0, 1}}};
  const auto key_filter = [](const LogicalNodePtr& group, int value) {
    return Predicate{.column = BoundColumn{.id = OutputIds(*group).front()},
                     .constant = {.type = LogicalType::kBigInt, .value = Int128{value}},
                     .span = {}};
  };
  const auto a = Node(FilterNode{.input = left, .predicates = {key_filter(left, 4)}, .span = {}});
  const auto b = Node(FilterNode{.input = right, .predicates = {key_filter(right, 9)}, .span = {}});
  // The same grouped node also feeds an unfiltered branch of this plan DAG.
  const auto with_third_reader = JoinedOnFirst(a, JoinedOnFirst(b, right));
  testing::TraceRecorder events;
  PlannerTrace trace(events);
  trace.Start();
  EXPECT_EQ(
      SharedConsumerFilters({.root = with_third_reader, .output = {}}).Producer(shared, &trace),
      left);
  trace.Finish(true);
  EXPECT_NE(events.Find("reader_filter", "multiple_parents"), nullptr);

  // A range between columns of different types has no same-type comparison proof.
  // Both conjuncts evaluate on the entire batch regardless of their written order.
  const Constant limit{.type = LogicalType::kDouble, .value = 0.5};
  const auto expr =
      std::make_shared<const Expr>(Expr{.node = ConstantExpr{.value = limit}, .type = limit.type});
  const auto computed =
      Node(ComputeNode{.input = right, .exprs = {expr}, .ids = {ColumnId{30}}, .span = {}});
  const Predicate mixed{.kind = Predicate::Kind::kCompareColumns,
                        .column = BoundColumn{.index = 1, .id = OutputIds(*right).back()},
                        .other = BoundColumn{.index = 2, .id = ColumnId{30}, .type = limit.type},
                        .op = CompareOp::kGt,
                        .span = {}};
  std::vector predicates{key_filter(right, 9), mixed};
  for (int i = 0; i < 2; ++i) {
    const auto reader = Node(FilterNode{.input = computed, .predicates = predicates, .span = {}});
    const auto root = JoinedOnFirst(a, reader);
    EXPECT_EQ(SharedConsumerFilters({.root = root, .output = {}}).Producer(shared), left);
    std::ranges::reverse(predicates);
  }
}

TEST_F(SharedSubPlansFilteredGroupsTest, ChecksRawFieldTypeAndPredicatePositionBeforeWidening) {
  const auto query = BandCount("p.band=1") + " UNION ALL " + BandCount("p.band=2");
  const auto groups = Combined(query);
  ASSERT_EQ(groups.size(), 1U);
  ASSERT_EQ(groups.front().members.size(), 2U);
  for (const bool wrong_type : {false, true}) {
    SCOPED_TRACE(wrong_type);
    const auto malformed = [wrong_type](const LogicalNodePtr& member) {
      auto group = std::get<GroupAggregateNode>(*member);
      auto filter = std::get<FilterNode>(*group.input);
      auto& equality = filter.predicates.front();
      auto column = equality.column.value_or(BoundColumn{});
      if (wrong_type) {
        // The equality and group agree with each other but claim the BIGINT scan field is INTEGER.
        column.type = LogicalType::kInteger;
        equality.constant.type = LogicalType::kInteger;
        group.keys.at(1).type = LogicalType::kInteger;
      } else {
        // The predicate identifies band but executes against slot.
        column.index = group.keys.front().index;
      }
      equality.column = std::move(column);
      group.input = Node(std::move(filter));
      return Node(std::move(group));
    };
    const auto& members = groups.front().members;
    const auto root = JoinedOnFirst(malformed(members.front()), malformed(members.back()));
    const auto candidates = MaterializableSubPlans({.root = root, .output = {}}, true);
    EXPECT_TRUE(std::ranges::none_of(
        candidates, [](const auto& group) { return group.combined_producer != nullptr; }));
  }
}

TEST_F(SharedSubPlansFilteredGroupsTest, AFilterAboveAComputeCannotPruneTheScan) {
  const auto query = BandCount("p.band=1", "p.band", "SUM(p.slot+1)") + " UNION ALL " +
                     BandCount("p.band=2", "p.band", "SUM(p.slot+1)");
  const auto groups = Combined(query);
  ASSERT_EQ(groups.size(), 1U);
  packets_->WithParts({kRows / 2, kRows / 2});
  for (int part = 0; part < 2; ++part) {
    packets_->WithStats(part, 0, {.min = 1, .max = 100, .rows = kRows / 2})
        .WithStats(part, 1, {.min = part + 1, .max = part + 1, .rows = kRows / 2});
  }
  EXPECT_TRUE(Combined(query).empty());  // in the bound queries the filter reads the scan
  const auto above_compute = [](const LogicalNodePtr& member) {
    auto group = std::get<GroupAggregateNode>(*member);
    auto compute = std::get<ComputeNode>(*group.input);
    auto filter = std::get<FilterNode>(*compute.input);
    compute.input = filter.input;
    filter.input = Node(std::move(compute));
    group.input = Node(std::move(filter));
    return Node(std::move(group));
  };
  const auto& members = groups.front().members;
  const auto root = JoinedOnFirst(above_compute(members.front()), above_compute(members.back()));
  const auto candidates = MaterializableSubPlans({.root = root, .output = {}}, true);
  EXPECT_TRUE(std::ranges::any_of(
      candidates, [](const auto& group) { return group.combined_producer != nullptr; }));
}

TEST_F(SharedSubPlansFilteredGroupsTest, DistinguishesTheSlotReadInsideAMemberExpression) {
  const auto query = BandCount("p.band=1", "p.band", "SUM(p.slot+1)") + " UNION ALL " +
                     BandCount("p.band=2", "p.band", "SUM(p.slot+1)");
  const auto groups = Combined(query);
  ASSERT_EQ(groups.size(), 1U);
  const auto& members = groups.front().members;
  ASSERT_EQ(members.size(), 2U);
  auto second = std::get<GroupAggregateNode>(*members.back());
  auto compute = std::get<ComputeNode>(*second.input);
  ASSERT_EQ(compute.exprs.size(), 1U);
  // Its column ID still refers to slot, but this member actually sums band+1.
  compute.exprs.front() =
      MapColumns(compute.exprs.front(), [band = second.keys.at(1).index](ColumnExpr column) {
        column.index = band;
        return column;
      });
  second.input = Node(std::move(compute));
  const auto root = JoinedOnFirst(members.front(), Node(std::move(second)));
  const auto candidates = MaterializableSubPlans({.root = root, .output = {}}, true);
  EXPECT_TRUE(std::ranges::none_of(
      candidates, [](const auto& group) { return group.combined_producer != nullptr; }));
}

TEST_F(SharedSubPlansFilteredGroupsTest, LeavesInvalidKeySlotsAndScanFieldsToOrdinaryPlanning) {
  const auto query = BandCount("p.band=1") + " UNION ALL " + BandCount("p.band=2");
  const auto groups = Combined(query);
  ASSERT_EQ(groups.size(), 1U);
  const auto& members = groups.front().members;
  ASSERT_EQ(members.size(), 2U);
  const auto refuses = [&](const auto& change) {
    const auto changed = [&](const LogicalNodePtr& node) {
      auto group = std::get<GroupAggregateNode>(*node);
      auto filter = std::get<FilterNode>(*group.input);
      auto scan = std::get<ScanNode>(*filter.input);
      change(group, filter, scan);
      filter.input = Node(std::move(scan));
      group.input = Node(std::move(filter));
      return Node(std::move(group));
    };
    const auto root = JoinedOnFirst(changed(members.front()), changed(members.back()));
    const auto candidates = MaterializableSubPlans({.root = root, .output = {}}, true);
    EXPECT_TRUE(std::ranges::none_of(
        candidates, [](const auto& group) { return group.combined_producer != nullptr; }));
  };
  for (const int invalid : {-1, 100}) {
    SCOPED_TRACE(invalid);
    refuses([invalid](auto& group, auto&, auto&) { group.keys.front().index = invalid; });
    refuses([invalid](auto&, auto&, auto& scan) { scan.fields.front() = invalid; });
  }
  refuses([](auto& group, auto&, auto&) { group.keys.front().id = kNoColumnId; });
  refuses([](auto& group, auto&, auto&) { group.key_ids.pop_back(); });
  refuses([](auto&, auto&, auto& scan) { scan.fields.pop_back(); });
  // Limit the number of alternative equality fingerprints a single group can request.
  refuses([](auto&, auto& filter, auto&) {
    filter.predicates.resize(kMaxPredicateDomainKeys + 1, filter.predicates.front());
  });
}

// GROUP BY the first column of `input` with COUNT(*), its columns minted from `first`.
LogicalNodePtr GroupedOn(const LogicalNodePtr& input, std::uint32_t first) {
  return Node(GroupAggregateNode{
      .input = input,
      .keys = {BoundColumn{
          .id = OutputIds(*input).front(), .name = "c", .type = LogicalType::kBigInt}},
      .key_ids = {ColumnId{first}},
      .aggregates = {AggregateCall{.kind = AggKind::kCountStar, .id = ColumnId{first + 1}}},
      .span = {}});
}

LogicalPlan PlanOf(const LogicalNodePtr& root) {
  std::vector<OutputColumn> output;
  for (const ColumnId id : OutputIds(*root)) {
    output.push_back(OutputColumn{.name = "c", .type = LogicalType::kBigInt, .id = id});
  }
  return ResolvePositions(LogicalPlan{.root = root, .output = std::move(output)});
}

// A copy of a repeated sub-plan under a union neither is a member nor reports a group: the
// sub-plan's other two copies lie inside the members of a larger group, which is the one reported,
// and a group nested wholly in it would be computed and held for no consumer.
TEST(SharedSubPlansTest, ACopyUnderAUnionReportsNoNestedGroup) {
  // X groups a scan of big; G groups X joined to a scan of small, and is referenced twice; a third
  // copy of X is a branch of a union that occurs once.
  const auto g = [](std::uint32_t first) {
    return GroupedOn(JoinedOnFirst(Grouped("big", first), ScanOf("small", first + 5)), first + 10);
  };
  UnionAllNode u{.inputs = {Grouped("big", 300), Grouped("other", 310)},
                 .columns = {},
                 .ids = {ColumnId{320}, ColumnId{321}},
                 .span = {}};
  for (const LogicalNodePtr& input : u.inputs) {
    std::vector<BoundColumn>& columns = u.columns.emplace_back();
    for (const ColumnId id : OutputIds(*input)) {
      columns.push_back(BoundColumn{.id = id, .name = "c", .type = LogicalType::kBigInt});
    }
  }
  const LogicalNodePtr root = JoinedOnFirst(JoinedOnFirst(g(100), g(200)), Node(std::move(u)));
  EXPECT_EQ(GroupsOf(PlanOf(root)), (std::vector<std::string>{"GroupAggregate 2x2"}));
}

TEST(SharedSubPlansTest, SharesTheUncoveredCopiesOfANestedAggregate) {
  const auto table = std::make_shared<testing::FakeTable>(testing::AllTypesSchema(), 20'000'000);
  const auto count = [](LogicalNodePtr input, std::uint32_t id) {
    return Node(AggregateNode{
        .input = std::move(input),
        .aggregates = {AggregateCall{.kind = AggKind::kCountStar, .id = ColumnId{id}}},
        .span = {}});
  };
  const auto inner = [&](std::uint32_t id) {
    return count(
        Node(ScanNode{
            .table = table, .table_name = "t", .fields = {2}, .ids = {ColumnId{id}}, .span = {}}),
        id + 1);
  };
  const std::vector outer = {count(inner(10), 12), count(inner(20), 22)};
  const std::vector outside = {inner(30), inner(40)};
  const auto root =
      JoinedOnFirst(JoinedOnFirst(outer[0], outer[1]), JoinedOnFirst(outside[0], outside[1]));

  const auto groups = MaterializableSubPlans({.root = root, .output = {}});
  ASSERT_EQ(groups.size(), 2U);
  EXPECT_EQ(groups[0].members, outer);
  EXPECT_EQ(groups[1].members, outside);
  EXPECT_EQ(groups[1].columns, (std::vector<std::vector<int>>{{0}, {0}}));
}

// A group above a union is found as any other: an aggregation of a union, repeated, is one group
// headed by the aggregation -- which the gate may hold, since it reduces.
TEST(SharedSubPlansTest, AGroupAboveAUnionIsFound) {
  const LogicalNodePtr root = JoinedOnFirst(GroupedOn(UnionOfGroups(100, false, false), 400),
                                            GroupedOn(UnionOfGroups(200, false, false), 500));
  EXPECT_EQ(GroupsOf(PlanOf(root)), (std::vector<std::string>{"GroupAggregate 2x2"}));
}

// **The two sides of a self-join are not one place.** A table's field is one origin wherever it
// is read, so these two sub-plans -- one join, grouped by `a.i64` in one and by `b.i64` in the
// other, which give different groups -- once keyed as one, and exec answered one from the other's
// result. Each reference now carries its path, which tells the two sides apart.
TEST(SharedSubPlansTest, TheSidesOfASelfJoinAreNotOnePlace) {
  const std::vector<std::string> groups = Groups(
      "SELECT COUNT(*) FROM "
      "(SELECT a.i64 AS g, COUNT(*) AS n FROM t AS a, t AS b WHERE a.i32 = b.i32 AND b.i16 > 3 "
      "GROUP BY a.i64) AS s1, "
      "(SELECT b.i64 AS g, COUNT(*) AS n FROM t AS a, t AS b WHERE a.i32 = b.i32 AND b.i16 > 3 "
      "GROUP BY b.i64) AS s2 "
      "WHERE s1.g = s2.g");
  // Not even the joins under them: one outputs `a.i64` and the other `b.i64`, so neither's output
  // holds the other's, and one result could not serve both. Matched by origin alone, `b.i64`
  // would have been read from `a.i64`'s place.
  EXPECT_TRUE(groups.empty()) << groups.front();
}

// **Nor are two aggregations' counts one column.** COUNT(*) has no argument, so every COUNT(*)
// has one origin whatever it counts: a sum of one side's count and a sum of the other's once
// keyed as one. The path of each read tells them apart, and the join they share is what is
// reported.
TEST(SharedSubPlansTest, TwoAggregationsCountsAreNotOneColumn) {
  constexpr std::string_view kCounts =
      "(SELECT i64 AS k, COUNT(*) AS n FROM t GROUP BY i64) AS x, "
      "(SELECT i64 AS k, COUNT(*) AS n FROM u GROUP BY i64) AS y WHERE x.k = y.k GROUP BY x.k";
  const std::vector<std::string> groups =
      Groups(std::format("SELECT COUNT(*) FROM (SELECT x.k, SUM(x.n) AS s FROM {}) AS p, "
                         "(SELECT x.k, SUM(y.n) AS s FROM {}) AS q WHERE p.k = q.k",
                         kCounts, kCounts));
  ASSERT_EQ(groups.size(), 1U);
  EXPECT_EQ(groups[0].substr(0, groups[0].find(' ')), "Join") << groups[0];
}

// A join on a NULL-equal key matches NULL to NULL, which the same join on an `=` key does not
// (ADR 0037's OJ5): the two compute different rows and are not one sub-plan, while the scans under
// them still are. The control: two joins whose keys agree are one group, headed by the join.
TEST(SharedSubPlansTest, AJoinOnANullEqualKeyIsNotOneWithTheJoinOnAnEqualOne) {
  const auto joined = [](std::uint32_t first, bool null_equal) {
    JoinNode join = std::get<JoinNode>(*JoinedOnFirst(ScanOf("t", first), ScanOf("u", first + 1)));
    join.keys.front().null_equal = null_equal;
    return Node(std::move(join));
  };
  for (const bool first : {false, true}) {
    for (const bool second : {false, true}) {
      SCOPED_TRACE(std::format("NULL-equal: {} and {}", first, second));
      const std::vector<std::string> groups =
          GroupsOf(PlanOf(JoinedOnFirst(joined(10, first), joined(20, second))));
      ASSERT_FALSE(groups.empty());
      const bool joins = std::ranges::any_of(
          groups, [](const std::string& group) { return group.starts_with("Join "); });
      EXPECT_EQ(joins, first == second) << groups.front();
    }
  }
}

// A mark join's mark (ADR 0041's SQ7a) has its origin in the join's keys: a CTE that computes over
// one, referenced twice, is one sub-plan up to its Project, while two marks over other probes of
// the same tables are not one column, so what reads them is not shared.
TEST(SharedSubPlansTest, AMarkIsOneColumnOnlyOverTheSameKeys) {
  EXPECT_EQ(Groups("WITH g AS (SELECT i64, CASE WHEN i32 IN (SELECT i16 FROM u) THEN 1 ELSE 0 END "
                   "AS m FROM t) SELECT COUNT(*) FROM g AS a, g AS b WHERE a.i64 = b.i64 AND "
                   "a.m = b.m"),
            (std::vector<std::string>{"Project 2x3"}))
      << "the CTE's Project heads it, its mark join and the Compute that reads the mark inside";
  EXPECT_EQ(Groups("SELECT COUNT(*) FROM (SELECT i64, CASE WHEN i32 IN (SELECT i16 FROM u) THEN 1 "
                   "ELSE 0 END AS m FROM t) AS a, (SELECT i64, CASE WHEN i16 IN (SELECT i16 FROM "
                   "u) THEN 1 ELSE 0 END AS m FROM t) AS b WHERE a.i64 = b.i64 AND a.m = b.m"),
            (std::vector<std::string>{"Project 2x1"}))
      << "only the set's sub-plan, read by both marks, is one";
}

// A correlated EXISTS's mark (ADR 0041's SQ8a) has its origin in the mark join's kind, keys and
// residuals: a CTE that computes over one, referenced twice, is one sub-plan up to its Project,
// while two marks of one subtree whose residuals differ are not one column, so what reads them is
// not shared.
TEST(SharedSubPlansTest, ACorrelatedMarkIsOneColumnOnlyOverTheSameResiduals) {
  EXPECT_EQ(
      Groups("WITH g AS (SELECT i64, CASE WHEN EXISTS (SELECT 1 FROM u WHERE u.i64 = t.i64 AND "
             "u.i32 > t.i32) THEN 1 ELSE 0 END AS m FROM t) SELECT COUNT(*) FROM g AS a, g AS b "
             "WHERE a.i64 = b.i64 AND a.m = b.m"),
      (std::vector<std::string>{"Project 2x4"}))
      << "the CTE's Project heads it, its mark join and the Compute that reads the mark inside";
  EXPECT_EQ(
      Groups("SELECT COUNT(*) FROM (SELECT i64, CASE WHEN EXISTS (SELECT 1 FROM u WHERE u.i64 = "
             "t.i64 AND u.i32 > t.i32) THEN 1 ELSE 0 END AS m FROM t) AS a, (SELECT i64, CASE "
             "WHEN EXISTS (SELECT 1 FROM u WHERE u.i64 = t.i64 AND u.i32 < t.i32) THEN 1 ELSE 0 "
             "END AS m FROM t) AS b WHERE a.i64 = b.i64 AND a.m = b.m"),
      (std::vector<std::string>{"Scan 2x2", "Scan 2x2"}))
      << "only the scans under the two marks are one";
}

// The same plan gives the same groups in the same order, which EXPLAIN's goldens depend on.
TEST(SharedSubPlansTest, IsDeterministic) {
  static constexpr std::string_view kSql =
      "WITH g AS (SELECT i64 AS k, COUNT(*) AS n FROM t GROUP BY i64) "
      "SELECT COUNT(*) FROM g AS a, g AS b WHERE a.k = b.k";
  const std::vector<std::string> first = Groups(kSql);
  ASSERT_FALSE(first.empty());
  for (int i = 0; i < 4; ++i) {
    EXPECT_EQ(Groups(kSql), first);
  }
}

}  // namespace
}  // namespace antb1::plan
