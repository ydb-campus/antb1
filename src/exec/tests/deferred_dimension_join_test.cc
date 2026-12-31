#include <algorithm>
#include <atomic>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/util/hashing.h>
#include <gtest/gtest.h>

#include "antb1/common/narrow.h"
#include "antb1/exec/key_filter.h"
#include "antb1/exec/physical_planner.h"
#include "antb1/plan/binder.h"
#include "antb1/plan/catalog.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/planner_trace.h"
#include "antb1/sql/parser.h"

#include "../key_routing_hash.h"
#include "exec_test_util.h"

namespace antb1::exec {
namespace {

using testing::Int64s;
using testing::MemoryTable;
using testing::Strings;

std::optional<int64_t> MetricOf(const ProfileNode& node, std::string_view name) {
  for (const auto& metric : node.metrics()) {
    if (metric.name == name) {
      return metric.value;
    }
  }
  return std::nullopt;
}

int64_t MetricSum(const ProfileNode& node, std::string_view name) {
  auto total = MetricOf(node, name).value_or(0);
  for (const auto* child : node.children()) {
    total += MetricSum(*child, name);
  }
  return total;
}

const ProfileNode* FindSharedProducer(const ProfileNode& node) {
  if (node.shared_producer() != nullptr) {
    return node.shared_producer();
  }
  for (const auto* child : node.children()) {
    if (const auto* producer = FindSharedProducer(*child)) {
      return producer;
    }
  }
  return nullptr;
}

// A separate read of just the keys can observe different values from the group payload. A
// missing payload table models a decode failure confined to that column's data pages.
class SensorPayloadTable final : public plan::Table {
 public:
  SensorPayloadTable(std::shared_ptr<MemoryTable> keys, std::shared_ptr<MemoryTable> payload)
      : keys_(std::move(keys)), payload_(std::move(payload)) {}

  const std::shared_ptr<arrow::Schema>& schema() const override { return keys_->schema(); }
  std::optional<int64_t> exact_row_count() const override { return keys_->exact_row_count(); }
  int64_t num_parts() const override { return keys_->num_parts(); }
  std::optional<int64_t> part_rows(int64_t part) const override { return keys_->part_rows(part); }
  std::optional<plan::PartStats> part_stats(int64_t part, int field) const override {
    return keys_->part_stats(part, field);
  }
  std::string Describe() const override { return "sensors"; }

 protected:
  arrow::Result<std::unique_ptr<arrow::RecordBatchReader>> DoScan(
      const std::vector<int>& fields, int64_t size, arrow::MemoryPool* pool,
      const std::shared_ptr<plan::ScanContext>& context) const override {
    ARROW_ASSIGN_OR_RAISE(const auto table, Source(fields));
    return table->Scan(fields, size, pool, context);
  }
  arrow::Result<std::unique_ptr<arrow::RecordBatchReader>> DoScanPart(
      int64_t part, const std::vector<int>& fields, int64_t size, arrow::MemoryPool* pool,
      const std::shared_ptr<plan::ScanContext>& context) const override {
    ARROW_ASSIGN_OR_RAISE(const auto table, Source(fields));
    return table->ScanPart(part, fields, size, pool, context);
  }

 private:
  arrow::Result<const MemoryTable*> Source(const std::vector<int>& fields) const {
    if (!std::ranges::contains(fields, 2)) {
      return keys_.get();
    }
    if (!payload_) {
      return arrow::Status::IOError("cannot decode the sensor site");
    }
    return payload_.get();
  }
  std::shared_ptr<MemoryTable> keys_;
  std::shared_ptr<MemoryTable> payload_;
};

class DeferredDimensionJoinTest : public testing::ExecTest {
 protected:
  void SetUp() override {
    const auto schema = arrow::schema({arrow::field("slot", arrow::int64()),
                                       arrow::field("reading", arrow::int64()),
                                       arrow::field("band", arrow::int64())});
    for (const int64_t factor : {1, 2}) {
      std::vector<std::optional<int64_t>> slots;
      std::vector<std::optional<int64_t>> readings;
      std::vector<std::optional<int64_t>> bands;
      for (int64_t i = 0; i < 128; ++i) {
        // The NULL key and slot 3 cannot match a sensor. Every reading for slot 4 is NULL.
        const int64_t slot = (i % 4) + 1;
        slots.emplace_back(i % 8 == 0 ? std::nullopt : std::optional(slot));
        const int64_t reading = slot == 3 ? 200000 : factor * slot;
        readings.emplace_back(slot == 4 ? std::nullopt : std::optional(reading));
        bands.emplace_back((i / 8) % 2);
      }
      const auto batch =
          arrow::RecordBatch::Make(schema, 128, {Int64s(slots), Int64s(readings), Int64s(bands)});
      ASSERT_TRUE(catalog_
                      .Register(factor == 1 ? "calibration" : "samples",
                                std::make_shared<MemoryTable>(
                                    schema, arrow::RecordBatchVector{batch}, true))
                      .ok());
    }
  }

  static std::shared_ptr<arrow::Schema> SensorSchema() {
    return arrow::schema({arrow::field("slot", arrow::int64()),
                          arrow::field("code", arrow::binary()),
                          arrow::field("site", arrow::binary())});
  }

  static std::shared_ptr<MemoryTable> Sensors(
      std::optional<int64_t> last_slot, const std::optional<std::string>& last_code,
      const std::optional<std::string>& last_site,
      const std::vector<std::optional<std::string>>& first_codes = {"m", "d", "k"}) {
    const auto schema = SensorSchema();
    // Put any duplicate in a different part and batch from the first occurrence.
    arrow::RecordBatchVector parts{
        arrow::RecordBatch::Make(
            schema, 3,
            {Int64s({1, 4, 5}), Strings(first_codes), Strings({"lab", std::nullopt, "hall"})}),
        arrow::RecordBatch::Make(
            schema, 1, {Int64s({last_slot}), Strings({last_code}), Strings({last_site})})};
    return std::make_shared<MemoryTable>(schema, std::move(parts), true);
  }

