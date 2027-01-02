// engine::Session end to end over every fixture table (label integration).

#include "antb1/engine/session.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/file.h>
#include <gtest/gtest.h>
#include <parquet/arrow/writer.h>
#include <parquet/column_reader.h>
#include <parquet/file_reader.h>
#include <parquet/metadata.h>

#include "antb1/exec/profile.h"

#ifdef ANTB1_INTEGRATION_HAVE_DUCKDB
#include <duckdb.h>
#endif

#include "antb1/plan/binder.h"
#include "antb1/plan/join_search_details.h"
#include "antb1/plan/planner_trace.h"
#include "antb1/plan/shared_sub_plans.h"
#include "antb1/plan/sql_status.h"
#include "antb1/plan/types.h"
#include "antb1/sql/parser.h"

#include "integration_util.h"

namespace antb1::integration {
namespace {

struct FixtureTable {
  std::string_view name;
  std::string_view file;  // relative to the fixtures directory; may be a glob
  int64_t rows;
  bool has_event_date;
};

constexpr auto kTables = std::to_array<FixtureTable>({
    {.name = "hits_like", .file = "hits_like.parquet", .rows = 10'000, .has_event_date = true},
    {.name = "hits_like_nulls",
     .file = "hits_like_nulls.parquet",
     .rows = 10'000,
     .has_event_date = true},
    {.name = "hits_like_split",
     .file = "hits_like_split/part-*.parquet",
     .rows = 10'000,
     .has_event_date = true},
    {.name = "hits_like_required",
     .file = "hits_like_required.parquet",
     .rows = 10'000,
     .has_event_date = true},
    {.name = "edge", .file = "edge.parquet", .rows = 12, .has_event_date = false},
    {.name = "empty", .file = "empty.parquet", .rows = 0, .has_event_date = true},
});

TEST(Session, CountStarOverEveryFixtureTable) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  for (const auto& t : kTables) {
    ASSERT_TRUE(session->RegisterParquet(std::string(t.name), {Fixture(t.file)}).ok()) << t.name;
    const std::string sql = "SELECT COUNT(*) FROM " + std::string(t.name);
    auto result = session->Execute(sql);
    ASSERT_TRUE(result.ok()) << t.name << ": " << result.status().ToString();
    EXPECT_EQ(result->names, std::vector<std::string>{"count_star()"});
    EXPECT_EQ(result->types, std::vector<plan::LogicalType>{plan::LogicalType::kBigInt});
    auto count = Count(*session, sql);
    ASSERT_TRUE(count.ok()) << count.status().ToString();
    EXPECT_EQ(*count, t.rows) << t.name;
  }
}

TEST(Session, DPhypLimitPreservesD25WithAndWithoutPlacement) {
  auto session = engine::Session::Make({.join_order = plan::JoinOrderSearch::kDPhyp}).ValueOrDie();
  auto control = engine::Session::Make({.join_order = plan::JoinOrderSearch::kDPccp}).ValueOrDie();
  for (auto* engine : {session.get(), control.get()}) {
    ASSERT_TRUE(engine->RegisterParquet("riders", {Fixture("star/riders.parquet")}).ok());
    ASSERT_TRUE(engine->RegisterParquet("cities", {Fixture("star/cities.parquet")}).ok());
  }
  for (const bool blocked : {false, true}) {
    // D25 overflows only for cities without riders. A distinct count keeps
    // the product above the join, where the unmatched cities cannot reach it.
    std::string group =
        "SELECT rd_tier, SUM(ct_id * 3000000000000000000) AS s, 1 AS tag "
        "FROM riders JOIN cities ON rd_city = ct_id GROUP BY rd_tier";
    if (blocked) {
      group += " HAVING COUNT(DISTINCT ct_pop) > 0";
    }
    const std::string branches =
        group +
        " UNION ALL SELECT a.rd_tier, SUM(b.ct_id), 2 FROM riders a JOIN cities b "
        "ON a.rd_city = b.ct_id JOIN cities c ON b.ct_id = c.ct_id GROUP BY a.rd_tier";
    const std::string tail = " ORDER BY rd_tier LIMIT 1";
    // In the last case the tag filter reaches the union only after moving
    // through the outer group, too late to remove the provisional order.
    const auto check = [&](const std::string& query, bool late_filter) {
      SCOPED_TRACE(query);
      plan::JoinSearchDetails details;
      const auto baseline = control->Execute(query);
      const auto result = session->Execute(query, nullptr, &details);
      using enum plan::JoinSearchReason;
      if (blocked) {
        ASSERT_TRUE(baseline.ok()) << baseline.status();
        ASSERT_TRUE(result.ok()) << result.status();
        EXPECT_EQ(result->table->num_rows(), 1);
        EXPECT_TRUE(result->table->Equals(*baseline->table));
        EXPECT_EQ(details.direct_reason, kNone);
        EXPECT_EQ(details.fallback_reason, kNone);
      } else {
        ASSERT_TRUE(baseline.status().IsExecutionError()) << baseline.status();
        EXPECT_TRUE(baseline.status().message().contains("Overflow in multiplication of BIGINT"));
        EXPECT_EQ(result.status().ToString(), baseline.status().ToString());
        EXPECT_EQ(details.direct_reason, late_filter ? kNone : kAggregatePlacement);
        EXPECT_EQ(details.fallback_reason, late_filter ? kAggregatePlacement : kNone);
      }
    };
    check(group + tail, false);
    check(std::format("SELECT rd_tier, s FROM ({}) q WHERE tag = 1{}", branches, tail), false);
    check(std::format("SELECT rd_tier, s FROM (SELECT rd_tier, tag, MIN(s) AS s FROM ({}) q "
                      "GROUP BY rd_tier, tag) g WHERE tag = 1{}",
                      branches, tail),
          true);
  }
}

TEST(Session, DenseRollupFitsBudgetWithClusteredPrefixes) {
  auto session = engine::Session::Make({.threads = 1, .memory_limit = 6'000'000}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("trips", {Fixture("star/trips.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("riders", {Fixture("star/riders.parquet")}).ok());

  // Every eight consecutive tuple IDs share a prefix. Contiguous ID ranges make the
  // subtotal probe choose partial tables that exceed the budget for these wide labels.
  const auto query = std::format(
      "SELECT tier,lb,AVG(tr_row) FROM trips JOIN "
      "(SELECT rd_id,substr('{}',rd_row-rd_row%8+1) AS tier,substr('{}',rd_row+1) AS lb "
      "FROM riders) d ON tr_rider=rd_id GROUP BY ROLLUP(tier,lb) ORDER BY tier,lb",
      std::string(1000, 'a'), std::string(1000, 'x'));
  const auto profile = session->ExplainAnalyze(query);
  ASSERT_TRUE(profile.ok()) << profile.status();
  EXPECT_EQ(profile->rows, 267);  // 236 matched tuples, 30 prefixes and the grand total.
  const auto* rollup = FindNode(*profile->root, "PartGroupingSets");
  ASSERT_NE(rollup, nullptr);
  EXPECT_EQ(MetricOf(*rollup, "dense_tuple_slots"), 1);
  EXPECT_EQ(rollup->fallback_plan(), nullptr);
}

TEST(Session, UnionProbeRetriesWithoutTheFilteredDecoder) {
  // A few outliers widen each trip part's range enough for the dense filter, yet most
  // rows survive. Holding both decoded and compacted columns costs more than a plain scan.
  const auto run = [](std::optional<int64_t> limit,
                      plan::PlannerTrace* trace) -> arrow::Result<engine::QueryResult> {
    ARROW_ASSIGN_OR_RAISE(
        auto session,
        engine::Session::Make({.batch_size = 1024, .threads = 1, .memory_limit = limit}));
    ARROW_RETURN_NOT_OK(session->RegisterParquet("trips", {Fixture("star/trips.parquet")}));
    ARROW_RETURN_NOT_OK(session->RegisterParquet("riders", {Fixture("star/riders.parquet")}));
    return session->Execute(
        "SELECT COUNT(*), MIN(tr_row), MIN(tr_distance), MIN(tr_driver) FROM ("
        "SELECT tr_rider, tr_row, tr_distance, tr_driver FROM trips UNION ALL "
        "SELECT tr_rider, tr_row, tr_distance, tr_driver FROM trips) p "
        "JOIN (SELECT rd_row FROM riders WHERE rd_row <= 223) d ON p.tr_rider = d.rd_row",
        nullptr, nullptr, trace);
  };
  // Measure the filtered peak on this platform. One thread and a fresh session make
  // that peak reproducible without charging the reference result to the next query.
  const auto expected = run(std::nullopt, nullptr);
  ASSERT_TRUE(expected.ok()) << expected.status();
  ASSERT_GT(expected->peak_memory, 1);
  struct RetryTrace final : plan::PlannerTraceSink {
    bool disabled = false;
    bool restored = false;
    bool plain_scan = false;
    void OnEvent(const plan::TraceEvent& event) override {
      if (event.rule == "retry") {
        disabled |= event.reason == "disable_union_range_filter";
        restored |= event.reason == "restore_unused_key_filter";
      } else if (event.rule == "key_scan" && disabled) {
        plain_scan |= event.reason == "memory_retry";
      }
    }
  } sink;
  plan::PlannerTrace trace(sink);
  const auto result = run(expected->peak_memory - 1, &trace);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_TRUE(sink.disabled);
  EXPECT_TRUE(sink.plain_scan);
  EXPECT_FALSE(sink.restored);
  EXPECT_FALSE(result->retried);
  EXPECT_TRUE(result->table->Equals(*expected->table));
}

TEST(Session, ReusesFilteredOuterBuildForGroupedMembershipFromSql) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("zones", {Fixture("star/zones.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("trips", {Fixture("star/trips.parquet")}).ok());
  const std::string sql =
      "SELECT COUNT(*) FROM zones a "
      "WHERE a.zn_city IS NOT NULL AND a.zn_id < ("
      "SELECT MAX(t.tr_row) FROM trips t JOIN zones z ON z.zn_id = t.tr_pickup "
      "WHERE t.tr_pickup = a.zn_id)";
  const auto count = Count(*session, sql);
  ASSERT_TRUE(count.ok()) << count.status();
  EXPECT_EQ(*count, 39);

  // All 40 zones have trips. Exclude the one with no city before grouping,
  // even though the final INNER join would also discard its group.
  const auto profile = session->ExplainAnalyze(sql);
  ASSERT_TRUE(profile.ok()) << profile.status();
  const auto* group = FindNode(*profile->root, "PartGroupAggregate");
  ASSERT_NE(group, nullptr);
  EXPECT_EQ(group->rows(), 39);
  EXPECT_EQ(MetricOf(*group, "reused_membership_build"), 1);
}

TEST(Session, ReusesOuterBuildForCorrelatedCountsFromSql) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("riders", {Fixture("star/riders.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("trips", {Fixture("star/trips.parquet")}).ok());
  const auto check = [&](std::string_view argument, const std::vector<int64_t>& counts) {
    const auto sql = std::format(
        "SELECT (SELECT COUNT({}) FROM trips t WHERE t.tr_rider = r.rd_id) AS n "
        "FROM riders r WHERE r.rd_id IN (7, 127, 240) ORDER BY r.rd_row",
        argument);
    SCOPED_TRACE(sql);
    const auto result = session->Execute(sql);
    ASSERT_TRUE(result.ok()) << result.status();
    arrow::Int64Builder expected;
    ASSERT_TRUE(expected.AppendValues(counts).ok());
    const auto values = expected.Finish();
    ASSERT_TRUE(values.ok()) << values.status();
    EXPECT_TRUE(result->table->column(0)->Equals(arrow::ChunkedArray(*values)));

    const auto profile = session->ExplainAnalyze(sql);
    ASSERT_TRUE(profile.ok()) << profile.status();
    const auto* group = FindNode(*profile->root, "PartGroupAggregate");
    ASSERT_NE(group, nullptr);
    EXPECT_EQ(group->rows(), 2);
    EXPECT_EQ(MetricOf(*group, "reused_membership_build"), 1);
  };
  // Riders 7 and 127 each occur twice and have 13 trips. Only one trip for 127
  // has a promo. Rider 240 has no trips and must get zero for both counts.
  check("*", {13, 13, 13, 13, 0});
  check("t.tr_promo", {0, 0, 1, 1, 0});

  // A comparison above BIGINT_MAX folds to FALSE. The original pipeline still
  // prepares the COUNT build before filtering, so the overflow must be visible.
  const auto overflow = session->Execute(
      "SELECT COUNT(*) FROM riders r WHERE "
      "(SELECT COUNT(t.tr_pickup * 2147483647) FROM trips t WHERE t.tr_rider = r.rd_id) "
      "> 9223372036854775808");
  ASSERT_FALSE(overflow.ok());
  EXPECT_NE(overflow.status().message().find("Overflow in multiplication"), std::string::npos);
}

TEST(Session, CorrelatedCountKeepsOrderedSumOnTheExactSemiBuild) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("riders", {Fixture("star/riders.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("trips", {Fixture("star/trips.parquet")}).ok());
  const auto profile = session->ExplainAnalyze(
      "SELECT a.rd_id, (SELECT COUNT(*) FROM trips t WHERE t.tr_rider = a.rd_id) "
      "FROM (SELECT rd_id FROM riders GROUP BY rd_id HAVING SUM(rd_id) > 0) a");
  ASSERT_TRUE(profile.ok()) << profile.status();
  // Eight of 240 rider IDs repeat, including two across part boundaries. Only
  // the four riders without trips are missing from the grouped counts.
  EXPECT_EQ(profile->rows, 232);
  const auto* build = FindNode(*profile->root, "HashBuild");
  ASSERT_NE(build, nullptr);
  const auto* counts = FindNode(*build, "PartGroupAggregate");
  ASSERT_NE(counts, nullptr);
  EXPECT_EQ(counts->rows(), 228);
  const auto* semi = FindNode(*counts, "HashBuild");
  ASSERT_NE(semi, nullptr);
  EXPECT_TRUE(semi->detail().contains("Join SEMI"));
  const auto* sums = FindNode(*semi, "PartGroupAggregate");
  ASSERT_NE(sums, nullptr);
  EXPECT_EQ(sums->rows(), 232);
  EXPECT_EQ(MetricOf(*sums, "ordered_sum"), 1);
}

TEST(Session, CorrelatedCountSharesOnlyWhenTheVarcharIsNotRetained) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("zones", {Fixture("star/zones.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("trips", {Fixture("star/trips.parquet")}).ok());
  const auto check = [&](std::string_view argument, std::string_view filter, bool reuse) {
    const auto sql = std::format(
        "SELECT COUNT({}) FROM (SELECT zn_id, label AS payload FROM zones{}) z "
        "WHERE (SELECT COUNT(*) FROM trips t WHERE t.tr_pickup = z.zn_id) < 70",
        argument, filter);
    SCOPED_TRACE(sql);
    const auto count = Count(*session, sql);
    ASSERT_TRUE(count.ok()) << count.status();
    // Seven zones have fewer than 70 pickups. One of their labels is NULL.
    EXPECT_EQ(*count, 6);
    const auto profile = session->ExplainAnalyze(sql);
    ASSERT_TRUE(profile.ok()) << profile.status();
    const auto* group = FindNode(*profile->root, "PartGroupAggregate");
    ASSERT_NE(group, nullptr);
    EXPECT_EQ(MetricOf(*group, "reused_membership_build").value_or(0), reuse ? 1 : 0);
  };
  // Gathering labels across parts can exceed Arrow's binary offset range. A label
  // read only by the scan filter never enters the join's output batches.
  check("z.payload", "", false);
  check("*", " WHERE label IS NOT NULL", true);
}

TEST(Session, PlansFusedBookingExistenceChecksFromSql) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("bookings", {Fixture("star/bookings.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("models", {Fixture("star/models.parquet")}).ok());
  const auto profile = session->ExplainAnalyze(
      "SELECT COUNT(*) FROM models a "
      "WHERE EXISTS (SELECT * FROM bookings b "
      "WHERE b.bk_model = a.md_id AND b.bk_vehicles <> a.md_id) "
      "AND NOT EXISTS (SELECT * FROM bookings b "
      "WHERE b.bk_model = a.md_id AND b.bk_vehicles <> a.md_id "
      "AND b.bk_day > b.bk_pickup)");
  ASSERT_TRUE(profile.ok()) << profile.status();
  const auto* fused = FindNode(*profile->root, "FusedSemiAntiJoin");
  ASSERT_NE(fused, nullptr);
  EXPECT_NE(fused->detail().find("reject on match"), std::string::npos);
  EXPECT_NE(fused->detail().find("bk_pickup"), std::string::npos);
  EXPECT_NE(fused->detail().find("bk_day"), std::string::npos);
}

TEST(Session, LeavesSmallUnorderedWindowsIndependent) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  const std::string query =
      "WITH g AS (SELECT id, COUNT(*) AS n FROM edge GROUP BY id), "
      "w AS (SELECT id, SUM(n) OVER () AS total, RANK() OVER () AS r FROM g) "
      "SELECT COUNT(*) FROM w a JOIN w b ON a.id=b.id "
      "WHERE a.total=12 AND b.total=12 AND a.r=1 AND b.r=1";
  const auto statement = sql::Parse(query);
  ASSERT_TRUE(statement.has_value());
  const auto optimized = plan::BindAndOptimize(*statement, session->catalog());
  ASSERT_TRUE(optimized.ok()) << optimized.status();
  std::vector<plan::SharedSubPlan> deferred;
  EXPECT_TRUE(plan::MaterializableSubPlans(*optimized, false, &deferred).empty());
  EXPECT_TRUE(deferred.empty());
  EXPECT_TRUE(plan::MaterializableIndependentSubPlans(*optimized).empty());

  const auto count = Count(*session, query);
  ASSERT_TRUE(count.ok()) << count.status();
  EXPECT_EQ(*count, 12);
}

TEST(Session, ReusesWindowResultsAcrossFilteredCteReaders) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  arrow::Int64Builder keys;
  ASSERT_TRUE(keys.AppendValues({1, 1, 2, 2, 2, 3}).ok());
  const auto small_part = keys.Finish();
  ASSERT_TRUE(small_part.ok()) << small_part.status();
  const auto large_part = arrow::MakeArrayFromScalar(arrow::Int64Scalar(100), 1'000'000);
  ASSERT_TRUE(large_part.ok()) << large_part.status();
  // Only the small row group passes the scan filter. The remaining rows make sharing worthwhile.
  arrow::ArrayVector parts(10, *large_part);
  parts.insert(parts.begin(), *small_part);
  const auto table = arrow::Table::Make(arrow::schema({arrow::field("k", arrow::int64())}),
                                        {std::make_shared<arrow::ChunkedArray>(parts)});
  const auto path =
      (std::filesystem::path(::testing::TempDir()) / "antb1_shared_windows.parquet").string();
  const auto file = arrow::io::FileOutputStream::Open(path);
  ASSERT_TRUE(file.ok()) << file.status();
  auto writer =
      parquet::arrow::FileWriter::Open(*table->schema(), arrow::default_memory_pool(), *file);
  ASSERT_TRUE(writer.ok()) << writer.status();
  ASSERT_TRUE((*writer)->WriteTable(*table->Slice(0, 6), 6).ok());
  ASSERT_TRUE((*writer)->WriteTable(*table->Slice(6), 1'000'000).ok());
  ASSERT_TRUE((*writer)->Close().ok());
  ASSERT_TRUE((*file)->Close().ok());
  ASSERT_TRUE(session->RegisterParquet("t", {path}).ok());

  const std::string sql =
      "WITH g AS (SELECT k, SUM(k) AS total FROM t WHERE k<=3 GROUP BY k), "
      "w AS (SELECT k, AVG(total) OVER () AS mean, MIN(k) OVER () AS first_key, "
      "COUNT(*) OVER () AS groups, RANK() OVER (ORDER BY total) AS r FROM g) "
      "SELECT COUNT(*) FROM w a JOIN w b ON a.k=b.k "
      "WHERE a.k>=2 AND b.k<=2 AND a.r=3 AND b.r=3 AND a.mean=b.mean "
      "AND a.first_key=1 AND b.first_key=1 AND a.groups=3 AND b.groups=3";
  const auto count = Count(*session, sql);
  ASSERT_TRUE(count.ok()) << count.status();
  EXPECT_EQ(*count, 1);
  const auto profile = session->ExplainAnalyze(sql);
  ASSERT_TRUE(profile.ok()) << profile.status();
  ASSERT_NE(profile->root, nullptr);
  const auto* reader = FindNode(*profile->root, "Scan");
  ASSERT_NE(reader, nullptr);
  const auto* producer = reader->shared_producer();
  ASSERT_NE(producer, nullptr);
  EXPECT_NE(FindNode(*producer, "Window"), nullptr);

  // An arbitrary HUGEINT group result cannot prove that the window's exact sum is
  // independent of input order. The grouped result can still be shared.
  for (const std::string_view expression :
       {"MAX(CAST(k AS HUGEINT))", "SUM(CAST(k AS HUGEINT))", "SUM(k) + CAST(k AS HUGEINT)"}) {
    SCOPED_TRACE(expression);
    const std::string wide_sql = std::format(
        "WITH g AS (SELECT k, {} AS n FROM t WHERE k<=3 GROUP BY k), "
        "w AS (SELECT k, AVG(n) OVER () AS mean FROM g) "
        "SELECT COUNT(*) FROM w a JOIN w b ON a.k=b.k WHERE a.mean=b.mean",
        expression);
    const auto wide_count = Count(*session, wide_sql);
    ASSERT_TRUE(wide_count.ok()) << wide_count.status();
    EXPECT_EQ(*wide_count, 3);
    const auto wide_profile = session->ExplainAnalyze(wide_sql);
    ASSERT_TRUE(wide_profile.ok()) << wide_profile.status();
    ASSERT_NE(wide_profile->root, nullptr);
    const auto* wide_reader = FindNode(*wide_profile->root, "Scan");
    ASSERT_NE(wide_reader, nullptr);
    const auto* wide_producer = wide_reader->shared_producer();
    ASSERT_NE(wide_producer, nullptr);
    EXPECT_EQ(FindNode(*wide_producer, "Window"), nullptr);
  }

  const std::string ordered_average =
      "SELECT COUNT(*) FROM (SELECT k, AVG(total) OVER (PARTITION BY k) AS mean, "
      "RANK() OVER (ORDER BY k,total) AS r "
      "FROM (SELECT k,SUM(k) AS total FROM t WHERE k<=3 GROUP BY k) g) w "
      "WHERE mean>0 AND r>0";
  const auto ordered_count = Count(*session, ordered_average);
  ASSERT_TRUE(ordered_count.ok()) << ordered_count.status();
  EXPECT_EQ(*ordered_count, 3);
  const auto ordered_profile = session->ExplainAnalyze(ordered_average);
  ASSERT_TRUE(ordered_profile.ok()) << ordered_profile.status();
  ASSERT_NE(ordered_profile->root, nullptr);
  const auto* window = FindNode(*ordered_profile->root, "Window");
  ASSERT_NE(window, nullptr);
  EXPECT_TRUE(std::ranges::any_of(window->metrics(), [](const exec::ProfileMetric& metric) {
    return metric.name == "rank_layout_average_rows" && metric.value == 3;
  }));

  for (const int step : {1, 2}) {
    const std::string neighbors = std::format(
        "WITH g AS (SELECT k, SUM(k) AS total FROM t WHERE k<=3 GROUP BY k), "
        "w AS (SELECT k,total,RANK() OVER (ORDER BY k) AS n FROM g) "
        "SELECT COUNT(*) FROM w m JOIN w a ON m.n=a.n+1 JOIN w b ON m.n=b.n-{}",
        step);
    const auto neighbor_count = Count(*session, neighbors);
    ASSERT_TRUE(neighbor_count.ok()) << neighbor_count.status();
    EXPECT_EQ(*neighbor_count, step == 1 ? 1 : 0);
#ifdef ANTB1_INTEGRATION_HAVE_DUCKDB
    if (step == 1) {
      duckdb_database database = nullptr;
      duckdb_connection connection = nullptr;
      ASSERT_EQ(duckdb_open(nullptr, &database), DuckDBSuccess);
      if (duckdb_connect(database, &connection) != DuckDBSuccess) {
        duckdb_close(&database);
        FAIL() << "could not connect to the DuckDB oracle";
      }
      const auto oracle_sql =
          std::format("SET threads TO 1; CREATE VIEW t AS SELECT * FROM read_parquet('{}'); {}",
                      path, neighbors);
      duckdb_result oracle;
      const auto status = duckdb_query(connection, oracle_sql.c_str(), &oracle);
      if (status == DuckDBSuccess) {
        auto* chunk = duckdb_fetch_chunk(oracle);
        if (chunk != nullptr && duckdb_data_chunk_get_size(chunk) == 1) {
          auto* const column = duckdb_data_chunk_get_vector(chunk, 0);
          EXPECT_EQ(*static_cast<const int64_t*>(duckdb_vector_get_data(column)), *neighbor_count);
        } else {
          ADD_FAILURE() << "the DuckDB oracle did not return one count";
        }
        duckdb_destroy_data_chunk(&chunk);
      }
      duckdb_destroy_result(&oracle);
      duckdb_disconnect(&connection);
      duckdb_close(&database);
      ASSERT_EQ(status, DuckDBSuccess);
    }
#endif
    const auto neighbor_profile = session->ExplainAnalyze(neighbors);
    ASSERT_TRUE(neighbor_profile.ok()) << neighbor_profile.status();
    ASSERT_NE(neighbor_profile->root, nullptr);
    const auto* neighbor_scan = FindNode(*neighbor_profile->root, "RankNeighbors");
    if (step == 1) {
      ASSERT_NE(neighbor_scan, nullptr);
      EXPECT_EQ(neighbor_scan->rows(), 1);
    } else {
      EXPECT_EQ(neighbor_scan, nullptr);
      EXPECT_NE(FindNode(*neighbor_profile->root, "HashJoin"), nullptr);
    }
  }
}

TEST(Session, AntiJoinFromLeftJoinKeepsOnlyUnmatchedRows) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  const std::string sql =
      "SELECT COUNT(*) FROM edge a LEFT JOIN edge b ON a.i16 = b.i16 AND b.id <= 2 "
      "WHERE b.i16 IS NULL";
  const auto plan = session->Explain(sql);
  ASSERT_TRUE(plan.ok()) << plan.status();
  EXPECT_TRUE(plan->contains("Join ANTI")) << *plan;

  // Three keys match. Both NULL probe keys and the other seven keys must survive.
  const auto count = Count(*session, sql);
  ASSERT_TRUE(count.ok()) << count.status();
  EXPECT_EQ(*count, 9);
}

TEST(Session, NullRejectedLeftJoinPreservesDuplicateMatches) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  const auto write = [&](const std::string& name, const std::vector<std::optional<int32_t>>& keys,
                         const std::vector<std::optional<int32_t>>& tags) {
    const auto path =
        (std::filesystem::path(::testing::TempDir()) / ("antb1_null_rejected_" + name + ".parquet"))
            .string();
    arrow::ArrayVector arrays;
    for (const auto* values : {&keys, &tags}) {
      arrow::Int32Builder builder;
      for (const auto value : *values) {
        ASSERT_TRUE((value ? builder.Append(*value) : builder.AppendNull()).ok());
      }
      const auto array = builder.Finish();
      ASSERT_TRUE(array.ok()) << array.status();
      arrays.push_back(*array);
    }
    const auto table = arrow::Table::Make(
        arrow::schema({arrow::field("k", arrow::int32()), arrow::field("tag", arrow::int32())}),
        arrays);
    const auto file = arrow::io::FileOutputStream::Open(path);
    ASSERT_TRUE(file.ok()) << file.status();
    ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), *file, 8).ok());
    ASSERT_TRUE((*file)->Close().ok());
    ASSERT_TRUE(session->RegisterParquet(name, {path}).ok());
  };
  write("items", {1, 2, 9, std::nullopt, 3, 3, 3, 3, 3, 3}, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
  write("details", {1, 1, 2, 3, 4, 10, 11, 12, 13, 14}, {2, 2, std::nullopt, 8, 7, 9, 9, 9, 9, 15});
  write("labels", {0, 0, 0}, {2, 2, std::nullopt});
  write("skewed", {0, 0, 0, 0}, {2, 2, 2, 2});
  const std::string query =
      "SELECT COUNT(*) FROM items a LEFT JOIN details b ON a.k=b.k JOIN labels c ON b.tag ";
  const auto plan = session->Explain(query + "= c.tag");
  ASSERT_TRUE(plan.ok()) << plan.status();
  EXPECT_FALSE(plan->contains("Join LEFT")) << *plan;
  const auto ordinary = Count(*session, query + "= c.tag");
  ASSERT_TRUE(ordinary.ok()) << ordinary.status();
  EXPECT_EQ(*ordinary, 4);
  const auto null_equal = Count(*session, query + "IS NOT DISTINCT FROM c.tag");
  ASSERT_TRUE(null_equal.ok()) << null_equal.status();
  EXPECT_EQ(*null_equal, 7);

  // Four dimension rows were estimated to build at most five rows, but duplicates make eight.
  const std::string skewed =
      "SELECT COUNT(*) FROM items a LEFT JOIN details b ON a.k=b.k JOIN skewed c ON b.tag=c.tag";
  const auto estimated = session->Explain(skewed);
  ASSERT_TRUE(estimated.ok()) << estimated.status();
  EXPECT_FALSE(estimated->contains("Join LEFT")) << *estimated;
  const auto retried = Count(*session, skewed);
  ASSERT_TRUE(retried.ok()) << retried.status();
  EXPECT_EQ(*retried, 8);
  const auto profile = session->ExplainAnalyze(skewed);
  ASSERT_TRUE(profile.ok()) << profile.status();
  const auto contains_left = [](const auto& self, const exec::ProfileNode& node) -> bool {
    return (node.name() == "HashJoin" && node.detail().contains("LEFT")) ||
           std::ranges::any_of(node.children(),
                               [&](const auto* child) { return self(self, *child); });
  };
  EXPECT_TRUE(contains_left(contains_left, *profile->root));
}

TEST(Session, CorrelatedMembershipKeepsTheSmallKeySetUnderAMemoryLimit) {
  auto session = engine::Session::Make({.threads = 1, .memory_limit = 3'000'000}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("trips", {Fixture("star/trips.parquet")}).ok());
  // The trip scan is smaller than the joined rows but admits 3,000 keys instead of three.
  // The restriction must respect the narrower domain on either side of the equality.
  for (const auto* key : {"f.fl_zone", "t.tr_row"}) {
    SCOPED_TRACE(key);
    const auto count = Count(
        *session,
        std::format(
            "SELECT COUNT(*) FROM fleet f JOIN trips t ON f.fl_zone = t.tr_row "
            "WHERE (SELECT MAX(m.tr_row) FROM trips m JOIN trips n ON m.tr_pickup = n.tr_pickup "
            "WHERE m.tr_row = {}) > 0",
            key));
    ASSERT_TRUE(count.ok()) << count.status();
    EXPECT_EQ(*count, 7488);
  }
}

TEST(Session, CorrelatedMembershipRetriesTheExactJoinWhenEstimatesMiss) {
  auto session = engine::Session::Make({.threads = 1, .memory_limit = 3'000'000}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("trips", {Fixture("star/trips.parquet")}).ok());
  // Only trips that start and end in the same zone match. No single-column
  // statistic captures that restriction on the trip IDs.
  struct RetryTrace final : plan::PlannerTraceSink {
    bool reduced = false;
    bool retried = false;
    void OnEvent(const plan::TraceEvent& event) override {
      reduced |= event.rule == "key_restriction" && event.reason == "cheaper_domain";
      retried |= event.rule == "retry" && event.reason == "saved_plan";
    }
  } sink;
  plan::PlannerTrace trace(sink);
  const auto result = session->Execute(
      "SELECT COUNT(*) FROM fleet f JOIN trips t "
      "ON f.fl_zone = t.tr_pickup AND f.fl_zone = t.tr_dropoff "
      "WHERE f.fl_row < 50 AND (SELECT MAX(m.tr_row) FROM trips m "
      "JOIN trips n ON m.tr_pickup = n.tr_pickup WHERE m.tr_row = t.tr_row) > 0",
      nullptr, nullptr, &trace);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_TRUE(sink.reduced);
  EXPECT_TRUE(sink.retried);
  const auto count =
      std::static_pointer_cast<arrow::Int64Array>(result->table->column(0)->chunk(0));
  ASSERT_EQ(count->length(), 1);
  EXPECT_EQ(count->Value(0), 76);
}

TEST(Session, KeylessCountOverEmptyTableFitsTheMemoryBudget) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = 2 * 1024 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("promos", {Fixture("star/promos.parquet")}).ok());
  const auto count = Count(*session,
                           "SELECT COUNT(*) FROM fleet f WHERE "
                           "(SELECT COUNT(*) FROM promos p WHERE p.pm_id < f.fl_row) = 0");
  ASSERT_TRUE(count.ok()) << count.status().ToString();
  EXPECT_EQ(*count, 7488);
}

TEST(Session, EmptyProbeSkipsNestedKeylessMembershipBuild) {
  auto session = engine::Session::Make({.threads = 1, .memory_limit = 1024 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("promos", {Fixture("star/promos.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("zones", {Fixture("star/zones.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("cities", {Fixture("star/cities.parquet")}).ok());
  const auto count = Count(*session,
                           "SELECT COUNT(*) FROM promos o WHERE o.pm_id NOT IN "
                           "(SELECT i.fl_row FROM fleet i, zones z WHERE i.fl_row > o.pm_id "
                           "AND EXISTS (SELECT 1 FROM cities c WHERE c.ct_id = z.zn_city))");
  ASSERT_TRUE(count.ok()) << count.status();
  EXPECT_EQ(*count, 0);
}

TEST(Session, EmptyKeyedMembershipProbeSkipsBothBuilds) {
  auto session = engine::Session::Make({.threads = 1, .memory_limit = 1024 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("promos", {Fixture("star/promos.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  for (const auto* input : {"(SELECT pm_id AS y FROM promos)",
                            "(SELECT pm_id % 2 AS y FROM promos WHERE pm_id > 0 ORDER BY y)",
                            "(SELECT CAST(fl_row * 10000 AS SMALLINT) AS y FROM fleet LIMIT 0)"}) {
    SCOPED_TRACE(input);
    const auto count =
        Count(*session, std::format("SELECT COUNT(*) FROM {} o WHERE o.y IN "
                                    "(SELECT i.fl_row FROM fleet i WHERE i.fl_zone = o.y) "
                                    "OR o.y = 0",
                                    input));
    ASSERT_TRUE(count.ok()) << count.status();
    EXPECT_EQ(*count, 0);
  }
  const auto checked_outer = session->Explain(
      "SELECT COUNT(*) FROM (SELECT CAST(pm_id AS SMALLINT) AS y FROM promos ORDER BY y) o "
      "WHERE o.y IN (SELECT i.fl_row FROM fleet i WHERE i.fl_zone = o.y) OR o.y = 0");
  ASSERT_TRUE(checked_outer.ok()) << checked_outer.status();
  EXPECT_FALSE(checked_outer->contains("Limit 0")) << *checked_outer;
}

TEST(Session, KeyedMembershipMarkRejectsUnprovedProbeKeysAndInputs) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  for (const auto& [probe, set, reason] : std::to_array<std::array<std::string_view, 3>>({
           {"CAST(o.fl_row * 10000 AS SMALLINT)",
            "SELECT i.fl_row FROM fleet i WHERE i.fl_zone = o.fl_zone",
            "potentially failing probe"},
           {"o.fl_row",
            "SELECT i.fl_row FROM fleet i WHERE "
            "i.fl_zone = CAST(o.fl_row * 10000 AS SMALLINT)",
            "potentially failing expression"},
           {"o.fl_row",
            "SELECT i.fl_row FROM fleet i WHERE "
            "CAST(i.fl_row * 10000 AS SMALLINT) = o.fl_zone",
            "potentially failing expression"},
           {"o.fl_row",
            "SELECT i.fl_row FROM (SELECT fl_row, fl_zone FROM fleet LIMIT 5) i "
            "WHERE i.fl_zone = o.fl_zone",
            "dependent set input"},
           {"o.fl_row",
            "SELECT COALESCE(CAST(i.fl_row * 10000 AS SMALLINT), o.fl_row) FROM fleet i "
            "WHERE i.fl_zone = o.fl_zone",
            "potentially failing mixed projection"},
           {"o.fl_row",
            "SELECT DISTINCT i.fl_row FROM fleet i WHERE i.fl_zone = o.fl_zone "
            "AND i.fl_row < o.fl_row",
            "no inner equivalent"},
           {"o.fl_row",
            "SELECT i.fl_row FROM fleet i WHERE i.fl_zone = o.fl_zone "
            "AND EXISTS (SELECT 1 FROM fleet f WHERE f.fl_zone = i.fl_zone)",
            "potentially failing set input"},
           {"o.fl_row",
            "SELECT i.fl_row FROM fleet i WHERE i.fl_zone = o.fl_zone "
            "AND i.fl_row = (SELECT f.fl_row FROM fleet f)",
            "potentially failing set input"},
           {"o.fl_row",
            "SELECT i.fl_row FROM fleet i JOIN fleet f ON i.fl_zone = f.fl_zone "
            "AND CAST(i.fl_row * 10000 AS SMALLINT) = f.fl_row WHERE i.fl_zone = o.fl_zone",
            "potentially failing set input"},
           {"o.fl_row",
            "SELECT i.fl_row FROM fleet i WHERE i.fl_zone = o.fl_zone "
            "ORDER BY CAST(i.fl_row * 10000 AS SMALLINT)",
            "ORDER BY item"},
       })) {
    const std::string sql = std::format(
        "SELECT COUNT(*) FROM fleet o WHERE {} NOT IN ({}) OR o.fl_row = 0", probe, set);
    SCOPED_TRACE(sql);
    const auto result = session->Execute(sql);
    ASSERT_FALSE(result.ok());
    const auto detail = plan::GetSqlError(result.status());
    ASSERT_NE(detail, nullptr) << result.status();
    EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kUnsupported);
    const auto span = detail->span();
    EXPECT_EQ(sql.substr(span.offset, span.length), "NOT IN");
    EXPECT_TRUE(result.status().message().contains(reason)) << result.status();
  }
}

TEST(Session, CorrelatedAggregateFilterRefusesUnsafeDirectEvaluation) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  for (const char* query : {
           "SELECT (SELECT COUNT(*) FILTER (WHERE CAST(i.i32 AS SMALLINT) > o.i16) "
           "FROM edge i WHERE i.id = o.id) FROM edge o WHERE o.id = 4",
           "SELECT (SELECT SUM(CAST(i.i32 AS SMALLINT)) FILTER (WHERE i.id >= o.id) "
           "FROM edge i WHERE i.id = o.id) FROM edge o WHERE o.id = 4",
           "SELECT (SELECT COUNT(i.v) FILTER (WHERE i.id >= o.id) "
           "FROM (SELECT id, CAST(i32 AS SMALLINT) AS v FROM edge) i "
           "WHERE i.id = o.id) FROM edge o WHERE o.id = 4",
           "SELECT (SELECT COUNT(CASE WHEN "
           "(SELECT j.id FROM edge j WHERE j.i16 IS NOT DISTINCT FROM i.i16) > 0 "
           "THEN i.id END) FILTER (WHERE i.id >= o.id) FROM edge i WHERE i.id = o.id) "
           "FROM edge o WHERE o.id = 1",
           "SELECT (SELECT COUNT(*) FILTER (WHERE i.id >= o.id AND "
           "(SELECT j.i16 FROM edge j) > 0) FROM edge i WHERE i.id = o.id) FROM edge o",
           "SELECT (SELECT COUNT(*) FILTER (WHERE i.id >= o.id AND "
           "CAST(i.i32 AS SMALLINT) IN (SELECT j.i16 FROM edge j)) "
           "FROM edge i WHERE i.id = o.id) FROM edge o WHERE o.id = 4",
           "SELECT (SELECT COUNT(CASE WHEN CAST(i.i32 AS SMALLINT) IN "
           "(SELECT j.i16 FROM edge j) THEN i.id END) FILTER (WHERE i.id >= o.id) "
           "FROM edge i WHERE i.id = o.id) FROM edge o WHERE o.id = 4",
           "SELECT (SELECT SUM(CAST(i.id AS HUGEINT)) FILTER (WHERE i.id >= o.id) "
           "FROM edge i WHERE i.id = o.id) FROM edge o WHERE o.id = 4",
           "SELECT (SELECT COUNT(i.id) FILTER (WHERE o.id >= 0 OR "
           "CAST(o.i32 AS SMALLINT) > 0) FROM edge i) FROM edge o WHERE o.id = 4",
           "SELECT (SELECT COUNT(*) FILTER (WHERE i.id >= o.id AND "
           "(SELECT j.id FROM edge j WHERE j.i16 IS NOT DISTINCT FROM i.i16 LIMIT 2) > 0) "
           "FROM edge i WHERE i.id = o.id) FROM edge o WHERE o.id = 4",
       }) {
    const auto result = session->Execute(query);
    ASSERT_FALSE(result.ok()) << query;
    const auto detail = plan::GetSqlError(result.status());
    ASSERT_NE(detail, nullptr) << result.status();
    EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kUnsupported) << result.status();
    EXPECT_TRUE(result.status().message().contains("potentially failing FILTER evaluation"))
        << result.status();
  }
}

TEST(Session, BindingOnlyAggregateFilterFitsWithoutAProduct) {
  auto session = engine::Session::Make({.threads = 1, .memory_limit = int64_t{4} * 1024 * 1024});
  ASSERT_TRUE(session.ok()) << session.status();
  ASSERT_TRUE((*session)->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  for (const std::string_view argument : {"i.fl_row", "CAST(i.fl_row AS BIGINT)"}) {
    const auto count =
        Count(**session, std::format("SELECT COUNT(*) FROM fleet o WHERE "
                                     "(SELECT SUM({}) FILTER (WHERE NOT (o.fl_row < 1)) "
                                     "FROM fleet i) IS NOT NULL",
                                     argument));
    ASSERT_TRUE(count.ok()) << argument << ": " << count.status();
    EXPECT_EQ(*count, 7487);
  }
  const auto extremes = Count(**session,
                              "SELECT COUNT(*) FROM fleet o WHERE o.fl_row = "
                              "(SELECT MIN(o.fl_row) FILTER (WHERE i.fl_row > 0) FROM fleet i)");
  ASSERT_TRUE(extremes.ok()) << extremes.status();
  EXPECT_EQ(*extremes, 7488);
}

TEST(Session, CorrelatedAggregateFilterRefusesObservingTheSignOfBindingZero) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("floats", {Fixture("floats.parquet")}).ok());
  for (const std::string_view predicate : {"1 / o.v > 0", "NOT (1 / o.v > 0)"}) {
    const auto result = session->Execute(std::format(
        "SELECT o.id, (SELECT COUNT(i.id) FILTER (WHERE {}) FROM edge i) "
        "FROM (SELECT id, CAST(f AS DOUBLE) AS v FROM floats) o WHERE o.v = 0 ORDER BY o.id",
        predicate));
    ASSERT_FALSE(result.ok()) << predicate;
    const auto detail = plan::GetSqlError(result.status());
    ASSERT_NE(detail, nullptr) << result.status();
    EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kUnsupported);
  }
  const auto projection = session->Execute(
      "SELECT o.id, (SELECT o.v FROM edge i HAVING COUNT(*) > 0) "
      "FROM (SELECT id, CAST(f AS DOUBLE) AS v FROM floats) o WHERE o.v = 0 ORDER BY o.id");
  ASSERT_FALSE(projection.ok());
  const auto detail = plan::GetSqlError(projection.status());
  ASSERT_NE(detail, nullptr);
  EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kUnsupported);
}

TEST(Session, KeyedMembershipMarkRejectsUnsupportedPlacement) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  for (const auto& [sql, reason] :
       {std::pair{"SELECT COUNT(*) FROM fleet o JOIN fleet m ON o.fl_row = m.fl_row AND "
                  "(o.fl_row IN (SELECT i.fl_row FROM fleet i WHERE i.fl_zone = o.fl_zone) "
                  "OR m.fl_row = 0) FULL JOIN fleet f ON f.fl_row = m.fl_row",
                  "FULL JOIN's left input"},
        std::pair{"SELECT COUNT(*) FROM fleet o WHERE EXISTS (SELECT 1 FROM fleet m "
                  "WHERE m.fl_row = o.fl_row AND (m.fl_row IN (SELECT i.fl_row FROM fleet i "
                  "WHERE i.fl_zone = m.fl_zone AND EXISTS "
                  "(SELECT 1 FROM edge e WHERE e.id = o.fl_row)) OR m.fl_row = 0))",
                  "further out than the enclosing one"},
        std::pair{"SELECT COUNT(*) FROM edge o WHERE o.i32 IN (SELECT i.i32 FROM edge i "
                  "WHERE i.i16 = o.i16 AND 1.0/o.d < i.i32) OR o.id = 0",
                  "sign of a binding's zero"},
        std::pair{"SELECT COUNT(*) FROM edge o WHERE EXISTS (SELECT 1 FROM edge m "
                  "WHERE m.i16 = o.i16 AND o.i32 NOT IN "
                  "(SELECT i.i32 FROM edge i WHERE i.i16 = m.i16))",
                  "a correlated subquery of NOT IN"}}) {
    SCOPED_TRACE(sql);
    const auto result = session->Execute(sql);
    ASSERT_FALSE(result.ok());
    const auto detail = plan::GetSqlError(result.status());
    ASSERT_NE(detail, nullptr);
    EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kUnsupported);
    EXPECT_TRUE(result.status().message().contains(reason)) << result.status();
  }
}

TEST(Session, DistantMembershipMarkReadsOnlyTheMatchingMiddleRows) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  const auto profile = session->ExplainAnalyze(
      "SELECT COUNT(*) FROM fleet o WHERE EXISTS (SELECT 1 FROM fleet m "
      "WHERE m.fl_row = o.fl_row AND (m.fl_row IN (SELECT i.fl_row FROM fleet i "
      "WHERE i.fl_zone = m.fl_zone AND i.fl_model = o.fl_model) OR m.fl_row = 0))");
  ASSERT_TRUE(profile.ok()) << profile.status();
  ASSERT_NE(profile->root, nullptr);
  std::vector<int64_t> rows;
  const auto walk = [&](const auto& self, const exec::ProfileNode& node) -> void {
    if (node.name() == "HashJoin" && node.detail().contains("Join MARK")) {
      rows.push_back(node.rows());
    }
    for (const auto* child : node.children()) {
      self(self, *child);
    }
  };
  walk(walk, *profile->root);
  ASSERT_FALSE(rows.empty());
  for (const int64_t count : rows) {
    EXPECT_LE(count, 7488);
  }
}

TEST(Session, PaddedExistenceUsesOneIndependentWitnessWithinTheMemoryBudget) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{4} * 1024 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  const std::string sql =
      "SELECT COUNT(*) FROM fleet o WHERE EXISTS (SELECT r.id FROM fleet l LEFT JOIN "
      "(SELECT i.id FROM edge i WHERE i.id = o.fl_row) r ON l.fl_row = r.id)";
  const auto count = Count(*session, sql);
  ASSERT_TRUE(count.ok()) << count.status();
  EXPECT_EQ(*count, 7488);
}

TEST(Session, UnorderedRowNumberFitsWithoutASortLayout) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{128} * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  const auto result = session->Execute("SELECT ROW_NUMBER() OVER () FROM fleet LIMIT 1");
  ASSERT_TRUE(result.ok()) << result.status();
  ASSERT_EQ(result->table->num_rows(), 1);
  const auto& values = result->table->column(0)->chunk(0);
  EXPECT_EQ(static_cast<const arrow::Int64Array&>(*values).Value(0), 1);
}

TEST(Session, IndependentScalarOrderingMakesAllRowsPeers) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  for (const auto& [function, expected] : {std::pair{"ROW_NUMBER", 12}, std::pair{"RANK", 1}}) {
    const auto value =
        Count(*session, std::format("SELECT MAX(r) FROM (SELECT {}() OVER "
                                    "(ORDER BY (SELECT MAX(i.id) FROM edge i)) AS r FROM edge) t",
                                    function));
    ASSERT_TRUE(value.ok()) << value.status();
    EXPECT_EQ(*value, expected);
  }
}

TEST(Session, WindowSubqueryDiagnosticsUseTheOperandOwner) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  for (const auto& [query, owner] :
       {std::pair{"SELECT COUNT(EXISTS (SELECT 1 FROM edge)) OVER () FROM edge", "W11b"},
        std::pair{"SELECT RANK() OVER (ORDER BY o.id IN (SELECT id FROM edge)) FROM edge o",
                  "W11b"},
        std::pair{"SELECT (SELECT COUNT(*) FILTER "
                  "(WHERE EXISTS (SELECT 1 FROM edge i WHERE i.i16 = o.i16)) OVER () "
                  "FROM edge m) FROM edge o",
                  "outside its window block"},
        std::pair{"SELECT o.id, RANK() OVER (ORDER BY "
                  "(SELECT i.id FROM edge i WHERE CAST(i.i32 AS SMALLINT) = o.i16)) "
                  "FROM edge o WHERE o.i16 IS NULL ORDER BY o.id",
                  "potentially failing computation"},
        std::pair{"SELECT RANK() OVER () + "
                  "(SELECT i.id FROM edge i WHERE CAST(i.i32 AS SMALLINT) = o.i16) "
                  "FROM edge o WHERE o.i16 IS NULL",
                  "potentially failing computation"},
        std::pair{"SELECT COUNT(*) FILTER (WHERE EXISTS "
                  "(SELECT 1 FROM edge i WHERE CAST(i.i32 AS SMALLINT) = o.i16)) "
                  "OVER () FROM edge o WHERE o.i16 IS NULL",
                  "potentially failing computation"},
        std::pair{"SELECT o.id, RANK() OVER (ORDER BY "
                  "(SELECT a.id FROM edge a LEFT JOIN edge b ON a.id = b.id AND a.i16 + b.i16 > 0 "
                  "WHERE a.i16 = o.i16)) FROM edge o WHERE o.i16 IS NULL ORDER BY o.id",
                  "potentially failing computation"},
        std::pair{"SELECT o.id, RANK() OVER (ORDER BY "
                  "(SELECT x.n FROM (SELECT d.i16 AS k, SUM(d.n) AS n FROM "
                  "(SELECT i16, 90000000000000000000000000000000000000 AS n FROM edge) d "
                  "GROUP BY d.i16) x WHERE x.k = o.i16)) "
                  "FROM edge o WHERE o.i16 IS NULL ORDER BY o.id",
                  "potentially failing computation"},
        std::pair{"SELECT o.id, RANK() OVER (ORDER BY "
                  "(SELECT x.s FROM (SELECT i.i16 AS k, (SELECT j.id FROM edge j "
                  "WHERE j.i16 IS NOT DISTINCT FROM i.i16) AS s FROM edge i) x "
                  "WHERE x.k = o.i16)) FROM edge o WHERE o.i16 IS NULL ORDER BY o.id",
                  "potentially failing computation"}}) {
    const auto result = session->Execute(query);
    ASSERT_FALSE(result.ok()) << query;
    const auto detail = plan::GetSqlError(result.status());
    ASSERT_NE(detail, nullptr) << result.status();
    EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kUnsupported) << result.status();
    EXPECT_TRUE(result.status().message().contains(owner)) << result.status();
  }
}

