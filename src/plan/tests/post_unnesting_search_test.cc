#include "../post_unnesting_search.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <arrow/api.h>
#include <gtest/gtest.h>

#include "antb1/common/narrow.h"
#include "antb1/plan/binder.h"
#include "antb1/plan/catalog.h"
#include "antb1/plan/explain.h"
#include "antb1/plan/join_search_details.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/optimizer.h"
#include "antb1/plan/plan_options.h"
#include "antb1/plan/planner_trace.h"
#include "antb1/plan/shared_sub_plans.h"
#include "antb1/sql/parser.h"

#include "../unnesting.h"
#include "plan_test_util.h"
#include "trace_test_util.h"

namespace antb1::plan {
namespace {

Catalog FanoutCatalog(int64_t trips = 400) {
  Catalog catalog;
  const auto add = [&](const char* name, int64_t rows) {
    auto table = std::make_shared<testing::FakeTable>(
        arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())}),
        rows);
    for (const int field : {0, 1}) {
      table->WithStats(0, field, {.min = 0, .max = std::min<int64_t>(rows, 100) - 1, .rows = rows});
    }
    EXPECT_TRUE(catalog.Register(name, table).ok());
  };
  add("people", 100);
  add("trips", trips);
  add("visits", 200);
  add("picked", 2);
  return catalog;
}

struct LogicalSteps final : PlanningObserver {
  int stop = -1;
  std::vector<TraceEvent> steps;
  std::vector<std::string_view> roots;
  testing::TraceRecorder omitted;

  void OnOmittedSummary(const TraceEvent& event) override { omitted.OnEvent(event); }

  bool Pause(const TraceEvent& step, const LogicalNodePtr& root) override {
    EXPECT_NE(root, nullptr);
    steps.push_back(step);
    roots.push_back(root ? NodeName(*root) : "missing");
    return step.step != stop;
  }
};

TEST(PlanningObserverTest, StepsThroughBoundInputAndEveryPassDespiteTraceTruncation) {
  const auto stmt = sql::Parse("SELECT COUNT(*) FROM people");
  ASSERT_TRUE(stmt.has_value());
  const auto catalog = FanoutCatalog();
  const auto expected = BindAndOptimize(*stmt, catalog);
  ASSERT_TRUE(expected.ok()) << expected.status();
  testing::TraceRecorder events;
  LogicalSteps observer;
  PlannerTrace trace(events, {.level = TraceLevel::kSummary, .max_events = 1, .query_id = 7},
                     &observer);
  trace.Start();
  const auto result = BindAndOptimize(*stmt, catalog, {.trace = &trace});
  trace.Finish(result.ok());
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(Explain(*result), Explain(*expected));
  EXPECT_FALSE(trace.stopped());
  EXPECT_NE(events.Find("finish", "truncated"), nullptr);
  ASSERT_EQ(observer.steps.size(), 30U);
  for (std::size_t i = 0; i < observer.steps.size(); ++i) {
    const auto& step = observer.steps[i];
    EXPECT_EQ(step.query_id, 7U);
    EXPECT_TRUE(step.evidence_truncated);
    EXPECT_EQ(step.attempt_id, 1U);
    EXPECT_EQ(step.phase, "logical");
    EXPECT_EQ(step.step, Narrow<int>(i));
    EXPECT_EQ(step.duration_ns.has_value(), i != 0 && step.outcome != TraceOutcome::kSkipped);
  }
  EXPECT_EQ(observer.steps.front().rule, "initial");
  EXPECT_EQ(observer.steps[5].rule, "metadata_count");
  EXPECT_EQ(observer.steps[5].outcome, TraceOutcome::kApplied);
  EXPECT_EQ(observer.roots[4], "Aggregate");
  EXPECT_EQ(observer.roots[5], "RowCount");
  EXPECT_EQ(observer.steps[9].outcome, TraceOutcome::kSkipped);
  EXPECT_EQ(observer.steps[9].reason, "deferred");
  EXPECT_EQ(observer.steps.back().rule, "resolve_positions");
}

TEST(PlanningObserverTest, DispositionsAndWinningCostsSurviveTheFileLimit) {
  testing::TraceRecorder events;
  LogicalSteps observer;
  PlannerTrace trace(events, {.level = TraceLevel::kSearch, .max_events = 1}, &observer);
  trace.Start();
  trace.BeginAttempt();
  trace.BeginTrial();
  trace.Search("dphyp", "memo", TraceOutcome::kApplied, "candidate");
  trace.Search("dphyp", "winner", TraceOutcome::kApplied, "best_memo_entry", {{"cost", 27}});
  trace.Decision("dphyp", "region", TraceOutcome::kApplied, "cost");
  trace.EndTrial(false);
  trace.BeginAttempt();
  trace.Finish(true);

  ASSERT_EQ(events.events.size(), 2U);
  EXPECT_NE(events.Find("finish", "truncated"), nullptr);
  EXPECT_EQ(observer.omitted.Find("memo"), nullptr);
  const auto* winner = observer.omitted.Find("winner");
  ASSERT_NE(winner, nullptr);
  EXPECT_EQ(winner->event_id, 0U);
  EXPECT_EQ(testing::Fact(*winner, "cost"), 27);
  EXPECT_NE(observer.omitted.Find("region"), nullptr);
  const auto* lost = observer.omitted.Find("trial", "lost_consumer", 1);
  ASSERT_NE(lost, nullptr);
  EXPECT_EQ(lost->trial_id, 1U);
  EXPECT_NE(observer.omitted.Find("attempt", "superseded", 1), nullptr);
}

TEST(PlanningObserverTest, StopAtAnyPassPreventsTheNextPassAndResetsOnStart) {
  const auto stmt = sql::Parse("SELECT COUNT(*) FROM people");
  ASSERT_TRUE(stmt.has_value());
  const auto catalog = FanoutCatalog();
  testing::TraceRecorder events;
  LogicalSteps observer;
  PlannerTrace trace(events, {.level = TraceLevel::kSummary}, &observer);
  for (int stop = 0; stop <= 29; ++stop) {
    SCOPED_TRACE(stop);
    events.events.clear();
    observer.stop = stop;
    observer.steps.clear();
    trace.Start();
    EXPECT_FALSE(trace.stopped());
    const auto result = BindAndOptimize(*stmt, catalog, {.trace = &trace});
    trace.Finish(result.ok());
    EXPECT_TRUE(result.status().IsCancelled()) << result.status();
    EXPECT_TRUE(trace.stopped());
    EXPECT_EQ(observer.steps.size(), Narrow<std::size_t>(stop + 1));
    EXPECT_EQ(std::ranges::count(events.events, "logical", &TraceEvent::phase), stop + 1);
    const auto* initial = events.Find("initial");
    ASSERT_NE(initial, nullptr);
    EXPECT_EQ(initial->step, 1);  // Trace format retains its original numbering.
  }
}

TEST(PostUnnestingSearchTest, DefaultAndExplicitCostDeferTheSearchLikeDPhyp) {
  // Greedy starts with trips. DPccp reduces people through picked first.
  const auto stmt = sql::Parse(
      "SELECT a.k, b.k, c.k FROM people a JOIN trips b ON a.k = b.k "
      "JOIN picked c ON a.v = c.k");
  ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
  const auto catalog = FanoutCatalog();
  const auto legacy = Bind(*stmt, catalog, {.join_order = JoinOrderSearch::kDPccp});
  const auto greedy = Bind(*stmt, catalog, {.join_order = JoinOrderSearch::kGreedy});
  ASSERT_TRUE(legacy.ok()) << legacy.status();
  ASSERT_TRUE(greedy.ok()) << greedy.status();
  ASSERT_NE(Explain(*legacy), Explain(*greedy));
  const auto seed = Bind(*stmt, catalog);
  ASSERT_TRUE(seed.ok()) << seed.status();
  EXPECT_TRUE(HasDeferredOrder(seed->root));
  const auto default_plan = BindAndOptimize(*stmt, catalog);
  ASSERT_TRUE(default_plan.ok()) << default_plan.status();
  for (const auto mode :
       {JoinOrderSearch::kDPccp, JoinOrderSearch::kCost, JoinOrderSearch::kDPhyp}) {
    SCOPED_TRACE(::testing::PrintToString(mode));
    const bool deferred = mode != JoinOrderSearch::kDPccp;
    JoinSearchStats stats;
    const auto bound = Bind(*stmt, catalog, {.join_order = mode, .join_search_stats = &stats});
    ASSERT_TRUE(bound.ok()) << bound.status();
    EXPECT_EQ(Explain(*bound), Explain(deferred ? *greedy : *legacy));
    EXPECT_EQ(HasDeferredOrder(bound->root), deferred);
    EXPECT_EQ(stats.completed, 0U);
    const auto plan =
        BindAndOptimize(*stmt, catalog, {.join_order = mode, .join_search_stats = &stats});
    ASSERT_TRUE(plan.ok()) << plan.status();
    EXPECT_EQ(stats.completed, deferred ? 1U : 0U);
    EXPECT_EQ(stats.changed, stats.completed);
    EXPECT_FALSE(stats.legacy_fallback);
    EXPECT_EQ(ExplainOutput(*plan), ExplainOutput(*legacy));
    if (deferred) {
      EXPECT_EQ(Explain(*plan), Explain(*default_plan));
    }
    EXPECT_EQ(PositionMismatch(*plan), std::nullopt);
  }
}

TEST(PostUnnestingSearchTest, AggregateReadsOnlyItsInputAfterReordering) {
  const auto catalog = FanoutCatalog();
  const std::string from = " FROM picked c JOIN people a ON c.k = a.v JOIN trips b ON a.k = b.k";
  struct Case {
    std::string sql;
    int depth = 1;
    JoinKind outer = JoinKind::kInner;
  };
  for (const auto& test :
       {Case{.sql = "SELECT COUNT(DISTINCT b.v)" + from},
        // GROUP BY has a final select-list Project.
        Case{.sql = "SELECT b.v, COUNT(*)" + from + " GROUP BY b.v", .depth = 2},
        // The selective inner join moves below LEFT, changing the layout even
        // though the aggregate still reads only the nullable field.
        Case{.sql = "SELECT COUNT(b.v) FROM people a LEFT JOIN trips b ON a.k = b.k "
                    "JOIN picked c ON a.v = c.k",
             .outer = JoinKind::kLeft}}) {
    SCOPED_TRACE(test.sql);
    const auto stmt = sql::Parse(test.sql);
    ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
    JoinSearchStats stats;
    testing::TraceRecorder events;
    PlannerTrace trace(events, {.rule = "descent"});
    const BindOptions options{.join_order = JoinOrderSearch::kDPhyp,
                              .memory_limit = 1'000'000,
                              .join_search_stats = &stats};
    LogicalPlan retry;
    auto traced = options;
    traced.trace = &trace;
    trace.Start();
    const auto plan = BindAndOptimize(*stmt, catalog, traced, &retry);
    trace.Finish(plan.ok());
    ASSERT_TRUE(plan.ok()) << plan.status();
    ASSERT_EQ(stats.changed, 1U) << Explain(*plan);
    const auto* removed = events.Find("descent", "remove_permutation");
    ASSERT_NE(removed, nullptr);
    EXPECT_EQ(removed->region_id, 1U);
    EXPECT_EQ(testing::Fact(*removed, "by_id"), 1);
    ASSERT_NE(retry.root, nullptr);
    EXPECT_EQ(ExplainOutput(*plan), ExplainOutput(retry));
    EXPECT_EQ(PositionMismatch(*plan), std::nullopt);
    EXPECT_EQ(PositionMismatch(retry), std::nullopt);

    const auto* input = testing::Down(*plan->root, test.depth);
    const auto* seed = testing::Down(*retry.root, test.depth);
    const auto* join = std::get_if<JoinNode>(input);
    ASSERT_NE(join, nullptr) << Explain(*plan);
    ASSERT_NE(seed, nullptr);
    EXPECT_EQ(join->kind, test.outer);
    EXPECT_NE(OutputIds(*input), OutputIds(*seed));
    EXPECT_EQ(join->needed_above.size(), 1U);

    stats = {};
    const auto again = Optimize(*plan, options, &retry);
    ASSERT_TRUE(again.ok()) << again.status();
    EXPECT_EQ(Explain(*again), Explain(*plan));
    EXPECT_EQ(PositionMismatch(*again), std::nullopt);
    EXPECT_EQ(stats.changed, 0U);
    EXPECT_EQ(retry.root, nullptr);
  }
}

TEST(PostUnnestingSearchTest, AggregateReadsThroughSortFilterAndComputeUntilAProject) {
  const auto stmt = sql::Parse(
      "SELECT COUNT(DISTINCT CASE WHEN b.v < a.k THEN b.v END) "
      "FROM picked c JOIN people a ON c.k = a.v "
      "JOIN trips b ON a.k = b.k");
  ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
  JoinSearchStats stats;
  const BindOptions options{.join_order = JoinOrderSearch::kDPhyp,
                            .memory_limit = 1'000'000,
                            .join_search_stats = &stats};
  const auto bound = Bind(*stmt, FanoutCatalog(), options);
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto* agg = std::get_if<AggregateNode>(bound->root.get());
  ASSERT_NE(agg, nullptr) << Explain(*bound);
  ASSERT_EQ(agg->aggregates.size(), 1U);
  const auto& argument = agg->aggregates.front().arg;
  if (!argument.has_value()) {
    FAIL() << "COUNT(DISTINCT) must have an argument";
  }
  const auto& arg = *argument;
  // Both operators read the computed value, keeping the filter above the join.
  const auto filter = std::make_shared<const LogicalNode>(FilterNode{
      .input = agg->input, .predicates = {{.kind = Predicate::Kind::kIsNotNull, .column = arg}}});
  const auto sort =
      std::make_shared<const LogicalNode>(SortNode{.input = filter, .keys = {{.column = arg}}});
  for (const bool project : {false, true}) {
    SCOPED_TRACE(project);
    auto top = *agg;
    top.input = sort;
    if (project) {
      top.input = std::make_shared<const LogicalNode>(
          ProjectNode{.input = sort, .columns = {arg}, .ids = {arg.id}});
    }
    const auto seed = ResolvePositions(
        {.root = std::make_shared<const LogicalNode>(top), .output = bound->output});
    stats = {};
    LogicalPlan retry;
    const auto plan = Optimize(seed, options, &retry);
    ASSERT_TRUE(plan.ok()) << plan.status();
    ASSERT_EQ(stats.changed, 1U) << Explain(*plan);
    EXPECT_EQ(PositionMismatch(*plan), std::nullopt);
    ASSERT_NE(retry.root, nullptr);
    EXPECT_EQ(PositionMismatch(retry), std::nullopt);
    // Compare with the order at search entry, after pruning unused scan columns.
    const auto* initial = testing::FirstJoin(retry);
    ASSERT_NE(initial, nullptr);
    const auto order = OutputIds(*initial);
    const auto* sorted = std::get_if<SortNode>(testing::Down(*plan->root, project ? 2 : 1));
    ASSERT_NE(sorted, nullptr) << Explain(*plan);
    const auto* filtered = std::get_if<FilterNode>(sorted->input.get());
    ASSERT_NE(filtered, nullptr);
    const auto* computed = std::get_if<ComputeNode>(filtered->input.get());
    ASSERT_NE(computed, nullptr);
    if (project) {
      const auto* restore = std::get_if<ProjectNode>(computed->input.get());
      ASSERT_NE(restore, nullptr) << Explain(*plan);
      EXPECT_EQ(restore->ids, order);
      EXPECT_NE(OutputIds(*restore->input), order);
    } else {
      ASSERT_TRUE(std::holds_alternative<JoinNode>(*computed->input)) << Explain(*plan);
      EXPECT_NE(OutputIds(*computed->input), order);
    }
    stats = {};
    const auto again = Optimize(*plan, options);
    ASSERT_TRUE(again.ok()) << again.status();
    EXPECT_EQ(stats.changed, 0U);
    EXPECT_EQ(Explain(*again), Explain(*plan));
    EXPECT_EQ(PositionMismatch(*again), std::nullopt);
  }
}

TEST(PostUnnestingSearchTest, AggregateKeepsDerivedProjectionAliases) {
  const auto stmt = sql::Parse(
      "SELECT COUNT(DISTINCT s.z) FROM (SELECT b.v AS z FROM picked c "
      "JOIN people a ON c.k = a.v JOIN trips b ON a.k = b.k) s");
  ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
  JoinSearchStats stats;
  const auto plan = BindAndOptimize(
      *stmt, FanoutCatalog(), {.join_order = JoinOrderSearch::kDPhyp, .join_search_stats = &stats});
  ASSERT_TRUE(plan.ok()) << plan.status();
  ASSERT_EQ(stats.changed, 1U) << Explain(*plan);
  EXPECT_EQ(PositionMismatch(*plan), std::nullopt);
  const auto* project = std::get_if<ProjectNode>(testing::Down(*plan->root, 1));
  ASSERT_NE(project, nullptr) << Explain(*plan);
  ASSERT_EQ(project->ids.size(), 1U);
  ASSERT_EQ(project->columns.size(), 1U);
  EXPECT_NE(project->ids.front(), project->columns.front().id);
}