  void RegisterSensors(std::optional<int64_t> last_slot,
                       const std::optional<std::string>& last_code,
                       const std::optional<std::string>& last_site,
                       const std::vector<std::optional<std::string>>& first_codes = {"m", "d",
                                                                                     "k"}) {
    // The control uses two independent registrations of the same data, so a dimension common to
    // both branches cannot be factored out. Keep its sort, aggregates and row multiplicities.
    for (const char* name : {"sensors", "sensor_copy"}) {
      const auto sensors = Sensors(last_slot, last_code, last_site, first_codes);
      ASSERT_TRUE(catalog_.Register(name, sensors).ok());
    }
  }

  static std::string Query(std::string_view second_table, std::string_view second_join = "JOIN",
                           std::string_view predicates = "",
                           std::string_view outputs = "a.code, a.site, a.total, b.total") {
    return std::format(
        "WITH a AS (SELECT d.code, d.site, SUM(f.reading) AS total FROM calibration f "
        "JOIN sensors d ON f.slot=d.slot GROUP BY d.code, d.site), "
        "b AS (SELECT d.code, d.site, SUM(f.reading) AS total FROM samples f "
        "{} {} d ON f.slot=d.slot GROUP BY d.code, d.site) "
        "SELECT {} FROM a JOIN b ON a.code=b.code {} ORDER BY {} LIMIT 50",
        second_join, second_table, outputs, predicates, outputs);
  }

  arrow::Result<std::shared_ptr<arrow::Table>> Execute(std::string_view sql, ProfileNode& profile,
                                                       int64_t batch_size = 2,
                                                       plan::SharedSubplansBinding sharing = {}) {
    const auto parsed = sql::Parse(sql);
    if (!parsed) {
      return arrow::Status::Invalid("sensor query did not parse: ", parsed.error().message);
    }
    ARROW_ASSIGN_OR_RAISE(auto optimized, plan::BindAndOptimize(*parsed, catalog_));
    optimized.shared_subplans = std::move(sharing);
    ARROW_ASSIGN_OR_RAISE(auto op, BuildPhysicalPlan(optimized, &profile));
    return Drain(*op, {.pool = arrow::default_memory_pool(), .batch_size = batch_size});
  }

  static constexpr std::string_view kSignedReading =
      "CASE WHEN CAST(f.reading AS BIGINT)=l.band-7 THEN -f.reading ELSE f.reading END";

  static std::string BandSumQuery(std::string_view left, std::string_view right,
                                  std::string_view argument = "f.reading*l.weight",
                                  int first_band = 7) {
    const auto stream = [argument](std::string_view dimension, int band) {
      return std::format(
          "SELECT d.code,d.site,l.band,SUM({}) AS total FROM packets f "
          "JOIN bands l ON f.channel=l.channel JOIN {} d ON f.slot=d.slot "
          "WHERE l.band={} GROUP BY d.code,d.site,l.band",
          argument, dimension, band);
    };
    return std::format(
        "WITH a AS ({}), b AS ({}) SELECT a.code,a.total,b.total FROM a JOIN b "
        "ON a.code=b.code ORDER BY a.code,a.total,b.total LIMIT 20",
        stream(left, first_band), stream(right, 9));
  }

  static std::string TaggedQuery(std::string_view second_table) {
    return std::format(
        "WITH tagged AS (SELECT 'setup' AS phase, d.code, d.site, SUM(f.reading) AS total "
        "FROM calibration f JOIN sensors d ON f.slot=d.slot GROUP BY d.code,d.site "
        "UNION ALL SELECT 'run' AS phase, d.code, d.site, SUM(f.reading) AS total "
        "FROM samples f JOIN {} d ON f.slot=d.slot GROUP BY d.code,d.site) "
        "SELECT a.code,b.site,a.total,b.total FROM tagged a JOIN tagged b ON a.code=b.code "
        "WHERE a.phase='setup' AND b.phase='run' "
        "ORDER BY a.code,b.site,a.total,b.total LIMIT 50",
        second_table);
  }

  // Retain a fact-side grouping key independent of the sensor, plus a literal identifying
  // the reading stream. Joining only on code matches every pair of bands for that sensor.
  static std::string BandQuery(std::string_view second_table, std::string_view condition = "",
                               std::string_view band_filter = "HAVING f.band=0") {
    const auto stream = [band_filter](std::string_view facts, std::string_view sensors) {
      return std::format(
          "SELECT d.code,d.site,d.slot AS pos,f.band,SUM(f.reading) AS total,'{}' AS origin "
          "FROM {} f JOIN {} d ON f.slot=d.slot GROUP BY d.code,d.site,d.slot,f.band {}",
          facts, facts, sensors, band_filter);
    };
    constexpr std::string_view kOutputs = "a.code,a.band,b.band,a.total,b.total,a.origin,b.origin";
    return std::format(
        "WITH a AS ({}), b AS ({}) SELECT {} FROM a JOIN b ON a.code=b.code {} "
        "ORDER BY {} LIMIT 50",
        stream("calibration", "sensors"), stream("samples", second_table), kOutputs, condition,
        kOutputs);
  }

  void Check(bool verified, int64_t expected_rows, bool tagged = false) {
    const auto query = [tagged](std::string_view second_table) {
      return tagged ? TaggedQuery(second_table) : Query(second_table);
    };
    CheckQueries(query("sensors"), query("sensor_copy"), verified, expected_rows);
  }

  void CheckQueries(const std::string& sql, const std::string& ordinary, bool verified,
                    int64_t expected_rows) {
    ProfileNode control;
    const auto expected = Execute(ordinary, control);
    ASSERT_TRUE(expected.ok()) << expected.status();
    ASSERT_EQ((*expected)->num_rows(), expected_rows);
    EXPECT_NE(control.name(), "DeferredDimensionJoin");

    ProfileNode candidate;
    const auto actual = Execute(sql, candidate);
    ASSERT_TRUE(actual.ok()) << actual.status();
    EXPECT_EQ(candidate.name(), "DeferredDimensionJoin");
    const std::string_view counter = verified ? "dimension_verified" : "dimension_fallbacks";
    EXPECT_EQ(MetricOf(candidate, counter), 1) << counter;
    if (verified) {
      EXPECT_GT(MetricSum(candidate, "dimension_key_index"), 0);
    }
    EXPECT_TRUE((*actual)->Equals(**expected));
  }