TEST(Session, CorrelatedWindowInputsRefuseFloatingBindings) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("floats", {Fixture("floats.parquet")}).ok());
  for (const char* query : {
           "SELECT o.id, COUNT(*) FILTER (WHERE EXISTS (SELECT 1 FROM edge WHERE 1 / o.v > 0)) "
           "OVER () FROM (SELECT id, CAST(f AS DOUBLE) AS v FROM floats) o "
           "WHERE o.v = 0 ORDER BY o.id",
           "SELECT o.id, SUM(o.id + (SELECT COUNT(*) FILTER "
           "(WHERE EXISTS (SELECT 1 FROM edge WHERE 1 / i.v > 0)) "
           "FROM (SELECT id, CAST(f AS DOUBLE) AS v FROM floats WHERE f = 0) i WHERE i.id > o.id)) "
           "OVER () FROM edge o WHERE o.id < 2 ORDER BY o.id",
           "SELECT RANK() OVER () + (SELECT COUNT(*) FROM edge i WHERE i.id > o.v) "
           "FROM (SELECT CAST(f AS DOUBLE) AS v FROM floats) o WHERE o.v = 0",
           "SELECT RANK() OVER () + (SELECT COUNT(*) FROM edge i WHERE i.id > o.v) "
           "FROM (SELECT CAST(f AS DOUBLE) AS v FROM floats) o WHERE o.v = 0 GROUP BY o.v",
       }) {
    const auto result = session->Execute(query);
    ASSERT_FALSE(result.ok()) << query;
    const auto detail = plan::GetSqlError(result.status());
    ASSERT_NE(detail, nullptr) << result.status();
    EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kUnsupported) << result.status();
    EXPECT_TRUE(result.status().message().contains("non-floating bindings")) << result.status();
  }
}

