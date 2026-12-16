// Hash joins over the star schema's Parquet files (label integration, one thread). The plans are
// built by hand and run through exec::BuildPhysicalPlan, so they reach shapes and kinds no bound
// query makes: the binder casts a key whose sides differ in type, while these check that exec
// rejects a hand-built plan whose key types differ. Inner joins: dense keys (the direct layout),
// repeated and NULL keys, a two-column key, VARCHAR keys, the empty dimension, a self-join, a chain
// of two joins, and part pruning and filter pushdown on both sides; their rows are checked against
// a nested-loop join of plain scans, in order, and their counts against DuckDB's for the same joins
// of the same files, which pending J2b records of tests/slt/cases/joins/ hold too (inner.slt, and
// names.slt for trips with zones). Semi, anti, null-aware anti and one-row joins: their counts
// against DuckDB's for the subqueries that pending J5 and U2 records of tests/slt/cases/subqueries/
// hold (in.slt, exists.slt and scalar.slt). Left joins, and semi and anti joins with residuals:
// their counts against DuckDB's for the records of tests/slt/cases/joins/left.slt and the pending
// U2 records of exists.slt. The counts depend on the fixtures (tools/fixturegen/star.h): after a
// change of the fixture digest (tests/harness), `pixi run slt-complete` rewrites those records from
// DuckDB, and the counts here follow them. The join search tests run hand-built and reordered
// plans on in-memory inputs to check padding, marks and duplicate counts.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/api.h>
#include <arrow/compute/initialize.h>
#include <gtest/gtest.h>

#include "antb1/common/int128.h"
#include "antb1/exec/operator.h"
#include "antb1/exec/physical_planner.h"
#include "antb1/exec/profile.h"
#include "antb1/io/parquet_table.h"
#include "antb1/plan/binder.h"
#include "antb1/plan/catalog.h"
#include "antb1/plan/join_kind.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/sql_status.h"
#include "antb1/plan/types.h"
#include "antb1/sql/parser.h"

// Exercise the planner's private search and in-memory table fixture through
// the public executor API before the search is available through SQL.
#include "../../src/plan/directed_join_search.h"
#include "../../src/plan/tests/plan_test_util.h"
#include "integration_util.h"

namespace antb1::integration {
namespace {

using Rows = std::vector<std::vector<std::string>>;

class JoinTest : public ::testing::Test {
 protected:
  // The operators call Arrow compute kernels (engine::Session::Make initializes them otherwise).
  static void SetUpTestSuite() { ASSERT_TRUE(arrow::compute::Initialize().ok()); }
};

// The table's rows, each cell as text: "null" for NULL, a VARCHAR in quotes, anything else as Arrow
// prints its scalar.
Rows RowsOf(const arrow::Table& table) {
  Rows rows(static_cast<std::size_t>(table.num_rows()));
  for (int c = 0; c < table.num_columns(); ++c) {
    for (int64_t r = 0; r < table.num_rows(); ++r) {
      auto scalar = table.column(c)->GetScalar(r);
      EXPECT_TRUE(scalar.ok()) << scalar.status().ToString();
      std::string cell = "null";
      if ((*scalar)->is_valid) {
        cell = (*scalar)->type->id() == arrow::Type::BINARY
                   ? "'" + static_cast<const arrow::BinaryScalar&>(**scalar).value->ToString() + "'"
                   : (*scalar)->ToString();
      }
      rows[static_cast<std::size_t>(r)].push_back(std::move(cell));
    }
  }
  return rows;
}

// The inner join of `probe` and `build` on these key cells (equal, NULL never matching): every
// probe row in order, each with its matches in build order, its cells first.
Rows ReferenceJoin(const Rows& probe, const Rows& build, const std::vector<std::size_t>& probe_keys,
                   const std::vector<std::size_t>& build_keys) {
  Rows out;
  for (const std::vector<std::string>& p : probe) {
    for (const std::vector<std::string>& b : build) {
      bool match = true;
      for (std::size_t k = 0; k < probe_keys.size() && match; ++k) {
        const std::string& x = p[probe_keys[k]];
        match = x != "null" && x == b[build_keys[k]];
      }
      if (match) {
        std::vector<std::string> row = p;
        row.insert(row.end(), b.begin(), b.end());
        out.push_back(std::move(row));
      }
    }
  }
  return out;
}

// Some columns of a star table (star/<name>.parquet), by name, as a Scan reads them.
struct Side {
  Side(std::string table_name, std::vector<std::string> column_names)
      : name(std::move(table_name)), columns(std::move(column_names)) {
    auto opened = io::ParquetTable::Open({Fixture("star/" + name + ".parquet")});
    EXPECT_TRUE(opened.ok()) << name << ": " << opened.status().ToString();
    if (opened.ok()) {
      table = *opened;
    }
  }

  [[nodiscard]] std::vector<int> Fields() const {
    std::vector<int> fields;
    for (const std::string& column : columns) {
      fields.push_back(table->schema()->GetFieldIndex(column));
      EXPECT_GE(fields.back(), 0) << name << "." << column;
    }
    return fields;
  }

  [[nodiscard]] plan::LogicalNodePtr Scan() const {
    return std::make_shared<const plan::LogicalNode>(
        plan::ScanNode{.table = table, .table_name = name, .fields = Fields()});
  }

  // Column `column` of the scan, at `offset` in a join's output.
  [[nodiscard]] plan::BoundColumn Column(const std::string& column, int offset = 0) const {
    const auto at = std::ranges::find(columns, column);
    EXPECT_NE(at, columns.end()) << name << "." << column;
    const int index = static_cast<int>(at - columns.begin());
    auto type =
        plan::FromArrow(*table->schema()->field(Fields()[static_cast<std::size_t>(index)])->type());
    EXPECT_TRUE(type.ok()) << type.status().ToString();
    return plan::BoundColumn{.index = offset + index, .name = column, .type = *type};
  }

  // The rows of a plain scan of the columns.
  [[nodiscard]] Rows Read() const {
    auto reader = table->Scan(Fields(), 1024);
    EXPECT_TRUE(reader.ok()) << reader.status().ToString();
    auto read = (*reader)->ToTable();
    EXPECT_TRUE(read.ok()) << read.status().ToString();
    return RowsOf(**read);
  }