  void CheckLongProbeChain(bool duplicate) {
    // At least 66 distinct codes start in the last slot of a 256-slot index. Exceeding
    // the probe bound must leave the ordinary uniqueness check to decide this join.
    constexpr int64_t kRows = 67;
    std::vector<std::optional<int64_t>> slots;
    std::vector<std::optional<std::string>> codes;
    for (int i = 0; i < 100000 && codes.size() < kRows; ++i) {
      const auto code = std::to_string(i);
      const auto value =
          arrow::internal::ComputeStringHash<0>(code.data(), Narrow<int64_t>(code.size()));
      if ((FinishGroupKeyHash(MixGroupKeyHash(kGroupKeySeed, value)) & 255U) == 255U) {
        codes.emplace_back(code);
        slots.emplace_back(Narrow<int64_t>(codes.size()));
      }
    }
    ASSERT_EQ(codes.size(), kRows);
    if (duplicate) {
      // The duplicate follows the probe limit and must still invalidate the dimension.
      codes.back() = codes.front();
    }
    const auto schema = SensorSchema();
    const auto batch =
        arrow::RecordBatch::Make(schema, kRows, {Int64s(slots), Strings(codes), Strings(codes)});
    for (const char* name : {"sensors", "sensor_copy"}) {
      auto sensors = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, true);
      ASSERT_TRUE(catalog_.Register(name, sensors).ok());
    }
    Check(!duplicate, 4);
  }

  void CheckOrdinaryBands(std::string_view condition, std::string_view band_filter,
                          int64_t expected_rows) {
    ProfileNode control;
    const auto expected = Execute(BandQuery("sensor_copy", condition, band_filter), control);
    ASSERT_TRUE(expected.ok()) << expected.status();
    ASSERT_EQ((*expected)->num_rows(), expected_rows);
    ProfileNode candidate;
    const auto actual = Execute(BandQuery("sensors", condition, band_filter), candidate);
    ASSERT_TRUE(actual.ok()) << actual.status();
    EXPECT_NE(candidate.name(), "DeferredDimensionJoin");
    EXPECT_TRUE((*actual)->Equals(**expected));
  }

