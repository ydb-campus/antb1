// A key filter published by a join, applied below the grouped aggregate it reads
// (docs/adr/0029-dynamic-join-filters.md, D5).
//
// These bind SQL rather than hand-building plans, for the reason shared_builds_test.cc gives: the
// filter is carried down by ColumnId, and a hand-built plan leaves ids unset, so nothing would
// match and the test would pass while testing nothing.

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
#include <vector>

#include <arrow/api.h>
#include <gtest/gtest.h>

#include "antb1/common/narrow.h"
#include "antb1/exec/memory_budget.h"
#include "antb1/exec/operator.h"
#include "antb1/exec/physical_planner.h"
#include "antb1/exec/profile.h"
#include "antb1/plan/binder.h"
#include "antb1/plan/catalog.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/sql/parser.h"

#include "exec_test_util.h"

namespace antb1::exec {
namespace {

using testing::MemoryTable;

// Operators call Arrow compute kernels, so the suite needs arrow::compute::Initialize (ExecTest).
// Without the fixture these pass only when another test in the binary has already initialized it.
class AggregateFilterTest : public testing::ExecTest {};

// A fact table: `k` repeats, so a GROUP BY reduces, and `v` is what gets aggregated.
std::shared_ptr<MemoryTable> Facts() {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64()),
                     arrow::field("ks", arrow::binary())});
  arrow::RecordBatchVector batches;
  for (int64_t part = 0; part < 3; ++part) {
    std::vector<std::optional<int64_t>> keys;
    std::vector<std::optional<int64_t>> values;
    std::vector<std::optional<std::string>> names;
    for (int64_t r = 0; r < 30; ++r) {
      keys.emplace_back(((part * 30) + r) % 10);  // 10 groups over 90 rows
      values.emplace_back(r);
      names.emplace_back(std::format("s{}", ((part * 30) + r) % 10));
    }
    batches.push_back(
        arrow::RecordBatch::Make(schema, 30,
                                 arrow::ArrayVector{testing::Int64s(keys), testing::Int64s(values),
                                                    testing::Strings(names)}));
  }
  return std::make_shared<MemoryTable>(schema, std::move(batches), /*split=*/true);
}

// A dimension: `dk` joins the fact's `k`, and `flag` selects two of its ten rows.
std::shared_ptr<MemoryTable> Dimension() {
  const auto schema =
      arrow::schema({arrow::field("dk", arrow::int64()), arrow::field("flag", arrow::int64()),
                     arrow::field("dks", arrow::binary())});
  std::vector<std::optional<int64_t>> keys;
  std::vector<std::optional<int64_t>> flags;
  std::vector<std::optional<std::string>> names;
  for (int64_t i = 0; i < 10; ++i) {
    keys.emplace_back(i);
    flags.emplace_back(i < 2 ? 1 : 0);
    names.emplace_back(std::format("s{}", i));
  }
  arrow::RecordBatchVector batches{arrow::RecordBatch::Make(
      schema, 10,
      arrow::ArrayVector{testing::Int64s(keys), testing::Int64s(flags), testing::Strings(names)})};
  return std::make_shared<MemoryTable>(schema, std::move(batches), /*split=*/true);
}

struct Run {
  std::shared_ptr<arrow::Table> rows;
  std::vector<std::string_view> filter_reasons;
  int64_t dropped = 0;             // the rows every key filter of the plan rejected
  std::vector<std::string> scans;  // every Scan's detail, which names the column of its candidate
};

// Every Scan's detail, which carries the column a key filter could be applied to (`explain
// --physical`): the one way to tell *which* join's keys reached a scan when a plan has more than
// one.
void ScansIn(const ProfileNode& node, Run& out) {
  if (node.name() == "Scan") {
    out.scans.push_back(node.detail());
  }
  for (const auto& event : node.choices()->decisions) {
    if (event.rule == "group_filter") {
      out.filter_reasons.push_back(event.reason);
    }
  }
  for (const ProfileNode* child : node.children()) {
    ScansIn(*child, out);
  }
}

