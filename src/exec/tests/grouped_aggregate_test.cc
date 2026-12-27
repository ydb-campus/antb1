#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/compute/api_vector.h>
#include <arrow/util/decimal.h>
#include <gtest/gtest.h>

#include "antb1/common/int128.h"
#include "antb1/exec/aggregate_state.h"
#include "antb1/exec/group_aggregate.h"
#include "antb1/exec/grouped_aggregate_state.h"
#include "antb1/exec/operator.h"
#include "antb1/plan/literal.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/types.h"

#include "../decimal.h"
#include "../group_table.h"
#include "../grouped_aggregate_program.h"
#include "../grouped_sum_alias.h"
#include "exec_test_util.h"

namespace antb1::exec {
namespace {

using plan::AggKind;
using plan::LogicalType;
using testing::Column;
using testing::ScriptedSource;

class GroupedAggregateTest : public testing::ExecTest {};

// splitmix64 with a fixed seed: deterministic test data.
class Rng {
 public:
  explicit Rng(std::uint64_t seed) : state_(seed) {}
  std::uint64_t Next() {
    std::uint64_t z = (state_ += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31U);
  }
  std::uint64_t Below(std::uint64_t n) { return Next() % n; }

 private:
  std::uint64_t state_;
};

// A column of `n` values of `type` with NULLs, extremes, repeats and (DOUBLE) NaN, infinities and
// signed zeros.
// Appends an unscaled value through whichever decimal builder plan::ToArrow asked for.
//
// A static_cast<arrow::Decimal128Builder&> of a decimal64 builder is neither a compile error nor a
// reliable crash, which is what made this worth a helper: this file did it, and with the narrowing
// switch on the binary's behaviour depended on the order its cases ran in -- passing alone, dying
// in a suite run. ADR 0021's decimal64 item, and the hazard src/exec/decimal_bytes.h names.
arrow::Status AppendUnscaled(arrow::ArrayBuilder& builder, Int128 value) {
  if (builder.type()->id() == arrow::Type::DECIMAL64) {
    return static_cast<arrow::Decimal64Builder&>(builder).Append(
        arrow::Decimal64(static_cast<std::int64_t>(value)));
  }
  const auto bits = static_cast<UInt128>(value);
  return static_cast<arrow::Decimal128Builder&>(builder).Append(
      arrow::Decimal128(static_cast<std::int64_t>(bits >> 64U), static_cast<std::uint64_t>(bits)));
}

std::shared_ptr<arrow::Array> RandomColumn(LogicalType type, std::size_t n, Rng& rng) {
  auto builder = arrow::MakeBuilder(plan::ToArrow(type)).ValueOrDie();
  for (std::size_t i = 0; i < n; ++i) {
    if (rng.Below(8) == 0) {
      EXPECT_TRUE(builder->AppendNull().ok());
      continue;
    }
    const std::uint64_t pick = rng.Below(16);
    arrow::Status status;
    switch (type.id()) {
      case LogicalType::kSmallInt: {
        auto v = static_cast<std::int16_t>(static_cast<int>(rng.Below(2001)) - 1000);
        if (pick < 2) {
          v = pick == 0 ? std::numeric_limits<std::int16_t>::min()
                        : std::numeric_limits<std::int16_t>::max();
        }
        status = static_cast<arrow::Int16Builder&>(*builder).Append(v);
        break;
      }
      case LogicalType::kInteger: {
        const auto v = pick == 0 ? std::numeric_limits<std::int32_t>::min()
                                 : static_cast<std::int32_t>(rng.Next());
        status = static_cast<arrow::Int32Builder&>(*builder).Append(v);
        break;
      }
      case LogicalType::kBigInt: {
        auto v = static_cast<std::int64_t>(rng.Next());
        if (pick < 2) {
          v = pick == 0 ? std::numeric_limits<std::int64_t>::min()
                        : std::numeric_limits<std::int64_t>::max();
        }
        status = static_cast<arrow::Int64Builder&>(*builder).Append(v);
        break;
      }
      case LogicalType::kUSmallInt:
        status = static_cast<arrow::UInt16Builder&>(*builder).Append(
            static_cast<std::uint16_t>(rng.Next()));
        break;
      case LogicalType::kHugeInt: {  // |v| < 10^36, so 300 of them never overflow HUGEINT
        const arrow::Decimal128 v(static_cast<std::int64_t>(rng.Next()), rng.Next() >> 8U);
        const arrow::Decimal128 bounded =
            v % arrow::Decimal128("1000000000000000000000000000000000000");
        // HUGEINT is decimal128 at either setting, so this one could keep its cast; it goes
        // through the helper so that no decimal arm of this switch is the odd one out.
        status = AppendUnscaled(*builder, ToInt128(bounded));
        break;
      }
      case LogicalType::kDecimal: {  // within the precision, the extremes included
        const Int128 max = plan::RangeOf(type).max;
        Int128 v = static_cast<Int128>(static_cast<std::int64_t>(rng.Next())) % (max + 1);
        if (pick < 2) {
          v = pick == 0 ? -max : max;
        }
        status = AppendUnscaled(*builder, v);
        break;
      }
      case LogicalType::kDouble: {
        constexpr auto kSpecial =
            std::to_array<double>({std::numeric_limits<double>::quiet_NaN(), -0.0, 0.0,
                                   std::numeric_limits<double>::infinity(), 1e300});
        const double v =
            pick < 5
                ? kSpecial[pick]
                : static_cast<double>(static_cast<std::int64_t>(rng.Below(20001)) - 10000) / 7.0;
        status = static_cast<arrow::DoubleBuilder&>(*builder).Append(v);
        break;
      }
      case LogicalType::kVarchar: {
        const std::string v =
            pick == 0 ? ""
                      : std::string(1 + rng.Below(3), static_cast<char>('a' + rng.Below(4))) +
                            (pick == 1 ? "\xff" : "");
        status = static_cast<arrow::BinaryBuilder&>(*builder).Append(v);
        break;
      }
      case LogicalType::kDate:
        status = static_cast<arrow::Date32Builder&>(*builder).Append(
            static_cast<std::int32_t>(rng.Below(40000)) - 20000);
        break;
      case LogicalType::kTimestamp:
        status = static_cast<arrow::TimestampBuilder&>(*builder).Append(
            static_cast<std::int64_t>(rng.Next() % 4'000'000'000'000'000U) - 2'000'000'000'000'000);
        break;
      case LogicalType::kBoolean:  // never an aggregate argument
        status = arrow::Status::Invalid("no BOOLEAN input");
        break;
    }
    EXPECT_TRUE(status.ok()) << status.ToString();
  }
  return builder->Finish().ValueOrDie();
}

struct Call {
  AggKind kind;
  std::optional<LogicalType> input;
  LogicalType result;
};

// Every aggregate the binder produces for `type`.
std::vector<Call> CallsOver(LogicalType type) {
  std::vector<Call> calls = {
      {.kind = AggKind::kCountStar, .input = std::nullopt, .result = LogicalType::kBigInt},
      {.kind = AggKind::kCount, .input = type, .result = LogicalType::kBigInt},
      {.kind = AggKind::kMin, .input = type, .result = type},
      {.kind = AggKind::kMax, .input = type, .result = type},
      {.kind = AggKind::kCountDistinct, .input = type, .result = LogicalType::kBigInt}};
  if (plan::IsNumeric(type)) {
    calls.push_back(
        {.kind = AggKind::kSum,
         .input = type,
         .result = plan::IsInteger(type) ? LogicalType::kHugeInt : LogicalType::kDouble});
    calls.push_back({.kind = AggKind::kAvg, .input = type, .result = LogicalType::kDouble});
  }
  if (type == LogicalType::kDate || type == LogicalType::kTimestamp) {
    calls.push_back({.kind = AggKind::kAvg, .input = type, .result = LogicalType::kTimestamp});
  }
  if (type == LogicalType::kDecimal) {
    calls.push_back({.kind = AggKind::kSum,
                     .input = type,
                     .result = LogicalType::Decimal(LogicalType::kMaxDecimalWidth, type.scale())});
    calls.push_back({.kind = AggKind::kAvg, .input = type, .result = LogicalType::kDouble});
  }
  return calls;
}

constexpr auto kTypes = std::to_array<LogicalType>(
    {LogicalType::kSmallInt, LogicalType::kInteger, LogicalType::kBigInt, LogicalType::kUSmallInt,
     LogicalType::kHugeInt, LogicalType::kDouble, LogicalType::kVarchar, LogicalType::kDate,
     LogicalType::kTimestamp, LogicalType::Decimal(15, 2)});

std::unique_ptr<GroupedAggregateState> MakeGrouped(const Call& call) {
  auto state = MakeGroupedAggregateState(call.kind, call.input, call.result);
  EXPECT_TRUE(state.ok()) << state.status().ToString();
  return state.ok() ? std::move(*state) : nullptr;
}

std::shared_ptr<arrow::Array> Finalized(const GroupedAggregateState& state) {
  auto array = state.Finalize(arrow::default_memory_pool());
  EXPECT_TRUE(array.ok()) << array.status().ToString();
  return array.ok() ? *array : nullptr;
}

arrow::EqualOptions EqualNans() { return arrow::EqualOptions::Defaults().nans_equal(true); }

// Both the original Arrow slice offset and the later ID chunk offset are nonzero. The ordinary
// state consumes the slice in one go and supplies the oracle for updates and selected merges.
TEST_F(GroupedAggregateTest, BatchProgramUpdatesAndMergesEveryEligibleType) {
  constexpr std::size_t kRows = 117;
  constexpr std::uint32_t kGroups = 8;
  Rng rng(8291);
  auto types = std::vector<LogicalType>(kTypes.begin(), kTypes.end());
  types.push_back(LogicalType::Decimal(27, 4));
  for (const auto type : types) {
    const auto values = RandomColumn(type, kRows + 7, rng)->Slice(7, kRows);
    const auto batch = arrow::RecordBatch::Make(arrow::schema({arrow::field("v", values->type())}),
                                                kRows, {values});
    std::vector<std::uint32_t> ids(kRows);
    for (auto& id : ids) {
      id = static_cast<std::uint32_t>(rng.Below(kGroups - 1));
    }
    auto candidates = CallsOver(type);
    if (type == LogicalType::kBigInt) {
      candidates.push_back({.kind = AggKind::kSumCounts, .input = type, .result = type});
    }
    for (const Call& call : candidates) {
      SCOPED_TRACE(std::string(plan::ToString(call.kind)) + " of " + plan::ToString(type));
      const plan::AggregateCall payload{
          .kind = call.kind,
          .arg = call.input ? std::optional(Column(0, "v", type)) : std::nullopt,
          .type = call.result};
      const std::vector<plan::AggregateCall> calls = {
          {.kind = AggKind::kCountStar, .type = LogicalType::kBigInt}, payload};
      const auto make_states = [&] {
        std::vector<std::unique_ptr<GroupedAggregateState>> states;
        states.push_back(MakeGrouped(
            {.kind = AggKind::kCountStar, .input = std::nullopt, .result = LogicalType::kBigInt}));
        states.push_back(MakeGrouped(call));
        return states;
      };
      MemoryReservation source_memory;
      MemoryReservation target_memory;
      auto source = make_states();
      auto target = make_states();
      const auto program =
          GroupedAggregateProgram::Make(calls, source, arrow::default_memory_pool());
      ASSERT_TRUE(program.ok()) << program.status();
      const bool fallback = call.kind == AggKind::kCountDistinct ||
                            (type == LogicalType::kVarchar &&
                             (call.kind == AggKind::kMin || call.kind == AggKind::kMax));
      ASSERT_EQ(program->supports_updates(), !fallback);
      if (fallback) {
        EXPECT_TRUE(program->Bind(*batch).status().IsInvalid());
        continue;
      }
      ASSERT_TRUE(program->Resize(kGroups, source_memory).ok());
      auto input = batch;
      if (call.kind == AggKind::kSumCounts) {
        const auto counts = testing::Int64s(std::vector<std::optional<std::int64_t>>(kRows, 3));
        input = arrow::RecordBatch::Make(batch->schema(), kRows, {counts});
      }
      const auto bound = program->Bind(*input);
      ASSERT_TRUE(bound.ok()) << bound.status();
      for (std::size_t begin = 0; begin < kRows; begin += 19) {
        const auto chunk = std::span(ids).subspan(begin, std::min<std::size_t>(19, kRows - begin));
        ASSERT_TRUE(bound->Consume(begin, chunk).ok());
      }
      EXPECT_TRUE(bound->Consume(kRows, {}).ok());
      EXPECT_TRUE(bound->Consume(kRows, std::span(ids).first(1)).IsInvalid());
      constexpr auto kBad = std::to_array<std::uint32_t>({kGroups});
      EXPECT_TRUE(bound->Consume(0, kBad).IsInvalid());

      auto oracle = make_states();
      oracle[0]->Resize(kGroups);
      oracle[1]->Resize(kGroups);
      ASSERT_TRUE(oracle[0]->Consume(nullptr, ids).ok());
      ASSERT_TRUE(oracle[1]->Consume(call.input ? input->column(0).get() : nullptr, ids).ok());
      const auto merge = GroupedAggregateProgram::Make(calls, target, arrow::default_memory_pool());
      ASSERT_TRUE(merge.ok()) << merge.status();
      ASSERT_TRUE(merge->Resize(3, target_memory).ok());
      constexpr auto kFrom = std::to_array<std::uint32_t>({5, 1, 7, 4, 0, 6});
      constexpr auto kTo = std::to_array<std::uint32_t>({2, 1, 2, 1, 2, 1});
      ASSERT_TRUE(merge->MergeGroups(*program, kFrom, kTo).ok());
      auto expected = make_states();
      for (std::size_t i = 0; i < calls.size(); ++i) {
        EXPECT_TRUE(Finalized(*source[i])->Equals(*Finalized(*oracle[i]), EqualNans()));
        expected[i]->Resize(3);
        ASSERT_TRUE(expected[i]->MergeGroups(*oracle[i], kFrom, kTo).ok());
        EXPECT_TRUE(Finalized(*target[i])->Equals(*Finalized(*expected[i]), EqualNans()));
      }
    }
  }
}

TEST_F(GroupedAggregateTest, BatchProgramHonorsOffsetsForMultipleDecimalSumsAndAverages) {
  constexpr std::int64_t kRows = 1025;
  constexpr std::int64_t kOffset = 11;
  constexpr std::uint32_t kGroups = 16;
  Rng rng(8291);
  std::vector<std::uint32_t> ids(kRows);
  for (auto& id : ids) {
    id = static_cast<std::uint32_t>(rng.Below(kGroups));
  }
  const auto decimal = LogicalType::Decimal(18, 2);
  arrow::FieldVector fields;
  arrow::ArrayVector columns;
  std::vector<plan::AggregateCall> calls;
  arrow::ArrayVector expected;
  for (int i = 0; i < 9; ++i) {
    const auto kind = i % 2 == 0 ? AggKind::kSum : AggKind::kAvg;
    const auto type = kind == AggKind::kSum ? LogicalType::Decimal(38, 2) : LogicalType::kDouble;
    const auto name = "v" + std::to_string(i);
    calls.push_back({.kind = kind, .arg = Column(i, name, decimal), .type = type});
    fields.push_back(arrow::field(name, plan::ToArrow(decimal)));
    auto builder = arrow::MakeBuilder(plan::ToArrow(decimal)).ValueOrDie();
    for (std::int64_t row = 0; row < kRows + kOffset + 3; ++row) {
      const Int128 value = static_cast<Int128>(row - 512) * (i + 1);
      ASSERT_TRUE(AppendUnscaled(*builder, value).ok());
    }
    columns.push_back(builder->Finish().ValueOrDie()->Slice(3));
    auto oracle = MakeGrouped({.kind = kind, .input = decimal, .result = type});
    oracle->Resize(kGroups);
    ASSERT_TRUE(oracle->Consume(columns.back()->Slice(kOffset).get(), ids).ok());
    expected.push_back(Finalized(*oracle));
  }
  const auto batch = arrow::RecordBatch::Make(arrow::schema(fields), kRows + kOffset, columns);
  for (std::size_t width = 1; width <= calls.size(); ++width) {
    SCOPED_TRACE(width);
    MemoryReservation memory;
    std::vector<std::unique_ptr<GroupedAggregateState>> states;
    const auto prefix = std::span(calls).first(width);
    for (const auto& call : prefix) {
      states.push_back(MakeGrouped({.kind = call.kind, .input = decimal, .result = call.type}));
    }
    const auto program =
        GroupedAggregateProgram::Make(prefix, states, arrow::default_memory_pool());
    ASSERT_TRUE(program.ok()) << program.status();
    ASSERT_TRUE(program->Resize(kGroups, memory).ok());
    const auto bound = program->Bind(*batch);
    ASSERT_TRUE(bound.ok()) << bound.status();
    // Fixed-key tables publish IDs in chunks of 256, including a final short chunk.
    for (std::size_t begin = 0; begin < ids.size(); begin += 256) {
      const auto chunk =
          std::span(ids).subspan(begin, std::min<std::size_t>(256, ids.size() - begin));
      ASSERT_TRUE(bound->Consume(kOffset + begin, chunk).ok());
    }
    for (std::size_t i = 0; i < width; ++i) {
      EXPECT_TRUE(Finalized(*states[i])->Equals(expected[i])) << i;
    }
  }
}

TEST_F(GroupedAggregateTest, BatchProgramKeepsFallibleCallOrderAndValidatesTheBoundType) {
  const auto decimal = LogicalType::Decimal(28, 3);
  const auto sum_type = LogicalType::Decimal(38, 3);
  const std::vector<plan::AggregateCall> calls = {
      {.kind = AggKind::kSum, .arg = Column(0, "d", decimal), .type = sum_type},
      {.kind = AggKind::kAvg,
       .arg = Column(1, "t", LogicalType::kDate),
       .type = LogicalType::kTimestamp}};
  std::vector<std::unique_ptr<GroupedAggregateState>> states;
  states.push_back(MakeGrouped({.kind = AggKind::kSum, .input = decimal, .result = sum_type}));
  states.push_back(MakeGrouped(
      {.kind = AggKind::kAvg, .input = LogicalType::kDate, .result = LogicalType::kTimestamp}));
  const auto both = GroupedAggregateProgram::Make(calls, states, arrow::default_memory_pool());
  ASSERT_TRUE(both.ok()) << both.status();
  EXPECT_FALSE(both->supports_updates());
  const auto one = GroupedAggregateProgram::Make(
      std::span(calls).first(1), std::span(states).first(1), arrow::default_memory_pool());
  ASSERT_TRUE(one.ok()) << one.status();
  ASSERT_TRUE(one->supports_updates());
  const auto wrong = testing::Int64s({7});
  const auto batch =
      arrow::RecordBatch::Make(arrow::schema({arrow::field("d", wrong->type())}), 1, {wrong});
  EXPECT_TRUE(one->Bind(*batch).status().IsInvalid());
  MemoryBudget tiny(1);
  EXPECT_TRUE(
      GroupedAggregateProgram::Make(std::span(calls).first(1), std::span(states).first(1), &tiny)
          .status()
          .IsOutOfMemory());
  EXPECT_EQ(tiny.bytes_allocated(), 0);
}

TEST_F(GroupedAggregateTest, BatchProgramChargesOverlappingStateVectors) {
  const std::vector<plan::AggregateCall> calls = {
      {.kind = AggKind::kCountStar, .type = LogicalType::kBigInt}};
  // Four counters use 32 bytes. Six need a 48-byte replacement while the original is live.
  for (const std::int64_t limit : {79, 80}) {
    MemoryBudget budget(limit);
    {
      MemoryReservation memory;
      memory.Reset(&budget);
      std::vector<std::unique_ptr<GroupedAggregateState>> states;
      states.push_back(MakeGrouped(
          {.kind = AggKind::kCountStar, .input = std::nullopt, .result = LogicalType::kBigInt}));
      const auto program =
          GroupedAggregateProgram::Make(calls, states, arrow::default_memory_pool());
      ASSERT_TRUE(program.ok()) << program.status();
      ASSERT_TRUE(program->Resize(4, memory).ok());
      EXPECT_EQ(budget.bytes_allocated(), 32);
      const auto grown = program->Resize(6, memory);
      if (limit == 79) {
        EXPECT_TRUE(grown.IsOutOfMemory()) << grown;
        EXPECT_EQ(budget.bytes_allocated(), 32);
        EXPECT_EQ(states.front()->num_groups(), 4U);
      } else {
        ASSERT_TRUE(grown.ok()) << grown;
        EXPECT_EQ(budget.bytes_allocated(), 48);
        EXPECT_EQ(budget.max_memory(), 80);
        EXPECT_EQ(states.front()->num_groups(), 6U);
        // Publishing the first output chunk after updating later groups cannot shrink their state.
        ASSERT_TRUE(program->Resize(4, memory).ok());
        EXPECT_EQ(states.front()->num_groups(), 6U);
        EXPECT_EQ(budget.bytes_allocated(), 48);
      }
    }
    EXPECT_EQ(budget.bytes_allocated(), 0);
  }
}

// Group g of the grouped state equals the scalar state of the same aggregate fed only the rows of
// group g (a selection), for every aggregate and input type, including a group without rows.
TEST_F(GroupedAggregateTest, EveryGroupEqualsTheScalarStateOverItsRows) {
  constexpr std::size_t kRows = 400;
  constexpr std::uint32_t kGroups = 9;  // group 8 gets no row
  Rng rng(20260927);
  for (const LogicalType type : kTypes) {
    const auto values = RandomColumn(type, kRows, rng);
    std::vector<std::uint32_t> ids(kRows);
    for (auto& id : ids) {
      id = static_cast<std::uint32_t>(rng.Below(kGroups - 1));
    }
    for (const Call& call : CallsOver(type)) {
      SCOPED_TRACE(std::string(plan::ToString(call.kind)) + " of " + plan::ToString(type));
      auto grouped = MakeGrouped(call);
      ASSERT_NE(grouped, nullptr);
      grouped->Resize(kGroups);
      ASSERT_TRUE(grouped->Consume(call.input ? values.get() : nullptr, ids).ok());
      const auto result = Finalized(*grouped);
      ASSERT_NE(result, nullptr);
      ASSERT_EQ(result->length(), kGroups);
      for (std::uint32_t g = 0; g < kGroups; ++g) {
        std::vector<std::optional<bool>> in_group(kRows);
        for (std::size_t i = 0; i < kRows; ++i) {
          in_group[i] = ids[i] == g;
        }
        auto scalar = MakeAggregateState(call.kind, call.input, call.result).ValueOrDie();
        ASSERT_TRUE(scalar->Consume(*values, testing::Bools(in_group).get()).ok());
        const auto expected = scalar->Finalize(arrow::default_memory_pool()).ValueOrDie();
        EXPECT_TRUE(result->Slice(g, 1)->Equals(*expected, EqualNans()))
            << "group " << g << ": " << result->Slice(g, 1)->ToString() << " vs "
            << expected->ToString();
      }
      // Ranges of groups (empty ones too) are the slices of the whole.
      for (const auto& [begin, end] : std::vector<std::pair<std::uint32_t, std::uint32_t>>{
               {0, 0}, {0, 3}, {3, 8}, {8, kGroups}, {kGroups, kGroups}, {2, 7}}) {
        const auto range = grouped->Finalize(begin, end, arrow::default_memory_pool());
        ASSERT_TRUE(range.ok()) << range.status().ToString();
        EXPECT_TRUE((*range)->Equals(*result->Slice(begin, end - begin), EqualNans()))
            << "groups [" << begin << ", " << end << ")";
      }
      EXPECT_TRUE(grouped->Finalize(3, 2, arrow::default_memory_pool()).status().IsInvalid());
      EXPECT_TRUE(
          grouped->Finalize(0, kGroups + 1, arrow::default_memory_pool()).status().IsInvalid());
    }
  }
}

// COUNT(DISTINCT) per group against a model: a set of the group's normalized non-NULL values
// (-0.0 is 0.0, every NaN one value), for every input type, with values repeating across groups.
TEST_F(GroupedAggregateTest, CountDistinctMatchesASetPerGroup) {
  constexpr std::size_t kRows = 600;
  constexpr std::uint32_t kGroups = 7;  // group 6 gets no row
  Rng rng(42);
  for (const LogicalType type : kTypes) {
    SCOPED_TRACE(plan::ToString(type));
    const auto values = RandomColumn(type, kRows, rng);
    std::vector<std::uint32_t> ids(kRows);
    std::vector<std::set<std::string>> model(kGroups);
    for (std::size_t i = 0; i < kRows; ++i) {
      ids[i] = static_cast<std::uint32_t>(rng.Below(kGroups - 1));
      const auto row = static_cast<std::int64_t>(i);
      if (values->IsNull(row)) {
        continue;
      }
      std::string key = values->GetScalar(row).ValueOrDie()->ToString();
      if (type == LogicalType::kDouble) {
        const double v = static_cast<const arrow::DoubleArray&>(*values).Value(row);
        if (std::isnan(v)) {
          key = "nan";
        } else if (v == 0.0) {
          key = "0";  // -0.0 too
        }
      }
      model[ids[i]].insert(key);
    }
    auto state = MakeGrouped(
        {.kind = AggKind::kCountDistinct, .input = type, .result = LogicalType::kBigInt});
    ASSERT_NE(state, nullptr);
    state->Resize(kGroups);
    // In two batches, so that pairs repeat across Consume calls.
    const std::span<const std::uint32_t> all(ids);
    ASSERT_TRUE(state->Consume(values->Slice(0, 250).get(), all.first(250)).ok());
    ASSERT_TRUE(state->Consume(values->Slice(250).get(), all.subspan(250)).ok());
    const auto result = Finalized(*state);
    ASSERT_NE(result, nullptr);
    const auto& counts = static_cast<const arrow::Int64Array&>(*result);
    for (std::uint32_t g = 0; g < kGroups; ++g) {
      EXPECT_EQ(counts.Value(g), static_cast<std::int64_t>(model[g].size())) << "group " << g;
    }
  }
}

// Partial states over parts of the input, each numbering its groups its own way, merged in input
// order: the single-pass result (DOUBLE sums up to rounding: partial sums are added).
TEST_F(GroupedAggregateTest, MergingPartialStatesGivesTheSinglePassResult) {
  constexpr std::size_t kRows = 300;
  constexpr std::uint32_t kGroups = 6;
  Rng rng(7);
  for (const LogicalType type : kTypes) {
    const auto values = RandomColumn(type, kRows, rng);
    std::vector<std::uint32_t> ids(kRows);
    for (auto& id : ids) {
      id = static_cast<std::uint32_t>(rng.Below(kGroups));
    }
    for (const Call& call : CallsOver(type)) {
      SCOPED_TRACE(std::string(plan::ToString(call.kind)) + " of " + plan::ToString(type));
      auto single = MakeGrouped(call);
      single->Resize(kGroups);
      ASSERT_TRUE(single->Consume(call.input ? values.get() : nullptr, ids).ok());
      auto merged = MakeGrouped(call);
      merged->Resize(kGroups);
      constexpr auto kCuts = std::to_array<std::size_t>({0, 90, 91, 210, kRows});
      for (std::size_t part = 0; part + 1 < kCuts.size(); ++part) {
        const std::size_t begin = kCuts.at(part);
        const std::size_t length = kCuts.at(part + 1) - begin;
        // Local ids: the global ids reversed, so that merging has to use the map.
        std::vector<std::uint32_t> local(length);
        for (std::size_t i = 0; i < length; ++i) {
          local[i] = kGroups - 1 - ids[begin + i];
        }
        std::vector<std::uint32_t> to_global(kGroups);
        for (std::uint32_t l = 0; l < kGroups; ++l) {
          to_global[l] = kGroups - 1 - l;
        }
        auto partial = MakeGrouped(call);
        partial->Resize(kGroups);
        const auto slice =
            values->Slice(static_cast<std::int64_t>(begin), static_cast<std::int64_t>(length));
        ASSERT_TRUE(partial->Consume(call.input ? slice.get() : nullptr, local).ok());
        ASSERT_TRUE(merged->Merge(*partial, to_global).ok());
      }
      const auto a = Finalized(*single);
      const auto b = Finalized(*merged);
      const bool double_sum = type == LogicalType::kDouble &&
                              (call.kind == AggKind::kSum || call.kind == AggKind::kAvg);
      if (double_sum) {
        EXPECT_TRUE(a->ApproxEquals(*b, EqualNans())) << a->ToString() << " vs " << b->ToString();
      } else {
        EXPECT_TRUE(a->Equals(*b, EqualNans())) << a->ToString() << " vs " << b->ToString();
      }
    }
  }
}

// MergeGroups folds a subset of groups: a state split by a partitioned merge into two (even groups
// into one, odd into the other, merged at the same time from two threads, as the partitions of a
// part merge) gives each group of the single state exactly once.
TEST_F(GroupedAggregateTest, MergingSubsetsOfGroups) {
  constexpr std::size_t kRows = 300;
  constexpr std::uint32_t kGroups = 6;
  Rng rng(11);
  for (const LogicalType type : kTypes) {
    const auto values = RandomColumn(type, kRows, rng);
    std::vector<std::uint32_t> ids(kRows);
    for (auto& id : ids) {
      id = static_cast<std::uint32_t>(rng.Below(kGroups));
    }
    for (const Call& call : CallsOver(type)) {
      SCOPED_TRACE(std::string(plan::ToString(call.kind)) + " of " + plan::ToString(type));
      auto part = MakeGrouped(call);
      part->Resize(kGroups);
      ASSERT_TRUE(part->Consume(call.input ? values.get() : nullptr, ids).ok());
      auto even = MakeGrouped(call);
      auto odd = MakeGrouped(call);
      even->Resize(kGroups / 2);
      odd->Resize(kGroups / 2);
      const std::vector<std::uint32_t> evens = {4, 0, 2};  // in any order
      const std::vector<std::uint32_t> odds = {1, 3, 5};
      const std::vector<std::uint32_t> to_even = {2, 0, 1};
      const std::vector<std::uint32_t> to_odd = {0, 1, 2};
      arrow::Status even_status;
      arrow::Status odd_status;
      std::thread even_thread([&] { even_status = even->MergeGroups(*part, evens, to_even); });
      std::thread odd_thread([&] { odd_status = odd->MergeGroups(*part, odds, to_odd); });
      even_thread.join();
      odd_thread.join();
      ASSERT_TRUE(even_status.ok()) << even_status.ToString();
      ASSERT_TRUE(odd_status.ok()) << odd_status.ToString();
      const auto all = Finalized(*part);
      const auto pick = [&](const std::vector<std::int64_t>& rows) {
        arrow::Int64Builder builder;
        EXPECT_TRUE(builder.AppendValues(rows).ok());
        return arrow::compute::Take(all, builder.Finish().ValueOrDie()).ValueOrDie().make_array();
      };
      const auto expected_even = pick({0, 2, 4});
      const auto expected_odd = pick({1, 3, 5});
      EXPECT_TRUE(Finalized(*even)->Equals(*expected_even, EqualNans()))
          << Finalized(*even)->ToString() << " vs " << expected_even->ToString();
      EXPECT_TRUE(Finalized(*odd)->Equals(*expected_odd, EqualNans()))
          << Finalized(*odd)->ToString() << " vs " << expected_odd->ToString();
      // Groups out of range, and lists of different lengths, are Invalid.
      EXPECT_TRUE(
          even->MergeGroups(*part, std::vector<std::uint32_t>{6}, std::vector<std::uint32_t>{0})
              .IsInvalid());
      EXPECT_TRUE(
          even->MergeGroups(*part, std::vector<std::uint32_t>{0}, std::vector<std::uint32_t>{3})
              .IsInvalid());
      EXPECT_TRUE(
          even->MergeGroups(*part, std::vector<std::uint32_t>{0, 1}, std::vector<std::uint32_t>{0})
              .IsInvalid());
    }
  }
}

// An integer AVG divides as DuckDB does (ADR 0037's AG1) in every state that finalizes one, scalar
// and grouped, of each integer type and through the SUM/AVG alias. Three values of 2^53 + 1 average
// to 2^53 + 2 where long double is double, since the sum rounds before the division, and to 2^53
// where it is wider. A SMALLINT's sum divides in double, which 2051 values summing to 2051709 tell
// apart from an 80-bit long double: 1000.3456850316919 against 1000.3456850316918, the INTEGER
// answer there (DuckDB 1.5.6 answers 1000.3456850316919 for both on Apple silicon).
TEST_F(GroupedAggregateTest, IntegerAvgDividesAsDuckDb) {
  constexpr int kDigits = std::numeric_limits<long double>::digits;
  const double big = kDigits > 53 ? 9007199254740992.0 : 9007199254740994.0;
  const double smallint_avg = 1000.3456850316919;
  const double integer_avg = kDigits == 64 ? 1000.3456850316918 : 1000.3456850316919;
  const auto big_bigints = testing::Int64s({9007199254740993, 9007199254740993, 9007199254740993});
  const auto big_hugeints = testing::Decimals(
      LogicalType::kHugeInt, {"9007199254740993", "9007199254740993", "9007199254740993"});
  std::vector<std::optional<std::int16_t>> smalls(2051, std::int16_t{1000});
  smalls[0] = 1709;
  std::vector<std::optional<std::int32_t>> ints(smalls.begin(), smalls.end());
  const auto small_values = testing::Int16s(smalls);
  const auto int_values = testing::Int32s(ints);
  const auto first = [](const std::shared_ptr<arrow::Array>& out) {
    return static_cast<const arrow::DoubleArray&>(*out).Value(0);
  };
  for (const auto& [type, values, expected] :
       std::vector<std::tuple<LogicalType, std::shared_ptr<arrow::Array>, double>>{
           {LogicalType::kBigInt, big_bigints, big},
           {LogicalType::kHugeInt, big_hugeints, big},
           {LogicalType::kSmallInt, small_values, smallint_avg},
           {LogicalType::kInteger, int_values, integer_avg}}) {
    SCOPED_TRACE(plan::ToString(type));
    auto scalar = MakeAggregateState(AggKind::kAvg, type, LogicalType::kDouble);
    ASSERT_TRUE(scalar.ok()) << scalar.status().ToString();
    ASSERT_TRUE((*scalar)->Consume(*values, nullptr).ok());
    auto scalar_out = (*scalar)->Finalize(arrow::default_memory_pool());
    ASSERT_TRUE(scalar_out.ok()) << scalar_out.status().ToString();
    EXPECT_EQ(first(*scalar_out), expected);
    const std::vector<std::uint32_t> ids(static_cast<std::size_t>(values->length()), 0);
    auto grouped =
        MakeGrouped({.kind = AggKind::kAvg, .input = type, .result = LogicalType::kDouble});
    ASSERT_NE(grouped, nullptr);
    grouped->Resize(1);
    ASSERT_TRUE(grouped->Consume(values.get(), ids).ok());
    EXPECT_EQ(first(Finalized(*grouped)), expected);
    // The AVG that reads a SUM's accumulator (grouped_sum_alias.h), where the SUM's state has one.
    auto sum = MakeGrouped({.kind = AggKind::kSum, .input = type, .result = LogicalType::kHugeInt});
    ASSERT_NE(sum, nullptr);
    sum->Resize(1);
    ASSERT_TRUE(sum->Consume(values.get(), ids).ok());
    if (const auto alias = MakeSumAlias(*sum, /*average=*/true).ValueOrDie(); alias != nullptr) {
      EXPECT_EQ(first(Finalized(*alias)), expected);
    }
  }
}

std::shared_ptr<arrow::Array> DoubleColumn(const std::vector<std::optional<double>>& values) {
  return testing::ArrayOf<arrow::DoubleBuilder, double>(arrow::float64(), values);
}

// The variance family (ADR 0037's AG2), scalar and grouped: against a two-pass reference within a
// tolerance (the running update rounds differently), merged partial states against one pass,
// DuckDB's NULL and 0 rules for zero and one value, DuckDB's out-of-range errors (a NaN value
// included, and in a group a LIMIT never reads, through CheckFinalize), and every number type cast
// to DOUBLE as DuckDB casts it.
TEST_F(GroupedAggregateTest, VarianceFamilyAsDuckDb) {
  constexpr auto kKinds = std::to_array<AggKind>(
      {AggKind::kStddevSamp, AggKind::kStddevPop, AggKind::kVarSamp, AggKind::kVarPop});
  const auto reference = [](AggKind kind, const std::vector<double>& xs) -> std::optional<double> {
    const bool sample = kind == AggKind::kStddevSamp || kind == AggKind::kVarSamp;
    if (xs.empty() || (sample && xs.size() == 1)) {
      return std::nullopt;
    }
    const double mean = std::accumulate(xs.begin(), xs.end(), 0.0) / static_cast<double>(xs.size());
    double squares = 0;
    for (const double x : xs) {
      squares += (x - mean) * (x - mean);
    }
    const double variance = squares / static_cast<double>(sample ? xs.size() - 1 : xs.size());
    return kind == AggKind::kStddevSamp || kind == AggKind::kStddevPop ? std::sqrt(variance)
                                                                       : variance;
  };
  const auto scalar_of = [](AggKind kind, plan::LogicalType type,
                            const arrow::Array& values) -> arrow::Result<std::optional<double>> {
    ARROW_ASSIGN_OR_RAISE(auto state, MakeAggregateState(kind, type, LogicalType::kDouble));
    ARROW_RETURN_NOT_OK(state->Consume(values, nullptr));
    ARROW_ASSIGN_OR_RAISE(const auto out, state->Finalize(arrow::default_memory_pool()));
    const auto& doubles = static_cast<const arrow::DoubleArray&>(*out);
    return doubles.IsNull(0) ? std::nullopt : std::optional(doubles.Value(0));
  };
  // Values and groups: group 0 holds 300 values, group 1 one value, group 2 none.
  Rng rng(11);
  std::vector<std::optional<double>> values;
  std::vector<std::uint32_t> ids;
  std::vector<double> group0;
  for (int i = 0; i < 300; ++i) {
    const double x = (static_cast<double>(rng.Below(20000)) / 7.0) - 1000.0;
    values.emplace_back(i % 17 == 0 ? std::nullopt : std::optional(x));
    ids.push_back(0);
    if (i % 17 != 0) {
      group0.push_back(x);
    }
  }
  values.emplace_back(42.5);
  ids.push_back(1);
  const auto array = DoubleColumn(values);
  for (const AggKind kind : kKinds) {
    SCOPED_TRACE(plan::ToString(kind));
    const Call call{.kind = kind, .input = LogicalType::kDouble, .result = LogicalType::kDouble};
    auto single = MakeGrouped(call);
    single->Resize(3);
    ASSERT_TRUE(single->Consume(array.get(), ids).ok());
    const auto out = Finalized(*single);
    const auto& doubles = static_cast<const arrow::DoubleArray&>(*out);
    const std::optional<double> reference_value = reference(kind, group0);
    ASSERT_TRUE(reference_value.has_value());
    const double want = reference_value.value_or(std::nan(""));
    EXPECT_NEAR(doubles.Value(0), want, std::abs(want) * 1e-12);
    const bool sample = kind == AggKind::kStddevSamp || kind == AggKind::kVarSamp;
    EXPECT_EQ(doubles.IsNull(1), sample) << "one value";
    if (!sample) {
      EXPECT_EQ(doubles.Value(1), 0.0) << "one value";
    }
    EXPECT_TRUE(doubles.IsNull(2)) << "no value";
    // Partial states of three slices merged into one equal the single pass within the tolerance.
    auto merged = MakeGrouped(call);
    merged->Resize(3);
    for (const auto& [begin, end] :
         std::vector<std::pair<std::int64_t, std::int64_t>>{{0, 100}, {100, 101}, {101, 301}}) {
      auto part = MakeGrouped(call);
      part->Resize(3);
      const auto slice = array->Slice(begin, end - begin);
      ASSERT_TRUE(
          part->Consume(slice.get(), std::span(ids).subspan(static_cast<std::size_t>(begin),
                                                            static_cast<std::size_t>(end - begin)))
              .ok());
      const std::vector<std::uint32_t> all{0, 1, 2};
      ASSERT_TRUE(merged->MergeGroups(*part, all, all).ok());
    }
    const auto merged_out = Finalized(*merged);
    EXPECT_NEAR(static_cast<const arrow::DoubleArray&>(*merged_out).Value(0), want,
                std::abs(want) * 1e-12);
    // The scalar state over group 0's rows.
    const auto scalar =
        scalar_of(kind, LogicalType::kDouble,
                  *DoubleColumn(std::vector<std::optional<double>>(group0.begin(), group0.end())));
    ASSERT_TRUE(scalar.ok()) << scalar.status().ToString();
    const std::optional<double> scalar_value = scalar.ValueOr(std::nullopt);
    ASSERT_TRUE(scalar_value.has_value());
    EXPECT_NEAR(scalar_value.value_or(std::nan("")), want, std::abs(want) * 1e-12);
    // DuckDB 2.0 propagates non-finite variance results from huge values or NaNs.
    for (const auto& input : {std::vector<std::optional<double>>{1e308, -1e308},
                              std::vector<std::optional<double>>{std::nan(""), 1.0}}) {
      const auto result = scalar_of(kind, LogicalType::kDouble, *DoubleColumn(input));
      ASSERT_TRUE(result.ok()) << result.status();
      ASSERT_TRUE(result->has_value());
      EXPECT_FALSE(std::isfinite(result->value_or(0.0)));
      auto grouped = MakeGrouped(call);
      grouped->Resize(2);
      ASSERT_TRUE(
          grouped->Consume(DoubleColumn(input).get(), std::vector<std::uint32_t>{1, 1}).ok());
      EXPECT_TRUE(grouped->CheckFinalize().ok());
      EXPECT_FALSE(
          std::isfinite(static_cast<const arrow::DoubleArray&>(*Finalized(*grouped)).Value(1)));
    }
  }
  // Every number type, cast to DOUBLE as DuckDB casts it: 1, 2 and 4 in each give DuckDB 1.5.6's
  // bits, which the running update gives and a two-pass computation misses by an ulp.
  const std::optional<double> expected = 2.333333333333333;
  for (const auto& [type, numbers] :
       std::vector<std::pair<LogicalType, std::shared_ptr<arrow::Array>>>{
           {LogicalType::kSmallInt, testing::Int16s({1, 2, 4})},
           {LogicalType::kInteger, testing::Int32s({1, 2, 4})},
           {LogicalType::kBigInt, testing::Int64s({1, 2, 4})},
           {LogicalType::kUSmallInt, testing::UInt16s({1, 2, 4})},
           {LogicalType::kHugeInt, testing::Decimals(LogicalType::kHugeInt, {"1", "2", "4"})},
           {LogicalType::Decimal(5, 2), testing::Decimals(5, 2, {"100", "200", "400"})},
           {LogicalType::Decimal(30, 2), testing::Decimals(30, 2, {"100", "200", "400"})},
           {LogicalType::kDouble, DoubleColumn({1.0, 2.0, 4.0})}}) {
    SCOPED_TRACE(plan::ToString(type));
    const auto got = scalar_of(AggKind::kVarSamp, type, *numbers);
    ASSERT_TRUE(got.ok()) << got.status().ToString();
    EXPECT_EQ(*got, expected);
  }
}

TEST_F(GroupedAggregateTest, RejectsBadInput) {
  auto count = MakeGrouped(
      {.kind = AggKind::kCount, .input = LogicalType::kBigInt, .result = LogicalType::kBigInt});
  count->Resize(2);
  const auto values = testing::Int64s({1, 2});
  constexpr auto kIds = std::to_array<std::uint32_t>({0, 2});
  EXPECT_TRUE(count->Consume(values.get(), kIds).IsInvalid());  // id 2 outside two groups
  constexpr auto kOne = std::to_array<std::uint32_t>({0});
  EXPECT_TRUE(count->Consume(values.get(), kOne).IsInvalid());                // one id for two rows
  EXPECT_TRUE(count->Consume(testing::Int16s({1}).get(), kOne).IsInvalid());  // wrong type
  auto sum = MakeGrouped(
      {.kind = AggKind::kSum, .input = LogicalType::kBigInt, .result = LogicalType::kHugeInt});
  constexpr auto kMap = std::to_array<std::uint32_t>({0, 0});
  EXPECT_TRUE(count->Merge(*sum, kMap).IsInvalid());  // another aggregate
  // Even when the map is invalid too, the standalone state reports the type mismatch first.
  sum->Resize(1);
  constexpr auto kWrongGroup = std::to_array<std::uint32_t>({2});
  EXPECT_EQ(count->MergeGroups(*sum, kWrongGroup, kWrongGroup).message(),
            "cannot merge states of different aggregates");
  EXPECT_FALSE(
      MakeGroupedAggregateState(AggKind::kSum, LogicalType::kVarchar, LogicalType::kDouble).ok());
}

// MIN and MAX of a group whose values are all NaN are NaN, also when the NaN-only group comes
// through Merge; any value beats NaN (divergence D10).
TEST_F(GroupedAggregateTest, NaNOnlyGroupsAreNaNAlsoThroughMerge) {
  const double nan = std::numeric_limits<double>::quiet_NaN();
  arrow::DoubleBuilder builder;
  ASSERT_TRUE(builder.AppendValues({nan, nan, 5.0, nan}).ok());
  const auto values = builder.Finish().ValueOrDie();
  constexpr auto kIds = std::to_array<std::uint32_t>({0, 0, 1, 1});
  for (const AggKind kind : {AggKind::kMin, AggKind::kMax}) {
    const Call call{.kind = kind, .input = LogicalType::kDouble, .result = LogicalType::kDouble};
    auto state = MakeGrouped(call);
    state->Resize(3);  // group 2 gets nothing
    ASSERT_TRUE(state->Consume(values.get(), kIds).ok());
    const auto result = Finalized(*state);
    const auto& doubles = static_cast<const arrow::DoubleArray&>(*result);
    EXPECT_TRUE(std::isnan(doubles.Value(0)));
    EXPECT_EQ(doubles.Value(1), 5.0);
    EXPECT_TRUE(doubles.IsNull(2));
    // Merged into a state where the target group has nothing (NaN) and one that has a value.
    auto target = MakeGrouped(call);
    target->Resize(2);
    arrow::DoubleBuilder seven;
    ASSERT_TRUE(seven.Append(7.0).ok());
    constexpr auto kSecond = std::to_array<std::uint32_t>({1});
    ASSERT_TRUE(target->Consume(seven.Finish().ValueOrDie().get(), kSecond).ok());
    constexpr auto kMap = std::to_array<std::uint32_t>({0, 1, 1});  // 0 -> 0, 1 and 2 -> 1
    ASSERT_TRUE(target->Merge(*state, kMap).ok());
    const auto merged = Finalized(*target);
    const auto& m = static_cast<const arrow::DoubleArray&>(*merged);
    EXPECT_TRUE(std::isnan(m.Value(0)));
    EXPECT_EQ(m.Value(1), kind == AggKind::kMin ? 5.0 : 7.0);
  }
}

// Calls the binder never produces, and inputs that do not match the state, are Invalid.
TEST_F(GroupedAggregateTest, InvalidCallsAndInputs) {
  const auto invalid = [](AggKind kind, std::optional<LogicalType> input, LogicalType result) {
    return MakeGroupedAggregateState(kind, input, result).status().IsInvalid();
  };
  EXPECT_TRUE(invalid(AggKind::kCountStar, LogicalType::kBigInt, LogicalType::kBigInt));
  EXPECT_TRUE(invalid(AggKind::kCountStar, std::nullopt, LogicalType::kDouble));
  EXPECT_TRUE(invalid(AggKind::kCount, LogicalType::kBigInt, LogicalType::kDouble));
  EXPECT_TRUE(invalid(AggKind::kSum, std::nullopt, LogicalType::kHugeInt));
  EXPECT_TRUE(invalid(AggKind::kSum, LogicalType::kDate, LogicalType::kDouble));
  EXPECT_TRUE(invalid(AggKind::kSum, LogicalType::kBigInt, LogicalType::kDouble));
  EXPECT_TRUE(invalid(AggKind::kMin, LogicalType::kBigInt, LogicalType::kHugeInt));
  // A scalar subquery's single value is one aggregate over its whole plan, never grouped.
  EXPECT_TRUE(invalid(AggKind::kSingleValue, LogicalType::kBigInt, LogicalType::kBigInt));
  constexpr auto kIds = std::to_array<std::uint32_t>({0});
  for (const LogicalType type : kTypes) {
    for (const Call& call : CallsOver(type)) {
      auto state = MakeGrouped(call);
      state->Resize(1);
      // COUNT(*) takes no argument column; every other call needs one.
      Rng rng(1);
      const auto one = RandomColumn(type, 1, rng);
      const arrow::Array* wrong = call.input.has_value() ? nullptr : one.get();
      EXPECT_TRUE(state->Consume(wrong, kIds).IsInvalid()) << plan::ToString(call.kind);
      // A group map with the wrong number of entries.
      auto other = MakeGrouped(call);
      other->Resize(2);
      EXPECT_TRUE(state->Merge(*other, kIds).IsInvalid());
    }
  }
  auto min = MakeGrouped(
      {.kind = AggKind::kMin, .input = LogicalType::kBigInt, .result = LogicalType::kBigInt});
  auto max = MakeGrouped(
      {.kind = AggKind::kMax, .input = LogicalType::kBigInt, .result = LogicalType::kBigInt});
  min->Resize(1);
  max->Resize(1);
  EXPECT_TRUE(min->Merge(*max, kIds).IsInvalid());
}

// As the scalar state: a sum outside HUGEINT's range fails at Finalize; beyond 128 bits it fails
// while accumulating and while merging.
TEST_F(GroupedAggregateTest, HugeIntSumIsCheckedAgainstTheRange) {
  const auto huge_ints = [](const std::vector<std::string>& values) {
    arrow::Decimal128Builder builder(plan::ToArrow(LogicalType::kHugeInt));
    for (const auto& v : values) {
      EXPECT_TRUE(builder.Append(arrow::Decimal128(v)).ok());
    }
    return builder.Finish().ValueOrDie();
  };
  const std::string big = "99999999999999999999999999999999999999";  // 10^38 - 1
  const Call call{
      .kind = AggKind::kSum, .input = LogicalType::kHugeInt, .result = LogicalType::kHugeInt};
  constexpr auto kBoth = std::to_array<std::uint32_t>({0, 0});
  constexpr auto kFirst = std::to_array<std::uint32_t>({0});
  auto sum = MakeGrouped(call);
  sum->Resize(1);
  ASSERT_TRUE(
      sum->Consume(huge_ints({big, "2"}).get(), kBoth).ok());  // 10^38 + 1: fits in 128 bits
  const auto result = sum->Finalize(arrow::default_memory_pool());
  EXPECT_TRUE(result.status().IsExecutionError()) << result.status().ToString();
  EXPECT_EQ(sum->CheckFinalize().ToString(), result.status().ToString());
  // The same sums as an AVG, a DECIMAL(38, 2) SUM, and a group without values.
  auto avg = MakeGrouped(
      {.kind = AggKind::kAvg, .input = LogicalType::kHugeInt, .result = LogicalType::kDouble});
  avg->Resize(2);
  ASSERT_TRUE(avg->Consume(huge_ints({big, "2"}).get(), kBoth).ok());
  EXPECT_TRUE(avg->CheckFinalize().ok());
  const LogicalType wide_decimal = LogicalType::Decimal(LogicalType::kMaxDecimalWidth, 2);
  auto decimal =
      MakeGrouped({.kind = AggKind::kSum, .input = wide_decimal, .result = wide_decimal});
  decimal->Resize(2);
  ASSERT_TRUE(decimal->Consume(testing::Decimals(wide_decimal, {big}).get(), kFirst).ok());
  EXPECT_TRUE(decimal->CheckFinalize().ok()) << "10^38 - 1 and an empty group are in range";
  ASSERT_TRUE(decimal->Consume(testing::Decimals(wide_decimal, {"1"}).get(), kFirst).ok());
  const auto decimal_result = decimal->Finalize(arrow::default_memory_pool());
  EXPECT_TRUE(decimal_result.status().IsExecutionError()) << decimal_result.status().ToString();
  EXPECT_EQ(decimal->CheckFinalize().ToString(), decimal_result.status().ToString());
  // A SUM of counts past BIGINT, which only CheckFinalize and Finalize report.
  auto counts = MakeGrouped(
      {.kind = AggKind::kSumCounts, .input = LogicalType::kBigInt, .result = LogicalType::kBigInt});
  counts->Resize(1);
  const auto most = testing::Int64s({std::numeric_limits<std::int64_t>::max()});
  ASSERT_TRUE(counts->Consume(most.get(), kFirst).ok());
  EXPECT_TRUE(counts->CheckFinalize().ok());
  ASSERT_TRUE(counts->Consume(most.get(), kFirst).ok());
  const auto counts_result = counts->Finalize(arrow::default_memory_pool());
  EXPECT_TRUE(counts_result.status().IsInvalid()) << counts_result.status().ToString();
  EXPECT_EQ(counts->CheckFinalize().ToString(), counts_result.status().ToString());
  auto wide = MakeGrouped(call);
  wide->Resize(1);
  EXPECT_TRUE(wide->Consume(huge_ints({big, big}).get(), kBoth).IsExecutionError());
  auto a = MakeGrouped(call);
  auto b = MakeGrouped(call);
  a->Resize(1);
  b->Resize(1);
  ASSERT_TRUE(a->Consume(huge_ints({big}).get(), kFirst).ok());
  ASSERT_TRUE(b->Consume(huge_ints({big}).get(), kFirst).ok());
  EXPECT_TRUE(a->Merge(*b, kFirst).IsExecutionError());
}

// A batch reports an overflow once, after its rows, rather than at the row that overflowed: the
// two cases that distinguishes are an overflow with rows still to come, and one a later addition
// wraps back out of. Both failed at the overflowing row before and must fail now.
TEST_F(GroupedAggregateTest, AnOverflowAnywhereInABatchFailsTheBatch) {
  const auto huge_ints_with_null = [](const std::vector<std::optional<std::string>>& values) {
    arrow::Decimal128Builder builder(plan::ToArrow(LogicalType::kHugeInt));
    for (const auto& v : values) {
      EXPECT_TRUE(
          (v.has_value() ? builder.Append(arrow::Decimal128(*v)) : builder.AppendNull()).ok());
    }
    return builder.Finish().ValueOrDie();
  };
  const auto huge_ints = [&huge_ints_with_null](const std::vector<std::string>& values) {
    std::vector<std::optional<std::string>> some(values.begin(), values.end());
    return huge_ints_with_null(some);
  };
  const std::string big = "99999999999999999999999999999999999999";  // 10^38 - 1
  const Call call{
      .kind = AggKind::kSum, .input = LogicalType::kHugeInt, .result = LogicalType::kHugeInt};

  // Overflows at row 1 of 6, so five rows follow it and the flag has to survive them.
  auto early = MakeGrouped(call);
  early->Resize(1);
  constexpr auto kSix = std::to_array<std::uint32_t>({0, 0, 0, 0, 0, 0});
  EXPECT_TRUE(
      early->Consume(huge_ints({big, big, "1", "1", "1", "1"}).get(), kSix).IsExecutionError());

  // Overflows at row 1 and comes back inside 128 bits at row 3: the sum looks ordinary by the end
  // of the batch, and the batch must still fail.
  auto wrapped = MakeGrouped(call);
  wrapped->Resize(1);
  constexpr auto kFour = std::to_array<std::uint32_t>({0, 0, 0, 0});
  const std::string minus_big = "-" + big;
  auto status = wrapped->Consume(huge_ints({big, big, minus_big, minus_big}).get(), kFour);
  EXPECT_TRUE(status.IsExecutionError()) << status.ToString();
  EXPECT_EQ(status.message(), "SUM overflow: the sum of a HUGEINT column exceeds 128 bits");

  // Through the NULL-bearing loop, which is a separate loop and so a separate overflow flag. The
  // message has to be the 128-bit one from Consume: a sum merely outside HUGEINT's range would be
  // caught later by Finalize instead, and would not say whether this loop tested anything.
  auto with_null = MakeGrouped(call);
  with_null->Resize(1);
  constexpr auto kThree = std::to_array<std::uint32_t>({0, 0, 0});
  auto null_status =
      with_null->Consume(huge_ints_with_null({big, std::nullopt, big}).get(), kThree);
  EXPECT_TRUE(null_status.IsExecutionError()) << null_status.ToString();
  EXPECT_EQ(null_status.message(), "SUM overflow: the sum of a HUGEINT column exceeds 128 bits");
}

// The loop a column with no nulls takes and the loop a column with nulls takes must agree on the
// rows they both hold: the two are separate so that the first pays no validity test per row.
TEST_F(GroupedAggregateTest, TheNullFreeAndNullBearingLoopsAgree) {
  const auto decimals = [](const std::vector<std::optional<std::string>>& values) {
    return testing::Decimals(LogicalType::Decimal(15, 2), values);
  };
  const Call call{.kind = AggKind::kSum,
                  .input = LogicalType::Decimal(15, 2),
                  .result = LogicalType::Decimal(LogicalType::kMaxDecimalWidth, 2)};
  constexpr auto kIds = std::to_array<std::uint32_t>({0, 1, 0, 1});

  auto dense = MakeGrouped(call);  // no nulls: null_count() == 0
  dense->Resize(2);
  ASSERT_TRUE(dense->Consume(decimals({"100", "200", "300", "400"}).get(), kIds).ok());

  // The same values with a fifth row that is NULL, so the column reports nulls and the other loop
  // runs; the NULL goes to its own group, which then has no values at all.
  auto sparse = MakeGrouped(call);
  sparse->Resize(3);
  constexpr auto kIdsWithNull = std::to_array<std::uint32_t>({0, 1, 0, 1, 2});
  ASSERT_TRUE(
      sparse->Consume(decimals({"100", "200", "300", "400", std::nullopt}).get(), kIdsWithNull)
          .ok());

  const auto dense_out = Finalized(*dense);
  const auto sparse_out = Finalized(*sparse);
  ASSERT_NE(dense_out, nullptr);
  ASSERT_NE(sparse_out, nullptr);
  EXPECT_TRUE(dense_out->Equals(*sparse_out->Slice(0, 2))) << dense_out->ToString() << "\nagainst\n"
                                                           << sparse_out->ToString();
  EXPECT_TRUE(sparse_out->IsNull(2)) << "a group of only NULLs sums to NULL";

  // A column of nothing but NULLs: every group must be NULL rather than zero. This pins the
  // answer, not the early return that skips such a column -- dropping that return changes nothing
  // observable, since the null-bearing loop skips every row of it anyway.
  auto all_null = MakeGrouped(call);
  all_null->Resize(2);
  ASSERT_TRUE(
      all_null
          ->Consume(decimals({std::nullopt, std::nullopt, std::nullopt, std::nullopt}).get(), kIds)
          .ok());
  const auto empty_out = Finalized(*all_null);
  ASSERT_NE(empty_out, nullptr);
  EXPECT_EQ(empty_out->null_count(), 2) << empty_out->ToString();
}

// ---- GroupAggregateOperator ----

std::shared_ptr<arrow::RecordBatch> Rows(const std::vector<std::optional<std::int64_t>>& keys,
                                         const std::vector<std::optional<std::int64_t>>& values) {
  return arrow::RecordBatch::Make(
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())}),
      static_cast<std::int64_t>(keys.size()), {testing::Int64s(keys), testing::Int64s(values)});
}