  plan::Catalog catalog_;
};

TEST_F(DeferredDimensionJoinTest, UniqueDimensionDefersLookupAcrossGroupedJoins) {
  ASSERT_NO_FATAL_FAILURE(RegisterSensors(2, "a", "yard"));
  Check(true, 3);
}

TEST_F(DeferredDimensionJoinTest, DistinguishesEmptyAndCommonPrefixBinaryKeys) {
  const auto prefix = std::string(4096, 'x') + '\0';
  ASSERT_NO_FATAL_FAILURE(RegisterSensors(2, prefix + 'b', "yard", {prefix + 'a', "", prefix}));
  Check(true, 3);
}

TEST_F(DeferredDimensionJoinTest, DistinctBinaryKeysWithTheSameHashRemainUnique) {
  // Setting the high bit of both 64-bit halves cancels in Arrow's 16-byte string hash.
  const std::string zeros(16, '\0');
  auto other = zeros;
  other[7] = '\x80';
  other[15] = '\x80';
  ASSERT_NO_FATAL_FAILURE(RegisterSensors(2, other, "yard", {zeros, "", "k"}));
  Check(true, 3);
}

TEST_F(DeferredDimensionJoinTest, DuplicateBinaryKeyAcrossBatchesPreservesCrossMatches) {
  const auto prefix = std::string(4096, 'x') + '\0';
  ASSERT_NO_FATAL_FAILURE(RegisterSensors(2, prefix + 'a', "yard", {prefix + 'a', "", prefix}));
  Check(false, 5);
}

TEST_F(DeferredDimensionJoinTest, LongProbeChainRetriesTheOrdinaryUniquenessCheck) {
  CheckLongProbeChain(/*duplicate=*/false);
}

TEST_F(DeferredDimensionJoinTest, DuplicateBeyondProbeLimitUsesTheOriginalJoin) {
  CheckLongProbeChain(/*duplicate=*/true);
}

TEST_F(DeferredDimensionJoinTest, StoppedLiveCandidateIsNotRetriedWithIndependentGroups) {
  ASSERT_NO_FATAL_FAILURE(RegisterSensors(2, "a", "yard"));
  const auto query = Query("sensors");
  const auto parsed = sql::Parse(query);
  ASSERT_TRUE(parsed.has_value());
  const auto bound = plan::BindAndOptimize(*parsed, catalog_);
  ASSERT_TRUE(bound.ok()) << bound.status();
  struct Preview final : plan::PlannerTraceSink, plan::PlanningObserver {
    std::vector<std::string_view> rules;
    void OnEvent(const plan::TraceEvent& /*event*/) override {}
    bool Pause(const plan::TraceEvent& step, const plan::LogicalNodePtr& /*root*/) override {
      if (step.step == 2) {
        EXPECT_EQ(step.reason, "deferred_dimension");
      }
      rules.push_back(step.rule);
      return step.step != 4;
    }
  } preview;
  plan::PlannerTrace trace(preview, {}, &preview);
  trace.Start();
  ProfileNode profile(true);
  const auto op = BuildPhysicalPlan(*bound, &profile, &trace);
  trace.Finish(op.ok());
  EXPECT_TRUE(op.status().IsCancelled()) << op.status();
  EXPECT_EQ(preview.rules, (std::vector<std::string_view>{"guard_and_sharing", "shared_producers",
                                                          "prepare_joins"}));
  ASSERT_NE(profile.choices(), nullptr);
  EXPECT_TRUE(profile.choices()->declined_guard.empty());
}

TEST_F(DeferredDimensionJoinTest, PhaseRestrictionsPreserveLookupColumnsAcrossUnionBranches) {
  ASSERT_NO_FATAL_FAILURE(RegisterSensors(2, "a", "yard"));
  Check(true, 3, /*tagged=*/true);
}

TEST_F(DeferredDimensionJoinTest, FixedGroupingKeyKeepsTheDeferredLookupAndStreamLiterals) {
  ASSERT_NO_FATAL_FAILURE(RegisterSensors(2, "a", "yard"));
  CheckQueries(BandQuery("sensors"), BandQuery("sensor_copy"), true, 3);
}

TEST_F(DeferredDimensionJoinTest, SharesFixedBandsAndRetriesTheirIndependentAggregates) {
  for (const char* name : {"sensors", "sensor_copy"}) {
    const auto sensors = Sensors(2, "a", "yard");
    // Keep partial aggregation below the lookup worthwhile after each band restriction.
    sensors->set_claimed_rows(32);
    ASSERT_TRUE(catalog_.Register(name, sensors).ok());
  }
  const auto schema =
      arrow::schema({arrow::field("slot", arrow::int64()), arrow::field("reading", arrow::int64()),
                     arrow::field("band", arrow::int64())});
  // Slot 1 has repeated readings in one band, slot 2 lacks the second band, slot 3 is
  // absent from the dimension, and slot 4 has an all-NULL sum in both bands.
  const auto batch =
      arrow::RecordBatch::Make(schema, 10,
                               {Int64s({1, 1, 1, 1, 2, 2, 3, 3, 4, 4}),
                                Int64s({5, 7, 29, 1000, 6, 71, 8, 9, std::nullopt, std::nullopt}),
                                Int64s({0, 0, 1, std::nullopt, 0, 2, 0, 1, 0, 1})});
  const auto packets =
      std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch, batch}, true);
  packets->set_claimed_rows(20'000'000);  // enough input to make a shared producer worthwhile
  ASSERT_TRUE(catalog_.Register("packets", packets).ok());
  const auto query = [](std::string_view second_dimension) {
    const auto stream = [](std::string_view dimension, int band) {
      return std::format(
          "SELECT d.code,d.site,d.slot,f.band,SUM(f.reading) AS total "
          "FROM packets f JOIN {} d ON f.slot=d.slot WHERE f.band={} "
          "GROUP BY d.code,d.site,d.slot,f.band",
          dimension, band);
    };
    constexpr std::string_view kOutputs = "a.code,a.band,b.band,a.total,b.total";
    return std::format(
        "WITH a AS ({}), b AS ({}) SELECT {} FROM a JOIN b ON a.code=b.code "
        "ORDER BY {} LIMIT 50",
        stream("sensors", 0), stream(second_dimension, 1), kOutputs, kOutputs);
  };

  ProfileNode control;
  const auto reference = Execute(query("sensor_copy"), control);
  ASSERT_TRUE(reference.ok()) << reference.status();
  ASSERT_NE(control.name(), "DeferredDimensionJoin");
  ASSERT_EQ((*reference)->num_rows(), 2);
  EXPECT_EQ(packets->scanned_parts().size(), 4U);
  EXPECT_EQ((*reference)->column(3)->null_count(), 1);
  EXPECT_EQ((*reference)->column(4)->null_count(), 1);
  for (const bool fail : {false, true}) {
    SCOPED_TRACE(fail);
    const auto scans_before = packets->scanned_parts().size();
    if (fail) {
      packets->FailNextPart();
    }
    ProfileNode candidate;
    const auto result = Execute(query("sensors"), candidate);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_TRUE((*result)->Equals(**reference));
    ASSERT_EQ(MetricOf(candidate, "dimension_verified"), 1) << candidate.name();
    ASSERT_FALSE(candidate.children().empty());
    const auto& fast = *candidate.children().front();
    if (fail) {
      EXPECT_EQ(MetricOf(fast, "shared_fallbacks"), 1);
      // One failed producer read followed by a full scan of both parts for each band.
      EXPECT_EQ(packets->scanned_parts().size() - scans_before, 5U);
    } else {
      EXPECT_EQ(MetricOf(fast, "shared_rows"), 7);
      EXPECT_EQ(packets->scanned_parts().size() - scans_before, 2U);
    }
  }
  // The dimension proof and its own retry must remain available with sharing disabled.
  for (const bool fail : {false, true}) {
    const auto before = packets->scanned_parts().size();
    if (fail) {
      packets->FailNextPart();
    }
    ProfileNode candidate;
    const auto read = std::make_shared<std::atomic<bool>>(false);
    const auto result = Execute(query("sensors"), candidate, 2, {.disabled = true, .read = read});
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_TRUE((*result)->Equals(**reference));
    EXPECT_TRUE(read->load());
    EXPECT_EQ(candidate.name(), "DeferredDimensionJoin");
    EXPECT_EQ(MetricOf(candidate, fail ? "dimension_fallbacks" : "dimension_verified"), 1);
    ASSERT_FALSE(candidate.children().empty());
    EXPECT_FALSE(MetricOf(*candidate.children().front(), "shared_rows").has_value());
    EXPECT_EQ(packets->scanned_parts().size() - before, fail ? 5U : 4U);
  }
}

