#include "../window.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <gtest/gtest.h>

#include "antb1/exec/aggregate_state.h"
#include "antb1/exec/memory_budget.h"
#include "antb1/exec/operator.h"
#include "antb1/exec/profile.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/sql_status.h"
#include "antb1/plan/types.h"

#include "../rank_neighbors.h"
#include "exec_test_util.h"
#include "runtime_choice.h"

namespace antb1::exec {
namespace {

using plan::AggKind;
using plan::LogicalType;
using testing::Column;
using testing::ScriptedSource;
class WindowTest : public testing::ExecTest {};

plan::WindowCall Call(AggKind kind, LogicalType type, LogicalType result, bool partition = true) {
  plan::WindowCall call;
  call.aggregate = kind;
  if (kind != AggKind::kCountStar) {
    call.arguments = {Column(1, "v", type)};
  }
  if (partition) {
    call.partition_by = {Column(0, "k", LogicalType::kBigInt)};
  }
  call.frame = plan::WindowCall::Frame::kWholePartition;
  call.type = result;
  call.name = "w";
  return call;
}

plan::WindowCall Prefix(AggKind kind, LogicalType type, LogicalType result, bool partition = true) {
  auto call = Call(kind, type, result, partition);
  call.frame = plan::WindowCall::Frame::kRowsPrefix;
  call.frame_omitted = false;
  return call;
}

plan::WindowCall Rank(LogicalType type = LogicalType::kBigInt, bool descending = false,
                      bool nulls_first = false) {
  return {.kind = plan::WindowCall::Kind::kRank,
          .partition_by = {Column(0, "k", LogicalType::kBigInt)},
          .order_by = {{.column = Column(1, "v", type),
                        .descending = descending,
                        .nulls_first = nulls_first}},
          .name = "rank"};
}

plan::WindowCall RowNumber() {
  auto call = Rank();
  call.kind = plan::WindowCall::Kind::kRowNumber;
  call.name = "row_number";
  return call;
}

TEST_F(WindowTest, RowsPrefixesShareRankLayoutsAndKeepInputIdentity) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto batch =
      arrow::RecordBatch::Make(schema, 7,
                               {testing::Int64s({1, 2, 1, 1, 2, std::nullopt, std::nullopt}),
                                testing::Int64s({3, 8, 1, 3, std::nullopt, 9, 9})});
  auto source = std::make_unique<ScriptedSource>(
      schema, std::vector<Batch>{
                  {.data = batch->Slice(0, 3), .selection = testing::Bools({true, false, true})},
                  {.data = batch->Slice(3), .selection = {}}});
  const auto* observed = source.get();
  auto count = Prefix(AggKind::kCountStar, LogicalType::kBigInt, LogicalType::kBigInt);
  count.order_by = Rank().order_by;
  auto descending = count;
  descending.order_by = Rank(LogicalType::kBigInt, true, true).order_by;
  WindowOperator op(std::move(source),
                    {count, Rank(), descending, count, RowNumber(),
                     Call(AggKind::kCountStar, LogicalType::kBigInt, LogicalType::kBigInt)});
  MemoryBudget budget(1024 * 1024);
  ExecContext ctx{.pool = &budget, .batch_size = 1, .budget = &budget};
  for (int run = 1; run <= 2; ++run) {
    {
      const auto result = Drain(op, ctx);
      ASSERT_TRUE(result.ok()) << result.status();
      EXPECT_EQ(testing::Int64Column(**result, 2),
                (std::vector<std::optional<int64_t>>{2, 1, 3, 1, 1, 2}));
      EXPECT_EQ(testing::Int64Column(**result, 3),
                (std::vector<std::optional<int64_t>>{2, 1, 2, 1, 1, 1}));
      EXPECT_EQ(testing::Int64Column(**result, 4),
                (std::vector<std::optional<int64_t>>{1, 3, 2, 1, 1, 2}));
      EXPECT_EQ(testing::Int64Column(**result, 5), testing::Int64Column(**result, 2));
      EXPECT_EQ(testing::Int64Column(**result, 6), testing::Int64Column(**result, 2));
      EXPECT_EQ(testing::Int64Column(**result, 7),
                (std::vector<std::optional<int64_t>>{3, 3, 3, 1, 2, 2}));
    }
    EXPECT_EQ(observed->opens(), run);
    EXPECT_EQ(observed->closes(), run);
    EXPECT_EQ(budget.bytes_allocated(), 0);
  }
}

TEST_F(WindowTest, UnorderedRowNumberKeepsOffsetsAcrossSelectedInputBatches) {
  const auto schema = arrow::schema({arrow::field("v", arrow::int64())});
  const auto batch =
      arrow::RecordBatch::Make(schema, 8, {testing::Int64s({10, 11, 12, 13, 14, 15, 16, 17})});
  auto row_number = RowNumber();
  row_number.partition_by.clear();
  row_number.order_by.clear();
  auto rank = Rank();
  rank.partition_by.clear();
  rank.order_by.clear();
  for (const bool with_rank : {false, true}) {
    auto source = std::make_unique<ScriptedSource>(
        schema, std::vector<Batch>{
                    {.data = batch->Slice(0, 3), .selection = testing::Bools({true, false, true})},
                    {.data = batch->Slice(3, 2), .selection = testing::Bools({false, false})},
                    {.data = batch->Slice(5), .selection = {}}});
    std::vector<plan::WindowCall> calls{row_number};
    if (with_rank) {
      calls.push_back(rank);
    }
    WindowOperator op(std::move(source), std::move(calls));
    MemoryBudget budget(1024 * 1024);
    ExecContext ctx{.pool = &budget, .batch_size = 1, .budget = &budget};
    {
      const auto result = Drain(op, ctx);
      ASSERT_TRUE(result.ok()) << result.status();
      EXPECT_EQ(testing::Int64Column(**result, 0),
                (std::vector<std::optional<int64_t>>{10, 12, 15, 16, 17}));
      EXPECT_EQ(testing::Int64Column(**result, 1),
                (std::vector<std::optional<int64_t>>{1, 2, 3, 4, 5}));
      if (with_rank) {
        EXPECT_EQ(testing::Int64Column(**result, 2),
                  (std::vector<std::optional<int64_t>>{1, 1, 1, 1, 1}));
      }
    }
    EXPECT_EQ(budget.bytes_allocated(), 0);
  }
}

TEST_F(WindowTest, WholeAverageReusesRankOrderAndKeepsInputOrder) {
  const auto decimal = LogicalType::Decimal(30, 2);
  const auto schema = arrow::schema(
      {arrow::field("k", arrow::int64()), arrow::field("period", arrow::int64()),
       arrow::field("sequence", arrow::int64()), arrow::field("v", plan::ToArrow(decimal))});
  const auto batch = arrow::RecordBatch::Make(
      schema, 8,
      {testing::Int64s({1, 2, 1, 1, 2, 1, std::nullopt, std::nullopt}),
       testing::Int64s({9, 8, 9, std::nullopt, 8, 9, 7, 7}),
       testing::Int64s({3, 5, 1, 3, 2, 2, 9, 9}),
       testing::Decimals(decimal,
                         {"300", "800", "100", std::nullopt, "20", std::nullopt, "-600", "200"})});
  const std::vector<Batch> input = {
      {.data = batch->Slice(0, 3), .selection = testing::Bools({true, false, true})},
      {.data = batch->Slice(3), .selection = nullptr}};
  auto rank = Rank(LogicalType::kBigInt, true, true);
  rank.order_by.push_back({.column = Column(2, "sequence", LogicalType::kBigInt)});
  auto average = Call(AggKind::kAvg, decimal, LogicalType::kDouble);
  average.arguments = {Column(3, "v", decimal)};
  average.partition_by.push_back(rank.order_by.front().column);
  MemoryBudget budget(1024 * 1024);
  ExecContext ctx{.pool = &budget, .batch_size = 2, .budget = &budget};
  {
    WindowOperator avg_only(std::make_unique<ScriptedSource>(schema, input), {average});
    const auto expected = Drain(avg_only, ctx);
    ASSERT_TRUE(expected.ok()) << expected.status();
    const auto averages = (*expected)->column(4);
    for (const bool rank_first : {false, true}) {
      SCOPED_TRACE(rank_first);
      ProfileNode profile;
      WindowOperator both(std::make_unique<ScriptedSource>(schema, input),
                          rank_first ? std::vector{rank, average} : std::vector{average, rank});
      both.set_profile(&profile);
      const auto result = Drain(both, ctx);
      ASSERT_TRUE(result.ok()) << result.status();
      EXPECT_TRUE((*result)->column(rank_first ? 5 : 4)->Equals(*averages));
      EXPECT_EQ(testing::Int64Column(**result, rank_first ? 4 : 5),
                (std::vector<std::optional<int64_t>>{4, 2, 1, 1, 3, 1, 1}));
      EXPECT_TRUE(std::ranges::any_of(profile.metrics(), [](const ProfileMetric& metric) {
        return metric.name == "rank_layout_average_rows" && metric.value == 7;
      }));
    }
  }
  EXPECT_EQ(budget.bytes_allocated(), 0);
}

TEST_F(WindowTest, RankNeighborsUseSelectedRowOrdinalsAndRejectPeers) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto rows = arrow::RecordBatch::Make(
      schema, 5, {testing::Int64s({1, 1, 1, 1, 1}), testing::Int64s({30, 20, 10, 10, 40})});
  for (const bool keep_peer : {false, true}) {
    const std::vector<Batch> input = {
        {.data = rows->Slice(0, 3), .selection = testing::Bools({true, false, true})},
        {.data = rows->Slice(3), .selection = testing::Bools({keep_peer, true})}};
    auto rank = Rank();
    rank.id = plan::ColumnId{1};
    RankNeighborLayout layout(rank.id, arrow::default_memory_pool());
    WindowOperator window(std::make_unique<ScriptedSource>(schema, input), {rank});
    const auto result = Drain(window, ExecContext{.batch_size = 1, .rank_neighbors = &layout});
    ASSERT_TRUE(result.ok()) << result.status();
    ASSERT_EQ(layout.ready, !keep_peer);
    if (!keep_peer) {
      EXPECT_EQ(testing::Int64Column(**result, 1),
                (std::vector<std::optional<int64_t>>{30, 10, 40}));
      EXPECT_EQ(layout.Neighbor(0, -1), 1U);
      EXPECT_EQ(layout.Neighbor(0, 1), 2U);
      EXPECT_EQ(layout.Neighbor(2, 1), std::nullopt);
    }
  }
}