// The operator's output as sorted "key|count|sum" lines (group order is unspecified).
std::vector<std::string> RunGroups(std::vector<Batch> batches,
                                   const std::shared_ptr<arrow::Schema>& schema) {
  auto source = std::make_unique<ScriptedSource>(schema, std::move(batches));
  GroupAggregateOperator op(
      std::move(source), {Column(0, "k", LogicalType::kBigInt)},
      {plan::AggregateCall{.kind = AggKind::kCountStar, .type = LogicalType::kBigInt},
       plan::AggregateCall{.kind = AggKind::kSum,
                           .arg = Column(1, "v", LogicalType::kBigInt),
                           .type = LogicalType::kHugeInt}});
  ExecContext ctx;
  auto table = Drain(op, ctx);
  EXPECT_TRUE(table.ok()) << table.status().ToString();
  std::vector<std::string> lines;
  if (!table.ok()) {
    return lines;
  }
  const auto combined = (*table)->CombineChunks().ValueOrDie();
  for (std::int64_t r = 0; r < combined->num_rows(); ++r) {
    std::string line;
    for (int c = 0; c < combined->num_columns(); ++c) {
      const auto scalar = combined->column(c)->GetScalar(r).ValueOrDie();
      line += (c > 0 ? "|" : "") + (scalar->is_valid ? scalar->ToString() : std::string("NULL"));
    }
    lines.push_back(line);
  }
  std::ranges::sort(lines);
  return lines;
}