TEST_F(DeferredDimensionJoinTest, SharesOneScanButKeepsIndependentDoubleSumsPerBand) {
  for (const std::string_view name : {"sensors", "sensor_copy", "duplicates", "duplicate_copy"}) {
    const auto sensors = Sensors(2, name.starts_with("duplicate") ? "m" : "a", "yard");
    sensors->set_claimed_rows(32);
    ASSERT_TRUE(catalog_.Register(std::string(name), sensors).ok());
  }
  const auto schema =
      arrow::schema({arrow::field("slot", arrow::int64()), arrow::field("channel", arrow::int64()),
                     arrow::field("reading", arrow::float64())});
  arrow::RecordBatchVector parts;
  for (const double leading : {1e16, -1e16}) {
    // Slot 1 loses a unit in each part before the two subtotals cancel. Slot 4 is all NULL.
    parts.push_back(arrow::RecordBatch::Make(
        schema, 7,
        {Int64s({1, 1, 1, 2, 2, 4, 4}), Int64s({0, 0, 2, 0, 2, 0, 2}),
         testing::ArrayOf<arrow::DoubleBuilder, double>(
             arrow::float64(), {leading, 1., 2., -0., 3., std::nullopt, std::nullopt})}));
  }
  // Band 7 keeps this unit only if the first two parts merge first. Band 9 keeps
  // its weighted unit only if the large readings cancel first within this part.
  // Channel 1 lies inside the lookup range but has no match. Its reading would overflow BIGINT.
  parts.push_back(arrow::RecordBatch::Make(schema, 5,
                                           {Int64s({1, 1, 1, 1, 1}), Int64s({0, 2, 2, 2, 1}),
                                            testing::ArrayOf<arrow::DoubleBuilder, double>(
                                                arrow::float64(), {1., 1e16, -1e16, 1., 1e30})}));
  const auto packets = std::make_shared<MemoryTable>(schema, std::move(parts), true);
  packets->set_claimed_rows(20'000'000);
  ASSERT_TRUE(catalog_.Register("packets", packets).ok());
  const auto lookup =
      arrow::schema({arrow::field("channel", arrow::int64()), arrow::field("band", arrow::int64()),
                     arrow::field("weight", arrow::float64())});
  const auto bands = arrow::RecordBatch::Make(
      lookup, 2,
      {Int64s({0, 2}), Int64s({7, 9}),
       testing::ArrayOf<arrow::DoubleBuilder, double>(arrow::float64(), {1., 2.})});
  const auto weights = std::make_shared<MemoryTable>(lookup, arrow::RecordBatchVector{bands}, true);
  ASSERT_TRUE(catalog_.Register("bands", weights).ok());
  ProfileNode control;
  const auto expected =
      Execute(BandSumQuery("sensors", "sensor_copy"), control, 2, {.disabled = true});
  ASSERT_TRUE(expected.ok()) << expected.status();
  ASSERT_EQ((*expected)->num_rows(), 3);
  EXPECT_EQ((*expected)->column(1)->null_count(), 1);
  EXPECT_EQ((*expected)->column(2)->null_count(), 1);
  EXPECT_EQ(packets->scanned_parts().size(), 6U);
  auto before = packets->scanned_parts().size();
  ProfileNode candidate;
  const auto actual = Execute(BandSumQuery("sensors", "sensors"), candidate);
  ASSERT_TRUE(actual.ok()) << actual.status();
  ASSERT_TRUE((*actual)->Equals(**expected));
  const auto& totals = *(*actual)->column(1);
  EXPECT_EQ(totals.GetScalar(0).ValueOrDie()->ToString(), "0");  // SUM of negative zeros
  EXPECT_EQ(totals.GetScalar(2).ValueOrDie()->ToString(), "1");
  EXPECT_EQ((*actual)->column(2)->GetScalar(2).ValueOrDie()->ToString(), "10");
  ASSERT_EQ(MetricOf(candidate, "dimension_verified"), 1) << candidate.name();
  ASSERT_FALSE(candidate.children().empty());
  const auto& fast = *candidate.children().front();
  EXPECT_EQ(MetricOf(fast, "shared_rows"), 6);
  ASSERT_FALSE(fast.children().empty());
  const auto& split = *fast.children().front();
  EXPECT_EQ(MetricOf(split, "split_scan_parts"), 3);
  EXPECT_EQ(MetricOf(split, "split_rows_0"), 9);
  EXPECT_EQ(MetricOf(split, "split_rows_1"), 9);
  const auto* producer = FindSharedProducer(fast);
  ASSERT_NE(producer, nullptr);
  EXPECT_EQ(MetricOf(*producer, "single_local_parts"), 3);
  EXPECT_EQ(MetricOf(*producer, "local_rows"), 18);
  EXPECT_EQ(MetricOf(*producer, "local_groups"), 14);
  EXPECT_EQ(packets->scanned_parts().size() - before, 3U);

  // Fit each part in one batch. Both readers select noncontiguous rows from
  // the same arrays, including a NULL input and terms that must cancel in order.
  ProfileNode mixed(true);
  const auto wide = Execute(BandSumQuery("sensors", "sensors"), mixed, /*batch_size=*/32);
  ASSERT_TRUE(wide.ok()) << wide.status();
  EXPECT_TRUE((*wide)->Equals(**expected));
  EXPECT_EQ(MetricOf(mixed, "dimension_verified"), 1);
  const auto* selected = FindSharedProducer(mixed);
  ASSERT_NE(selected, nullptr);
  ASSERT_NE(selected->choices(), nullptr);
  EXPECT_EQ(selected->choices()->group_layout, "single_split");
  EXPECT_EQ(MetricOf(*selected, "single_local_parts"), 3);
  EXPECT_EQ(MetricOf(*selected, "local_rows"), 18);
  EXPECT_EQ(MetricOf(*selected, "local_groups"), 14);
  EXPECT_EQ(MetricSum(*selected, "grouped_lookup_rows"), 0);  // Also needs l.weight.

  // Only the grouping key is needed from the lookup. Evaluate the cast on matched rows.
  ProfileNode independent;
  const auto baseline = Execute(BandSumQuery("sensors", "sensor_copy", kSignedReading), independent,
                                32, {.disabled = true});
  ASSERT_TRUE(baseline.ok()) << baseline.status();
  ASSERT_EQ((*baseline)->num_rows(), 3);
  before = packets->scanned_parts().size();
  ProfileNode lookup_profile;
  const auto computed =
      Execute(BandSumQuery("sensors", "sensors", kSignedReading), lookup_profile, 32);
  ASSERT_TRUE(computed.ok()) << computed.status();
  EXPECT_TRUE((*computed)->Equals(**baseline));
  EXPECT_EQ(MetricOf(lookup_profile, "dimension_verified"), 1);
  EXPECT_EQ(MetricSum(lookup_profile, "shared_fallbacks"), 0);
  EXPECT_EQ(packets->scanned_parts().size() - before, 3U);
  const auto* direct = FindSharedProducer(lookup_profile);
  ASSERT_NE(direct, nullptr);
  EXPECT_EQ(MetricSum(*direct, "grouped_lookup_rows"), 18);
  EXPECT_EQ(MetricSum(*direct, "one_pass_lookup_rows"), 18);

  before = packets->scanned_parts().size();
  ProfileNode ordinary;
  const auto reference = Execute(BandSumQuery("duplicates", "duplicate_copy"), ordinary);
  ASSERT_TRUE(reference.ok()) << reference.status();
  ASSERT_EQ((*reference)->num_rows(), 5);
  EXPECT_EQ(ordinary.name(), "SharedGroupPartitions");
  // A downstream SUM can observe the group order of a standalone split.
  const auto* original = FindSharedProducer(ordinary);
  ASSERT_NE(original, nullptr);
  EXPECT_FALSE(MetricOf(*original, "single_local_parts").has_value());
  EXPECT_EQ(packets->scanned_parts().size() - before, 3U);

  before = packets->scanned_parts().size();
  ProfileNode fallback;
  const auto retried = Execute(BandSumQuery("duplicates", "duplicates"), fallback);
  ASSERT_TRUE(retried.ok()) << retried.status();
  EXPECT_TRUE((*retried)->Equals(**reference));
  EXPECT_EQ(fallback.name(), "DeferredDimensionJoin");
  EXPECT_EQ(MetricOf(fallback, "dimension_fallbacks"), 1);
  // One shared scan for the rejected candidate and one for the original plan.
  EXPECT_EQ(packets->scanned_parts().size() - before, 6U);
  ASSERT_GE(fallback.children().size(), 2U);
  EXPECT_EQ(fallback.children()[1]->name(), "SharedGroupPartitions");

  before = packets->scanned_parts().size();
  ProfileNode disabled;
  const auto separate =
      Execute(BandSumQuery("duplicates", "duplicates"), disabled, 2, {.disabled = true});
  ASSERT_TRUE(separate.ok()) << separate.status();
  EXPECT_TRUE((*separate)->Equals(**reference));
  EXPECT_EQ(MetricOf(disabled, "dimension_fallbacks"), 1);
  ASSERT_GE(disabled.children().size(), 2U);
  EXPECT_NE(disabled.children()[1]->name(), "SharedGroupPartitions");
  EXPECT_EQ(packets->scanned_parts().size() - before, 6U);
}