// Every `key_dropped` of the profile, summed: the filter under the aggregate is the only one most
// of these plans can attach, so a non-zero total means it fired. A plan with a join of its own
// below the aggregate has a second source and has to look at `scans` instead.
int64_t DroppedIn(const ProfileNode& node) {
  int64_t dropped = 0;
  for (const ProfileMetric& metric : node.metrics()) {
    if (metric.name == "key_dropped") {
      dropped += metric.value;
    }
  }
  for (const ProfileNode* child : node.children()) {
    dropped += DroppedIn(*child);
  }
  return dropped;
}

arrow::Result<Run> ExecutePlan(const plan::LogicalPlan& plan) {
  ProfileNode profile(true);
  ARROW_ASSIGN_OR_RAISE(std::unique_ptr<Operator> op, BuildPhysicalPlan(plan, &profile));
  MemoryBudget budget(int64_t{1024} * 1024 * 1024);
  ExecContext ctx{.pool = arrow::default_memory_pool(), .budget = &budget};
  ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Table> rows, Drain(*op, ctx));
  Run result{.rows = std::move(rows), .dropped = DroppedIn(profile)};
  ScansIn(profile, result);
  return result;
}

arrow::Result<Run> Execute(std::string_view sql, const std::shared_ptr<MemoryTable>& facts,
                           const std::shared_ptr<MemoryTable>& dimension) {
  plan::Catalog catalog;
  ARROW_RETURN_NOT_OK(catalog.Register("f", facts));
  ARROW_RETURN_NOT_OK(catalog.Register("d", dimension));
  const auto parsed = sql::Parse(sql);
  if (!parsed.has_value()) {
    return arrow::Status::Invalid("parse failed");
  }
  ARROW_ASSIGN_OR_RAISE(const plan::LogicalPlan plan, plan::BindAndOptimize(*parsed, catalog));
  return ExecutePlan(plan);
}

TEST_F(AggregateFilterTest, UsesADenseLookupRangeOnlyWithASufficientlyWidePart) {
  constexpr std::string_view kQuery = "SELECT COUNT(*) FROM f JOIN d ON f.k=d.dk WHERE d.flag=1";
  auto facts = Facts();
  const auto filtered = Execute(kQuery, facts, Dimension());
  ASSERT_TRUE(filtered.ok()) << filtered.status();
  EXPECT_EQ(testing::SingleInt64(*filtered->rows), 18);
  EXPECT_EQ(filtered->dropped, 72);

  facts = Facts();
  facts->set_stats(false);
  const auto control = Execute(kQuery, facts, Dimension());
  ASSERT_TRUE(control.ok()) << control.status();
  EXPECT_EQ(testing::SingleInt64(*control->rows), 18);
  EXPECT_EQ(control->dropped, 0);
}

TEST_F(AggregateFilterTest, DenseKeyFilterRespectsTheExactSpanLimits) {
  constexpr std::string_view kQuery = "SELECT COUNT(*) FROM f JOIN d ON f.k=d.dk";
  const auto table = [](std::string name, int32_t size, int32_t repeats) {
    const auto schema = arrow::schema({arrow::field(std::move(name), arrow::int32())});
    std::vector<std::optional<int32_t>> values;
    values.reserve(Narrow<std::size_t>(int64_t{size} * repeats));
    for (int32_t i = 0; i < size * repeats; ++i) {
      values.emplace_back(i % size);
    }
    return std::make_shared<MemoryTable>(
        schema,
        arrow::RecordBatchVector{
            arrow::RecordBatch::Make(schema, int64_t{size} * repeats, {testing::Int32s(values)})},
        true);
  };
  struct Case {
    int32_t keys;
    int32_t span;
    bool filtered;
  };
  for (const auto c : {Case{.keys = 1024, .span = 4095, .filtered = false},
                       Case{.keys = 1024, .span = 4096, .filtered = true},
                       Case{.keys = 1025, .span = 4100, .filtered = false}}) {
    SCOPED_TRACE(c.span);
    const auto result = Execute(kQuery, table("k", c.span, 4), table("dk", c.keys, 1));
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(testing::SingleInt64(*result->rows), int64_t{c.keys} * 4);
    EXPECT_EQ(result->dropped, c.filtered ? int64_t{c.span - c.keys} * 4 : 0);
  }
}