  std::string name;
  std::vector<std::string> columns;
  std::shared_ptr<io::ParquetTable> table;
};

plan::LogicalNodePtr Node(plan::LogicalNode node) {
  return std::make_shared<const plan::LogicalNode>(std::move(node));
}

// The join of `kind` of `probe` (left) and `build` (right) where probe_keys[k] equals
// build_keys[k] (no keys for a one-row join).
plan::LogicalNodePtr JoinOf(plan::JoinKind kind, plan::LogicalNodePtr probe,
                            plan::LogicalNodePtr build,
                            const std::vector<plan::BoundColumn>& probe_keys,
                            const std::vector<plan::BoundColumn>& build_keys) {
  plan::JoinNode join{.kind = kind,
                      .left = std::move(probe),
                      .right = std::move(build),
                      .keys = {},
                      .residual = {},
                      .build = plan::BuildSide::kRight,
                      .span = {}};
  for (std::size_t k = 0; k < probe_keys.size(); ++k) {
    join.keys.push_back(plan::JoinKey{.left = probe_keys[k], .right = build_keys[k]});
  }
  return Node(std::move(join));
}

// The inner join of `probe` (left) and `build` (right) where probe_keys[k] equals build_keys[k].
plan::LogicalNodePtr JoinOf(plan::LogicalNodePtr probe, plan::LogicalNodePtr build,
                            const std::vector<plan::BoundColumn>& probe_keys,
                            const std::vector<plan::BoundColumn>& build_keys) {
  return JoinOf(plan::JoinKind::kInner, std::move(probe), std::move(build), probe_keys, build_keys);
}

// `column` <op> `value`, a predicate the scan can apply (an INTEGER column, as the binder folds
// a literal into the column's type).
plan::Predicate Compare(const plan::BoundColumn& column, plan::CompareOp op, int64_t value) {
  return plan::Predicate{.kind = plan::Predicate::Kind::kCompare,
                         .column = column,
                         .op = op,
                         .constant = plan::Constant{.type = column.type, .value = Int128{value}},
                         .span = {}};
}

// The rows of the plan of `root` (`width` columns), on one thread, profiled into `profile`.
arrow::Result<Rows> RunPlan(const plan::LogicalNodePtr& root, std::size_t width,
                            exec::ProfileNode* profile = nullptr) {
  plan::LogicalPlan plan{.root = root, .output = {}};
  for (std::size_t i = 0; i < width; ++i) {
    plan.output.push_back({.name = "c" + std::to_string(i), .type = plan::LogicalType::kBigInt});
  }
  ARROW_ASSIGN_OR_RAISE(std::unique_ptr<exec::Operator> op, exec::BuildPhysicalPlan(plan, profile));
  exec::ExecContext ctx;
  ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Table> table, exec::Drain(*op, ctx));
  return RowsOf(*table);
}

// trips joins zones on tr_pickup = zn_id: zones' ids are 1..40, unique and dense, so the build
// has the direct layout; pickups 41 to 43 match no zone.
TEST_F(JoinTest, DenseKeysUseTheDirectLayout) {
  const Side trips("trips", {"tr_row", "tr_pickup"});
  const Side zones("zones", {"zn_id", "label"});
  exec::ProfileNode profile;
  auto rows = RunPlan(
      JoinOf(trips.Scan(), zones.Scan(), {trips.Column("tr_pickup")}, {zones.Column("zn_id")}), 4,
      &profile);
  ASSERT_TRUE(rows.ok()) << rows.status().ToString();
  EXPECT_EQ(rows->size(), 2793U);  // DuckDB
  EXPECT_EQ(*rows, ReferenceJoin(trips.Read(), zones.Read(), {1}, {0}));
  ASSERT_EQ(profile.children().size(), 2U);
  const exec::ProfileNode& build = *profile.children()[1];
  EXPECT_EQ(build.name(), "HashBuild");
  EXPECT_EQ(MetricOf(build, "direct"), 1);
  EXPECT_EQ(MetricOf(build, "unique"), 1);
  EXPECT_EQ(build.rows(), 40);
}

// trips joins riders on tr_rider = rd_id: 8 rider ids repeat (two matches each) and 8 are missing,
// some riders' ids lie beyond the riders, and some trips have no rider (NULL never matches). The
// matches of each trip come in the riders' order.
TEST_F(JoinTest, RepeatedAndNullKeys) {
  const Side trips("trips", {"tr_row", "tr_rider"});
  const Side riders("riders", {"rd_id", "rd_tier"});
  exec::ProfileNode profile;
  auto rows = RunPlan(
      JoinOf(trips.Scan(), riders.Scan(), {trips.Column("tr_rider")}, {riders.Column("rd_id")}), 4,
      &profile);
  ASSERT_TRUE(rows.ok()) << rows.status().ToString();
  EXPECT_EQ(rows->size(), 2841U);  // DuckDB
  EXPECT_EQ(*rows, ReferenceJoin(trips.Read(), riders.Read(), {1}, {0}));
  EXPECT_EQ(MetricOf(*profile.children()[1], "unique"), 0);
}

// trips joins shifts on (tr_driver, tr_day) = (sh_driver, sh_day): an INTEGER and a DATE key,
// either of them NULL in some rows; two shifts repeat a pair.
TEST_F(JoinTest, TwoColumnKey) {
  const Side trips("trips", {"tr_row", "tr_driver", "tr_day"});
  const Side shifts("shifts", {"sh_driver", "sh_day", "sh_hours"});
  auto rows = RunPlan(
      JoinOf(trips.Scan(), shifts.Scan(), {trips.Column("tr_driver"), trips.Column("tr_day")},
             {shifts.Column("sh_driver"), shifts.Column("sh_day")}),
      6);
  ASSERT_TRUE(rows.ok()) << rows.status().ToString();
  EXPECT_EQ(rows->size(), 447U);  // DuckDB
  EXPECT_EQ(*rows, ReferenceJoin(trips.Read(), shifts.Read(), {1, 2}, {0, 1}));
}

// trips joins tariffs on tr_tariff = tf_code: VARCHAR keys compared by their bytes ('' is a
// value, 'XL ' is not 'XL', Std is not STD), NULL on both sides.
TEST_F(JoinTest, VarcharKeys) {
  const Side trips("trips", {"tr_row", "tr_tariff"});
  const Side tariffs("tariffs", {"tf_code", "tf_label"});
  auto rows = RunPlan(JoinOf(trips.Scan(), tariffs.Scan(), {trips.Column("tr_tariff")},
                             {tariffs.Column("tf_code")}),
                      4);
  ASSERT_TRUE(rows.ok()) << rows.status().ToString();
  EXPECT_EQ(rows->size(), 2274U);  // DuckDB
  EXPECT_EQ(*rows, ReferenceJoin(trips.Read(), tariffs.Read(), {1}, {0}));
}

// trips joins the empty promos: the build holds no row, so the probe never opens its scans and
// reads no row of trips.
TEST_F(JoinTest, EmptyDimensionReadsNoProbeRows) {
  const Side trips("trips", {"tr_row", "tr_promo"});
  const Side promos("promos", {"pm_id", "pm_code"});
  exec::ProfileNode profile;
  auto rows = RunPlan(
      JoinOf(trips.Scan(), promos.Scan(), {trips.Column("tr_promo")}, {promos.Column("pm_id")}), 4,
      &profile);
  ASSERT_TRUE(rows.ok()) << rows.status().ToString();
  EXPECT_TRUE(rows->empty());  // DuckDB: 0 rows
  ASSERT_EQ(profile.children().size(), 2U);
  const exec::ProfileNode& probe = *profile.children()[0];
  EXPECT_EQ(probe.name(), "HashJoin");
  ASSERT_EQ(probe.children().size(), 1U);
  const exec::ProfileNode& scan = *probe.children()[0];
  EXPECT_EQ(scan.name(), "Scan");
  EXPECT_EQ(scan.rows(), 0);
  EXPECT_EQ(scan.instances(), 0);
  EXPECT_EQ(profile.children()[1]->rows(), 0);
}

// zones joins itself on zn_parent = zn_id (a self-reference): two scans of the same table, each
// with its own parts.
TEST_F(JoinTest, SelfJoin) {
  const Side children("zones", {"zn_id", "zn_parent"});
  const Side parents("zones", {"zn_id", "label"});
  auto rows = RunPlan(JoinOf(children.Scan(), parents.Scan(), {children.Column("zn_parent")},
                             {parents.Column("zn_id")}),
                      4);
  ASSERT_TRUE(rows.ok()) << rows.status().ToString();
  EXPECT_EQ(rows->size(), 34U);  // DuckDB
  EXPECT_EQ(*rows, ReferenceJoin(children.Read(), parents.Read(), {1}, {0}));
}

// trips joins zones on tr_pickup = zn_id, then cities on zn_city = ct_id (SMALLINT keys): two
// probes in one pipeline over trips' parts, cities' build prepared first.
TEST_F(JoinTest, ChainOfTwoJoins) {
  const Side trips("trips", {"tr_row", "tr_pickup"});
  const Side zones("zones", {"zn_id", "zn_city"});
  const Side cities("cities", {"ct_id", "ct_pop"});
  exec::ProfileNode profile;
  auto rows = RunPlan(JoinOf(JoinOf(trips.Scan(), zones.Scan(), {trips.Column("tr_pickup")},
                                    {zones.Column("zn_id")}),
                             cities.Scan(), {zones.Column("zn_city", 2)}, {cities.Column("ct_id")}),
                      6, &profile);
  ASSERT_TRUE(rows.ok()) << rows.status().ToString();
  EXPECT_EQ(rows->size(), 2655U);  // DuckDB
  EXPECT_EQ(*rows, ReferenceJoin(ReferenceJoin(trips.Read(), zones.Read(), {1}, {0}), cities.Read(),
                                 {3}, {0}));
  ASSERT_EQ(profile.children().size(), 3U);
  EXPECT_EQ(profile.children()[1]->rows(), 6);   // cities
  EXPECT_EQ(profile.children()[2]->rows(), 40);  // zones
}

// trips with tr_row >= 2400 joins zones with zn_id <= 10: each side's scan skips the 2 row groups
// its predicate rules out (trips' groups of 1200 rows, zones' of 16) and applies it while it reads.
TEST_F(JoinTest, PruningAndPushdownOnBothSides) {
  const Side trips("trips", {"tr_row", "tr_pickup"});
  const Side zones("zones", {"zn_id", "label"});
  const auto late_trips = Node(plan::FilterNode{
      .input = trips.Scan(),
      .predicates = {Compare(trips.Column("tr_row"), plan::CompareOp::kGe, 2400)}});
  const auto first_zones = Node(
      plan::FilterNode{.input = zones.Scan(),
                       .predicates = {Compare(zones.Column("zn_id"), plan::CompareOp::kLe, 10)}});
  exec::ProfileNode profile;
  auto rows =
      RunPlan(JoinOf(late_trips, first_zones, {trips.Column("tr_pickup")}, {zones.Column("zn_id")}),
              4, &profile);
  ASSERT_TRUE(rows.ok()) << rows.status().ToString();
  EXPECT_EQ(rows->size(), 140U);  // DuckDB
  Rows probe;
  for (const std::vector<std::string>& row : trips.Read()) {
    if (std::stoll(row[0]) >= 2400) {
      probe.push_back(row);
    }
  }
  Rows build;
  for (const std::vector<std::string>& row : zones.Read()) {
    if (std::stoll(row[0]) <= 10) {
      build.push_back(row);
    }
  }
  EXPECT_EQ(*rows, ReferenceJoin(probe, build, {1}, {0}));
  ASSERT_EQ(profile.children().size(), 2U);
  EXPECT_EQ(MetricOf(profile, "skipped"), 2);
  EXPECT_EQ(MetricOf(*profile.children()[1], "skipped"), 2);
  for (const exec::ProfileNode* side : profile.children()) {
    const exec::ProfileNode& filter = *side->children()[0];
    ASSERT_EQ(filter.name(), "Filter");
    const std::string detail = filter.children()[0]->detail();
    // Besides its pushed predicate, the probe's scan carries what ADR 0029's part test could do
    // with this join's keys, which is what `explain --physical` reports; the build's own pipeline
    // has no join above it and so has no candidate to name.
    const bool probes = detail.starts_with("Scan table=trips ");
    EXPECT_TRUE(detail.ends_with(probes ? ", 1 pushed predicate, key filter candidate on tr_pickup"
                                        : ", 1 pushed predicate"))
        << detail;
  }
}

// Semi, anti, null-aware anti and one-row joins of trips: each count is DuckDB's for the same IN,
// NOT IN, [NOT] EXISTS or scalar subquery, which a pending J5 or U2 record of
// tests/slt/cases/subqueries/ holds (the record's line in each case). A semi join over the empty
// promos never reads trips; every other join reads all of it, a null-aware anti join over a set
// with a NULL too, although it keeps no row (as DuckDB reads it). The comparison of a scalar
// subquery is a Filter above its one-row join. INTEGER drivers meet BIGINT ids through a Compute of
// tr_driver + 0 as BIGINT, as J5's cast of the keys to their common type will.
TEST_F(JoinTest, SemiAntiAndOneRowJoinsCountAsDuckDB) {
  const Side trips("trips", {"tr_row", "tr_rider", "tr_driver", "tr_pickup", "tr_day", "tr_tariff",
                             "tr_promo", "tr_fare"});
  const Side riders("riders", {"rd_id"});
  const Side tariffs("tariffs", {"tf_row", "tf_code"});
  const Side promos("promos", {"pm_id", "pm_discount"});
  const Side zones("zones", {"zn_id"});
  const Side shifts("shifts", {"sh_driver", "sh_day", "sh_hours"});
  const Side drivers("drivers", {"dv_id"});
  const std::size_t width = trips.columns.size();
  const auto bigint = plan::LogicalType::kBigInt;
  // trips, then tr_driver + 0 as BIGINT (e0).
  const plan::BoundColumn driver = trips.Column("tr_driver");
  const auto e0 =
      std::make_shared<const plan::Expr>(
          plan::Expr{
              .node =
                  plan::ArithExpr{
                      .op = plan::ArithOp::kAdd,
                      .left = std::make_shared<const plan::Expr>(plan::Expr{
                          .node = plan::ColumnExpr{.index = driver.index}, .type = driver.type}),
                      .right = std::make_shared<const plan::Expr>(plan::Expr{
                          .node = plan::ConstantExpr{.value = plan::Constant{.type = bigint,
                                                                             .value = Int128{0}}},
                          .type = bigint})},
              .type = bigint,
              .name = "e0"});
  const auto widened = Node(plan::ComputeNode{.input = trips.Scan(), .exprs = {e0}});
  const plan::BoundColumn widened_driver{
      .index = static_cast<int>(width), .name = "e0", .type = bigint};
  const auto filtered = [](const plan::LogicalNodePtr& input, plan::Predicate predicate) {
    return Node(plan::FilterNode{.input = input, .predicates = {std::move(predicate)}});
  };
  // trips, then the one row of `call` over `input`, with `compare` above it.
  const auto scalar = [&](const plan::LogicalNodePtr& input, const plan::AggregateCall& call,
                          const std::function<plan::Predicate(const plan::BoundColumn&)>& compare) {
    const plan::BoundColumn value{.index = static_cast<int>(width), .name = "v", .type = call.type};
    return filtered(JoinOf(plan::JoinKind::kOneRow, trips.Scan(),
                           Node(plan::AggregateNode{.input = input, .aggregates = {call}}), {}, {}),
                    compare(value));
  };
  const auto fare = [&](plan::CompareOp op) {
    return [&, op](const plan::BoundColumn& value) {
      return plan::Predicate{.kind = plan::Predicate::Kind::kCompareColumns,
                             .column = trips.Column("tr_fare"),
                             .other = value,
                             .op = op};
    };
  };
  struct Case {
    std::string record;
    plan::LogicalNodePtr root;
    std::size_t width = 0;
    int64_t rows = 0;
    std::optional<std::pair<std::size_t, int64_t>> non_null;  // a column's non-NULL cells
    bool reads_probe = true;
  };
  const std::vector<Case> cases = {
      {.record = "in.slt:117",
       .root = JoinOf(plan::JoinKind::kSemi, trips.Scan(), riders.Scan(),
                      {trips.Column("tr_rider")}, {riders.Column("rd_id")}),
       .width = width,
       .rows = 2745},
      {.record = "in.slt:36",
       .root = JoinOf(plan::JoinKind::kSemi, trips.Scan(), tariffs.Scan(),
                      {trips.Column("tr_tariff")}, {tariffs.Column("tf_code")}),
       .width = width,
       .rows = 2274},
      {.record = "in.slt:101",
       .root = JoinOf(plan::JoinKind::kSemi, trips.Scan(), promos.Scan(),
                      {trips.Column("tr_promo")}, {promos.Column("pm_id")}),
       .width = width,
       .rows = 0,
       .reads_probe = false},
      {.record = "in.slt:43",
       .root = JoinOf(plan::JoinKind::kNullAwareAnti, trips.Scan(), tariffs.Scan(),
                      {trips.Column("tr_tariff")}, {tariffs.Column("tf_code")}),
       .width = width,
       .rows = 0},
      {.record = "in.slt:62",
       .root = JoinOf(
           plan::JoinKind::kNullAwareAnti, trips.Scan(),
           filtered(tariffs.Scan(), Compare(tariffs.Column("tf_row"), plan::CompareOp::kNe, 7)),
           {trips.Column("tr_tariff")}, {tariffs.Column("tf_code")}),
       .width = width,
       .rows = 284 + 284,
       .non_null = std::pair(std::size_t{5}, 284 + 284)},
      {.record = "in.slt:83",
       .root = JoinOf(plan::JoinKind::kNullAwareAnti, trips.Scan(), promos.Scan(),
                      {trips.Column("tr_promo")}, {promos.Column("pm_id")}),
       .width = width,
       .rows = 3000},
      {.record = "in.slt:108",
       .root = JoinOf(plan::JoinKind::kNullAwareAnti, trips.Scan(), zones.Scan(),
                      {trips.Column("tr_pickup")}, {zones.Column("zn_id")}),
       .width = width,
       .rows = int64_t{69} * 3},
      {.record = "exists.slt:103",
       .root = JoinOf(plan::JoinKind::kAnti, trips.Scan(), tariffs.Scan(),
                      {trips.Column("tr_tariff")}, {tariffs.Column("tf_code")}),
       .width = width,
       .rows = 726},
      {.record = "exists.slt:96",
       .root = JoinOf(plan::JoinKind::kAnti, trips.Scan(), promos.Scan(),
                      {trips.Column("tr_promo")}, {promos.Column("pm_id")}),
       .width = width,
       .rows = 3000},
      {.record = "exists.slt:77",
       .root = JoinOf(plan::JoinKind::kSemi, trips.Scan(), shifts.Scan(),
                      {driver, trips.Column("tr_day")},
                      {shifts.Column("sh_driver"), shifts.Column("sh_day")}),
       .width = width,
       .rows = 445},
      {.record = "exists.slt:83",
       .root = JoinOf(plan::JoinKind::kAnti, trips.Scan(), shifts.Scan(),
                      {driver, trips.Column("tr_day")},
                      {shifts.Column("sh_driver"), shifts.Column("sh_day")}),
       .width = width,
       .rows = 2555},
      {.record = "scalar.slt:29",
       .root = scalar(promos.Scan(),
                      {.kind = plan::AggKind::kMax,
                       .arg = promos.Column("pm_discount"),
                       .type = promos.Column("pm_discount").type},
                      fare(plan::CompareOp::kGt)),
       .width = width + 1,
       .rows = 0},
      {.record = "scalar.slt:35",
       .root = scalar(
           promos.Scan(), {.kind = plan::AggKind::kCountStar, .arg = {}, .type = bigint},
           [&](const plan::BoundColumn& value) { return Compare(value, plan::CompareOp::kEq, 0); }),
       .width = width + 1,
       .rows = 3000},
      {.record = "scalar.slt:55",
       .root = scalar(
           filtered(shifts.Scan(), Compare(shifts.Column("sh_hours"), plan::CompareOp::kGt, 1000)),
           {.kind = plan::AggKind::kSum,
            .arg = shifts.Column("sh_hours"),
            .type = plan::LogicalType::Decimal(38, 1)},
           fare(plan::CompareOp::kLt)),
       .width = width + 1,
       .rows = 0},
      {.record = "in.slt:55",
       .root = JoinOf(plan::JoinKind::kNullAwareAnti, widened, drivers.Scan(), {widened_driver},
                      {drivers.Column("dv_id")}),
       .width = width + 1,
       .rows = 0},
      {.record = "in.slt:70",
       .root = JoinOf(
           plan::JoinKind::kNullAwareAnti, widened,
           filtered(drivers.Scan(), Compare(drivers.Column("dv_id"), plan::CompareOp::kGt, 0)),
           {widened_driver}, {drivers.Column("dv_id")}),
       .width = width + 1,
       .rows = 319,
       .non_null = std::pair(std::size_t{2}, 319)},
      {.record = "in.slt:95",
       .root = JoinOf(plan::JoinKind::kNullAwareAnti, widened,
                      filtered(drivers.Scan(),
                               Compare(drivers.Column("dv_id"), plan::CompareOp::kGt, 9000000000)),
                      {widened_driver}, {drivers.Column("dv_id")}),
       .width = width + 1,
       .rows = 3000},
      {.record = "in.slt:131",
       .root = JoinOf(plan::JoinKind::kSemi, widened, drivers.Scan(), {widened_driver},
                      {drivers.Column("dv_id")}),
       .width = width + 1,
       .rows = 2577},
  };
  for (const Case& c : cases) {
    SCOPED_TRACE(c.record);
    exec::ProfileNode profile;
    auto rows = RunPlan(c.root, c.width, &profile);
    ASSERT_TRUE(rows.ok()) << rows.status().ToString();
    EXPECT_EQ(static_cast<int64_t>(rows->size()), c.rows);
    if (c.non_null.has_value()) {
      const auto [column, count] = *c.non_null;
      EXPECT_EQ(
          std::ranges::count_if(
              *rows, [&](const std::vector<std::string>& row) { return row[column] != "null"; }),
          count);
    }
    const exec::ProfileNode* probe = FindNode(profile, "HashJoin");
    ASSERT_NE(probe, nullptr);
    ASSERT_EQ(probe->children().size(), 1U);
    EXPECT_EQ(probe->children()[0]->instances() > 0, c.reads_probe);
  }
}

// Left joins, and semi and anti joins with residuals, of trips: each aggregate row is DuckDB's for
// the same LEFT JOIN or [NOT] EXISTS, which a record of left.slt or a pending U2 record of
// exists.slt holds (the record's line in each case). An ON conjunct on the right input only is a
// Filter below the join; any other ON conjunct is a residual, also one on trips only (a trip that
// fails it is padded, not dropped). INTEGER drivers meet BIGINT ids through a Compute of
// tr_driver + 0 as BIGINT, as J5's cast of the keys to their common type will.
TEST_F(JoinTest, LeftJoinsAndResidualsCountAsDuckDB) {
  const Side trips(
      "trips", {"tr_row", "tr_driver", "tr_pickup", "tr_day", "tr_tariff", "tr_promo", "tr_fare"});
  const Side shifts("shifts", {"sh_row", "sh_driver", "sh_day", "sh_hours"});
  const Side drivers("drivers", {"dv_id"});
  const Side zones("zones", {"zn_id", "zn_city", "zn_radius"});
  const Side cities("cities", {"ct_id"});
  const Side promos("promos", {"pm_id", "pm_discount"});
  const int width = static_cast<int>(trips.columns.size());
  const auto bigint = plan::LogicalType::kBigInt;
  const auto column = [](const plan::BoundColumn& bound, int offset = 0) {
    return std::make_shared<const plan::Expr>(
        plan::Expr{.node = plan::ColumnExpr{.index = bound.index + offset}, .type = bound.type});
  };
  // trips, then tr_driver + 0 as BIGINT (e0).
  const auto e0 = std::make_shared<const plan::Expr>(plan::Expr{
      .node =
          plan::ArithExpr{
              .op = plan::ArithOp::kAdd,
              .left = column(trips.Column("tr_driver")),
              .right = std::make_shared<const plan::Expr>(plan::Expr{
                  .node = plan::ConstantExpr{.value = plan::Constant{.type = bigint,
                                                                     .value = Int128{0}}},
                  .type = bigint})},
      .type = bigint,
      .name = "e0"});
  const auto widened = Node(plan::ComputeNode{.input = trips.Scan(), .exprs = {e0}});
  const plan::BoundColumn widened_driver{.index = width, .name = "e0", .type = bigint};
  // sh_day < tr_day over a pair of trips and shifts.
  const plan::BoundColumn sh_day = shifts.Column("sh_day");
  const plan::ExprPtr earlier =
      std::make_shared<const plan::Expr>(
          plan::Expr{
              .node =
                  plan::PredicateExpr{
                      .predicate = plan::Predicate{.kind = plan::Predicate::Kind::kCompareColumns,
                                                   .column = plan::BoundColumn{.index = 0,
                                                                               .name = "sh_day",
                                                                               .type = sh_day.type},
                                                   .other = plan::BoundColumn{.index = 1,
                                                                              .name = "tr_day",
                                                                              .type = sh_day.type},
                                                   .op = plan::CompareOp::kLt},
                      .operands = {column(sh_day, width), column(trips.Column("tr_day"))}},
              .type = plan::LogicalType::kBoolean});
  // tr_fare > 20 (DECIMAL(9,2): 2000 unscaled) over trips' columns.
  const plan::BoundColumn fare = trips.Column("tr_fare");
  const plan::ExprPtr expensive = std::make_shared<const plan::Expr>(plan::Expr{
      .node = plan::PredicateExpr{.predicate = Compare(
                                      plan::BoundColumn{
                                          .index = 0, .name = "tr_fare", .type = fare.type},
                                      plan::CompareOp::kGt, 2000),
                                  .operands = {column(fare)}},
      .type = plan::LogicalType::kBoolean});
  const auto join_of = [](plan::JoinKind kind, const plan::LogicalNodePtr& probe,
                          const plan::LogicalNodePtr& build,
                          const std::vector<plan::BoundColumn>& probe_keys,
                          const std::vector<plan::BoundColumn>& build_keys,
                          std::vector<plan::ExprPtr> residual = {}) {
    plan::JoinNode node =
        std::get<plan::JoinNode>(*JoinOf(kind, probe, build, probe_keys, build_keys));
    node.residual = std::move(residual);
    return Node(std::move(node));
  };
  // COUNT(*), then COUNT of each column of `counted`, then the SUM of `summed`, over `input`.
  const auto counts = [](const plan::LogicalNodePtr& input,
                         const std::vector<plan::BoundColumn>& counted,
                         std::optional<plan::BoundColumn> summed = std::nullopt) {
    std::vector<plan::AggregateCall> calls = {
        {.kind = plan::AggKind::kCountStar, .arg = {}, .type = plan::LogicalType::kBigInt}};
    for (const plan::BoundColumn& c : counted) {
      calls.push_back(
          {.kind = plan::AggKind::kCount, .arg = c, .type = plan::LogicalType::kBigInt});
    }
    if (summed.has_value()) {
      calls.push_back({.kind = plan::AggKind::kSum,
                       .arg = summed,
                       .type = plan::LogicalType::Decimal(38, summed->type.scale())});
    }
    return Node(plan::AggregateNode{.input = input, .aggregates = std::move(calls)});
  };
  const auto large = Node(plan::FilterNode{
      .input = zones.Scan(),
      .predicates = {plan::Predicate{
          .kind = plan::Predicate::Kind::kCompare,
          .column = zones.Column("zn_radius"),
          .op = plan::CompareOp::kGt,
          .constant = plan::Constant{.type = plan::LogicalType::kDouble, .value = 2.0}}}});
  struct Case {
    std::string record;
    plan::LogicalNodePtr root;
    std::vector<std::string> row;  // DuckDB's
  };
  const std::vector<Case> cases = {
      {.record = "exists.slt:44",
       .root = counts(join_of(plan::JoinKind::kSemi, trips.Scan(), shifts.Scan(),
                              {trips.Column("tr_driver")}, {shifts.Column("sh_driver")}, {earlier}),
                      {}),
       .row = {"2206"}},
      {.record = "exists.slt:50",
       .root = counts(join_of(plan::JoinKind::kAnti, trips.Scan(), shifts.Scan(),
                              {trips.Column("tr_driver")}, {shifts.Column("sh_driver")}, {earlier}),
                      {}),
       .row = {"794"}},
      {.record = "exists.slt:57",
       .root = counts(join_of(plan::JoinKind::kSemi, widened, drivers.Scan(), {widened_driver},
                              {drivers.Column("dv_id")}, {expensive}),
                      {fare}),
       .row = {"771", "771"}},
      {.record = "exists.slt:63",
       .root = counts(join_of(plan::JoinKind::kAnti, widened, drivers.Scan(), {widened_driver},
                              {drivers.Column("dv_id")}, {expensive}),
                      {fare}),
       .row = {"2229", "2132"}},
      {.record = "left.slt:30",
       .root = counts(join_of(plan::JoinKind::kLeft, trips.Scan(), large,
                              {trips.Column("tr_pickup")}, {zones.Column("zn_id")}),
                      {zones.Column("zn_id", width), zones.Column("zn_radius", width)}),
       .row = {"3000", "1047", "1047"}},
      {.record = "left.slt:43",
       .root = counts(join_of(plan::JoinKind::kLeft, widened, drivers.Scan(), {widened_driver},
                              {drivers.Column("dv_id")}, {expensive}),
                      {drivers.Column("dv_id", width + 1)}, fare),
       .row = {"3000", "771", "44992.50"}},
      {.record = "left.slt:57",
       .root = counts(join_of(plan::JoinKind::kLeft, trips.Scan(), promos.Scan(),
                              {trips.Column("tr_promo")}, {promos.Column("pm_id")}),
                      {promos.Column("pm_id", width)}, promos.Column("pm_discount", width)),
       .row = {"3000", "0", "null"}},
      {.record = "left.slt:77",
       .root = counts(join_of(plan::JoinKind::kLeft, trips.Scan(), shifts.Scan(),
                              {trips.Column("tr_driver"), trips.Column("tr_day")},
                              {shifts.Column("sh_driver"), shifts.Column("sh_day")}),
                      {shifts.Column("sh_row", width), shifts.Column("sh_hours", width)}),
       .row = {"3002", "447", "426"}},
      {.record = "left.slt:84",
       .root = counts(join_of(plan::JoinKind::kLeft, trips.Scan(), shifts.Scan(),
                              {trips.Column("tr_driver")}, {shifts.Column("sh_driver")}, {earlier}),
                      {shifts.Column("sh_row", width)}),
       .row = {"7579", "6785"}},
      {.record = "left.slt:138",
       .root = counts(
           join_of(plan::JoinKind::kLeft,
                   join_of(plan::JoinKind::kLeft, trips.Scan(), zones.Scan(),
                           {trips.Column("tr_pickup")}, {zones.Column("zn_id")}),
                   cities.Scan(), {zones.Column("zn_city", width)}, {cities.Column("ct_id")}),
           {zones.Column("zn_id", width), cities.Column("ct_id", width + 3)}),
       .row = {"3000", "2793", "2655"}},
  };
  for (const Case& c : cases) {
    SCOPED_TRACE(c.record);
    auto rows = RunPlan(c.root, c.row.size());
    ASSERT_TRUE(rows.ok()) << rows.status().ToString();
    EXPECT_EQ(*rows, Rows{c.row});
  }
}

// trips with tr_row < 10 left joins tariffs on tr_tariff = tf_code (left.slt:122): each trip with
// its tariff, or padded with NULLs of the tariff's types, VARCHAR and DECIMAL(5,3) (trip 3 has no
// tariff, and trip 6's 'std' matches none), against a nested-loop left join of plain scans.
TEST_F(JoinTest, LeftJoinPadsWithTypedNulls) {
  const Side trips("trips", {"tr_row", "tr_tariff"});
  const Side tariffs("tariffs", {"tf_code", "tf_rate", "tf_label"});
  const auto first = Node(
      plan::FilterNode{.input = trips.Scan(),
                       .predicates = {Compare(trips.Column("tr_row"), plan::CompareOp::kLt, 10)}});
  auto rows = RunPlan(JoinOf(plan::JoinKind::kLeft, first, tariffs.Scan(),
                             {trips.Column("tr_tariff")}, {tariffs.Column("tf_code")}),
                      5);
  ASSERT_TRUE(rows.ok()) << rows.status().ToString();
  Rows expected;
  for (const std::vector<std::string>& trip : trips.Read()) {
    if (std::stoll(trip[0]) >= 10) {
      continue;
    }
    Rows matches = ReferenceJoin({trip}, tariffs.Read(), {1}, {0});
    if (matches.empty()) {
      matches.push_back({trip[0], trip[1], "null", "null", "null"});
    }
    expected.insert(expected.end(), matches.begin(), matches.end());
  }
  ASSERT_EQ(expected.size(), 10U);  // DuckDB: 10 rows
  EXPECT_EQ(*rows, expected);
  // Trips 3 and 6.
  EXPECT_EQ(std::ranges::count_if(
                *rows, [](const std::vector<std::string>& row) { return row[2] == "null"; }),
            2);
}

constexpr plan::ColumnId kA{1};
constexpr plan::ColumnId kB{2};
constexpr plan::ColumnId kC{3};

std::shared_ptr<plan::testing::FakeTable> KeyTable(
    const std::vector<std::optional<int64_t>>& values) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  arrow::Int64Builder builder;
  for (const auto& value : values) {
    EXPECT_TRUE((value ? builder.Append(*value) : builder.AppendNull()).ok());
  }
  const auto keys = builder.Finish().ValueOrDie();
  auto table = std::make_shared<plan::testing::FakeTable>(schema, keys->length());
  table->WithBatch(arrow::RecordBatch::Make(schema, keys->length(), {keys}));
  return table;
}