TEST_F(DeferredDimensionJoinTest, KeepsLookupMissesOutOfZeroBandAfterDecimalDivision) {
  const auto sensors = Sensors(2, "a", "yard");
  sensors->set_claimed_rows(32);
  ASSERT_TRUE(catalog_.Register("sensors", sensors).ok());

  // Channel 1 has no match. Its square would overflow, and its placeholder band is zero.
  // Even a NULL quotient would create a spurious pair for slot 2 if the split lost the mask.
  const auto readings =
      testing::Decimals(12, 2, {"600", "999999999999", "1000", "400", "200", std::nullopt});
  const auto schema =
      arrow::schema({arrow::field("slot", arrow::int64()), arrow::field("channel", arrow::int64()),
                     arrow::field("reading", readings->type())});
  const auto batch = arrow::RecordBatch::Make(
      schema, 6, {Int64s({1, 2, 1, 2, 1, 1}), Int64s({0, 1, 2, 2, 0, 2}), readings});
  const auto packets = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, true);
  packets->set_claimed_rows(20'000'000);
  ASSERT_TRUE(catalog_.Register("packets", packets).ok());
  const auto lookup = arrow::schema(
      {arrow::field("channel", arrow::int64()), arrow::field("band", arrow::int64())});
  const auto bands = arrow::RecordBatch::Make(lookup, 2, {Int64s({0, 2}), Int64s({0, 9})});
  const auto lookup_table =
      std::make_shared<MemoryTable>(lookup, arrow::RecordBatchVector{bands}, true);
  ASSERT_TRUE(catalog_.Register("bands", lookup_table).ok());

  ProfileNode profile;
  const auto query = BandSumQuery("sensors", "sensors", "f.reading*f.reading/2", /*first_band=*/0);
  const auto result = Execute(query, profile, 32);
  ASSERT_TRUE(result.ok()) << result.status();
  ASSERT_EQ((*result)->num_rows(), 1);
  EXPECT_EQ((*result)->column(1)->GetScalar(0).ValueOrDie()->ToString(), "20");
  EXPECT_EQ((*result)->column(2)->GetScalar(0).ValueOrDie()->ToString(), "50");
  EXPECT_EQ(MetricOf(profile, "dimension_verified"), 1);
  EXPECT_EQ(MetricSum(profile, "shared_fallbacks"), 0);
  const auto* producer = FindSharedProducer(profile);
  ASSERT_NE(producer, nullptr);
  EXPECT_EQ(MetricSum(*producer, "one_pass_lookup_rows"), 5);
  EXPECT_EQ(MetricSum(*producer, "selected_quotient_batches"), 1);
  EXPECT_EQ(MetricOf(*producer, "local_rows"), 5);
  EXPECT_EQ(MetricOf(*producer, "local_groups"), 3);
}