TEST(Session, EnclosingWindowFilterRequiresSupportedBindingEvaluation) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("floats", {Fixture("floats.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("decimals", {Fixture("decimals.parquet")}).ok());
  for (const auto& [query, message] : {
           std::pair{"SELECT (SELECT SUM(CAST(i.i16 AS HUGEINT)) FILTER (WHERE i.id < o.id) "
                     "OVER () FROM edge i LIMIT 1) FROM edge o",
                     "W11g/SQ17"},
           std::pair{"SELECT (SELECT VAR_POP(i.i16) FILTER (WHERE i.id < o.id) "
                     "OVER (ORDER BY i.id ROWS UNBOUNDED PRECEDING) FROM edge i LIMIT 1) "
                     "FROM edge o",
                     "W11g/SQ17"},
           std::pair{"SELECT (SELECT MIN(i.d) OVER () FROM edge i WHERE i.id <= o.id LIMIT 1) "
                     "FROM edge o",
                     "W11g/SQ17"},
           std::pair{"SELECT (SELECT AVG(i.d) OVER () FROM edge i WHERE i.id <= o.id LIMIT 1) "
                     "FROM edge o",
                     "W11g/SQ17"},
           std::pair{"SELECT (SELECT DISTINCT SUM(i.d38_10) OVER () "
                     "FROM decimals i WHERE i.id <= o.id) FROM edge o",
                     "W11g/SQ17"},
           std::pair{"SELECT (SELECT AVG(i.d38_10) OVER (ORDER BY i.id ROWS UNBOUNDED PRECEDING) "
                     "FROM decimals i WHERE i.id <= o.id ORDER BY i.id DESC LIMIT 1) FROM edge o",
                     "W11g/SQ17"},
           std::pair{"SELECT (SELECT COUNT(*) FILTER (WHERE CAST(i.i32 AS SMALLINT) = o.i16) "
                     "OVER () FROM edge i) FROM edge o WHERE o.i16 IS NULL",
                     "W11g/SQ17"},
           std::pair{"SELECT (SELECT COUNT(*) FILTER (WHERE i.id > o.v) OVER () FROM edge i) "
                     "FROM (SELECT CAST(f AS DOUBLE) AS v FROM floats) o",
                     "unsupported binding type or scope"},
       }) {
    const auto result = session->Execute(query);
    ASSERT_FALSE(result.ok()) << query;
    const auto detail = plan::GetSqlError(result.status());
    ASSERT_NE(detail, nullptr) << result.status();
    EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kUnsupported) << result.status();
    EXPECT_TRUE(result.status().message().contains(message)) << result.status();
  }
}

TEST(Session, WindowMembershipRequiresSafeBindingEvaluation) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  for (const auto& [query, reason] : {
           std::pair{"SELECT o.id FROM edge o WHERE EXISTS "
                     "(SELECT DISTINCT SUM(i.d) OVER () FROM edge i WHERE i.id <= o.id OFFSET 1)",
                     "W11g/SQ17"},
           std::pair{"SELECT o.id FROM edge o WHERE o.i16 IN "
                     "(SELECT MIN(CAST(i.i32 AS SMALLINT)) OVER () FROM edge i WHERE i.id <= o.id)",
                     "W11g/SQ17"},
           std::pair{"SELECT o.id FROM edge o WHERE EXISTS "
                     "(SELECT RANK() OVER (ORDER BY i.id) FROM edge i WHERE i.d = o.d)",
                     "unsupported binding type or scope"},
           std::pair{"SELECT o.id FROM edge o WHERE o.i16 IN "
                     "(SELECT MIN(i.i16) OVER () FROM edge i WHERE i.d = o.d)",
                     "unsupported binding type or scope"},
           std::pair{"SELECT o.id FROM edge o WHERE o.d IN "
                     "(SELECT MIN(i.i16) OVER () FROM edge i WHERE i.id <= o.id)",
                     "no DOUBLE join keys"},
           std::pair{"SELECT o.id FROM edge o WHERE EXISTS "
                     "(SELECT RANK() OVER (ORDER BY CAST(i.i32 AS SMALLINT)) "
                     "FROM edge i WHERE i.id <= o.id)",
                     "W11g/SQ17"},
       }) {
    const auto result = session->Execute(query);
    ASSERT_FALSE(result.ok()) << query;
    const auto detail = plan::GetSqlError(result.status());
    ASSERT_NE(detail, nullptr) << result.status();
    EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kUnsupported) << result.status();
    EXPECT_TRUE(result.status().message().contains(reason)) << result.status();
  }
}