TEST_F(AggregateFilterTest, FilteredLookupPlacementPreservesCastsAndDoubleSum) {
  constexpr int32_t kActors = 100;
  constexpr int32_t kEvents = 100'000;
  std::vector<std::optional<int32_t>> actors;
  std::vector<std::optional<int32_t>> slots;
  std::vector<std::optional<int32_t>> costs;
  std::vector<std::optional<double>> scores;
  actors.reserve(kEvents);
  slots.reserve(kEvents);
  costs.reserve(kEvents);
  scores.reserve(kEvents);
  for (int32_t i = 0; i < kEvents; ++i) {
    const int32_t actor = (i % kActors) + 1;
    actors.emplace_back(actor);
    slots.emplace_back(101 + ((i / kActors) % 50));
    costs.emplace_back(actor == 50 ? std::numeric_limits<int32_t>::max() : 2);
    double score = 0.;
    if (actor <= 2) {
      score = actor == 1 ? 1e308 : -1e308;
    }
    scores.emplace_back(score);
  }
  const auto facts = arrow::schema(
      {arrow::field("actor", arrow::int32()), arrow::field("slot", arrow::int32()),
       arrow::field("cost", arrow::int32()), arrow::field("score", arrow::float64())});
  const auto calendar =
      arrow::schema({arrow::field("slot", arrow::int32()), arrow::field("bucket", arrow::int32())});
  std::vector<std::optional<int32_t>> calendar_slots;
  std::vector<std::optional<int32_t>> buckets;
  calendar_slots.reserve(1000);
  buckets.reserve(1000);
  for (int32_t slot = 1; slot <= 1000; ++slot) {
    calendar_slots.emplace_back(slot);
    buckets.emplace_back(slot >= 101 && slot <= 105 ? 10 : (slot % 200) + 1);
  }
  const auto lookup =
      arrow::schema({arrow::field("actor", arrow::int32()), arrow::field("name", arrow::binary())});
  const auto table = [](const auto& schema, int64_t rows, arrow::ArrayVector arrays) {
    return std::make_shared<MemoryTable>(
        schema, arrow::RecordBatchVector{arrow::RecordBatch::Make(schema, rows, std::move(arrays))},
        true);
  };
  for (const bool cast : {true, false}) {
    plan::Catalog catalog;
    ASSERT_TRUE(
        catalog
            .Register(
                "facts",
                table(facts, kEvents,
                      {testing::Int32s(actors), testing::Int32s(slots), testing::Int32s(costs),
                       testing::ArrayOf<arrow::DoubleBuilder, double>(arrow::float64(), scores)}))
            .ok());
    ASSERT_TRUE(catalog
                    .Register("calendar",
                              table(calendar, 1000,
                                    {testing::Int32s(calendar_slots), testing::Int32s(buckets)}))
                    .ok());
    std::vector<std::optional<int32_t>> ids;
    std::vector<std::optional<std::string>> names;
    ids.reserve(kActors);
    names.reserve(kActors);
    for (int32_t actor = 1; actor <= kActors; ++actor) {
      // Keep the footer's row count and range in both cases. An unmatched bad cast may
      // still lie inside the key range a join believes it covers.
      const int32_t id = cast && actor == 50 ? 1 : actor;
      ids.emplace_back(id);
      names.emplace_back(cast ? std::to_string(id) : "matched");
    }
    ASSERT_TRUE(catalog
                    .Register("actors", table(lookup, kActors,
                                              {testing::Int32s(ids), testing::Strings(names)}))
                    .ok());
    const auto sql = sql::Parse(std::format(
        "SELECT a.name, c.bucket, SUM({}) FROM facts f JOIN calendar c ON f.slot=c.slot "
        "JOIN actors a ON f.actor=a.actor WHERE c.bucket=10 GROUP BY a.name,c.bucket "
        "ORDER BY a.name",
        cast ? "CAST(f.cost AS SMALLINT)" : "f.score"));
    ASSERT_TRUE(sql);
    const auto optimized = plan::BindAndOptimize(*sql, catalog);
    ASSERT_TRUE(optimized.ok()) << optimized.status();
    const auto result = ExecutePlan(*optimized);
    ASSERT_TRUE(result.ok()) << result.status();
    ASSERT_EQ(result->rows->num_rows(), cast ? 99 : 1);
    if (!cast) {
      const auto& totals =
          static_cast<const arrow::DoubleArray&>(*result->rows->column(2)->chunk(0));
      ASSERT_FALSE(totals.IsNull(0));
      EXPECT_EQ(totals.Value(0), 0.);
    }
  }
}