TEST_F(DeferredDimensionJoinTest, CompactsSparseIntegerMatchesBeforeComputingDoubleSums) {
  const auto sensors = Sensors(2, "a", "yard");
  sensors->set_claimed_rows(32);
  ASSERT_TRUE(catalog_.Register("sensors", sensors).ok());
  const auto schema =
      arrow::schema({arrow::field("slot", arrow::int64()), arrow::field("channel", arrow::int32()),
                     arrow::field("reading", arrow::float64())});
  const auto batch = arrow::RecordBatch::Make(
      schema, 8,
      {Int64s({1, 1, 2, 4, 1, 1, 2, 4}), testing::Int32s({0, 1, 1, 1, 2, 1, 1, 1}),
       testing::ArrayOf<arrow::DoubleBuilder, double>(
           arrow::float64(), {3., 1e30, 1e30, 1e30, 2., 1e30, 1e30, 1e30})});
  const auto packets = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, true);
  packets->set_claimed_rows(20'000'000);
  ASSERT_TRUE(catalog_.Register("packets", packets).ok());
  const auto lookup = arrow::schema(
      {arrow::field("channel", arrow::int32()), arrow::field("band", arrow::int64())});
  const auto bands = arrow::RecordBatch::Make(lookup, 2, {testing::Int32s({0, 2}), Int64s({7, 9})});
  const auto lookup_table =
      std::make_shared<MemoryTable>(lookup, arrow::RecordBatchVector{bands}, true);
  ASSERT_TRUE(catalog_.Register("bands", lookup_table).ok());

  // The six misses would overflow the cast. INTEGER join keys need the ordinary sparse gather.
  ProfileNode profile;
  const auto result = Execute(BandSumQuery("sensors", "sensors", kSignedReading), profile, 32);
  ASSERT_TRUE(result.ok()) << result.status();
  ASSERT_EQ((*result)->num_rows(), 1);
  EXPECT_EQ((*result)->column(1)->GetScalar(0).ValueOrDie()->ToString(), "3");
  EXPECT_EQ((*result)->column(2)->GetScalar(0).ValueOrDie()->ToString(), "-2");
  EXPECT_EQ(MetricOf(profile, "dimension_verified"), 1);
  EXPECT_EQ(MetricSum(profile, "shared_fallbacks"), 0);
  const auto* producer = FindSharedProducer(profile);
  ASSERT_NE(producer, nullptr);
  EXPECT_EQ(MetricSum(*producer, "window_rows"), 8);
  EXPECT_EQ(MetricSum(*producer, "window_matched"), 2);
  EXPECT_EQ(MetricSum(*producer, "grouped_lookup_rows"), 0);
}

TEST_F(DeferredDimensionJoinTest, DeclinesAWidenedLookupOnlyWhenItsRetainedKeysExceedTheCap) {
  const auto sensors = Sensors(2, "a", "yard");
  sensors->set_claimed_rows(32);
  ASSERT_TRUE(catalog_.Register("sensors", sensors).ok());
  const auto fields =
      arrow::schema({arrow::field("slot", arrow::int64()), arrow::field("channel", arrow::int64()),
                     arrow::field("reading", arrow::int64())});
  const auto batch = arrow::RecordBatch::Make(
      fields, 3, {Int64s({1, 2, 4}), Int64s({0, 1, 2}), Int64s({17, 19, 23})});
  const auto facts = std::make_shared<MemoryTable>(fields, arrow::RecordBatchVector{batch}, true);
  facts->set_claimed_rows(100'000'000);
  ASSERT_TRUE(catalog_.Register("packets", facts).ok());
  const auto lookup_schema = arrow::schema(
      {arrow::field("channel", arrow::int64()), arrow::field("band", arrow::int64())});
  constexpr int64_t kRows = (KeyFilter::kMaxPublishedKeys / 2) + 1;
  for (const bool mixed : {false, true}) {
    SCOPED_TRACE(mixed);
    arrow::RecordBatchVector batches;
    for (int band = 0; band < 2; ++band) {
      std::vector<std::optional<int64_t>> keys;
      std::vector<std::optional<int64_t>> bands;
      for (int64_t i = 0; i < kRows; ++i) {
        keys.emplace_back(i);
        bands.emplace_back(mixed && i == kRows - 1 ? 2 : band);
      }
      batches.push_back(
          arrow::RecordBatch::Make(lookup_schema, kRows, {Int64s(keys), Int64s(bands)}));
    }
    const auto lookup = std::make_shared<MemoryTable>(lookup_schema, std::move(batches), true);
    const std::string_view name = mixed ? "mixed" : "homogeneous";
    ASSERT_TRUE(catalog_.Register(std::string(name), lookup).ok());
    const auto stream = [&](int band) {
      return std::format(
          "SELECT d.code,d.site,d.slot,l.band,SUM(f.reading+l.channel) AS total "
          "FROM packets f JOIN sensors d ON f.slot=d.slot JOIN {} l ON f.channel=l.channel "
          "WHERE l.band={} GROUP BY d.code,d.site,d.slot,l.band",
          name, band);
    };
    constexpr std::string_view kOutput = "a.code,a.band,b.band,a.total,b.total";
    const auto query = std::format(
        "WITH a AS ({}), b AS ({}) SELECT {} FROM a JOIN b "
        "ON a.code=b.code ORDER BY {} LIMIT 20",
        stream(0), stream(1), kOutput, kOutput);
    ProfileNode profile;
    auto result = Execute(query, profile, 4096);
    ASSERT_TRUE(result.ok()) << result.status();
    ASSERT_EQ((*result)->num_rows(), 3);
    ASSERT_EQ(MetricOf(profile, "dimension_verified"), 1);
    const auto& fast = *profile.children().front();
    EXPECT_EQ(MetricOf(fast, "shared_fallbacks"), std::nullopt);
    EXPECT_EQ(MetricOf(fast, "shared_rows"), mixed ? std::optional<int64_t>(6) : std::nullopt);
    // Each homogeneous lookup part is read once by its independent group. The mixed parts
    // retain exactly the cap after filtering and are read just once by the shared producer.
    EXPECT_EQ(lookup->scanned_parts(), (std::vector<int64_t>{0, 1}));
  }
}

TEST_F(DeferredDimensionJoinTest, DropsOrphanBandsBeforePairingGroupedBranches) {
  ASSERT_NO_FATAL_FAILURE(RegisterSensors(2, "a", "yard"));
  // Slot 3 has multiple bands in each fact stream but no dimension row. Pairing its
  // groups before the lookup would do quadratic work and then discard every pair.
  CheckOrdinaryBands("", "", 12);
  CheckOrdinaryBands("", "HAVING f.band>=0", 12);
  CheckOrdinaryBands("", "HAVING d.slot=1", 4);
}