TEST(Session, WindowMembershipUsesKeyedLookupsAndReducesRepeatedValues) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{4} * 1024 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  const auto expected = Count(*session, "SELECT COUNT(*) FROM fleet");
  ASSERT_TRUE(expected.ok()) << expected.status();
  const std::string mark =
      "SELECT CAST(SUM(m) AS BIGINT) FROM "
      "(SELECT CASE WHEN o.fl_row IN (SELECT MIN(i.fl_row) OVER (PARTITION BY i.fl_row) "
      "FROM fleet i WHERE i.fl_zone = o.fl_zone) THEN 1 ELSE 0 END m FROM fleet o) s";
  const auto plan = session->Explain(mark);
  ASSERT_TRUE(plan.ok()) << plan.status();
  EXPECT_TRUE(plan->contains("Join MARK")) << *plan;
  const auto marked = Count(*session, mark);
  ASSERT_TRUE(marked.ok()) << marked.status();
  EXPECT_EQ(*marked, *expected);
  const std::string ordinals =
      "SELECT CAST(SUM(m) AS BIGINT) FROM "
      "(SELECT CASE WHEN o.fl_row IN (SELECT ROW_NUMBER() OVER (ORDER BY i.fl_zone) "
      "FROM fleet i WHERE i.fl_zone = o.fl_zone) THEN 1 ELSE 0 END m FROM fleet o) s";
  const auto ordinal_plan = session->Explain(ordinals);
  ASSERT_TRUE(ordinal_plan.ok()) << ordinal_plan.status();
  EXPECT_TRUE(ordinal_plan->contains("Join MARK")) << *ordinal_plan;
  const auto range_count = Count(*session,
                                 "SELECT COUNT(*) FROM fleet o WHERE o.fl_row BETWEEN 1 "
                                 "AND (SELECT COUNT(*) FROM fleet i "
                                 "WHERE i.fl_zone = o.fl_zone)");
  ASSERT_TRUE(range_count.ok()) << range_count.status();
  const auto ordinal_count = Count(*session, ordinals);
  ASSERT_TRUE(ordinal_count.ok()) << ordinal_count.status();
  EXPECT_EQ(*ordinal_count, *range_count);
  const auto tied_plan = session->Explain(
      "SELECT CASE WHEN o.fl_row IN "
      "(SELECT CASE WHEN i.fl_row = 0 THEN ROW_NUMBER() OVER (ORDER BY i.fl_zone) "
      "ELSE i.fl_row END FROM fleet i WHERE i.fl_zone = o.fl_zone) THEN 1 ELSE 0 END FROM fleet o");
  ASSERT_TRUE(tied_plan.ok()) << tied_plan.status();
  EXPECT_FALSE(tied_plan->contains("Join MARK")) << *tied_plan;
  EXPECT_TRUE(tied_plan->contains("membership_candidate")) << *tied_plan;

  for (const char* fn : {"MIN", "SUM"}) {
    const auto sql = std::format(
        "SELECT COUNT(*) FROM fleet o WHERE o.fl_row IN "
        "(SELECT {}(i.fl_row) FILTER (WHERE i.fl_row = o.fl_row) OVER () FROM fleet i)",
        fn);
    const auto reduced_plan = session->Explain(sql);
    ASSERT_TRUE(reduced_plan.ok()) << reduced_plan.status();
    EXPECT_FALSE(reduced_plan->contains("Window [")) << *reduced_plan;
    const auto reduced = Count(*session, sql);
    ASSERT_TRUE(reduced.ok()) << reduced.status();
    EXPECT_EQ(*reduced, *expected);
  }
  const std::string inequality =
      "SELECT COUNT(*) FROM fleet o WHERE o.fl_row < 64 AND o.fl_row IN "
      "(SELECT COUNT(*) FILTER (WHERE i.fl_row < o.fl_row) OVER () FROM fleet i)";
  const auto inequality_plan = session->Explain(inequality);
  ASSERT_TRUE(inequality_plan.ok()) << inequality_plan.status();
  EXPECT_FALSE(inequality_plan->contains("Window [")) << *inequality_plan;
  const auto counted = Count(*session, inequality);
  ASSERT_TRUE(counted.ok()) << counted.status();
  EXPECT_EQ(*counted, 64);
}