// The shape: a grouped aggregate joined to a filtered dimension on the key it groups by. Two of
// the dimension's ten keys pass, so eight of the aggregate's ten groups are built and discarded --
// unless the join's published keys reach the aggregate's own input first.
constexpr std::string_view kAggregateUnderJoin =
    "SELECT COUNT(*) FROM (SELECT k, SUM(v) AS s FROM f GROUP BY k) AS g, d "
    "WHERE g.k = d.dk AND d.flag = 1";

// The two arms are the same query over the same rows, with the fact table claiming enough rows for
// the share gate to admit the filter and then too few. What is compared is the **answer**: the
// planner is free to choose differently between the arms, which is the point -- filtering the
// aggregate's input must not change what any plan answers.
TEST_F(AggregateFilterTest, FiltersTheAggregatesInputAndKeepsTheAnswer) {
  const auto facts = Facts();
  facts->set_claimed_rows(20'000'000);  // past the build-share gate, while holding 90 rows
  auto with = Execute(kAggregateUnderJoin, facts, Dimension());
  ASSERT_TRUE(with.ok()) << with.status().ToString();

  const auto few = Facts();
  few->set_claimed_rows(16);  // a two-row build is not a sixteenth of this: the gate refuses
  auto without = Execute(kAggregateUnderJoin, few, Dimension());
  ASSERT_TRUE(without.ok()) << without.status().ToString();

  EXPECT_TRUE(std::ranges::contains(with->filter_reasons, "group_key"));
  EXPECT_TRUE(std::ranges::contains(with->filter_reasons, "row_filter"));
  EXPECT_TRUE(std::ranges::contains(without->filter_reasons, "build_share"));
  EXPECT_GT(with->dropped, 0) << "the filter reached the aggregate's input";
  EXPECT_EQ(without->dropped, 0) << "and is not attached when the build is too large a share";
  ASSERT_NE(with->rows, nullptr);
  ASSERT_NE(without->rows, nullptr);
  EXPECT_TRUE(with->rows->Equals(*without->rows))
      << "filtering the input changes which groups are built, never the answer\n"
      << with->rows->ToString() << "\nagainst\n"
      << without->rows->ToString();
}

// A Filter between the aggregate and its scan. The field carrying the offer says a Filter passes it
// on "as it is", and it must: a Filter only removes rows, so it neither mints nor moves a ColumnId
// and the key the aggregate groups by is still the one the join published. The predicate here is
// over two columns, which the scan cannot apply, so the Filter stays an operator of its own -- and
// it keeps every row, so both arms answer exactly what they answer without it.
TEST_F(AggregateFilterTest, CarriesThroughAFilterItCannotPush) {
  constexpr std::string_view kQuery =
      "SELECT COUNT(*) FROM (SELECT k, SUM(v) AS s FROM f WHERE v >= v GROUP BY k) AS g, d "
      "WHERE g.k = d.dk AND d.flag = 1";
  const auto facts = Facts();
  facts->set_claimed_rows(20'000'000);
  auto with = Execute(kQuery, facts, Dimension());
  ASSERT_TRUE(with.ok()) << with.status().ToString();

  const auto few = Facts();
  few->set_claimed_rows(16);
  auto without = Execute(kQuery, few, Dimension());
  ASSERT_TRUE(without.ok()) << without.status().ToString();

  EXPECT_GT(with->dropped, 0) << "the offer did not survive the Filter between the two";
  EXPECT_EQ(without->dropped, 0);
  ASSERT_NE(with->rows, nullptr);
  ASSERT_NE(without->rows, nullptr);
  EXPECT_TRUE(with->rows->Equals(*without->rows)) << with->rows->ToString() << "\nagainst\n"
                                                  << without->rows->ToString();
}