TEST(PostUnnestingSearchTest, DistinctFilterDomainsChangeTheFirstInnerJoin) {
  const auto stmt = sql::Parse(
      "SELECT b.k, b.v FROM trips b JOIN people a ON b.k = a.k JOIN tags x ON b.v = x.k "
      "WHERE a.v < 5 AND x.color = 1 AND x.code = 1");
  ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
  for (const bool same_range : {false, true}) {
    SCOPED_TRACE(same_range);
    auto catalog = FanoutCatalog();
    auto tags = std::make_shared<testing::FakeTable>(
        arrow::schema({arrow::field("k", arrow::int64()), arrow::field("color", arrow::int64()),
                       arrow::field("code", arrow::int64())}),
        100);
    tags->WithStats(0, 0, {.min = 0, .max = 99, .rows = 100});
    tags->WithStats(0, 1, {.min = 0, .max = 9, .rows = 100});
    tags->WithStats(0, 2, {.min = 0, .max = same_range ? 9 : 4, .rows = 100});
    ASSERT_TRUE(catalog.Register("tags", tags).ok());
    JoinSearchStats stats;
    const auto plan = BindAndOptimize(
        *stmt, catalog, {.join_order = JoinOrderSearch::kDPhyp, .join_search_stats = &stats});
    ASSERT_TRUE(plan.ok()) << plan.status();
    ASSERT_EQ(stats.completed, 1U);
    EXPECT_FALSE(stats.legacy_fallback);
    EXPECT_EQ(PositionMismatch(*plan), std::nullopt);
    const auto* top = testing::FirstJoin(*plan);
    ASSERT_NE(top, nullptr);
    const auto* first = std::get_if<JoinNode>(top->left.get());
    if (first == nullptr) {
      first = std::get_if<JoinNode>(top->right.get());
    }
    ASSERT_NE(first, nullptr) << Explain(*plan);
    // Distinct ranges leave two tags, identical ranges ten. Five people
    // compete with them for the first join, with four trips per key.
    EXPECT_EQ(first->estimate, same_range ? 20 : 8) << Explain(*plan);
  }
}

TEST(PostUnnestingSearchTest, BinarySeedPreservesOrientationAndRatio) {
  const auto catalog = testing::MakeCatalog();
  for (const auto* query : {"SELECT a.i16 FROM ok a JOIN t b ON a.i16 = b.i16",
                            "SELECT a.i16 FROM t a JOIN u b ON a.i16 = b.i16",
                            "SELECT a.i16 FROM u a JOIN t b ON a.i16 = b.i16",
                            "SELECT a.i16 FROM u a JOIN u b ON a.i16 = b.i16"}) {
    SCOPED_TRACE(query);
    const auto stmt = sql::Parse(query);
    ASSERT_TRUE(stmt.has_value());
    for (const int64_t ratio : {100, 2000}) {
      const auto dpccp =
          Bind(*stmt, catalog, {.build_side_ratio = ratio, .join_order = JoinOrderSearch::kDPccp});
      const auto seed =
          Bind(*stmt, catalog, {.build_side_ratio = ratio, .join_order = JoinOrderSearch::kDPhyp});
      ASSERT_TRUE(dpccp.ok()) << dpccp.status();
      ASSERT_TRUE(seed.ok()) << seed.status();
      EXPECT_EQ(Explain(*seed), Explain(*dpccp));
    }
  }
}

TEST(PostUnnestingSearchTest, OutermostSliceOpensEachInputOnceAndUsesTheFinalOrder) {
  const auto tables = FanoutCatalog();
  int opens = 0;
  const Catalog catalog([&](const std::string& path) -> arrow::Result<std::shared_ptr<Table>> {
    ++opens;
    return tables.Find(path);
  });
  const std::string three =
      "SELECT a.k FROM 'people' a JOIN 'trips' b ON a.k = b.k "
      "JOIN 'picked' c ON a.v = c.k";
  const std::string exists = " WHERE EXISTS (SELECT 1 FROM 'visits' v WHERE v.k = q.k)";
  struct Case {
    std::string sql;
    int tables = 3;
  };
  for (const auto& [query, tables_read] :
       {Case{.sql = three + " LIMIT 0"}, Case{.sql = three + " LIMIT 1"},
        Case{.sql = three + " OFFSET 1"}, Case{.sql = three + " ORDER BY a.k LIMIT 1 OFFSET 2"},
        Case{
            .sql = std::format(
                "SELECT k FROM ({} UNION ALL SELECT k FROM 'visits') q WHERE k = 1 LIMIT 1", three),
            .tables = 4},
        // A computed tag stays hidden behind the projection. If it becomes
        // visible, this filter could prune the only multiway arm (ADR 0044).
        Case{.sql = "SELECT k FROM (SELECT a.k, CAST(2 AS BIGINT) AS tag FROM 'people' a "
                    "JOIN 'trips' b ON a.k = b.k JOIN 'picked' c ON a.v = c.k "
                    "UNION ALL SELECT k, v FROM 'visits') q WHERE tag = 3 LIMIT 1",
             .tables = 4},
        Case{.sql = std::format("SELECT k FROM ({}) q{} OFFSET 1", three, exists), .tables = 4},
        Case{.sql = std::format("WITH q AS ({}) SELECT k FROM q{} LIMIT 1", three, exists),
             .tables = 4}}) {
    SCOPED_TRACE(query);
    const auto stmt = sql::Parse(query);
    ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
    opens = 0;
    const auto control = BindAndOptimize(*stmt, catalog, {.join_order = JoinOrderSearch::kDPccp});
    ASSERT_TRUE(control.ok()) << control.status();
    ASSERT_EQ(opens, tables_read);

    // Raw binding still makes a provisional plan. Only the complete
    // statement planner can select DPccp before opening any tables.
    const auto seed = Bind(*stmt, catalog, {.join_order = JoinOrderSearch::kDPhyp});
    ASSERT_TRUE(seed.ok()) << seed.status();
    ASSERT_TRUE(HasDeferredOrder(seed->root));
    EXPECT_TRUE(Optimize(*seed, {.join_order = JoinOrderSearch::kDPhyp}).status().IsInvalid());

    for (const bool observe : {false, true}) {
      opens = 0;
      JoinSearchStats stats;
      JoinSearchDetails trace;
      LogicalPlan retry = *seed;
      const auto plan = BindAndOptimize(*stmt, catalog,
                                        {.join_order = JoinOrderSearch::kDPhyp,
                                         .join_search_stats = observe ? &stats : nullptr,
                                         .join_search_details = observe ? &trace : nullptr},
                                        &retry);
      ASSERT_TRUE(plan.ok()) << plan.status();
      EXPECT_EQ(opens, tables_read);
      EXPECT_EQ(Explain(*plan), Explain(*control));
      EXPECT_EQ(OutputIds(*plan->root), OutputIds(*control->root));
      EXPECT_EQ(PositionMismatch(*plan), std::nullopt);
      EXPECT_FALSE(HasDeferredOrder(plan->root));
      EXPECT_EQ(retry.root, nullptr);
      if (observe) {
        EXPECT_FALSE(stats.NeedsLegacyPlan());
        EXPECT_FALSE(stats.legacy_fallback);
        EXPECT_EQ(stats.search_ns, 0);
        EXPECT_EQ(trace.direct_reason, JoinSearchReason::kLimitBarrier);
        EXPECT_EQ(trace.fallback_reason, JoinSearchReason::kNone);
        EXPECT_EQ(trace.trials, 0U);
        EXPECT_EQ(trace.provisional_ns, 0);
        EXPECT_EQ(trace.replan_ns, 0);
      }
    }
  }
}

TEST(PostUnnestingSearchTest, OutermostSliceFindsTheFinalOrderUnderASemiJoinOrCte) {
  const auto catalog = FanoutCatalog();
  const std::string three =
      "SELECT a.k FROM people a JOIN trips b ON a.k = b.k JOIN picked c ON a.v = c.k";
  for (const bool correlated : {false, true}) {
    const auto query = correlated
                           ? std::format(
                                 "{} WHERE EXISTS (SELECT 1 FROM visits d JOIN picked e "
                                 "ON d.v = e.k WHERE d.k = a.v) LIMIT 1",
                                 three)
                           : std::format("WITH q AS ({} LIMIT 5) SELECT k FROM q LIMIT 1", three);
    SCOPED_TRACE(query);
    const auto stmt = sql::Parse(query);
    ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
    const auto control = BindAndOptimize(*stmt, catalog, {.join_order = JoinOrderSearch::kDPccp});
    ASSERT_TRUE(control.ok()) << control.status();
    JoinSearchDetails trace;
    const auto plan = BindAndOptimize(
        *stmt, catalog, {.join_order = JoinOrderSearch::kDPhyp, .join_search_details = &trace});
    ASSERT_TRUE(plan.ok()) << plan.status();
    EXPECT_EQ(Explain(*plan), Explain(*control));
    EXPECT_EQ(trace.direct_reason, JoinSearchReason::kLimitBarrier);
    EXPECT_EQ(trace.trials, 0U);
    EXPECT_EQ(trace.fallback_reason, JoinSearchReason::kNone);
    if (correlated) {
      const auto* semi = testing::FirstJoin(*plan);
      ASSERT_NE(semi, nullptr);
      ASSERT_EQ(semi->kind, JoinKind::kSemi);
      EXPECT_TRUE(HasJoinOrder(semi->left, JoinOrderSource::kDPccp));
    }
  }
}

TEST(PostUnnestingSearchTest, SliceChecksConnectedComponentsAndOnlyReachableUnionBranches) {
  const auto catalog = FanoutCatalog();
  const auto check = [&](const std::string& query, bool direct, bool fallback) {
    SCOPED_TRACE(query);
    const auto stmt = sql::Parse(query);
    ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
    JoinSearchStats stats;
    JoinSearchDetails trace{.provisional_ns = -1};
    const auto plan = BindAndOptimize(*stmt, catalog,
                                      {.join_order = JoinOrderSearch::kDPhyp,
                                       .join_search_stats = &stats,
                                       .join_search_details = &trace});
    ASSERT_TRUE(plan.ok()) << plan.status();
    EXPECT_EQ(trace.direct_reason,
              direct ? JoinSearchReason::kLimitBarrier : JoinSearchReason::kNone);
    EXPECT_EQ(stats.legacy_fallback, fallback);
    EXPECT_EQ(trace.trials, direct ? 0U : 1U);
    // A retained trial also records provisional time. A coarse clock may return zero.
    EXPECT_GE(trace.provisional_ns, 0);
    if (!fallback) {
      EXPECT_EQ(trace.fallback_reason, JoinSearchReason::kNone);
      EXPECT_EQ(trace.replan_ns, 0);
    }
  };
  const std::string three =
      "SELECT a.k FROM people a JOIN trips b ON a.k = b.k JOIN picked c ON a.v = c.k";
  check(three + " CROSS JOIN visits v LIMIT 1", true, false);
  check("SELECT a.k FROM people a JOIN trips b ON a.k = b.k LIMIT 1", false, false);
  check("SELECT a.k FROM people a JOIN trips b ON a.k = b.k CROSS JOIN picked c LIMIT 1", false,
        false);
  std::string wide = "SELECT p.k FROM people p";
  for (int i = 0; i < 12; ++i) {
    wide += std::format(" JOIN trips t{0} ON p.k = t{0}.k", i);
  }
  check(wide + " LIMIT 1", false, false);
  check(
      "WITH unused AS (SELECT k FROM visits UNION ALL SELECT k FROM people) " + three + " LIMIT 1",
      true, false);
  check("SELECT k FROM (" + three + " UNION ALL SELECT k FROM visits) q LIMIT 1", true, false);
  // Only the first arm has a tag. Both a widened integer and a retyped
  // NULL remain visible to the pruning pass. These filters keep that arm.
  const std::string arms =
      " AS tag FROM people a JOIN trips b ON a.k = b.k JOIN picked c ON a.v = c.k "
      "UNION ALL SELECT k, v FROM visits";
  check("SELECT k FROM (SELECT a.k, 2" + arms + ") q WHERE tag = 2 LIMIT 1", false, true);
  check("SELECT k FROM (SELECT a.k, NULL" + arms + ") q WHERE tag IS NULL LIMIT 1", false, true);
  // This filter reaches the union only after group-filter pushdown.
  check("SELECT k FROM (SELECT k, tag FROM (SELECT a.k, 2" + arms +
            ") u GROUP BY k, tag) q WHERE tag = 1 LIMIT 1",
        false, false);
  // A compound with no multiway component cannot lose the outer block's order.
  check(
      "WITH u AS (SELECT k, 1 AS tag FROM people UNION ALL SELECT k, 2 FROM visits) "
      "SELECT a.k FROM u a JOIN trips b ON a.k = b.k JOIN picked c ON b.v = c.k "
      "WHERE a.tag = 1 LIMIT 1",
      true, false);
  check("SELECT p.k FROM people p WHERE EXISTS (SELECT 1 FROM (" + three +
            ") q WHERE q.k = p.k) LIMIT 1",
        false, true);
  // The tag filter removes the only branch with a provisional order.
  check(
      "SELECT k FROM (SELECT k, 1 AS tag FROM visits UNION ALL SELECT a.k, 2 AS tag "
      "FROM people a JOIN trips b ON a.k = b.k JOIN picked c ON a.v = c.k) q "
      "WHERE tag = 1 LIMIT 1",
      false, false);
}

TEST(PostUnnestingSearchTest, SliceChecksPlacementIfPushdownRemovesTheDeferredArm) {
  const auto catalog = FanoutCatalog();
  for (const int tag : {1, 2}) {
    SCOPED_TRACE(tag);
    // The filter reaches the UNION only after group-filter pushdown. When
    // it removes the provisional order, LIMIT alone no longer forces a
    // rebind. The original placement still needs its checked argument.
    const auto stmt =
        sql::Parse(std::format("SELECT k FROM (SELECT k, tag FROM ("
                               "SELECT MIN(CAST(v.v AS SMALLINT)) AS k, 1 AS tag "
                               "FROM visits v JOIN picked p ON v.k = p.k GROUP BY p.k "
                               "UNION ALL SELECT CAST(a.k AS SMALLINT), 2 AS tag FROM people a "
                               "JOIN trips b ON a.k = b.k JOIN picked c ON a.v = c.k"
                               ") u GROUP BY k, tag) q WHERE tag = {} LIMIT 1",
                               tag));
    ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
    const auto control = BindAndOptimize(*stmt, catalog, {.join_order = JoinOrderSearch::kDPccp});
    ASSERT_TRUE(control.ok()) << control.status();
    JoinSearchStats stats;
    JoinSearchDetails trace;
    const auto plan = BindAndOptimize(*stmt, catalog,
                                      {.join_order = JoinOrderSearch::kDPhyp,
                                       .join_search_stats = &stats,
                                       .join_search_details = &trace});
    ASSERT_TRUE(plan.ok()) << plan.status();
    EXPECT_EQ(Explain(*plan), Explain(*control));
    EXPECT_TRUE(stats.legacy_fallback);
    EXPECT_EQ(trace.fallback_reason,
              tag == 1 ? JoinSearchReason::kAggregatePlacement : JoinSearchReason::kLimitBarrier);
    EXPECT_EQ(trace.trials, 1U);
  }
}

TEST(PostUnnestingSearchTest, RemovedUnionArmDoesNotForceARebindForCheckedPlacement) {
  const auto catalog = FanoutCatalog();
  const auto stmt = sql::Parse(
      "SELECT k FROM (SELECT MIN(CAST(v.v AS SMALLINT)) AS k, 1 AS tag "
      "FROM visits v JOIN picked p ON v.k = p.k GROUP BY p.k "
      "UNION ALL SELECT CAST(a.k AS SMALLINT), 2 AS tag FROM people a "
      "JOIN trips b ON a.k = b.k JOIN picked c ON a.v = c.k) q WHERE tag = 1 LIMIT 1");
  ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
  const auto seed = Bind(*stmt, catalog, {.join_order = JoinOrderSearch::kDPhyp});
  ASSERT_TRUE(seed.ok()) << seed.status();
  ASSERT_TRUE(HasDeferredOrder(seed->root));
  const auto control = BindAndOptimize(*stmt, catalog, {.join_order = JoinOrderSearch::kDPccp});
  ASSERT_TRUE(control.ok()) << control.status();
  JoinSearchStats stats;
  JoinSearchDetails trace;
  const auto plan = BindAndOptimize(*stmt, catalog,
                                    {.join_order = JoinOrderSearch::kDPhyp,
                                     .join_search_stats = &stats,
                                     .join_search_details = &trace});
  ASSERT_TRUE(plan.ok()) << plan.status();
  EXPECT_EQ(Explain(*plan), Explain(*control));
  EXPECT_EQ(trace.direct_reason, JoinSearchReason::kAggregatePlacement);
  EXPECT_FALSE(stats.legacy_fallback);
  EXPECT_EQ(trace.trials, 0U);
}