TEST(Session, WindowMembershipExistsSkipsOffsetPastOneDistinctValue) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{4} * 1024 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  const auto rows = Count(*session, "SELECT COUNT(*) FROM fleet");
  ASSERT_TRUE(rows.ok()) << rows.status();
  constexpr std::string_view kSet =
      "(SELECT DISTINCT MAX(i.fl_row) OVER () FROM fleet i WHERE i.fl_row > o.fl_row OFFSET 1)";
  for (const auto& [query, expected] : {
           std::pair{std::format("SELECT COUNT(*) FROM fleet o WHERE EXISTS {}", kSet), int64_t{0}},
           std::pair{std::format("SELECT COUNT(*) FROM fleet o WHERE NOT EXISTS {}", kSet), *rows},
           std::pair{std::format("SELECT CAST(SUM(m) AS BIGINT) FROM "
                                 "(SELECT CASE WHEN EXISTS {} THEN 1 ELSE 0 END m FROM fleet o) s",
                                 kSet),
                     int64_t{0}},
       }) {
    const auto plan = session->Explain(query);
    ASSERT_TRUE(plan.ok()) << plan.status();
    EXPECT_FALSE(plan->contains("Window [")) << *plan;
    EXPECT_FALSE(plan->contains("Join ")) << *plan;
    const auto count = Count(*session, query);
    ASSERT_TRUE(count.ok()) << count.status();
    EXPECT_EQ(*count, expected);
  }
}

TEST(Session, WindowMembershipExistsSkipsAWindowWithUnusedValues) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{8} * 1024 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  for (const char* offset : {"", " OFFSET 1"}) {
    const auto query = std::format(
        "SELECT COUNT(*) FROM fleet o WHERE o.fl_row < 64 AND EXISTS "
        "(SELECT RANK() OVER (ORDER BY i.fl_row) FROM fleet i WHERE i.fl_row >= o.fl_row{})",
        offset);
    const auto plan = session->Explain(query);
    ASSERT_TRUE(plan.ok()) << plan.status();
    EXPECT_FALSE(plan->contains("Window [")) << *plan;
    const auto count = Count(*session, query);
    ASSERT_TRUE(count.ok()) << count.status();
    EXPECT_EQ(*count, 64);
  }
}

TEST(Session, EnclosingWindowFilterAvoidsUnneededBindingProducts) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{4} * 1024 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  for (const auto& [filter, aggregate] : {
           std::pair{"o.fl_row > 3", "COUNT(*) * COUNT(*) FILTER (WHERE fl_row > 3)"},
           std::pair{"o.fl_row > 3 AND o.fl_row < 5000",
                     "COUNT(*) * COUNT(*) FILTER (WHERE fl_row > 3 AND fl_row < 5000)"},
           std::pair{"i.fl_row = o.fl_row", "COUNT(*)"},
       }) {
    const auto expected = Count(*session, std::format("SELECT {} FROM fleet", aggregate));
    ASSERT_TRUE(expected.ok()) << expected.status();
    const auto value =
        Count(*session, std::format("SELECT CAST(SUM(n) AS BIGINT) FROM "
                                    "(SELECT (SELECT DISTINCT COUNT(*) FILTER (WHERE {}) "
                                    "OVER () FROM fleet i) AS n FROM fleet o) s",
                                    filter));
    ASSERT_TRUE(value.ok()) << filter << ": " << value.status();
    EXPECT_EQ(*value, *expected) << filter;
  }
}

TEST(Session, EnclosingWindowInequalityCountsWithoutBufferingTheWindow) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{4} * 1024 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  const auto expected =
      Count(*session, "SELECT (COUNT(*) * (COUNT(*) - 1)) // 2 FROM fleet WHERE fl_row < 1024");
  ASSERT_TRUE(expected.ok()) << expected.status();
  const auto result = Count(*session,
                            "SELECT CAST(SUM(n) AS BIGINT) FROM "
                            "(SELECT (SELECT DISTINCT COUNT(*) "
                            "FILTER (WHERE i.fl_row < o.fl_row) OVER () FROM fleet i) n "
                            "FROM fleet o WHERE o.fl_row < 1024) s");
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(*result, *expected);
}

TEST(Session, EnclosingWindowAggregateAvoidsBufferingUnmatchedRows) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{4} * 1024 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  const auto expected = Count(*session, "SELECT CAST(SUM(fl_row) AS BIGINT) FROM fleet");
  ASSERT_TRUE(expected.ok()) << expected.status();
  for (const std::string_view fn : {"SUM", "MIN", "MAX", "AVG"}) {
    const auto result =
        Count(*session, std::format("SELECT CAST(SUM(n) AS BIGINT) FROM "
                                    "(SELECT (SELECT DISTINCT {}(i.fl_row) "
                                    "FILTER (WHERE i.fl_row = o.fl_row) OVER () FROM fleet i) "
                                    "AS n FROM fleet o) s",
                                    fn));
    ASSERT_TRUE(result.ok()) << fn << ": " << result.status();
    EXPECT_EQ(*result, *expected) << fn;
  }
}

TEST(Session, OrderedRowNumberFitsWithinTheWindowMemoryBudget) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{256} * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  const auto sum =
      Count(*session,
            "SELECT CAST(SUM(d.n) AS BIGINT) FROM "
            "(SELECT ROW_NUMBER() OVER (PARTITION BY fl_zone ORDER BY fl_row) AS n FROM fleet) d");
  ASSERT_TRUE(sum.ok()) << sum.status();
  EXPECT_EQ(*sum, 9348768);
}

TEST(Session, LimitedRowNumberWindowsReleaseUnreturnedOrdinals) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{768} * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  std::string sql;
  for (int offset = 0; offset < 16; ++offset) {
    if (offset > 0) {
      sql += " UNION ALL ";
    }
    sql += std::format(
        "SELECT a.n FROM (SELECT ROW_NUMBER() OVER (PARTITION BY fl_zone ORDER BY fl_row) AS n "
        "FROM fleet LIMIT 1 OFFSET {}) a",
        offset);
  }
  const auto result = session->Execute(sql);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(result->table->num_rows(), 16);
}

TEST(Session, OrderedScalarSliceDoesNotSortUnrequestedBindings) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{256} * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  const auto value = Count(*session,
                           "SELECT CAST((SELECT i.fl_model FROM fleet i WHERE i.fl_row = o.id "
                           "ORDER BY i.fl_zone LIMIT 1) AS BIGINT) FROM edge o WHERE o.id = 1");
  ASSERT_TRUE(value.ok()) << value.status();
  EXPECT_EQ(*value, 2);
}

TEST(Session, OrderedScalarSliceRestrictsRepeatedBindings) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{256} * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  const std::string sql =
      "SELECT CAST(SUM(d.v) AS BIGINT) FROM (SELECT (SELECT i.fl_model FROM fleet i "
      "WHERE i.fl_row = o.fl_model ORDER BY i.fl_zone LIMIT 1) AS v FROM fleet o) d";
  const auto plan = session->Explain(sql);
  ASSERT_TRUE(plan.ok()) << plan.status();
  EXPECT_NE(plan->find("fl_row\" >= 1"), std::string::npos) << *plan;
  EXPECT_NE(plan->find("fl_row\" <= 24"), std::string::npos) << *plan;
  const auto value = Count(*session, sql);
  ASSERT_TRUE(value.ok()) << value.status();
  EXPECT_EQ(*value, 93600);
}

TEST(Session, OrderedScalarSlicePrefilterKeepsNullsAndSkipsAnOuterLimit) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("zones", {Fixture("star/zones.parquet")}).ok());
  constexpr std::string_view kInner =
      "SELECT i.fl_model FROM (SELECT f.fl_model, f.fl_row, z.zn_id AS k "
      "FROM fleet f LEFT JOIN zones z ON z.zn_id = f.fl_row) i "
      "WHERE i.k IS NOT DISTINCT FROM o.i32 ORDER BY i.fl_row DESC LIMIT 1";
  for (const bool limit : {false, true}) {
    const std::string_view outer =
        limit ? "(SELECT id, i32 FROM edge ORDER BY id LIMIT 12)" : "edge";
    const auto plan = session->Explain(std::format(
        "SELECT o.id, ({}) FROM {} o WHERE o.i32 IS NULL ORDER BY o.id", kInner, outer));
    ASSERT_TRUE(plan.ok()) << plan.status();
    EXPECT_EQ(plan->contains("Join SEMI"), !limit) << *plan;
    EXPECT_TRUE(plan->contains("Window [binding_row_number]")) << *plan;
  }
}

TEST(Session, OrderedScalarSliceSkipsAnUnreachableOffsetAndAVacuousLimit) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{128} * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("zones", {Fixture("star/zones.parquet")}).ok());
  const std::string empty =
      "SELECT COUNT(*) FROM zones o WHERE (SELECT i.fl_model FROM fleet i WHERE i.fl_zone = "
      "o.zn_id "
      "ORDER BY i.fl_row LIMIT 1 OFFSET 9223372036854775807) IS NULL";
  const auto count = Count(*session, empty);
  ASSERT_TRUE(count.ok()) << count.status();
  EXPECT_EQ(*count, 40);
  for (const auto& sql :
       {empty, std::string("SELECT (SELECT i.fl_model FROM fleet i WHERE i.fl_zone = o.zn_id "
                           "ORDER BY i.fl_row LIMIT 9223372036854775807) FROM zones o")}) {
    const auto plan = session->Explain(sql);
    ASSERT_TRUE(plan.ok()) << plan.status();
    EXPECT_FALSE(plan->contains("Window [binding_row_number]")) << *plan;
  }
}

TEST(Session, MixedGroupingExistenceAvoidsUnneededBindingProducts) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{4} * 1024 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  for (const auto& [sql, expected] : {
           std::pair{"SELECT COUNT(*) FROM fleet o WHERE EXISTS "
                     "(SELECT 1 FROM fleet i WHERE o.fl_row >= 0 "
                     "GROUP BY ROLLUP(i.fl_zone) HAVING COUNT(*) > 0)",
                     7488},
           std::pair{"SELECT COUNT(*) FROM fleet o WHERE EXISTS "
                     "(SELECT 1 FROM fleet i WHERE i.fl_row < o.fl_row "
                     "GROUP BY GROUPING SETS ((i.fl_zone), (), ()) OFFSET 1)",
                     7488},
           std::pair{"SELECT COUNT(*) FROM fleet o WHERE EXISTS "
                     "(SELECT 1 FROM fleet i WHERE i.fl_row + 1 = o.fl_row "
                     "GROUP BY ROLLUP(i.fl_zone) HAVING COUNT(*) > 0)",
                     7487},
           std::pair{"SELECT COUNT(*) FROM fleet o WHERE EXISTS "
                     "(SELECT 1 FROM fleet i WHERE i.fl_row < o.fl_row "
                     "GROUP BY ROLLUP(i.fl_zone) HAVING GROUPING(i.fl_zone) = 0)",
                     7487},
           std::pair{"SELECT COUNT(*) FROM fleet o WHERE EXISTS "
                     "(SELECT 1 FROM fleet i WHERE i.fl_row + 1 = o.fl_row "
                     "GROUP BY ROLLUP(i.fl_zone) HAVING GROUPING(i.fl_zone) = 0)",
                     7487},
           std::pair{"SELECT COUNT(*) FROM fleet o WHERE EXISTS "
                     "(SELECT i.fl_zone FROM fleet i WHERE i.fl_row = o.fl_row "
                     "GROUP BY ROLLUP(i.fl_zone) HAVING COUNT(*) > 0 "
                     "UNION ALL SELECT r.fl_zone FROM fleet r)",
                     7488},
           std::pair{"SELECT COUNT(*) FROM fleet o WHERE o.fl_zone IN "
                     "(SELECT i.fl_zone FROM fleet i WHERE i.fl_row < o.fl_row "
                     "GROUP BY ROLLUP(i.fl_zone) HAVING GROUPING(i.fl_zone) = 0)",
                     7485},
           std::pair{"SELECT COUNT(*) FROM fleet o WHERE o.fl_zone NOT IN "
                     "(SELECT i.fl_zone FROM fleet i WHERE i.fl_row < o.fl_row "
                     "GROUP BY ROLLUP(i.fl_zone) HAVING GROUPING(i.fl_zone) = 0)",
                     3},
           std::pair{"SELECT COUNT(*) FROM fleet o WHERE o.fl_row < 0 OR o.fl_zone IN "
                     "(SELECT i.fl_zone FROM fleet i WHERE i.fl_row < o.fl_row "
                     "GROUP BY ROLLUP(i.fl_zone) HAVING GROUPING(i.fl_zone) = 0)",
                     7485},
           std::pair{"SELECT COUNT(*) FROM fleet o WHERE EXISTS "
                     "(SELECT i.fl_zone FROM fleet i WHERE i.fl_row < o.fl_row "
                     "GROUP BY ROLLUP(i.fl_zone) "
                     "UNION ALL SELECT r.fl_zone FROM fleet r WHERE r.fl_row < 0)",
                     7488},
           std::pair{"SELECT COUNT(*) FROM fleet o WHERE EXISTS "
                     "(SELECT o.fl_row FROM fleet r "
                     "UNION ALL SELECT i.fl_row FROM fleet i WHERE i.fl_row = o.fl_row "
                     "AND i.fl_row < 0 GROUP BY ROLLUP(i.fl_row) HAVING COUNT(*) > 0)",
                     7488},
           std::pair{"SELECT COUNT(*) FROM fleet o WHERE EXISTS "
                     "(SELECT r.fl_row FROM fleet r WHERE o.fl_row >= 0 "
                     "UNION ALL SELECT i.fl_row FROM fleet i WHERE i.fl_row = o.fl_row "
                     "AND i.fl_row < 0 GROUP BY ROLLUP(i.fl_row) HAVING COUNT(*) > 0)",
                     7488},
       }) {
    const auto count = Count(*session, sql);
    ASSERT_TRUE(count.ok()) << sql << ": " << count.status();
    EXPECT_EQ(*count, expected) << sql;
  }
}

TEST(Session, MixedGroupingMembershipReusesRepeatedKeylessBindings) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  for (const std::string_view membership : {"o.fl_row NOT IN", "o.fl_row < 0 OR o.fl_zone IN"}) {
    const auto plan = session->Explain(std::format(
        "SELECT COUNT(*) FROM fleet o WHERE o.fl_row < 1600 AND ({} "
        "(SELECT i.fl_zone FROM fleet i WHERE i.fl_zone < o.fl_zone AND i.fl_row < 1600 "
        "GROUP BY ROLLUP(i.fl_zone) HAVING GROUPING(i.fl_zone) = 0))",
        membership));
    ASSERT_TRUE(plan.ok()) << plan.status();
    EXPECT_TRUE(plan->contains("GroupingSets")) << *plan;
  }
}

TEST(Session, MixedGroupingScalarBoundsAnOuterOnlyUnionArm) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{4} * 1024 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  const auto result = session->Execute(
      "SELECT (SELECT r.fl_zone FROM fleet r WHERE o.fl_row >= 0 "
      "UNION ALL SELECT i.fl_zone FROM fleet i WHERE i.fl_row = o.fl_row AND i.fl_row < 0 "
      "GROUP BY ROLLUP(i.fl_zone) HAVING COUNT(*) > 0) FROM fleet o LIMIT 1");
  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(result.status().message().contains("More than one row returned")) << result.status();
}