TEST_F(WindowTest, RankOrderUsesOriginalOverflowOrderForWideAverage) {
  const auto decimal = LogicalType::Decimal(38, 0);
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("sequence", arrow::int64()),
                     arrow::field("v", plan::ToArrow(decimal))});
  const std::string largest(38, '9');
  const auto batch =
      arrow::RecordBatch::Make(schema, 3,
                               {testing::Int64s({1, 1, 1}), testing::Int64s({1, 3, 2}),
                                testing::Decimals(decimal, {largest, largest, "-" + largest})});
  auto average = Call(AggKind::kAvg, decimal, LogicalType::kDouble);
  average.arguments = {Column(2, "v", decimal)};
  const std::vector<Batch> input{{.data = batch, .selection = nullptr}};
  WindowOperator separate(std::make_unique<ScriptedSource>(schema, input), {average});
  WindowOperator combined(std::make_unique<ScriptedSource>(schema, input), {Rank(), average});
  const auto expected = Drain(separate, ExecContext{});
  ASSERT_TRUE(expected.status().IsExecutionError()) << expected.status();
  const auto result = Drain(combined, ExecContext{});
  EXPECT_EQ(result.status(), expected.status());
}

TEST_F(WindowTest, RowsPrefixesCarryStateAcrossChunksAndResetPartitions) {
  constexpr int64_t kRows = 65539;
  arrow::Int64Builder keys;
  arrow::Int64Builder values;
  for (int64_t i = 0; i < kRows; ++i) {
    ASSERT_TRUE(keys.Append(i < 65537 ? 0 : 1).ok());
    if (i == 65535 || i == 65537) {
      ASSERT_TRUE(values.AppendNull().ok());
    } else {
      ASSERT_TRUE(values.Append(i == 0 ? 7 : 3).ok());
    }
  }
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto batch = arrow::RecordBatch::Make(
      schema, kRows, {keys.Finish().ValueOrDie(), values.Finish().ValueOrDie()});
  auto source = std::make_unique<ScriptedSource>(
      schema, std::vector<Batch>{{.data = batch->Slice(0, 65535), .selection = {}},
                                 {.data = batch->Slice(65535), .selection = {}}});
  auto row_number = RowNumber();
  row_number.order_by.clear();
  WindowOperator op(
      std::move(source),
      {Prefix(AggKind::kCountStar, LogicalType::kBigInt, LogicalType::kBigInt),
       Prefix(AggKind::kCount, LogicalType::kBigInt, LogicalType::kBigInt),
       Prefix(AggKind::kMin, LogicalType::kBigInt, LogicalType::kBigInt),
       Prefix(AggKind::kMax, LogicalType::kBigInt, LogicalType::kBigInt), row_number});
  ExecContext ctx;
  ctx.batch_size = 65536;
  const auto result = Drain(op, ctx);
  ASSERT_TRUE(result.ok()) << result.status();
  const auto counts = testing::Int64Column(**result, 2);
  EXPECT_EQ(testing::Int64Column(**result, 6), counts);
  ASSERT_EQ(counts.size(), static_cast<std::size_t>(kRows));
  for (std::size_t i = 0; i < counts.size(); ++i) {
    EXPECT_EQ(counts[i], static_cast<int64_t>(i < 65537 ? i + 1 : i - 65536));
  }
  const auto valid_counts = testing::Int64Column(**result, 3);
  const auto minima = testing::Int64Column(**result, 4);
  const auto maxima = testing::Int64Column(**result, 5);
  // Both input and output chunk boundaries carry argument state, including the maximum in the
  // first input chunk. The new partition starts with NULL and resets all three aggregates.
  for (const std::size_t i : {0U, 65534U, 65535U, 65536U, 65537U, 65538U}) {
    SCOPED_TRACE(i);
    EXPECT_EQ(valid_counts[i], static_cast<int64_t>(i < 65535 ? i + 1 : i < 65537 ? i : i - 65537));
    EXPECT_EQ(minima[i], i == 65537 ? std::nullopt : std::optional<int64_t>(i == 0 ? 7 : 3));
    EXPECT_EQ(maxima[i], i == 65537 ? std::nullopt : std::optional<int64_t>(i < 65537 ? 7 : 3));
  }
}

// Exercise the executor path deterministically on the test thread.
class InlineWindowExecutor final : public arrow::internal::Executor {
 public:
  int GetCapacity() override { return 4; }

 protected:
  arrow::Status SpawnReal(arrow::internal::TaskHints /*hints*/,
                          arrow::internal::FnOnce<void()> task, arrow::StopToken /*stop_token*/,
                          StopCallback&& /*stop_callback*/) override {
    std::move(task)();
    return arrow::Status::OK();
  }
};