TEST(PostUnnestingSearchTest, UnprovedOrderRebindsWithTheOriginalErrorAndLimitBoundaries) {
  const auto catalog = FanoutCatalog();
  for (const auto* query :
       {"SELECT d.k FROM (SELECT a.k FROM people a JOIN trips b ON a.k = b.k "
        "JOIN picked c ON a.v = c.k LIMIT 1) d",
        "SELECT a.k FROM people a JOIN trips b ON a.k = b.k "
        "AND CAST(a.v * 40000 + b.v AS SMALLINT) >= 0 JOIN picked c ON a.v = c.k"}) {
    SCOPED_TRACE(query);
    const auto stmt = sql::Parse(query);
    ASSERT_TRUE(stmt.has_value());
    const auto control = BindAndOptimize(*stmt, catalog, {.join_order = JoinOrderSearch::kDPccp});
    const auto greedy = BindAndOptimize(*stmt, catalog, {.join_order = JoinOrderSearch::kGreedy});
    ASSERT_TRUE(control.ok()) << control.status();
    ASSERT_TRUE(greedy.ok()) << greedy.status();
    ASSERT_NE(Explain(*greedy), Explain(*control));
    JoinSearchStats stats;
    const auto plan = BindAndOptimize(
        *stmt, catalog, {.join_order = JoinOrderSearch::kDPhyp, .join_search_stats = &stats});
    ASSERT_TRUE(plan.ok()) << plan.status();
    EXPECT_TRUE(stats.unproved_order);
    EXPECT_TRUE(stats.legacy_fallback);
    BindOptions mode{.join_order = JoinOrderSearch::kDPhyp};
    const auto seed = Bind(*stmt, catalog, mode);
    ASSERT_TRUE(seed.ok()) << seed.status();
    const auto raw = Optimize(*seed, mode);
    ASSERT_TRUE(raw.status().IsInvalid()) << raw.status();
    const auto default_seed = Bind(*stmt, catalog);
    ASSERT_TRUE(default_seed.ok()) << default_seed.status();
    ASSERT_TRUE(HasDeferredOrder(default_seed->root));
    EXPECT_EQ(Optimize(*default_seed).status(), raw.status());
    const auto default_plan = BindAndOptimize(*stmt, catalog);
    ASSERT_TRUE(default_plan.ok()) << default_plan.status();
    EXPECT_EQ(Explain(*default_plan), Explain(*control));
    JoinSearchStats observed;
    mode.join_search_stats = &observed;
    EXPECT_EQ(Optimize(*seed, mode).status(), raw.status());
    EXPECT_TRUE(observed.unproved_order);
    EXPECT_EQ(stats.changed, 0U);
    EXPECT_EQ(Explain(*plan), Explain(*control));
    EXPECT_EQ(PositionMismatch(*plan), std::nullopt);
  }
}