plan::LogicalNodePtr KeyInput(plan::ColumnId id,
                              const std::vector<std::optional<int64_t>>& values) {
  return Node(
      plan::ScanNode{.table = KeyTable(values), .table_name = "t", .fields = {0}, .ids = {id}});
}

plan::LogicalNodePtr FullJoin(plan::LogicalNodePtr left, plan::LogicalNodePtr right,
                              plan::ColumnId x, plan::ColumnId y, bool null_equal = false) {
  const plan::JoinKey key{
      .left = {.id = x, .name = "k"}, .right = {.id = y, .name = "k"}, .null_equal = null_equal};
  return plan::ResolveSubtreePositions(Node(plan::JoinNode{.kind = plan::JoinKind::kFull,
                                                           .left = std::move(left),
                                                           .right = std::move(right),
                                                           .keys = {key}}));
}

void ExpectBag(const plan::LogicalNodePtr& root, Rows expected) {
  auto actual = RunPlan(root, plan::OutputIds(*root).size());
  ASSERT_TRUE(actual.ok()) << actual.status();
  std::ranges::sort(*actual);
  std::ranges::sort(expected);
  EXPECT_EQ(*actual, expected);
}

TEST_F(JoinTest, FullJoinRotationPreservesDuplicatesAndPadding) {
  const auto a = KeyInput(kA, {7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 9, std::nullopt});
  const auto b = KeyInput(kB, {7, 8});
  const auto c = KeyInput(kC, {7, 7, 6, std::nullopt});
  const auto input = FullJoin(FullJoin(a, b, kA, kB), c, kB, kC);
  plan::RowEstimates estimates;
  const auto result = plan::SearchDirectedJoins(input, estimates);
  ASSERT_EQ(result.search, plan::DPhypStatus::kComplete);
  EXPECT_LT(result.best_cost, result.input_cost);
  // (C FULL B) FULL A builds on B first. The projection restores A, B, C.
  const auto* project = std::get_if<plan::ProjectNode>(result.root.get());
  ASSERT_NE(project, nullptr);
  const auto* join = std::get_if<plan::JoinNode>(project->input.get());
  ASSERT_NE(join, nullptr);
  EXPECT_EQ(plan::OutputIds(*join->left), (std::vector{kC, kB}));
  EXPECT_EQ(plan::OutputIds(*result.root), (std::vector{kA, kB, kC}));

  Rows expected{{"9", "null", "null"},
                {"null", "8", "null"},
                {"null", "null", "6"},
                {"null", "null", "null"},
                {"null", "null", "null"}};
  expected.insert(expected.end(), 20, {"7", "7", "7"});
  ExpectBag(input, expected);
  ExpectBag(result.root, expected);
}