TEST_F(WindowTest, BucketWorkersWriteNullablePrefixesToTheirOriginalBatchPositions) {
  constexpr int64_t kRows = (4 * 65536) + 13;
  arrow::Int64Builder keys;
  arrow::Int64Builder values;
  arrow::Int64Builder sequence;
  ASSERT_TRUE(keys.Reserve(kRows).ok());
  ASSERT_TRUE(values.Reserve(kRows).ok());
  ASSERT_TRUE(sequence.Reserve(kRows).ok());
  for (int64_t i = 0; i < kRows; ++i) {
    if (i % 97 == 0) {
      keys.UnsafeAppendNull();
    } else {
      keys.UnsafeAppend(i % 53);
    }
    if (i % 97 == 0 || i % 11 == 0) {
      values.UnsafeAppendNull();
    } else {
      values.UnsafeAppend(i % 271);
    }
    // Equal order keys within a partition straddle input batches.
    sequence.UnsafeAppend(i / 149);
  }
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64()),
                     arrow::field("seq", arrow::int64())});
  const auto batch = arrow::RecordBatch::Make(
      schema, kRows,
      {keys.Finish().ValueOrDie(), values.Finish().ValueOrDie(), sequence.Finish().ValueOrDie()});
  auto sum = Prefix(AggKind::kSum, LogicalType::kBigInt, LogicalType::kHugeInt);
  auto max = Prefix(AggKind::kMax, LogicalType::kBigInt, LogicalType::kBigInt);
  sum.order_by = {{.column = Column(2, "seq", LogicalType::kBigInt), .descending = true}};
  max.order_by = sum.order_by;
  auto row_number = RowNumber();
  row_number.order_by = sum.order_by;
  // The four worker ranges cross batch boundaries and split individual batches.
  std::vector<Batch> batches;
  int64_t begin = 0;
  for (const auto end : std::array<int64_t, 5>{100003, 100004, 160007, 200000, kRows}) {
    batches.push_back({.data = batch->Slice(begin, end - begin)});
    begin = end;
  }
  MemoryBudget budget(std::nullopt);
  const auto run = [&](arrow::internal::Executor* executor, ProfileNode& profile) {
    auto source = std::make_unique<ScriptedSource>(schema, batches);
    WindowOperator op(std::move(source), {sum, max, row_number});
    op.set_profile(&profile);
    ExecContext ctx{.pool = &budget,
                    .batch_size = 509,
                    .executor = executor,
                    .threads = executor == nullptr ? 1 : 4,
                    .budget = &budget};
    return Drain(op, ctx);
  };
  const auto parallel_chunks = [](const ProfileNode& node) {
    const auto metrics = node.metrics();
    const auto chunks = std::ranges::find(metrics, "parallel_bucket_chunks", &ProfileMetric::name);
    return chunks == metrics.end() ? 0 : chunks->value;
  };
  ProfileNode serial_profile(true);
  const auto serial = run(nullptr, serial_profile);
  ASSERT_TRUE(serial.ok()) << serial.status();
  EXPECT_EQ(parallel_chunks(serial_profile), 0);
  testing::ExpectRuntimeChoice(serial_profile, "window_order", "serial",
                               plan::TraceOutcome::kApplied, {{"threads", 1}, {"local", 0}});
  InlineWindowExecutor executor;
  ProfileNode profile(true);
  const auto bucketed = run(&executor, profile);
  ASSERT_TRUE(bucketed.ok()) << bucketed.status();
  EXPECT_TRUE((*serial)->Equals(**bucketed));
  EXPECT_EQ(parallel_chunks(profile), 4);
  const auto metrics = profile.metrics();
  const auto direct = std::ranges::find(metrics, "direct_prefix_columns", &ProfileMetric::name);
  ASSERT_NE(direct, metrics.end());
  EXPECT_EQ(direct->value, 3);
  const auto packed = std::ranges::find(metrics, "packed_sort_rows", &ProfileMetric::name);
  ASSERT_NE(packed, metrics.end());
  EXPECT_GT(packed->value, 0);
  testing::ExpectRuntimeChoice(profile, "window_order", "packed_sort", plan::TraceOutcome::kApplied,
                               {{"rows", kRows}});
  testing::ExpectRuntimeChoice(profile, "window_reuse", "same_specification",
                               plan::TraceOutcome::kApplied, {{"source", 0}, {"call", 1}});

  // The first task has already filled part of the histogram when the next submission fails.
  const auto retained = budget.bytes_allocated();
  {
    testing::ThrowingExecutor failure(&executor, 1);
    ProfileNode retry_profile(true);
    const auto retry = run(&failure, retry_profile);
    ASSERT_TRUE(retry.ok()) << retry.status();
    EXPECT_TRUE((*serial)->Equals(**retry));
    EXPECT_EQ(parallel_chunks(retry_profile), 0);
    testing::ExpectRuntimeChoice(retry_profile, "window_order", "local_memory",
                                 plan::TraceOutcome::kRejected);
  }
  EXPECT_EQ(budget.bytes_allocated(), retained);
}

TEST_F(WindowTest, ReadyDirectPrefixesStopAtShortPiecesAndNeedNoFurtherBudget) {
  constexpr int64_t kPiece = 65'536;
  constexpr int64_t kRows = (4 * kPiece) + 7;
  arrow::Int64Builder sequence;
  ASSERT_TRUE(sequence.Reserve(kRows).ok());
  for (int64_t i = 0; i < kRows; ++i) {
    sequence.UnsafeAppend(kRows - i);
  }
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto keys = arrow::MakeArrayFromScalar(arrow::Int64Scalar(1), kRows).ValueOrDie();
  const auto values = sequence.Finish().ValueOrDie();
  const auto input = arrow::RecordBatch::Make(schema, kRows, {keys, values});
  const std::vector<Batch> batches{{.data = input->Slice(0, 2 * kPiece)},
                                   {.data = input->Slice(2 * kPiece, kPiece + 7)},
                                   {.data = input->Slice((3 * kPiece) + 7)}};
  auto count = Prefix(AggKind::kCountStar, LogicalType::kBigInt, LogicalType::kBigInt);
  count.order_by = Rank().order_by;
  constexpr int64_t kLimit = int64_t{128} * 1024 * 1024;
  MemoryBudget budget(kLimit);
  InlineWindowExecutor executor;
  ExecContext ctx{.pool = &budget,
                  .batch_size = kPiece,
                  .executor = &executor,
                  .threads = 4,
                  .budget = &budget};
  WindowOperator op(std::make_unique<ScriptedSource>(schema, batches), {count});
  ASSERT_TRUE(op.Open(ctx).ok());
  EXPECT_EQ(op.ReadyBatches(3, 1, kPiece), 0U);
  MemoryReservation pressure;
  pressure.Reset(&budget);
  int64_t offset = 0;
  for (const auto rows : std::array<int64_t, 5>{kPiece, kPiece, kPiece, 7, kPiece}) {
    const auto out = op.Next();
    ASSERT_TRUE(out.ok()) << out.status();
    ASSERT_FALSE(out->end());
    EXPECT_EQ(out->selection, nullptr);
    // Ascending counts over the descending input return to their original positions.
    const auto expected = values->Slice(offset, rows);
    EXPECT_TRUE(out->data->column(1)->Equals(expected));
    EXPECT_TRUE(out->data->column(2)->Equals(expected));
    offset += rows;
    if (offset == kPiece) {
      EXPECT_EQ(op.ReadyBatches(0, 1, kPiece), 0U);
      EXPECT_EQ(op.ReadyBatches(1, 1, kPiece), 1U);
      EXPECT_EQ(op.ReadyBatches(3, 1, kPiece - 1), 0U);
      EXPECT_EQ(op.ReadyBatches(3, 7, kPiece), 3U);
      ASSERT_EQ(op.ReadyBatches(3, kPiece, kPiece), 2U);
      // Both promised pulls must succeed even if another operator takes all the headroom.
      ASSERT_TRUE(pressure.Resize(kLimit - budget.bytes_allocated()).ok());
    } else if (offset == 3 * kPiece) {
      pressure.Release();
      EXPECT_EQ(op.ReadyBatches(3, 8, kPiece), 0U);
      EXPECT_EQ(op.ReadyBatches(3, 7, 7), 1U);
    }
  }
  EXPECT_EQ(op.ReadyBatches(3, 1, kPiece), 0U);
  ASSERT_TRUE(op.Next().ValueOrDie().end());
  EXPECT_EQ(op.ReadyBatches(3, 1, kPiece), 0U);
  ASSERT_TRUE(op.Open(ctx).ok());
  EXPECT_EQ(op.ReadyBatches(3, 1, kPiece), 0U);
  ASSERT_TRUE(op.Close().ok());
  EXPECT_EQ(budget.bytes_allocated(), 0);

  // A second specification that still needs a gather prevents advertising the whole batch.
  const auto whole = Call(AggKind::kCountStar, LogicalType::kBigInt, LogicalType::kBigInt);
  WindowOperator mixed(std::make_unique<ScriptedSource>(schema, batches), {count, whole});
  ASSERT_TRUE(mixed.Open(ctx).ok());
  ASSERT_FALSE(mixed.Next().ValueOrDie().end());
  EXPECT_EQ(mixed.ReadyBatches(3, 1, kPiece), 0U);
  ASSERT_TRUE(mixed.Close().ok());
  EXPECT_EQ(budget.bytes_allocated(), 0);
}

// The producer advertises 32 buckets and supplies one bucket ID per batch.
class BucketSource final : public Operator {
 public:
  BucketSource(const std::shared_ptr<arrow::Schema>& schema, std::vector<Batch> batches,
               std::vector<std::size_t> buckets)
      : source_(schema, std::move(batches)), buckets_(std::move(buckets)) {}
  const std::shared_ptr<arrow::Schema>& output_schema() const override {
    return source_.output_schema();
  }
  const BatchPartition* RequestPartitioning(int column, PartitionRequest /*request*/) override {
    return column == 0 ? &partition_ : nullptr;
  }
  arrow::Status Open(ExecContext& ctx) override {
    next_ = 0;
    return source_.Open(ctx);
  }
  arrow::Result<Batch> Next() override {
    ARROW_ASSIGN_OR_RAISE(auto batch, source_.Next());
    if (!batch.end()) {
      partition_.bucket = buckets_.at(next_++);
    }
    return batch;
  }
  arrow::Status Close() override { return source_.Close(); }

 private:
  ScriptedSource source_;
  std::vector<std::size_t> buckets_;
  std::size_t next_ = 0;
  BatchPartition partition_{.count = 32};
};