TEST(Session, GlobalAggregateMembershipRejectsAnUngroupedOuterReference) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  constexpr std::string_view kSql =
      "SELECT COUNT(*) FROM fleet o HAVING COUNT(*) = 0 OR "
      "MIN(o.fl_zone) IN (SELECT i.fl_zone FROM fleet i WHERE i.fl_model = o.fl_zone)";
  const auto result = session->Execute(kSql);
  ASSERT_FALSE(result.ok());
  const auto detail = plan::GetSqlError(result.status());
  ASSERT_NE(detail, nullptr);
  EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kBind);
  EXPECT_EQ(kSql.substr(detail->span().offset, detail->span().length), "o.fl_zone");
  EXPECT_TRUE(result.status().message().contains("must appear in the GROUP BY clause"));
}

TEST(Session, KeylessMembershipRefusesAnUnsafeSetAfterNestedUnnesting) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  for (const auto& [op, item] :
       {std::pair{"NOT IN", "i.fl_row"}, std::pair{"IN", "i.fl_row + 0"}}) {
    SCOPED_TRACE(op);
    const auto sql = std::format(
        "SELECT COUNT(*) FROM fleet o WHERE o.fl_row {} "
        "(SELECT {} FROM fleet i WHERE i.fl_row < o.fl_row "
        "AND CAST(i.fl_model * 10000 AS SMALLINT) > 0 "
        "AND EXISTS (SELECT 1 FROM fleet f WHERE f.fl_row = i.fl_row))",
        op, item);
    const auto result = session->Execute(sql);
    ASSERT_FALSE(result.ok());
    const auto detail = plan::GetSqlError(result.status());
    ASSERT_NE(detail, nullptr) << result.status();
    EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kUnsupported);
    const auto span = detail->span();
    EXPECT_EQ(sql.substr(span.offset, span.length), op);
    EXPECT_TRUE(result.status().message().contains("potentially failing set input"))
        << result.status();
  }
}

TEST(Session, SelectiveAndConstantMembershipProbesFitTheMemoryBudget) {
  auto session = engine::Session::Make({.threads = 1, .memory_limit = 192 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  for (const std::string_view probe :
       {"o.fl_row = 0 AND o.fl_row", "o.fl_row % 7488 = 0 AND o.fl_row",
        "o.fl_row < 4000 AND o.fl_row >= 3999 AND o.fl_row", "0", "o.fl_row % 1"}) {
    SCOPED_TRACE(probe);
    const auto count =
        Count(*session, std::format("SELECT COUNT(*) FROM fleet o WHERE {} NOT IN "
                                    "(SELECT i.fl_row FROM fleet i WHERE o.fl_row >= 0)",
                                    probe));
    ASSERT_TRUE(count.ok()) << count.status();
    EXPECT_EQ(*count, 0);
  }
}

TEST(Session, DeferredMembershipMarksRestrictCandidatePairs) {
  auto session = engine::Session::Make({.threads = 1, .memory_limit = 512 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  const auto fleet = [](std::string_view columns, std::string_view filter) {
    return std::format("(SELECT {} FROM fleet WHERE {})", columns, filter);
  };
  const auto outer = fleet("fl_row AS id, CASE WHEN fl_row = 1024 THEN NULL ELSE fl_row END AS v",
                           "fl_row >= 1024 AND fl_row < 2048");
  const auto inner =
      fleet("fl_row AS k, CASE WHEN fl_row = 0 THEN NULL ELSE fl_row END AS v", "fl_row < 1024");
  const auto required = fleet("fl_row AS k", "fl_row < 1024");
  struct ProfileCase {
    std::string_view item;
    std::string_view source;
    std::string_view predicate;
    int64_t matches;
    std::vector<int64_t> pairs;
  };
  for (const auto& test : {
           ProfileCase{.item = "COALESCE(i.k, o.id)",
                       .source = required,
                       .predicate = "i.k <= o.id",
                       .matches = 0,
                       .pairs = {0}},
           ProfileCase{.item = "COALESCE(i.v, o.id)",
                       .source = inner,
                       .predicate = "i.k <= o.id",
                       .matches = 1024,
                       .pairs = {1024}},
           ProfileCase{.item = "COALESCE(i.v, o.id)",
                       .source = inner,
                       .predicate = "i.k > o.id",
                       .matches = 0,
                       .pairs = {1'048'576}},
           ProfileCase{.item = "COALESCE(i.v, o.v)",
                       .source = inner,
                       .predicate = "i.k <= o.id",
                       .matches = 1023,
                       .pairs = {1, 2047}},
           ProfileCase{.item = "COALESCE(o.v, i.v)",
                       .source = inner,
                       .predicate = "i.k <= o.id",
                       .matches = 1023,
                       .pairs = {1, 2047}},
           ProfileCase{.item = "o.id",
                       .source = required,
                       .predicate = "o.id >= 0",
                       .matches = 1024,
                       .pairs = {1024}},
       }) {
    const auto sql = std::format(
        "SELECT COUNT(*) FROM {} o WHERE o.id IN "
        "(SELECT {} FROM {} i WHERE {}) OR o.id < 0",
        outer, test.item, test.source, test.predicate);
    SCOPED_TRACE(sql);
    const auto count = Count(*session, sql);
    ASSERT_TRUE(count.ok()) << count.status();
    EXPECT_EQ(*count, test.matches);
    const auto profile = session->ExplainAnalyze(sql);
    ASSERT_TRUE(profile.ok()) << profile.status();
    ASSERT_NE(profile->root, nullptr);
    std::vector<int64_t> pairs;
    const auto walk = [&](const auto& self, const exec::ProfileNode& node) -> void {
      if (node.name() == "HashJoin" && node.detail().contains("Join MARK")) {
        int64_t visited = 0;
        for (const auto& metric : node.metrics()) {
          if (metric.name == "pairs") {
            visited = metric.value;
          }
        }
        pairs.push_back(visited);
      }
      for (const auto* child : node.children()) {
        self(self, *child);
      }
    };
    walk(walk, *profile->root);
    ASSERT_EQ(pairs.size(), test.pairs.size());
    std::ranges::sort(pairs);
    for (std::size_t i = 0; i < pairs.size(); ++i) {
      EXPECT_LE(pairs[i], test.pairs[i]);
    }
  }

  const auto empty_count = Count(
      *session, std::format("SELECT COUNT(*) FROM "
                            "(SELECT fl_row AS id, fl_row AS v FROM fleet LIMIT 0) o "
                            "WHERE o.id IN (SELECT COALESCE(i.v, o.v) FROM {} i WHERE i.k <= o.id) "
                            "OR o.id < 0",
                            inner));
  ASSERT_TRUE(empty_count.ok()) << empty_count.status();
  EXPECT_EQ(*empty_count, 0);
}

TEST(Session, DeferredMembershipMarkRefusesAnUnsafeOuterSubquery) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  const auto result = session->Execute(
      "SELECT COUNT(*) FROM edge o WHERE EXISTS (SELECT 1 FROM edge x WHERE x.id = o.id "
      "AND CAST(x.i64 AS SMALLINT) > 0) AND (o.i32 IN "
      "(SELECT COALESCE(i.i32, o.i32) FROM edge i WHERE i.i16 = o.i16) OR o.id = 0)");
  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(
      result.status().message().contains("mixed projection over a potentially failing "
                                         "outer input"))
      << result.status();
}

TEST(Session, ProjectionOnlyMembershipMarkUsesOneBuildRow) {
  auto session = engine::Session::Make({.threads = 1, .memory_limit = 96 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  for (const auto& [item, matches] :
       {std::pair{"o.i32", 10}, std::pair{"COALESCE(o.i32, 0)", 10}}) {
    const auto sql = std::format(
        "SELECT COUNT(*) FROM edge o WHERE o.i32 IN (SELECT {} FROM fleet f) OR o.id < 0", item);
    SCOPED_TRACE(sql);
    const auto count = Count(*session, sql);
    ASSERT_TRUE(count.ok()) << count.status();
    EXPECT_EQ(*count, matches);
    const auto profile = session->ExplainAnalyze(sql);
    ASSERT_TRUE(profile.ok()) << profile.status();
    ASSERT_NE(profile->root, nullptr);
    const auto* build = FindNode(*profile->root, "HashBuild");
    ASSERT_NE(build, nullptr);
    EXPECT_EQ(build->rows(), 1);
  }
}

TEST(Session, ProjectionOnlyMembershipMarkHashesBothCoalesceOrders) {
  auto session = engine::Session::Make({.threads = 1, .memory_limit = 512 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  struct TestCase {
    std::string_view item;
    std::string_view inner_value;
    int64_t matches;
    std::string_view probe = "o.id";
  };
  for (const auto& test : {
           TestCase{.item = "COALESCE(i.v, o.id)", .inner_value = "fl_row", .matches = 1024},
           TestCase{.item = "COALESCE(o.v, i.v)", .inner_value = "fl_row", .matches = 1023},
           TestCase{.item = "COALESCE(i.v, o.id)",
                    .inner_value = "CAST(0 AS SMALLINT)",
                    .matches = 1024},
           TestCase{.item = "COALESCE(i.v, o.id)",
                    .inner_value = "fl_row",
                    .matches = 1024,
                    .probe = "CAST(o.id AS BIGINT)"},
       }) {
    const auto sql = std::format(
        "SELECT COUNT(*) FROM (SELECT fl_row AS id, "
        "CASE WHEN fl_row = 1024 THEN NULL ELSE fl_row END AS v "
        "FROM fleet WHERE fl_row >= 1024 AND fl_row < 2048) o WHERE {} IN "
        "(SELECT {} FROM (SELECT CASE WHEN fl_row = 1023 THEN NULL ELSE {} END AS v "
        "FROM fleet WHERE fl_row < 1024) i) OR o.id < 0",
        test.probe, test.item, test.inner_value);
    SCOPED_TRACE(sql);
    const auto count = Count(*session, sql);
    ASSERT_TRUE(count.ok()) << count.status();
    EXPECT_EQ(*count, test.matches);
    const auto profile = session->ExplainAnalyze(sql);
    ASSERT_TRUE(profile.ok()) << profile.status();
    ASSERT_NE(profile->root, nullptr);
    const auto* lookup = FindNode(*profile->root, "HashJoin");
    ASSERT_NE(lookup, nullptr);
    EXPECT_TRUE(lookup->detail().contains("NULL-AWARE MARK"));
    EXPECT_FALSE(lookup->detail().contains("keys=[]"));
    // The profile only publishes a pairs metric when at least one pair was visited.
    for (const auto& metric : lookup->metrics()) {
      if (metric.name == "pairs") {
        EXPECT_EQ(metric.value, 0);
      }
    }
  }
}

TEST(Session, ProjectionOnlyMembershipMarkKeepsCandidateLookupForASmallProbe) {
  auto session = engine::Session::Make({.threads = 1, .memory_limit = 256 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  const auto count = Count(
      *session,
      "SELECT COUNT(*) FROM (SELECT id, CASE WHEN id < 0 THEN NULL ELSE id END AS v FROM edge) o "
      "WHERE o.id IN (SELECT COALESCE(o.v, i.fl_row) FROM fleet i) OR o.id < 0");
  ASSERT_TRUE(count.ok()) << count.status();
  EXPECT_EQ(*count, 12);
}

TEST(Session, DeferredMembershipMarkKeepsTheKeylessBuildForASmallProbe) {
  auto session = engine::Session::Make({.threads = 1, .memory_limit = 384 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  const auto count = Count(
      *session,
      "SELECT COUNT(*) FROM (SELECT id, CASE WHEN id >= 0 THEN NULL ELSE id END AS v FROM edge) o "
      "WHERE o.id NOT IN (SELECT COALESCE(i.v, o.v) "
      "FROM (SELECT fl_row AS k, CASE WHEN fl_row >= 0 THEN NULL ELSE fl_row END AS v "
      "FROM fleet WHERE fl_row < 7488) i WHERE i.k <= o.id) OR o.id < 0");
  ASSERT_TRUE(count.ok()) << count.status();
  EXPECT_EQ(*count, 0);
}

TEST(Session, DeferredMembershipMarkAvoidsGroupingNonNullItemsOnUniqueKeys) {
  auto session = engine::Session::Make({.threads = 1, .memory_limit = 1024 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  const auto count =
      Count(*session,
            "SELECT COUNT(*) FROM edge o WHERE o.i32 IN (SELECT COALESCE(i.v, 0) "
            "FROM (SELECT fl_row AS k, CASE WHEN fl_row = 0 THEN NULL ELSE fl_row END AS v "
            "FROM fleet) i WHERE i.k = o.id) OR o.id < 0");
  ASSERT_TRUE(count.ok()) << count.status();
  EXPECT_EQ(*count, 0);
}

TEST(Session, AComputedKeylessScalarOperandFitsTheMemoryBudget) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = 4 * 1024 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  ASSERT_TRUE(
      session->RegisterParquet("hits_like_required", {Fixture("hits_like_required.parquet")}).ok());
  const auto actual = session->Execute(
      "SELECT o.fl_row, (SELECT COUNT(*) FROM "
      "(SELECT URL FROM hits_like_required ORDER BY URL LIMIT 512) i "
      "WHERE strlen(lower(i.URL)) < o.fl_row) AS n "
      "FROM fleet o WHERE o.fl_row < 512 ORDER BY 1");
  ASSERT_TRUE(actual.ok()) << actual.status();
  const auto expected = session->Execute(
      "SELECT o.fl_row, (SELECT COUNT(*) FROM "
      "(SELECT strlen(lower(URL)) AS len FROM "
      "(SELECT URL FROM hits_like_required ORDER BY URL LIMIT 512) src) i "
      "WHERE i.len < o.fl_row) AS n "
      "FROM fleet o WHERE o.fl_row < 512 ORDER BY 1");
  ASSERT_TRUE(expected.ok()) << expected.status();
  ASSERT_EQ(actual->table->num_rows(), 512);
  EXPECT_TRUE(actual->table->Equals(*expected->table));
}

TEST(Session, KeylessScalarDomainProjectsDirectStringLengthWithinTheMemoryBudget) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = 4 * 1024 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  ASSERT_TRUE(
      session->RegisterParquet("hits_like_required", {Fixture("hits_like_required.parquet")}).ok());
  const auto actual = session->Execute(
      "SELECT o.fl_row, (SELECT COUNT(*) FROM "
      "(SELECT URL FROM hits_like_required ORDER BY URL LIMIT 512) i "
      "WHERE strlen(i.URL) < MAX(o.fl_row) * 2) AS n "
      "FROM fleet o WHERE o.fl_row < 512 GROUP BY o.fl_row ORDER BY o.fl_row");
  ASSERT_TRUE(actual.ok()) << actual.status();
  const auto control = session->Execute(
      "SELECT o.fl_row, (SELECT COUNT(*) FROM "
      "(SELECT strlen(URL) AS len FROM "
      "(SELECT URL FROM hits_like_required ORDER BY URL LIMIT 512) src) i "
      "WHERE i.len < MAX(o.fl_row) * 2) AS n "
      "FROM fleet o WHERE o.fl_row < 512 GROUP BY o.fl_row ORDER BY o.fl_row");
  ASSERT_TRUE(control.ok()) << control.status();
  ASSERT_EQ(actual->table->num_rows(), 512);
  EXPECT_TRUE(actual->table->Equals(*control->table));
}

TEST(Session, KeylessScalarDomainSharesAnEnclosingArithmeticThreshold) {
  constexpr std::string_view kSql =
      "SELECT (SELECT COUNT(*) FROM (SELECT fl_row FROM fleet WHERE fl_row < 512) i "
      "WHERE i.fl_row <= MAX(o.fl_row) - MIN(o.fl_row)) AS n "
      "FROM fleet o WHERE o.fl_row < 512 GROUP BY o.fl_row";
  auto session = engine::Session::Make({.threads = 1}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  const auto actual = session->Execute(kSql);
  ASSERT_TRUE(actual.ok()) << actual.status();
  const auto control = session->Execute(
      "SELECT (SELECT COUNT(*) FROM (SELECT fl_row FROM fleet WHERE fl_row < 512) i "
      "WHERE i.fl_row <= o.threshold) AS n FROM "
      "(SELECT MAX(fl_row) - MIN(fl_row) AS threshold FROM fleet WHERE fl_row < 512 "
      "GROUP BY fl_row) o");
  ASSERT_TRUE(control.ok()) << control.status();
  ASSERT_EQ(actual->table->num_rows(), 512);
  EXPECT_TRUE(actual->table->Equals(*control->table));

  const auto profile = session->ExplainAnalyze(kSql);
  ASSERT_TRUE(profile.ok()) << profile.status();
  ASSERT_NE(profile->root, nullptr);
  const auto pairs = [](this const auto& self, const exec::ProfileNode& node) -> int64_t {
    int64_t visited = node.name() == "HashJoin" ? MetricOf(node, "pairs").value_or(0) : 0;
    for (const auto* child : node.children()) {
      visited += self(*child);
    }
    return visited;
  };
  EXPECT_EQ(pairs(*profile->root), 512);

  // The select item can use the original probe value after the join back.
  constexpr std::string_view kSelectMap =
      "SELECT (SELECT COUNT(*) + o.fl_row FROM (SELECT fl_row FROM fleet WHERE fl_row < 512) i "
      "WHERE i.fl_row <= o.fl_row * 0) AS n FROM fleet o WHERE o.fl_row < 512 ORDER BY o.fl_row";
  const auto mapped = session->Execute(kSelectMap);
  ASSERT_TRUE(mapped.ok()) << mapped.status();
  const auto mapped_control = session->Execute(
      "SELECT (SELECT COUNT(*) FROM (SELECT fl_row FROM fleet WHERE fl_row < 512) i "
      "WHERE i.fl_row <= 0) + o.fl_row AS n FROM fleet o WHERE o.fl_row < 512 ORDER BY o.fl_row");
  ASSERT_TRUE(mapped_control.ok()) << mapped_control.status();
  EXPECT_TRUE(mapped->table->Equals(*mapped_control->table));
  const auto mapped_profile = session->ExplainAnalyze(kSelectMap);
  ASSERT_TRUE(mapped_profile.ok()) << mapped_profile.status();
  ASSERT_NE(mapped_profile->root, nullptr);
  EXPECT_EQ(pairs(*mapped_profile->root), 512);

  // The groups reuse three thresholds, with different scalar results at each one.
  constexpr std::string_view kVarying =
      "SELECT o.fl_row, (SELECT COUNT(*) FROM (SELECT fl_row FROM fleet WHERE fl_row < 512) i "
      "WHERE i.fl_row <= MAX(o.fl_row) % 3 + 0) AS n "
      "FROM fleet o WHERE o.fl_row < 512 GROUP BY o.fl_row ORDER BY o.fl_row";
  const auto varied = session->Execute(kVarying);
  ASSERT_TRUE(varied.ok()) << varied.status();
  const auto varied_control = session->Execute(
      "SELECT o.fl_row, (SELECT COUNT(*) FROM (SELECT fl_row FROM fleet WHERE fl_row < 512) i "
      "WHERE i.fl_row <= o.threshold) AS n FROM "
      "(SELECT fl_row, MAX(fl_row) % 3 + 0 AS threshold FROM fleet WHERE fl_row < 512 "
      "GROUP BY fl_row) o ORDER BY o.fl_row");
  ASSERT_TRUE(varied_control.ok()) << varied_control.status();
  ASSERT_EQ(varied->table->num_rows(), 512);
  EXPECT_TRUE(varied->table->Equals(*varied_control->table));
  const auto varied_profile = session->ExplainAnalyze(kVarying);
  ASSERT_TRUE(varied_profile.ok()) << varied_profile.status();
  ASSERT_NE(varied_profile->root, nullptr);
  EXPECT_EQ(pairs(*varied_profile->root), 3 * 512);
}

TEST(Session, GroupedAndStaticMembershipMarksFitOneBuild) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{2600} * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  struct Case {
    std::string_view probe;
    std::string_view item;
    std::string_view tail;
    int64_t matches;
  };
  for (const auto& test : {
           Case{.probe = "1", .item = "COUNT(*)", .tail = "GROUP BY i.fl_row", .matches = 12},
           Case{.probe = "o.i32",
                .item = "MIN(i.fl_row)",
                .tail = "GROUP BY i.fl_row",
                .matches = 0},
           Case{.probe = "o.i32",
                .item = "MIN(i.fl_row)",
                .tail = "HAVING COUNT(*) > 0",
                .matches = 0},
       }) {
    SCOPED_TRACE(test.tail);
    const auto count = Count(
        *session, std::format("SELECT COUNT(*) FROM edge o WHERE {} IN (SELECT {} FROM fleet i "
                              "WHERE i.fl_row = o.id {}) OR o.id < 0",
                              test.probe, test.item, test.tail));
    ASSERT_TRUE(count.ok()) << count.status();
    EXPECT_EQ(*count, test.matches);
  }
}

TEST(Session, EmptyGroupedMembershipProbeNeedsNoBuildMemory) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{256} * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  const auto count =
      Count(*session,
            "SELECT COUNT(*) FROM (SELECT id, i32 FROM edge LIMIT 0) o "
            "WHERE o.i32 IN (SELECT MIN(i.fl_row) FROM fleet i WHERE i.fl_row = o.id "
            "GROUP BY i.fl_zone) OR o.id < 0");
  ASSERT_TRUE(count.ok()) << count.status();
  EXPECT_EQ(*count, 0);
}

TEST(Session, EmptyExistenceWithAnEnclosingProbeNeedsNoBuildMemory) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{256} * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("promos", {Fixture("star/promos.parquet")}).ok());
  for (const std::string_view op : {"<", "="}) {
    SCOPED_TRACE(op);
    const auto count =
        Count(*session,
              std::format("SELECT COUNT(*) FROM fleet f WHERE NOT EXISTS (SELECT 1 FROM promos p "
                          "WHERE p.pm_id {} f.fl_row AND "
                          "(p.pm_id < 0 OR f.fl_row IN (SELECT i.fl_row FROM fleet i)))",
                          op));
    ASSERT_TRUE(count.ok()) << count.status();
    EXPECT_EQ(*count, 7488);
  }
}

TEST(Session, EmptyComputedMembershipSetDoesNotHashTheBindingSource) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{256} * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("promos", {Fixture("star/promos.parquet")}).ok());
  const auto count = Count(*session,
                           "SELECT COUNT(*) FROM fleet f WHERE f.fl_row IN "
                           "(SELECT CAST(i.pm_row * i.pm_row AS SMALLINT) FROM promos i "
                           "WHERE i.pm_id = f.fl_row % 3 + 2) OR f.fl_row < 0");
  ASSERT_TRUE(count.ok()) << count.status();
  EXPECT_EQ(*count, 0);
}

TEST(Session, BoundedRemainderCastInMembershipNeedsNoBindingGuard) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{2450} * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  const auto count = Count(*session,
                           "SELECT COUNT(*) FROM fleet f WHERE f.fl_row IN "
                           "(SELECT CAST(i.fl_row % 3 AS SMALLINT) FROM fleet i "
                           "WHERE i.fl_row % 5 = f.fl_row % 5) OR f.fl_row < 0");
  ASSERT_TRUE(count.ok()) << count.status();
  EXPECT_EQ(*count, 3);
}

TEST(Session, CheckedMembershipGuardBuildsDistinctBindingsForANonemptySet) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{2450} * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  const auto count =
      Count(*session,
            "SELECT COUNT(*) FROM fleet f WHERE f.fl_row IN "
            "(SELECT CAST(CASE WHEN i.fl_row % 5 BETWEEN 1 AND 3 THEN i.fl_row ELSE 40000 END "
            "AS SMALLINT) FROM fleet i WHERE i.fl_row % 5 = f.fl_row % 3 + 1) OR f.fl_row < 0");
  ASSERT_TRUE(count.ok()) << count.status();
  EXPECT_EQ(*count, 1497);
}

TEST(Session, CheckedMembershipGuardDoesNotGroupDistinctOuterKeys) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{2425} * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  const auto count = Count(*session,
                           "SELECT COUNT(*) FROM fleet f WHERE f.fl_row IN "
                           "(SELECT CAST(CASE WHEN i.fl_row < 0 THEN 40000 ELSE i.fl_row END "
                           "AS SMALLINT) FROM fleet i WHERE i.fl_row = f.fl_row + 10000) "
                           "OR f.fl_row < 0");
  ASSERT_TRUE(count.ok()) << count.status();
  EXPECT_EQ(*count, 0);
}

TEST(Session, EmptySemiJoinWithAnEnclosingProbeCanStillSkipACheckedOuterInput) {
  auto session = NewSession();
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("promos", {Fixture("star/promos.parquet")}).ok());
  const auto result = session->Execute(
      "SELECT o.id FROM edge o JOIN (SELECT id, CAST(i64 AS SMALLINT) AS bad FROM edge) d "
      "ON o.id = d.id "
      "WHERE EXISTS (SELECT 1 FROM promos p WHERE p.pm_id < o.id "
      "AND (p.pm_id < 0 OR o.id IN (SELECT i.id FROM edge i))) ORDER BY 1");
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(result->table->num_rows(), 0);
}

TEST(Session, EmptySemiJoinWithAnEnclosingProbeCanStillSkipAnExpensiveOuterInput) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{256} * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("promos", {Fixture("star/promos.parquet")}).ok());
  const auto count = Count(*session,
                           "SELECT COUNT(*) FROM fleet f JOIN fleet g ON f.fl_row = g.fl_row "
                           "WHERE EXISTS (SELECT 1 FROM promos p WHERE p.pm_id < f.fl_row "
                           "AND (p.pm_id < 0 OR f.fl_row IN (SELECT i.fl_row FROM fleet i)))");
  ASSERT_TRUE(count.ok()) << count.status();
  EXPECT_EQ(*count, 0);
}