TEST_F(JoinTest, FullJoinNullEqualKeyMatchesPaddingWhenMiddleInputIsEmpty) {
  const auto a = KeyInput(kA, {std::nullopt});
  const auto b = KeyInput(kB, {});
  const auto c = KeyInput(kC, {std::nullopt});
  const auto input = FullJoin(FullJoin(a, b, kA, kB), c, kB, kC, /*null_equal=*/true);
  const auto rotated = FullJoin(a, FullJoin(b, c, kB, kC, /*null_equal=*/true), kA, kB);
  // Only the original can match C to the NULL that stands in for B.
  ExpectBag(input, {{"null", "null", "null"}});
  ExpectBag(rotated, {{"null", "null", "null"}, {"null", "null", "null"}});
  plan::RowEstimates estimates;
  const auto result = plan::SearchDirectedJoins(input, estimates);
  EXPECT_FALSE(result.search);
  EXPECT_EQ(result.root, input);
}

void ExpectLookupPlacement(const plan::LogicalNodePtr& input, const Rows& expected,
                           plan::JoinKind top = plan::JoinKind::kInner) {
  plan::RowEstimates estimates;
  const auto result = plan::SearchDirectedJoins(input, estimates);
  ASSERT_EQ(result.search, plan::DPhypStatus::kComplete);
  EXPECT_LT(result.best_cost, result.input_cost);
  EXPECT_EQ(plan::OutputIds(*result.root), plan::OutputIds(*input));
  auto root = result.root;
  if (const auto* project = std::get_if<plan::ProjectNode>(root.get())) {
    root = project->input;
  }
  const auto* join = std::get_if<plan::JoinNode>(root.get());
  ASSERT_NE(join, nullptr);
  EXPECT_EQ(join->kind, top);
  ExpectBag(input, expected);
  ExpectBag(result.root, expected);
}