TEST_F(WindowTest, RankBucketsPreferCompletePartitionsBeforeSortingRuns) {
  constexpr int64_t kRows = (2 * 65536) + 11;
  InlineWindowExecutor executor;
  for (const bool mixed : {true, false}) {
    arrow::Int64Builder keys;
    arrow::Int64Builder scores;
    ASSERT_TRUE(keys.Reserve(kRows).ok());
    ASSERT_TRUE(scores.Reserve(kRows).ok());
    for (int64_t i = 0; i < kRows; ++i) {
      if (mixed && i % 257 < 128) {
        keys.UnsafeAppendNull();
      } else {
        keys.UnsafeAppend(1);
      }
      scores.UnsafeAppend(i % 31);
    }
    const auto schema =
        arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
    const auto batch = arrow::RecordBatch::Make(
        schema, kRows, {keys.Finish().ValueOrDie(), scores.Finish().ValueOrDie()});
    const std::vector<Batch> batches{{.data = batch->Slice(0, 47003), .selection = {}},
                                     {.data = batch->Slice(47003), .selection = {}}};
    WindowOperator serial(std::make_unique<ScriptedSource>(schema, batches), {Rank()});
    ProfileNode serial_profile(true);
    serial.set_profile(&serial_profile);
    ExecContext one;
    const auto expected = Drain(serial, one);
    ASSERT_TRUE(expected.ok()) << expected.status();
    testing::ExpectRuntimeChoice(serial_profile, "window_order", "standalone_rank",
                                 plan::TraceOutcome::kApplied, {{"rank", 1}, {"local", 0}});
    WindowOperator distributed(
        std::make_unique<BucketSource>(schema, batches, std::vector<std::size_t>{13, 13}),
        {Rank()});
    ProfileNode profile(true);
    distributed.set_profile(&profile);
    ExecContext ctx{.executor = &executor, .threads = 4};
    const auto actual = Drain(distributed, ctx);
    ASSERT_TRUE(actual.ok()) << actual.status();
    EXPECT_TRUE((*expected)->Equals(**actual));
    testing::ExpectRuntimeChoice(profile, "window_order", "upstream_partition",
                                 plan::TraceOutcome::kApplied, {{"rank", 1}});
    testing::ExpectRuntimeChoice(
        profile, "rank_split", mixed ? "different_partitions" : "same_quartiles",
        mixed ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected, {{"rows", kRows}});
    const auto metrics = profile.metrics();
    EXPECT_EQ(std::ranges::contains(metrics, "rank_extra_runs", &ProfileMetric::name), !mixed);
    const auto splits = std::ranges::find(metrics, "rank_bucket_splits", &ProfileMetric::name);
    if (mixed) {
      ASSERT_NE(splits, metrics.end());
      EXPECT_EQ(splits->value, 1);
    } else {
      EXPECT_EQ(splits, metrics.end());
    }
    auto average = Call(AggKind::kAvg, LogicalType::kBigInt, LogicalType::kDouble);
    auto calls = std::vector{Rank(), average};
    WindowOperator plain(std::make_unique<ScriptedSource>(schema, batches), calls);
    WindowOperator local(std::make_unique<ScriptedSource>(schema, batches), std::move(calls));
    ProfileNode local_profile(true);
    local.set_profile(&local_profile);
    const auto plain_result = Drain(plain, one);
    const auto local_result = Drain(local, ctx);
    ASSERT_TRUE(plain_result.ok()) << plain_result.status();
    ASSERT_TRUE(local_result.ok()) << local_result.status();
    EXPECT_TRUE((*plain_result)->Equals(**local_result));
    const auto local_metrics = local_profile.metrics();
    const auto ordered =
        std::ranges::find(local_metrics, "local_rank_order_rows", &ProfileMetric::name);
    ASSERT_NE(ordered, local_metrics.end());
    EXPECT_EQ(ordered->value, kRows);
    testing::ExpectRuntimeChoice(local_profile, "window_order", "local_hash",
                                 plan::TraceOutcome::kApplied, {{"rows", kRows}});
    testing::ExpectRuntimeChoice(local_profile, "window_reuse", "rank_average",
                                 plan::TraceOutcome::kApplied, {{"source", 0}, {"call", 1}});
  }
}

TEST_F(WindowTest, RankSplitsMixedBucketsEvenWithTwoBucketsPerWorker) {
  // Four populated buckets on two workers. Each large bucket has halves just below
  // one quarter of all rows, but large enough to sort separately with eight tasks.
  constexpr int64_t kHalfRows = 65'536;
  constexpr int64_t kRows = 2 * kHalfRows;
  arrow::Int64Builder keys;
  arrow::Int64Builder scores;
  ASSERT_TRUE(keys.Reserve(kRows).ok());
  ASSERT_TRUE(scores.Reserve(kRows).ok());
  for (int64_t i = 0; i < kRows; ++i) {
    if (i % 257 < 128) {
      keys.UnsafeAppendNull();
    } else {
      keys.UnsafeAppend(1);
    }
    if (i % 11 == 0) {
      scores.UnsafeAppendNull();
    } else {
      scores.UnsafeAppend(i % 31);
    }
  }
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto values = scores.Finish().ValueOrDie();
  const auto mixed = arrow::RecordBatch::Make(schema, kRows, {keys.Finish().ValueOrDie(), values});
  const auto uniform = [&](int64_t key, int64_t rows) {
    const auto column = arrow::MakeArrayFromScalar(arrow::Int64Scalar(key), rows).ValueOrDie();
    return arrow::RecordBatch::Make(schema, rows, {column, values->Slice(0, rows)});
  };
  const std::vector<Batch> batches{{.data = mixed->Slice(0, 47003)},
                                   {.data = uniform(2, kRows)},
                                   {.data = uniform(3, 8)},
                                   {.data = mixed->Slice(47003)},
                                   {.data = uniform(4, 8)}};
  WindowOperator serial(std::make_unique<ScriptedSource>(schema, batches), {Rank()});
  const auto expected = Drain(serial, ExecContext{});
  ASSERT_TRUE(expected.ok()) << expected.status();
  WindowOperator distributed(
      std::make_unique<BucketSource>(schema, batches, std::vector<std::size_t>{2, 9, 13, 2, 25}),
      {Rank()});
  InlineWindowExecutor executor;
  ProfileNode profile(true);
  distributed.set_profile(&profile);
  const auto result = Drain(distributed, {.executor = &executor, .threads = 2});
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_TRUE((*expected)->Equals(**result));
  testing::ExpectRuntimeChoice(
      profile, "rank_split", "different_partitions", plan::TraceOutcome::kApplied,
      {{"rows", kRows}, {"tasks", 4}, {"min_half", kHalfRows}, {"task_limit", 8}});
  testing::ExpectRuntimeChoice(profile, "rank_split", "same_quartiles",
                               plan::TraceOutcome::kRejected, {{"rows", kRows}});
  const auto metrics = profile.metrics();
  const auto splits = std::ranges::find(metrics, "rank_bucket_splits", &ProfileMetric::name);
  ASSERT_NE(splits, metrics.end());
  EXPECT_EQ(splits->value, 1);
  EXPECT_FALSE(std::ranges::contains(metrics, "rank_extra_runs", &ProfileMetric::name));
  EXPECT_FALSE(std::ranges::contains(metrics, "rank_fill_tasks", &ProfileMetric::name));
  testing::ExpectRuntimeChoice(profile, "work_split", "no_spare_workers",
                               plan::TraceOutcome::kRejected);
}