TEST(Session, GroupedMembershipMarksKeepWideItemsInTheHashLookup) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = int64_t{4} * 1024 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  const auto count = Count(
      *session,
      std::format(
          "SELECT COUNT(*) FROM (SELECT fl_zone AS k, CASE WHEN fl_row > 0 THEN 'short' END AS p "
          "FROM fleet) o WHERE o.p IN (SELECT MIN(CASE WHEN i.id >= 0 THEN '{}' END) FROM edge i "
          "WHERE i.id = o.k GROUP BY i.id) OR o.k < 0",
          std::string(4096, 'a')));
  ASSERT_TRUE(count.ok()) << count.status();
  EXPECT_EQ(*count, 0);
}

TEST(Session, SelectiveOuterScalarGuardFitsTheMemoryBudget) {
  auto session = engine::Session::Make({.threads = 1, .memory_limit = 2304 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  const auto count = Count(*session,
                           "SELECT COUNT(*) FROM fleet f WHERE "
                           "(SELECT MAX(i.fl_available) FROM fleet i "
                           "WHERE i.fl_row = f.fl_row AND f.fl_available = 0) IS NULL");
  ASSERT_TRUE(count.ok()) << count.status();
  EXPECT_EQ(*count, 7338);  // 7,488 outer rows, of which 150 enable a group.
}

TEST(Session, OuterEqualityCanDisableEveryCheckedScalarGroup) {
  auto session = engine::Session::Make({.threads = 1, .memory_limit = 2304 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  const auto count =
      Count(*session,
            "SELECT COUNT(*) FROM fleet f WHERE "
            "(SELECT MAX(CAST(i.fl_model AS SMALLINT)) FROM fleet i WHERE "
            "i.fl_row = f.fl_row AND f.fl_row = f.fl_model AND f.fl_available >= 0) IS NULL");
  ASSERT_TRUE(count.ok()) << count.status();
  EXPECT_EQ(*count, 7488);
}

TEST(Session, SparseScalarKeyStatisticsKeepTheOrdinaryGroupBuild) {
  auto session = engine::Session::Make({.threads = 1, .memory_limit = 2304 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {Fixture("hits_like.parquet")}).ok());
  const auto count = Count(*session,
                           "SELECT COUNT(*) FROM t o WHERE (SELECT MAX(i.UserID) FROM t i "
                           "WHERE i.CounterID=o.CounterID AND o.ResolutionWidth=1024) IS NULL");
  ASSERT_TRUE(count.ok()) << count.status();
  EXPECT_EQ(*count, 8735);  // 1,265 outer rows enable the 40 groups.
}

TEST(Session, SkewedOuterScalarGuardsFitTheOrdinaryGroupBudget) {
  auto session = engine::Session::Make({.threads = 1, .memory_limit = 2752 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {Fixture("hits_like.parquet")}).ok());
  for (const auto& [guard, disabled] :
       {std::pair{"ParamCurrencyID", 506}, std::pair{"HTTPError", 489}}) {
    SCOPED_TRACE(guard);
    // Both guards enable over 9,400 rows. The group key spans almost its whole domain
    // in each part, so its table-wide range is weak evidence of distinct groups.
    const auto count = Count(
        *session, std::format("SELECT COUNT(*) FROM t o WHERE (SELECT MAX(i.CounterID) FROM t i "
                              "WHERE i.SendTiming=o.SendTiming AND o.{}=0) IS NULL",
                              guard));
    ASSERT_TRUE(count.ok()) << count.status();
    EXPECT_EQ(*count, disabled);
  }
}

TEST(Session, SelectiveScalarGroupPrefilterPreservesNullEqualBindings) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("edge", {Fixture("edge.parquet")}).ok());
  ASSERT_TRUE(
      session
          ->RegisterParquet("t", {Fixture("hits_like_nulls.parquet"), Fixture("hits_like.parquet")})
          .ok());
  for (const auto& [comparison, empty] :
       {std::pair{"IS NOT DISTINCT FROM", 11}, std::pair{"=", 12}}) {
    SCOPED_TRACE(comparison);
    // Row 5 enables only the NULL key. The other eleven outer rows see an empty group.
    const auto count = Count(
        *session, std::format("SELECT COUNT(*) FROM edge o WHERE (SELECT COUNT(*) FROM t i WHERE "
                              "i.SendTiming {} o.i32 AND o.id=5) = 0",
                              comparison));
    ASSERT_TRUE(count.ok()) << count.status();
    EXPECT_EQ(*count, empty);
  }
}

TEST(Session, ComputedScalarKeyOverAnEmptyOuterTableFitsTheMemoryBudget) {
  auto session =
      engine::Session::Make({.threads = 1, .memory_limit = 2 * 1024 * 1024}).ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("fleet", {Fixture("star/fleet.parquet")}).ok());
  ASSERT_TRUE(session->RegisterParquet("promos", {Fixture("star/promos.parquet")}).ok());
  for (const std::string_view condition :
       {"f.fl_row + 1 = p.pm_id", "f.fl_row IS NOT DISTINCT FROM p.pm_id % 7"}) {
    const auto result = session->Execute("SELECT p.pm_id, (SELECT COUNT(*) FROM fleet f WHERE " +
                                         std::string(condition) + ") FROM promos p");
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(result->table->num_rows(), 0);
  }
}

TEST(Session, CountStarFromPaths) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  for (const auto& t : kTables) {
    auto count = Count(*session, FromPath(Fixture(t.file)));
    ASSERT_TRUE(count.ok()) << t.name << ": " << count.status().ToString();
    EXPECT_EQ(*count, t.rows) << t.name;
  }
}

