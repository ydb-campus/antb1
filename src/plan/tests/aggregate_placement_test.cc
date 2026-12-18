#include "../aggregate_placement.h"

#include <format>
#include <limits>
#include <numeric>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "antb1/plan/binder.h"
#include "antb1/plan/catalog.h"
#include "antb1/plan/explain.h"
#include "antb1/plan/join_search_details.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/optimizer.h"
#include "antb1/plan/shared_sub_plans.h"
#include "antb1/sql/parser.h"

#include "../join_statistics.h"
#include "../union_aggregate.h"
#include "plan_test_util.h"
#include "trace_test_util.h"

namespace antb1::plan {
namespace {

using testing::BindSql;
using testing::MakeCatalog;

LogicalPlan Planned(std::string_view sql) {
  static const Catalog catalog = MakeCatalog();
  auto plan = BindSql(sql, catalog);
  EXPECT_TRUE(plan.ok()) << sql << ": " << plan.status().ToString();
  return plan.ok() ? Optimized(*plan) : LogicalPlan{};
}

// A catalog of its own for the gate's cases, so that declaring statistics here cannot move another
// suite's expectations. `facts` holds 1000 rows: `few` takes 10 distinct values, `many` is unique,
// and `plain` declares nothing. The dimensions differ only in how many of the facts' keys they
// carry, which is what the gate's conditions turn on.
Catalog GateCatalog() {
  Catalog catalog;
  const auto facts = std::make_shared<testing::FakeTable>(
      arrow::schema({arrow::field("few", arrow::int32()), arrow::field("many", arrow::int32()),
                     arrow::field("plain", arrow::int32()), arrow::field("v", arrow::int32())}),
      1000);
  facts->WithDistinctCount(0, /*field=*/0, 10).WithDistinctCount(0, /*field=*/1, 1000);
  const auto wide =
      std::make_shared<testing::FakeTable>(arrow::schema({arrow::field("dk", arrow::int32())}), 10);
  wide->WithDistinctCount(0, /*field=*/0, 10);
  const auto narrow =
      std::make_shared<testing::FakeTable>(arrow::schema({arrow::field("dk", arrow::int32())}), 2);
  narrow->WithDistinctCount(0, /*field=*/0, 2);
  // Carries every value of the facts' unique key, so a join on it discards nothing and the
  // reduction test is reached rather than shadowed by the condition checked before it.
  const auto twin = std::make_shared<testing::FakeTable>(
      arrow::schema({arrow::field("dk", arrow::int32())}), 1000);
  twin->WithDistinctCount(0, /*field=*/0, 1000);
  // A chain of three, the shape the iterated walk was added for in miniature. The join order
  // search picks `(deep JOIN mid) JOIN top` because `top` is the largest of the three, which is
  // what puts `deep` two joins below the aggregate rather than one. `deep` holds two rows per key,
  // so its pre-grouping reduces by two -- under the reduction the gate asks for, leaving the
  // narrowing to carry it. `mid.g` declares no distinct count, so the nearest placement's group
  // count is unknown exactly as the measured query's is.
  const auto deep = std::make_shared<testing::FakeTable>(
      arrow::schema({arrow::field("mk", arrow::int32()), arrow::field("v", arrow::int32()),
                     arrow::field("dw", arrow::binary()), arrow::field("ak", arrow::int32())}),
      1000);
  deep->WithDistinctCount(0, /*field=*/0, 500).WithDistinctCount(0, /*field=*/2, 500);
  const auto mid = std::make_shared<testing::FakeTable>(
      arrow::schema({arrow::field("mk", arrow::int32()), arrow::field("tk", arrow::int32()),
                     arrow::field("g", arrow::binary())}),
      500);
  mid->WithDistinctCount(0, /*field=*/0, 500).WithDistinctCount(0, /*field=*/1, 500);
  const auto top = std::make_shared<testing::FakeTable>(
      arrow::schema({arrow::field("tk", arrow::int32()), arrow::field("w1", arrow::binary()),
                     arrow::field("w2", arrow::binary()), arrow::field("w3", arrow::binary())}),
      5000);
  top->WithDistinctCount(0, /*field=*/0, 500);
  const auto must = [](const arrow::Status& status) { EXPECT_TRUE(status.ok()) << status; };
  must(catalog.Register("deep", deep));
  must(catalog.Register("mid", mid));
  must(catalog.Register("top", top));
  must(catalog.Register("facts", facts));
  must(catalog.Register("wide", wide));
  must(catalog.Register("narrow", narrow));
  must(catalog.Register("twin", twin));
  return catalog;
}

// Placements over the gate's own catalog, which is where the chain fixture lives. The bound plan,
// for the reason Verdicts gives.
std::vector<std::string> GatePlacements(std::string_view sql) {
  static const Catalog catalog = GateCatalog();
  auto plan = BindSql(sql, catalog, {.join_order = JoinOrderSearch::kDPccp});
  EXPECT_TRUE(plan.ok()) << sql << ": " << plan.status().ToString();
  std::vector<std::string> out;
  if (!plan.ok()) {
    return out;
  }
  for (const AggregatePlacement& p : AggregatePlacements(*plan)) {
    out.push_back(std::string(p.left_is_aggregated ? "left " : "right ") +
                  std::to_string(p.pre_grouping.size()) + "+" +
                  std::to_string(p.grouping_from_aggregated_side) +
                  (p.joins_down > 1 ? " " + std::to_string(p.joins_down) + " down" : ""));
  }
  return out;
}

// The optimized plan of a gate-catalog query, to read the shape the exchange built.
std::string GatePlan(std::string_view sql) {
  static const Catalog catalog = GateCatalog();
  auto plan = BindSql(sql, catalog, {.join_order = JoinOrderSearch::kDPccp});
  EXPECT_TRUE(plan.ok()) << sql << ": " << plan.status().ToString();
  return plan.ok() ? Explain(Optimized(*plan, {.join_order = JoinOrderSearch::kDPccp}))
                   : std::string();
}

std::vector<std::string> Verdicts(std::string_view sql) {
  static const Catalog catalog = GateCatalog();
  auto plan = BindSql(sql, catalog, {.join_order = JoinOrderSearch::kDPccp});
  EXPECT_TRUE(plan.ok()) << sql << ": " << plan.status().ToString();
  std::vector<std::string> out;
  if (!plan.ok()) {
    return out;
  }
  // The bound plan, not the optimized one: a verdict is what the gate makes of a placement
  // *before* the exchange, and Optimize performs the ones it calls worth -- so reading the
  // optimized plan would ask the gate about a plan it has already changed.
  for (const AggregatePlacement& p : AggregatePlacements(*plan)) {
    out.emplace_back(ToString(p.verdict));
  }
  return out;
}

// Each placement as "<side> <pre-grouping size>+<from the grouping set>[ padding]", so a case reads
// as the three things a rewrite would need: which input to group, how wide the pre-grouping is, and
// whether the final step has to pad an unmatched row.
std::vector<std::string> Placements(std::string_view sql) {
  std::vector<std::string> out;
  for (const AggregatePlacement& p : AggregatePlacements(Planned(sql))) {
    out.push_back(std::string(p.left_is_aggregated ? "left " : "right ") +
                  std::to_string(p.pre_grouping.size()) + "+" +
                  std::to_string(p.grouping_from_aggregated_side) +
                  (p.needs_identity ? " padding" : "") +
                  (p.joins_down > 1 ? " " + std::to_string(p.joins_down) + " down" : ""));
  }
  return out;
}

// The chain fixture's query: the aggregate reads `deep`, which the join order search puts two
// joins below it, and groups by `top`'s three VARCHARs and `mid`'s one.
constexpr std::string_view kChain =
    "SELECT top.w1, top.w2, top.w3, mid.g, SUM(deep.v) FROM deep, mid, top "
    "WHERE deep.mk = mid.mk AND mid.tk = top.tk GROUP BY top.w1, top.w2, top.w3, mid.g";

// The shape ADR 0032 is written for: the aggregates read one input, the grouping key comes from the
// other, and the pre-grouping is the join key alone. `ok` holds the aggregated side.
TEST(AggregatePlacementTest, FindsTheShapeTheAdrIsWrittenFor) {
  EXPECT_EQ(Placements("SELECT t.i16, SUM(ok.i16) FROM t, ok WHERE t.i32 = ok.i16 GROUP BY t.i16"),
            (std::vector<std::string>{"right 1+0"}));
}

// An aggregate over an expression of two columns of one input. This is the shape of one of the two
// queries the ADR measures, and it is why a Compute between the aggregate and the join has to be
// looked through rather than refused: the aggregate's argument is the Compute's own column, and
// only the expression says which input computed it.
TEST(AggregatePlacementTest, LooksThroughAComputeToTheColumnsAnExpressionReads) {
  EXPECT_EQ(Placements("SELECT t.i16, SUM(ok.i16 * 2) FROM t, ok WHERE t.i32 = ok.i16 "
                       "GROUP BY t.i16"),
            (std::vector<std::string>{"right 1+0"}));
}

// Condition 3's second half, which is the one that changes aggregate *values* when it is dropped: a
// grouping column from the aggregated side must join the pre-grouping, so the count rises to two.
TEST(AggregatePlacementTest, AGroupingColumnOfTheAggregatedSideJoinsThePreGrouping) {
  EXPECT_EQ(Placements("SELECT t.i16, ok.s, SUM(ok.i16) FROM t, ok WHERE t.i32 = ok.i16 "
                       "GROUP BY t.i16, ok.s"),
            (std::vector<std::string>{"right 2+1"}));
}

// The aggregated side is the null-supplying input, so an unmatched row of the preserved side has no
// partial to read and the final step has to supply the aggregate over the empty set.
TEST(AggregatePlacementTest, ReportsPaddingWhenTheAggregatedSideCanBeMissing) {
  EXPECT_EQ(Placements("SELECT t.i16, SUM(ok.i16) FROM t LEFT JOIN ok ON t.i32 = ok.i16 "
                       "GROUP BY t.i16"),
            (std::vector<std::string>{"right 1+0 padding"}));
}

// The preserved side aggregated instead: the join invents no row of `t`, so nothing has to be
// padded even though the join is the same outer one.
TEST(AggregatePlacementTest, NoPaddingWhenThePreservedSideIsTheAggregatedOne) {
  EXPECT_EQ(Placements("SELECT ok.i16, SUM(t.i32) FROM t LEFT JOIN ok ON t.i32 = ok.i16 "
                       "GROUP BY ok.i16"),
            (std::vector<std::string>{"left 1+0"}));
}

// The note a reader sees, pinned here because it is the whole of what G1 ships: the pass is
// internal and `EXPLAIN` is its only consumer.
TEST(AggregatePlacementTest, SaysSoInExplain) {
  const std::string plan =
      Explain(Planned("SELECT t.i16, ok.s, SUM(ok.i16) FROM t LEFT JOIN ok ON t.i32 = ok.i16 GROUP "
                      "BY t.i16, ok.s"));
  // "unknown" because `ok` declares no statistics, so nothing estimates the groups a pre-grouping
  // of it would build -- and an unknown is a refusal here, since a small group count is what would
  // argue for the rewrite.
  EXPECT_NE(plan.find("[groupable below the right of join, 2 keys, 1 from the grouping set, "
                      "padding, unknown]"),
            std::string::npos)
      << plan;
}

// COUNT(*) beside a call that names a side, on the null-supplying input. Reported, and the point
// of the case is the identity the note stands for: the written query answers 1 for a preserved row
// with no match, because the join gave it one padded row to count, where every other kind answers
// what it answers over no rows at all.
TEST(AggregatePlacementTest, CountStarIsTheOneWhosePaddedValueIsNotEmpty) {
  EXPECT_EQ(
      Placements("SELECT t.i16, COUNT(*), COUNT(ok.i16) FROM t LEFT JOIN ok ON t.i32 = ok.i16 "
                 "GROUP BY t.i16"),
      (std::vector<std::string>{"right 1+0 padding"}));
}

// A join key whose two types differ: the narrower side is widened by a Compute on its own branch,
// so the column the aggregated side groups by is below the join after all and the placement stands.
// Worth a case because the opposite is easy to assume.
TEST(AggregatePlacementTest, AWidenedJoinKeyIsStillBelowTheJoin) {
  EXPECT_EQ(Placements("SELECT t.i16, SUM(ok.i16) FROM t, ok WHERE t.i32 = ok.i16 GROUP BY t.i16"),
            (std::vector<std::string>{"right 1+0"}));
}

// A grouping column of the aggregated side that a Compute above the join defines. The pre-grouping
// names the column that computed it, which exists below the join, rather than the one the grouping
// set names, which does not.
TEST(AggregatePlacementTest, AComputedGroupingColumnNamesWhatComputedIt) {
  EXPECT_EQ(Placements("SELECT ok.i16 + 1, SUM(ok.i16) FROM t, ok WHERE t.i16 = ok.i16 "
                       "GROUP BY ok.i16 + 1"),
            (std::vector<std::string>{"right 1+0"}));
}

// The gate, on the one shape it exists to admit: the pre-grouping reduces ten to one, and the join
// above keeps every row because the dimension carries every key the facts hold.
TEST(AggregatePlacementTest, TheGateAdmitsAReductionTheJoinKeeps) {
  EXPECT_EQ(Verdicts("SELECT wide.dk, SUM(facts.v) FROM facts, wide WHERE facts.few = wide.dk "
                     "GROUP BY wide.dk"),
            (std::vector<std::string>{"worth"}));
}

TEST(AggregatePlacementTest, PricesPartialGroupingAfterAFilteredLookup) {
  constexpr int64_t kEvents = 100'000;
  constexpr int64_t kCalendar = 1'000;
  constexpr int64_t kActors = 100;
  struct Case {
    int64_t first_slot = 101;
    int64_t last_slot = 150;
    int64_t calendar_max = kCalendar;
    int64_t calendar_nulls = 0;
    int64_t last_bucket = 200;
    bool known_slots = true;
    bool known_calendar_keys = true;
    bool known_buckets = true;
    bool date_slots = false;
    std::string_view select = "c.bucket = 10";
    std::string_view amount = "e.score";
    bool expect_partial = false;
    bool expect_ordinary = false;
  };
  for (const auto& c :
       {Case{.expect_partial = true},
        Case{.last_slot = 1100},
        Case{.first_slot = 0},
        Case{.first_slot = 1, .last_slot = kCalendar},
        Case{.known_slots = false},
        Case{.known_calendar_keys = false},
        Case{.calendar_max = 2000},
        Case{.calendar_nulls = 1},
        Case{.known_buckets = false},
        Case{.last_bucket = 10, .expect_ordinary = true},
        Case{.select = "c.bucket = 10 AND c.slot > 120"},
        Case{.select = "c.bucket = 10 AND c.bucket IN (20, 21)"},
        Case{.select = "c.bucket = 10 AND c.bucket IN (10, 11)", .expect_partial = true},
        Case{.select = "c.slot = 105"},
        Case{.select = "c.bucket = 999"},
        Case{.select = "c.bucket = 10 AND c.slot IN (101,102)"},
        Case{.amount = "CAST(e.score AS BIGINT)", .expect_partial = true},
        Case{.date_slots = true, .expect_partial = true},
        Case{.amount = "e.real_score"},
        Case{.amount = "CAST(e.score AS HUGEINT)"}}) {
    SCOPED_TRACE(std::format("fact [{},{}], lookup end {}, nulls {}, bucket end {}, filter {}",
                             c.first_slot, c.last_slot, c.calendar_max, c.calendar_nulls,
                             c.last_bucket, c.select));
    Catalog catalog;
    const auto slot_type = c.date_slots ? arrow::date32() : arrow::int32();
    const auto events = std::make_shared<testing::FakeTable>(
        arrow::schema({arrow::field("actor", arrow::int32()), arrow::field("slot", slot_type),
                       arrow::field("score", arrow::int32()),
                       arrow::field("real_score", arrow::float64())}),
        kEvents);
    events->WithStats(0, 0, {.min = 1, .max = kActors, .rows = kEvents});
    if (c.known_slots) {
      events->WithStats(0, 1, {.min = c.first_slot, .max = c.last_slot, .rows = kEvents});
    }
    const auto calendar = std::make_shared<testing::FakeTable>(
        arrow::schema({arrow::field("slot", slot_type), arrow::field("bucket", arrow::int32())}),
        kCalendar);
    if (c.known_calendar_keys) {
      calendar->WithStats(
          0, 0,
          {.min = 1, .max = c.calendar_max, .null_count = c.calendar_nulls, .rows = kCalendar});
    }
    if (c.known_buckets) {
      calendar->WithStats(0, 1, {.min = 1, .max = c.last_bucket, .rows = kCalendar});
    }
    const auto actors =
        std::make_shared<testing::FakeTable>(arrow::schema({arrow::field("actor", arrow::int32()),
                                                            arrow::field("name", arrow::binary())}),
                                             kActors);
    actors->WithStats(0, 0, {.min = 1, .max = kActors, .rows = kActors});
    ASSERT_TRUE(catalog.Register("events", events).ok());
    ASSERT_TRUE(catalog.Register("calendar", calendar).ok());
    ASSERT_TRUE(catalog.Register("actors", actors).ok());
    const auto plan =
        BindSql(std::format("SELECT a.name, c.bucket, SUM({}) FROM events e "
                            "JOIN calendar c ON e.slot = c.slot JOIN actors a ON e.actor = a.actor "
                            "WHERE {} GROUP BY a.name, c.bucket",
                            c.amount, c.select),
                catalog, {.join_order = JoinOrderSearch::kDPccp});
    ASSERT_TRUE(plan.ok()) << plan.status();
    const auto placements = AggregatePlacements(*plan);
    ASSERT_EQ(placements.size(), 1U);
    const auto& placement = placements.front();
    EXPECT_EQ(placement.filtered_lookup, c.expect_partial);
    if (c.expect_partial) {
      EXPECT_EQ(placement.verdict, AggregatePlacement::Verdict::kWorth);
      // The estimate assigns all five selected calendar keys to the event range of 50
      // slots. The footer statistics cannot establish where those five keys lie.
      EXPECT_EQ(placement.rows_below, 10'000);
      EXPECT_EQ(placement.groups, 100);
    } else if (!c.expect_ordinary) {
      EXPECT_NE(placement.verdict, AggregatePlacement::Verdict::kWorth);
    }
    const auto check_partial = [&](const LogicalPlan& bound) {
      const auto optimized = Optimized(bound, {.join_order = JoinOrderSearch::kDPccp});
      EXPECT_EQ(PositionMismatch(optimized), std::nullopt);
      const std::string text = Explain(optimized);
      const std::size_t group = text.find("GroupAggregate");
      ASSERT_NE(group, std::string::npos);
      EXPECT_EQ(text.find("GroupAggregate", group + 1) != std::string::npos,
                c.expect_partial || c.expect_ordinary)
          << text;
      EXPECT_EQ(Explain(Optimized(optimized, {.join_order = JoinOrderSearch::kDPccp})), text);
    };
    check_partial(*plan);
    if (c.expect_partial && !c.date_slots && c.select == "c.bucket = 10" && c.amount == "e.score") {
      const auto& outer = std::get<JoinNode>(*placement.join);
      const auto& source = placement.left_is_aggregated ? outer.left : outer.right;
      const auto& inner = std::get<JoinNode>(*source);
      const bool fact_left = std::holds_alternative<ScanNode>(*inner.left);
      const auto check_lookup = [&](std::string_view name, std::string_view reason, auto edit,
                                    bool accepts = false) {
        SCOPED_TRACE(name);
        auto changed = inner;
        auto& fact = fact_left ? changed.left : changed.right;
        auto& lookup = fact_left ? changed.right : changed.left;
        edit(changed, fact, lookup);
        const auto replace = [&](auto& self, const LogicalNodePtr& node) -> LogicalNodePtr {
          if (node == source) {
            return std::make_shared<LogicalNode>(changed);
          }
          auto inputs = InputsOf(*node);
          for (auto& input : inputs) {
            input = self(self, input);
          }
          return WithInputs(*node, std::move(inputs));
        };
        const auto root = replace(replace, plan->root);
        const auto plans = AggregatePlacements({.root = root, .output = plan->output});
        ASSERT_EQ(plans.size(), 1U);
        EXPECT_EQ(plans.front().filtered_lookup, accepts);

        testing::TraceRecorder sink;
        PlannerTrace trace(sink);
        trace.Start();
        auto last = MaxColumnId(*root);
        const auto result =
            ExchangeAggregates(root, last, {}, ExchangeMode::kFilteredLookups, &trace);
        trace.Finish(true);
        EXPECT_EQ(result != root, accepts);
        const auto* slice = sink.Find("lookup_slice", reason);
        ASSERT_NE(slice, nullptr) << reason;
        EXPECT_EQ(slice->outcome, accepts ? TraceOutcome::kApplied : TraceOutcome::kRejected);
        if (accepts) {
          EXPECT_EQ(testing::Fact(*slice, "fact_non_null"), kEvents);
          EXPECT_EQ(testing::Fact(*slice, "selected"), 5);
          EXPECT_EQ(testing::Fact(*slice, "fact_span"), 50);
          EXPECT_EQ(testing::Fact(*slice, "rows"), 10'000);
          const auto* price = sink.Find("partial_cost", "reduction");
          ASSERT_NE(price, nullptr);
          EXPECT_EQ(slice->node_id, price->node_id);
          EXPECT_EQ(testing::Fact(*slice, "join_id"), testing::Fact(*price, "join_id"));
          EXPECT_EQ(testing::Fact(*price, "rows_below"), 10'000);
          EXPECT_EQ(testing::Fact(*price, "groups"), kActors);
        }
      };
      check_lookup(
          "fact on the other side", "selected_fraction",
          [](JoinNode& join, auto&, auto&) {
            std::swap(join.left, join.right);
            std::swap(join.keys.front().left, join.keys.front().right);
          },
          true);
      check_lookup("NULL-equal key", "null_equal",
                   [](JoinNode& join, auto&, auto&) { join.keys.front().null_equal = true; });
      check_lookup("pad unmatched rows", "requires_inner_join",
                   [](JoinNode& join, auto&, auto&) { join.kind = JoinKind::kFull; });
      check_lookup("two keys", "key_count",
                   [](JoinNode& join, auto&, auto&) { join.keys.push_back(join.keys.front()); });
      check_lookup("unknown fact cardinality", "unknown_rows", [&](JoinNode&, auto& fact, auto&) {
        auto scan = std::get<ScanNode>(*fact);
        auto unknown = std::make_shared<testing::FakeTable>(events->schema(), std::nullopt);
        unknown->WithStats(0, 0, {.min = 1, .max = kActors, .rows = kEvents})
            .WithStats(0, 1, {.min = 101, .max = 150, .rows = kEvents});
        scan.table = std::move(unknown);
        fact = std::make_shared<LogicalNode>(std::move(scan));
      });

      const auto change_lookup_stats = [&](std::optional<int64_t> rows, int64_t last_bucket,
                                           int64_t null_slots = 0) {
        return [&, rows, last_bucket, null_slots](JoinNode&, auto&, auto& lookup) {
          auto filter = std::get<FilterNode>(*lookup);
          auto scan = std::get<ScanNode>(*filter.input);
          auto stats = std::make_shared<testing::FakeTable>(calendar->schema(), rows);
          stats
              ->WithStats(0, 0,
                          {.min = 1, .max = kCalendar, .null_count = null_slots, .rows = kCalendar})
              .WithStats(0, 1, {.min = 1, .max = last_bucket, .rows = kCalendar});
          scan.table = std::move(stats);
          filter.input = std::make_shared<LogicalNode>(std::move(scan));
          lookup = std::make_shared<LogicalNode>(std::move(filter));
        };
      };
      check_lookup("unknown lookup cardinality", "unknown_rows",
                   change_lookup_stats(std::nullopt, 200));
      check_lookup("empty lookup", "lookup_size", change_lookup_stats(0, 200));
      check_lookup("all lookup slots NULL", "unknown_lookup_range",
                   change_lookup_stats(kCalendar, 200, kCalendar));
      check_lookup("estimated slice outside the filter range", "nothing_selected",
                   change_lookup_stats(kCalendar, 5));
      check_lookup("slice at least as wide as the probe range", "selection_not_narrower",
                   change_lookup_stats(kCalendar, 10));
      const auto change_fact_stats = [&](int64_t null_slots) {
        return [&, null_slots](JoinNode&, auto& fact, auto&) {
          auto scan = std::get<ScanNode>(*fact);
          auto stats = std::make_shared<testing::FakeTable>(events->schema(), kEvents);
          stats->WithStats(0, 0, {.min = 1, .max = kActors, .rows = kEvents})
              .WithStats(0, 1, {.min = 101, .max = 150, .null_count = null_slots, .rows = kEvents});
          scan.table = std::move(stats);
          fact = std::make_shared<LogicalNode>(std::move(scan));
        };
      };
      check_lookup("no non-NULL probe keys", "unknown_fact_range", change_fact_stats(kEvents));
      check_lookup("ordinary estimate already larger", "no_increase",
                   change_fact_stats(kEvents - 1000));
      check_lookup(
          "lookup filter over a projection", "unknown_field", [](JoinNode&, auto&, auto& lookup) {
            auto filter = std::get<FilterNode>(*lookup);
            ProjectNode project{.input = filter.input};
            const auto& scan = std::get<ScanNode>(*filter.input);
            int position = 0;
            for (const auto id : scan.ids) {
              project.columns.push_back(
                  BoundColumn{.index = position++, .id = id, .type = LogicalType::kInteger});
              project.ids.push_back(id);
            }
            filter.input = std::make_shared<LogicalNode>(std::move(project));
            lookup = std::make_shared<LogicalNode>(std::move(filter));
          });
    }
    if (c.select != "c.bucket = 10" || c.amount != "e.score") {
      continue;
    }
    const auto late = BindSql(
        "SELECT name, bucket, total FROM ("
        "SELECT a.name, c.bucket, SUM(e.score) AS total FROM events e "
        "JOIN calendar c ON e.slot = c.slot JOIN actors a ON e.actor = a.actor "
        "WHERE c.bucket IN (10, 11) GROUP BY a.name, c.bucket) g WHERE bucket = 10",
        catalog, {.join_order = JoinOrderSearch::kDPccp});
    ASSERT_TRUE(late.ok()) << late.status();
    check_partial(*late);
  }
}

TEST(AggregatePlacementTest, SharesExactPartialsBelowTheFinalDecimalRollup) {
  constexpr int64_t kEvents = 30'000'000;
  constexpr int64_t kActors = 300'000;
  constexpr int64_t kCalendar = 1'000;
  struct Case {
    std::uint8_t precision;
    int64_t actor_rows = kActors;
    bool shares = true;
  };
  for (const auto c :
       {Case{.precision = 8}, Case{.precision = 18}, Case{.precision = 0, .shares = false},
        Case{.precision = 18, .actor_rows = 50'000'000'000, .shares = false}}) {
    SCOPED_TRACE(std::format("precision {} with {} lookup rows", c.precision, c.actor_rows));
    const auto score_type =
        c.precision == 0 ? arrow::int64() : ToArrow(LogicalType::Decimal(c.precision, 0));
    Catalog catalog;
    const auto events = std::make_shared<testing::FakeTable>(
        arrow::schema({arrow::field("actor", arrow::int32()), arrow::field("slot", arrow::int32()),
                       arrow::field("score", score_type)}),
        kEvents);
    events->WithStats(0, 0, {.min = 1, .max = kActors, .rows = kEvents})
        .WithStats(0, 1, {.min = 101, .max = 150, .rows = kEvents});
    const auto calendar = std::make_shared<testing::FakeTable>(
        arrow::schema(
            {arrow::field("slot", arrow::int32()), arrow::field("bucket", arrow::int32())}),
        kCalendar);
    calendar->WithStats(0, 0, {.min = 1, .max = kCalendar, .rows = kCalendar})
        .WithStats(0, 1, {.min = 1, .max = 200, .rows = kCalendar});
    const auto actors =
        std::make_shared<testing::FakeTable>(arrow::schema({arrow::field("actor", arrow::int32()),
                                                            arrow::field("name", arrow::binary())}),
                                             c.actor_rows);
    actors->WithStats(0, 0, {.min = 1, .max = kActors, .rows = c.actor_rows});
    ASSERT_TRUE(catalog.Register("events", events).ok());
    ASSERT_TRUE(catalog.Register("calendar", calendar).ok());
    ASSERT_TRUE(catalog.Register("actors", actors).ok());
    const auto branch = [](int bucket) {
      return std::format(
          "SELECT a.name, SUM(e.score) AS total "
          "FROM events e JOIN calendar c ON e.slot=c.slot JOIN actors a ON e.actor=a.actor "
          "WHERE c.bucket={} GROUP BY a.name,c.bucket",
          bucket);
    };
    const auto plan = testing::PlanSql(
        std::format("SELECT x.name, x.total AS a, y.total AS b "
                    "FROM ({}) x JOIN ({}) y ON x.name=y.name ORDER BY x.name LIMIT 2",
                    branch(10), branch(11)),
        catalog);
    ASSERT_TRUE(plan.ok()) << plan.status();
    const auto& optimized = *plan;
    const auto groups = MaterializableSubPlans(optimized);
    const auto shared = std::ranges::find_if(
        groups, [](const auto& group) { return group.combined_producer != nullptr; });
    ASSERT_EQ(shared != groups.end(), c.shares) << Explain(optimized);
    if (shared != groups.end()) {
      EXPECT_EQ(shared->members.size(), 2U);
      EXPECT_FALSE(shared->separate_partition_states);
    }
    if (!c.shares) {
      continue;
    }

    const auto no_sharing_through = [&](bool outer_join) {
      const auto change_rollup = [&](auto& self, const LogicalNodePtr& node) -> LogicalNodePtr {
        const auto* aggregate = std::get_if<GroupAggregateNode>(node.get());
        const auto* join =
            aggregate == nullptr ? nullptr : std::get_if<JoinNode>(aggregate->input.get());
        if (join != nullptr && std::ranges::any_of(aggregate->aggregates, [](const auto& call) {
              return call.arg && call.arg->type.width() == LogicalType::kMaxDecimalWidth;
            })) {
          auto changed = *join;
          if (outer_join) {
            changed.kind = JoinKind::kLeft;
          } else {
            changed.left =
                std::make_shared<LogicalNode>(LimitNode{.input = changed.left, .limit = kEvents});
          }
          return WithInputs(*node, {std::make_shared<LogicalNode>(std::move(changed))});
        }
        auto inputs = InputsOf(*node);
        for (auto& input : inputs) {
          input = self(self, input);
        }
        return WithInputs(*node, std::move(inputs));
      };
      const auto revised = MaterializableSubPlans(
          {.root = change_rollup(change_rollup, optimized.root), .output = optimized.output});
      EXPECT_FALSE(std::ranges::any_of(
          revised, [](const auto& group) { return group.combined_producer != nullptr; }));
    };
    no_sharing_through(/*outer_join=*/true);
    no_sharing_through(/*outer_join=*/false);

    // The rewrite already exists. Change only the scan sizes so we exercise the
    // rollup proof independently of the gate that originally placed its partials.
    const auto huge_events =
        std::make_shared<testing::FakeTable>(events->schema(), std::numeric_limits<int64_t>::max());
    const auto huge_actors =
        std::make_shared<testing::FakeTable>(actors->schema(), std::numeric_limits<int64_t>::max());
    const auto many_events = std::make_shared<testing::FakeTable>(events->schema(), 50'000'000'000);
    const auto unknown_actors =
        std::make_shared<testing::FakeTable>(actors->schema(), std::nullopt);
    for (const auto& [events_stats, actor_stats] :
         {std::pair(huge_events, huge_actors), std::pair(events, unknown_actors),
          std::pair(many_events, huge_actors)}) {
      const auto replace_scans = [&](auto& self, const LogicalNodePtr& node) -> LogicalNodePtr {
        if (const auto* scan = std::get_if<ScanNode>(node.get())) {
          auto revised = *scan;
          if (revised.table == events) {
            revised.table = events_stats;
          } else if (revised.table == actors) {
            revised.table = actor_stats;
          }
          return std::make_shared<LogicalNode>(std::move(revised));
        }
        auto inputs = InputsOf(*node);
        for (auto& input : inputs) {
          input = self(self, input);
        }
        return WithInputs(*node, std::move(inputs));
      };
      const auto revised = MaterializableSubPlans(
          {.root = replace_scans(replace_scans, optimized.root), .output = optimized.output});
      EXPECT_FALSE(std::ranges::any_of(
          revised, [](const auto& group) { return group.combined_producer != nullptr; }));
    }
  }
}

// Each refusal the gate can decide, and what decides it.
TEST(AggregatePlacementTest, TheGateRefusals) {
  struct Case {
    std::string_view sql;
    std::string_view verdict;
    std::string_view why;
  };
  for (const Case& c : {
           // The pre-grouping key is unique in the facts, so grouping by it makes one group a row
           // and the pre-aggregation is pure overhead. This is the shape ADR 0032's survey found
           // in most of the queries that are legal but not worth it.
           Case{.sql = "SELECT twin.dk, SUM(facts.v) FROM facts, twin WHERE facts.many = twin.dk "
                       "GROUP BY twin.dk",
                .verdict = "no reduction",
                .why = "the pre-grouping key is unique"},
           // The same unique key against a dimension holding a tenth of its values: the join keeps
           // ten rows where the pre-aggregation would read a thousand. Two conditions hold at once
           // here, and the order of the checks decides which one is reported.
           Case{.sql = "SELECT wide.dk, SUM(facts.v) FROM facts, wide WHERE facts.many = wide.dk "
                       "GROUP BY wide.dk",
                .verdict = "below a filter",
                .why = "a unique key against a narrow dimension"},
           // The dimension carries two of the facts' ten keys, so the join discards most rows and
           // the aggregate would read far more below it than it reads now.
           Case{.sql = "SELECT narrow.dk, SUM(facts.v) FROM facts, narrow "
                       "WHERE facts.few = narrow.dk GROUP BY narrow.dk",
                .verdict = "below a filter",
                .why = "the join above keeps a fifth of the keys"},
           // No statistics on the pre-grouping column, so nothing estimates the groups. An unknown
           // is a refusal: a *small* group count is what argues for the rewrite, so an unknown one
           // must argue against it.
           Case{.sql = "SELECT wide.dk, SUM(facts.v) FROM facts, wide WHERE facts.plain = wide.dk "
                       "GROUP BY wide.dk",
                .verdict = "unknown",
                .why = "the column declares no distinct count"},
       }) {
    EXPECT_EQ(Verdicts(c.sql), (std::vector<std::string>{std::string(c.verdict)}))
        << c.why << ": " << c.sql;
  }
}

// How many grouped aggregates the optimized plan holds: one where the exchange did not fire, two
// where it did -- the partial on the aggregated side and the original left above the join.
int Aggregates(std::string_view sql) {
  static const Catalog catalog = GateCatalog();
  auto plan = BindSql(sql, catalog);
  EXPECT_TRUE(plan.ok()) << sql << ": " << plan.status().ToString();
  if (!plan.ok()) {
    return -1;
  }
  int count = 0;
  const std::string text = Explain(Optimized(*plan));
  for (std::size_t at = text.find("GroupAggregate"); at != std::string::npos;
       at = text.find("GroupAggregate", at + 1)) {
    ++count;
  }
  return count;
}

// The exchange performed: the admitted placement of the gate's own fixture gains an aggregate.
TEST(AggregatePlacementTest, PerformsThePlacementTheGateAdmits) {
  EXPECT_EQ(Aggregates("SELECT wide.dk, SUM(facts.v) FROM facts, wide WHERE facts.few = wide.dk "
                       "GROUP BY wide.dk"),
            2);
  // And the partial groups the aggregated side by the join key, with the original left above it.
  static const Catalog catalog = GateCatalog();
  auto plan = BindSql(
      "SELECT wide.dk, SUM(facts.v) FROM facts, wide WHERE facts.few = wide.dk "
      "GROUP BY wide.dk",
      catalog);
  ASSERT_TRUE(plan.ok()) << plan.status().ToString();
  const std::string text = Explain(Optimized(*plan));
  EXPECT_NE(text.find("GroupAggregate keys=[facts.few] SUM(facts.v)"), std::string::npos) << text;
  EXPECT_NE(text.find("GroupAggregate keys=[wide.dk] SUM("), std::string::npos) << text;
}

// A search winner can restore the columns the group reads with this projection.
// The early exchange stops at it. Only the delayed pass can cross it.
LogicalPlan ProjectGroupInputs(const LogicalPlan& plan, bool alias) {
  auto output = std::get<ProjectNode>(*plan.root);
  auto group = std::get<GroupAggregateNode>(*output.input);
  const auto& key = group.keys.front();
  const auto& value = group.aggregates.front().arg;
  if (!value.has_value()) {
    ADD_FAILURE() << "expected an aggregate with an input column";
    return plan;
  }
  ProjectNode order{.input = group.input, .columns = {key, *value}, .ids = {key.id, value->id}};
  if (alias) {
    constexpr ColumnId kAlias{999};
    order.ids.front() = kAlias;
    group.keys.front().id = kAlias;
  }
  group.input = std::make_shared<const LogicalNode>(std::move(order));
  output.input = std::make_shared<const LogicalNode>(std::move(group));
  return ResolvePositions(
      {.root = std::make_shared<const LogicalNode>(std::move(output)), .output = plan.output});
}

TEST(AggregatePlacementTest, DeferredPartialChecksTheNormalizedArgumentAndAccumulator) {
  const auto catalog = GateCatalog();
  struct Case {
    std::string_view call;
    bool moves;
  };
  for (const auto& test : {
           // Normalization removes the opposing constants. No range proof is needed for v.
           Case{.call = "MIN(facts.v + 1 + -1)", .moves = true},
           // The same normalization leaves an overflowing constant on every evaluated row.
           Case{.call = "MIN(facts.v + 2147483647 + 1)", .moves = false},
           // The cast is total but the partial can overflow in a group with no match.
           Case{.call = "SUM(CAST(facts.v AS HUGEINT))", .moves = false},
       }) {
    SCOPED_TRACE(test.call);
    const auto plan =
        BindSql(std::format("SELECT wide.dk, {} FROM facts JOIN wide ON facts.few = wide.dk "
                            "GROUP BY wide.dk",
                            test.call),
                catalog);
    ASSERT_TRUE(plan.ok()) << plan.status();
    const auto placements = AggregatePlacements(*plan);
    ASSERT_EQ(placements.size(), 1U);
    ASSERT_EQ(placements.front().verdict, AggregatePlacement::Verdict::kWorth);
    // On the original input a checked call must keep the actual early placement.
    // A total normalized argument can still use delayed placement and its retry.
    JoinSearchDetails trace;
    LogicalPlan retry;
    const auto original = Optimize(*plan,
                                   {.join_order = JoinOrderSearch::kDPhyp,
                                    .memory_limit = 1'000'000,
                                    .join_search_details = &trace},
                                   &retry);
    ASSERT_TRUE(original.ok()) << original.status();
    EXPECT_EQ(trace.direct_reason,
              test.moves ? JoinSearchReason::kNone : JoinSearchReason::kAggregatePlacement);
    EXPECT_EQ(retry.root != nullptr, test.moves);
    if (!test.moves) {
      EXPECT_EQ(Explain(*original), Explain(Optimized(*plan)));
    }

    // Independently check the same three arguments when only the delayed
    // placement can fire. It must still refuse both unsafe partials.
    const auto projected = ProjectGroupInputs(*plan, false);
    const auto result =
        Optimize(projected, {.join_order = JoinOrderSearch::kDPhyp, .join_search_details = &trace});
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(trace.direct_reason, JoinSearchReason::kNone);
    const auto* join = testing::FirstJoin(*result);
    ASSERT_NE(join, nullptr);
    EXPECT_EQ(std::holds_alternative<GroupAggregateNode>(*join->left) ||
                  std::holds_alternative<GroupAggregateNode>(*join->right),
              test.moves)
        << Explain(*result);
    EXPECT_EQ(PositionMismatch(*result), std::nullopt);
    EXPECT_EQ(OutputIds(*result->root), OutputIds(*plan->root));
  }
}

TEST(AggregatePlacementTest, EarlyAndDelayedWideningNeedPhysicalDecimalBounds) {
  for (const int maximum : {0, 9999, 10000}) {
    SCOPED_TRACE(maximum);
    auto catalog = GateCatalog();
    auto table = std::make_shared<testing::FakeTable>(
        arrow::schema(
            {arrow::field("k", arrow::int32()), arrow::field("v", arrow::decimal128(4, 2))}),
        1000);
    table->WithDistinctCount(0, 0, 10);
    if (maximum != 0) {
      table->WithStats(0, 1, {.min = -9999, .max = maximum, .rows = 1000});
    }
    ASSERT_TRUE(catalog.Register("prices", table).ok());
    const auto plan = BindSql(
        "SELECT dk, MIN(CAST(v AS DECIMAL(5,3))) FROM prices "
        "JOIN wide ON k = dk GROUP BY dk",
        catalog);
    ASSERT_TRUE(plan.ok()) << plan.status();
    // The early check shares the statement's physical range, including missing
    // statistics. A new column ID or a second use must not reread the footer.
    RowEstimates estimates;
    const auto reads = table->stats_reads();
    EXPECT_EQ(estimates.Range(table, 1).exact, maximum != 0);
    EXPECT_EQ(NeedsOriginalPlacement(plan->root, estimates), maximum != 9999);
    EXPECT_EQ(table->stats_reads(), reads + 1);
    // This projection only admits delayed placement. Check the same bounds
    // again on the input the argument would actually move to.
    const auto input = ProjectGroupInputs(*plan, false);
    JoinSearchDetails trace;
    const auto result =
        Optimize(input, {.join_order = JoinOrderSearch::kDPhyp, .join_search_details = &trace});
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(trace.direct_reason, JoinSearchReason::kNone);
    const auto* join = testing::FirstJoin(*result);
    ASSERT_NE(join, nullptr);
    EXPECT_EQ(std::holds_alternative<GroupAggregateNode>(*join->left) ||
                  std::holds_alternative<GroupAggregateNode>(*join->right),
              maximum == 9999)
        << Explain(*result);
  }
}

TEST(AggregatePlacementTest, CallsThatCannotMoveDoNotRequireEarlyPlacement) {
  const auto catalog = GateCatalog();
  for (const auto* sql : {
           "SELECT COUNT(*) FROM facts JOIN wide ON facts.few = wide.dk "
           "GROUP BY CAST(facts.v AS SMALLINT)",
           "SELECT wide.dk, MIN(CAST(facts.v AS SMALLINT)), COUNT(DISTINCT facts.v) "
           "FROM facts JOIN wide ON facts.few = wide.dk GROUP BY wide.dk",
           "SELECT wide.dk, AVG(CAST(facts.v AS SMALLINT)) "
           "FROM facts JOIN wide ON facts.few = wide.dk GROUP BY wide.dk",
       }) {
    SCOPED_TRACE(sql);
    const auto plan = BindSql(sql, catalog);
    ASSERT_TRUE(plan.ok()) << plan.status();
    RowEstimates estimates;
    EXPECT_FALSE(NeedsOriginalPlacement(plan->root, estimates));
  }
}

TEST(AggregatePlacementTest, LimitOverBinaryJoinPreservesPlacementAndRetry) {
  const auto catalog = GateCatalog();
  for (const auto* call : {"SUM(facts.v)", "MIN(facts.v + 2147483647 + 1)"}) {
    SCOPED_TRACE(call);
    const auto stmt = sql::Parse(std::format(
        "SELECT wide.dk, {} FROM facts JOIN wide ON facts.few = wide.dk GROUP BY wide.dk "
        "ORDER BY wide.dk LIMIT 1",
        call));
    ASSERT_TRUE(stmt.has_value());
    const BindOptions mode{.join_order = JoinOrderSearch::kDPhyp, .memory_limit = 1'000'000};
    const auto seed = Bind(*stmt, catalog, mode);
    ASSERT_TRUE(seed.ok()) << seed.status();
    ASSERT_FALSE(HasDeferredOrder(seed->root));
    // The safe call keeps its delayed placement and retry. The checked
    // argument keeps the early placement even with an outermost LIMIT.
    LogicalPlan baseline;
    const auto expected = Optimize(*seed, mode, &baseline);
    ASSERT_TRUE(expected.ok()) << expected.status();
    ASSERT_EQ(baseline.root != nullptr, std::string_view{call}.starts_with("SUM"));
    LogicalPlan retry;
    const auto result = BindAndOptimize(*stmt, catalog, mode, &retry);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(Explain(*result), Explain(*expected));
    ASSERT_EQ(retry.root != nullptr, baseline.root != nullptr);
    if (baseline.root) {
      EXPECT_EQ(Explain(retry), Explain(baseline));
    }
  }
}

TEST(AggregatePlacementTest, CheckedPlacementUsesTheFinalOrderBeforeJudgingCost) {
  const auto catalog = GateCatalog();
  for (const bool chain : {false, true}) {
    const auto stmt =
        sql::Parse(chain ? "SELECT top.w1, top.w2, top.w3, mid.g, MIN(CAST(deep.v AS SMALLINT)) "
                           "FROM deep, mid, top WHERE deep.mk = mid.mk AND mid.tk = top.tk "
                           "GROUP BY top.w1, top.w2, top.w3, mid.g"
                         : "SELECT wide.dk, MIN(CAST(facts.v AS SMALLINT)) FROM facts "
                           "JOIN wide ON facts.few = wide.dk GROUP BY wide.dk");
    ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
    const auto control = BindAndOptimize(*stmt, catalog, {.join_order = JoinOrderSearch::kDPccp});
    ASSERT_TRUE(control.ok()) << control.status();
    const auto seed = Bind(*stmt, catalog, {.join_order = JoinOrderSearch::kDPhyp});
    ASSERT_TRUE(seed.ok()) << seed.status();
    ASSERT_EQ(HasDeferredOrder(seed->root), chain);
    if (chain) {
      const auto provisional = Bind(*stmt, catalog);
      ASSERT_TRUE(provisional.ok()) << provisional.status();
      const auto raw = Optimize(*provisional);
      ASSERT_TRUE(raw.status().IsInvalid()) << raw.status();
      EXPECT_TRUE(raw.status().message().contains("aggregate placement"));
      const auto replanned = BindAndOptimize(*stmt, catalog);
      ASSERT_TRUE(replanned.ok()) << replanned.status();
      EXPECT_EQ(Explain(*replanned), Explain(*control));
    }
    for (const bool detailed : {false, true}) {
      SCOPED_TRACE(chain);
      SCOPED_TRACE(detailed);
      JoinSearchStats stats;
      JoinSearchDetails trace;
      LogicalPlan retry;
      const auto plan = BindAndOptimize(*stmt, catalog,
                                        {.join_order = JoinOrderSearch::kDPhyp,
                                         .memory_limit = 1'000'000,
                                         .join_search_stats = &stats,
                                         .join_search_details = detailed ? &trace : nullptr},
                                        &retry);
      ASSERT_TRUE(plan.ok()) << plan.status();
      EXPECT_EQ(Explain(*plan), Explain(*control));
      EXPECT_EQ(PositionMismatch(*plan), std::nullopt);
      EXPECT_EQ(retry.root, nullptr);
      EXPECT_EQ(stats.legacy_fallback, chain);
      EXPECT_EQ(stats.unproved_order, chain);
      EXPECT_EQ(stats.completed, 0U);
      EXPECT_EQ(stats.changed, 0U);
      if (detailed) {
        EXPECT_EQ(trace.direct_reason,
                  chain ? JoinSearchReason::kNone : JoinSearchReason::kAggregatePlacement);
        EXPECT_EQ(trace.fallback_stage, chain ? "placement" : "none");
        EXPECT_EQ(trace.fallback_reason,
                  chain ? JoinSearchReason::kAggregatePlacement : JoinSearchReason::kNone);
        EXPECT_EQ(trace.trials, 0U);
        EXPECT_TRUE(trace.regions.empty());
        EXPECT_TRUE(trace.barriers.empty());
        if (!chain) {
          EXPECT_EQ(trace.provisional_ns, 0);
          EXPECT_EQ(trace.replan_ns, 0);
        }
      }
    }
  }
}

TEST(AggregatePlacementTest, DeferredPartialCrossesOnlyAnIdPreservingProjection) {
  const auto plan = BindSql(
      "SELECT wide.dk, SUM(facts.v) FROM facts JOIN wide "
      "ON facts.few = wide.dk GROUP BY wide.dk",
      GateCatalog());
  ASSERT_TRUE(plan.ok()) << plan.status();
  const auto placements = AggregatePlacements(*plan);
  ASSERT_EQ(placements.size(), 1U);
  ASSERT_EQ(placements.front().verdict, AggregatePlacement::Verdict::kWorth);
  for (const bool alias : {false, true}) {
    SCOPED_TRACE(alias);
    ASSERT_EQ(std::get<ProjectNode>(*plan->root).input, placements.front().aggregate);
    ASSERT_TRUE(std::get<GroupAggregateNode>(*placements.front().aggregate).aggregates.front().arg);
    const auto input = ProjectGroupInputs(*plan, alias);
    testing::TraceRecorder events;
    PlannerTrace trace(events, {.rule = "partial_path"});
    trace.Start();
    auto last = MaxColumnId(*input.root);
    const auto exchanged =
        ExchangeAggregates(input.root, last, {}, ExchangeMode::kAfterSearch, &trace);
    trace.Finish(true);
    EXPECT_EQ(exchanged == input.root, alias);
    const auto* project = events.Find("partial_path", alias ? "projection" : "id_projection");
    ASSERT_NE(project, nullptr);
    EXPECT_EQ(project->outcome, alias ? TraceOutcome::kRejected : TraceOutcome::kApplied);
    EXPECT_EQ(testing::Fact(*project, "after_search"), 1);
    EXPECT_EQ(testing::Fact(*project, "joins_down"), 0);
    const auto* end = events.Find("partial_path", "Scan");
    if (alias) {
      EXPECT_EQ(end, nullptr);
    } else {
      ASSERT_NE(end, nullptr);
      EXPECT_EQ(testing::Fact(*end, "aggregate_id"), testing::Fact(*project, "aggregate_id"));
      EXPECT_EQ(testing::Fact(*end, "joins_down"), 1);
      EXPECT_EQ(end->outcome, TraceOutcome::kSkipped);
    }
    EXPECT_EQ(events.Find("partial_cost"), nullptr);
    const auto result = Optimize(input, {.join_order = JoinOrderSearch::kDPhyp});
    ASSERT_TRUE(result.ok()) << result.status();
    const auto* join = testing::FirstJoin(*result);
    ASSERT_NE(join, nullptr);
    EXPECT_EQ(std::holds_alternative<GroupAggregateNode>(*join->left) ||
                  std::holds_alternative<GroupAggregateNode>(*join->right),
              !alias)
        << Explain(*result);
    EXPECT_EQ(PositionMismatch(*result), std::nullopt);
    EXPECT_EQ(OutputIds(*result->root), OutputIds(*input.root));
  }
}

// A count exchanges through the kind that merges partial counts: COUNT below, SUM_COUNTS above.
// Its result stays BIGINT, which is what the query asked for and what a SUM of integers would not
// have given.
TEST(AggregatePlacementTest, ACountExchangesThroughTheKindThatMergesCounts) {
  static const Catalog catalog = GateCatalog();
  auto plan = BindSql(
      "SELECT wide.dk, COUNT(facts.v) FROM facts, wide WHERE facts.few = wide.dk "
      "GROUP BY wide.dk",
      catalog);
  ASSERT_TRUE(plan.ok()) << plan.status().ToString();
  const std::string text = Explain(Optimized(*plan));
  EXPECT_NE(text.find("GroupAggregate keys=[facts.few] COUNT(facts.v)"), std::string::npos) << text;
  EXPECT_NE(text.find("SUM_COUNTS("), std::string::npos) << text;
  EXPECT_NE(text.find("count(facts.v):BIGINT"), std::string::npos)
      << "the result type is the one the query asked for\n"
      << text;
}

TEST(AggregatePlacementTest, AFilteredLeftJoinBuildCanBePreAggregated) {
  static const Catalog catalog = GateCatalog();
  const auto bound = BindSql(
      "SELECT wide.dk, COUNT(facts.v) FROM wide LEFT JOIN facts "
      "ON wide.dk = facts.few AND facts.v = 42 GROUP BY wide.dk",
      catalog);
  ASSERT_TRUE(bound.ok()) << bound.status();
  const auto placements = AggregatePlacements(*bound);
  ASSERT_EQ(placements.size(), 1U);
  EXPECT_EQ(placements.front().rows_below, 100);
  EXPECT_EQ(placements.front().rows_now, 100);
  EXPECT_EQ(placements.front().verdict, AggregatePlacement::Verdict::kWorth);

  const auto optimized = Optimized(*bound);
  const auto* join = testing::FirstJoin(optimized);
  ASSERT_NE(join, nullptr);
  ASSERT_EQ(join->kind, JoinKind::kLeft);
  const auto* partial = std::get_if<GroupAggregateNode>(join->right.get());
  ASSERT_NE(partial, nullptr) << Explain(optimized);
  EXPECT_TRUE(std::holds_alternative<FilterNode>(*partial->input));
  EXPECT_FALSE(join->right_input_estimate.has_value());

  // Pruning drops unused fields from facts before the deferred pass.
  // Losing its filtered count would make 1,000 rows compete with 100
  // above the join, rejecting the same partial as below a filter.
  const auto deferred = Optimize(*bound, {.join_order = JoinOrderSearch::kDPhyp});
  ASSERT_TRUE(deferred.ok()) << deferred.status();
  EXPECT_EQ(Explain(*deferred), Explain(optimized));
  EXPECT_EQ(PositionMismatch(*deferred), std::nullopt);
}

TEST(AggregatePlacementTest, PlacementNoteUsesTheSelectedPruningPhase) {
  // AVG is costed but not exchanged. The filtered estimate is needed only
  // before the deferred pass. Legacy EXPLAIN keeps its original verdict.
  const auto plan = BindSql(
      "SELECT wide.dk, AVG(facts.v) FROM wide LEFT JOIN facts "
      "ON wide.dk = facts.few AND facts.v = 42 GROUP BY wide.dk",
      GateCatalog());
  ASSERT_TRUE(plan.ok()) << plan.status();
  for (const auto mode : {JoinOrderSearch::kCost, JoinOrderSearch::kDPhyp, JoinOrderSearch::kDPccp,
                          JoinOrderSearch::kGreedy}) {
    const auto optimized = Optimize(*plan, {.join_order = mode});
    ASSERT_TRUE(optimized.ok()) << optimized.status();
    const auto notes = AggregatePlacements(*optimized);
    ASSERT_EQ(notes.size(), 1U);
    const bool deferred = mode == JoinOrderSearch::kCost || mode == JoinOrderSearch::kDPhyp;
    EXPECT_EQ(notes.front().verdict, deferred ? AggregatePlacement::Verdict::kWorth
                                              : AggregatePlacement::Verdict::kBelowAFilter);
  }
}

// Everything the exchange declines to build, each leaving one aggregate where the query wrote one.
TEST(AggregatePlacementTest, DeclinesToBuild) {
  struct Case {
    std::string_view sql;
    std::string_view why;
  };
  for (const Case& c : {
           // COUNT(*) where the grouped side can go missing: a missing partial counted nothing,
           // which is COUNT(col)'s answer and not COUNT(*)'s -- that one counted the padded row.
           Case{.sql = "SELECT wide.dk, SUM(facts.v), COUNT(*) FROM wide LEFT JOIN facts "
                       "ON wide.dk = facts.few GROUP BY wide.dk",
                .why = "COUNT(*) over a side that can be missing"},
           // AVG, whose partial is a (SUM, COUNT) pair and whose final divides.
           Case{.sql = "SELECT wide.dk, AVG(facts.v) FROM facts, wide WHERE facts.few = wide.dk "
                       "GROUP BY wide.dk",
                .why = "AVG changes the node's arity"},
           // A placement the gate refuses is not performed however buildable it is.
           Case{.sql = "SELECT twin.dk, SUM(facts.v) FROM facts, twin WHERE facts.many = twin.dk "
                       "GROUP BY twin.dk",
                .why = "the gate refuses it"},
           // An argument that is not NULL where every column it reads is NULL, over a side that can
           // be missing: above the join the padded row computed 0, below it there is no row.
           Case{.sql = "SELECT wide.dk, SUM(COALESCE(facts.v, 0)) FROM wide LEFT JOIN facts "
                       "ON wide.dk = facts.few GROUP BY wide.dk",
                .why = "COALESCE over a side that can be missing"},
           Case{.sql = "SELECT wide.dk, COUNT(CASE WHEN facts.v IS NULL THEN 1 END) FROM wide "
                       "LEFT JOIN facts ON wide.dk = facts.few GROUP BY wide.dk",
                .why = "CASE over a side that can be missing"},
       }) {
    EXPECT_EQ(Aggregates(c.sql), 1) << c.why << ": " << c.sql;
  }
}

// The chain, which is the query this walk was added for in miniature. The deeper placement is the
// one reported: its pre-grouping is the join key alone, where the nearest one's holds a grouping
// column as well and nothing estimates its groups. The three VARCHARs the query groups by come from
// `top`, which the candidate is not below at all -- so they are simply not pre-grouped by, and the
// answer still holds because the final step groups again.
TEST(AggregatePlacementTest, ReportsTheDeeperPlacementOfAChain) {
  EXPECT_EQ(GatePlacements(kChain), (std::vector<std::string>{"left 1+0 2 down"}));
  EXPECT_EQ(Verdicts(kChain), (std::vector<std::string>{"worth, a narrower pre-grouping"}));
  // The exchange performed: the partial two joins down, and what is LEFT reported above it -- the
  // nearest placement, whose group count is unknown because `mid.g` declares no distinct count.
  const std::string text = GatePlan(kChain);
  EXPECT_NE(text.find("GroupAggregate keys=[deep.mk] SUM(deep.v)"), std::string::npos) << text;
  EXPECT_NE(text.find("1 from the grouping set, unknown"), std::string::npos) << text;
}

TEST(AggregatePlacementTest, SearchesTheChainBeforePlacingThePartialAndKeepsTheOriginalRetry) {
  const auto stmt = sql::Parse(kChain);
  ASSERT_TRUE(stmt.has_value()) << stmt.error().message;
  JoinSearchStats stats;
  LogicalPlan retry;
  const auto result = BindAndOptimize(*stmt, GateCatalog(),
                                      {.join_order = JoinOrderSearch::kDPhyp,
                                       .memory_limit = 1'000'000,
                                       .join_search_stats = &stats},
                                      &retry);
  ASSERT_TRUE(result.ok()) << result.status();
  ASSERT_FALSE(stats.legacy_fallback);
  ASSERT_EQ(stats.completed, 1U);
  ASSERT_EQ(stats.changed, 1U);
  ASSERT_NE(retry.root, nullptr);

  // Greedy starts with top and mid. Search joins deep with mid first,
  // then the partial groups deep by its join key below both joins.
  const auto groups = [](const auto& self, const LogicalNodePtr& node) -> int {
    int count = std::holds_alternative<GroupAggregateNode>(*node) ? 1 : 0;
    for (const auto& input : InputsOf(*node)) {
      count += self(self, input);
    }
    return count;
  };
  EXPECT_EQ(groups(groups, result->root), 2) << Explain(*result);
  EXPECT_NE(Explain(*result).find("GroupAggregate keys=[deep.mk] SUM(deep.v)"), std::string::npos);
  EXPECT_EQ(groups(groups, retry.root), 1) << Explain(retry);
  EXPECT_EQ(PositionMismatch(*result), std::nullopt);
  EXPECT_EQ(PositionMismatch(retry), std::nullopt);
  EXPECT_EQ(OutputIds(*result->root), OutputIds(*retry.root));
  EXPECT_EQ(ExplainOutput(*result), ExplainOutput(retry));
  EXPECT_GT(MaxColumnId(*result->root), MaxColumnId(*retry.root));
}

// The narrowing is what carries that placement, and it is the one condition of the gate not founded
// on an estimate -- so the same chain with a *wide* pre-grouping, at the same reduction, is
// refused. Grouping by `deep.dw` as well puts a VARCHAR in the pre-grouping, and the ratio falls
// from 32 to a little over 4 while the reduction stays under the bar. The two cases bracket
// kLeastNarrowing, so moving it outside [5, 32] fails one of them.
TEST(AggregatePlacementTest, AWidePreGroupingDoesNotEarnTheSamePlacement) {
  static constexpr std::string_view kWide =
      "SELECT top.w1, top.w2, top.w3, mid.g, deep.dw, SUM(deep.v) FROM deep, mid, top "
      "WHERE deep.mk = mid.mk AND mid.tk = top.tk GROUP BY top.w1, top.w2, top.w3, mid.g, deep.dw";
  // Nothing is reported two joins down, and nothing is built there: the only placement left is the
  // nearest, whose groups are unknown for the reason the chain case gives.
  EXPECT_EQ(GatePlacements(kWide), (std::vector<std::string>{"left 3+2"}));
  EXPECT_EQ(Aggregates(kWide), 1);
}

// An outer join between the aggregate and a deeper candidate stops the walk: it pads rows no
// partial below it ever saw, which `needs_identity` does not describe. The nearest placement is
// still reported, so what this pins is that the walk does not travel THROUGH the outer join.
TEST(AggregatePlacementTest, AnOuterJoinOnThePathStopsTheWalk) {
  // The full vector, not a scan of it: a scan holds under any mutation that reports nothing at all.
  EXPECT_EQ(GatePlacements("SELECT top.w1, top.w2, top.w3, SUM(deep.v) FROM deep JOIN mid "
                           "ON deep.mk = mid.mk LEFT JOIN top ON mid.tk = top.tk "
                           "GROUP BY top.w1, top.w2, top.w3"),
            (std::vector<std::string>{"left 1+0"}));
}

// Where the deepest admitted placement declines to build, a nearer admitted one is still performed.
// Reporting one placement per aggregate is an EXPLAIN constraint, not a licence to lose a rewrite:
// before the fallback, the deepest candidate's refusal left the plan untouched.
TEST(AggregatePlacementTest, ANearerPlacementIsBuiltWhenTheDeepestDeclines) {
  // `top.tk = deep.ak` reads a column of the aggregated side the pre-grouping cannot hold, so the
  // two-joins-down candidate is admitted and then declined by the rebuild.
  static constexpr std::string_view kDeclines =
      "SELECT top.w1, top.w2, top.w3, mid.g, SUM(deep.v) FROM deep, mid, top "
      "WHERE deep.mk = mid.mk AND top.tk = deep.ak GROUP BY top.w1, top.w2, top.w3, mid.g";
  EXPECT_EQ(GatePlacements(kDeclines), (std::vector<std::string>{"left 1+0 2 down"}));
  EXPECT_EQ(Aggregates(kDeclines), 1);  // the nearest is not admitted here, so nothing is built
}

TEST(AggregatePlacementTest, TraceLinksDeepestFirstCandidatesToTheFallbackThatBuilds) {
  // Grouping by few reduces the row count but drops many, which the join with top needs.
  // Grouping by many after the first join still pays because both final keys are wide.
  const auto plan = BindSql(
      "SELECT top.w1, top.w2, SUM(facts.v) FROM facts, wide, top "
      "WHERE facts.few = wide.dk AND facts.many = top.tk GROUP BY top.w1, top.w2",
      GateCatalog(), {.join_order = JoinOrderSearch::kDPccp});
  ASSERT_TRUE(plan.ok()) << plan.status();
  auto last = MaxColumnId(*plan->root);
  auto traced_last = last;
  const auto plain = ExchangeAggregates(plan->root, last);
  testing::TraceRecorder sink;
  PlannerTrace trace(sink);
  trace.Start();
  const auto result =
      ExchangeAggregates(plan->root, traced_last, {}, ExchangeMode::kOriginal, &trace);
  trace.Finish(true);
  ASSERT_NE(result, plan->root);
  EXPECT_EQ(traced_last, last);
  EXPECT_EQ(OutputIds(*result), OutputIds(*plain));
  EXPECT_EQ(Explain(ResolvePositions({.root = result, .output = plan->output})),
            Explain(ResolvePositions({.root = plain, .output = plan->output})));

  std::vector<const TraceEvent*> order;
  for (const auto& event : sink.events) {
    if (event.rule == "partial_candidate") {
      EXPECT_EQ(event.reason, "deepest_first");
      EXPECT_EQ(testing::Fact(event, "candidates"), 2);
      EXPECT_GT(testing::Fact(event, "join_id").value_or(0), 0);
      order.push_back(&event);
    }
  }
  ASSERT_EQ(order.size(), 2U);
  EXPECT_EQ(testing::Fact(*order[0], "rank"), 0);
  EXPECT_EQ(testing::Fact(*order[0], "joins_down"), 2);
  EXPECT_EQ(testing::Fact(*order[1], "rank"), 1);
  EXPECT_EQ(testing::Fact(*order[1], "joins_down"), 1);
  const auto* refused = sink.Find("exchange_aggregates", "column_needed_above");
  const auto* built = sink.Find("exchange_aggregates", "narrower_grouping");
  ASSERT_NE(refused, nullptr);
  ASSERT_NE(built, nullptr);
  EXPECT_LT(order[1]->event_id, refused->event_id);
  EXPECT_LT(refused->event_id, built->event_id);
  EXPECT_EQ(refused->outcome, TraceOutcome::kRejected);
  EXPECT_EQ(built->outcome, TraceOutcome::kApplied);
  EXPECT_EQ(refused->node_id, order[0]->node_id);
  EXPECT_EQ(built->node_id, order[1]->node_id);
  EXPECT_EQ(testing::Fact(*refused, "join_id"), testing::Fact(*order[0], "join_id"));
  EXPECT_EQ(testing::Fact(*built, "join_id"), testing::Fact(*order[1], "join_id"));
  EXPECT_EQ(testing::Fact(*refused, "path_node"), testing::Fact(*built, "join_id"));
  EXPECT_GT(testing::Fact(*refused, "column").value_or(0), 0);

  // Start and the two candidates fit exactly. Filtered-out results must not consume node IDs.
  testing::TraceRecorder filtered;
  PlannerTrace capped(filtered, {.max_events = 3, .rule = "partial_candidate"});
  capped.Start();
  auto capped_last = MaxColumnId(*plan->root);
  const auto capped_result =
      ExchangeAggregates(plan->root, capped_last, {}, ExchangeMode::kOriginal, &capped);
  EXPECT_EQ(EstimateRows(*capped_result, &capped), EstimateRows(*plain));
  capped.Finish(true);
  EXPECT_EQ(capped_last, last);
  EXPECT_EQ(OutputIds(*capped_result), OutputIds(*plain));
  ASSERT_EQ(filtered.events.size(), 4U);
  for (std::size_t i = 1; i <= 2; ++i) {
    EXPECT_EQ(filtered.events[i].rule, "partial_candidate");
    EXPECT_EQ(filtered.events[i].node_id, filtered.events[1].node_id);
    EXPECT_GT(testing::Fact(filtered.events[i], "join_id").value_or(0), 0);
  }
  EXPECT_NE(testing::Fact(filtered.events[1], "join_id"),
            testing::Fact(filtered.events[2], "join_id"));
  EXPECT_EQ(filtered.events.back().reason, "completed");
  EXPECT_EQ(testing::Fact(filtered.events.back(), "dropped"), 0);
}

// The aggregate's argument is computed above both joins, so the Compute that defines it has to
// travel down with the partial -- a partial cannot aggregate a column that does not exist below it.
// The Compute lands on the aggregated side, under the partial, and nothing above reads its output
// any more because the final call reads the partial's.
TEST(AggregatePlacementTest, AComputedArgumentTravelsDownWithThePartial) {
  const std::string text = GatePlan(
      "SELECT top.w1, top.w2, top.w3, mid.g, SUM(deep.v * 2) FROM deep, mid, top "
      "WHERE deep.mk = mid.mk AND mid.tk = top.tk GROUP BY top.w1, top.w2, top.w3, mid.g");
  EXPECT_NE(text.find("GroupAggregate keys=[deep.mk] SUM("), std::string::npos) << text;
  // The Compute below the partial, over the scan, and not above the join it came from.
  const std::size_t partial = text.find("GroupAggregate keys=[deep.mk]");
  const std::size_t compute = text.find("Compute");
  ASSERT_NE(partial, std::string::npos) << text;
  ASSERT_NE(compute, std::string::npos) << text;
  EXPECT_GT(compute, partial) << text;
}

// Over a side that can be missing, an argument still travels down where it is NULL on a padded row
// as the column it reads is: a strict expression over that side. Only one that turns a NULL into a
// value stays above (DeclinesToBuild).
TEST(AggregatePlacementTest, AStrictArgumentTravelsDownOverAPaddedSide) {
  EXPECT_EQ(Aggregates("SELECT wide.dk, SUM(facts.v * 2) FROM wide LEFT JOIN facts "
                       "ON wide.dk = facts.few GROUP BY wide.dk"),
            2);
  EXPECT_EQ(Aggregates("SELECT wide.dk, SUM(CAST(-facts.v AS BIGINT)) FROM wide LEFT JOIN facts "
                       "ON wide.dk = facts.few GROUP BY wide.dk"),
            2);
  // A function is NULL for a NULL argument too.
  EXPECT_EQ(Aggregates("SELECT wide.dk, SUM(abs(facts.v)) FROM wide LEFT JOIN facts "
                       "ON wide.dk = facts.few GROUP BY wide.dk"),
            2);
}

// A join ABOVE the candidate whose key reads the pre-grouping column. The partial defines a fresh
// id for each key it groups by, so every node on the path that read the old one has to be pointed
// at the new -- not only the candidate's own keys, which is all the single-join exchange had to do.
TEST(AggregatePlacementTest, AnInterveningJoinKeyIsRenamed) {
  static constexpr std::string_view kShared =
      "SELECT top.w1, top.w2, top.w3, mid.g, SUM(deep.v) FROM deep, mid, top "
      "WHERE deep.mk = mid.mk AND top.tk = deep.mk GROUP BY top.w1, top.w2, top.w3, mid.g";
  // The premise first -- a placement two joins down, actually built -- because without it this case
  // would pass while exercising none of the rebuild's renaming.
  EXPECT_EQ(GatePlacements(kShared), (std::vector<std::string>{"left 1+0 2 down"}));
  EXPECT_EQ(Aggregates(kShared), 2);
  // And then: ResolvePositions rejects a plan whose node reads an id its input does not carry, so a
  // missed rename aborts here rather than answering wrongly.
  EXPECT_FALSE(GatePlan(kShared).empty());
}

// A join above the candidate keying on a column of the aggregated side that the pre-grouping does
// NOT hold. The partial outputs its keys and its calls and nothing else, so that column is gone
// above it -- and condition 3 does not put it in the pre-grouping, since it is neither a key of the
// candidate nor a grouping column. Refused, because the alternative is a plan whose join reads an
// id its input does not carry: ResolvePositions aborts on that, so without this the shape is a
// crash rather than a wrong answer.
TEST(AggregatePlacementTest, AJoinAboveReadingADroppedColumnIsRefused) {
  static constexpr std::string_view kDropped =
      "SELECT top.w1, top.w2, top.w3, mid.g, SUM(deep.v) FROM deep, mid, top "
      "WHERE deep.mk = mid.mk AND top.tk = deep.ak GROUP BY top.w1, top.w2, top.w3, mid.g";
  EXPECT_FALSE(GatePlan(kDropped).empty());
  EXPECT_EQ(Aggregates(kDropped), 1);
}

// A placement the rewrite declines mints no column id. It matters because the caller falls back to
// a nearer placement when the deepest declines: ids burned on the way are gaps in a counter every
// later pass keeps extending, and the only way to keep that honest is to put every refusal before
// the first `Mint`.
TEST(AggregatePlacementTest, ADeclinedPlacementMintsNoId) {
  static const Catalog catalog = GateCatalog();
  struct Case {
    std::string_view sql;
    bool builds;
    std::string_view why;
  };
  for (const Case& c : {
           // Admitted two joins down, then declined by the rebuild: the join above reads a column
           // of the aggregated side the pre-grouping cannot hold.
           Case{.sql = "SELECT top.w1, top.w2, top.w3, mid.g, SUM(deep.v) FROM deep, mid, top "
                       "WHERE deep.mk = mid.mk AND top.tk = deep.ak "
                       "GROUP BY top.w1, top.w2, top.w3, mid.g",
                .builds = false,
                .why = "the rebuild declines it"},
           // The control: the same chain without that join, which IS built, so the case above is
           // not passing merely because nothing was ever admitted.
           Case{.sql = kChain, .builds = true, .why = "the chain is built"},
       }) {
    auto plan = BindSql(c.sql, catalog);
    ASSERT_TRUE(plan.ok()) << c.sql << ": " << plan.status().ToString();
    ColumnId last_id = MaxColumnId(*plan->root);
    const ColumnId before = last_id;
    const LogicalNodePtr out = ExchangeAggregates(plan->root, last_id);
    EXPECT_EQ(out != plan->root, c.builds) << c.why << ": " << c.sql;
    if (c.builds) {
      EXPECT_NE(last_id, before) << c.why;
    } else {
      EXPECT_EQ(last_id, before) << c.why;
    }
  }
}

// What the cost model actually claims, pinned on the only thing it can be pinned on: that a VARCHAR
// grouping column costs much more than a fixed-width one. Two VARCHARs are enough to make a
// one-INTEGER pre-grouping worth taking at a reduction the row test refuses; two INTEGERs are not.
// Without this pair the VARCHAR weight is free to fall to a BIGINT's and every other case still
// passes -- the threshold is bracketed by the two cases above, but the weights were not. It pins
// the weight STRICTLY ABOVE a fixed-width type's rather than at its exact value, which is the claim
// the model makes and all it should be held to.
TEST(AggregatePlacementTest, AVarcharGroupingColumnCostsMoreThanAFixedWidthOne) {
  EXPECT_EQ(GatePlacements("SELECT top.w1, mid.g, SUM(deep.v) FROM deep, mid, top "
                           "WHERE deep.mk = mid.mk AND mid.tk = top.tk GROUP BY top.w1, mid.g"),
            (std::vector<std::string>{"left 1+0 2 down"}));
  EXPECT_EQ(Verdicts("SELECT top.w1, mid.g, SUM(deep.v) FROM deep, mid, top "
                     "WHERE deep.mk = mid.mk AND mid.tk = top.tk GROUP BY top.w1, mid.g"),
            (std::vector<std::string>{"worth, a narrower pre-grouping"}));
  // The same chain and the same reduction, grouped by two fixed-width columns instead: nothing is
  // narrow enough to carry it, and nothing is built.
  static constexpr std::string_view kFixed =
      "SELECT top.tk, mid.tk, SUM(deep.v) FROM deep, mid, top "
      "WHERE deep.mk = mid.mk AND mid.tk = top.tk GROUP BY top.tk, mid.tk";
  EXPECT_EQ(Aggregates(kFixed), 1);
}

// Every refusal. Each reports nothing, and reporting nothing is always safe -- but
// each is here because it is a shape that would otherwise look legal.
TEST(AggregatePlacementTest, Refusals) {
  struct Case {
    std::string_view sql;
    std::string_view why;
  };
  for (const Case& c : {
           // An aggregate reading both inputs cannot be computed on either alone (condition 1).
           Case{.sql = "SELECT t.i16, SUM(t.i32 + ok.i16) FROM t, ok WHERE t.i32 = ok.i16 "
                       "GROUP BY t.i16",
                .why = "the aggregate's expression mixes the two inputs"},
           // Two aggregates, one per input: no single side carries both (condition 1).
           Case{.sql = "SELECT t.i16, SUM(t.i32), SUM(ok.i16) FROM t, ok WHERE t.i32 = ok.i16 "
                       "GROUP BY t.i16",
                .why = "the calls read different inputs"},
           // COUNT(DISTINCT) does not decompose unless the distinct column enters the
           // pre-grouping, which would make the pre-grouping a key of its side (condition 2).
           Case{.sql = "SELECT t.i16, COUNT(DISTINCT ok.i16) FROM t, ok WHERE t.i32 = ok.i16 "
                       "GROUP BY t.i16",
                .why = "COUNT(DISTINCT) is not decomposable"},
           // Nothing names a side: both inputs would be legal and this pass does not choose.
           Case{.sql = "SELECT t.i16, COUNT(*) FROM t, ok WHERE t.i32 = ok.i16 GROUP BY t.i16",
                .why = "every call is COUNT(*)"},
           // A global aggregate: a bound one is an AggregateNode and not a grouping at all, so
           // this reaches nothing -- kept because it is the shape a reader will ask about.
           Case{.sql = "SELECT SUM(ok.i16) FROM t, ok WHERE t.i32 = ok.i16", .why = "no GROUP BY"},
           // A semi join, whose left side a placement WOULD be legal on: refused for now, and the
           // refusal is pinned so that admitting it is a visible change rather than a silent one.
           Case{.sql = "SELECT t.i16, SUM(t.i32) FROM t WHERE t.i32 IN (SELECT i16 FROM ok) "
                       "GROUP BY t.i16",
                .why = "a semi join is refused conservatively"},
           // A residual decides which pairs match on something other than the keys, and the
           // pre-grouping destroys the per-row values it reads (condition 4).
           Case{.sql =
                    "SELECT t.i16, SUM(ok.i16) FROM t, ok WHERE t.i32 = ok.i16 AND t.i64 > ok.i16 "
                    "GROUP BY t.i16",
                .why = "the join carries a residual"},
           // A grouping column reading both inputs separates rows no pre-grouping of one input can.
           Case{.sql = "SELECT t.i32 + ok.i16, SUM(ok.i16) FROM t, ok WHERE t.i32 = ok.i16 "
                       "GROUP BY t.i32 + ok.i16",
                .why = "the grouping column reads both inputs"},
           // A Filter and a Project between the aggregate and the join. Both are refused, and the
           // pair is what a bound plan produces: a conjunct over one relation is pushed BELOW the
           // join, so a Filter reaches this position only above a derived table's Project. That is
           // why no case here isolates the Filter -- nothing produces one on its own.
           Case{.sql = "SELECT d.a, SUM(d.b) FROM (SELECT t.i16 AS a, ok.i16 AS b FROM t, ok "
                       "WHERE t.i32 = ok.i16) AS d WHERE d.b > 2 GROUP BY d.a",
                .why = "a Filter and a Project sit between the aggregate and the join"},
           // One input, so there is no join to exchange across.
           Case{.sql = "SELECT i16, SUM(i32) FROM t GROUP BY i16", .why = "no join"},
       }) {
    EXPECT_EQ(Placements(c.sql), (std::vector<std::string>{})) << c.why << ": " << c.sql;
  }
}

// ADR 0041's SQ5b: an aggregation over a correlated value's LEFT join back. An aggregate whose
// argument reads the value reads both sides of the join, so nothing groups below it; a COUNT(*)
// alone has nothing to group below either. A key that is the value is a column of the join's right
// side: a COUNT-valued one is never grouped below the left (its padded rows are 0, which no key of
// the left gives); a SUM-valued one, NULL where the join pads, is, by the join key the value is a
// function of.
TEST(AggregatePlacementTest, ValuesOverAJoinBack) {
  const std::string argument =
      GatePlan("SELECT SUM(f.v * (SELECT COUNT(*) FROM wide w WHERE w.dk = f.few)) FROM facts f");
  EXPECT_EQ(argument.find("GroupAggregate keys=[\"f.few\"]"), std::string::npos) << argument;
  EXPECT_EQ(argument.find("groupable"), std::string::npos) << argument;
  const std::string count_star = GatePlan(
      "SELECT (SELECT COUNT(*) FROM wide w WHERE w.dk = f.few) AS k, COUNT(*) FROM facts f GROUP "
      "BY 1");
  EXPECT_EQ(count_star.find("groupable"), std::string::npos) << count_star;
  const std::string count_key = GatePlan(
      "SELECT (SELECT COUNT(*) FROM wide w WHERE w.dk = f.few) AS k, SUM(f.v) FROM facts f GROUP "
      "BY 1");
  EXPECT_EQ(count_key.find("GroupAggregate keys=[\"f.few\"]"), std::string::npos) << count_key;
  const std::string sum_key = GatePlan(
      "SELECT (SELECT SUM(w.dk) FROM wide w WHERE w.dk = f.few) AS k, SUM(f.v) FROM facts f GROUP "
      "BY 1");
  EXPECT_NE(sum_key.find("  └─Join LEFT build=right keys=[\"f.few\" = \"w.dk\"] carries 2 of 4 "
                         "unread above\n"
                         "    ├─GroupAggregate keys=[\"f.few\"] SUM(v)\n"),
            std::string::npos)
      << sum_key;
  // Next to a key computed over the left side, the exchange declines: that key's Compute is read
  // above the partial too, which a partial below it would not carry (the read-above refusal).
  const std::string computed_key = GatePlan(
      "SELECT (SELECT SUM(w.dk) FROM wide w WHERE w.dk = f.few) AS k, f.few % 2 AS p, SUM(f.v) "
      "FROM facts f GROUP BY 1, 2");
  EXPECT_EQ(computed_key.find("GroupAggregate keys=[\"f.few\"]"), std::string::npos)
      << computed_key;
  EXPECT_NE(computed_key.find("Compute (f.few % 2)"), std::string::npos) << computed_key;
}

TEST(AggregatePlacementTest, UnionCostRejectsSinglePartSkewAndHighCardinality) {
  const auto planned = [](std::vector<int64_t> parts, int64_t groups, int64_t build_rows,
                          testing::TraceRecorder* sink = nullptr) {
    Catalog catalog;
    const int64_t total = std::accumulate(parts.begin(), parts.end(), int64_t{0});
    const auto schema =
        arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
    auto fact = std::make_shared<testing::FakeTable>(schema, total);
    fact->WithParts(std::move(parts));
    auto dimension = std::make_shared<testing::FakeTable>(schema, build_rows);
    dimension->WithStats(0, 1, {.min = 0, .max = groups - 1, .null_count = 0, .rows = build_rows});
    EXPECT_TRUE(catalog.Register("sales", fact).ok());
    EXPECT_TRUE(catalog.Register("labels", dimension).ok());
    auto bound = BindSql(
        "SELECT labels.v,COUNT(*) FROM (SELECT k FROM sales UNION ALL SELECT k "
        "FROM sales) f JOIN labels ON f.k=labels.k GROUP BY labels.v",
        catalog);
    EXPECT_TRUE(bound.ok()) << bound.status();
    if (!bound.ok()) {
      return false;
    }
    LogicalPlan fallback;
    const auto result = Optimize(
        *bound, {.threads = 14, .memory_limit = int64_t{32} * 1024 * 1024 * 1024}, &fallback);
    EXPECT_TRUE(result.ok()) << result.status();
    if (sink != nullptr && result.ok()) {
      PlannerTrace trace(*sink);
      LogicalPlan traced_fallback;
      trace.Start();
      const auto traced = Optimize(
          *bound,
          {.threads = 14, .memory_limit = int64_t{32} * 1024 * 1024 * 1024, .trace = &trace},
          &traced_fallback);
      trace.Finish(traced.ok());
      EXPECT_TRUE(traced.ok()) << traced.status();
      if (traced.ok()) {
        EXPECT_EQ(Explain(*traced), Explain(*result));
        EXPECT_EQ(traced_fallback.root != nullptr, fallback.root != nullptr);
      }
    }
    return fallback.root != nullptr;
  };
  EXPECT_FALSE(planned({1000000}, 7, 300000));  // Rebuilding the dimension gains no parallelism.
  testing::TraceRecorder skew;
  EXPECT_FALSE(planned({999997, 1, 1, 1}, 7, 32, &skew));  // One part limits the parallel work.
  const auto* arm = skew.Find("union_arm_cost", "largest_part");
  ASSERT_NE(arm, nullptr);
  EXPECT_EQ(testing::Fact(*arm, "lanes"), 4);
  EXPECT_EQ(testing::Fact(*arm, "balanced_rows"), 250000);
  EXPECT_EQ(testing::Fact(*arm, "probe_cost"), 999997);
  EXPECT_EQ(testing::Fact(*arm, "build_cost"), 4 * 32);
  EXPECT_EQ(testing::Fact(*arm, "merge_cost"), 4 * 5 * 7);
  EXPECT_EQ(testing::Fact(*arm, "task_cost"), 1024 * 4);

  testing::TraceRecorder groups;
  EXPECT_FALSE(planned({250000, 250000, 250000, 250000}, 512000, 512000, &groups));
  EXPECT_NE(groups.Find("union_split", "too_many_groups"), nullptr);
  testing::TraceRecorder balanced;
  EXPECT_TRUE(planned({250000, 250000, 250000, 250000}, 7, 32, &balanced));
  const auto* eligible = balanced.Find("union_eligibility", "mergeable");
  ASSERT_NE(eligible, nullptr);
  EXPECT_EQ(testing::Fact(*eligible, "groups"), 7);
  EXPECT_EQ(testing::Fact(*eligible, "rows"), 2000000);
  EXPECT_EQ(testing::Fact(*eligible, "build_rows"), 32);
  const auto* direct = balanced.Find("union_pre_sum", "no_compute");
  ASSERT_NE(direct, nullptr);
  const auto* cost = balanced.Find("union_arm_cost", "balanced");
  ASSERT_NE(cost, nullptr);
  const auto* split = balanced.Find("union_split", "lower_cost");
  ASSERT_NE(split, nullptr);
  const auto* summary = balanced.Find("union_candidate", "eligible");
  ASSERT_NE(summary, nullptr);
  const auto aggregate = testing::Fact(*summary, "node_id");
  ASSERT_GT(aggregate.value_or(0), 0);
  for (const auto* event : {eligible, direct, cost, split}) {
    EXPECT_EQ(testing::Fact(*event, "node_id"), aggregate);
  }
  EXPECT_EQ(testing::Fact(*split, "priced_arms"), 2);
  EXPECT_EQ(testing::Fact(*split, "stopped_early"), 0);
  EXPECT_EQ(testing::Fact(*split, "split_cost"), 2 * (128 + 250000 + 140 + 4096));
  EXPECT_EQ(testing::Fact(*split, "max_split_cost"), 4 * (2000000 + 128) / 5);

  testing::TraceRecorder small;
  EXPECT_FALSE(planned({1000}, 7, 32, &small));
  const auto* stopped = small.Find("union_split", "cost_exceeded");
  ASSERT_NE(stopped, nullptr);
  EXPECT_EQ(testing::Fact(*stopped, "priced_arms"), 1);
  EXPECT_EQ(testing::Fact(*stopped, "stopped_early"), 1);
  testing::TraceRecorder margin;
  EXPECT_FALSE(planned({850000, 50000, 50000, 50000}, 7, 32, &margin));
  EXPECT_NE(margin.Find("union_split", "insufficient_margin"), nullptr);
}

TEST(AggregatePlacementTest, ConditionalPreSumNeedsAnEightfoldReductionAcrossTheArms) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  for (const int64_t domain : {100, 101, 800}) {
    Catalog catalog;
    auto fact = std::make_shared<testing::FakeTable>(schema, 800);
    fact->WithStats(0, 0, {.min = 0, .max = domain - 1, .null_count = 0, .rows = 800});
    ASSERT_TRUE(catalog.Register("items", fact).ok());
    ASSERT_TRUE(catalog.Register("labels", std::make_shared<testing::FakeTable>(schema, 4)).ok());
    const auto bound = BindSql(
        "SELECT d.v,SUM(CASE WHEN d.v=1 THEN f.v END) FROM "
        "(SELECT k,v FROM items UNION ALL SELECT k,v FROM items) f "
        "JOIN labels d ON d.k=f.k GROUP BY d.v",
        catalog);
    ASSERT_TRUE(bound.ok()) << bound.status();
    LogicalPlan fallback;
    const auto result = Optimize(*bound, {.memory_limit = 1024 * 1024}, &fallback);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(fallback.root != nullptr, domain == 100);

    testing::TraceRecorder sink;
    PlannerTrace trace(sink);
    trace.Start();
    const auto traced = Optimize(*bound, {.memory_limit = 1024 * 1024, .trace = &trace}, &fallback);
    trace.Finish(traced.ok());
    ASSERT_TRUE(traced.ok()) << traced.status();
    EXPECT_EQ(Explain(*traced), Explain(*result));
    // With one worker and one measure the state budget covers 192 * groups * 6
    // bytes per arm. At 800 groups the half-MiB limit binds before the cost test.
    const std::string_view decline = domain == 800 ? "state_budget" : "no_reduction";
    const auto* pre_sum = sink.Find("union_pre_sum", domain == 100 ? "reduction" : decline);
    ASSERT_NE(pre_sum, nullptr);
    EXPECT_EQ(sink.Find("union_split", "single_thread") != nullptr, domain != 100);
    const auto* states = sink.Find("union_states", domain == 800 ? "over_budget" : "within_budget");
    ASSERT_NE(states, nullptr);
    EXPECT_EQ(testing::Fact(*states, "node_id"), testing::Fact(*pre_sum, "node_id"));
    if (domain == 800) {
      EXPECT_EQ(testing::Fact(*pre_sum, "arm"), 0);
      EXPECT_EQ(testing::Fact(*pre_sum, "domain"), domain);
      EXPECT_EQ(testing::Fact(*pre_sum, "from_scan"), 1);
    }
    EXPECT_EQ(testing::Fact(*states, "arm"), 0);
    EXPECT_EQ(testing::Fact(*states, "tables"), 6);
    EXPECT_EQ(testing::Fact(*states, "required_bytes"), 192 * domain * 6);
    EXPECT_EQ(testing::Fact(*states, "budget"), 512 * 1024);
  }
}

TEST(AggregatePlacementTest, ConditionalSumsCanProposeTheSameMeasureBeforeTheCostGate) {
  const auto plan = BindSql(
      "SELECT d.i32, SUM(CASE WHEN d.i16=1 THEN f.i32 END), "
      "SUM(CASE WHEN d.i16=2 THEN f.i32 END) FROM "
      "(SELECT i16,i32 FROM t UNION ALL SELECT i16,i32 FROM t) f "
      "JOIN t d ON f.i16=d.i16 GROUP BY d.i32",
      MakeCatalog());
  ASSERT_TRUE(plan.ok()) << plan.status();
  testing::TraceRecorder events;
  PlannerTrace trace(events);
  trace.Start();
  const auto traced = Optimize(*plan, {.trace = &trace});
  trace.Finish(traced.ok());
  ASSERT_TRUE(traced.ok()) << traced.status();
  const auto* first = events.Find("union_measure", "new_measure");
  const auto* second = events.Find("union_measure", "reuse_measure");
  const auto* cost = events.Find("union_pre_sum", "no_reduction");
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  ASSERT_NE(cost, nullptr);
  EXPECT_EQ(first->node_id, second->node_id);
  EXPECT_EQ(second->node_id, cost->node_id);
  EXPECT_EQ(testing::Fact(*first, "call"), 0);
  EXPECT_EQ(testing::Fact(*second, "call"), 1);
  EXPECT_EQ(testing::Fact(*first, "slot"), 1);
  EXPECT_EQ(testing::Fact(*second, "slot"), 1);
  EXPECT_EQ(testing::Fact(*first, "measure"), 0);
  EXPECT_EQ(testing::Fact(*second, "measure"), 0);
  EXPECT_EQ(testing::Fact(*cost, "measures"), 1);
}

TEST(AggregatePlacementTest, TraceIdentifiesTheFirstCallThatCannotUseAConditionalPreSum) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  Catalog catalog;
  ASSERT_TRUE(catalog.Register("items", std::make_shared<testing::FakeTable>(schema, 800)).ok());
  ASSERT_TRUE(catalog.Register("labels", std::make_shared<testing::FakeTable>(schema, 4)).ok());
  struct Case {
    std::string_view call;
    std::string_view reason;
  };
  // The first SUM has already tentatively minted a partial when the second call fails.
  for (const auto& test : {
           Case{.call = "COUNT(*)", .reason = "not_sum"},
           Case{.call = "SUM(f.v)", .reason = "argument_not_computed"},
           Case{.call = "SUM(f.v + 1)", .reason = "not_case"},
           Case{.call = "SUM(CASE WHEN d.v=1 THEN f.v WHEN d.v=2 THEN f.k END)",
                .reason = "case_arity"},
           Case{.call = "SUM(CASE WHEN d.v=1 THEN f.v ELSE 0 END)", .reason = "explicit_else"},
           Case{.call = "SUM(CASE WHEN d.v=1 THEN f.v + 1 END)", .reason = "then_not_column"},
           Case{.call = "SUM(CASE WHEN f.v=1 THEN f.v END)", .reason = "when_not_build"},
           Case{.call = "SUM(CASE WHEN d.v=1 THEN d.v END)", .reason = "then_not_union"},
       }) {
    SCOPED_TRACE(test.reason);
    const auto plan =
        BindSql(std::format("SELECT d.v, SUM(CASE WHEN d.v=1 THEN f.v END), {} FROM "
                            "(SELECT k,v FROM items UNION ALL SELECT k,v FROM items) f "
                            "JOIN labels d ON d.k=f.k GROUP BY d.v",
                            test.call),
                catalog);
    ASSERT_TRUE(plan.ok()) << plan.status();
    const auto plain = Optimize(*plan);
    ASSERT_TRUE(plain.ok()) << plain.status();
    testing::TraceRecorder sink;
    PlannerTrace trace(sink, {.rule = "union_pre_sum"});
    trace.Start();
    const auto traced = Optimize(*plan, {.trace = &trace});
    trace.Finish(traced.ok());
    ASSERT_TRUE(traced.ok()) << traced.status();
    EXPECT_EQ(Explain(*traced), Explain(*plain));
    EXPECT_EQ(sink.Find("union_eligibility"), nullptr);
    const auto* refusal = sink.Find("union_pre_sum", test.reason);
    ASSERT_NE(refusal, nullptr);
    EXPECT_EQ(refusal->outcome, TraceOutcome::kRejected);
    EXPECT_EQ(testing::Fact(*refusal, "call"), 1);
    if (test.reason == "when_not_build") {
      EXPECT_EQ(testing::Fact(*refusal, "operand"), 0);
      EXPECT_GT(testing::Fact(*refusal, "column").value_or(0), 0);
    }
  }
}

// Branch-local GROUP BY needs a complete, non-overflowing count for each scan arm. Exercise the
// planner on metadata alone so the estimates can be large without allocating any fact rows.
TEST(AggregatePlacementTest, UnionPlacementRequiresUsableScanEstimates) {
  static constexpr int64_t kRows = 1'000'000;
  constexpr int64_t kLargest = std::numeric_limits<int64_t>::max();
  struct Case {
    std::string_view reason = "mergeable";
    std::optional<int64_t> rows = kRows;
    std::optional<int64_t> dimension_rows = 4;
    std::vector<int64_t> parts = {250'000, 250'000, 250'000, 250'000};
    LogicalType group_type = LogicalType::kBigInt;
    bool empty_union = false;
    bool single_arm = false;
    bool filter_arm = false;
    bool group_on_probe = false;
    bool sum = false;
    bool splits = false;
  };
  const auto node = [](LogicalNode value) {
    return std::make_shared<const LogicalNode>(std::move(value));
  };
  for (const Case& test : {
           Case{.splits = true},
           Case{.reason = "unknown_arm_rows", .rows = std::nullopt},
           Case{.reason = "negative_arm_rows", .rows = -1},
           Case{.rows = 0, .parts = {0}, .splits = true},
           Case{.reason = "empty_union", .rows = 0, .parts = {0}, .empty_union = true},
           Case{.reason = "negative_part_rows", .parts = {kRows, -1}},
           Case{.reason = "union_rows_overflow", .rows = kLargest, .parts = {kLargest}},
           Case{.reason = "unknown_build_rows", .dimension_rows = std::nullopt},
           Case{.reason = "non_positive_build_rows", .dimension_rows = 0},
           Case{.reason = "count_overflow", .dimension_rows = kLargest},
           Case{.reason = "sum_overflow", .dimension_rows = kLargest, .sum = true},
           Case{.reason = "too_few_arms", .single_arm = true},
           Case{.reason = "arm_not_scan", .filter_arm = true},
           Case{.reason = "group_not_from_build", .group_on_probe = true},
           Case{.reason = "group_type", .group_type = LogicalType::kDouble},
           Case{.reason = "group_type", .group_type = LogicalType::kVarchar},
       }) {
    SCOPED_TRACE(test.reason);
    const auto arm = [&](ColumnId id, std::optional<int64_t> rows,
                         const std::vector<int64_t>& parts) {
      auto table = std::make_shared<testing::FakeTable>(
          arrow::schema({arrow::field("k", arrow::int64())}), rows);
      table->WithParts(parts);
      return node(ScanNode{.table = table, .fields = {0}, .ids = {id}});
    };
    const BoundColumn a{.index = 0, .id = ColumnId{1}};
    const BoundColumn b{.index = 0, .id = ColumnId{2}};
    const BoundColumn union_key{.index = 0, .id = ColumnId{3}};
    const BoundColumn dim_key{.index = 0, .id = ColumnId{4}};
    auto first = arm(a.id, test.rows, test.parts);
    if (test.filter_arm) {
      first = node(FilterNode{.input = first,
                              .predicates = {{.kind = Predicate::Kind::kIsNotNull, .column = a}}});
    }
    UnionAllNode union_node{.inputs = {first}, .columns = {{a}}, .ids = {union_key.id}};
    if (!test.single_arm) {
      const auto second_parts = test.empty_union ? std::vector<int64_t>{0} : Case{}.parts;
      union_node.inputs.push_back(arm(b.id, test.empty_union ? 0 : kRows, second_parts));
      union_node.columns.push_back({b});
    }
    const auto branches = node(std::move(union_node));
    auto dimension = std::make_shared<testing::FakeTable>(
        arrow::schema(
            {arrow::field("k", arrow::int64()), arrow::field("g", ToArrow(test.group_type))}),
        test.dimension_rows);
    const auto join =
        node(JoinNode{.kind = JoinKind::kInner,
                      .left = branches,
                      .right = node(ScanNode{
                          .table = dimension, .fields = {0, 1}, .ids = {dim_key.id, ColumnId{5}}}),
                      .keys = {{.left = union_key, .right = dim_key}},
                      .build = BuildSide::kRight});
    const BoundColumn dim_group{.index = 2, .id = ColumnId{5}, .type = test.group_type};
    const AggregateCall call =
        test.sum
            ? AggregateCall{.kind = AggKind::kSum, .arg = union_key, .type = LogicalType::kHugeInt}
            : AggregateCall{.kind = AggKind::kCountStar, .type = LogicalType::kBigInt};
    const auto group =
        node(GroupAggregateNode{.input = join,
                                .keys = {test.group_on_probe ? union_key : dim_group},
                                .key_ids = {ColumnId{6}},
                                .aggregates = {call}});
    ColumnId last{6};
    const auto rewritten = RewriteUnionAggregates(group, {.threads = 4}, last, {});
    EXPECT_EQ(rewritten != group, test.splits);
    testing::TraceRecorder sink;
    PlannerTrace trace(sink);
    ColumnId traced_last{6};
    trace.Start();
    const auto traced =
        RewriteUnionAggregates(group, {.threads = 4, .trace = &trace}, traced_last, {});
    trace.Finish(true);
    EXPECT_EQ(traced != group, test.splits);
    EXPECT_EQ(traced_last, last);
    const auto* detail = sink.Find("union_eligibility", test.reason);
    ASSERT_NE(detail, nullptr);
    const auto* summary =
        sink.Find("union_candidate", test.splits ? "eligible" : "no_eligible_union");
    ASSERT_NE(summary, nullptr);
    EXPECT_EQ(testing::Fact(*detail, "node_id"), testing::Fact(*summary, "node_id"));
    if (test.reason == "negative_part_rows") {
      EXPECT_EQ(testing::Fact(*detail, "arm"), 0);
      EXPECT_EQ(testing::Fact(*detail, "part"), 1);
    }
    if (test.sum) {
      EXPECT_EQ(testing::Fact(*detail, "call"), 0);
      EXPECT_EQ(testing::Fact(*detail, "column"), 3);
      EXPECT_EQ(testing::Fact(*detail, "build_rows"), kLargest);
    }
    if (test.splits) {
      EXPECT_NE(sink.Find("union_states", "unlimited"), nullptr);
      EXPECT_EQ(sink.Find("union_arm_cost", "empty_arm") != nullptr, test.rows == 0);
      for (const auto* rule : {"union_states", "union_arm_cost", "union_split"}) {
        testing::TraceRecorder selected;
        PlannerTrace filtered(selected, {.rule = rule});
        ColumnId filtered_last{6};
        filtered.Start();
        const auto result =
            RewriteUnionAggregates(group, {.threads = 4, .trace = &filtered}, filtered_last, {});
        const auto id = Narrow<int64_t>(filtered.NodeId(group));
        filtered.Finish(true);
        EXPECT_NE(result, group);
        EXPECT_EQ(filtered_last, last);
        EXPECT_EQ(selected.Find("union_candidate"), nullptr);
        const auto* event = selected.Find(rule);
        ASSERT_NE(event, nullptr);
        EXPECT_EQ(testing::Fact(*event, "node_id"), id);
      }
    }
  }
}

TEST(AggregatePlacementTest, TracesSafetyWithoutReportingSpeculativeArithmeticAsApplied) {
  const auto catalog = GateCatalog();
  for (const bool unsafe : {false, true}) {
    const auto plan = BindSql(std::format("SELECT wide.dk, MIN({}) FROM facts JOIN wide ON "
                                          "facts.few = wide.dk GROUP BY wide.dk",
                                          unsafe ? "facts.v + 2147483647 + 1" : "facts.v + 0"),
                              catalog);
    ASSERT_TRUE(plan.ok()) << plan.status();
    testing::TraceRecorder sink;
    PlannerTrace trace(sink);
    RowEstimates estimates;
    trace.Start();
    EXPECT_EQ(NeedsOriginalPlacement(plan->root, estimates, &trace), unsafe);
    trace.Finish(true);
    EXPECT_NE(sink.Find("join_expression", unsafe ? "may_fail" : "deterministic_and_total"),
              nullptr);
    EXPECT_EQ(sink.Find("defer_partial", "may_expose_error") != nullptr, unsafe);
    const auto* decision =
        sink.Find("defer_partial", unsafe ? "may_expose_error" : "safe_to_defer");
    ASSERT_NE(decision, nullptr);
    EXPECT_EQ(decision->outcome, unsafe ? TraceOutcome::kRejected : TraceOutcome::kApplied);
    if (unsafe) {
      EXPECT_EQ(testing::Fact(*decision, "call"), 0);
      EXPECT_EQ(testing::Fact(*decision, "key"), -1);
      EXPECT_EQ(testing::Fact(*decision, "expression"), 0);
      EXPECT_EQ(testing::Fact(*decision, "may_fail"), 1);
      EXPECT_EQ(testing::Fact(*decision, "volatile_expression"), 0);
      EXPECT_EQ(testing::Fact(*decision, "checked_group"), 0);
      EXPECT_GT(testing::Fact(*decision, "column").value_or(0), 0);
      EXPECT_GT(testing::Fact(*decision, "compute_id").value_or(0), 0);
      EXPECT_GT(testing::Fact(*decision, "join_id").value_or(0), 0);
    }
    EXPECT_EQ(sink.Find("identity"), nullptr);
    EXPECT_EQ(sink.Find("constant_order"), nullptr);
    EXPECT_EQ(sink.Find("arithmetic_fold"), nullptr);
  }
}

TEST(AggregatePlacementTest, FilteredDeferralNamesTheFirstCheckedCallOrGroupingKey) {
  const auto catalog = GateCatalog();
  struct Case {
    std::string_view calls;
    std::string_view reason;
    int call;
    bool key = false;
  };
  for (const auto& test : {
           Case{.calls = "COUNT(*)", .reason = "no_argument", .call = -1},
           Case{.calls = "COUNT(*), AVG(facts.v)", .reason = "avg_requires_pair", .call = 1},
           Case{.calls = "MIN(facts.v), COUNT(DISTINCT facts.v)",
                .reason = "non_decomposable",
                .call = 1},
           Case{.calls = "MIN(facts.v), SUM(CAST(facts.v AS HUGEINT))",
                .reason = "may_expose_error",
                .call = 1},
           Case{.calls = "MIN(facts.few)", .reason = "may_expose_error", .call = -1, .key = true},
       }) {
    SCOPED_TRACE(test.calls);
    const auto plan =
        BindSql(std::format("SELECT {} FROM facts JOIN wide ON facts.few = wide.dk GROUP BY {}",
                            test.calls, test.key ? "CAST(facts.v AS SMALLINT)" : "wide.dk"),
                catalog);
    ASSERT_TRUE(plan.ok()) << plan.status();
    RowEstimates plain;
    const auto early = NeedsOriginalPlacement(plan->root, plain);
    EXPECT_EQ(early, test.reason == "may_expose_error");
    testing::TraceRecorder events;
    PlannerTrace trace(events, {.rule = "defer_partial"});
    RowEstimates estimates;
    trace.Start();
    EXPECT_EQ(NeedsOriginalPlacement(plan->root, estimates, &trace), early);
    trace.Finish(true);
    EXPECT_EQ(events.Find("join_expression"), nullptr);
    const auto* event = events.Find("defer_partial", test.reason);
    ASSERT_NE(event, nullptr);
    EXPECT_EQ(testing::Fact(*event, "call"), test.call);
    if (early) {
      EXPECT_EQ(testing::Fact(*event, "key"), test.key ? 0 : -1);
      EXPECT_EQ(testing::Fact(*event, "expression"), test.key ? 0 : -1);
      EXPECT_EQ(testing::Fact(*event, "checked_group"), !test.key);
      EXPECT_EQ(testing::Fact(*event, "may_fail"), test.key);
      EXPECT_GT(testing::Fact(*event, "column").value_or(0), 0);
    } else {
      EXPECT_EQ(event->outcome, TraceOutcome::kSkipped);
    }
  }
}

TEST(AggregatePlacementTest, LegalityNamesTheFirstOffendingArgumentOrKey) {
  const auto catalog = MakeCatalog();
  struct Case {
    std::string_view calls;
    std::string_view grouping;
    std::string_view reason;
    int call;
    int key;
    bool checked = false;
  };
  for (const auto& test : {
           Case{.calls = "MIN(a.i32), MAX(b.i32)",
                .grouping = "b.i32",
                .reason = "mixed_or_missing_argument",
                .call = 1,
                .key = -1},
           Case{.calls = "COUNT(*), MIN(a.i32 + b.i32)",
                .grouping = "b.i32",
                .reason = "mixed_or_missing_argument",
                .call = 1,
                .key = -1},
           Case{.calls = "MIN(a.i32), COUNT(DISTINCT a.i32)",
                .grouping = "b.i32",
                .reason = "non_decomposable",
                .call = 1,
                .key = -1},
           Case{.calls = "MIN(a.i32)",
                .grouping = "b.i32, a.i32 + b.i32",
                .reason = "mixed_grouping",
                .call = -1,
                .key = 1},
           Case{.calls = "COUNT(*), SUM(CAST(a.i32 AS HUGEINT))",
                .grouping = "b.i32",
                .reason = "unsafe_partial",
                .call = 1,
                .key = -1,
                .checked = true},
           Case{.calls = "MIN(a.d)",
                .grouping = "b.i32",
                .reason = "unsafe_partial",
                .call = 0,
                .key = -1},
           Case{.calls = "MIN(a.i32)",
                .grouping = "b.d",
                .reason = "unsafe_partial",
                .call = -1,
                .key = 0},
       }) {
    const auto query = std::format("SELECT {} FROM t a JOIN t b ON a.i16 = b.i16 GROUP BY {}",
                                   test.calls, test.grouping);
    SCOPED_TRACE(query);
    const auto plan = BindSql(query, catalog);
    ASSERT_TRUE(plan.ok()) << plan.status();
    const auto original = MaxColumnId(*plan->root);
    auto last = original;
    testing::TraceRecorder events;
    PlannerTrace trace(events);
    trace.Start();
    EXPECT_EQ(ExchangeAggregates(plan->root, last, {}, ExchangeMode::kAfterSearch, &trace),
              plan->root);
    trace.Finish(true);
    EXPECT_EQ(last, original);
    const auto* event = events.Find("partial_legality", test.reason);
    ASSERT_NE(event, nullptr);
    EXPECT_EQ(event->outcome, TraceOutcome::kRejected);
    EXPECT_EQ(testing::Fact(*event, "call"), test.call);
    EXPECT_EQ(testing::Fact(*event, "key"), test.key);
    EXPECT_GT(testing::Fact(*event, "column").value_or(0), 0);
    EXPECT_EQ(events.Find("partial_candidate"), nullptr);
    if (test.reason == "unsafe_partial") {
      EXPECT_EQ(testing::Fact(*event, "checked_group"), test.checked);
      EXPECT_EQ(events.Find("partial_path"), nullptr);
    } else {
      const auto* stop = events.Find("partial_path", "illegal_join");
      ASSERT_NE(stop, nullptr);
      EXPECT_EQ(testing::Fact(*stop, "aggregate_id"), event->node_id);
      EXPECT_EQ(testing::Fact(*event, "join_id"), stop->node_id);
      if (test.reason != "non_decomposable") {
        const bool mixed = test.grouping.contains('+') || test.calls.contains('+');
        if (mixed) {
          EXPECT_EQ(testing::Fact(*event, "reads_left"), 1);
          EXPECT_EQ(testing::Fact(*event, "reads_right"), 1);
        } else {
          EXPECT_NE(testing::Fact(*event, "reads_left"), testing::Fact(*event, "selected_left"));
          EXPECT_EQ(testing::Fact(*event, "reads_right"), testing::Fact(*event, "selected_left"));
        }
        EXPECT_EQ(testing::Fact(*event, "reads_above"), 0);
      }
    }
  }
}

TEST(AggregatePlacementTest, ExchangeNamesTheCallOrComputeThatCannotMove) {
  const auto catalog = GateCatalog();
  struct Case {
    std::string_view call;
    std::string_view reason;
    bool computed;
    ExchangeMode mode = ExchangeMode::kOriginal;
  };
  for (const auto& test : {
           Case{.call = "AVG(facts.v)", .reason = "avg_requires_pair", .computed = false},
           Case{.call = "COUNT(*)", .reason = "count_padded_row", .computed = false},
           Case{.call = "SUM(COALESCE(facts.v, 0))", .reason = "null_padding", .computed = true},
           Case{.call = "MIN(CAST(facts.v AS SMALLINT))",
                .reason = "unsafe_argument",
                .computed = true,
                .mode = ExchangeMode::kAfterSearch},
       }) {
    SCOPED_TRACE(test.call);
    const auto plan =
        BindSql(std::format("SELECT wide.dk, MIN(facts.v), {} FROM wide LEFT JOIN facts "
                            "ON wide.dk = facts.few GROUP BY wide.dk",
                            test.call),
                catalog);
    ASSERT_TRUE(plan.ok()) << plan.status();
    auto last = MaxColumnId(*plan->root);
    testing::TraceRecorder events;
    PlannerTrace trace(events, {.rule = "exchange_aggregates"});
    trace.Start();
    EXPECT_EQ(ExchangeAggregates(plan->root, last, {}, test.mode, &trace), plan->root);
    trace.Finish(true);
    EXPECT_EQ(last, MaxColumnId(*plan->root));
    const auto* event = events.Find("exchange_aggregates", test.reason);
    ASSERT_NE(event, nullptr);
    EXPECT_EQ(testing::Fact(*event, "call"), test.computed ? -1 : 1);
    EXPECT_EQ(testing::Fact(*event, "expression"), test.computed ? 0 : -1);
    EXPECT_EQ(testing::Fact(*event, "path_node").value_or(0) > 0, test.computed);
    EXPECT_EQ(testing::Fact(*event, "column").value_or(0) > 0, test.call != "COUNT(*)");
    EXPECT_EQ(events.Find("partial_candidate"), nullptr);
  }
}

TEST(AggregatePlacementTest, TraceSeparatesCostVerdictFromTheActualExchange) {
  const auto catalog = GateCatalog();
  struct Case {
    std::string_view sql;
    std::string_view cost;
    std::string_view exchange;
    int64_t groups;
    bool changed;
  };
  for (const auto& item :
       {Case{.sql = "SELECT wide.dk, COUNT(facts.v) FROM facts, wide WHERE facts.few = "
                    "wide.dk GROUP BY wide.dk",
             .cost = "reduction",
             .exchange = "reduction",
             .groups = 10,
             .changed = true},
        Case{.sql = "SELECT wide.dk, AVG(facts.v) FROM facts, wide WHERE facts.few = "
                    "wide.dk GROUP BY wide.dk",
             .cost = "reduction",
             .exchange = "avg_requires_pair",
             .groups = 10,
             .changed = false},
        Case{.sql = "SELECT twin.dk, SUM(facts.v) FROM facts, twin WHERE facts.many = "
                    "twin.dk GROUP BY twin.dk",
             .cost = "no_reduction",
             .exchange = "",
             .groups = 1000,
             .changed = false}}) {
    SCOPED_TRACE(item.sql);
    const auto bound = BindSql(item.sql, catalog, {.join_order = JoinOrderSearch::kDPccp});
    ASSERT_TRUE(bound.ok()) << bound.status();
    testing::TraceRecorder sink;
    PlannerTrace trace(sink);
    trace.Start();
    auto last = MaxColumnId(*bound->root);
    const auto result = ExchangeAggregates(bound->root, last, {}, ExchangeMode::kOriginal, &trace);
    trace.Finish(true);
    EXPECT_EQ(result != bound->root, item.changed);
    const auto* cost = sink.Find("partial_cost", item.cost);
    ASSERT_NE(cost, nullptr);
    EXPECT_EQ(testing::Fact(*cost, "groups"), item.groups);
    EXPECT_EQ(testing::Fact(*cost, "rows_below"), 1000);
    EXPECT_EQ(testing::Fact(*cost, "min_reduction"), 3);
    for (const bool partial : {false, true}) {
      const auto* width = sink.Find("grouping_width", partial ? "partial_key" : "final_key");
      ASSERT_NE(width, nullptr);
      EXPECT_EQ(width->node_id, cost->node_id);
      EXPECT_EQ(testing::Fact(*width, "join_id"), testing::Fact(*cost, "join_id"));
      EXPECT_EQ(testing::Fact(*width, "charge"), 4);
      EXPECT_EQ(testing::Fact(*width, "charge"),
                testing::Fact(*cost, partial ? "partial_cost" : "grouping_cost"));
    }
    const auto* exchange = sink.Find("exchange_aggregates", item.exchange);
    if (item.exchange.empty()) {
      EXPECT_EQ(cost->outcome, TraceOutcome::kRejected);
      EXPECT_EQ(exchange, nullptr);
    } else {
      EXPECT_EQ(cost->outcome, TraceOutcome::kApplied);
      ASSERT_NE(exchange, nullptr);
      EXPECT_EQ(exchange->node_id, cost->node_id);
      EXPECT_EQ(exchange->outcome, item.changed ? TraceOutcome::kApplied : TraceOutcome::kRejected);
    }
  }
}

}  // namespace
}  // namespace antb1::plan