TEST_F(WindowTest, ParallelRankMergesKeepPeersAcrossRunsAndOddTails) {
  constexpr int64_t kRows = (4 * 65'536) + 13;
  arrow::Int64Builder keys;
  arrow::Int64Builder scores;
  ASSERT_TRUE(keys.Reserve(kRows).ok());
  ASSERT_TRUE(scores.Reserve(kRows).ok());
  for (int64_t i = 0; i < kRows; ++i) {
    // The sample sees only one partition. The small second partition makes the
    // last run mixed. All scores occur in many runs, including the NULL peers.
    if (i >= kRows - 257) {
      keys.UnsafeAppendNull();
    } else {
      keys.UnsafeAppend(1);
    }
    if (i % 7 == 0) {
      scores.UnsafeAppendNull();
    } else {
      scores.UnsafeAppend(i % 11);
    }
  }
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto batch = arrow::RecordBatch::Make(
      schema, kRows, {keys.Finish().ValueOrDie(), scores.Finish().ValueOrDie()});
  const auto call = Rank(LogicalType::kBigInt, true, true);
  InlineWindowExecutor executor;
  for (const bool small_bucket : {false, true}) {
    std::vector<Batch> batches{{.data = batch->Slice(0, 100000)}, {.data = batch->Slice(100000)}};
    std::vector<std::size_t> buckets{19, 19};
    if (small_bucket) {
      // Keep one task on the fused path and split the principal bucket three ways.
      batches.push_back({.data = arrow::RecordBatch::Make(
                             schema, 2, {testing::Int64s({2, 2}), testing::Int64s({5, 6})})});
      buckets.push_back(4);
    }
    WindowOperator serial(std::make_unique<ScriptedSource>(schema, batches), {call});
    const auto expected = Drain(serial, {});
    ASSERT_TRUE(expected.ok()) << expected.status();
    WindowOperator op(std::make_unique<BucketSource>(schema, batches, buckets), {call});
    ProfileNode profile(true);
    op.set_profile(&profile);
    const auto actual = Drain(op, {.executor = &executor, .threads = 4});
    ASSERT_TRUE(actual.ok()) << actual.status();
    EXPECT_TRUE((*expected)->Equals(**actual));
    testing::ExpectRuntimeChoice(profile, "work_split", "spare_workers",
                                 plan::TraceOutcome::kApplied, {{"extra", small_bucket ? 2 : 3}});
    const auto metrics = profile.metrics();
    const auto fill = std::ranges::find(metrics, "rank_fill_tasks", &ProfileMetric::name);
    ASSERT_NE(fill, metrics.end());
    EXPECT_EQ(fill->value, small_bucket ? 3 : 2);
    EXPECT_TRUE(std::ranges::contains(metrics, "rank_merge", &ProfileMetric::name));
    EXPECT_TRUE(std::ranges::contains(metrics, "rank_merge_buffer", &ProfileMetric::name));
    const auto packed = std::ranges::find(metrics, "packed_sort_rows", &ProfileMetric::name);
    ASSERT_NE(packed, metrics.end());
    EXPECT_EQ(packed->value, kRows);

    testing::RefusingExecutor fail(&executor, 1, arrow::Status::Cancelled("fill cancelled"));
    WindowOperator cancelled(std::make_unique<BucketSource>(schema, batches, buckets), {call});
    const auto failed = Drain(cancelled, {.executor = &fail, .threads = 4});
    EXPECT_TRUE(failed.status().IsCancelled()) << failed.status();
  }
}

TEST_F(WindowTest, RankRunScratchRefusalFallsBackButSubmissionFailurePropagates) {
  constexpr int64_t kRows = int64_t{2} * 65'536;
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto values = arrow::MakeArrayFromScalar(arrow::Int64Scalar(1), kRows).ValueOrDie();
  const auto batch = arrow::RecordBatch::Make(schema, kRows, {values, values});
  const auto input = [&] {
    return std::make_unique<BucketSource>(schema, std::vector<Batch>{{.data = batch}},
                                          std::vector<std::size_t>{2});
  };
  InlineWindowExecutor executor;
  // Limit only the pool. Ranks, row references and starts need 17 bytes per row;
  // another eight bytes per row for the merge buffer would exceed this cap.
  MemoryBudget limited(21 * kRows);
  {
    WindowOperator op(input(), {Rank()});
    ProfileNode profile(true);
    op.set_profile(&profile);
    const auto result = Drain(op, {.pool = &limited, .executor = &executor, .threads = 2});
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_TRUE((*result)->column(2)->Equals((*result)->column(0)));
    testing::ExpectRuntimeChoice(profile, "rank_merge", "memory", plan::TraceOutcome::kRejected);
    EXPECT_FALSE(std::ranges::contains(profile.metrics(), "rank_extra_runs", &ProfileMetric::name));
  }
  EXPECT_EQ(limited.bytes_allocated(), 0);

  MemoryBudget budget(std::nullopt);
  for (const int spawn : {0, 2, 4}) {
    testing::RefusingExecutor fail(&executor, spawn, arrow::Status::Cancelled("rank cancelled"));
    WindowOperator op(input(), {Rank()});
    const auto result =
        Drain(op, {.pool = &budget, .executor = &fail, .threads = 2, .budget = &budget});
    EXPECT_TRUE(result.status().IsCancelled()) << result.status();
    EXPECT_EQ(budget.bytes_allocated(), 0);
  }
}

TEST_F(WindowTest, RankPeersAcrossMasksBatchesAndSpecificationsKeepRowIdentity) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto batch =
      arrow::RecordBatch::Make(schema, 8,
                               {testing::Int64s({1, 2, 1, 1, 2, std::nullopt, std::nullopt, 2}),
                                testing::Int64s({3, 5, 1, 3, std::nullopt, 9, 9, 5})});
  auto source = std::make_unique<ScriptedSource>(
      schema, std::vector<Batch>{
                  {.data = batch->Slice(0, 3), .selection = testing::Bools({true, false, true})},
                  {.data = batch->Slice(3, 2), .selection = {}},
                  {.data = batch->Slice(5), .selection = {}}});
  const auto* observed = source.get();
  auto global = Rank();
  global.partition_by.clear();
  auto unordered = Rank();
  unordered.order_by.clear();
  WindowOperator op(std::move(source),
                    {Rank(), Rank(), Rank(LogicalType::kBigInt, true, true), global, unordered,
                     Call(AggKind::kCountStar, LogicalType::kBigInt, LogicalType::kBigInt)});
  MemoryBudget budget(1024 * 1024);
  ExecContext ctx{.pool = &budget, .batch_size = 1, .budget = &budget};
  for (int run = 1; run <= 2; ++run) {
    {
      const auto output = Drain(op, ctx);
      ASSERT_TRUE(output.ok()) << output.status();
      const auto column = [&](int i) { return testing::Int64Column(**output, i); };
      EXPECT_EQ(column(2), (std::vector<std::optional<int64_t>>{2, 1, 2, 2, 1, 1, 1}));
      EXPECT_EQ(column(3), column(2));
      EXPECT_EQ(column(4), (std::vector<std::optional<int64_t>>{1, 3, 1, 1, 1, 1, 2}));
      EXPECT_EQ(column(5), (std::vector<std::optional<int64_t>>{2, 1, 2, 7, 5, 5, 4}));
      EXPECT_EQ(column(6), (std::vector<std::optional<int64_t>>{1, 1, 1, 1, 1, 1, 1}));
      EXPECT_EQ(column(7), (std::vector<std::optional<int64_t>>{3, 3, 3, 2, 2, 2, 2}));
    }
    EXPECT_EQ(observed->opens(), run);
    EXPECT_EQ(observed->closes(), run);
    EXPECT_EQ(observed->pulls(), run * 4);
    EXPECT_EQ(budget.bytes_allocated(), 0);
  }
  ASSERT_TRUE(op.Open(ctx).ok());
  {
    const auto first = op.Next();
    ASSERT_TRUE(first.ok()) << first.status();
    EXPECT_EQ(first->data->column(2), first->data->column(3));
  }
  ASSERT_TRUE(op.Close().ok());
  EXPECT_EQ(budget.bytes_allocated(), 0);
}

TEST_F(WindowTest, RankUsesEverySupportedOrderingTypeAndNullDirection) {
  const std::vector<std::pair<LogicalType, std::shared_ptr<arrow::Array>>> inputs{
      {LogicalType::kSmallInt, testing::Int16s({2, 1, 2, std::nullopt, 3, 1, std::nullopt})},
      {LogicalType::kInteger, testing::Int32s({2, 1, 2, std::nullopt, 3, 1, std::nullopt})},
      {LogicalType::kBigInt, testing::Int64s({2, 1, 2, std::nullopt, 3, 1, std::nullopt})},
      {LogicalType::kUSmallInt, testing::UInt16s({2, 1, 2, std::nullopt, 3, 1, std::nullopt})},
      {LogicalType::kDouble,
       testing::ArrayOf<arrow::DoubleBuilder>(
           arrow::float64(),
           std::vector<std::optional<double>>{2, 1, 2, std::nullopt, 3, 1, std::nullopt})},
      {LogicalType::kHugeInt,
       testing::Decimals(38, 0, {"2", "1", "2", std::nullopt, "3", "1", std::nullopt})},
      {LogicalType::Decimal(12, 2),
       testing::Decimals(12, 2, {"2", "1", "2", std::nullopt, "3", "1", std::nullopt})},
      {LogicalType::Decimal(30, 7),
       testing::Decimals(30, 7, {"2", "1", "2", std::nullopt, "3", "1", std::nullopt})},
      {LogicalType::kVarchar,
       testing::Strings({"b", "a", "b", std::nullopt, "c", "a", std::nullopt})},
      {LogicalType::kDate, testing::Dates({2, 1, 2, std::nullopt, 3, 1, std::nullopt})},
      {LogicalType::kTimestamp, testing::Timestamps({2, 1, 2, std::nullopt, 3, 1, std::nullopt})}};
  for (const auto& [type, values] : inputs) {
    SCOPED_TRACE(values->type()->ToString());
    const auto schema =
        arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", values->type())});
    const auto batch =
        arrow::RecordBatch::Make(schema, 7, {testing::Int64s({1, 1, 1, 1, 1, 1, 1}), values});
    auto source = std::make_unique<ScriptedSource>(
        schema, std::vector<Batch>{{.data = batch->Slice(0, 2), .selection = {}},
                                   {.data = batch->Slice(2), .selection = {}}});
    WindowOperator op(std::move(source), {Rank(type), Rank(type, true, true)});
    ExecContext ctx;
    ctx.batch_size = 2;
    const auto output = Drain(op, ctx);
    ASSERT_TRUE(output.ok()) << output.status();
    EXPECT_EQ(testing::Int64Column(**output, 2),
              (std::vector<std::optional<int64_t>>{3, 1, 3, 6, 5, 1, 6}));
    EXPECT_EQ(testing::Int64Column(**output, 3),
              (std::vector<std::optional<int64_t>>{4, 6, 4, 1, 3, 6, 1}));
  }
}