TEST_F(GroupedAggregateTest, GroupsAcrossBatchesWithSelectionsAndNullKeys) {
  const auto a = Rows({1, 2, std::nullopt, 1}, {10, 20, 30, 40});
  const auto b = Rows({2, std::nullopt, 3, 1}, {5, std::nullopt, 7, 1});
  const std::vector<Batch> batches = {
      Batch{.data = a, .selection = {}},
      Batch{.data = b, .selection = testing::Bools({true, true, false, std::nullopt})}};
  EXPECT_EQ(RunGroups(batches, a->schema()),
            (std::vector<std::string>{"1|2|50", "2|2|25", "NULL|2|30"}));
}

// The chunks of new groups (one per input batch that made some) come out joined, up to
// kMaxMergeChunk groups and kMaxJoinedKeyBytes of keys, so that VARCHAR keys never grow near the
// 2 GiB of one array (binary offsets are 32 bits); the aggregates line up with them.
TEST_F(GroupedAggregateTest, EmitsOneBatchPerChunkOfNewGroups) {
  const auto a = Rows({1, 2, 1}, {10, 20, 30});
  const auto b = Rows({2, 2}, {1, 1});
  const auto c = Rows({3, 1, 4}, {7, 1, 8});
  auto source = std::make_unique<ScriptedSource>(
      a->schema(), std::vector<Batch>{Batch{.data = a}, Batch{.data = b}, Batch{.data = c}});
  GroupAggregateOperator op(
      std::move(source), {Column(0, "k", LogicalType::kBigInt)},
      {plan::AggregateCall{.kind = AggKind::kCountStar, .type = LogicalType::kBigInt}});
  ExecContext ctx;
  for (int run = 0; run < 2; ++run) {  // a second run after Open again gives the same batches
    const auto table = Drain(op, ctx);
    ASSERT_TRUE(table.ok()) << table.status().ToString();
    ASSERT_EQ((*table)->column(0)->num_chunks(), 1) << "two small chunks joined";
    EXPECT_EQ((*table)->column(0)->chunk(0)->length(), 4);
    std::vector<std::string> lines;
    lines.reserve(static_cast<std::size_t>((*table)->num_rows()));
    for (std::int64_t r = 0; r < (*table)->num_rows(); ++r) {
      lines.push_back(
          testing::Int64Column(**table, 0)[static_cast<std::size_t>(r)]
              .transform([](std::int64_t v) { return std::to_string(v); })
              .value_or("NULL") +
          "|" +
          std::to_string(
              testing::Int64Column(**table, 1)[static_cast<std::size_t>(r)].value_or(-1)));
    }
    std::ranges::sort(lines);
    EXPECT_EQ(lines, (std::vector<std::string>{"1|3", "2|3", "3|1", "4|1"}));
  }
}