TEST(Session, NamesMatchCaseInsensitivelyAlsoWhenQuoted) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("Hits_Like", {Fixture("hits_like.parquet")}).ok());
  for (const char* sql :
       {"SELECT COUNT(*) FROM hits_like", "select count(*) from HITS_LIKE",
        "SELECT COUNT(*) FROM \"hits_like\"", "SELECT COUNT(*) FROM \"HITS_LIKE\";"}) {
    auto count = Count(*session, sql);
    ASSERT_TRUE(count.ok()) << sql << ": " << count.status().ToString();
    EXPECT_EQ(*count, 10'000) << sql;
  }
  EXPECT_FALSE(session->RegisterParquet("HITS_LIKE", {Fixture("edge.parquet")}).ok())
      << "a second table with the same name (ignoring case) must be rejected";
}

TEST(Session, ClickBenchOverrideReadsEventDateAsDate) {
  for (const bool clickbench : {false, true}) {
    auto session = NewSession(clickbench);
    ASSERT_NE(session, nullptr);
    for (const auto& t : kTables) {
      ASSERT_TRUE(session->RegisterParquet(std::string(t.name), {Fixture(t.file)}).ok()) << t.name;
      const auto table = session->catalog().Find(t.name);
      ASSERT_NE(table, nullptr) << t.name;
      const auto field = table->schema()->GetFieldByName("EventDate");
      ASSERT_EQ(field != nullptr, t.has_event_date) << t.name;
      if (field != nullptr) {
        EXPECT_EQ(field->type()->id(), clickbench ? arrow::Type::DATE32 : arrow::Type::UINT16)
            << t.name << " clickbench=" << clickbench;
      }
    }
  }
}

TEST(Session, ExplainShowsTheRowCountPlan) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(
      session->RegisterParquet("hits_like_split", {Fixture("hits_like_split/part-*.parquet")})
          .ok());
  auto text = session->Explain("SELECT COUNT(*) FROM hits_like_split");
  ASSERT_TRUE(text.ok()) << text.status().ToString();
  EXPECT_NE(text->find("RowCount table=hits_like_split"), std::string::npos) << *text;
  EXPECT_NE(text->find("files=4"), std::string::npos) << *text;
  EXPECT_NE(text->find("rows=10000"), std::string::npos) << *text;
}

TEST(Session, ErrorKindsAtTheBoundary) {
  auto session = NewSession();
  ASSERT_NE(session, nullptr);
  ASSERT_TRUE(session->RegisterParquet("hits_like", {Fixture("hits_like.parquet")}).ok());
  const auto kind = [&](const char* sql) {
    const auto status = session->Execute(sql).status();
    const auto detail = plan::GetSqlError(status);
    EXPECT_NE(detail, nullptr) << sql << ": " << status.ToString();
    return detail != nullptr ? detail->kind() : plan::SqlErrorDetail::Kind::kParse;
  };
  EXPECT_EQ(kind("SELECT COUNT(*) FROM"), plan::SqlErrorDetail::Kind::kParse);
  EXPECT_EQ(kind("SELECT COUNT(*) FROM no_such_table"), plan::SqlErrorDetail::Kind::kBind);
  EXPECT_EQ(kind("SELECT SUM(AdvEngineID) FROM hits_like GROUP BY md5(URL)"),
            plan::SqlErrorDetail::Kind::kUnsupported);
  EXPECT_EQ(kind("WITH RECURSIVE countdown(n) AS (SELECT COUNT(*) FROM (SELECT * FROM "
                 "no_such_table LIMIT 3) AS seed UNION ALL SELECT n - 1 FROM countdown WHERE n > "
                 "0) SELECT COUNT(*) FROM countdown"),
            plan::SqlErrorDetail::Kind::kUnsupported)
      << "unsupported SQL is rejected before any name is resolved";
  EXPECT_EQ(kind("SELECT SUM(AdvEngineID) FROM hits_like GROUP BY 1"),
            plan::SqlErrorDetail::Kind::kBind)
      << "GROUP BY 1 refers to the aggregate";
  EXPECT_TRUE(session->Execute(FromPath(Fixture("no_such_file.parquet"))).status().IsIOError());
  // The session stays usable after every error.
  auto count = Count(*session, "SELECT COUNT(*) FROM hits_like");
  ASSERT_TRUE(count.ok()) << count.status().ToString();
  EXPECT_EQ(*count, 10'000);
}

// A build holds only the columns read above its join (ADR 0026's C8a), **through the whole chain**:
// SQL, the binder, Prune's set, the physical planner's verification of it and the build itself. The
// `cols_dropped` metric is the only place that chain is observable, and it is reachable only from a
// session -- which is why this guard lives here rather than beside either half.
//
// It earned the place. The planner refuses the whole set when an id in it is not one the join
// outputs, and the demand Prune carries is passed down both branches of every join, so at a nested
// join it also holds an ancestor's other branch's ids: the set was refused on exactly the joins it
// is worth the most on, every plan still printed the same, every answer was right, and 2,887 tests
// passed. A query of three relations is the smallest shape that has a nested join at all.
TEST(Session, ANestedJoinsBuildDropsWhatNothingReadsAboveIt) {
  // Keep DPccp's order and build orientation for this pruning regression.
  // DPhyp may put the nested join itself on the upper build side.
  auto session =
      engine::Session::Make({.build_side_ratio = 400, .join_order = plan::JoinOrderSearch::kDPccp})
          .ValueOrDie();
  auto current = engine::Session::Make({.build_side_ratio = 400}).ValueOrDie();
  // One fixture under three names: a self-join needs no second file and the shape is what matters.
  for (const std::string_view name : {"a", "b", "c"}) {
    for (auto* engine : {session.get(), current.get()}) {
      ASSERT_TRUE(engine->RegisterParquet(std::string(name), {Fixture("hits_like.parquet")}).ok())
          << name;
    }
  }
  // The lower join is a.WatchID = b.WatchID and the upper one joins c on a.UserID -- both keys are
  // all but unique in this fixture, so neither join multiplies its input. Only a.RegionID is read
  // above, so b.RegionID reaches a build through the Filter that needs it and dies there.
  const std::string sql =
      "SELECT a.RegionID, COUNT(*) FROM a, b, c "
      "WHERE a.WatchID = b.WatchID AND a.UserID = c.UserID AND b.RegionID > 100 "
      "GROUP BY a.RegionID";
  const auto profile = session->ExplainAnalyze(sql);
  ASSERT_TRUE(profile.ok()) << profile.status().ToString();
  ASSERT_NE(profile->root, nullptr);
  // Every HashBuild of the run with its depth, so that the assertion names which one dropped: the
  // deeper build is the nested join's, and a plan whose join order flipped would fail here rather
  // than keep passing while covering nothing.
  std::vector<std::pair<int, int64_t>> builds;  // depth, cols_dropped
  const auto walk = [&](const auto& self, const exec::ProfileNode& node, int depth) -> void {
    if (node.name() == "HashBuild") {
      int64_t dropped = 0;
      for (const exec::ProfileMetric& metric : node.metrics()) {
        if (metric.name == "cols_dropped") {
          dropped = metric.value;
        }
      }
      builds.emplace_back(depth, dropped);
    }
    for (const exec::ProfileNode* child : node.children()) {
      self(self, *child, depth + 1);
    }
  };
  walk(walk, *profile->root, 0);
  ASSERT_EQ(builds.size(), 2U) << "one per join";
  std::ranges::sort(builds);
  EXPECT_EQ(builds.front().second, 0)
      << "the upper join's build: every column of c is a key or read";
  EXPECT_EQ(builds.back().second, 1)
      << "the nested join's build dropped nothing: the retain set did not survive the chain";
  const auto expected = session->Execute(sql + " ORDER BY a.RegionID");
  ASSERT_TRUE(expected.ok()) << expected.status();
  const auto actual = current->Execute(sql + " ORDER BY a.RegionID");
  ASSERT_TRUE(actual.ok()) << actual.status();
  EXPECT_TRUE(actual->table->Equals(*expected->table));
}

#ifdef ANTB1_INTEGRATION_HAVE_DUCKDB
// A VARCHAR column read so that a pushed predicate can be applied to it, and by nothing above the
// scan, is read as dictionary indices and never copied into a batch (ADR 0020). **On a file whose
// column chunks carry no `encoding_stats`**, which is the case the change exists for and the only
// one no other test can reach: Arrow exposes a dictionary only for a chunk it proves fully
// dictionary-encoded and proves it from that optional field alone, so its own door declines here
// and `io` decides from the required `encodings` instead.
//
// DuckDB 2.0 also emits this optional metadata. Clear only the encoding statistics of our
// generated fixture, preserving its pages, required encoding list and all other metadata.
void ClearEncodingStats(const std::string& path) {
  const auto reader = parquet::ParquetFileReader::OpenFile(path, /*memory_map=*/false);
  const auto metadata = reader->metadata();
  std::string footer = metadata->SerializeToString();
  const auto varint = [](std::string& bytes, std::uint32_t value) {
    while (value >= 128) {
      bytes.push_back(static_cast<char>((value & 127U) | 128U));
      value >>= 7U;
    }
    bytes.push_back(static_cast<char>(value));
  };
  for (int r = 0; r < metadata->num_row_groups(); ++r) {
    const auto group = metadata->RowGroup(r);
    for (int c = 0; c < group->num_columns(); ++c) {
      const auto chunk = group->ColumnChunk(c);
      const auto& stats = chunk->encoding_stats();
      ASSERT_FALSE(stats.empty());
      ASSERT_LT(stats.size(), 15U);
      // Compact Thrift: field 13 follows statistics (12), LIST<STRUCT>, then each
      // PageEncodingStats' three i32 fields (page_type, encoding, count) and STOP.
      std::string encoded{char{0x19}, static_cast<char>((stats.size() << 4U) | 12U)};
      for (const auto& stat : stats) {
        for (const int value :
             {static_cast<int>(stat.page_type), static_cast<int>(stat.encoding), stat.count}) {
          ASSERT_GE(value, 0);
          encoded.push_back(char{0x15});
          varint(encoded, static_cast<std::uint32_t>(value) << 1U);
        }
        encoded.push_back(char{0});
      }
      const std::size_t at = footer.find(encoded);
      ASSERT_NE(at, std::string::npos) << "the generated metadata has the expected compact fields";
      footer.replace(at, encoded.size(), std::string{char{0x19}, char{0x0c}});
    }
  }
  std::ifstream input(path, std::ios::binary);
  std::string bytes{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  ASSERT_TRUE(input.good());
  ASSERT_GE(bytes.size(), 8U);
  std::uint32_t old_size = 0;
  for (unsigned i = 0; i < 4; ++i) {
    old_size |= static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[bytes.size() - 8 + i]))
                << (8U * i);
  }
  ASSERT_LE(old_size, bytes.size() - 8);
  bytes.resize(bytes.size() - 8 - old_size);
  bytes += footer;
  const auto size = static_cast<std::uint32_t>(footer.size());
  ASSERT_EQ(size, footer.size());
  for (unsigned i = 0; i < 4; ++i) {
    bytes.push_back(static_cast<char>((size >> (8U * i)) & 255U));
  }
  bytes += "PAR1";
  input.close();
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  ASSERT_TRUE(output.good());
}

TEST(Session, ADictionaryPredicateOnAFileWithNoEncodingStats) {
  const auto dir = std::filesystem::path(::testing::TempDir()) / "antb1_no_encoding_stats";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const std::string path = (dir / "t.parquet").string();
  {
    duckdb_database db = nullptr;
    duckdb_connection conn = nullptr;
    ASSERT_EQ(duckdb_open(nullptr, &db), DuckDBSuccess);
    ASSERT_EQ(duckdb_connect(db, &conn), DuckDBSuccess);
    // Four distinct values over 20,000 rows: a dictionary that never outgrows its page, and a
    // numeric column that is read above the scan so that the batches carry something.
    // One thread: a test adds no parallelism of its own (AGENTS.md's hermetic rules).
    const std::string sql =
        "SET threads TO 1; COPY (SELECT ('v' || (i % 4))::VARCHAR AS s, i::BIGINT AS n FROM "
        "range(20000) t(i)) TO '" +
        path + "' (FORMAT parquet, ROW_GROUP_SIZE 5000)";
    duckdb_result result;
    const auto state = duckdb_query(conn, sql.c_str(), &result);
    duckdb_destroy_result(&result);
    duckdb_disconnect(&conn);
    duckdb_close(&db);
    ASSERT_EQ(state, DuckDBSuccess) << "the oracle writes the file";
  }
  ASSERT_NO_FATAL_FAILURE(ClearEncodingStats(path));
  // The situation, asserted rather than assumed: no encoding_stats, so Arrow's door declines.
  {
    auto reader = parquet::ParquetFileReader::OpenFile(path, /*memory_map=*/false);
    ASSERT_GT(reader->metadata()->num_row_groups(), 0);
    const auto chunk = reader->metadata()->RowGroup(0)->ColumnChunk(0);
    EXPECT_TRUE(chunk->encoding_stats().empty())
        << "the fixture deliberately omits these statistics";
    auto group = reader->RowGroup(0);
    EXPECT_NE(group->ColumnWithExposeEncoding(0, parquet::ExposedEncoding::DICTIONARY)
                  ->GetExposedEncoding(),
              parquet::ExposedEncoding::DICTIONARY)
        << "Arrow declines without encoding_stats, which is what this test is about";
  }
  auto session = engine::Session::Make().ValueOrDie();
  ASSERT_TRUE(session->RegisterParquet("t", {path}).ok());
  const std::string sql = "SELECT SUM(n) FROM t WHERE s = 'v1'";
  const auto result = session->Execute(sql);
  ASSERT_TRUE(result.ok()) << result.status().ToString();
  ASSERT_EQ(result->table->num_rows(), 1);
  // i % 4 == 1 over 0..19999: 1 + 5 + ... + 19997, which is 5000 terms averaging 9999.
  const auto sum = std::static_pointer_cast<arrow::Int64Array>(result->table->column(0)->chunk(0));
  ASSERT_EQ(sum->length(), 1);
  EXPECT_EQ(sum->Value(0), 49'995'000);

  struct DictionaryTrace final : plan::PlannerTraceSink {
    bool proved = false;
    void OnEvent(const plan::TraceEvent& event) override {
      if (event.run_id != 0 && event.phase == "storage" && event.rule == "dictionary" &&
          event.outcome == plan::TraceOutcome::kApplied && event.reason == "metadata_proof") {
        proved = true;
      }
    }
  } sink;
  plan::PlannerTrace trace(sink, {.rule = "dictionary"});
  const auto profile = session->ExplainAnalyze(sql, &trace);
  ASSERT_TRUE(profile.ok()) << profile.status().ToString();
  EXPECT_TRUE(sink.proved) << "required encodings supplied the proof when Arrow declined";
  ASSERT_NE(profile->root, nullptr);
  const exec::ProfileNode* scan = FindNode(*profile->root, "Scan");
  ASSERT_NE(scan, nullptr);
  EXPECT_EQ(MetricOf(*scan, "cols_filter_only"), 1)
      << "s is read to be compared and nothing above the scan reads it";
  EXPECT_GT(MetricOf(*scan, "dict_pieces").value_or(0), 0)
      << "its predicate was asked once per distinct value, which Arrow's door alone would refuse";
}
#endif  // ANTB1_INTEGRATION_HAVE_DUCKDB

}  // namespace
}  // namespace antb1::integration