// The limitation the carry above stops at, pinned so that lifting it is a visible change. When the
// Filter's predicates go into the scan instead (ADR 0020), the scan is built in the planner's
// FilterNode branch, and that branch reads the joins of the scan's own pipeline (D1) and not the
// offer a join above the aggregate makes -- so the offer has nowhere to go.
//
// **It is no longer the filter slot that stops it.** A scan applies the conjunction of its pushed
// predicates and a key filter (exec::MakeBothScanFilters), which is how D1 reaches such a scan; the
// same conjunction would serve this offer, and extending the FilterNode branch to read it is the
// change this test would make visible. The answer is right either way, which is why only the
// metric moves.
TEST_F(AggregateFilterTest, YieldsToPredicatesPushedIntoTheScan) {
  constexpr std::string_view kQuery =
      "SELECT COUNT(*) FROM (SELECT k, SUM(v) AS s FROM f WHERE v >= 0 GROUP BY k) AS g, d "
      "WHERE g.k = d.dk AND d.flag = 1";
  const auto facts = Facts();
  facts->set_claimed_rows(20'000'000);  // the share gate would admit it
  auto run = Execute(kQuery, facts, Dimension());
  ASSERT_TRUE(run.ok()) << run.status().ToString();
  EXPECT_TRUE(std::ranges::contains(run->filter_reasons, "pushed_predicates"));
  EXPECT_EQ(run->dropped, 0) << "the offer is not read where a scan's predicates are pushed";

  auto control = Execute(kQuery, Facts(), Dimension());
  ASSERT_TRUE(control.ok()) << control.status().ToString();
  ASSERT_NE(run->rows, nullptr);
  ASSERT_NE(control->rows, nullptr);
  EXPECT_TRUE(run->rows->Equals(*control->rows));
}

// The other limitation, and the one a plan pass now depends on: **the offer does not survive a join
// on its way down.** The Builder threads an AggregateFilter only through the nodes that keep every
// row, and its JoinNode arm forwards no inherited offer to its probe -- it passes the join's own.
// So an aggregate whose input holds a join gets no filter however publishable the keys are and
// however free the scan's filter slot is.
//
// This is pinned because ADR 0023's semi-join reduction reads exactly this fact: it restricts a
// one-column correlation when the aggregation reads a join, on the grounds that D5 cannot.
// Threading the offer through a join is a natural change to make, and the moment someone does, that
// rewrite pays for a reduction D5 has already made -- which measured 1.420x when both fired.
// Without this test that regression would come back with every other test still green.
TEST_F(AggregateFilterTest, TheOfferDoesNotSurviveAJoinBelowTheAggregate) {
  constexpr std::string_view kQuery =
      "SELECT COUNT(*) FROM (SELECT f.k, SUM(f.v) AS s FROM f JOIN d AS i ON f.ks = i.dks "
      "GROUP BY f.k) AS g, d WHERE g.k = d.dk AND d.flag = 1";
  const auto facts = Facts();
  facts->set_claimed_rows(20'000'000);  // the share gate would admit it
  auto run = Execute(kQuery, facts, Dimension());
  ASSERT_TRUE(run.ok()) << run.status().ToString();
  // **Nothing is offered to any scan of this plan at all**, which is the whole point: the inner
  // join's key `ks` is VARCHAR, so no build can publish a filter for it (CanPublishKeyFilter) and
  // nothing claimed the scan's one filter slot -- and the correlated key `k`, which the offer from
  // the join above the aggregate would have brought and which the aggregate does group by, still
  // never arrives. So the gate that reads this reads the join, not the slot.
  for (const std::string& scan : run->scans) {
    EXPECT_EQ(scan.find("candidate on"), std::string::npos)
        << "nothing should reach this scan: " << scan;
  }

  auto control = Execute(kQuery, Facts(), Dimension());
  ASSERT_TRUE(control.ok()) << control.status().ToString();
  ASSERT_NE(run->rows, nullptr);
  ASSERT_NE(control->rows, nullptr);
  EXPECT_TRUE(run->rows->Equals(*control->rows));
}