// A group sum outside its range fails the query at the first batch, though that batch is an earlier
// chunk of groups: a LIMIT reading one batch must not hide it.
TEST_F(GroupedAggregateTest, RangeErrorsFailBeforeTheFirstChunk) {
  const auto schema = arrow::schema(
      {arrow::field("k", arrow::int64()), arrow::field("h", arrow::decimal128(38, 0))});
  const auto key_count = static_cast<std::int64_t>(GroupTable::kMaxMergeChunk);
  std::vector<std::optional<std::int64_t>> keys;
  std::vector<std::optional<std::string>> values;
  for (std::int64_t k = 0; k < key_count; ++k) {
    keys.emplace_back(k);
    values.emplace_back("1");
  }
  const auto first = arrow::RecordBatch::Make(
      schema, key_count,
      {testing::Int64s(keys), testing::Decimals(LogicalType::Decimal(38, 0), values)});
  const std::string half = "60000000000000000000000000000000000000";
  const auto second =
      arrow::RecordBatch::Make(schema, 2,
                               {testing::Int64s({key_count, key_count}),
                                testing::Decimals(LogicalType::Decimal(38, 0), {half, half})});
  GroupAggregateOperator op(
      std::make_unique<ScriptedSource>(
          schema, std::vector<Batch>{Batch{.data = first}, Batch{.data = second}}),
      {Column(0, "k", LogicalType::kBigInt)},
      {plan::AggregateCall{.kind = AggKind::kSum,
                           .arg = Column(1, "h", LogicalType::Decimal(38, 0)),
                           .type = LogicalType::Decimal(38, 0)}});
  ExecContext ctx;
  ASSERT_TRUE(op.Open(ctx).ok());
  const auto batch = op.Next();
  EXPECT_TRUE(batch.status().IsExecutionError()) << batch.status().ToString();
  ASSERT_TRUE(op.Close().ok());
}