// B duplicates the probe 1 and preserves the NULL probe via a NULL-safe inner key.
// The lookup in C uses ordinary equality on A alone, so it can precede that fanout.
void ExpectLookupAcrossFanout(plan::JoinKind kind,
                              const std::vector<std::optional<int64_t>>& witnesses,
                              const Rows& expected) {
  SCOPED_TRACE(::testing::PrintToString(witnesses));
  constexpr plan::ColumnId kMark{4};
  const auto mark = plan::Traits(kind).appends_mark ? kMark : plan::kNoColumnId;
  const auto lookup = [&](const plan::LogicalNodePtr& a) {
    const auto ab = Node(plan::JoinNode{.left = a,
                                        .right = KeyInput(kB, {1, 1, 2, std::nullopt}),
                                        .keys = {{.left = {.id = kA, .name = "k"},
                                                  .right = {.id = kB, .name = "k"},
                                                  .null_equal = true}}});
    return plan::ResolveSubtreePositions(Node(plan::JoinNode{
        .kind = kind,
        .left = ab,
        .right = KeyInput(kC, witnesses),
        .keys = {{.left = {.id = kA, .name = "k"}, .right = {.id = kC, .name = "k"}}},
        .mark = mark}));
  };
  // With A smaller, the search flips the build. A mark would have to be
  // gathered for each copy, so it stays above the INNER. ANTI still moves.
  ExpectLookupPlacement(lookup(KeyInput(kA, {1, 2, std::nullopt})), expected,
                        plan::Traits(kind).appends_mark ? kind : plan::JoinKind::kInner);
  if (plan::Traits(kind).appends_mark) {
    // Two unmatched keys leave the result intact but keep A on the
    // probe side. Moving the lookup early now avoids the repeated work.
    ExpectLookupPlacement(lookup(KeyInput(kA, {1, 2, std::nullopt, 3, 4})), expected);
  }
}