Catalog ReversedParentCatalog(const std::shared_ptr<arrow::DataType>& sibling_type,
                              std::optional<int64_t> sibling_min) {
  Catalog catalog;
  const auto add = [&](const char* name, int64_t rows, int64_t k,
                       const std::shared_ptr<arrow::DataType>& type, std::optional<int64_t> v) {
    auto table = std::make_shared<testing::FakeTable>(
        arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", type)}), rows);
    table->WithStats(0, 0, {.min = k, .max = k + 1, .rows = rows});
    if (v) {
      table->WithStats(0, 1, {.min = *v, .max = *v + 1, .rows = rows});
    }
    EXPECT_TRUE(catalog.Register(name, table).ok());
  };
  add("a", 6, 0, arrow::int64(), 0);
  add("b", 3, 2, arrow::int64(), 0);
  add("c", 3, 0, arrow::int64(), 0);
  add("d", 13, 0, sibling_type, sibling_min);
  return catalog;
}

TEST(PostUnnestingSearchTest, DeferredChildEstimateCanReverseAnUnsafeParentBuild) {
  const auto catalog = ReversedParentCatalog(arrow::int64(), 40000);
  // Each key domain has size two. DPccp joins b and c first (4 rows, then 12).
  // Greedy joins a and b first (9 rows, then 13). The latter ties d, so the parent
  // builds d and evaluates its failing cast. Building s instead finds no matching
  // keys between a and b and skips d entirely.
  // Grouping isolates the parent as a single INNER. The group bound of 3^3
  // leaves both estimates intact, so the same build reversal still matters.
  for (const bool grouped : {false, true}) {
    SCOPED_TRACE(grouped);
    const auto stmt = sql::Parse(std::format(
        "SELECT t.x FROM (SELECT a.k FROM a JOIN b ON a.k = b.k JOIN c ON b.v = c.k{}) s "
        "JOIN (SELECT k, CAST(v AS SMALLINT) AS x FROM d) t ON s.k = t.k",
        grouped ? " GROUP BY a.k, a.v, b.v" : ""));
    ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
    const auto cost = Bind(*stmt, catalog, {.join_order = JoinOrderSearch::kDPccp});
    const auto seed = Bind(*stmt, catalog, {.join_order = JoinOrderSearch::kDPhyp});
    ASSERT_TRUE(cost.ok()) << cost.status();
    ASSERT_TRUE(seed.ok()) << seed.status();
    ASSERT_NE(testing::FirstJoin(*cost), nullptr);
    ASSERT_NE(testing::FirstJoin(*seed), nullptr);
    ASSERT_EQ(testing::FirstJoin(*cost)->build, BuildSide::kLeft) << Explain(*cost);
    ASSERT_EQ(testing::FirstJoin(*seed)->build, BuildSide::kRight) << Explain(*seed);

    const auto control = BindAndOptimize(*stmt, catalog, {.join_order = JoinOrderSearch::kDPccp});
    JoinSearchStats stats;
    JoinSearchDetails trace;
    const auto plan = BindAndOptimize(*stmt, catalog,
                                      {.join_order = JoinOrderSearch::kDPhyp,
                                       .join_search_stats = &stats,
                                       .join_search_details = &trace});
    ASSERT_TRUE(control.ok()) << control.status();
    ASSERT_TRUE(plan.ok()) << plan.status();
    EXPECT_TRUE(stats.unproved_order);
    EXPECT_TRUE(stats.legacy_fallback);
    EXPECT_EQ(Explain(*plan), Explain(*control));
    EXPECT_EQ(PositionMismatch(*plan), std::nullopt);
    if (grouped) {
      EXPECT_EQ(trace.fallback_reason, JoinSearchReason::kDeclinedParent);
      ASSERT_EQ(trace.barriers.size(), 1U);
      EXPECT_TRUE(trace.barriers.front().caused_fallback);
      ASSERT_EQ(trace.regions.size(), 2U);
      EXPECT_EQ(trace.regions[0].reason, JoinSearchReason::kSingleInner);
      EXPECT_EQ(trace.regions[0].inputs, 2U);
      EXPECT_FALSE(trace.regions[0].caused_fallback);
      EXPECT_EQ(trace.regions[1].outcome, "blocked");
      EXPECT_EQ(trace.regions[1].inputs, 3U);
      EXPECT_TRUE(trace.regions[1].has_deferred_order);
    }
  }
}

TEST(PostUnnestingSearchTest, DecimalWideningOnASkippableSiblingNeedsPhysicalBounds) {
  // Both the explicit cast and the selected CASE arm rescale d.v by ten.
  // A file can hold 10000 unscaled in DECIMAL(4,2). That would overflow
  // DECIMAL(5,3) on the greedy build, but DPccp's empty build skips d.
  const auto check = [](const char* value, std::optional<int64_t> min, bool safe) {
    SCOPED_TRACE(value);
    SCOPED_TRACE(::testing::PrintToString(min));
    const auto catalog = ReversedParentCatalog(arrow::decimal128(4, 2), min);
    const auto stmt = sql::Parse(
        std::format("SELECT t.x FROM (SELECT a.k FROM a JOIN b ON a.k = b.k JOIN c ON b.v = c.k "
                    "GROUP BY a.k, a.v, b.v) s JOIN (SELECT k, {} AS x FROM d) t ON s.k = t.k",
                    value));
    ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
    const auto seed = Bind(*stmt, catalog, {.join_order = JoinOrderSearch::kDPhyp});
    ASSERT_TRUE(seed.ok()) << seed.status();
    ASSERT_EQ(seed->output.size(), 1U);
    ASSERT_EQ(seed->output.front().type, LogicalType::Decimal(5, 3));
    ASSERT_NE(testing::FirstJoin(*seed), nullptr);
    ASSERT_EQ(testing::FirstJoin(*seed)->build, BuildSide::kRight);
    JoinSearchStats stats;
    JoinSearchDetails trace;
    const auto plan = BindAndOptimize(*stmt, catalog,
                                      {.join_order = JoinOrderSearch::kDPhyp,
                                       .join_search_stats = &stats,
                                       .join_search_details = &trace});
    ASSERT_TRUE(plan.ok()) << plan.status();
    EXPECT_EQ(stats.legacy_fallback, !safe);
    EXPECT_EQ(stats.completed, safe ? 1U : 0U);
    EXPECT_EQ(trace.fallback_reason,
              safe ? JoinSearchReason::kNone : JoinSearchReason::kDeclinedParent);
    if (!safe) {
      const auto control = BindAndOptimize(*stmt, catalog, {.join_order = JoinOrderSearch::kDPccp});
      ASSERT_TRUE(control.ok()) << control.status();
      ASSERT_NE(testing::FirstJoin(*control), nullptr);
      ASSERT_EQ(testing::FirstJoin(*control)->build, BuildSide::kLeft);
      EXPECT_EQ(Explain(*plan), Explain(*control));
    }
  };
  for (const auto* value : {"CAST(v AS DECIMAL(5,3))", "CASE WHEN k = 0 THEN v ELSE 1.234 END"}) {
    check(value, std::nullopt, false);
    check(value, -10000, false);
    check(value, 9999, false);
    check(value, 9998, true);
  }
}

TEST(PostUnnestingSearchTest, DecimalResidualCanBlockTraversalIntoAGroupedChild) {
  // Bind a final child order so the parent residual alone decides whether
  // traversal may reach the three-way join below the group.
  const auto stmt = sql::Parse(
      "SELECT g.k FROM (SELECT x.k, x.v FROM d x JOIN a ON x.k = a.k "
      "JOIN c ON a.v = c.k GROUP BY x.k, x.v) g JOIN d ON g.k = d.k "
      "AND CAST(g.v AS DECIMAL(5,3)) < CAST(d.v AS DECIMAL(5,3))");
  ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
  for (const bool bounded : {false, true}) {
    SCOPED_TRACE(bounded);
    const auto min = bounded ? std::optional<int64_t>{9998} : std::nullopt;
    const auto catalog = ReversedParentCatalog(arrow::decimal128(4, 2), min);
    const auto seed = Bind(*stmt, catalog, {.join_order = JoinOrderSearch::kDPccp});
    ASSERT_TRUE(seed.ok()) << seed.status();
    ASSERT_FALSE(HasDeferredOrder(seed->root));
    JoinSearchStats stats;
    JoinSearchDetails trace;
    const BindOptions options{.join_order = JoinOrderSearch::kDPhyp,
                              .join_search_stats = &stats,
                              .join_search_details = &trace};
    RowEstimates estimates;
    const auto result = SearchJoinRegions(seed->root, estimates, options, {});
    ASSERT_EQ(trace.regions.size(), 2U);
    EXPECT_EQ(trace.regions[0].reason, JoinSearchReason::kSingleInner);
    EXPECT_EQ(trace.regions[1].inputs, 3U);
    if (bounded) {
      EXPECT_TRUE(trace.barriers.empty());
      EXPECT_EQ(stats.completed, 1U);
    } else {
      EXPECT_EQ(result, seed->root);
      ASSERT_EQ(trace.barriers.size(), 1U);
      EXPECT_EQ(trace.barriers.front().reason, JoinSearchReason::kUnsafeResidual);
      EXPECT_EQ(trace.regions[1].reason, JoinSearchReason::kAncestorBarrier);
      EXPECT_EQ(stats.completed, 0U);
    }
  }
}

constexpr auto kFanout =
    " FROM people a JOIN trips b ON a.k = b.k "
    "WHERE EXISTS (SELECT 1 FROM visits d WHERE d.k = a.v)";

struct DPhypEvents final : PlannerTraceSink {
  std::vector<TraceEvent> records;

  void OnEvent(const TraceEvent& event) override {
    if (event.phase == "dphyp") {
      records.push_back(event);
    }
  }

  bool Saw(std::string_view rule, std::string_view reason) const {
    return std::ranges::any_of(records, [&](const TraceEvent& event) {
      return event.rule == rule && event.reason == reason;
    });
  }

  // Replacing an entry with a cheaper plan does not grow the work-only memo.
  // Frontier searches can also evict previously inserted candidates.
  int64_t MemoEntries() const {
    const auto inserts = std::ranges::count_if(records, [](const TraceEvent& event) {
      return event.rule == "memo" && event.reason == "insert";
    });
    return inserts - std::ranges::count(records, "evict", &TraceEvent::rule);
  }
};

int64_t Metric(const TraceEvent& event, std::string_view name) {
  const auto item = std::ranges::find(event.evidence, name, &TraceNumber::key);
  if (item == event.evidence.end()) {
    ADD_FAILURE() << event.rule << " lacks " << name;
    return -1;
  }
  return item->value;
}

// Diagnostics number only join-search trials. The trace also numbers sharing
// trials for the other rewrites, so match by the pass that ran the search.
void ExpectSearchDiagnostics(const testing::TraceRecorder& trace, const JoinSearchDetails& details,
                             const JoinSearchStats& stats) {
  std::vector<uint64_t> trials;
  for (const auto& event : trace.events) {
    if (event.rule == "search_join_regions" && event.outcome != TraceOutcome::kSkipped) {
      EXPECT_NE(event.trial_id, 0U);
      trials.push_back(event.trial_id);
    }
  }
  ASSERT_EQ(trials.size(), details.trials);
  const auto* superseded = trace.Find("attempt", "superseded");
  EXPECT_EQ(superseded != nullptr, stats.legacy_fallback);
  if (stats.legacy_fallback) {
    const auto* rebind = trace.Find("rebind_dpccp", JoinSearchReasonName(details.fallback_reason));
    ASSERT_NE(rebind, nullptr);
    ASSERT_NE(superseded, nullptr);
    EXPECT_EQ(rebind->attempt_id, superseded->attempt_id);
    EXPECT_NE(trace.Find("discard_attempt", details.fallback_stage, rebind->attempt_id), nullptr);
    EXPECT_NE(trace.Find("attempt", "begin", rebind->attempt_id + 1), nullptr);
  }

  std::size_t regions = 0;
  std::size_t barriers = 0;
  JoinSearchStats totals;
  for (const auto& event : trace.events) {
    if (event.phase != "dphyp" || (event.rule != "region" && event.rule != "barrier")) {
      continue;
    }
    SCOPED_TRACE(event.event_id);
    EXPECT_GT(event.node_id, 0U);
    EXPECT_EQ(Metric(event, "node_id"), Narrow<int64_t>(event.node_id));
    if (event.rule == "barrier") {
      ASSERT_LT(barriers, details.barriers.size());
      const auto& stop = details.barriers[barriers++];
      ASSERT_GE(stop.trial, 1U);
      ASSERT_LE(stop.trial, trials.size());
      EXPECT_EQ(event.trial_id, trials[stop.trial - 1]);
      EXPECT_EQ(event.region_id, 0U);
      EXPECT_EQ(event.outcome, TraceOutcome::kRejected);
      EXPECT_EQ(event.reason, JoinSearchReasonName(stop.reason));
      EXPECT_EQ(Metric(event, "fallback"), stop.caused_fallback);
      continue;
    }
    ASSERT_LT(regions, details.regions.size());
    const auto& region = details.regions[regions++];
    ASSERT_GE(region.trial, 1U);
    ASSERT_LE(region.trial, trials.size());
    EXPECT_EQ(event.trial_id, trials[region.trial - 1]);
    EXPECT_EQ(event.region_id, region.id);
    EXPECT_EQ(event.reason, JoinSearchReasonName(region.reason));
    EXPECT_EQ(Metric(event, "deferred"), region.has_deferred_order);
    EXPECT_EQ(Metric(event, "fallback"), region.caused_fallback);
    EXPECT_EQ(Metric(event, "inputs"), Narrow<int64_t>(region.inputs));
    EXPECT_EQ(Metric(event, "joins"), Narrow<int64_t>(region.joins));
    EXPECT_EQ(Metric(event, "hyperedges"), Narrow<int64_t>(region.hyperedges));
    EXPECT_EQ(Metric(event, "work"), Narrow<int64_t>(region.work));
    EXPECT_EQ(Metric(event, "pairs"), Narrow<int64_t>(region.pairs));
    EXPECT_EQ(Metric(event, "entries"), Narrow<int64_t>(region.entries));
    EXPECT_EQ(Metric(event, "initial_cost"), region.initial_cost.value_or(-1));
    EXPECT_EQ(Metric(event, "best_cost"), region.best_cost.value_or(-1));
    EXPECT_EQ(Metric(event, "initial_peak_bytes"), region.initial_peak_bytes.value_or(-1));
    EXPECT_EQ(Metric(event, "best_peak_bytes"), region.best_peak_bytes.value_or(-1));

    // A local winner still counts as work if its trial or entire attempt is discarded.
    const auto terminal = std::ranges::find_if(trace.events, [&](const TraceEvent& end) {
      return end.rule == "trial" && end.trial_id == event.trial_id &&
             end.attempt_id == event.attempt_id && end.reason != "begin";
    });
    ASSERT_NE(terminal, trace.events.end());
    EXPECT_GT(terminal->event_id, event.event_id);
    EXPECT_EQ(event.outcome == TraceOutcome::kApplied, region.outcome == "reordered");
    EXPECT_EQ(event.outcome == TraceOutcome::kUnchanged, region.outcome == "unchanged");
    EXPECT_EQ(event.outcome == TraceOutcome::kSkipped, region.stage == "inventory");
    const bool retained = event.outcome == TraceOutcome::kApplied &&
                          terminal->reason == "retained" &&
                          (superseded == nullptr || superseded->attempt_id != event.attempt_id);
    EXPECT_EQ(retained, region.retained);
    totals.work += region.work;
    totals.pairs += region.pairs;
    totals.entries += region.entries;
    if (event.outcome == TraceOutcome::kApplied || event.outcome == TraceOutcome::kUnchanged) {
      ++totals.completed;
    }
    if (retained) {
      ++totals.changed;
    }
  }
  EXPECT_EQ(regions, details.regions.size());
  EXPECT_EQ(barriers, details.barriers.size());
  EXPECT_EQ(totals.work, stats.work);
  EXPECT_EQ(totals.pairs, stats.pairs);
  EXPECT_EQ(totals.entries, stats.entries);
  EXPECT_EQ(totals.completed, stats.completed);
  EXPECT_EQ(totals.changed, stats.changed);
}

TEST(PostUnnestingSearchTest, TracesDirectedEligibilityAndMemoWithoutChangingBenchmarkDetails) {
  const auto stmt = sql::Parse(std::string{"SELECT a.k"} + kFanout);
  ASSERT_TRUE(stmt.has_value());
  const auto catalog = FanoutCatalog();
  const auto normal = BindAndOptimize(*stmt, catalog);
  ASSERT_TRUE(normal.ok()) << normal.status();
  DPhypEvents events;
  PlannerTrace trace(events, {.level = TraceLevel::kSearch});
  JoinSearchDetails details;
  trace.Start();
  const auto traced =
      BindAndOptimize(*stmt, catalog, {.join_search_details = &details, .trace = &trace});
  trace.Finish(traced.ok());
  ASSERT_TRUE(traced.ok()) << traced.status();
  EXPECT_EQ(Explain(*normal), Explain(*traced));
  ASSERT_EQ(details.regions.size(), 1U);
  const auto& region = details.regions.front();
  EXPECT_EQ(std::ranges::count(events.records, "vertex", &TraceEvent::rule), 3);
  EXPECT_EQ(std::ranges::count(events.records, "hyperedge", &TraceEvent::rule), 2);
  EXPECT_TRUE(events.Saw("enumerator", "directed"));
  EXPECT_TRUE(events.Saw("region_entry", "directed"));
  EXPECT_TRUE(events.Saw("eligibility", "endpoints"));
  EXPECT_TRUE(events.Saw("orientation", "eligible"));
  EXPECT_TRUE(events.Saw("descent", "region_owns_subsets"));
  EXPECT_TRUE(events.Saw("hyperedge", "operator_bundle"));
  EXPECT_TRUE(events.Saw("split", "ineligible_orientation"));
  EXPECT_TRUE(events.Saw("memo", "insert"));
  EXPECT_TRUE(events.Saw("winner", "best_memo_entry"));
  EXPECT_TRUE(events.Saw("reconstruct", "executable_build"));
  ASSERT_FALSE(events.records.empty());
  for (const auto& event : events.records) {
    EXPECT_EQ(event.region_id, region.id);
    if (event.rule == "hyperedge") {
      EXPECT_GT(Metric(event, "left"), 0);
      EXPECT_GT(Metric(event, "right"), 0);
      EXPECT_EQ(Narrow<uint64_t>(Metric(event, "left")) & Narrow<uint64_t>(Metric(event, "right")),
                0U);
    }
    if (event.rule == "memo" && Metric(event, "left") != 0) {
      EXPECT_EQ(Narrow<uint64_t>(Metric(event, "set")),
                Narrow<uint64_t>(Metric(event, "left")) | Narrow<uint64_t>(Metric(event, "right")));
      EXPECT_GT(Metric(event, "candidate"), Metric(event, "left_candidate"));
      EXPECT_GT(Metric(event, "candidate"), Metric(event, "right_candidate"));
    }
  }
  const auto& decision = events.records.back();
  EXPECT_EQ(decision.rule, "region");
  EXPECT_EQ(decision.outcome, TraceOutcome::kApplied);
  EXPECT_EQ(decision.reason, JoinSearchReasonName(region.reason));
  EXPECT_EQ(events.MemoEntries(), Narrow<int64_t>(region.entries));
  EXPECT_EQ(Metric(decision, "work"), Narrow<int64_t>(region.work));
  EXPECT_EQ(Metric(decision, "initial_cost"), region.initial_cost);
  EXPECT_EQ(Metric(decision, "best_cost"), region.best_cost);
}

TEST(PostUnnestingSearchTest, TracesBothInnerEnumeratorsAndFiltersCandidateDetail) {
  const auto stmt = sql::Parse(
      "SELECT a.k, b.k, c.k FROM people a JOIN trips b ON a.k = b.k JOIN picked c ON a.v = c.k");
  ASSERT_TRUE(stmt.has_value());
  const auto catalog = FanoutCatalog();
  for (const bool bounded : {false, true}) {
    BindOptions options;
    if (bounded) {
      options.memory_limit = 1;
    }
    const auto normal = BindAndOptimize(*stmt, catalog, options);
    ASSERT_TRUE(normal.ok()) << normal.status();
    for (const auto level : {TraceLevel::kSummary, TraceLevel::kDecisions, TraceLevel::kSearch}) {
      DPhypEvents events;
      PlannerTrace trace(events, {.level = level});
      JoinSearchStats stats;
      options.trace = &trace;
      options.join_search_stats = &stats;
      trace.Start();
      const auto plan = BindAndOptimize(*stmt, catalog, options);
      trace.Finish(plan.ok());
      ASSERT_TRUE(plan.ok()) << plan.status();
      EXPECT_EQ(Explain(*normal), Explain(*plan));
      ASSERT_EQ(stats.completed, 1U);
      if (level == TraceLevel::kSummary) {
        EXPECT_TRUE(events.records.empty());
        continue;
      }
      EXPECT_TRUE(events.Saw("enumerator", bounded ? "memory_frontier" : "work_only"));
      EXPECT_EQ(events.Saw("hyperedge", "written_key"), level == TraceLevel::kSearch);
      EXPECT_TRUE(events.Saw("region", "cheaper_plan_found"));
      const auto entries = std::ranges::count(events.records, "memo", &TraceEvent::rule);
      if (level == TraceLevel::kSearch) {
        EXPECT_EQ(events.MemoEntries(), Narrow<int64_t>(stats.entries));
      }
      if (level == TraceLevel::kDecisions) {
        EXPECT_EQ(entries, 0);
      } else if (bounded) {
        EXPECT_TRUE(events.Saw("memo", "dominated"));
        EXPECT_TRUE(events.Saw("winner", "best_memo_entry"));
      } else {
        // One entry per leaf, two orientations per connected pair.
        EXPECT_EQ(entries, Narrow<int64_t>(3 + (2 * stats.pairs)));
      }
    }
  }
}

TEST(PostUnnestingSearchTest, RegionFilterPreservesMixedSearchDiagnosticsAndPlan) {
  const auto stmt = sql::Parse(std::string{"SELECT a.k"} + kFanout +
                               " UNION ALL SELECT a.k FROM people a JOIN trips b ON a.k = b.k "
                               "JOIN picked c ON a.v = c.k");
  ASSERT_TRUE(stmt.has_value());
  const auto catalog = FanoutCatalog();
  JoinSearchStats stats;
  JoinSearchDetails details;
  BindOptions options{.join_order = JoinOrderSearch::kDPhyp,
                      .join_search_stats = &stats,
                      .join_search_details = &details};
  const auto control = BindAndOptimize(*stmt, catalog, options);
  ASSERT_TRUE(control.ok()) << control.status();
  ASSERT_EQ(stats.completed, 2U);
  const auto baseline = stats;
  for (const auto level : {TraceLevel::kDecisions, TraceLevel::kSearch}) {
    testing::TraceRecorder all;
    PlannerTrace trace(all, {.level = level});
    trace.Start();
    options.trace = &trace;
    const auto plan = BindAndOptimize(*stmt, catalog, options);
    trace.Finish(plan.ok());
    ASSERT_TRUE(plan.ok()) << plan.status();
    EXPECT_EQ(Explain(*plan), Explain(*control));
    ExpectSearchDiagnostics(all, details, stats);
    ASSERT_EQ(details.regions.size(), 2U);
    const auto* inner = all.Find("enumerator", "work_only");
    ASSERT_NE(inner, nullptr);
    EXPECT_EQ(inner->region_id, details.regions.back().id);
    ASSERT_NE(all.Find("enumerator", "directed"), nullptr);
    EXPECT_EQ(all.Find("orientation") != nullptr, level == TraceLevel::kSearch);
    EXPECT_NE(all.Find("eligibility", "endpoints"), nullptr);

    DPhypEvents selected;
    PlannerTrace filtered(selected, {.level = level, .region_id = inner->region_id});
    filtered.Start();
    options.trace = &filtered;
    const auto result = BindAndOptimize(*stmt, catalog, options);
    filtered.Finish(result.ok());
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(Explain(*result), Explain(*control));
    EXPECT_EQ(stats.work, baseline.work);
    EXPECT_EQ(stats.pairs, baseline.pairs);
    EXPECT_EQ(stats.entries, baseline.entries);
    EXPECT_EQ(stats.changed, baseline.changed);
    ASSERT_EQ(details.regions.size(), 2U);

    // Filtering should be equivalent to projecting the full event stream,
    // even though the directed search ran first and still contributes work.
    std::size_t next = 0;
    for (const auto& event : all.events) {
      if (event.phase != "dphyp" || event.region_id != inner->region_id) {
        continue;
      }
      ASSERT_LT(next, selected.records.size());
      const auto& actual = selected.records[next++];
      EXPECT_EQ(actual.region_id, event.region_id);
      EXPECT_EQ(actual.trial_id, event.trial_id);
      EXPECT_EQ(actual.attempt_id, event.attempt_id);
      EXPECT_EQ(actual.rule, event.rule);
      EXPECT_EQ(actual.reason, event.reason);
      EXPECT_EQ(actual.outcome, event.outcome);
      for (const auto& fact : event.evidence) {
        if (fact.key != "node_id") {
          EXPECT_EQ(Metric(actual, fact.key), fact.value) << fact.key;
        }
      }
    }
    EXPECT_EQ(next, selected.records.size());
    EXPECT_EQ(selected.Saw("memo", "insert"), level == TraceLevel::kSearch);
    if (level == TraceLevel::kSearch) {
      EXPECT_EQ(selected.MemoEntries(), Narrow<int64_t>(details.regions.back().entries));
    }
  }
}

TEST(PostUnnestingSearchTest, ReportsBarriersAndBudgetStopsEvenWithoutBenchmarkDetails) {
  const auto catalog = FanoutCatalog();
  const auto branch = std::string{"SELECT a.k"} + kFanout;
  const auto stmt = sql::Parse("SELECT d.k FROM (" + branch + " LIMIT 1) d");
  ASSERT_TRUE(stmt.has_value());
  DPhypEvents events;
  PlannerTrace trace(events, {.level = TraceLevel::kSearch});
  trace.Start();
  const auto limited = BindAndOptimize(*stmt, catalog, {.trace = &trace});
  trace.Finish(limited.ok());
  ASSERT_TRUE(limited.ok()) << limited.status();
  EXPECT_TRUE(events.Saw("region", "ancestor_barrier"));
  EXPECT_TRUE(events.Saw("barrier", "limit_barrier"));

  const auto bound = testing::BindSql(branch, catalog);
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto input = Optimized(*bound, {.join_order = JoinOrderSearch::kDPccp});
  RowEstimates estimates;
  for (const bool work : {false, true}) {
    events.records.clear();
    trace.Start();
    DPhypLimits limits;
    if (work) {
      limits.max_work = 1;
    } else {
      limits.max_entries = 2;
    }
    EXPECT_EQ(SearchJoinRegions(input.root, estimates, {.trace = &trace}, {}, limits), input.root);
    trace.Finish(true);
    ASSERT_FALSE(events.records.empty());
    const auto& stop = events.records.back();
    EXPECT_EQ(stop.rule, "region");
    EXPECT_EQ(stop.outcome, TraceOutcome::kRejected);
    EXPECT_EQ(stop.reason, work ? "work_limit" : "memo_limit");
    EXPECT_EQ(Metric(stop, "fallback"), 1);
    EXPECT_EQ(Metric(stop, "best_cost"), -1);
    EXPECT_EQ(Metric(stop, work ? "work" : "entries"), work ? 1 : 2);
  }
}

TEST(PostUnnestingSearchTest, NestedSliceDoesNotBlockSearchInAnotherBranch) {
  const auto catalog = FanoutCatalog();
  const auto branch = std::string{"SELECT a.k"} + kFanout;
  const auto stmt =
      sql::Parse("SELECT d.k FROM (SELECT k FROM people LIMIT 1) d UNION ALL " + branch);
  ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
  JoinSearchStats stats;
  JoinSearchDetails trace;
  const auto result = BindAndOptimize(*stmt, catalog,
                                      {.join_order = JoinOrderSearch::kDPhyp,
                                       .join_search_stats = &stats,
                                       .join_search_details = &trace});
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_FALSE(stats.legacy_fallback);
  EXPECT_EQ(trace.direct_reason, JoinSearchReason::kNone);
  EXPECT_EQ(stats.changed, 1U);
  ASSERT_EQ(trace.regions.size(), 1U);
  EXPECT_TRUE(trace.regions.front().retained);
  EXPECT_EQ(trace.regions.front().path, (std::vector<std::size_t>{1}));
}

TEST(PostUnnestingSearchTest, TraversalReportsTheFirstFailedProofAboveTheJoin) {
  const auto catalog = testing::MakeCatalog();
  struct Case {
    JoinSearchReason reason;
    const char* projection;
    const char* suffix = "";
  };
  using enum JoinSearchReason;
  for (const auto& test : {
           Case{.reason = kOverflowSensitiveAggregate, .projection = "SUM(CAST(a.i64 AS HUGEINT))"},
           Case{.reason = kFloatingPointAggregate, .projection = "AVG(a.d)"},
           Case{.reason = kFloatingPointAggregate,
                .projection = "COUNT(*)",
                .suffix = " GROUP BY a.d"},
           Case{.reason = kOrderSensitiveAggregate, .projection = "VAR_POP(a.i64)"},
           Case{.reason = kUnsafeCompute, .projection = "CAST(a.i64 AS SMALLINT)"},
           Case{.reason = kUnsafeFilter, .projection = "a.i16, a.i64"},
           Case{.reason = kSetOperationBarrier,
                .projection = "a.i16",
                .suffix = " EXCEPT SELECT i16 FROM ok"},
       }) {
    const auto query =
        std::format("SELECT {} FROM t a JOIN t b ON a.i16 = b.i16 JOIN t c ON b.i16 = c.i16{}",
                    test.projection, test.suffix);
    SCOPED_TRACE(query);
    const auto stmt = sql::Parse(query);
    ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
    for (const bool deferred : {false, true}) {
      SCOPED_TRACE(deferred);
      const auto mode = deferred ? JoinOrderSearch::kDPhyp : JoinOrderSearch::kDPccp;
      const auto bound = Bind(*stmt, catalog, {.join_order = mode});
      ASSERT_TRUE(bound.ok()) << bound.status();
      auto input = bound->root;
      if (test.reason == kUnsafeFilter) {
        // Keep a mixed-width comparison above the join, outside binder pushdown.
        const Predicate mixed{
            .kind = Predicate::Kind::kCompareColumns,
            .column = BoundColumn{.id = bound->output.at(0).id, .type = LogicalType::kSmallInt},
            .other = BoundColumn{.index = 1, .id = bound->output.at(1).id},
            .op = CompareOp::kLt};
        input =
            std::make_shared<const LogicalNode>(FilterNode{.input = input, .predicates = {mixed}});
      }
      JoinSearchStats stats;
      JoinSearchDetails trace;
      RowEstimates estimates;
      testing::TraceRecorder events;
      PlannerTrace recorder(events);
      const BindOptions options{.join_order = JoinOrderSearch::kDPhyp,
                                .join_search_stats = &stats,
                                .join_search_details = &trace,
                                .trace = &recorder};
      recorder.Start();
      EXPECT_EQ(SearchJoinRegions(input, estimates, options, {}), input);
      recorder.Finish(true);
      const auto* proof = events.Find("traversal_safety", JoinSearchReasonName(test.reason));
      const auto* skipped = events.Find("region", "ancestor_barrier");
      ASSERT_NE(proof, nullptr);
      ASSERT_NE(skipped, nullptr);
      EXPECT_EQ(proof->outcome, TraceOutcome::kRejected);
      EXPECT_EQ(Metric(*skipped, "blocker_node"), Narrow<int64_t>(proof->node_id));
      EXPECT_EQ(Metric(*skipped, "blocker_region"), 0);
      if (test.reason != kSetOperationBarrier) {
        std::string_view slot = "aggregate";
        if (test.reason == kUnsafeCompute) {
          slot = "expression";
        } else if (test.reason == kUnsafeFilter) {
          slot = "predicate";
        } else if (test.reason == kFloatingPointAggregate &&
                   !std::string_view(test.suffix).empty()) {
          slot = "group_key";
        }
        EXPECT_EQ(Metric(*proof, slot), 0);
      }
      ASSERT_EQ(trace.barriers.size(), 1U);
      const auto& stop = trace.barriers.front();
      EXPECT_EQ(stop.reason, test.reason);
      EXPECT_EQ(stop.has_deferred_order, deferred);
      EXPECT_EQ(stop.caused_fallback, deferred);
      EXPECT_EQ(trace.fallback_reason, deferred ? test.reason : kNone);
      EXPECT_EQ(trace.fallback_stage, deferred ? "traversal" : "none");
      EXPECT_EQ(stats.NeedsLegacyPlan(), deferred);
      EXPECT_EQ(stats.completed, 0U);
      EXPECT_EQ(stats.declined, 0U);
    }
  }
}

TEST(PostUnnestingSearchTest, DeclinedJoinsExplainWhyTraversalStopsAboveADeferredOrder) {
  const auto catalog = FanoutCatalog();
  const auto stmt =
      sql::Parse("SELECT a.k FROM people a JOIN trips b ON a.k = b.k JOIN picked c ON a.v = c.k");
  ASSERT_TRUE(stmt.has_value());
  const auto seed = Bind(*stmt, catalog, {.join_order = JoinOrderSearch::kDPhyp});
  ASSERT_TRUE(seed.ok()) << seed.status();
  ASSERT_TRUE(HasDeferredOrder(seed->root));

  // A scalar cardinality check can fail. The same subtree also makes an
  // ordinary join ineligible, but the reason to stop descent depends on
  // the parent operator and which side it builds.
  const auto right = testing::BindSql("SELECT k FROM visits", catalog);
  ASSERT_TRUE(right.ok()) << right.status();
  auto last = MaxColumnId(*seed->root);
  const auto lookup = CloneWithFreshIds(right->root, last);
  constexpr ColumnId kValue{999};
  const auto checked = std::make_shared<const LogicalNode>(
      AggregateNode{.input = lookup,
                    .aggregates = {{.kind = AggKind::kSingleValue,
                                    .arg = BoundColumn{.id = OutputIds(*lookup).front()},
                                    .id = kValue}}});
  const auto check = [&](const JoinNode& parent, JoinSearchReason declined,
                         JoinSearchReason barrier) {
    SCOPED_TRACE(JoinSearchReasonName(barrier));
    const auto root = std::make_shared<const LogicalNode>(parent);
    JoinSearchStats stats;
    JoinSearchDetails trace;
    const BindOptions options{.join_order = JoinOrderSearch::kDPhyp,
                              .join_search_stats = &stats,
                              .join_search_details = &trace};
    RowEstimates estimates;
    EXPECT_EQ(SearchJoinRegions(root, estimates, options, {}), root);
    EXPECT_EQ(stats.declined, 1U);
    EXPECT_EQ(stats.completed, 0U);
    EXPECT_TRUE(stats.unproved_order);
    ASSERT_FALSE(trace.regions.empty());
    EXPECT_EQ(trace.regions.front().reason, declined);
    EXPECT_FALSE(trace.regions.front().caused_fallback);
    ASSERT_EQ(trace.barriers.size(), 1U);
    const auto& stop = trace.barriers.front();
    EXPECT_TRUE(stop.path.empty());
    EXPECT_EQ(stop.reason, barrier);
    EXPECT_TRUE(stop.has_deferred_order);
    EXPECT_TRUE(stop.caused_fallback);
    EXPECT_EQ(trace.fallback_stage, "traversal");
    EXPECT_EQ(trace.fallback_reason, barrier);
  };
  using enum JoinSearchReason;
  JoinNode join{.left = seed->root,
                .right = checked,
                .keys = {{.left = {.id = OutputIds(*seed->root).front()}, .right = {.id = kValue}}},
                .build_row_limit = 5};
  check(join, kGuardedJoin, kGuardedJoin);
  join.build_row_limit.reset();
  join.kind = JoinKind::kSemi;
  join.build = BuildSide::kLeft;
  check(join, kAggregateInput, kPreservedBuild);
  check({.kind = JoinKind::kOneRow, .left = seed->root, .right = checked}, kUnsafeScalarAggregate,
        kScalarBarrier);
}

TEST(PostUnnestingSearchTest, AResidualCanMakeTheInitialPlanCheaperThanEveryConnectedSplit) {
  // The derived table starts with the 100 x 2 pair. Its OR is a valid
  // residual but cannot supply a discovery edge. Both available first
  // edges lead to trips, on different keys so there is no transitive edge.
  const auto stmt = sql::Parse(
      "SELECT d.ak FROM (SELECT a.k AS ak, b.k AS bk FROM people a "
      "JOIN picked b ON (a.k = b.k OR a.v = b.v)) d "
      "JOIN trips c ON d.ak = c.k AND d.bk = c.v");
  ASSERT_TRUE(stmt.has_value());
  JoinSearchStats stats;
  JoinSearchDetails details;
  const auto result = BindAndOptimize(*stmt, FanoutCatalog(100'000),
                                      {.join_order = JoinOrderSearch::kDPhyp,
                                       .join_search_stats = &stats,
                                       .join_search_details = &details});
  ASSERT_TRUE(result.ok()) << result.status();
  ASSERT_FALSE(stats.legacy_fallback);
  ASSERT_EQ(details.regions.size(), 1U);
  const auto& region = details.regions.front();
  EXPECT_EQ(region.outcome, "unchanged");
  EXPECT_EQ(region.reason, JoinSearchReason::kInitialPlanCheaper);
  EXPECT_EQ(region.hyperedges, 2U);
  if (!region.initial_cost || !region.best_cost) {
    FAIL() << "expected both costs after a completed search";
  }
  EXPECT_LT(*region.initial_cost, *region.best_cost);
  EXPECT_TRUE(region.initial_peak_bytes.has_value());
  EXPECT_FALSE(region.best_peak_bytes.has_value());
}

TEST(PostUnnestingSearchTest, SessionBudgetBreaksAWorkTieOnlyWhenOneOrderFits) {
  // Every key is unique. All orders tie on work. Building B retains its
  // extra output column while C's build is already live.
  constexpr ColumnId kA{1};
  constexpr ColumnId kB{2};
  constexpr ColumnId kC{3};
  constexpr ColumnId kValue{4};
  const auto table = FanoutCatalog().Find("people");
  const auto scan = [&](ColumnId id) {
    ScanNode input{.table = table, .table_name = "people", .fields = {0}, .ids = {id}};
    if (id == kB) {
      input.fields.push_back(1);
      input.ids.push_back(kValue);
    }
    return std::make_shared<const LogicalNode>(std::move(input));
  };
  const auto input = [&](BuildSide side) {
    const auto ab = std::make_shared<const LogicalNode>(
        JoinNode{.left = scan(kA),
                 .right = scan(kB),
                 .keys = {{.left = {.id = kA, .name = "k"}, .right = {.id = kB, .name = "k"}}},
                 .build = side});
    return ResolveSubtreePositions(std::make_shared<const LogicalNode>(
        JoinNode{.left = ab,
                 .right = scan(kC),
                 .keys = {{.left = {.id = kA, .name = "k"}, .right = {.id = kC, .name = "k"}}}}));
  };
  const auto wide = input(BuildSide::kRight);
  const auto narrow = input(BuildSide::kLeft);
  RowEstimates estimates;
  JoinSearchDetails trace;
  BindOptions options{
      .join_order = JoinOrderSearch::kDPhyp, .batch_size = 1, .join_search_details = &trace};
  for (const auto& root : {wide, narrow}) {
    EXPECT_EQ(SearchJoinRegions(root, estimates, options, {}), root);
  }
  ASSERT_EQ(trace.regions.size(), 2U);
  const auto above = trace.regions[0].initial_peak_bytes.value_or(-1);
  const auto fits = trace.regions[1].initial_peak_bytes.value_or(-1);
  ASSERT_GT(fits, 1);
  ASSERT_GT(above, fits);

  // The statement owns both resource settings. A region's work limits
  // must not replace the unlimited session or its single-row batch.
  trace = {};
  EXPECT_EQ(SearchJoinRegions(wide, estimates, options, {}, {.memory_limit = fits}), wide);
  ASSERT_EQ(trace.regions.size(), 1U);
  EXPECT_EQ(trace.regions.front().initial_peak_bytes, above);
  EXPECT_EQ(trace.regions.front().reason, JoinSearchReason::kEqualCost);
  EXPECT_FALSE(trace.regions.front().best_peak_bytes.has_value());

  for (const auto limit : {int64_t{1}, above}) {
    trace = {};
    options.memory_limit = limit;
    EXPECT_EQ(SearchJoinRegions(wide, estimates, options, {}), wide);
    ASSERT_EQ(trace.regions.size(), 1U);
    EXPECT_EQ(trace.regions.front().reason, JoinSearchReason::kEqualCost);
  }
  trace = {};
  options.memory_limit = fits;
  const auto result = SearchJoinRegions(wide, estimates, options, {});
  ASSERT_NE(result, wide);
  ASSERT_EQ(trace.regions.size(), 1U);
  const auto& region = trace.regions.front();
  EXPECT_EQ(region.initial_peak_bytes, above);
  ASSERT_TRUE(region.best_peak_bytes.has_value());
  EXPECT_LE(region.best_peak_bytes, fits);
  EXPECT_TRUE(region.initial_cost.has_value());
  EXPECT_EQ(region.initial_cost, region.best_cost);
  EXPECT_EQ(region.reason, JoinSearchReason::kBetterMemoryFit);
  EXPECT_EQ(region.outcome, "reordered");
  EXPECT_TRUE(region.retained);
  EXPECT_FALSE(region.caused_fallback);
  options.join_search_details = nullptr;
  const auto untraced = SearchJoinRegions(wide, estimates, options, {});
  EXPECT_EQ(Explain({.root = untraced}), Explain({.root = result}));

  DPhypEvents events;
  PlannerTrace decisions(events, {.level = TraceLevel::kSearch});
  options.trace = &decisions;
  decisions.Start();
  const auto traced = SearchJoinRegions(wide, estimates, options, {});
  decisions.Finish(true);
  EXPECT_EQ(Explain({.root = traced}), Explain({.root = result}));
  EXPECT_TRUE(events.Saw("region", "better_memory_fit"));
  EXPECT_TRUE(events.Saw("winner", "best_memo_entry"));
  options.memory_limit.reset();
  events.records.clear();
  decisions.Start();
  EXPECT_EQ(SearchJoinRegions(wide, estimates, options, {}), wide);
  decisions.Finish(true);
  EXPECT_TRUE(events.Saw("region", "equal_cost"));
  EXPECT_TRUE(events.Saw("memo", "equal_cost"));
}

TEST(PostUnnestingSearchTest, DetailsSeparateDiscardedWinnersFromUnvisitedBranches) {
  const auto branch = std::string{"SELECT a.k"} + kFanout;
  const auto stmt = sql::Parse(branch +
                               " UNION ALL SELECT a.k FROM people a JOIN trips b ON a.k = b.k "
                               "JOIN picked c ON (a.v = c.k OR a.k = c.v) UNION ALL " +
                               branch);
  ASSERT_TRUE(stmt.has_value());
  const auto catalog = FanoutCatalog();
  JoinSearchStats stats;
  BindOptions options{.join_order = JoinOrderSearch::kDPhyp, .join_search_stats = &stats};
  const auto ordinary = BindAndOptimize(*stmt, catalog, options);
  ASSERT_TRUE(ordinary.ok()) << ordinary.status();
  const auto counts = stats;
  JoinSearchDetails details;
  options.join_search_details = &details;
  testing::TraceRecorder events;
  PlannerTrace trace(events, {.level = TraceLevel::kSearch});
  options.trace = &trace;
  trace.Start();
  const auto result = BindAndOptimize(*stmt, catalog, options);
  trace.Finish(result.ok());
  options.trace = nullptr;
  ASSERT_TRUE(result.ok()) << result.status();
  ExpectSearchDiagnostics(events, details, stats);
  EXPECT_EQ(Explain(*result), Explain(*ordinary));
  EXPECT_EQ(counts.work, stats.work);
  EXPECT_EQ(counts.pairs, stats.pairs);
  EXPECT_EQ(counts.entries, stats.entries);
  EXPECT_EQ(counts.legacy_fallback, stats.legacy_fallback);
  ASSERT_TRUE(stats.legacy_fallback);
  EXPECT_EQ(stats.completed, 1U);
  EXPECT_EQ(stats.changed, 0U);
  EXPECT_EQ(details.fallback_reason, JoinSearchReason::kNoPlan);
  EXPECT_EQ(details.fallback_stage, "search");
  EXPECT_EQ(details.trials, 1U);
  ASSERT_EQ(details.regions.size(), 3U);
  const auto& first = details.regions[0];
  const auto& failed = details.regions[1];
  const auto& skipped = details.regions[2];
  EXPECT_EQ(first.path, (std::vector<std::size_t>{0}));
  EXPECT_EQ(first.reason, JoinSearchReason::kCheaperPlanFound);
  EXPECT_EQ(first.outcome, "reordered");
  ASSERT_TRUE(first.initial_cost.has_value());
  ASSERT_TRUE(first.best_cost.has_value());
  EXPECT_GT(first.initial_cost, first.best_cost);
  EXPECT_TRUE(first.initial_peak_bytes.has_value());
  EXPECT_TRUE(first.best_peak_bytes.has_value());
  EXPECT_FALSE(first.retained);
  EXPECT_FALSE(first.caused_fallback);
  EXPECT_EQ(failed.path, (std::vector<std::size_t>{1}));
  EXPECT_TRUE(failed.caused_fallback);
  EXPECT_EQ(failed.reason, details.fallback_reason);
  EXPECT_EQ(failed.outcome, "no_plan");
  EXPECT_FALSE(failed.best_cost.has_value());
  EXPECT_FALSE(failed.best_peak_bytes.has_value());
  EXPECT_EQ(skipped.path, (std::vector<std::size_t>{2}));
  EXPECT_EQ(skipped.outcome, "unvisited");
  EXPECT_EQ(skipped.reason, JoinSearchReason::kEarlierFallback);
  const auto* blocker = events.Find("region", "no_plan");
  const auto* unvisited = events.Find("region", "earlier_fallback");
  ASSERT_NE(blocker, nullptr);
  ASSERT_NE(unvisited, nullptr);
  EXPECT_EQ(Metric(*unvisited, "blocker_region"), Narrow<int64_t>(blocker->region_id));
  EXPECT_EQ(Metric(*unvisited, "blocker_node"), Narrow<int64_t>(blocker->node_id));
  EXPECT_NE(events.Find("descent", "earlier_fallback"), nullptr);
  EXPECT_FALSE(skipped.initial_peak_bytes.has_value());
  EXPECT_FALSE(skipped.best_peak_bytes.has_value());
  EXPECT_EQ(skipped.inputs, 3U);
  EXPECT_EQ(skipped.work, 0U);
  EXPECT_EQ(first.work + failed.work, stats.work);

  // The trace belongs to this try. A fresh call must erase the earlier stop.
  const auto one = sql::Parse(branch);
  ASSERT_TRUE(one.has_value());
  options.join_search_stats = nullptr;
  const auto next = BindAndOptimize(*one, catalog, options);
  ASSERT_TRUE(next.ok()) << next.status();
  EXPECT_EQ(details.fallback_reason, JoinSearchReason::kNone);
  EXPECT_EQ(details.replan_ns, 0);
  ASSERT_EQ(details.regions.size(), 1U);
  EXPECT_EQ(details.regions.front().id, 1U);
  EXPECT_TRUE(details.regions.front().retained);
  EXPECT_EQ(details.regions.front().inputs, 3U);
  EXPECT_EQ(details.regions.front().joins, 2U);
  EXPECT_GE(details.regions.front().hyperedges, 2U);
}

TEST(PostUnnestingSearchTest, LimitWithoutAJoinLeavesTheInventoryEmpty) {
  const auto stmt = sql::Parse("SELECT k FROM people LIMIT 1");
  ASSERT_TRUE(stmt.has_value());
  JoinSearchDetails trace{.provisional_ns = -1};
  const auto plan =
      BindAndOptimize(*stmt, FanoutCatalog(),
                      {.join_order = JoinOrderSearch::kDPhyp, .join_search_details = &trace});
  ASSERT_TRUE(plan.ok()) << plan.status();
  EXPECT_EQ(trace.direct_reason, JoinSearchReason::kNone);
  EXPECT_EQ(trace.trials, 1U);
  EXPECT_GE(trace.provisional_ns, 0);
  EXPECT_EQ(trace.replan_ns, 0);
  EXPECT_TRUE(trace.barriers.empty());
  EXPECT_TRUE(trace.regions.empty());
  EXPECT_EQ(trace.fallback_reason, JoinSearchReason::kNone);
}

TEST(PostUnnestingSearchTest, BarrierOnlyForcesFallbackAboveAProvisionalOrder) {
  const auto catalog = FanoutCatalog();
  for (const bool deferred : {false, true}) {
    const std::string from =
        deferred ? " FROM people a JOIN trips b ON a.k = b.k JOIN picked c ON a.v = c.k" : kFanout;
    for (const bool window : {false, true}) {
      const auto stmt =
          sql::Parse(window ? "SELECT a.k, ROW_NUMBER() OVER (PARTITION BY a.k ORDER BY b.v)" + from
                            : "SELECT d.k FROM (SELECT a.k" + from + " LIMIT 1) d");
      ASSERT_TRUE(stmt.has_value());
      JoinSearchStats stats;
      JoinSearchDetails trace;
      testing::TraceRecorder events;
      PlannerTrace decisions(events);
      decisions.Start();
      const auto plan = BindAndOptimize(*stmt, catalog,
                                        {.join_order = JoinOrderSearch::kDPhyp,
                                         .join_search_stats = &stats,
                                         .join_search_details = &trace,
                                         .trace = &decisions});
      decisions.Finish(plan.ok());
      ASSERT_TRUE(plan.ok()) << plan.status();
      ExpectSearchDiagnostics(events, trace, stats);
      EXPECT_EQ(trace.direct_reason, JoinSearchReason::kNone);
      EXPECT_EQ(stats.legacy_fallback, deferred);
      EXPECT_EQ(stats.declined, 0U);
      EXPECT_EQ(stats.completed, 0U);
      ASSERT_EQ(trace.barriers.size(), 1U);
      const auto& stop = trace.barriers.front();
      EXPECT_EQ(stop.reason,
                window ? JoinSearchReason::kWindowBarrier : JoinSearchReason::kLimitBarrier);
      EXPECT_EQ(stop.caused_fallback, deferred);
      EXPECT_EQ(stop.has_deferred_order, deferred);
      EXPECT_EQ(trace.fallback_reason, deferred ? stop.reason : JoinSearchReason::kNone);
      ASSERT_EQ(trace.regions.size(), 1U);
      const auto& candidate = trace.regions.front();
      EXPECT_EQ(candidate.outcome, "blocked");
      EXPECT_EQ(candidate.reason, JoinSearchReason::kAncestorBarrier);
      EXPECT_EQ(candidate.inputs, 3U);
      EXPECT_FALSE(candidate.caused_fallback);
      EXPECT_EQ(candidate.work, 0U);
    }
  }
}

constexpr auto kGroupedInput =
    "SELECT a.k AS k, COUNT(*) AS n FROM people a JOIN trips b ON a.k = b.k "
    "JOIN picked c ON a.v = c.k GROUP BY a.k";

TEST(PostUnnestingSearchTest, SingleInnerKeepsItsBuildWhileSearchingGroupedAndUnionInputs) {
  const auto catalog = FanoutCatalog();
  const auto check = [&](const std::string& query, std::size_t children) {
    SCOPED_TRACE(query);
    const auto stmt = sql::Parse(query);
    ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
    JoinSearchStats stats;
    JoinSearchDetails trace;
    const BindOptions options{.join_order = JoinOrderSearch::kDPhyp,
                              .memory_limit = 1'000'000,
                              .join_search_stats = &stats,
                              .join_search_details = &trace};
    LogicalPlan retry;
    const auto result = BindAndOptimize(*stmt, catalog, options, &retry);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_FALSE(stats.legacy_fallback);
    EXPECT_EQ(stats.completed, children);
    EXPECT_EQ(stats.changed, children);
    EXPECT_EQ(trace.fallback_reason, JoinSearchReason::kNone);
    EXPECT_TRUE(trace.barriers.empty());
    ASSERT_EQ(trace.regions.size(), 1 + children);
    EXPECT_EQ(trace.regions[0].reason, JoinSearchReason::kSingleInner);
    EXPECT_EQ(trace.regions[0].inputs, 2U);
    EXPECT_FALSE(trace.regions[0].retained);
    for (std::size_t i = 1; i < trace.regions.size(); ++i) {
      EXPECT_EQ(trace.regions[i].inputs, 3U);
      EXPECT_TRUE(trace.regions[i].has_deferred_order);
      EXPECT_TRUE(trace.regions[i].retained);
    }

    const auto* parent = testing::FirstJoin(*result);
    const auto* initial = testing::FirstJoin(retry);
    ASSERT_NE(parent, nullptr);
    ASSERT_NE(initial, nullptr);
    EXPECT_EQ(parent->order_source, JoinOrderSource::kFixed);
    EXPECT_EQ(parent->build, initial->build);
    EXPECT_EQ(parent->estimate, initial->estimate);
    EXPECT_EQ(ExplainOutput(*result), ExplainOutput(retry));
    EXPECT_EQ(PositionMismatch(*result), std::nullopt);
    EXPECT_EQ(PositionMismatch(retry), std::nullopt);

    auto quiet = options;
    quiet.join_search_details = nullptr;
    const auto untraced = BindAndOptimize(*stmt, catalog, quiet);
    ASSERT_TRUE(untraced.ok()) << untraced.status();
    EXPECT_EQ(stats.changed, children);
    EXPECT_EQ(Explain(*untraced), Explain(*result));
  };
  check(std::format("SELECT g.k FROM ({}) g JOIN visits d ON d.k = g.k", kGroupedInput), 1);
  constexpr auto kBranch =
      "SELECT a.k FROM people a JOIN trips b ON a.k = b.k JOIN picked c ON a.v = c.k";
  check(std::format("SELECT g.k FROM visits d JOIN ({0} UNION ALL {0}) g ON d.k = g.k", kBranch),
        2);
}

TEST(PostUnnestingSearchTest, SingleInnerAcceptsOnlyTotalDecimalProducts) {
  const auto catalog = FanoutCatalog();
  const auto check = [&](const char* product, bool total) {
    SCOPED_TRACE(product);
    const auto stmt = sql::Parse(
        std::format("SELECT g.k, g.ratio FROM (SELECT a.k AS k, "
                    "CASE WHEN a.k > 0 THEN ({}) / 2 END AS ratio FROM people a "
                    "JOIN trips b ON a.k = b.k JOIN picked c ON a.v = c.k GROUP BY a.k) g "
                    "JOIN visits d ON d.k = g.k",
                    product));
    ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
    JoinSearchStats stats;
    JoinSearchDetails trace;
    const auto plan = BindAndOptimize(*stmt, catalog,
                                      {.join_order = JoinOrderSearch::kDPhyp,
                                       .join_search_stats = &stats,
                                       .join_search_details = &trace});
    ASSERT_TRUE(plan.ok()) << plan.status();
    ASSERT_FALSE(trace.regions.empty());
    EXPECT_EQ(trace.regions.front().reason, JoinSearchReason::kSingleInner);
    EXPECT_EQ(stats.completed, total ? 1U : 0U);
    EXPECT_EQ(stats.legacy_fallback, !total);
    EXPECT_EQ(trace.fallback_reason,
              total ? JoinSearchReason::kNone : JoinSearchReason::kDeclinedParent);
    EXPECT_EQ(PositionMismatch(*plan), std::nullopt);
  };
  check("COUNT(*) * 1.0", true);
  check("0.5 * COUNT(*)", true);
  // At BIGINT's upper bound the unscaled product exceeds DECIMAL(38,1)
  // even when it still fits Int128. The larger multiplier overflows both.
  check("COUNT(*) * 1200000000000000000.0", false);
  check("2000000000000000000.0 * COUNT(*)", false);
}

TEST(PostUnnestingSearchTest, SingleInnerPropagatesAChildBudgetStop) {
  const auto stmt = sql::Parse(
      std::format("SELECT g.k FROM ({}) g JOIN ({}) h ON g.k = h.k", kGroupedInput, kGroupedInput));
  ASSERT_TRUE(stmt.has_value());
  JoinSearchStats stats;
  JoinSearchDetails trace;
  BindOptions options{.join_order = JoinOrderSearch::kDPhyp,
                      .join_search_stats = &stats,
                      .join_search_details = &trace};
  const auto seed = Bind(*stmt, FanoutCatalog(), options);
  ASSERT_TRUE(seed.ok()) << seed.status();
  RowEstimates estimates;
  testing::TraceRecorder events;
  PlannerTrace recorder(events);
  options.trace = &recorder;
  recorder.Start();
  EXPECT_EQ(SearchJoinRegions(seed->root, estimates, options, {}, {.max_work = 1}), seed->root);
  recorder.Finish(true);
  EXPECT_NE(events.Find("keep_parent", "safe_inputs"), nullptr);
  EXPECT_NE(events.Find("descent", "check_boundary"), nullptr);
  EXPECT_NE(events.Find("descent", "fallback"), nullptr);
  EXPECT_TRUE(stats.NeedsLegacyPlan());
  EXPECT_EQ(stats.work_limit, 1U);
  EXPECT_EQ(stats.completed, 0U);
  EXPECT_EQ(trace.fallback_reason, JoinSearchReason::kWorkLimit);
  ASSERT_EQ(trace.regions.size(), 3U);
  EXPECT_EQ(trace.regions[0].reason, JoinSearchReason::kSingleInner);
  EXPECT_TRUE(trace.regions[1].caused_fallback);
  EXPECT_EQ(trace.regions[2].reason, JoinSearchReason::kEarlierFallback);

  // The target can be isolated without selecting the blocking region.
  stats = {};
  trace = {};
  testing::TraceRecorder selected;
  PlannerTrace filtered(selected, {.region_id = 3, .rule = "region"});
  options.trace = &filtered;
  filtered.Start();
  EXPECT_EQ(SearchJoinRegions(seed->root, estimates, options, {}, {.max_work = 1}), seed->root);
  filtered.Finish(true);
  EXPECT_EQ(selected.Find("region", "work_limit"), nullptr);
  const auto* skipped = selected.Find("region", "earlier_fallback");
  ASSERT_NE(skipped, nullptr);
  EXPECT_EQ(skipped->region_id, 3U);
  EXPECT_EQ(Metric(*skipped, "blocker_region"), 2);
  EXPECT_GT(Metric(*skipped, "blocker_node"), 0);
}

TEST(PostUnnestingSearchTest, DeclinedParentRejectsUnsafeSiblingsAndUnprovedOrders) {
  const auto catalog = FanoutCatalog();
  const auto check = [&](const char* sibling, std::size_t parent_inputs, std::size_t regions,
                         std::string_view reason) {
    SCOPED_TRACE(sibling);
    const auto stmt =
        sql::Parse(std::format("SELECT g.k FROM ({}) g JOIN {}", kGroupedInput, sibling));
    ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
    JoinSearchStats stats;
    JoinSearchDetails trace;
    testing::TraceRecorder events;
    PlannerTrace recorder(events);
    recorder.Start();
    const auto result = BindAndOptimize(*stmt, catalog,
                                        {.join_order = JoinOrderSearch::kDPhyp,
                                         .join_search_stats = &stats,
                                         .join_search_details = &trace,
                                         .trace = &recorder});
    recorder.Finish(result.ok());
    ASSERT_TRUE(result.ok()) << result.status();
    const auto* verdict = events.Find("keep_parent", reason);
    ASSERT_NE(verdict, nullptr);
    const auto* boundary = events.Find("descent", "check_boundary");
    ASSERT_NE(boundary, nullptr);
    EXPECT_LT(boundary->event_id, verdict->event_id);
    EXPECT_EQ(verdict->outcome, TraceOutcome::kRejected);
    EXPECT_EQ(Metric(*verdict, "failed_input") != 0, reason == "unsafe_right");
    if (const auto* limit = events.Find("traversal_safety", "limit_barrier")) {
      EXPECT_EQ(Metric(*verdict, "failed_input"), Narrow<int64_t>(limit->node_id));
    }
    EXPECT_TRUE(stats.legacy_fallback);
    EXPECT_EQ(stats.completed, 0U);
    EXPECT_EQ(trace.fallback_reason, JoinSearchReason::kDeclinedParent);
    ASSERT_EQ(trace.regions.size(), regions);
    EXPECT_EQ(trace.regions.front().inputs, parent_inputs);
    if (parent_inputs == 2) {
      EXPECT_EQ(trace.regions.front().reason, JoinSearchReason::kSingleInner);
    }
    EXPECT_EQ(trace.regions[1].outcome, "blocked");
    EXPECT_TRUE(trace.regions[1].has_deferred_order);
  };
  check("(SELECT k FROM visits LIMIT 1) d ON d.k = g.k", 2, 2, "unsafe_right");
  check("visits d ON d.k = g.k JOIN picked e ON d.v = e.k", 3, 2, "not_single_inner");
  check("visits d ON d.k = g.k AND d.v > g.n", 2, 2, "residual");
  check("visits d ON d.v > g.n", 2, 2, "no_keys");
  // A group keeps the sibling out of the parent region. Its join must
  // still pass the complete input check even with no deferred order.
  check("(SELECT v.k FROM visits v LEFT JOIN picked e ON v.v = e.k GROUP BY v.k) d ON d.k = g.k", 2,
        3, "unsafe_right");
  check("(SELECT v.k FROM visits v CROSS JOIN picked e GROUP BY v.k) d ON d.k = g.k", 2, 3,
        "unsafe_right");
}

TEST(PostUnnestingSearchTest, SingleInnerMustHaveAFixedOrderOfItsOwn) {
  const auto stmt =
      sql::Parse(std::format("SELECT g.k FROM ({}) g JOIN visits d ON d.k = g.k", kGroupedInput));
  ASSERT_TRUE(stmt.has_value());
  const auto seed = Bind(*stmt, FanoutCatalog(), {.join_order = JoinOrderSearch::kDPhyp});
  ASSERT_TRUE(seed.ok()) << seed.status();
  ASSERT_NE(testing::FirstJoin(*seed), nullptr);
  auto parent = *testing::FirstJoin(*seed);
  ASSERT_EQ(parent.order_source, JoinOrderSource::kFixed);
  parent.order_source = JoinOrderSource::kDeferred;
  const auto root = std::make_shared<const LogicalNode>(std::move(parent));
  RowEstimates estimates;
  JoinSearchStats stats;
  JoinSearchDetails trace;
  const BindOptions options{.join_order = JoinOrderSearch::kDPhyp,
                            .join_search_stats = &stats,
                            .join_search_details = &trace};
  EXPECT_EQ(SearchJoinRegions(root, estimates, options, {}), root);
  EXPECT_TRUE(stats.unproved_order);
  EXPECT_EQ(stats.completed, 0U);
  EXPECT_EQ(trace.fallback_reason, JoinSearchReason::kDeclinedParent);
  ASSERT_FALSE(trace.regions.empty());
  EXPECT_EQ(trace.regions.front().reason, JoinSearchReason::kSingleInner);
}

TEST(PostUnnestingSearchTest, ARegionLimitDiscardsWinnersInOtherQueryBlocks) {
  const auto catalog = FanoutCatalog();
  auto sql = std::string{"SELECT a.k"} + kFanout + " UNION ALL SELECT p.k FROM people p";
  for (int i = 0; i < 12; ++i) {
    sql += std::format(" JOIN trips t{0} ON p.k = t{0}.k", i);
  }
  const auto stmt = sql::Parse(sql);
  ASSERT_TRUE(stmt.has_value());
  JoinSearchStats stats;
  BindOptions options{.join_order = JoinOrderSearch::kDPccp, .memory_limit = 1'000'000};
  LogicalPlan retry;
  const auto control = BindAndOptimize(*stmt, catalog, options, &retry);
  ASSERT_TRUE(control.ok()) << control.status();
  ASSERT_EQ(retry.root, nullptr);
  const auto bound = Bind(*stmt, catalog, options);
  ASSERT_TRUE(bound.ok()) << bound.status();
  options.join_order = JoinOrderSearch::kDPhyp;
  JoinSearchDetails trace;
  for (const bool report : {true, false}) {
    options.join_search_stats = report ? &stats : nullptr;
    options.join_search_details = report ? &trace : nullptr;
    // A standalone optimizer can safely retain a nonprovisional input.
    // It must discard the first arm's winner even without diagnostics.
    const auto raw = Optimize(*bound, options, &retry);
    ASSERT_TRUE(raw.ok()) << raw.status();
    EXPECT_EQ(Explain(*raw), Explain(*control));
    EXPECT_EQ(retry.root, nullptr);
    retry = *control;
    const auto plan = BindAndOptimize(*stmt, catalog, options, &retry);
    ASSERT_TRUE(plan.ok()) << plan.status();
    EXPECT_EQ(Explain(*plan), Explain(*control));
    EXPECT_EQ(retry.root, nullptr);
    EXPECT_EQ(PositionMismatch(*plan), std::nullopt);
  }
  EXPECT_EQ(stats.completed, 1U);
  EXPECT_GT(stats.work, 0U);
  EXPECT_EQ(stats.changed, 0U);
  EXPECT_EQ(stats.vertex_limit, 1U);
  EXPECT_TRUE(stats.legacy_fallback);
  EXPECT_FALSE(stats.unproved_order);
  EXPECT_EQ(trace.fallback_reason, JoinSearchReason::kVertexLimit);
  ASSERT_EQ(trace.regions.size(), 2U);
  EXPECT_EQ(trace.regions.back().outcome, "exhausted");
  EXPECT_TRUE(trace.regions.back().caused_fallback);
}

TEST(PostUnnestingSearchTest, MissingConnectingEdgeReplansTheStatement) {
  // The disjunction is a total join residual but cannot supply an edge
  // connecting c to the equality graph. No complete DPhyp tree exists.
  const auto stmt = sql::Parse(
      "SELECT a.k FROM people a JOIN trips b ON a.k = b.k "
      "JOIN picked c ON (a.v = c.k OR a.k = c.v)");
  ASSERT_TRUE(stmt.has_value());
  const auto catalog = FanoutCatalog();
  const auto control = BindAndOptimize(*stmt, catalog, {.join_order = JoinOrderSearch::kDPccp});
  ASSERT_TRUE(control.ok()) << control.status();
  JoinSearchStats stats;
  const auto plan = BindAndOptimize(
      *stmt, catalog, {.join_order = JoinOrderSearch::kDPhyp, .join_search_stats = &stats});
  ASSERT_TRUE(plan.ok()) << plan.status();
  EXPECT_EQ(stats.no_plan, 1U);
  EXPECT_TRUE(stats.legacy_fallback);
  EXPECT_FALSE(stats.unproved_order);
  EXPECT_EQ(stats.changed, 0U);
  EXPECT_EQ(Explain(*plan), Explain(*control));
  EXPECT_EQ(PositionMismatch(*plan), std::nullopt);

  // The missing edge is already known when pass 15 pauses. Stopping in
  // that trial or at its final refusal must suppress the pending rebind.
  for (const int stop : {15, 16, 17, 18, 29, -1}) {
    SCOPED_TRACE(stop);
    testing::TraceRecorder events;
    LogicalSteps observer;
    observer.stop = stop;
    PlannerTrace trace(events, {}, &observer);
    trace.Start();
    const auto result = BindAndOptimize(
        *stmt, catalog,
        {.join_order = JoinOrderSearch::kDPhyp, .join_search_stats = &stats, .trace = &trace});
    trace.Finish(result.ok());
    EXPECT_EQ(stats.no_plan, 1U);
    if (stop >= 0) {
      EXPECT_TRUE(result.status().IsCancelled()) << result.status();
      EXPECT_FALSE(stats.legacy_fallback);
      EXPECT_EQ(events.Find("rebind_dpccp"), nullptr);
      EXPECT_EQ(observer.steps.size(), Narrow<std::size_t>(stop + 1));
      continue;
    }
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(Explain(*result), Explain(*control));
    ASSERT_EQ(observer.steps.size(), 30U + 30U);
    EXPECT_EQ(observer.steps[17].attempt_id, 1U);
    EXPECT_EQ(observer.steps[17].outcome, TraceOutcome::kRejected);
    for (std::size_t i = 18; i <= 28; ++i) {
      EXPECT_EQ(observer.steps[i].outcome, TraceOutcome::kSkipped);
      EXPECT_EQ(observer.steps[i].reason, "return_original");
    }
    EXPECT_EQ(observer.steps[29].attempt_id, 1U);
    EXPECT_EQ(observer.steps[30].attempt_id, 2U);
    EXPECT_EQ(observer.steps[30].step, 0);
    EXPECT_EQ(observer.steps.back().step, 29);
  }
}

TEST(PostUnnestingSearchTest, MovesExistenceBeforeFanoutAndKeepsTheOriginalRetry) {
  const auto query = std::string{"SELECT a.k AS person, b.k AS trip"} + kFanout;
  const auto stmt = sql::Parse(query);
  ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
  const auto catalog = FanoutCatalog();
  for (const int64_t ratio : {100, 300}) {
    SCOPED_TRACE(ratio);
    JoinSearchStats stats;
    const BindOptions options{.build_side_ratio = ratio,
                              .join_order = JoinOrderSearch::kDPhyp,
                              .memory_limit = 1'000'000,
                              .join_search_stats = &stats};
    const auto bound = Bind(*stmt, catalog, options);
    ASSERT_TRUE(bound.ok()) << bound.status();
    ASSERT_NE(FirstDependentJoin(bound->root), nullptr);
    const auto cost = Optimize(*bound, {.build_side_ratio = ratio});
    ASSERT_TRUE(cost.ok()) << cost.status();
    auto control = options;
    control.join_order = JoinOrderSearch::kDPccp;
    const auto dpccp = Optimize(*bound, control);
    ASSERT_TRUE(dpccp.ok()) << dpccp.status();
    ASSERT_NE(testing::FirstJoin(*dpccp), nullptr);
    ASSERT_EQ(testing::FirstJoin(*dpccp)->kind, JoinKind::kSemi);
    EXPECT_EQ(stats.completed, 0U);

    LogicalPlan fallback;
    const auto winner = Optimize(*bound, options, &fallback);
    ASSERT_TRUE(winner.ok()) << winner.status();
    ASSERT_NE(fallback.root, nullptr);
    EXPECT_EQ(Explain(fallback), Explain(*dpccp));
    EXPECT_EQ(Explain(*winner), Explain(*cost));
    const auto check_output = [&](const LogicalPlan& plan) {
      EXPECT_EQ(FirstDependentJoin(plan.root), nullptr);
      EXPECT_EQ(PositionMismatch(plan), std::nullopt);
      EXPECT_EQ(OutputIds(*plan.root), OutputIds(*bound->root));
      EXPECT_EQ(ExplainOutput(plan), ExplainOutput(*bound));
    };
    check_output(*winner);
    check_output(fallback);
    EXPECT_EQ(stats.completed, 1U);
    EXPECT_EQ(stats.changed, 1U);
    EXPECT_GT(stats.pairs, 0U);
    EXPECT_GT(stats.entries, 0U);
    const auto* inner = testing::FirstJoin(*winner);
    ASSERT_NE(inner, nullptr);
    ASSERT_EQ(inner->kind, JoinKind::kInner) << Explain(*winner);
    const auto* semi = std::get_if<JoinNode>(inner->left.get());
    if (semi == nullptr) {
      semi = std::get_if<JoinNode>(inner->right.get());
    }
    ASSERT_NE(semi, nullptr) << Explain(*winner);
    ASSERT_EQ(semi->kind, JoinKind::kSemi);
    // The new SEMI compares 100 people against 200 visits. Only the
    // default ratio makes it build the smaller preserved side.
    EXPECT_EQ(semi->build, ratio == 100 ? BuildSide::kLeft : BuildSide::kRight);
    EXPECT_EQ(semi->estimate, 100);

    stats = {};
    const auto again = Optimize(*winner, options, &fallback);
    ASSERT_TRUE(again.ok()) << again.status();
    EXPECT_EQ(Explain(*again), Explain(*winner));
    EXPECT_EQ(stats.changed, 0U);
    EXPECT_EQ(fallback.root, nullptr);
  }
}

TEST(PostUnnestingSearchTest, PricesMarkAndScalarPayloadsAcrossFanout) {
  const auto catalog = FanoutCatalog(4'000);
  const auto check = [&](const char* query, JoinKind kind) {
    SCOPED_TRACE(query);
    const auto stmt = sql::Parse(query);
    ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
    JoinSearchStats stats;
    const auto plan = BindAndOptimize(
        *stmt, catalog, {.join_order = JoinOrderSearch::kDPhyp, .join_search_stats = &stats});
    ASSERT_TRUE(plan.ok()) << plan.status();
    EXPECT_FALSE(stats.legacy_fallback);
    EXPECT_EQ(stats.completed, 1U);
    const auto* top = testing::FirstJoin(*plan);
    ASSERT_NE(top, nullptr);
    // Only the keyed scalar saves enough probe work to justify gathering
    // the extra build column on all 4,000 trips.
    const bool early = kind == JoinKind::kSingle;
    EXPECT_EQ(stats.changed, early ? 1U : 0U);
    ASSERT_EQ(top->kind, early ? JoinKind::kInner : kind) << Explain(*plan);
    if (early) {
      const auto& build = top->build == BuildSide::kLeft ? top->left : top->right;
      const auto* lookup = testing::FirstJoin(LogicalPlan{.root = build});
      ASSERT_NE(lookup, nullptr);
      EXPECT_EQ(lookup->kind, kind);
    }
  };
  check(
      "SELECT COUNT(*) FROM people a JOIN trips b ON a.k = b.k "
      "WHERE EXISTS (SELECT 1 FROM picked p WHERE p.k = a.k) OR a.k = 7",
      JoinKind::kMark);
  check(
      "SELECT COUNT(x.n) FROM (SELECT (SELECT COUNT(*) FROM picked) AS n "
      "FROM people a JOIN trips b ON a.k = b.k) x",
      JoinKind::kOneRow);
  check(
      "SELECT COUNT(x.n) FROM (SELECT (SELECT d.n FROM "
      "(SELECT k, COUNT(*) AS n FROM picked GROUP BY k) d WHERE d.k = a.k) AS n "
      "FROM people a JOIN trips b ON a.k = b.k) x",
      JoinKind::kSingle);
}

TEST(PostUnnestingSearchTest, KeepsTheInputOrderForLimitsOffsetsAndRowNumbers) {
  const auto catalog = FanoutCatalog();
  const auto query = std::string{"SELECT a.k"} + kFanout;
  const auto window =
      std::string{"SELECT a.k, ROW_NUMBER() OVER (PARTITION BY a.k ORDER BY b.v)"} + kFanout;
  const auto sorted = query + " ORDER BY a.k";
  const auto ordered = testing::BindSql(sorted, catalog);
  ASSERT_TRUE(ordered.ok()) << ordered.status();
  JoinSearchStats sort_stats;
  const auto result_with_sort =
      Optimize(*ordered, {.join_order = JoinOrderSearch::kDPhyp, .join_search_stats = &sort_stats});
  ASSERT_TRUE(result_with_sort.ok()) << result_with_sort.status();
  EXPECT_EQ(sort_stats.changed, 1U);
  EXPECT_EQ(PositionMismatch(*result_with_sort), std::nullopt);
  for (const auto& sql : {query + " LIMIT 1", query + " OFFSET 1", sorted + " LIMIT 1", window}) {
    SCOPED_TRACE(sql);
    const auto bound = testing::BindSql(sql, catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    const auto cost = Optimized(*bound, {.join_order = JoinOrderSearch::kDPccp});
    JoinSearchStats stats;
    const auto result =
        Optimize(*bound, {.join_order = JoinOrderSearch::kDPhyp, .join_search_stats = &stats});
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(Explain(*result), Explain(cost));
    EXPECT_EQ(stats.changed, 0U);
    EXPECT_EQ(PositionMismatch(*result), std::nullopt);
  }
}

std::string SharedAggregateWithOneReorderableReader() {
  return std::string{"WITH g AS (SELECT a.k AS k, COUNT(*) AS n"} + kFanout +
         " GROUP BY a.k) SELECT x.n, y.n FROM g x JOIN "
         "(SELECT k, n FROM g ORDER BY k LIMIT 1) y ON x.k = y.k";
}

TEST(PostUnnestingSearchTest, SharingRetryAfterFallbackDoesNotRecountVisitedRegions) {
  // A change to one reader schedules a sharing retry, but the oversized
  // sibling already forced a rebind. There are no unvisited siblings.
  auto query = SharedAggregateWithOneReorderableReader() + " LEFT JOIN (SELECT p.k FROM people p";
  for (int i = 0; i < 12; ++i) {
    query += std::format(" JOIN trips t{0} ON p.k = t{0}.k", i);
  }
  query += " GROUP BY p.k) z ON x.k = z.k";
  const auto bound = testing::BindSql(query, FanoutCatalog(20'000'000));
  ASSERT_TRUE(bound.ok()) << bound.status();
  JoinSearchStats stats;
  JoinSearchDetails trace;
  testing::TraceRecorder events;
  PlannerTrace recorder(events);
  recorder.Start();
  const auto result = Optimize(*bound, {.join_order = JoinOrderSearch::kDPhyp,
                                        .join_search_stats = &stats,
                                        .join_search_details = &trace,
                                        .trace = &recorder});
  recorder.Finish(result.ok());
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_NE(events.Find("descent", "skip_retry"), nullptr);
  EXPECT_NE(events.Find("extraction", "vertex_limit"), nullptr);
  EXPECT_TRUE(stats.NeedsLegacyPlan());
  EXPECT_EQ(stats.completed, 1U);
  EXPECT_EQ(stats.changed, 0U);
  EXPECT_EQ(trace.fallback_reason, JoinSearchReason::kVertexLimit);
  EXPECT_EQ(trace.trials, 1U);
  EXPECT_TRUE(std::ranges::any_of(trace.regions, [](const auto& region) {
    return region.outcome == "reordered" && !region.retained;
  }));
  EXPECT_TRUE(std::ranges::none_of(
      trace.regions, [](const auto& region) { return region.outcome == "unvisited"; }));
}

TEST(PostUnnestingSearchTest, RetriesWhenOnlyOneReaderCanReorderASharedAggregate) {
  // The repeated scan is large enough to materialize the group. Only the
  // first reader can move the SEMI. The second must keep its original order.
  const auto sql = SharedAggregateWithOneReorderableReader();
  const auto bound = testing::BindSql(sql, FanoutCatalog(20'000'000));
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto control = Optimized(*bound, {.join_order = JoinOrderSearch::kDPccp});
  const auto groups = MaterializableSubPlans(control);
  ASSERT_EQ(groups.size(), 1U) << Explain(control);
  ASSERT_EQ(groups.front().members.size(), 2U);
  JoinSearchStats stats;
  JoinSearchDetails trace;
  const BindOptions options{.join_order = JoinOrderSearch::kDPhyp,
                            .join_search_stats = &stats,
                            .join_search_details = &trace};
  RowEstimates estimates;
  auto trial = control;
  trial.root = SearchJoinRegions(control.root, estimates, options, {});
  ASSERT_EQ(stats.changed, 1U);
  EXPECT_TRUE(MaterializableSubPlans(trial).empty());
  const auto winner = Optimize(*bound, options);
  ASSERT_TRUE(winner.ok()) << winner.status();
  EXPECT_GT(stats.completed, 0U);
  EXPECT_EQ(trace.trials, 2U);
  EXPECT_TRUE(std::ranges::any_of(trace.regions, [](const auto& region) {
    return region.trial == 1 && region.outcome == "reordered" && !region.retained;
  }));
  EXPECT_TRUE(std::ranges::any_of(trace.regions, [](const auto& region) {
    return region.trial == 2 && region.reason == JoinSearchReason::kProtectedSharedInput;
  }));
  EXPECT_EQ(stats.changed, 0U);
  EXPECT_EQ(Explain(*winner), Explain(control));
  EXPECT_EQ(MaterializableSubPlans(*winner).size(), 1U);

  testing::TraceRecorder events;
  LogicalSteps observer;
  PlannerTrace decisions(events, {.level = TraceLevel::kSearch}, &observer);
  decisions.Start();
  decisions.BeginAttempt();
  auto traced = options;
  traced.trace = &decisions;
  const auto retry = Optimize(*bound, traced);
  decisions.Finish(retry.ok());
  ASSERT_TRUE(retry.ok()) << retry.status();
  EXPECT_EQ(Explain(*retry), Explain(*winner));
  EXPECT_EQ(trace.trials, 2U);
  const auto* lost = events.Find("trial", "lost_consumer");
  ASSERT_NE(lost, nullptr);
  ASSERT_EQ(observer.steps.size(), 32U);
  EXPECT_EQ(observer.steps[15].step, 15);
  EXPECT_EQ(observer.steps[15].trial_id, lost->trial_id);
  EXPECT_EQ(observer.steps[16].trial_id, lost->trial_id);
  EXPECT_EQ(observer.steps[17].step, 15);
  EXPECT_EQ(observer.steps[17].trial_id, lost->trial_id + 1);
  EXPECT_EQ(observer.steps[18].trial_id, lost->trial_id + 1);
  EXPECT_TRUE(std::ranges::any_of(events.events, [&](const TraceEvent& event) {
    return event.rule == "select_producer" && event.reason == "structural" &&
           event.trial_id == lost->trial_id && event.event_id < lost->event_id;
  }));
  const auto* protect = events.Find("protect", "retry");
  ASSERT_NE(protect, nullptr);
  EXPECT_EQ(protect->trial_id, lost->trial_id);
  EXPECT_LT(protect->event_id, lost->event_id);
  EXPECT_EQ(Metric(*protect, "previous"), 0);
  EXPECT_EQ(Metric(*protect, "protected"), 2);
  EXPECT_EQ(Metric(*protect, "lost_groups"), 1);
  EXPECT_NE(Metric(*protect, "candidate"), Narrow<int64_t>(protect->node_id));
  std::set<uint64_t> readers;
  for (const auto& event : events.events) {
    if (event.trial_id == lost->trial_id && event.rule == "protect_consumer") {
      readers.insert(event.node_id);
      EXPECT_EQ(event.reason, "no_reuse");
      EXPECT_GT(Metric(event, "output_id"), 0);
      EXPECT_GT(Metric(event, "producer"), 0);
      EXPECT_LT(event.event_id, protect->event_id);
    }
  }
  EXPECT_EQ(readers.size(), 2U);
  const auto* kept = events.Find("protect", "reuse_preserved");
  ASSERT_NE(kept, nullptr);
  EXPECT_EQ(kept->trial_id, lost->trial_id + 1);
  EXPECT_EQ(Metric(*kept, "protected"), 2);
  EXPECT_EQ(kept->node_id, protect->node_id);
  EXPECT_NE(events.Find("hold_estimate", "direct"), nullptr);
  ExpectSearchDiagnostics(events, trace, stats);
}

TEST(PostUnnestingSearchTest, SingleInnerKeepsTheBindersBuildSide) {
  const auto bound =
      testing::BindSql("SELECT a.k FROM people a JOIN trips b ON a.k = b.k", FanoutCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto input = Optimized(*bound, {.join_order = JoinOrderSearch::kDPccp});
  const auto& project = std::get<ProjectNode>(*input.root);
  auto join = std::get<JoinNode>(*project.input);
  // Deliberately keep the larger input as the build. Only the binder
  // decides this binary case, even if the second model would flip it.
  join.build = BuildSide::kRight;
  const auto binary = std::make_shared<const LogicalNode>(join);
  RowEstimates estimates;
  JoinSearchStats stats;
  const auto kept = SearchJoinRegions(binary, estimates, {.join_search_stats = &stats}, {});
  EXPECT_EQ(kept, binary);
  EXPECT_EQ(stats.completed, 0U);
  EXPECT_EQ(stats.declined, 1U);
}

TEST(PostUnnestingSearchTest, SearchesIndependentBranchesWithoutEnteringProtectedProducers) {
  const auto branch = std::string{"SELECT a.k AS k"} + kFanout;
  const auto bound = testing::BindSql(branch + " UNION ALL " + branch, FanoutCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto input = Optimized(*bound, {.join_order = JoinOrderSearch::kDPccp});
  const auto& branches = std::get<UnionAllNode>(*input.root).inputs;
  ASSERT_EQ(branches.size(), 2U);
  const auto& first = std::get<ProjectNode>(*branches[0]);
  RowEstimates estimates;
  JoinSearchStats stats;
  const BindOptions options{.join_order = JoinOrderSearch::kDPhyp, .join_search_stats = &stats};
  const auto next = SearchJoinRegions(input.root, estimates, options, {first.input.get()});
  testing::TraceRecorder events;
  PlannerTrace trace(events);
  trace.Start();
  const auto traced =
      SearchJoinRegions(input.root, estimates, {.trace = &trace}, {first.input.get()});
  const auto protected_id = trace.NodeId(first.input);
  trace.Finish(true);
  const auto* blocked = events.Find("region_entry", "protected_shared_input");
  ASSERT_NE(blocked, nullptr);
  EXPECT_EQ(blocked->node_id, protected_id);
  EXPECT_EQ(blocked->region_id, 1U);
  const auto* rejected = events.Find("region", "protected_shared_input");
  ASSERT_NE(rejected, nullptr);
  EXPECT_NE(rejected->node_id, blocked->node_id);
  EXPECT_EQ(Explain({.root = traced, .output = input.output}),
            Explain({.root = next, .output = input.output}));
  const auto& after = std::get<UnionAllNode>(*next).inputs;
  EXPECT_EQ(after[0], branches[0]);
  EXPECT_NE(after[1], branches[1]);
  EXPECT_EQ(stats.completed, 1U);
  EXPECT_EQ(stats.changed, 1U);
  EXPECT_EQ(OutputIds(*next), OutputIds(*input.root));
  EXPECT_EQ(PositionMismatch({.root = next, .output = input.output}), std::nullopt);
  const auto both = Optimize(*bound, options);
  ASSERT_TRUE(both.ok()) << both.status();
  EXPECT_EQ(stats.completed, 2U);
  EXPECT_EQ(stats.changed, 2U);
  EXPECT_EQ(PositionMismatch(*both), std::nullopt);
}

TEST(PostUnnestingSearchTest, FilteredSearchPreservesTheIdentityBudgetForTheSelectedRegion) {
  const auto branch = std::string{"SELECT a.k AS k"} + kFanout;
  const auto bound = testing::BindSql(branch + " UNION ALL " + branch, FanoutCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto input = Optimized(*bound, {.join_order = JoinOrderSearch::kDPccp});
  const auto& branches = std::get<UnionAllNode>(*input.root).inputs;
  ASSERT_EQ(branches.size(), 2U);

  // The protected branch inventories region 1 before reporting its barrier. Only
  // the entry to region 2 may consume the last identity, even at search detail.
  testing::TraceRecorder events;
  PlannerTrace trace(
      events,
      {.level = TraceLevel::kSearch, .max_events = 2, .region_id = 2, .rule = "region_entry"});
  trace.Start();
  const auto root_id = trace.NodeId(input.root);
  RowEstimates estimates(&trace);
  JoinSearchStats stats;
  const BindOptions options{.join_search_stats = &stats, .trace = &trace};
  const auto result = SearchJoinRegions(input.root, estimates, options, {branches[0].get()});
  const auto branch_id = trace.NodeId(branches[1]);
  trace.Finish(true);

  EXPECT_EQ(stats.completed, 1U);
  EXPECT_NE(result, input.root);
  const auto* entry = events.Find("region_entry", "directed");
  ASSERT_NE(entry, nullptr);
  EXPECT_EQ(entry->region_id, 2U);
  EXPECT_NE(entry->node_id, 0U);
  EXPECT_NE(entry->node_id, root_id);
  EXPECT_EQ(entry->node_id, branch_id);
  const auto* finish = events.Find("finish", "completed");
  ASSERT_NE(finish, nullptr);
  EXPECT_EQ(Metric(*finish, "dropped"), 0);
}

TEST(PostUnnestingSearchTest, DeclinedOuterRegionStillSearchesASafeChild) {
  const auto bound = testing::BindSql(std::string{"SELECT a.k"} + kFanout, FanoutCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto input = Optimized(*bound, {.join_order = JoinOrderSearch::kDPccp});
  const auto& lookup = std::get<ProjectNode>(*input.root).input;
  const auto& semi = std::get<JoinNode>(*lookup);
  // An unconnected input cannot join the region. Keep the cross step
  // and optimize its independent left input unless the step is guarded.
  constexpr ColumnId kExtra{999};
  auto extra = std::get<ScanNode>(*semi.right);
  extra.fields = {0};
  extra.ids = {kExtra};
  JoinNode cross{.left = input.root, .right = std::make_shared<const LogicalNode>(extra)};
  RowEstimates estimates;
  JoinSearchStats stats;
  const BindOptions options{.join_order = JoinOrderSearch::kDPhyp, .join_search_stats = &stats};
  const auto original = std::make_shared<const LogicalNode>(cross);
  const auto next = SearchJoinRegions(original, estimates, options, {});
  EXPECT_NE(next, original);
  EXPECT_EQ(stats.declined, 1U);
  EXPECT_EQ(stats.completed, 1U);
  EXPECT_EQ(stats.changed, 1U);
  EXPECT_EQ(OutputIds(*next), OutputIds(*original));
  EXPECT_EQ(std::get<JoinNode>(*next).right, cross.right);
  cross.build_row_limit = 5;
  const auto guarded = std::make_shared<const LogicalNode>(cross);
  stats = {};
  EXPECT_EQ(SearchJoinRegions(guarded, estimates, options, {}), guarded);
  EXPECT_EQ(stats.completed, 0U);
}

TEST(PostUnnestingSearchTest, ExhaustionKeepsTheWholeRegionAndReportsTheReason) {
  const auto bound = testing::BindSql(std::string{"SELECT a.k"} + kFanout, FanoutCatalog());
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto input = Optimized(*bound, {.join_order = JoinOrderSearch::kDPccp});
  RowEstimates estimates;
  JoinSearchStats stats;
  JoinSearchDetails trace;
  const BindOptions options{.join_order = JoinOrderSearch::kDPhyp,
                            .join_search_stats = &stats,
                            .join_search_details = &trace};
  EXPECT_EQ(SearchJoinRegions(input.root, estimates, options, {}, {.max_work = 1}), input.root);
  EXPECT_EQ(stats.work_limit, 1U);
  EXPECT_EQ(trace.fallback_reason, JoinSearchReason::kWorkLimit);
  ASSERT_EQ(trace.regions.size(), 1U);
  EXPECT_EQ(trace.regions.front().work, stats.work);
  trace = {};
  EXPECT_TRUE(stats.NeedsLegacyPlan());
  EXPECT_EQ(stats.work, 1U);
  EXPECT_EQ(stats.completed, 0U);
  stats = {};
  EXPECT_EQ(SearchJoinRegions(input.root, estimates, options, {}, {.max_entries = 2}), input.root);
  EXPECT_EQ(stats.memo_limit, 1U);
  EXPECT_EQ(trace.fallback_reason, JoinSearchReason::kMemoLimit);
  ASSERT_EQ(trace.regions.size(), 1U);
  EXPECT_EQ(trace.regions.front().entries, stats.entries);
  EXPECT_TRUE(stats.NeedsLegacyPlan());
  EXPECT_EQ(stats.entries, 2U);
  EXPECT_EQ(stats.changed, 0U);
  // A grouped input hides a smaller eligible region. A vertex stop must
  // keep it intact too, without attempting searches inside the input.
  std::string sql = std::string{"SELECT a.k FROM (SELECT a.k AS k"} + kFanout + " GROUP BY a.k) a";
  for (int i = 0; i < 12; ++i) {
    sql += std::format(" JOIN trips t{0} ON a.k = t{0}.k", i);
  }
  const auto large = testing::BindSql(sql, FanoutCatalog());
  ASSERT_TRUE(large.ok()) << large.status();
  stats = {};
  const auto outer = Optimized(*large, {.join_order = JoinOrderSearch::kDPccp});
  EXPECT_EQ(SearchJoinRegions(outer.root, estimates, options, {}), outer.root);
  EXPECT_EQ(stats.vertex_limit, 1U);
  EXPECT_EQ(stats.work, 0U);
  EXPECT_EQ(stats.entries, 0U);
}

TEST(PostUnnestingSearchTest, DeclinedPreservedBuildKeepsItsStreamingProbe) {
  auto catalog = FanoutCatalog();
  const auto add = [&](const char* name, int64_t rows) {
    auto table = std::make_shared<testing::FakeTable>(
        arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())}),
        rows);
    table->WithStats(0, 0, {.min = 1, .max = 1, .rows = rows});
    table->WithStats(0, 1, {.min = 100, .max = 199, .rows = rows});
    EXPECT_TRUE(catalog.Register(name, table).ok());
  };
  add("repeated_a", 100);
  add("repeated_b", 50);
  const auto bound = testing::BindSql(
      "SELECT a.k FROM repeated_a a JOIN repeated_b b ON a.k = b.k "
      "WHERE EXISTS (SELECT 1 FROM visits d WHERE d.k = a.v)",
      catalog);
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto probe = Optimized(*bound, {.join_order = JoinOrderSearch::kDPccp});
  const auto* original = testing::FirstJoin(probe);
  ASSERT_NE(original, nullptr);
  ASSERT_EQ(original->kind, JoinKind::kSemi);
  ASSERT_EQ(original->build, BuildSide::kRight);

  // Alone the probe wins by checking existence before the 5,000-row fanout.
  // The new INNER probes a SEMI sink, ending the streaming pipeline.
  RowEstimates estimates;
  JoinSearchStats stats;
  const BindOptions options{.join_order = JoinOrderSearch::kDPhyp, .join_search_stats = &stats};
  const LogicalPlan winner{.root = SearchJoinRegions(probe.root, estimates, options, {}),
                           .output = probe.output};
  ASSERT_EQ(stats.changed, 1U);
  const auto* inner = testing::FirstJoin(winner);
  ASSERT_NE(inner, nullptr);
  ASSERT_EQ(inner->kind, JoinKind::kInner);
  const auto& input = inner->build == BuildSide::kRight ? inner->left : inner->right;
  const auto* sink = std::get_if<JoinNode>(input.get());
  ASSERT_NE(sink, nullptr);
  ASSERT_TRUE(EmitsBuildRows(sink->kind, sink->build));

  // The parent must still check its left build. A non-streaming right input
  // would force a right build, whose empty result could skip the checked cast.
  const auto checked =
      testing::BindSql("SELECT k FROM picked WHERE CAST(v + 40000 AS SMALLINT) > 0", catalog);
  ASSERT_TRUE(checked.ok()) << checked.status();
  auto last = MaxColumnId(*probe.root);
  const auto left =
      CloneWithFreshIds(Optimized(*checked, {.join_order = JoinOrderSearch::kDPccp}).root, last);
  const auto parent = std::make_shared<const LogicalNode>(
      JoinNode{.kind = JoinKind::kSemi,
               .left = left,
               .right = probe.root,
               .keys = {{.left = {.id = OutputIds(*left).front()},
                         .right = {.id = OutputIds(*probe.root).front()}}},
               .build = BuildSide::kLeft});
  stats = {};
  EXPECT_EQ(SearchJoinRegions(parent, estimates, options, {}), parent);
  EXPECT_EQ(stats.changed, 0U);
}

}  // namespace
}  // namespace antb1::plan