// Chunks whose keys are large are not joined past kMaxJoinedKeyBytes.
TEST_F(GroupedAggregateTest, LargeKeyChunksStaySeparate) {
  const auto schema = arrow::schema({arrow::field("s", arrow::binary())});
  const std::string big(static_cast<std::size_t>(GroupTable::kMaxJoinedKeyBytes / 2) + 1, 'x');
  std::vector<Batch> batches;
  for (const char tail : {'a', 'b', 'c'}) {
    batches.push_back(
        Batch{.data = arrow::RecordBatch::Make(schema, 1, {testing::Strings({big + tail})})});
  }
  GroupAggregateOperator op(
      std::make_unique<ScriptedSource>(schema, std::move(batches)),
      {Column(0, "s", LogicalType::kVarchar)},
      {plan::AggregateCall{.kind = AggKind::kCountStar, .type = LogicalType::kBigInt}});
  ExecContext ctx;
  const auto table = Drain(op, ctx);
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  EXPECT_EQ((*table)->num_rows(), 3);
  EXPECT_EQ((*table)->column(0)->num_chunks(), 3) << "each chunk over half of the byte bound";
}

// Without keys (GROUP BY constants only) every row is in one group, emitted only over rows.
TEST_F(GroupedAggregateTest, NoKeysMeanOneGroupOfEveryRow) {
  const auto a = Rows({1, 2}, {10, 20});
  const auto b = Rows({3}, {std::nullopt});
  const auto run = [&](std::vector<Batch> batches) {
    GroupAggregateOperator op(
        std::make_unique<ScriptedSource>(a->schema(), std::move(batches)), {},
        {plan::AggregateCall{.kind = AggKind::kCountStar, .type = LogicalType::kBigInt},
         plan::AggregateCall{.kind = AggKind::kCount,
                             .arg = Column(1, "v", LogicalType::kBigInt),
                             .type = LogicalType::kBigInt}});
    ExecContext ctx;
    return Drain(op, ctx);
  };
  const auto some = run({Batch{.data = a}, Batch{.data = b}});
  ASSERT_TRUE(some.ok()) << some.status().ToString();
  ASSERT_EQ((*some)->num_rows(), 1);
  EXPECT_EQ(testing::Int64Column(**some, 0), (std::vector<std::optional<std::int64_t>>{3}));
  EXPECT_EQ(testing::Int64Column(**some, 1), (std::vector<std::optional<std::int64_t>>{2}));
  const auto none = run({Batch{.data = a, .selection = testing::Bools({false, false})}});
  ASSERT_TRUE(none.ok()) << none.status().ToString();
  EXPECT_EQ((*none)->num_rows(), 0);
}