TEST_F(JoinTest, MarkJoinKeepsTwoValuedExistenceAcrossFanout) {
  ExpectLookupAcrossFanout(
      plan::JoinKind::kMark, {1, 1, std::nullopt},
      {{"1", "1", "true"}, {"1", "1", "true"}, {"2", "2", "false"}, {"null", "null", "false"}});
}

TEST_F(JoinTest, MarkJoinPreservesDownstreamOrAfterUnnesting) {
  plan::Catalog catalog;
  // Keep the flag on the probe side. Keys 4 and 5 have no copies in B.
  ASSERT_TRUE(catalog.Register("a", KeyTable({1, 2, 3, 4, 5})).ok());
  ASSERT_TRUE(catalog.Register("b", KeyTable({1, 1, 2, 3})).ok());
  ASSERT_TRUE(catalog.Register("c", KeyTable({1})).ok());
  const auto stmt = sql::Parse(
      "SELECT a.k FROM a JOIN b ON a.k = b.k "
      "WHERE b.k = 2 OR EXISTS (SELECT 1 FROM c WHERE c.k = a.k)");
  ASSERT_TRUE(stmt.has_value());
  // Start the standalone search from the original unnested MARK.
  const auto input =
      plan::BindAndOptimize(*stmt, catalog, {.join_order = plan::JoinOrderSearch::kDPccp});
  ASSERT_TRUE(input.ok()) << input.status();
  const auto* project = std::get_if<plan::ProjectNode>(input->root.get());
  ASSERT_NE(project, nullptr);
  const auto* filter = std::get_if<plan::FilterNode>(project->input.get());
  ASSERT_NE(filter, nullptr);
  const auto* compute = std::get_if<plan::ComputeNode>(filter->input.get());
  ASSERT_NE(compute, nullptr);
  const auto* mark = std::get_if<plan::JoinNode>(compute->input.get());
  ASSERT_NE(mark, nullptr);
  ASSERT_EQ(mark->kind, plan::JoinKind::kMark);

  // Keep the bound OR expression and its filter unchanged across the reorder.
  plan::RowEstimates estimates;
  const auto result = plan::SearchDirectedJoins(compute->input, estimates);
  ASSERT_EQ(result.search, plan::DPhypStatus::kComplete);
  ASSERT_LT(result.best_cost, result.input_cost);
  const auto computed = plan::WithInputs(*filter->input, {result.root});
  const auto filtered = plan::WithInputs(*project->input, {computed});
  const auto winner = plan::WithInputs(*input->root, {filtered});
  // Both 2 and 3 have a false mark. The other disjunct keeps only 2.
  const Rows expected{{"1"}, {"1"}, {"2"}};
  ExpectBag(input->root, expected);
  ExpectBag(winner, expected);
  const auto actual = plan::BindAndOptimize(*stmt, catalog);
  ASSERT_TRUE(actual.ok()) << actual.status();
  ExpectBag(actual->root, expected);
}