TEST_F(DeferredDimensionJoinTest, PayloadPredicatesStayAtTheirOriginalGroupedInputsOrJoin) {
  ASSERT_NO_FATAL_FAILURE(RegisterSensors(2, "a", "yard"));
  for (const auto& [condition, rows] :
       {std::pair{"WHERE a.site='lab'", 1}, std::pair{"WHERE a.total > a.pos", 2},
        std::pair{"AND a.site <> b.code", 2}}) {
    SCOPED_TRACE(condition);
    CheckOrdinaryBands(condition, "HAVING f.band=0", rows);
  }
}

TEST_F(DeferredDimensionJoinTest, DuplicateBusinessKeyPreservesCrossMatches) {
  ASSERT_NO_FATAL_FAILURE(RegisterSensors(2, "m", "yard"));
  // The two sites for the shared code yield four combinations alongside the all-NULL
  // measure group from slot 4.
  Check(false, 5);
}

TEST_F(DeferredDimensionJoinTest, VerifyKeysOnTheSameReadAsTheDimensionPayload) {
  const auto keys = Sensors(2, "a", "yard");
  const auto payload = Sensors(2, "m", "yard");
  ASSERT_TRUE(
      catalog_.Register("sensors", std::make_shared<SensorPayloadTable>(keys, payload)).ok());
  ASSERT_TRUE(catalog_.Register("sensor_copy", payload).ok());
  Check(false, 5);
}

TEST_F(DeferredDimensionJoinTest, VerifyABusinessKeyEvenWhenOnlyThePayloadIsReturned) {
  ASSERT_NO_FATAL_FAILURE(RegisterSensors(2, "m", "yard"));
  CheckQueries(Query("sensors", "JOIN", "", "a.site"), Query("sensor_copy", "JOIN", "", "a.site"),
               false, 5);
}

TEST_F(DeferredDimensionJoinTest, UnprojectedGroupingColumnPreservesItsScanError) {
  const auto keys = Sensors(2, "a", "yard");
  for (const char* name : {"sensors", "sensor_copy"}) {
    ASSERT_TRUE(catalog_.Register(name, std::make_shared<SensorPayloadTable>(keys, nullptr)).ok());
  }
  // Keep site in both GROUP BY clauses but omit it from both the output and the sort.
  for (const char* name : {"sensor_copy", "sensors"}) {
    ProfileNode profile;
    const auto result = Execute(Query(name, "JOIN", "", "a.code, a.total, b.total"), profile);
    EXPECT_TRUE(result.status().IsIOError()) << result.status();
    EXPECT_TRUE(result.status().message().contains("cannot decode the sensor site"));
  }
}

TEST_F(DeferredDimensionJoinTest, DuplicateDimensionRowPreservesItsContributionToBothSums) {
  ASSERT_NO_FATAL_FAILURE(RegisterSensors(1, "m", "lab"));
  Check(false, 2);
}

TEST_F(DeferredDimensionJoinTest, NullSurrogateUsesOriginalJoin) {
  ASSERT_NO_FATAL_FAILURE(RegisterSensors(std::nullopt, "a", "yard"));
  Check(false, 2);
}

TEST_F(DeferredDimensionJoinTest, NullBusinessKeyUsesOriginalJoin) {
  ASSERT_NO_FATAL_FAILURE(RegisterSensors(2, std::nullopt, "yard"));
  Check(false, 2);
}

TEST_F(DeferredDimensionJoinTest, OuterDimensionJoinKeepsTheOriginalPlan) {
  ASSERT_NO_FATAL_FAILURE(RegisterSensors(2, "a", "yard"));
  ProfileNode profile;
  const auto actual = Execute(Query("sensors", "LEFT JOIN"), profile);
  ASSERT_TRUE(actual.ok()) << actual.status();
  EXPECT_NE(profile.name(), "DeferredDimensionJoin");
}

TEST_F(DeferredDimensionJoinTest, PartialTopNOrderingVerifiesItsLimitBoundary) {
  const auto query = [](std::string_view table) {
    auto sql = Query(table);
    sql.replace(sql.find("ORDER BY"), std::string::npos, "ORDER BY a.site LIMIT 1");
    return sql;
  };
  ASSERT_NO_FATAL_FAILURE(RegisterSensors(2, "a", "yard"));
  CheckQueries(query("sensors"), query("sensor_copy"), true, 1);

  for (const char* name : {"tied_sensors", "tied_copy"}) {
    ASSERT_TRUE(catalog_.Register(name, Sensors(2, "a", "lab")).ok());
  }
  const auto tied = [&](std::string_view first, std::string_view second) {
    auto sql = query(second);
    sql.replace(sql.find("JOIN sensors"), std::string_view("JOIN sensors").size(),
                std::string("JOIN ") + std::string(first));
    return sql;
  };
  CheckQueries(tied("tied_sensors", "tied_sensors"), tied("tied_sensors", "tied_copy"), false, 1);
}

TEST_F(DeferredDimensionJoinTest, RejectsOnlyErrorsFromMatchingDimensionKeys) {
  ASSERT_NO_FATAL_FAILURE(RegisterSensors(2, "a", "yard"));
  // The orphaned slot's total does not fit SMALLINT. It was discarded before the
  // written query compared results. Adding an offset also makes a matched slot overflow.
  for (const int offset : {0, 32700}) {
    SCOPED_TRACE(offset);
    const auto predicate = std::format("AND CAST(b.total + {} AS SMALLINT) > 0", offset);
    ProfileNode baseline;
    const auto reference = Execute(Query("sensor_copy", "JOIN", predicate), baseline);
    ProfileNode candidate;
    const auto result = Execute(Query("sensors", "JOIN", predicate), candidate);
    if (offset == 0) {
      ASSERT_TRUE(reference.ok()) << reference.status();
      ASSERT_TRUE(result.ok()) << result.status();
      EXPECT_EQ((*result)->num_rows(), 2);
      EXPECT_TRUE((*result)->Equals(**reference));
    } else {
      ASSERT_FALSE(reference.ok());
      EXPECT_TRUE(reference.status().message().contains("range")) << reference.status();
      EXPECT_EQ(result.status().ToString(), reference.status().ToString());
    }
  }
}

}  // namespace
}  // namespace antb1::exec