TEST_F(GroupedAggregateTest, NoRowsGiveNoGroups) {
  const auto a = Rows({1, 2}, {1, 2});
  EXPECT_TRUE(RunGroups({}, a->schema()).empty());
  EXPECT_TRUE(
      RunGroups({Batch{.data = a, .selection = testing::Bools({false, false})}}, a->schema())
          .empty());
}

// -0.0 groups with 0.0 and every NaN with every other NaN; the key printed is the first seen.
TEST_F(GroupedAggregateTest, DoubleKeysGroupSignedZerosAndNaNs) {
  const double nan = std::numeric_limits<double>::quiet_NaN();
  arrow::DoubleBuilder keys;
  for (const double k : {-0.0, 0.0, nan, -nan, 1.5, 0.0}) {
    ASSERT_TRUE(keys.Append(k).ok());
  }
  const auto key_array = keys.Finish().ValueOrDie();
  const auto schema = arrow::schema({arrow::field("k", arrow::float64())});
  auto batch = arrow::RecordBatch::Make(schema, 6, {key_array});
  auto source = std::make_unique<ScriptedSource>(
      schema, std::vector<Batch>{Batch{.data = batch, .selection = {}}});
  GroupAggregateOperator op(
      std::move(source), {Column(0, "k", LogicalType::kDouble)},
      {plan::AggregateCall{.kind = AggKind::kCountStar, .type = LogicalType::kBigInt}});
  ExecContext ctx;
  const auto table = Drain(op, ctx).ValueOrDie()->CombineChunks().ValueOrDie();
  ASSERT_EQ(table->num_rows(), 3);
  const auto& k = static_cast<const arrow::DoubleArray&>(*table->column(0)->chunk(0));
  const auto& n = static_cast<const arrow::Int64Array&>(*table->column(1)->chunk(0));
  for (std::int64_t r = 0; r < 3; ++r) {
    if (std::isnan(k.Value(r))) {
      EXPECT_EQ(n.Value(r), 2);
    } else if (k.Value(r) == 0.0) {
      EXPECT_EQ(n.Value(r), 3);
      EXPECT_TRUE(std::signbit(k.Value(r))) << "the first zero seen is -0.0";
    } else {
      EXPECT_EQ(k.Value(r), 1.5);
      EXPECT_EQ(n.Value(r), 1);
    }
  }
}