TEST_F(JoinTest, NullAwareMarkJoinKeepsAllThreeTruthValuesAcrossFanout) {
  constexpr auto kKind = plan::JoinKind::kNullAwareMark;
  ExpectLookupAcrossFanout(
      kKind, {1, 1},
      {{"1", "1", "true"}, {"1", "1", "true"}, {"2", "2", "false"}, {"null", "null", "null"}});
  ExpectLookupAcrossFanout(
      kKind, {1, std::nullopt},
      {{"1", "1", "true"}, {"1", "1", "true"}, {"2", "2", "null"}, {"null", "null", "null"}});
  ExpectLookupAcrossFanout(
      kKind, {},
      {{"1", "1", "false"}, {"1", "1", "false"}, {"2", "2", "false"}, {"null", "null", "false"}});
}

TEST_F(JoinTest, NullAwareAntiJoinKeepsTheEmptyAndNullWitnessCasesAcrossFanout) {
  constexpr auto kKind = plan::JoinKind::kNullAwareAnti;
  ExpectLookupAcrossFanout(kKind, {1, 1}, {{"2", "2"}});
  ExpectLookupAcrossFanout(kKind, {1, std::nullopt}, {});
  ExpectLookupAcrossFanout(kKind, {}, {{"1", "1"}, {"1", "1"}, {"2", "2"}, {"null", "null"}});
}

plan::LogicalNodePtr ScalarProbes(const std::vector<std::optional<int64_t>>& b) {
  return JoinOf(KeyInput(kA, {1, 2}), KeyInput(kB, b), {{.id = kA, .name = "k"}},
                {{.id = kB, .name = "k"}});
}

TEST_F(JoinTest, ScalarSinglePreservesCopiedCountAndPaddingAfterUnnesting) {
  plan::Catalog catalog;
  ASSERT_TRUE(catalog.Register("a", KeyTable({1, 2})).ok());
  ASSERT_TRUE(catalog.Register("b", KeyTable({1, 1, 2})).ok());
  ASSERT_TRUE(catalog.Register("c", KeyTable({1, 1, 3})).ok());
  const auto stmt = sql::Parse(
      "SELECT a.k, (SELECT d.n FROM (SELECT k, count(*) AS n FROM c GROUP BY k) d "
      "WHERE d.k = a.k) FROM a JOIN b ON a.k = b.k");
  ASSERT_TRUE(stmt.has_value());
  const auto input =
      plan::BindAndOptimize(*stmt, catalog, {.join_order = plan::JoinOrderSearch::kDPccp});
  ASSERT_TRUE(input.ok()) << input.status();
  const auto& project = std::get<plan::ProjectNode>(*input->root);
  ASSERT_EQ(std::get<plan::JoinNode>(*project.input).kind, plan::JoinKind::kSingle);
  // Probe 1 needs the copied count of 2. A missing group yields NULL.
  const Rows expected{{"1", "2"}, {"1", "2"}, {"2", "null"}};
  ExpectLookupPlacement(input->root, expected);
  const auto actual = plan::BindAndOptimize(*stmt, catalog);
  ASSERT_TRUE(actual.ok()) << actual.status();
  ExpectBag(actual->root, expected);
}

TEST_F(JoinTest, ScalarOneRowRepeatsCountOfEmptyInputAcrossFanout) {
  constexpr plan::ColumnId kCount{4};
  const auto count =
      Node(plan::AggregateNode{.input = KeyInput(kC, {}),
                               .aggregates = {{.kind = plan::AggKind::kCountStar, .id = kCount}}});
  const auto input = plan::ResolveSubtreePositions(
      JoinOf(plan::JoinKind::kOneRow, ScalarProbes({1, 1, 2}), count, {}, {}));
  ExpectLookupPlacement(input, {{"1", "1", "0"}, {"1", "1", "0"}, {"2", "2", "0"}});
}