TEST_F(WindowTest, RankPartitionAndPeerEqualityNormalizeNaNsAndSignedZeros) {
  const auto values = testing::ArrayOf<arrow::DoubleBuilder>(
      arrow::float64(), std::vector<std::optional<double>>{std::nan("1"), -0.0, std::nullopt,
                                                           std::nan("2"), 0.0, 3.0});
  const auto schema =
      arrow::schema({arrow::field("k", arrow::float64()), arrow::field("v", arrow::float64())});
  const auto batch = arrow::RecordBatch::Make(schema, 6, {values, values});
  auto source = std::make_unique<ScriptedSource>(
      schema, std::vector<Batch>{{.data = batch->Slice(0, 3), .selection = {}},
                                 {.data = batch->Slice(3), .selection = {}}});
  auto global = Rank(LogicalType::kDouble);
  global.partition_by.clear();
  auto partitioned = global;
  partitioned.partition_by = {Column(0, "k", LogicalType::kDouble)};
  WindowOperator op(std::move(source), {global, partitioned});
  ExecContext ctx;
  const auto result = Drain(op, ctx);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(testing::Int64Column(**result, 2),
            (std::vector<std::optional<int64_t>>{4, 1, 6, 4, 1, 3}));
  EXPECT_EQ(testing::Int64Column(**result, 3),
            (std::vector<std::optional<int64_t>>{1, 1, 1, 1, 1, 1}));
}

TEST_F(WindowTest, RankPeersSpanLargeInputAndOutputChunks) {
  constexpr int64_t kRows = 65539;
  arrow::Int64Builder values;
  for (int64_t i = 0; i < kRows; ++i) {
    ASSERT_TRUE(values.Append(i < kRows - 2 ? 7 : 9).ok());
  }
  const auto schema = arrow::schema({arrow::field("v", arrow::int64())});
  const auto first = arrow::RecordBatch::Make(schema, kRows, {values.Finish().ValueOrDie()});
  const auto last = arrow::RecordBatch::Make(schema, 3, {testing::Int64s({7, 9, 5})});
  auto source = std::make_unique<ScriptedSource>(
      schema,
      std::vector<Batch>{{.data = first, .selection = {}}, {.data = last, .selection = {}}});
  auto call = Rank();
  call.partition_by.clear();
  call.order_by.front().column.index = 0;
  WindowOperator op(std::move(source), {call});
  ExecContext ctx;
  ctx.batch_size = 65536;
  const auto output = Drain(op, ctx);
  ASSERT_TRUE(output.ok()) << output.status();
  const auto ranks = testing::Int64Column(**output, 1);
  ASSERT_EQ(ranks.size(), static_cast<std::size_t>(kRows + 3));
  for (std::size_t i = 0; i < static_cast<std::size_t>(kRows - 2); ++i) {
    EXPECT_EQ(ranks[i], 2);
  }
  EXPECT_EQ(ranks[65537], 65540);
  EXPECT_EQ(ranks[65538], 65540);
  EXPECT_EQ(ranks[65539], 2);
  EXPECT_EQ(ranks[65540], 65540);
  EXPECT_EQ(ranks[65541], 1);
}

TEST_F(WindowTest, InvalidBoundRankColumnsAreRejectedBeforeFastPaths) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  for (const bool empty : {false, true}) {
    for (const auto& key :
         {Column(-1, "bad", LogicalType::kBigInt), Column(1, "bad", LogicalType::kBigInt),
          Column(0, "bad", LogicalType::kVarchar)}) {
      for (const bool ordered : {false, true}) {
        const auto batch = arrow::RecordBatch::Make(schema, 1, {testing::Int64s({1})});
        std::vector<Batch> batches;
        if (!empty) {
          batches.push_back({.data = batch, .selection = {}});
        }
        auto source = std::make_unique<ScriptedSource>(schema, std::move(batches));
        const auto* observed = source.get();
        auto call = Rank();
        call.partition_by.clear();
        call.order_by.clear();
        if (ordered) {
          call.order_by = {{.column = key}};
        } else {
          call.partition_by = {key};
        }
        WindowOperator op(std::move(source), {call});
        ExecContext ctx;
        EXPECT_TRUE(op.Open(ctx).IsInvalid());
        EXPECT_EQ(observed->opens(), 0);
        EXPECT_TRUE(op.Close().ok());
      }
    }
  }
}

TEST_F(WindowTest, InvalidAndDeferredRankingCallsAreRejectedBeforeOpeningInput) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::boolean()), arrow::field("v", arrow::int64())});
  for (const auto& ranking : {Rank(), RowNumber()}) {
    SCOPED_TRACE(ranking.name);
    for (int variant = 0; variant < 6; ++variant) {
      SCOPED_TRACE(variant);
      auto call = ranking;
      call.partition_by.clear();
      switch (variant) {
        case 0:
          call.frame = plan::WindowCall::Frame::kWholePartition;
          break;
        case 1:
          call.frame_omitted = false;
          break;
        case 2:
          call.arguments = {Column(1, "v", LogicalType::kBigInt)};
          break;
        case 3:
          call.type = LogicalType::kInteger;
          break;
        case 4:
          call.partition_by = {Column(0, "k", LogicalType::kBoolean)};
          break;
        case 5:
          call.order_by = {{.column = Column(0, "k", LogicalType::kBoolean)}};
          break;
        default:
          FAIL() << "unhandled ranking test variant";
      }
      auto source = std::make_unique<ScriptedSource>(schema, std::vector<Batch>{});
      const auto* observed = source.get();
      WindowOperator op(std::move(source), {call});
      ExecContext ctx;
      const auto status = op.Open(ctx);
      if (variant == 2 || variant == 3) {
        EXPECT_TRUE(status.IsInvalid()) << status;
      } else {
        const auto detail = plan::GetSqlError(status);
        ASSERT_NE(detail, nullptr) << status;
        EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kUnsupported);
        EXPECT_NE(status.message().find(variant < 2 ? "W8" : "W11b"), std::string::npos);
      }
      EXPECT_EQ(observed->opens(), 0);
      EXPECT_TRUE(op.Close().ok());
    }
  }
}

TEST_F(WindowTest, InvalidRowsPrefixCallsAreRejectedBeforeOpeningInput) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::boolean()), arrow::field("v", arrow::int64())});
  for (int variant = 0; variant < 7; ++variant) {
    SCOPED_TRACE(variant);
    auto call = Prefix(AggKind::kSum, LogicalType::kBigInt, LogicalType::kHugeInt, false);
    switch (variant) {
      case 0:
        call.aggregate = AggKind::kSumCounts;
        break;
      case 1:
        call.aggregate = AggKind::kSingleValue;
        break;
      case 2:
        call.type = LogicalType::kInteger;
        break;
      case 3:
        call.arguments.clear();
        break;
      case 4:
        call.arguments.front().index = 2;
        break;
      case 5:
        call.arguments = {Column(0, "k", LogicalType::kBoolean)};
        break;
      case 6:
        call.frame_omitted = true;
        break;
      default:
        FAIL() << "unhandled prefix test variant";
    }
    auto source = std::make_unique<ScriptedSource>(schema, std::vector<Batch>{});
    const auto* observed = source.get();
    WindowOperator op(std::move(source), {call});
    ExecContext ctx;
    const auto status = op.Open(ctx);
    if (variant < 5) {
      EXPECT_TRUE(status.IsInvalid()) << status;
    } else {
      const auto detail = plan::GetSqlError(status);
      ASSERT_NE(detail, nullptr) << status;
      EXPECT_EQ(detail->kind(), plan::SqlErrorDetail::Kind::kUnsupported);
      EXPECT_NE(status.message().find(variant == 5 ? "W11b" : "W6"), std::string::npos);
    }
    EXPECT_EQ(observed->opens(), 0);
    EXPECT_TRUE(op.Close().ok());
  }
}