// A rejected noncanonical key must not force a copy of an entire input tile. The selected
// spellings and aggregate arguments also have to follow the original row through lane dispatch.
TEST_F(GroupedAggregateTest, SparseDoubleKeysFitBudgetAndKeepSelectedSpelling) {
  constexpr auto kRows = std::int64_t{64} * 1024;
  constexpr auto kLimit = std::int64_t{256} * 1024;  // dense DOUBLE values alone need 512 KiB
  constexpr auto kNan = std::bit_cast<double>(0xfff8000000000033ULL);
  constexpr auto kOtherNan = std::bit_cast<double>(0x7ff8000000000066ULL);
  const auto schema =
      arrow::schema({arrow::field("k", arrow::float64()), arrow::field("tag", arrow::boolean()),
                     arrow::field("v", arrow::int64())});
  constexpr std::size_t kOffset = 3;
  std::vector<std::optional<std::int64_t>> bits(kRows + kOffset, std::bit_cast<std::int64_t>(-0.0));
  std::vector<std::optional<std::int64_t>> payload(bits.size());
  std::vector<std::optional<bool>> tags(bits.size(), false);
  std::vector<std::optional<bool>> kept(bits.size(), false);
  const auto put = [&](std::size_t row, std::optional<double> value, bool valid) {
    const auto i = kOffset + row;
    bits[i] = value ? std::optional(std::bit_cast<std::int64_t>(*value)) : std::nullopt;
    payload[i] = valid ? std::optional<std::int64_t>(1) : std::nullopt;
    tags[i] = true;
    kept[i] = true;
  };
  put(31, 1.5, true);
  const auto selected_mask = [&] {
    return std::static_pointer_cast<arrow::BooleanArray>(testing::Bools(kept)->Slice(kOffset));
  };
  const auto one = selected_mask();
  kept[kOffset + 31] = false;
  kept[kOffset + 7] = std::nullopt;
  put(71, -0.0, false);
  put(95, kNan, true);
  put(197, 0.0, false);
  put(283, kOtherNan, false);
  put(6009, -0.0, true);
  put(6011, std::nullopt, true);
  const auto sparse = selected_mask();
  const auto column = testing::Int64s(bits)->View(arrow::float64()).ValueOrDie();
  const auto batch =
      arrow::RecordBatch::Make(schema, kRows + kOffset,
                               {column, testing::Bools(tags), testing::Int64s(payload)})
          ->Slice(kOffset);
  const auto none = arrow::MakeArrayOfNull(arrow::boolean(), kRows).ValueOrDie();
  const auto calls =
      std::vector<plan::AggregateCall>{{.kind = AggKind::kCountStar, .type = LogicalType::kBigInt},
                                       {.kind = AggKind::kCount,
                                        .arg = Column(2, "v", LogicalType::kBigInt),
                                        .type = LogicalType::kBigInt}};
  using Counts = std::map<std::optional<std::uint64_t>, std::pair<std::int64_t, std::int64_t>>;
  const Counts expected{{std::bit_cast<std::uint64_t>(1.5), {1, 1}},
                        {std::bit_cast<std::uint64_t>(-0.0), {3, 1}},
                        {std::bit_cast<std::uint64_t>(kNan), {2, 1}},
                        {std::nullopt, {1, 1}}};
  for (bool composite : {false, true}) {
    auto keys = std::vector{Column(0, "k", LogicalType::kDouble)};
    auto fields = arrow::FieldVector{schema->field(0)};
    if (composite) {
      keys.push_back(Column(1, "tag", LogicalType::kBoolean));
      fields.push_back(schema->field(1));
    }
    fields.push_back(arrow::field("n", arrow::int64()));
    fields.push_back(arrow::field("valid", arrow::int64()));
    const auto output = arrow::schema(std::move(fields));
    for (bool partitioned : {false, true}) {
      SCOPED_TRACE(::testing::Message()
                   << "composite=" << composite << ", partitioned=" << partitioned);
      MemoryBudget budget(kLimit);
      Counts actual;
      {
        constexpr std::size_t kLanes = 4;
        auto dest = GroupTable::MakeLocal(keys, calls, 3, &budget, &budget).ValueOrDie();
        std::unique_ptr<PartitionedGroupTables> lanes;
        if (partitioned) {
          lanes = PartitionedGroupTables::Make(keys, calls, 3, &budget, &budget, true, kLanes)
                      .ValueOrDie();
        }
        const auto consume = [&](const arrow::BooleanArray& mask) {
          return lanes ? lanes->Consume(*batch, &mask) : dest->ConsumeSelected(*batch, &mask);
        };
        MemoryReservation pressure;
        pressure.Reset(&budget);
        ASSERT_TRUE(pressure.Resize(kLimit - budget.bytes_allocated()).ok());
        ASSERT_TRUE(consume(static_cast<const arrow::BooleanArray&>(*none)).ok());
        pressure.Release();
        ASSERT_TRUE(consume(*one).ok());
        ASSERT_TRUE(consume(*sparse).ok());
        if (lanes) {
          EXPECT_EQ(lanes->num_groups(), expected.size());
          ASSERT_TRUE(lanes->Finish().ok());
          for (std::size_t lane = 0; lane < kLanes; ++lane) {
            if (auto local = lanes->ReleasePartition(lane)) {
              ASSERT_TRUE(dest->Merge(*local).ok());
            }
          }
        }
        for (;;) {
          const auto result = dest->NextChunk(output).ValueOrDie();
          if (!result) {
            break;
          }
          const auto& values = static_cast<const arrow::DoubleArray&>(*result->column(0));
          const auto& n = static_cast<const arrow::Int64Array&>(*result->column(composite ? 2 : 1));
          const auto& valid =
              static_cast<const arrow::Int64Array&>(*result->column(composite ? 3 : 2));
          for (std::int64_t row = 0; row < result->num_rows(); ++row) {
            if (composite) {
              EXPECT_TRUE(static_cast<const arrow::BooleanArray&>(*result->column(1)).Value(row));
            }
            const auto key_bits =
                values.IsNull(row) ? std::nullopt
                                   : std::optional(std::bit_cast<std::uint64_t>(values.Value(row)));
            EXPECT_TRUE(actual.emplace(key_bits, std::pair{n.Value(row), valid.Value(row)}).second);
          }
        }
      }
      EXPECT_EQ(actual, expected);
      EXPECT_EQ(budget.bytes_allocated(), 0);
    }
  }
}