TEST_F(JoinTest, ScalarOneRowMovesToTheOppositeInnerBranch) {
  const plan::BoundColumn key{.id = kC, .name = "k"};
  const auto totals = Node(plan::AggregateNode{
      .input = KeyInput(kC, {7, 9, 7, std::nullopt}),
      .aggregates = {{.kind = plan::AggKind::kCount, .arg = key, .id = plan::ColumnId{4}},
                     {.kind = plan::AggKind::kMin, .arg = key, .id = plan::ColumnId{5}},
                     {.kind = plan::AggKind::kMax, .arg = key, .id = plan::ColumnId{6}}}});
  const auto a = JoinOf(plan::JoinKind::kOneRow, KeyInput(kA, {1, 1, 2}), totals, {}, {});
  const Rows expected{
      {"1", "3", "7", "9", "1"}, {"1", "3", "7", "9", "1"}, {"2", "3", "7", "9", "2"}};
  plan::RowEstimates estimates;
  const auto original = plan::ResolveSubtreePositions(
      JoinOf(a, KeyInput(kB, {1, 2}), {{.id = kA, .name = "k"}}, {{.id = kB, .name = "k"}}));
  // A is already the probe. Moving the scalar to the smaller B would
  // require gathering three extra columns on every match.
  const auto retained = plan::SearchDirectedJoins(original, estimates);
  ASSERT_EQ(retained.search, plan::DPhypStatus::kComplete);
  EXPECT_EQ(retained.best_cost, retained.input_cost);
  EXPECT_EQ(retained.root, original);
  ExpectBag(retained.root, expected);

  // Now build on A. The extra B keys do not match. Put the scalar on
  // the B probe and restore the scalar outputs between A and B.
  const auto input = plan::ResolveSubtreePositions(Node(
      plan::JoinNode{.left = a,
                     .right = KeyInput(kB, {1, 2, 3, 4}),
                     .keys = {{.left = {.id = kA, .name = "k"}, .right = {.id = kB, .name = "k"}}},
                     .build = plan::BuildSide::kLeft}));
  const auto result = plan::SearchDirectedJoins(input, estimates);
  ASSERT_EQ(result.search, plan::DPhypStatus::kComplete);
  ASSERT_LT(result.best_cost, result.input_cost);
  ASSERT_EQ(plan::OutputIds(*result.root), plan::OutputIds(*input));
  const auto& project = std::get<plan::ProjectNode>(*result.root);
  const auto& inner = std::get<plan::JoinNode>(*project.input);
  ASSERT_EQ(inner.kind, plan::JoinKind::kInner);
  const auto* scalar = std::get_if<plan::JoinNode>(inner.left.get());
  if (scalar == nullptr) {
    scalar = std::get_if<plan::JoinNode>(inner.right.get());
  }
  ASSERT_NE(scalar, nullptr);
  EXPECT_EQ(scalar->kind, plan::JoinKind::kOneRow);
  EXPECT_EQ(plan::OutputIds(*scalar->left), std::vector{kB});
  ExpectBag(input, expected);
  ExpectBag(result.root, expected);
}

void ExpectScalarCardinalityError(const plan::LogicalNodePtr& input) {
  const auto rows = RunPlan(input, plan::OutputIds(*input).size());
  ASSERT_TRUE(rows.status().IsExecutionError()) << rows.status();
  EXPECT_TRUE(rows.status().message().starts_with(
      "More than one row returned by a subquery used as an expression"))
      << rows.status();
}

TEST_F(JoinTest, ScalarOneRowCannotMoveSingleValuePastAnEmptyInnerBuild) {
  constexpr plan::ColumnId kValue{4};
  const auto a = KeyInput(kA, {1});
  const auto empty = KeyInput(kB, {});
  const auto scalar =
      Node(plan::AggregateNode{.input = KeyInput(kC, {7, 7}),
                               .aggregates = {{.kind = plan::AggKind::kSingleValue,
                                               .arg = plan::BoundColumn{.id = kC, .name = "k"},
                                               .id = kValue}}});
  const auto inner = [&](const plan::LogicalNodePtr& left) {
    return JoinOf(left, empty, {{.id = kA, .name = "k"}}, {{.id = kB, .name = "k"}});
  };
  const auto attach = [&](const plan::LogicalNodePtr& left) {
    return JoinOf(plan::JoinKind::kOneRow, left, scalar, {}, {});
  };
  // The outermost build runs first. An empty INNER build skips its entire probe.
  const auto checked = plan::ResolveSubtreePositions(attach(inner(a)));
  const auto skipped = plan::ResolveSubtreePositions(inner(attach(a)));
  ExpectScalarCardinalityError(checked);
  ExpectBag(skipped, {});
  for (const auto& input : {checked, skipped}) {
    plan::RowEstimates estimates;
    const auto result = plan::SearchDirectedJoins(input, estimates);
    EXPECT_FALSE(result.search);
    EXPECT_EQ(result.root, input);
  }
}

TEST_F(JoinTest, ScalarSingleChecksCardinalityOnlyForSurvivingProbes) {
  // Every part has as many distinct keys as rows, but key 1 occurs in both parts.
  const auto table = KeyTable({1, 1, 2});
  table->WithParts({1, 2}).WithDistinctCount(0, 0, 1).WithDistinctCount(1, 0, 2);
  const auto build =
      Node(plan::ScanNode{.table = table, .table_name = "d", .fields = {0}, .ids = {kC}});
  constexpr SourceSpan kSpan{.offset = 7, .length = 18};
  for (const int64_t key : {1, 2}) {
    SCOPED_TRACE(key);
    const auto input = plan::ResolveSubtreePositions(Node(plan::JoinNode{
        .kind = plan::JoinKind::kSingle,
        .left = ScalarProbes({key, key, key}),
        .right = build,
        .keys = {{.left = {.id = kA, .name = "k"}, .right = {.id = kC, .name = "k"}}},
        .span = kSpan}));
    plan::RowEstimates estimates;
    const auto result = plan::SearchDirectedJoins(input, estimates);
    ASSERT_EQ(result.root, input);
    EXPECT_EQ(std::get<plan::JoinNode>(*result.root).span, kSpan);
    if (key == 1) {
      ExpectScalarCardinalityError(result.root);
    } else {
      ExpectBag(result.root, Rows(3, {"2", "2", "2"}));
    }
  }
}

// A hand-built join whose key sides differ in type is malformed: INTEGER drivers against BIGINT
// ids, DECIMAL(4,2) rates against DECIMAL(5,3) ones. Invalid, not unsupported. A bound query never
// reaches it: the binder casts each side to the key's type on its own branch (ADR 0022).
TEST_F(JoinTest, KeysOfTwoTypesAreInvalid) {
  const Side trips("trips", {"tr_driver", "tr_rate"});
  const Side shifts("shifts", {"sh_driver"});
  const Side drivers("drivers", {"dv_id"});
  const Side tariffs("tariffs", {"tf_rate"});
  for (const auto& [probe, probe_key, build, build_key] :
       {std::tuple(&trips, "tr_driver", &drivers, "dv_id"),
        std::tuple(&shifts, "sh_driver", &drivers, "dv_id"),
        std::tuple(&trips, "tr_rate", &tariffs, "tf_rate")}) {
    const auto rows = RunPlan(JoinOf(probe->Scan(), build->Scan(), {probe->Column(probe_key)},
                                     {build->Column(build_key)}),
                              probe->columns.size() + build->columns.size());
    EXPECT_TRUE(rows.status().IsInvalid()) << probe_key << ": " << rows.status().ToString();
    EXPECT_EQ(plan::GetSqlError(rows.status()), nullptr) << probe_key;
  }
}

}  // namespace
}  // namespace antb1::integration