// **Nor does it survive a union** (ADR 0036): a grouped aggregate over a union has no part pipeline
// for the offer to travel, and the union's own arm forwards nothing into its inputs, which are
// pipelines of their own. Pinned for the join's reason: ADR 0023's semi-join reduction restricts a
// one-column correlation over a union on the grounds that D5 cannot reach it.
//
// Hand-built, since no query reaches a union before its binder does -- so the ids are set here, and
// the control shows that they are what an offer follows: over one scan, the same plan's offer
// reaches it. Without the control this would be the test the header warns of, passing while
// testing nothing.
TEST_F(AggregateFilterTest, TheOfferDoesNotSurviveAUnionBelowTheAggregate) {
  const auto column = [](std::uint32_t id, std::string name) {
    return plan::BoundColumn{
        .id = plan::ColumnId{id}, .name = std::move(name), .type = plan::LogicalType::kBigInt};
  };
  const auto node = [](plan::LogicalNode n) {
    return std::make_shared<const plan::LogicalNode>(std::move(n));
  };
  const auto facts = Facts();
  facts->set_claimed_rows(20'000'000);  // the share gate would admit it
  const auto scan = [&](std::uint32_t first) {
    return node(plan::ScanNode{.table = facts,
                               .table_name = "f",
                               .fields = {0, 1},
                               .ids = {plan::ColumnId{first}, plan::ColumnId{first + 1}}});
  };
  // kAggregateUnderJoin's shape over `input`, whose key is column `key`: grouped by it, joined to
  // the dimension's rows of flag 1 on it, and counted.
  const auto query = [&](plan::LogicalNodePtr input, std::uint32_t key) {
    const auto group = node(plan::GroupAggregateNode{
        .input = std::move(input),
        .keys = {column(key, "k")},
        .key_ids = {plan::ColumnId{20}},
        .aggregates = {
            plan::AggregateCall{.kind = plan::AggKind::kCountStar, .id = plan::ColumnId{21}}}});
    const auto dimension = node(plan::FilterNode{
        .input = node(plan::ScanNode{.table = Dimension(),
                                     .table_name = "d",
                                     .fields = {0, 1},
                                     .ids = {plan::ColumnId{30}, plan::ColumnId{31}}}),
        .predicates = {
            testing::Compare(column(31, "flag"), plan::CompareOp::kEq, testing::BigInt(1))}});
    const auto join = node(
        plan::JoinNode{.kind = plan::JoinKind::kInner,
                       .left = group,
                       .right = dimension,
                       .keys = {plan::JoinKey{.left = column(20, "k"), .right = column(30, "dk")}},
                       .build = plan::BuildSide::kRight});
    const auto count = node(
        plan::AggregateNode{.input = join,
                            .aggregates = {plan::AggregateCall{.kind = plan::AggKind::kCountStar,
                                                               .id = plan::ColumnId{40}}}});
    return ExecutePlan(plan::ResolvePositions(plan::LogicalPlan{
        .root = count,
        .output = {plan::OutputColumn{
            .name = "count", .type = plan::LogicalType::kBigInt, .id = plan::ColumnId{40}}}}));
  };
  auto control = query(scan(1), 1);
  ASSERT_TRUE(control.ok()) << control.status().ToString();
  EXPECT_GT(control->dropped, 0) << "over one scan, the hand-built ids carry the offer";

  auto run = query(node(plan::UnionAllNode{.inputs = {scan(1), scan(3)},
                                           .columns = {{column(1, "k"), column(2, "v")},
                                                       {column(3, "k"), column(4, "v")}},
                                           .ids = {plan::ColumnId{5}, plan::ColumnId{6}}}),
                   5);
  ASSERT_TRUE(run.ok()) << run.status().ToString();
  EXPECT_EQ(run->dropped, 0);
  for (const std::string& scan_detail : run->scans) {
    EXPECT_EQ(scan_detail.find("candidate on"), std::string::npos)
        << "nothing should reach this scan: " << scan_detail;
  }
  ASSERT_NE(run->rows, nullptr);
  ASSERT_NE(control->rows, nullptr);
  EXPECT_EQ(testing::SingleInt64(*run->rows), 2) << "the groups of k = 0 and 1 pass the flag";
  EXPECT_EQ(testing::SingleInt64(*control->rows), 2);
}