// Every key type groups, several keys together; the result does not depend on the batch size.
TEST_F(GroupedAggregateTest, EveryKeyTypeAndBatchSizeInvariance) {
  constexpr std::size_t kRows = 500;
  Rng rng(3);
  arrow::FieldVector fields;
  arrow::ArrayVector columns;
  for (const LogicalType type : kTypes) {
    fields.push_back(arrow::field(plan::ToString(type), plan::ToArrow(type)));
    // Few distinct values per column: keep only rng.Below(3)-derived repeats.
    auto column = RandomColumn(type, kRows, rng);
    std::vector<std::int64_t> small(kRows);
    for (auto& i : small) {
      i = static_cast<std::int64_t>(rng.Below(4));
    }
    arrow::Int64Builder indices;
    ASSERT_TRUE(indices.AppendValues(small).ok());
    columns.push_back(
        arrow::compute::Take(column, indices.Finish().ValueOrDie()).ValueOrDie().make_array());
  }
  const auto schema = arrow::schema(fields);
  const auto batch = arrow::RecordBatch::Make(schema, kRows, columns);
  std::vector<plan::BoundColumn> keys;
  for (std::size_t k = 0; k < kTypes.size(); k += 3) {  // keys of several types
    keys.push_back(Column(static_cast<int>(k), fields.at(k)->name(), kTypes.at(k)));
  }
  std::vector<std::string> first;
  for (const std::int64_t batch_size : {1, 7, 64, 500}) {
    std::vector<Batch> batches;
    for (std::int64_t start = 0; std::cmp_less(start, kRows); start += batch_size) {
      batches.push_back(Batch{.data = batch->Slice(start, batch_size), .selection = {}});
    }
    GroupAggregateOperator op(
        std::make_unique<ScriptedSource>(schema, std::move(batches)), keys,
        {plan::AggregateCall{.kind = AggKind::kCountStar, .type = LogicalType::kBigInt},
         plan::AggregateCall{.kind = AggKind::kMax,
                             .arg = Column(6, "VARCHAR", LogicalType::kVarchar),
                             .type = LogicalType::kVarchar}});
    ExecContext ctx;
    const auto table = Drain(op, ctx).ValueOrDie()->CombineChunks().ValueOrDie();
    std::vector<std::string> lines;
    std::int64_t total = 0;
    for (std::int64_t r = 0; r < table->num_rows(); ++r) {
      std::string line;
      for (int c = 0; c < table->num_columns(); ++c) {
        line += table->column(c)->GetScalar(r).ValueOrDie()->ToString() + "|";
      }
      const auto count_column = static_cast<int>(keys.size());  // COUNT(*) follows the keys
      total +=
          static_cast<const arrow::Int64Array&>(*table->column(count_column)->chunk(0)).Value(r);
      lines.push_back(line);
    }
    std::ranges::sort(lines);
    EXPECT_EQ(total, static_cast<std::int64_t>(kRows));
    EXPECT_EQ(std::ranges::adjacent_find(lines), lines.end()) << "a key combination twice";
    if (first.empty()) {
      first = lines;
    } else {
      EXPECT_EQ(lines, first) << "batch size " << batch_size;
    }
  }
}

// A malformed operator (a column outside its input, Next() before Open()) is Invalid.
TEST_F(GroupedAggregateTest, OperatorRejectsMalformedPlans) {
  const auto a = Rows({1}, {1});
  const auto run = [&](std::vector<plan::BoundColumn> keys,
                       std::vector<plan::AggregateCall> calls) {
    GroupAggregateOperator op(std::make_unique<ScriptedSource>(a->schema(), std::vector<Batch>{}),
                              std::move(keys), std::move(calls));
    ExecContext ctx;
    return op.Open(ctx);
  };
  const plan::AggregateCall count_star{.kind = AggKind::kCountStar, .type = LogicalType::kBigInt};
  EXPECT_TRUE(run({}, {count_star}).ok()) << "no keys: one group of every row";
  EXPECT_TRUE(run({Column(5, "k", LogicalType::kBigInt)}, {count_star}).IsInvalid());
  EXPECT_TRUE(run({Column(0, "k", LogicalType::kBigInt)},
                  {plan::AggregateCall{.kind = AggKind::kSum,
                                       .arg = Column(9, "v", LogicalType::kBigInt),
                                       .type = LogicalType::kHugeInt}})
                  .IsInvalid());
  GroupAggregateOperator unopened(
      std::make_unique<ScriptedSource>(a->schema(), std::vector<Batch>{}),
      {Column(0, "k", LogicalType::kBigInt)}, {count_star});
  EXPECT_TRUE(unopened.Next().status().IsInvalid());
}

}  // namespace
}  // namespace antb1::exec