TEST_F(WindowTest, RankLayoutAndResultsRespectBudgetAndReleaseOnFailure) {
  const auto schema = arrow::schema({arrow::field("v", arrow::int64())});
  std::vector<std::optional<int64_t>> values(257, 7);
  const auto batch = arrow::RecordBatch::Make(schema, 257, {testing::Int64s(values)});
  auto call = Rank();
  call.partition_by.clear();
  call.order_by.front().column.index = 0;
  bool failed_during_layout = false;
  bool succeeded = false;
  for (int64_t limit = 2048; limit <= 16384; limit += 256) {
    auto source = std::make_unique<ScriptedSource>(
        schema, std::vector<Batch>{{.data = batch, .selection = {}}});
    const auto* observed = source.get();
    WindowOperator op(std::move(source), {call, call});
    MemoryBudget budget(limit);
    ExecContext ctx{.pool = &budget, .batch_size = 13, .budget = &budget};
    {
      const auto result = Drain(op, ctx);
      if (result.ok()) {
        EXPECT_EQ(testing::Int64Column(**result, 1), (std::vector<std::optional<int64_t>>(257, 1)));
        succeeded = true;
      } else {
        EXPECT_TRUE(result.status().IsOutOfMemory()) << result.status();
        failed_during_layout = failed_during_layout || observed->pulls() == 2;
      }
    }
    EXPECT_EQ(budget.bytes_allocated(), 0);
    EXPECT_LE(budget.max_memory(), limit);
    EXPECT_EQ(observed->closes(), 1);
  }
  EXPECT_TRUE(failed_during_layout);
  EXPECT_TRUE(succeeded);
}

TEST_F(WindowTest, AllAggregateTypesMatchScalarPartitionsAcrossBatchesAndMasks) {
  const std::vector<std::pair<LogicalType, std::shared_ptr<arrow::Array>>> inputs{
      {LogicalType::kSmallInt, testing::Int16s({3, -8, 11, std::nullopt, 5, std::nullopt})},
      {LogicalType::kInteger, testing::Int32s({3, -8, 11, std::nullopt, 5, std::nullopt})},
      {LogicalType::kBigInt, testing::Int64s({3, -8, 11, std::nullopt, 5, std::nullopt})},
      {LogicalType::kUSmallInt, testing::UInt16s({3, 8, 11, std::nullopt, 5, std::nullopt})},
      {LogicalType::kDouble,
       testing::ArrayOf<arrow::DoubleBuilder>(
           arrow::float64(),
           std::vector<std::optional<double>>{3.5, -8.0, 11.0, std::nullopt, 5.0, std::nullopt})},
      {LogicalType::kHugeInt,
       testing::Decimals(38, 0, {"3", "-8", "11", std::nullopt, "5", std::nullopt})},
      {LogicalType::Decimal(12, 2),
       testing::Decimals(12, 2, {"3", "-8", "11", std::nullopt, "5", std::nullopt})},
      {LogicalType::Decimal(30, 7),
       testing::Decimals(30, 7, {"3", "-8", "11", std::nullopt, "5", std::nullopt})},
      {LogicalType::kVarchar, testing::Strings({"a", "z", "bbb", std::nullopt, "c", std::nullopt})},
      {LogicalType::kDate, testing::Dates({3, -8, 11, std::nullopt, 5, std::nullopt})},
      {LogicalType::kTimestamp, testing::Timestamps({3, -8, 11, std::nullopt, 5, std::nullopt})}};
  for (const auto& [type, values] : inputs) {
    for (const auto kind : {AggKind::kCountStar, AggKind::kCount, AggKind::kSum, AggKind::kAvg,
                            AggKind::kMin, AggKind::kMax, AggKind::kStddevSamp, AggKind::kStddevPop,
                            AggKind::kVarSamp, AggKind::kVarPop}) {
      const bool numeric = type != LogicalType::kVarchar && type != LogicalType::kDate &&
                           type != LogicalType::kTimestamp && type != LogicalType::kBoolean;
      const bool temporal_avg =
          kind == AggKind::kAvg && (type == LogicalType::kDate || type == LogicalType::kTimestamp);
      if (!numeric && !temporal_avg && kind != AggKind::kCountStar && kind != AggKind::kCount &&
          kind != AggKind::kMin && kind != AggKind::kMax) {
        continue;
      }
      LogicalType result = LogicalType::kDouble;
      if (temporal_avg) {
        result = LogicalType::kTimestamp;
      } else if (kind == AggKind::kCount || kind == AggKind::kCountStar) {
        result = LogicalType::kBigInt;
      } else if (kind == AggKind::kMin || kind == AggKind::kMax) {
        result = type;
      } else if (kind == AggKind::kSum) {
        if (type.id() == LogicalType::kDecimal) {
          result = LogicalType::Decimal(38, type.scale());
        } else if (type != LogicalType::kDouble) {
          result = LogicalType::kHugeInt;
        }
      }
      SCOPED_TRACE(values->type()->ToString());
      SCOPED_TRACE(static_cast<int>(kind));
      auto schema =
          arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", values->type())});
      auto batch = arrow::RecordBatch::Make(
          schema, 6, {testing::Int64s({1, 2, 1, 2, std::nullopt, std::nullopt}), values});
      // Drop row 1, NULL selection drops row 5. Three partitions remain, one entirely NULL.
      std::vector<Batch> batches{
          {.data = batch->Slice(0, 3), .selection = testing::Bools({true, false, true})},
          {.data = batch->Slice(3, 3), .selection = testing::Bools({true, true, std::nullopt})}};
      auto source = std::make_unique<ScriptedSource>(schema, std::move(batches));
      WindowOperator op(std::move(source), {Call(kind, type, result), Prefix(kind, type, result)});
      ExecContext ctx;
      ctx.batch_size = 1;
      auto output = Drain(op, ctx);
      ASSERT_TRUE(output.ok()) << output.status();
      ASSERT_EQ((*output)->num_rows(), 4);
      auto combined = (*output)->CombineChunks().ValueOrDie();
      const auto& actual = combined->column(2)->chunk(0);
      const std::array<std::vector<std::optional<bool>>, 3> masks{
          std::vector<std::optional<bool>>{true, false, true, false, false, false},
          std::vector<std::optional<bool>>{false, false, false, true, false, false},
          std::vector<std::optional<bool>>{false, false, false, false, true, false}};
      std::array<std::shared_ptr<arrow::Array>, 3> expected;
      for (std::size_t i = 0; i < masks.size(); ++i) {
        auto state = MakeAggregateState(
            kind, kind == AggKind::kCountStar ? std::nullopt : std::optional(type), result);
        ASSERT_TRUE(state.ok()) << state.status();
        ASSERT_TRUE((*state)->Consume(*values, testing::Bools(masks[i]).get()).ok());
        expected[i] = (*state)->Finalize(ctx.pool).ValueOrDie();
      }
      for (int64_t row = 0; row < 4; ++row) {
        const auto group = row < 2 ? 0U : static_cast<std::size_t>(row - 1);
        EXPECT_TRUE(actual->Slice(row, 1)->ApproxEquals(expected[group]))
            << actual->ToString() << " expected " << expected[group]->ToString();
        auto prefix_expected = expected[group];
        if (row == 0) {
          auto first =
              MakeAggregateState(
                  kind, kind == AggKind::kCountStar ? std::nullopt : std::optional(type), result)
                  .ValueOrDie();
          ASSERT_TRUE(first->Consume(*values->Slice(0, 1), nullptr).ok());
          prefix_expected = first->Finalize(ctx.pool).ValueOrDie();
        }
        EXPECT_TRUE(combined->column(3)->chunk(0)->Slice(row, 1)->ApproxEquals(prefix_expected))
            << combined->column(3)->ToString() << " expected " << prefix_expected->ToString();
      }
    }
  }
}

TEST_F(WindowTest, MultipleSpecificationsOneReadAndReopen) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto batch = arrow::RecordBatch::Make(
      schema, 4, {testing::Int64s({1, 2, 1, std::nullopt}), testing::Int64s({3, 4, 5, 6})});
  auto source = std::make_unique<ScriptedSource>(
      schema, std::vector<Batch>{{.data = batch, .selection = {}}});
  const auto* observed = source.get();
  WindowOperator op(std::move(source),
                    {Call(AggKind::kCountStar, LogicalType::kBigInt, LogicalType::kBigInt),
                     Call(AggKind::kMax, LogicalType::kBigInt, LogicalType::kBigInt, false),
                     Call(AggKind::kMin, LogicalType::kBigInt, LogicalType::kBigInt)});
  MemoryBudget budget(4 * 1024 * 1024);
  ExecContext ctx{.pool = &budget, .batch_size = 2, .budget = &budget};
  EXPECT_FALSE(op.Next().ok());
  for (int run = 1; run <= 2; ++run) {
    {
      auto result = Drain(op, ctx);
      ASSERT_TRUE(result.ok()) << result.status();
      EXPECT_EQ(testing::Int64Column(**result, 2),
                (std::vector<std::optional<int64_t>>{2, 1, 2, 1}));
      EXPECT_EQ(testing::Int64Column(**result, 3),
                (std::vector<std::optional<int64_t>>{6, 6, 6, 6}));
      EXPECT_EQ(testing::Int64Column(**result, 4),
                (std::vector<std::optional<int64_t>>{3, 4, 3, 6}));
    }
    EXPECT_EQ(observed->opens(), run);
    EXPECT_EQ(observed->closes(), run);
    EXPECT_EQ(observed->pulls(), run * 2);
    EXPECT_EQ(budget.bytes_allocated(), 0);
  }
  ASSERT_TRUE(op.Open(ctx).ok());
  ASSERT_TRUE(op.Next().ok());
  ASSERT_TRUE(op.Close().ok());
  ASSERT_TRUE(op.Close().ok());
  EXPECT_EQ(budget.bytes_allocated(), 0);
}