// The condition the whole rewrite rests on: the filter may only be applied to a column the
// aggregate **groups by**, because then it drops whole groups. Here the join reads the aggregate's
// *value* instead, so the key is not among its grouping keys and nothing may be attached -- on any
// other column the filter would drop rows inside surviving groups and corrupt their sums.
TEST_F(AggregateFilterTest, RefusesAKeyTheAggregateDoesNotGroupBy) {
  const auto facts = Facts();
  facts->set_claimed_rows(20'000'000);
  auto run = Execute(
      "SELECT COUNT(*) FROM (SELECT k, SUM(v) AS s FROM f GROUP BY k) AS g, d "
      "WHERE g.s = d.dk AND d.flag = 1",
      facts, Dimension());
  ASSERT_TRUE(run.ok()) << run.status().ToString();
  EXPECT_EQ(run->dropped, 0) << "a join on the aggregate's value must reach nothing below it";
  ASSERT_NE(run->rows, nullptr);

  auto control = Execute(
      "SELECT COUNT(*) FROM (SELECT k, SUM(v) AS s FROM f GROUP BY k) AS g, d "
      "WHERE g.s = d.dk AND d.flag = 1",
      Facts(), Dimension());
  ASSERT_TRUE(control.ok()) << control.status().ToString();
  EXPECT_TRUE(run->rows->Equals(*control->rows)) << "and the sums are the sums";
}

// The refusal above, now that a Filter no longer hides it. Before the carry, a Filter between the
// join and the aggregate stopped every offer, so this combination never reached the check that the
// key must be one the aggregate groups by; it does now, and it must still refuse. On the
// aggregate's value the filter would drop rows inside surviving groups and corrupt their sums,
// which the Filter in between does nothing to make safe.
TEST_F(AggregateFilterTest, RefusesAKeyItDoesNotGroupByThroughAFilterToo) {
  constexpr std::string_view kQuery =
      "SELECT COUNT(*) FROM (SELECT k, SUM(v) AS s FROM f WHERE v >= v GROUP BY k) AS g, d "
      "WHERE g.s = d.dk AND d.flag = 1";
  const auto facts = Facts();
  facts->set_claimed_rows(20'000'000);
  auto run = Execute(kQuery, facts, Dimension());
  ASSERT_TRUE(run.ok()) << run.status().ToString();
  EXPECT_EQ(run->dropped, 0) << "a join on the aggregate's value must reach nothing below it";

  auto control = Execute(kQuery, Facts(), Dimension());
  ASSERT_TRUE(control.ok()) << control.status().ToString();
  ASSERT_NE(run->rows, nullptr);
  ASSERT_NE(control->rows, nullptr);
  EXPECT_TRUE(run->rows->Equals(*control->rows)) << "and the sums are the sums";
}

// A join that emits an unmatched probe row keeps every one of them, so dropping rows from the
// aggregate's input would drop rows from the answer. D1's rule, applied one level further down.
TEST_F(AggregateFilterTest, RefusesAJoinThatKeepsUnmatchedRows) {
  const auto facts = Facts();
  facts->set_claimed_rows(20'000'000);
  auto run = Execute(
      "SELECT COUNT(*) FROM (SELECT k, SUM(v) AS s FROM f GROUP BY k) AS g "
      "LEFT JOIN d ON g.k = d.dk AND d.flag = 1",
      facts, Dimension());
  ASSERT_TRUE(run.ok()) << run.status().ToString();
  EXPECT_EQ(run->dropped, 0) << "a left join keeps its unmatched rows, so none may be dropped";
}

// Nothing to carry, nothing carried: no join over the aggregate at all.
TEST_F(AggregateFilterTest, AttachesNothingWithoutAJoinAbove) {
  const auto facts = Facts();
  facts->set_claimed_rows(20'000'000);
  auto run = Execute("SELECT k, SUM(v) AS s FROM f GROUP BY k", facts, Dimension());
  ASSERT_TRUE(run.ok()) << run.status().ToString();
  EXPECT_EQ(run->dropped, 0);
}

}  // namespace
}  // namespace antb1::exec