TEST_F(WindowTest, EmptyInputHasNoGlobalRowAndFailedInputReleasesMemory) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto batch =
      arrow::RecordBatch::Make(schema, 2, {testing::Int64s({1, 1}), testing::Int64s({3, 4})});
  for (const auto& failure : {arrow::Status::OK(), arrow::Status::IOError("read failure"),
                              arrow::Status::Cancelled("cancelled input")}) {
    auto source = std::make_unique<ScriptedSource>(
        schema, std::vector<Batch>{
                    {.data = batch, .selection = testing::Bools({!failure.ok(), !failure.ok()})}});
    const auto* observed = source.get();
    if (!failure.ok()) {
      source->FailAt(1, failure);
    }
    WindowOperator op(
        std::move(source),
        {Call(AggKind::kCountStar, LogicalType::kBigInt, LogicalType::kBigInt, false), Rank(),
         Prefix(AggKind::kCountStar, LogicalType::kBigInt, LogicalType::kBigInt, false)});
    MemoryBudget budget(1024 * 1024);
    ExecContext ctx{.pool = &budget, .budget = &budget};
    ASSERT_TRUE(op.Open(ctx).ok());
    auto result = op.Next();
    if (!failure.ok()) {
      EXPECT_EQ(result.status().code(), failure.code()) << result.status();
    } else {
      ASSERT_TRUE(result.ok()) << result.status();
      EXPECT_TRUE(result->end());
      EXPECT_TRUE(op.Next()->end());
    }
    EXPECT_EQ(observed->closes(), 1);
    EXPECT_EQ(budget.bytes_allocated(), 0);
    ASSERT_TRUE(op.Close().ok());
  }
}

TEST_F(WindowTest, ExternalRetainedBuffersAndMappingScratchRespectBudget) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::binary())});
  const auto batch = arrow::RecordBatch::Make(
      schema, 3,
      {testing::Int64s({1, 2, 1}), testing::Strings({std::string(8192, 'a'), "b", "c"})});
  bool succeeded = false;
  for (const int64_t limit :
       {int64_t{64}, int64_t{8192}, int64_t{16384}, int64_t{65536}, int64_t{1048576}}) {
    auto source = std::make_unique<ScriptedSource>(
        schema, std::vector<Batch>{{.data = batch, .selection = {}}});
    WindowOperator op(std::move(source),
                      {Call(AggKind::kMin, LogicalType::kVarchar, LogicalType::kVarchar),
                       Prefix(AggKind::kMax, LogicalType::kVarchar, LogicalType::kVarchar),
                       Rank(LogicalType::kVarchar)});
    MemoryBudget budget(limit);
    ExecContext ctx{.pool = &budget, .batch_size = 1, .budget = &budget};
    {
      const auto result = Drain(op, ctx);
      if (result.ok()) {
        EXPECT_EQ((*result)->num_rows(), 3);
        succeeded = true;
      } else {
        EXPECT_TRUE(result.status().IsOutOfMemory()) << result.status();
      }
    }
    EXPECT_EQ(budget.bytes_allocated(), 0);
    EXPECT_LE(budget.max_memory(), limit);
  }
  EXPECT_TRUE(succeeded);
}

TEST_F(WindowTest, DoublePartitionKeysNormalizeNaNsAndSignedZeros) {
  const auto keys = testing::ArrayOf<arrow::DoubleBuilder>(
      arrow::float64(), std::vector<std::optional<double>>{std::nan("1"), -0.0, std::nullopt,
                                                           std::nan("2"), 0.0, 3.0});
  const auto schema = arrow::schema({arrow::field("k", arrow::float64())});
  const auto batch = arrow::RecordBatch::Make(schema, 6, {keys});
  auto source = std::make_unique<ScriptedSource>(
      schema, std::vector<Batch>{{.data = batch->Slice(0, 3), .selection = {}},
                                 {.data = batch->Slice(3), .selection = {}}});
  auto call = Call(AggKind::kCountStar, LogicalType::kBigInt, LogicalType::kBigInt);
  call.partition_by = {Column(0, "k", LogicalType::kDouble)};
  WindowOperator op(std::move(source), {call});
  ExecContext ctx;
  const auto result = Drain(op, ctx);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(testing::Int64Column(**result, 1),
            (std::vector<std::optional<int64_t>>{2, 2, 1, 2, 2, 1}));
}

TEST_F(WindowTest, GroupIdsAndFinalizedChunksCrossTheBatchBoundary) {
  constexpr int64_t kRows = 65539;
  arrow::Int64Builder keys;
  for (int64_t i = 0; i < kRows; ++i) {
    ASSERT_TRUE(keys.Append(i).ok());
  }
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto batch = arrow::RecordBatch::Make(schema, kRows, {keys.Finish().ValueOrDie()});
  auto source = std::make_unique<ScriptedSource>(
      schema, std::vector<Batch>{{.data = batch, .selection = {}},
                                 {.data = batch->Slice(65535), .selection = {}}});
  WindowOperator op(std::move(source),
                    {Call(AggKind::kCountStar, LogicalType::kBigInt, LogicalType::kBigInt)});
  ExecContext ctx;
  const auto result = Drain(op, ctx);
  ASSERT_TRUE(result.ok()) << result.status();
  const auto counts = testing::Int64Column(**result, 1);
  ASSERT_EQ(counts.size(), static_cast<std::size_t>(kRows + 4));
  for (std::size_t i = 0; i < counts.size(); ++i) {
    EXPECT_EQ(counts[i], i < 65535 ? 1 : 2) << i;
  }
}

TEST_F(WindowTest, FinalizeErrorsPrecedeFirstOutputAndAverageUsesItsOwnFinalizer) {
  const auto type = LogicalType::kHugeInt;
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", plan::ToArrow(type))});
  const std::string large = "6" + std::string(37, '0');
  const auto batch = arrow::RecordBatch::Make(
      schema, 3, {testing::Int64s({1, 2, 2}), testing::Decimals(38, 0, {"1", large, large})});
  for (unsigned variant = 0; variant < 4; ++variant) {
    const bool average = (variant & 1U) != 0;
    const bool prefix = (variant & 2U) != 0;
    auto source = std::make_unique<ScriptedSource>(
        schema, std::vector<Batch>{{.data = batch, .selection = {}}});
    auto call = Call(average ? AggKind::kAvg : AggKind::kSum, type,
                     average ? LogicalType::kDouble : LogicalType::kHugeInt);
    if (prefix) {
      call.frame = plan::WindowCall::Frame::kRowsPrefix;
      call.frame_omitted = false;
    }
    WindowOperator op(std::move(source), {call});
    MemoryBudget budget(std::nullopt);
    ExecContext ctx{.pool = &budget, .batch_size = 1, .budget = &budget};
    ASSERT_TRUE(op.Open(ctx).ok());
    {
      auto first = op.Next();
      if (average) {
        ASSERT_TRUE(first.ok()) << first.status();
        EXPECT_FALSE(first->end());
      } else {
        EXPECT_TRUE(first.status().IsExecutionError()) << first.status();
        EXPECT_EQ(budget.bytes_allocated(), 0);
      }
    }
    ASSERT_TRUE(op.Close().ok());
    EXPECT_EQ(budget.bytes_allocated(), 0);
  }
}

TEST_F(WindowTest, RowsPrefixOverflowIsDetectedEvenWhenTheFinalSumFits) {
  const auto type = LogicalType::kHugeInt;
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", plan::ToArrow(type))});
  const std::string large = "6" + std::string(37, '0');
  const auto batch = arrow::RecordBatch::Make(
      schema, 3,
      {testing::Int64s({1, 1, 1}), testing::Decimals(38, 0, {large, large, "-" + large})});
  auto source = std::make_unique<ScriptedSource>(
      schema, std::vector<Batch>{{.data = batch, .selection = {}}});
  WindowOperator op(std::move(source), {Prefix(AggKind::kSum, type, type)});
  MemoryBudget budget(std::nullopt);
  ExecContext ctx{.pool = &budget, .batch_size = 1, .budget = &budget};
  ASSERT_TRUE(op.Open(ctx).ok());
  EXPECT_TRUE(op.Next().status().IsExecutionError());
  EXPECT_EQ(budget.bytes_allocated(), 0);
  EXPECT_TRUE(op.Close().ok());
}

}  // namespace
}  // namespace antb1::exec
