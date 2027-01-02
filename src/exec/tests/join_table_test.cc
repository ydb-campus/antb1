// The join hash table (docs/adr/0022-joins-and-query-blocks.md): built from parts in any order and
// on any number of threads, both layouts, keys of every type and of several columns, NULL keys,
// keyless builds, sliced batches, probes sharing the table, what the planner must not send, and
// running out of memory.

#include "antb1/exec/join_table.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/compute/exec.h>
#include <arrow/util/thread_pool.h>
#include <gtest/gtest.h>

#include "antb1/common/int128.h"
#include "antb1/common/narrow.h"
#include "antb1/exec/key_filter.h"
#include "antb1/exec/memory_budget.h"
#include "antb1/exec/operator.h"
#include "antb1/exec/profile.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/types.h"

#include "../group_table.h"
#include "../partition_lanes.h"
#include "exec_test_util.h"
#include "runtime_choice.h"

namespace antb1::exec {
namespace {

using plan::LogicalType;
using testing::Bools;
using testing::Column;
using testing::Dates;
using testing::Decimals;
using testing::Int16s;
using testing::Int32s;
using testing::Int64s;
using testing::Strings;
using testing::ThrowingExecutor;
using testing::Timestamps;
using testing::UInt16s;

using Ids = std::vector<std::vector<int64_t>>;  // per probe row, the ids of its matches

constexpr int kThreads = 4;
constexpr int64_t kGiB = int64_t{1024} * 1024 * 1024;

class JoinTableTest : public testing::ExecTest {};

std::shared_ptr<arrow::internal::ThreadPool> MakeThreadPool() {
  auto pool = arrow::internal::ThreadPool::Make(kThreads);
  EXPECT_TRUE(pool.ok()) << pool.status().ToString();
  return *pool;
}

// No executor (the calling thread), then the pool.
std::vector<arrow::internal::Executor*> Executors(arrow::internal::ThreadPool* pool) {
  return {nullptr, pool};
}

// A build input: per part, its batches of the key columns k0, k1, ... and an id (BIGINT) that
// numbers the rows in the order they are added (add the parts in order: ids then rise in part,
// batch and row order).
class BuildData {
 public:
  explicit BuildData(const std::vector<LogicalType>& key_types) {
    arrow::FieldVector fields;
    fields.reserve(key_types.size() + 1);
    keys_.reserve(key_types.size());
    for (std::size_t k = 0; k < key_types.size(); ++k) {
      const std::string name = "k" + std::to_string(k);
      fields.push_back(arrow::field(name, plan::ToArrow(key_types[k])));
      keys_.push_back(Column(static_cast<int>(k), name, key_types[k]));
    }
    fields.push_back(arrow::field("id", arrow::int64()));
    schema_ = arrow::schema(fields);
  }

  // A batch of part `part` with these key columns and selection; with `slice`, only its rows
  // [slice, length - slice) (keys, ids and selection at an offset).
  BuildData& Add(std::size_t part, std::vector<std::shared_ptr<arrow::Array>> keys,
                 std::shared_ptr<arrow::BooleanArray> selection = nullptr, int64_t slice = 0) {
    const int64_t length = keys.front()->length();
    std::vector<std::optional<int64_t>> ids;
    ids.reserve(static_cast<std::size_t>(length));
    for (int64_t i = 0; i < length; ++i) {
      ids.emplace_back(next_id_++);
    }
    keys.push_back(Int64s(ids));
    Batch batch{.data = arrow::RecordBatch::Make(schema_, length, std::move(keys)),
                .selection = std::move(selection)};
    if (slice > 0) {
      batch.data = batch.data->Slice(slice, length - (2 * slice));
      if (batch.selection != nullptr) {
        batch.selection = std::static_pointer_cast<arrow::BooleanArray>(
            batch.selection->Slice(slice, length - (2 * slice)));
      }
    }
    if (parts_.size() <= part) {
      parts_.resize(part + 1);
    }
    parts_[part].push_back(std::move(batch));
    return *this;
  }

  [[nodiscard]] const std::shared_ptr<arrow::Schema>& schema() const { return schema_; }
  [[nodiscard]] const std::vector<plan::BoundColumn>& keys() const { return keys_; }
  [[nodiscard]] const std::vector<std::vector<Batch>>& parts() const { return parts_; }

 private:
  std::shared_ptr<arrow::Schema> schema_;
  std::vector<plan::BoundColumn> keys_;
  std::vector<std::vector<Batch>> parts_;
  int64_t next_id_ = 0;
};

// The parts of `data`, each appended to its own JoinBuildPart (Arrow buffers from `pool`).
arrow::Result<std::vector<std::shared_ptr<const JoinBuildPart>>> MakeParts(
    const BuildData& data, const std::shared_ptr<const JoinBuildSpec>& spec,
    MemoryBudget* budget = nullptr, arrow::MemoryPool* pool = arrow::default_memory_pool()) {
  std::vector<std::shared_ptr<const JoinBuildPart>> parts;
  parts.reserve(data.parts().size());
  for (const std::vector<Batch>& batches : data.parts()) {
    auto part = std::make_shared<JoinBuildPart>(spec, budget);
    for (const Batch& batch : batches) {
      ARROW_RETURN_NOT_OK(part->Append(batch, pool));
    }
    parts.push_back(std::move(part));
  }
  return parts;
}

// Adds `parts` in `order` (empty: part order) and finishes the table.
arrow::Result<std::shared_ptr<const JoinTable>> Assemble(
    const std::shared_ptr<const JoinBuildSpec>& spec,
    const std::vector<std::shared_ptr<const JoinBuildPart>>& parts,
    arrow::internal::Executor* executor, std::vector<std::size_t> order = {},
    MemoryBudget* budget = nullptr, std::atomic<bool>* optional_memory = nullptr,
    ProfileNode* profile = nullptr) {
  if (order.empty()) {
    order.resize(parts.size());
    std::ranges::iota(order, std::size_t{0});
  }
  ARROW_ASSIGN_OR_RAISE(
      auto builder,
      JoinTableBuilder::Make(spec, static_cast<int64_t>(parts.size()), executor, kThreads, budget));
  for (const std::size_t part : order) {
    ARROW_RETURN_NOT_OK(builder->Add(static_cast<int64_t>(part), parts[part]));
  }
  ARROW_RETURN_NOT_OK(builder->Merged());
  return builder->Finish(optional_memory, profile);
}

// The table of `data`: its parts appended on this thread, added in `order`.
arrow::Result<std::shared_ptr<const JoinTable>> BuildTable(
    const BuildData& data, arrow::internal::Executor* executor, std::vector<std::size_t> order = {},
    MemoryBudget* budget = nullptr, arrow::MemoryPool* pool = arrow::default_memory_pool(),
    bool keep_null_keys = false) {
  ARROW_ASSIGN_OR_RAISE(auto spec, JoinBuildSpec::Make(data.schema(), data.keys(), keep_null_keys));
  ARROW_ASSIGN_OR_RAISE(auto parts, MakeParts(data, spec, budget, pool));
  return Assemble(spec, parts, executor, std::move(order), budget);
}

// Probe rows: one array per key, and a selection (nullptr: every row).
struct Probe {
  std::vector<std::shared_ptr<arrow::Array>> keys;
  std::shared_ptr<arrow::BooleanArray> selection;
};

// The ids of the rows of each JoinMatches.
Ids MatchIds(const JoinTable& table, std::span<const JoinMatches> matches) {
  const int id_column = table.spec().schema()->num_fields() - 1;
  Ids out;
  out.reserve(matches.size());
  for (const JoinMatches& match : matches) {
    std::vector<int64_t> ids;
    ids.reserve(match.end - match.begin);
    for (std::uint32_t r = match.begin; r < match.end; ++r) {
      const JoinRowRef ref = table.rows()[r];
      ids.push_back(
          static_cast<const arrow::Int64Array&>(*table.chunks().at(ref.chunk)->column(id_column))
              .Value(ref.row));
    }
    out.push_back(std::move(ids));
  }
  return out;
}

// Find over `probe`: every probe row's matches, empty ones as {0, 0}.
std::vector<JoinMatches> FindAll(const JoinTable& table, const Probe& probe,
                                 arrow::MemoryPool* pool = arrow::default_memory_pool(),
                                 ProfileNode* profile = nullptr) {
  std::vector<JoinMatches> out(static_cast<std::size_t>(probe.keys.front()->length()),
                               JoinMatches{.begin = 7, .end = 7});
  const arrow::Status found = table.Find(probe.keys, probe.selection.get(), pool, out, profile);
  EXPECT_TRUE(found.ok()) << found.ToString();
  for (const JoinMatches& match : out) {
    EXPECT_TRUE(match.begin < match.end || (match.begin == 0 && match.end == 0));
  }
  return out;
}

Ids Matches(const JoinTable& table, const Probe& probe) {
  return MatchIds(table, FindAll(table, probe));
}

bool Selected(const std::shared_ptr<arrow::BooleanArray>& selection, int64_t row) {
  return selection == nullptr || (selection->IsValid(row) && selection->Value(row));
}

// Whether a key of `keys` that compares `=` (not marked in `null_equal`) is NULL in row `row`.
bool AnyNull(std::span<const std::shared_ptr<arrow::Array>> keys, int64_t row,
             const std::vector<bool>& null_equal = {}) {
  for (std::size_t k = 0; k < keys.size(); ++k) {
    if ((k >= null_equal.size() || !null_equal[k]) && keys[k]->IsNull(row)) {
      return true;
    }
  }
  return false;
}

// The matches by nested loops with SQL's equality: a selected probe row whose keys are not NULL
// matches every selected build row whose keys are not NULL and equal its keys, in part, batch and
// row order. A key `null_equal` marks compares IS NOT DISTINCT FROM instead, a NULL equal to a NULL
// (Arrow's RangeEquals already says so).
Ids Reference(const BuildData& data, const Probe& probe, const std::vector<bool>& null_equal = {}) {
  const int64_t length = probe.keys.front()->length();
  const std::size_t num_keys = probe.keys.size();
  Ids out(static_cast<std::size_t>(length));
  for (int64_t i = 0; i < length; ++i) {
    if (!Selected(probe.selection, i) || AnyNull(probe.keys, i, null_equal)) {
      continue;
    }
    for (const std::vector<Batch>& part : data.parts()) {
      for (const Batch& batch : part) {
        const std::vector<std::shared_ptr<arrow::Array>> keys(
            batch.data->columns().begin(),
            batch.data->columns().begin() + static_cast<std::ptrdiff_t>(num_keys));
        const auto& ids =
            static_cast<const arrow::Int64Array&>(*batch.data->column(static_cast<int>(num_keys)));
        for (int64_t j = 0; j < batch.data->num_rows(); ++j) {
          if (!Selected(batch.selection, j) || AnyNull(keys, j, null_equal)) {
            continue;
          }
          bool equal = true;
          for (std::size_t k = 0; k < num_keys; ++k) {
            equal = equal && probe.keys[k]->RangeEquals(i, i + 1, j, *keys[k]);
          }
          if (equal) {
            out[static_cast<std::size_t>(i)].push_back(ids.Value(j));
          }
        }
      }
    }
  }
  return out;
}

// The rows of a table in rows() order, as (chunk, row) pairs.
std::vector<std::pair<std::uint32_t, std::uint32_t>> RowRefs(const JoinTable& table) {
  std::vector<std::pair<std::uint32_t, std::uint32_t>> out;
  out.reserve(table.rows().size());
  for (const JoinRowRef& ref : table.rows()) {
    out.emplace_back(ref.chunk, ref.row);
  }
  return out;
}

// An array of `type` (an integer, DATE or TIMESTAMP type) holding `values`.
std::shared_ptr<arrow::Array> IntegersOf(LogicalType type,
                                         const std::vector<std::optional<int64_t>>& values) {
  const auto narrowed = [&values]<class T>(T /*type*/) {
    std::vector<std::optional<T>> out;
    out.reserve(values.size());
    for (const std::optional<int64_t>& v : values) {
      out.push_back(v.has_value() ? std::optional<T>(Narrow<T>(*v)) : std::nullopt);
    }
    return out;
  };
  switch (type.id()) {
    case LogicalType::kSmallInt:
      return Int16s(narrowed(std::int16_t{}));
    case LogicalType::kInteger:
      return Int32s(narrowed(std::int32_t{}));
    case LogicalType::kUSmallInt:
      return UInt16s(narrowed(std::uint16_t{}));
    case LogicalType::kDate:
      return Dates(narrowed(std::int32_t{}));
    case LogicalType::kTimestamp:
      return Timestamps(values);
    default:
      return Int64s(values);
  }
}

// Every row's ids for a probe of `keys` (one BIGINT key, no selection).
Probe Int64Probe(const std::vector<std::optional<int64_t>>& keys,
                 std::shared_ptr<arrow::BooleanArray> selection = nullptr) {
  return Probe{.keys = {Int64s(keys)}, .selection = std::move(selection)};
}

// ---- Matches ----

// Every match of every probe row, in the build's part and row order; NULL keys and rows outside a
// selection match nothing, on both sides.
TEST_F(JoinTableTest, FindsEveryMatchInPartOrder) {
  const auto pool = MakeThreadPool();
  BuildData data({LogicalType::kBigInt});
  int64_t selected = 0;
  int64_t nulls = 0;
  for (std::size_t part = 0; part < 4; ++part) {
    for (int64_t b = 0; b < 2; ++b) {
      std::vector<std::optional<int64_t>> keys;
      std::vector<std::optional<bool>> keep;
      keys.reserve(40);
      keep.reserve(40);
      for (int64_t r = 0; r < 40; ++r) {
        const bool null = r % 7 == 3;
        keys.push_back(
            null ? std::nullopt
                 : std::optional<int64_t>(((r * 5) + (static_cast<int64_t>(part) * 3) + b) % 23));
        keep.emplace_back(r % 5 == 0);  // a selective selection: only its rows are hashed
        const bool counted = part != 2 || b != 1 || r % 5 == 0;
        selected += counted ? 1 : 0;
        nulls += counted && null ? 1 : 0;
      }
      data.Add(part, {Int64s(keys)}, part == 2 && b == 1 ? Bools(keep) : nullptr);
    }
  }
  std::vector<std::optional<int64_t>> probe_keys;
  std::vector<std::optional<bool>> probe_keep;
  probe_keys.reserve(30);
  probe_keep.reserve(30);
  for (int64_t k = -2; k < 26; ++k) {
    probe_keys.emplace_back(k);
    probe_keep.emplace_back(k != 4);
  }
  probe_keys.emplace_back(std::nullopt);
  probe_keep.emplace_back(true);
  probe_keys.emplace_back(5);
  probe_keep.emplace_back(std::nullopt);  // a NULL in a selection drops the row
  const Probe probe = Int64Probe(probe_keys, Bools(probe_keep));
  const Ids expected = Reference(data, probe);
  ASSERT_FALSE(expected[7].empty());  // key 5 has matches
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    auto table = BuildTable(data, executor);
    ASSERT_TRUE(table.ok()) << table.status().ToString();
    const Ids found = Matches(**table, probe);
    EXPECT_EQ(found, expected);
    for (const std::vector<int64_t>& ids : found) {
      EXPECT_TRUE(std::ranges::is_sorted(ids));  // part, batch and row order
    }
    EXPECT_EQ((*table)->input_rows(), selected);
    EXPECT_EQ((*table)->null_key_rows(), nulls);
    EXPECT_EQ((*table)->num_rows(), selected - nulls);
    EXPECT_FALSE((*table)->unique());
    EXPECT_TRUE((*table)->has_null());
    EXPECT_FALSE((*table)->empty());
  }
}

// Dense keys (the direct layout) and the same keys spread out (hashed) give the same matches, and
// either layout's rows() holds every inserted row once.
TEST_F(JoinTableTest, BothLayoutsAgree) {
  const auto spread = [](int64_t k) { return (k * 1000003) + 17; };
  std::vector<Ids> results;
  for (const bool hashed : {false, true}) {
    const auto key = [&](int64_t k) { return hashed ? spread(k) : k; };
    BuildData data({LogicalType::kBigInt});
    for (std::size_t part = 0; part < 3; ++part) {
      std::vector<std::optional<int64_t>> keys;
      keys.reserve(300);
      for (int64_t r = 0; r < 300; ++r) {
        const int64_t k = ((r * 7) + static_cast<int64_t>(part)) % 211;
        keys.push_back(r % 50 == 9 ? std::nullopt : std::optional<int64_t>(key(k)));
      }
      data.Add(part, {Int64s(keys)});
    }
    std::vector<std::optional<int64_t>> probe_keys;
    std::vector<std::optional<bool>> few;
    probe_keys.reserve(224);
    few.reserve(224);
    for (int64_t k = -3; k < 220; ++k) {
      probe_keys.emplace_back(key(k));
      few.emplace_back(k % 5 == 0);  // a selective probe: only its rows are hashed
    }
    probe_keys.emplace_back(std::nullopt);
    few.emplace_back(true);
    auto table = BuildTable(data, nullptr);
    ASSERT_TRUE(table.ok()) << table.status().ToString();
    EXPECT_EQ((*table)->layout(), hashed ? JoinTable::Layout::kHashed : JoinTable::Layout::kDirect);
    for (const Probe& probe : {Int64Probe(probe_keys), Int64Probe(probe_keys, Bools(few))}) {
      const Ids found = Matches(**table, probe);
      EXPECT_EQ(found, Reference(data, probe));
      results.push_back(found);
    }
    // rows() is every inserted row once.
    std::vector<JoinMatches> all(
        1, JoinMatches{.begin = 0, .end = Narrow<std::uint32_t>((*table)->num_rows())});
    std::vector<int64_t> ids = MatchIds(**table, all).front();
    std::ranges::sort(ids);
    std::vector<int64_t> inserted;
    inserted.reserve(900);
    for (int64_t id = 0; id < 900; ++id) {
      if ((id % 300) % 50 != 9) {
        inserted.push_back(id);
      }
    }
    EXPECT_EQ(ids, inserted);
  }
  ASSERT_EQ(results.size(), 4U);
  EXPECT_EQ(results[0], results[2]);
  EXPECT_EQ(results[1], results[3]);
}

// The direct layout serves a single integer key whose values span fewer than 8 times the rows --
// or, when the query can afford the index, 32 times (ADR 0026's C5a) -- whatever the type, the sign
// or the range of the keys.
TEST_F(JoinTableTest, DirectLayoutBoundaries) {
  const auto check = [](const BuildData& data, JoinTable::Layout layout, const Probe& probe) {
    auto table = BuildTable(data, nullptr);
    ASSERT_TRUE(table.ok()) << table.status().ToString();
    EXPECT_EQ((*table)->layout(), layout);
    EXPECT_EQ(Matches(**table, probe), Reference(data, probe));
  };
  // Ten rows: a span of 319 (32N - 1) is direct, 320 (32N) is hashed. The middle of that range is
  // the shape ADR 0026's C5a is about -- nine dense keys and one far away, which is what a build
  // filtered out of a dense key looks like -- so 200 (20 slots a row, past the 8 the first rule
  // allowed) has to be direct, not merely under the bound.
  for (const int64_t last : {79, 200, 319, 320}) {
    std::vector<std::optional<int64_t>> keys;
    keys.reserve(10);
    for (int64_t k = 0; k < 9; ++k) {
      keys.emplace_back(k);
    }
    keys.emplace_back(last);
    BuildData data({LogicalType::kBigInt});
    data.Add(0, {Int64s(keys)});
    std::vector<std::optional<int64_t>> probe;
    probe.reserve(static_cast<std::size_t>(last) + 4);
    for (int64_t k = -1; k <= last + 2; ++k) {
      probe.emplace_back(k);
    }
    check(data, last == 320 ? JoinTable::Layout::kHashed : JoinTable::Layout::kDirect,
          Int64Probe(probe));
  }
  // The whole BIGINT range: hashed, and the span does not overflow.
  constexpr int64_t kMin = std::numeric_limits<int64_t>::min();
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  {
    BuildData data({LogicalType::kBigInt});
    data.Add(0, {Int64s({kMin, kMax, kMax})});
    check(data, JoinTable::Layout::kHashed, Int64Probe({kMin, kMax, 0, kMin + 1, kMax - 1}));
  }
  // Negative dense keys are direct; keys below the smallest, above the largest and in a gap find
  // nothing, even at the ends of the range.
  {
    std::vector<std::optional<int64_t>> keys;
    keys.reserve(100);
    for (int64_t k = -100; k < 0; ++k) {
      if (k != -50) {
        keys.emplace_back(k);
      }
    }
    BuildData data({LogicalType::kBigInt});
    data.Add(0, {Int64s(keys)});
    check(data, JoinTable::Layout::kDirect,
          Int64Probe({-100, -1, -50, -101, 0, kMin, kMax, std::nullopt, -7}));
  }
  // The largest keys: max - min fits, and no probe wraps around to a match.
  {
    BuildData data({LogicalType::kBigInt});
    data.Add(0, {Int64s({kMax - 2, kMax, kMax - 1})});
    check(data, JoinTable::Layout::kDirect, Int64Probe({kMax, kMax - 2, kMax - 3, kMin, kMin + 1}));
  }
  // A single row.
  {
    BuildData data({LogicalType::kBigInt});
    data.Add(0, {Int64s({42})});
    check(data, JoinTable::Layout::kDirect, Int64Probe({41, 42, 43}));
  }
  // Dense keys of every direct type, with duplicates and a NULL, in two parts.
  struct Case {
    LogicalType type;
    int64_t first;
  };
  for (const Case& c : {Case{.type = LogicalType::kSmallInt, .first = -40},
                        Case{.type = LogicalType::kInteger, .first = 100000},
                        Case{.type = LogicalType::kBigInt, .first = kGiB * 1024},
                        Case{.type = LogicalType::kUSmallInt, .first = 65500},
                        Case{.type = LogicalType::kDate, .first = 9000},
                        Case{.type = LogicalType::kTimestamp, .first = -1000}}) {
    SCOPED_TRACE(plan::ToString(c.type));
    BuildData data({c.type});
    std::vector<std::optional<int64_t>> probe;
    probe.reserve(40);
    for (std::size_t part = 0; part < 2; ++part) {
      std::vector<std::optional<int64_t>> keys;
      keys.reserve(36);
      for (int64_t r = 0; r < 36; ++r) {
        keys.push_back(r == 5 ? std::nullopt : std::optional<int64_t>(c.first + ((r * 3) % 36)));
      }
      data.Add(part, {IntegersOf(c.type, keys)});
    }
    for (int64_t k = -2; k < 37; ++k) {
      if (c.type != LogicalType::kUSmallInt || c.first + k <= 65535) {
        probe.emplace_back(c.first + k);
      }
    }
    probe.emplace_back(std::nullopt);
    check(data, JoinTable::Layout::kDirect,
          Probe{.keys = {IntegersOf(c.type, probe)}, .selection = nullptr});
  }
}

// `key_span` is the slot count of the direct layout's index, from its smallest key to its largest:
// what a caller weighing a filter of this build against the keys it would reject divides its rows
// by (ADR 0029's D1). Zero where there is no index to measure -- the hashed layout and an empty
// build -- so that a caller cannot read "covers everything" out of a table that has no range.
TEST_F(JoinTableTest, KeySpanCountsTheDirectIndexSlotsAndIsZeroWithoutOne) {
  const auto span = [](const std::vector<std::optional<int64_t>>& keys) {
    BuildData data({LogicalType::kBigInt});
    data.Add(0, {Int64s(keys)});
    auto table = BuildTable(data, nullptr);
    EXPECT_TRUE(table.ok()) << table.status().ToString();
    return table.ok() ? std::pair((*table)->layout(), (*table)->key_span())
                      : std::pair(JoinTable::Layout::kHashed, int64_t{-1});
  };
  // Four keys from 0 to 3: four slots, one a key, so a filter of it rejects nothing of its range.
  EXPECT_EQ(span({0, 1, 2, 3}), std::pair(JoinTable::Layout::kDirect, int64_t{4}));
  // Four keys inside 100: still direct (a span under 32 a row) and now 100 slots for 4 rows, the
  // shape D1 reads as a filter that rejects the other 96.
  EXPECT_EQ(span({0, 9, 40, 99}), std::pair(JoinTable::Layout::kDirect, int64_t{100}));
  // One key is one slot, and negative keys measure the same: the span is a count, not a bound.
  EXPECT_EQ(span({7, 7, 7}), std::pair(JoinTable::Layout::kDirect, int64_t{1}));
  EXPECT_EQ(span({-20, -18, -11}), std::pair(JoinTable::Layout::kDirect, int64_t{10}));
  // A NULL key is in no range at all, so it widens nothing.
  EXPECT_EQ(span({0, std::nullopt, 3}), std::pair(JoinTable::Layout::kDirect, int64_t{4}));
  // Hashed: there is no index, whatever the keys would have spanned.
  EXPECT_EQ(span({0, 1, 2, 10'000}), std::pair(JoinTable::Layout::kHashed, int64_t{0}));
  // No key at all: no range to report, which a caller must not read as a span of one.
  EXPECT_EQ(span({}), std::pair(JoinTable::Layout::kHashed, int64_t{0}));
  EXPECT_EQ(span({std::nullopt, std::nullopt}), std::pair(JoinTable::Layout::kHashed, int64_t{0}));
}

TEST_F(JoinTableTest, DirectRangeUsesTheIndexWithoutRetainingKeys) {
  const auto range = [](const std::vector<std::optional<int64_t>>& values,
                        bool null_equal = false) {
    BuildData data({LogicalType::kBigInt});
    data.Add(0, {Int64s(values)});
    const auto spec =
        JoinBuildSpec::Make(data.schema(), data.keys(), false, {}, {null_equal}).ValueOrDie();
    return Assemble(spec, MakeParts(data, spec).ValueOrDie(), nullptr)
        .ValueOrDie()
        ->TryMakeDirectRange();
  };
  constexpr auto kMin = std::numeric_limits<int64_t>::min();
  constexpr auto kMax = std::numeric_limits<int64_t>::max();
  for (const int64_t low : {kMin, kMax - 2}) {
    const auto dense = range({low + 1, low, low, std::nullopt, low + 2});
    ASSERT_NE(dense, nullptr);
    EXPECT_EQ(dense->bytes(), 0);
    EXPECT_TRUE(dense->published_keys().empty());
    EXPECT_EQ(dense->dense_range(), std::pair(low, low + 2));
    EXPECT_TRUE(dense->MayHoldAKeyIn(low, low));
    EXPECT_TRUE(dense->MayHoldAKeyIn(low + 2, low + 2));
    EXPECT_FALSE(dense->MayHoldAKeyIn(0, 1));
    // The duplicate keeps the row count equal to the span despite a gap.
    const auto sparse = range({low, low, low + 2});
    ASSERT_NE(sparse, nullptr);
    EXPECT_FALSE(sparse->dense_range());
    EXPECT_TRUE(sparse->MayHoldAKeyIn(low + 1, low + 1));
    EXPECT_FALSE(sparse->MayHoldAKeyIn(0, 1));
  }
  EXPECT_EQ(range({kMin, kMax}), nullptr);
  EXPECT_EQ(range({std::nullopt}), nullptr);
  EXPECT_EQ(range({1, 2}, true), nullptr);
}

TEST_F(JoinTableTest, DirectBitmapCoversOnlyIndexedRowsAndReleasesItsReservation) {
  BuildData data({LogicalType::kInteger});
  data.Add(0, {Int32s({-64, -1, 0, 7})}, Bools({true, true, true, false}))
      .Add(1, {Int32s({0, 1, 64, std::nullopt})});
  const auto table = BuildTable(data, nullptr).ValueOrDie();
  ASSERT_EQ(table->layout(), JoinTable::Layout::kDirect);
  ASSERT_TRUE(table->has_null());
  // The span of 129 needs three words. Decline even a reservation that would fit
  // if it would put the scan under pressure.
  MemoryBudget tight(47);
  EXPECT_EQ(table->TryMakeDirectBitmap(&tight), nullptr);
  EXPECT_EQ(tight.max_memory(), 0);
  MemoryBudget budget(48);
  {
    const auto filter = table->TryMakeDirectBitmap(&budget);
    ASSERT_NE(filter, nullptr);
    EXPECT_EQ(budget.bytes_allocated(), 24);
    EXPECT_EQ(filter->bytes(), 24);
    EXPECT_EQ(filter->keys(), 5);
    EXPECT_TRUE(filter->has_exact_bitmap());
    EXPECT_FALSE(filter->prunes_parts());
    EXPECT_FALSE(filter->has_exact_keys());
    EXPECT_TRUE(filter->MayContain(0));
    for (int64_t key = -65; key <= 129; ++key) {
      EXPECT_EQ(filter->ContainsExact(key),
                (key == -64 || key == -1 || key == 0 || key == 1 || key == 64))
          << key;
    }
  }
  EXPECT_EQ(budget.bytes_allocated(), 0);
}

TEST_F(JoinTableTest, DirectBitmapRequiresSparseOrdinarySignedKeys) {
  const auto build = [](LogicalType type, const std::vector<std::optional<int64_t>>& values,
                        bool null_equal = false) {
    BuildData data({type});
    data.Add(0, {IntegersOf(type, values)});
    const auto spec =
        JoinBuildSpec::Make(data.schema(), data.keys(), false, {}, {null_equal}).ValueOrDie();
    return Assemble(spec, MakeParts(data, spec).ValueOrDie(), nullptr).ValueOrDie();
  };
  constexpr auto kMin = std::numeric_limits<int64_t>::min();
  constexpr auto kMax = std::numeric_limits<int64_t>::max();
  // Exactly eight slots per indexed row, at each end of the signed domain.
  for (const int64_t low : {kMin, kMax - 15}) {
    const auto table = build(LogicalType::kBigInt, {low, low + 15});
    const auto filter = table->TryMakeDirectBitmap(nullptr);
    ASSERT_NE(filter, nullptr);
    EXPECT_TRUE(filter->ContainsExact(low));
    EXPECT_TRUE(filter->ContainsExact(low + 15));
    EXPECT_FALSE(filter->ContainsExact(low + 1));
    EXPECT_FALSE(filter->ContainsExact(low == kMin ? kMax : kMin));
  }
  for (const auto& table :
       {build(LogicalType::kInteger, {0, 14}), build(LogicalType::kInteger, {0, 0, 15}),
        build(LogicalType::kBigInt, {0, 15}, true), build(LogicalType::kSmallInt, {0, 15}),
        build(LogicalType::kDate, {0, 15})}) {
    ASSERT_EQ(table->layout(), JoinTable::Layout::kDirect);
    EXPECT_EQ(table->TryMakeDirectBitmap(nullptr), nullptr);
  }
  EXPECT_EQ(build(LogicalType::kBigInt, {kMin, kMax})->TryMakeDirectBitmap(nullptr), nullptr);
  EXPECT_EQ(build(LogicalType::kBigInt, {std::nullopt})->TryMakeDirectBitmap(nullptr), nullptr);
}

TEST_F(JoinTableTest, DirectBitmapBoundsTheSpanIndependentlyOfKeyPublication) {
  constexpr int64_t kMaxSpan = int64_t{4} * 1024 * 1024;
  std::vector<std::optional<int64_t>> keys;
  for (int64_t key = 0; key < kMaxSpan; key += 32) {
    keys.emplace_back(key);
  }
  keys.emplace_back(kMaxSpan - 1);
  for (const int64_t last : {kMaxSpan - 1, kMaxSpan}) {
    keys.back() = last;
    BuildData data({LogicalType::kBigInt});
    data.Add(0, {Int64s(keys)});
    const auto spec = JoinBuildSpec::Make(data.schema(), data.keys()).ValueOrDie();
    const auto parts = MakeParts(data, spec).ValueOrDie();
    auto builder = JoinTableBuilder::Make(spec, 1, nullptr, 1, nullptr).ValueOrDie();
    ASSERT_TRUE(builder->Add(0, parts.front()).ok());
    ASSERT_TRUE(builder->Merged().ok());
    const auto published = builder->MakeKeyFilter(0).ValueOrDie();
    ASSERT_NE(published, nullptr);
    const auto table = builder->Finish().ValueOrDie();
    ASSERT_EQ(table->layout(), JoinTable::Layout::kDirect);
    const auto filter = table->TryMakeDirectBitmap(nullptr);
    EXPECT_TRUE(published->range_only());
    EXPECT_FALSE(published->has_exact_keys());
    EXPECT_FALSE(published->has_exact_bitmap());
    if (last == kMaxSpan) {
      EXPECT_EQ(filter, nullptr);
    } else {
      ASSERT_NE(filter, nullptr);
      EXPECT_EQ(filter->bytes(), kMaxSpan / 8);
      EXPECT_EQ(filter->keys(), table->num_rows());
      EXPECT_TRUE(filter->ContainsExact(last));
      EXPECT_FALSE(filter->ContainsExact(last - 1));
    }
  }
}

TEST_F(JoinTableTest, HashedBitmapKeepsTheRangeAndOnlyTheSelectedKeys) {
  constexpr int64_t kFirst = KeyFilter::kMaxPublishedKeys + 1;
  constexpr int64_t kRows = kFirst + 4;  // The second part contributes four rows, one a duplicate.
  constexpr int64_t kLow = -64;
  constexpr int64_t kHigh = kLow + (64 * kRows) - 1;
  std::vector<std::optional<int64_t>> keys;
  keys.reserve(kFirst);
  for (int64_t row = 0; row < kFirst; ++row) {
    keys.emplace_back(40 * row);
  }
  for (const LogicalType type : {LogicalType::kInteger, LogicalType::kBigInt}) {
    SCOPED_TRACE(plan::ToString(type));
    BuildData data({type});
    data.Add(0, {IntegersOf(type, keys)})
        .Add(1, {IntegersOf(type, {kLow, -1, 0, kHigh, 7, std::nullopt})},
             Bools({true, true, true, true, false, true}));
    MemoryBudget budget(kGiB);
    const auto spec = JoinBuildSpec::Make(data.schema(), data.keys()).ValueOrDie();
    const auto parts = MakeParts(data, spec).ValueOrDie();
    auto builder = JoinTableBuilder::Make(spec, 2, nullptr, 1, &budget).ValueOrDie();
    ASSERT_TRUE(builder->Add(0, parts[0]).ok());
    // Part 0 alone would pass the span test, but its bounds can still change.
    const auto partial = builder->MakeKeyFilter(kRows, true).ValueOrDie();
    ASSERT_NE(partial, nullptr);
    EXPECT_FALSE(partial->has_exact_bitmap());
    ASSERT_TRUE(builder->Add(1, parts[1]).ok());
    ASSERT_TRUE(builder->Merged().ok());

    const auto range = builder->MakeKeyFilter(0, true).ValueOrDie();
    ASSERT_NE(range, nullptr);
    EXPECT_TRUE(range->range_only());
    const auto before = budget.bytes_allocated();
    {
      const auto filter = builder->MakeKeyFilter(kRows, true).ValueOrDie();
      ASSERT_NE(filter, nullptr);
      ASSERT_TRUE(filter->has_exact_bitmap());
      EXPECT_FALSE(filter->range_only());
      EXPECT_FALSE(filter->has_exact_keys());
      EXPECT_EQ(filter->keys(), kRows);
      EXPECT_EQ(filter->bytes(), (kHigh - kLow + 1) / 8);
      EXPECT_EQ(budget.bytes_allocated(), before + filter->bytes());
      EXPECT_TRUE(filter->MayContain(0));  // Hash-only readers must pass through.
      EXPECT_FALSE(filter->MayHoldAKeyIn(kLow - 1, kLow - 1));
      EXPECT_TRUE(filter->MayHoldAKeyIn(kHigh, kHigh));
      EXPECT_FALSE(filter->MayHoldAKeyIn(kHigh + 1, kHigh + 1));
      for (const auto key : std::array<int64_t, 5>{kLow, -1, 0, 40 * (kFirst - 1), kHigh}) {
        EXPECT_TRUE(filter->ContainsExact(key)) << key;
      }
      for (const auto key : std::array<int64_t, 4>{kLow - 1, 7, kHigh - 1, kHigh + 1}) {
        EXPECT_FALSE(filter->ContainsExact(key)) << key;
      }
    }
    EXPECT_EQ(budget.bytes_allocated(), before);
    // The opt-out and an allocation that would cross the pressure threshold both keep Bloom.
    for (const bool allow : {false, true}) {
      MemoryReservation held;
      held.Reset(&budget);
      if (allow) {
        ASSERT_TRUE(held.Resize((kGiB / 2) - before).ok());
      }
      const auto bloom = builder->MakeKeyFilter(kRows, allow).ValueOrDie();
      ASSERT_NE(bloom, nullptr);
      EXPECT_FALSE(bloom->has_exact_bitmap());
      EXPECT_FALSE(bloom->range_only());
      EXPECT_GT(bloom->bytes(), 0);
      const auto probe = IntegersOf(type, {kLow, kHigh});
      const auto hashes = KeyHashes(arrow::compute::ExecBatch({probe}, 2)).ValueOrDie();
      for (const auto hash : hashes) {
        EXPECT_TRUE(bloom->MayContain(hash));
      }
    }
    EXPECT_EQ(budget.bytes_allocated(), before);
    EXPECT_EQ(builder->Finish().ValueOrDie()->layout(), JoinTable::Layout::kHashed);
  }
}

TEST_F(JoinTableTest, HashedBitmapRequiresOrdinaryEqualityAndABoundedSparseSpan) {
  constexpr int64_t kLow = std::numeric_limits<int64_t>::min();
  constexpr int64_t kRows = KeyFilter::kMaxPublishedKeys + 1;
  const auto check = [](int64_t rows, int64_t high, bool null_equal, bool expect_bitmap,
                        LogicalType type = LogicalType::kBigInt) {
    SCOPED_TRACE(high);
    const int64_t low = type == LogicalType::kDate ? 0 : kLow;
    std::vector<std::optional<int64_t>> keys(Narrow<std::size_t>(rows), low);
    keys.back() = high;
    BuildData data({type});
    data.Add(0, {IntegersOf(type, keys)});
    const auto spec =
        JoinBuildSpec::Make(data.schema(), data.keys(), false, {}, {null_equal}).ValueOrDie();
    const auto parts = MakeParts(data, spec).ValueOrDie();
    auto builder = JoinTableBuilder::Make(spec, 1, nullptr, 1, nullptr).ValueOrDie();
    ASSERT_TRUE(builder->Add(0, parts.front()).ok());
    ASSERT_TRUE(builder->Merged().ok());
    const auto filter = builder->MakeKeyFilter(rows, true).ValueOrDie();
    ASSERT_NE(filter, nullptr);
    ASSERT_EQ(filter->has_exact_bitmap(), expect_bitmap);
    EXPECT_EQ(filter->has_exact_keys(), rows <= KeyFilter::kMaxPublishedKeys);
    if (expect_bitmap) {
      EXPECT_TRUE(filter->ContainsExact(low));
      EXPECT_TRUE(filter->ContainsExact(high));
      EXPECT_FALSE(filter->ContainsExact(std::numeric_limits<int64_t>::max()));
    }
  };
  check(kRows, kLow + (32 * kRows) - 1, false, false);  // Can use a direct index.
  check(kRows, kLow + (32 * kRows), false, true);
  check(kRows, kLow + (64 * kRows), false, true);  // Above 64 slots, still under 4 MiB.
  constexpr int64_t kSmallSpan = int64_t{4} * 1024 * 1024 * 8;
  check(kRows, kLow + kSmallSpan - 1, false, true);
  check(kRows, kLow + kSmallSpan, false, false);
  // Above 4 MiB the original 64-slot limit still applies.
  constexpr int64_t kLarge = (kSmallSpan / 64) + 1;
  check(kLarge, kLow + (64 * kLarge) - 1, false, true);
  check(kLarge, kLow + (64 * kLarge), false, false);
  constexpr int64_t kFew = KeyFilter::kMaxPublishedKeys / 4;
  check(kFew, kLow + (1024 * kFew) - 1, false, true);
  check(kFew, kLow + (1024 * kFew), false, false);  // Too sparse even below 4 MiB.
  check(kRows, std::numeric_limits<int64_t>::max(), false, false);
  check(kRows, kLow + (40 * kRows), true, false);
  check(kRows, 40 * kRows, false, false, LogicalType::kDate);
  check(kRows - 1, kLow + (40 * kRows), false, true);  // Still publishes the keys.
}

TEST_F(JoinTableTest, SmallHashedBitmapKeepsPublishedKeysAndBudgetsBoth) {
  constexpr int32_t kRows = 8192;
  constexpr int32_t kBitmapBytes = kRows * 1024 / 8;
  constexpr int32_t kLow = -32;
  constexpr int32_t kHigh = kLow + (8 * kBitmapBytes) - 1;
  BuildData data({LogicalType::kInteger});
  data.Add(0, {Int32s(std::vector<std::optional<int32_t>>(kRows - 2, 0))})
      .Add(1, {Int32s({kHigh, kLow, -1, std::nullopt})}, Bools({true, true, false, true}));
  MemoryBudget budget(kGiB);
  const auto spec = JoinBuildSpec::Make(data.schema(), data.keys()).ValueOrDie();
  const auto parts = MakeParts(data, spec).ValueOrDie();
  auto builder = JoinTableBuilder::Make(spec, 2, nullptr, 1, &budget).ValueOrDie();
  ASSERT_TRUE(builder->Add(0, parts[0]).ok());
  ASSERT_TRUE(builder->Add(1, parts[1]).ok());
  ASSERT_TRUE(builder->Merged().ok());
  const auto before = budget.bytes_allocated();
  for (const bool tight : {false, true}) {
    // At the tight limit only the bitmap itself would fit below half the budget.
    MemoryReservation held;
    held.Reset(&budget);
    if (tight) {
      ASSERT_TRUE(held.Resize((kGiB / 2) - before - kBitmapBytes).ok());
    }
    const auto filter = builder->MakeKeyFilter(kRows, true).ValueOrDie();
    ASSERT_NE(filter, nullptr);
    EXPECT_EQ(filter->keys(), kRows);
    EXPECT_FALSE(filter->range_only());
    EXPECT_EQ(filter->published_keys().size(), 3U);
    EXPECT_FALSE(filter->MayHoldAKeyIn(kLow + 1, -1));
    EXPECT_TRUE(filter->MayHoldAKeyIn(0, 0));
    EXPECT_FALSE(budget.under_pressure());
    ASSERT_EQ(filter->has_exact_bitmap(), !tight);
    if (!tight) {
      EXPECT_GT(filter->bytes(), kBitmapBytes);
      EXPECT_TRUE(filter->ContainsExact(kLow));
      EXPECT_TRUE(filter->ContainsExact(0));
      EXPECT_TRUE(filter->ContainsExact(kHigh));
      EXPECT_FALSE(filter->ContainsExact(-1));
    }
  }
  EXPECT_EQ(budget.bytes_allocated(), before);
}

TEST_F(JoinTableTest, SmallHashedBitmapLeavesRoomForTheFinishedHashTable) {
  constexpr int64_t kMiB = int64_t{1024} * 1024;
  constexpr int64_t kRows = KeyFilter::kMaxPublishedKeys;
  constexpr int64_t kSpan = 4 * kMiB * 8;
  constexpr int64_t kFilterBytes = (4 * kMiB) + (kRows * sizeof(Int128));
  std::vector<std::optional<int64_t>> keys;
  keys.reserve(kRows);
  for (int64_t row = 0; row < kRows; ++row) {
    keys.emplace_back(row * (kSpan / kRows));
  }
  keys.back() = kSpan - 1;
  BuildData data({LogicalType::kBigInt});
  data.Add(0, {Int64s(keys)});
  const auto spec = JoinBuildSpec::Make(data.schema(), data.keys()).ValueOrDie();
  const auto check = [&](int64_t limit, bool hold_part, bool expect_bitmap) {
    SCOPED_TRACE(limit);
    SCOPED_TRACE(hold_part);
    MemoryBudget budget(limit);
    auto parts = MakeParts(data, spec, &budget).ValueOrDie();
    auto builder = JoinTableBuilder::Make(spec, 1, nullptr, 1, &budget).ValueOrDie();
    ASSERT_TRUE(builder->Add(0, parts.front()).ok());
    ASSERT_TRUE(builder->Merged().ok());
    if (!hold_part) {
      parts.clear();
    }
    ASSERT_LE(budget.bytes_allocated() + kFilterBytes, limit / 2);
    budget.ResetPeak();
    const auto filter = builder->MakeKeyFilter(kRows, true).ValueOrDie();
    ASSERT_NE(filter, nullptr);
    ASSERT_EQ(filter->has_exact_bitmap(), expect_bitmap);
    EXPECT_EQ(filter->published_keys().size(), keys.size());
    EXPECT_FALSE(filter->MayHoldAKeyIn(1, (kSpan / kRows) - 1));
    if (!expect_bitmap) {
      EXPECT_LT(budget.max_memory(), 4 * kMiB);
      EXPECT_GT(filter->bits_bytes(), 0);
      const auto probe = Int64s({0, kSpan - 1});
      const auto hashes = KeyHashes(arrow::compute::ExecBatch({probe}, 2)).ValueOrDie();
      for (const auto hash : hashes) {
        EXPECT_TRUE(filter->MayContain(hash));
      }
    } else {
      EXPECT_EQ(filter->bytes(), kFilterBytes);
      EXPECT_TRUE(filter->ContainsExact(kSpan - 1));
    }
    const auto table = builder->Finish().ValueOrDie();
    EXPECT_EQ(table->layout(), JoinTable::Layout::kHashed);
    EXPECT_FALSE(budget.under_pressure());
    if (!expect_bitmap) {
      EXPECT_GT(budget.bytes_allocated() - filter->bytes() + kFilterBytes, limit / 2);
    }
  };
  // The bitmap and pruning keys fit until Finish adds row references and the hash index.
  check(12 * kMiB, false, false);
  // With 7.25 MiB available the bitmap fits only if Finish releases the 512 KiB of hashes.
  constexpr int64_t kLimit = (14 * kMiB) + (kMiB / 2);
  check(kLimit, true, false);
  check(kLimit, false, true);
}

// Only the sparse half of the rule asks the budget (ADR 0026's C5a): an index of more than an
// eighth of the limit, or one that does not fit in what is still free, is not taken, because a
// build that would fail its budget on an index is better hashed than failed. A key dense enough for
// the first bound is laid out directly whatever the budget says. Both layouts answer the same
// probe.
TEST_F(JoinTableTest, ASparseDirectIndexNeedsTheBudgetAndADenseOneDoesNot) {
  // `rows` keys 0.. with the last at `span`, so the index is (span + 3) * 4 bytes. `held` is
  // charged to the budget before the build, as another operator's memory would be.
  const auto build = [](int64_t rows, int64_t span, int64_t limit, int64_t held = 0) {
    std::vector<std::optional<int64_t>> keys;
    keys.reserve(static_cast<std::size_t>(rows));
    for (int64_t k = 0; k < rows - 1; ++k) {
      keys.emplace_back(k);
    }
    keys.emplace_back(span);
    BuildData data({LogicalType::kBigInt});
    data.Add(0, {Int64s(keys)});
    MemoryBudget budget(limit);
    EXPECT_TRUE(budget.Reserve(held).ok());
    auto table = BuildTable(data, nullptr, {}, &budget, &budget);
    EXPECT_TRUE(table.ok()) << table.status().ToString();
    if (!table.ok()) {
      budget.Release(held);
      return JoinTable::Layout::kHashed;
    }
    const Probe probe = Int64Probe({0, span, span - 1, rows - 1, -1, std::nullopt});
    EXPECT_EQ(Matches(**table, probe), Reference(data, probe));
    const JoinTable::Layout layout = (*table)->layout();
    budget.Release(held);
    return layout;
  };
  // Ten rows spanning 200: an 812-byte index, so a limit of 6 KiB affords only 768 of it.
  EXPECT_EQ(build(10, 200, int64_t{64} * 1024), JoinTable::Layout::kDirect);
  EXPECT_EQ(build(10, 200, int64_t{6} * 1024), JoinTable::Layout::kHashed);
  EXPECT_EQ(build(10, 79, int64_t{6} * 1024), JoinTable::Layout::kDirect);  // dense: never asks
  // 1000 rows spanning 31,999: a 128,008-byte index, an eighth of a 1 MiB limit almost exactly. It
  // is taken with the limit free and not taken with 900 KiB of it already held, which a share of
  // the limit alone would not have noticed.
  EXPECT_EQ(build(1000, 31999, int64_t{1024} * 1024), JoinTable::Layout::kDirect);
  EXPECT_EQ(build(1000, 31999, int64_t{1024} * 1024, int64_t{900} * 1024),
            JoinTable::Layout::kHashed);
}

TEST_F(JoinTableTest, SparseDirectIndexMustFitWithRowsAndChunkMetadata) {
  constexpr int64_t kRows = KeyFilter::kMaxPublishedKeys + 1;
  constexpr int64_t kSpan = (kRows - 1) * 16;
  constexpr int64_t kLimit = int64_t{48} * 1024 * 1024;
  MemoryBudget budget(kLimit);
  std::vector<std::optional<int64_t>> keys;
  keys.reserve(kRows);
  for (int64_t row = 0; row < kRows; ++row) {
    keys.emplace_back(row * 16);
  }
  BuildData data({LogicalType::kBigInt});
  data.Add(0, {Int64s(keys)});
  const auto spec = JoinBuildSpec::Make(data.schema(), data.keys()).ValueOrDie();
  const auto parts = MakeParts(data, spec, &budget, &budget).ValueOrDie();
  auto builder = JoinTableBuilder::Make(spec, 1, nullptr, 1, &budget).ValueOrDie();
  ASSERT_TRUE(builder->Add(0, parts.front()).ok());
  ASSERT_TRUE(builder->Merged().ok());

  // Skipping the Bloom leaves room for the index and row references, but even
  // one chunk's metadata would put the direct table over the limit.
  constexpr int64_t kFree = ((kSpan + 3) * sizeof(std::uint32_t)) + (kRows * sizeof(JoinRowRef));
  MemoryReservation held;
  held.Reset(&budget);
  ASSERT_TRUE(held.Resize(kLimit - budget.bytes_allocated() - kFree).ok());
  const auto filter = builder->MakeKeyFilter(0).ValueOrDie();
  ASSERT_NE(filter, nullptr);
  ASSERT_TRUE(filter->range_only());
  const auto table = builder->Finish();
  ASSERT_TRUE(table.ok()) << table.status();
  EXPECT_EQ((*table)->layout(), JoinTable::Layout::kHashed);
  EXPECT_EQ(Matches(**table, Int64Probe({0, 1, kSpan})), (Ids{{0}, {}, {kRows - 1}}));
}

// Keys of the types that are always hashed and keys of two columns follow SQL's equality: equal
// bytes match ('' matches '', an embedded NUL counts), a NULL in any key column never matches.
TEST_F(JoinTableTest, KeysOfEveryTypeAndSeveralColumns) {
  const auto pool = MakeThreadPool();
  const auto check = [&pool](const BuildData& data, const Probe& probe) {
    const Ids expected = Reference(data, probe);
    ASSERT_TRUE(std::ranges::any_of(expected, [](const auto& ids) { return ids.size() > 1; }));
    for (arrow::internal::Executor* executor : Executors(pool.get())) {
      auto table = BuildTable(data, executor);
      ASSERT_TRUE(table.ok()) << table.status().ToString();
      EXPECT_EQ((*table)->layout(), JoinTable::Layout::kHashed);
      EXPECT_EQ(Matches(**table, probe), expected);
    }
  };
  {
    SCOPED_TRACE("DECIMAL(15,2)");
    BuildData data({LogicalType::Decimal(15, 2)});
    data.Add(0, {Decimals(15, 2, {"12345", "-1", "12345", std::nullopt})})
        .Add(1, {Decimals(15, 2, {"99999999999999", "0", "-1", "-99999999999999"})});
    check(data, Probe{.keys = {Decimals(15, 2,
                                        {"12345", "0", "-1", "1", std::nullopt, "99999999999999",
                                         "-99999999999999"})},
                      .selection = nullptr});
  }
  {
    SCOPED_TRACE("HUGEINT");
    const std::string big(38, '9');
    BuildData data({LogicalType::kHugeInt});
    data.Add(0, {Decimals(38, 0, {big, "-" + big, "18446744073709551616", big, std::nullopt})})
        .Add(1, {Decimals(38, 0, {"1", "18446744073709551616", "-18446744073709551616"})});
    check(data, Probe{.keys = {Decimals(38, 0,
                                        {big, "-" + big, "18446744073709551616", "1",
                                         "18446744073709551615", std::nullopt})},
                      .selection = nullptr});
  }
  {
    SCOPED_TRACE("VARCHAR");
    const std::string longer = "a string of more than sixteen bytes";
    const std::string nul_b("a\0b", 3);
    const std::string nul_c("a\0c", 3);
    BuildData data({LogicalType::kVarchar});
    data.Add(0, {Strings({"", "a", longer, nul_b, std::nullopt, "abc"})})
        .Add(1, {Strings({nul_c, "a", "", longer, std::string("a\0", 2), nul_b})});
    check(data, Probe{.keys = {Strings({"", "a", nul_b, nul_c, std::string("a\0", 2), longer,
                                        longer.substr(1), std::nullopt, "zzz"})},
                      .selection = nullptr});
  }
  {
    SCOPED_TRACE("(BIGINT, VARCHAR)");
    BuildData data({LogicalType::kBigInt, LogicalType::kVarchar});
    data.Add(0, {Int64s({1, 1, 2, std::nullopt, 1, 1}),
                 Strings({"x", "y", "x", "x", std::nullopt, "x"})})
        .Add(1, {Int64s({2, 1}), Strings({"x", ""})});
    check(data, Probe{.keys = {Int64s({1, 1, 2, std::nullopt, 1, 2, 1}),
                               Strings({"x", "y", "x", "x", std::nullopt, "y", ""})},
                      .selection = nullptr});
  }
  {
    SCOPED_TRACE("(INTEGER, DATE)");
    BuildData data({LogicalType::kInteger, LogicalType::kDate});
    data.Add(0, {Int32s({7, 7, 8, 7, std::nullopt}), Dates({100, 101, 100, 100, 100})})
        .Add(1, {Int32s({7, 8}), Dates({std::nullopt, 100})});
    check(data, Probe{.keys = {Int32s({7, 7, 8, 8, std::nullopt, 7}),
                               Dates({100, 101, 100, 101, 100, std::nullopt})},
                      .selection = nullptr});
  }
}

TEST_F(JoinTableTest, PackedIntegerPairsKeepSignedEndpointsAndDuplicateOrder) {
  constexpr int64_t kMin = std::numeric_limits<int32_t>::min();
  constexpr int64_t kMax = std::numeric_limits<int32_t>::max();
  BuildData data({LogicalType::kBigInt, LogicalType::kBigInt});
  data.Add(0, {Int64s({kMin, kMax, -1, 0}), Int64s({kMax, kMin, -1, 0})})
      .Add(1, {Int64s({kMin, std::nullopt}), Int64s({kMax, 0})});
  const auto table = BuildTable(data, nullptr, {1, 0});
  ASSERT_TRUE(table.ok()) << table.status();
  EXPECT_TRUE((*table)->packed_integer_pair());
  EXPECT_FALSE((*table)->unique());
  // The two out-of-range probes have the same low bits as (kMin, kMax).
  const Probe probe{.keys = {Int64s({kMin, kMax, -1, 0, kMax + 1, kMin, std::nullopt}),
                             Int64s({kMax, kMin, -1, 0, kMax, kMin - 1, 0})},
                    .selection = nullptr};
  EXPECT_EQ(Matches(**table, probe), (Ids{{0, 4}, {1}, {2}, {3}, {}, {}, {}}));
  // These wide values route to the same bucket as (0, 0) and would alias it
  // if either half were truncated. Probe sliced columns under a sparse mask.
  constexpr int64_t kHigh = std::uint64_t{1} << 34U;
  constexpr int64_t kLow = std::uint64_t{1} << 35U;
  const Probe sparse{.keys = {Int64s({1, 0, 0, 0, kHigh, 0, 0, 0, 0, 0, 0, 0, 0})->Slice(1),
                              Int64s({1, 0, 0, 0, 0, 0, 0, 0, kLow, 0, 0, 0, 0})->Slice(1)},
                     .selection = Bools({false, false, false, true, false, false, false, true,
                                         false, false, false, true})};
  Ids expected(12);
  expected.back() = {3};
  EXPECT_EQ(Matches(**table, sparse), expected);
}

TEST_F(JoinTableTest, PackedIntegerPairsRequireNarrowBuildValuesAndOrdinaryEquality) {
  constexpr int64_t kWide = std::uint64_t{1} << 32U;
  BuildData data({LogicalType::kInteger, LogicalType::kBigInt});
  data.Add(0, {Int32s({7, 7}), Int64s({0, std::nullopt})});
  const Probe probe{.keys = {Int32s({7, 7, 7}), Int64s({0, kWide, std::nullopt})},
                    .selection = nullptr};
  for (const bool null_equal : {false, true}) {
    const auto spec =
        JoinBuildSpec::Make(data.schema(), data.keys(), false, {}, {false, null_equal});
    ASSERT_TRUE(spec.ok()) << spec.status();
    const auto parts = MakeParts(data, *spec);
    ASSERT_TRUE(parts.ok()) << parts.status();
    const auto table = Assemble(*spec, *parts, nullptr);
    ASSERT_TRUE(table.ok()) << table.status();
    EXPECT_EQ((*table)->packed_integer_pair(), !null_equal);
    EXPECT_EQ(Matches(**table, probe), Reference(data, probe, {false, null_equal}));
  }
  // The last part adds a distinct key that would alias (7, 0) after truncation.
  data.Add(1, {Int32s({7}), Int64s({kWide})});
  const auto wide = BuildTable(data, nullptr);
  ASSERT_TRUE(wide.ok()) << wide.status();
  EXPECT_FALSE((*wide)->packed_integer_pair());
  EXPECT_EQ(Matches(**wide, probe), (Ids{{0}, {2}, {}}));
}

TEST_F(JoinTableTest, GroupedDatesNeedTheWholeKey) {
  BuildData data({LogicalType::kBigInt, LogicalType::kDate});
  data.Add(0, {Int64s({1, 1, 2}), Dates({7, 8, 8})});
  plan::GroupAggregateNode group{.keys = data.keys()};
  const plan::LogicalNode pair = group;
  const auto spec = JoinBuildSpec::Make(data.schema(), data.keys(), false, {}, {}, &pair);
  ASSERT_TRUE(spec.ok()) << spec.status();
  ASSERT_TRUE((*spec)->proven_unique());
  const auto parts = MakeParts(data, *spec);
  ASSERT_TRUE(parts.ok()) << parts.status();
  const auto table = Assemble(*spec, *parts, nullptr);
  ASSERT_TRUE(table.ok()) << table.status();
  const Probe probe{.keys = {Int64s({2, 1, 1, 2}), Dates({8, 7, 8, 7})}, .selection = nullptr};
  EXPECT_EQ(Matches(**table, probe), (Ids{{2}, {0}, {1}, {}}));

  group.keys.push_back(Column(2, "id", LogicalType::kBigInt));
  const plan::LogicalNode triple = group;
  const auto partial = JoinBuildSpec::Make(data.schema(), data.keys(), false, {}, {}, &triple);
  ASSERT_TRUE(partial.ok()) << partial.status();
  EXPECT_FALSE((*partial)->proven_unique());
}

TEST_F(JoinTableTest, ProvenUniquePairsKeepEveryRowAndFeedTheCompositeFilter) {
  // Both columns repeat, but every pair is unique. Check row references across
  // partitions and chunks, including buckets with several different keys.
  BuildData data({LogicalType::kInteger, LogicalType::kInteger});
  constexpr std::size_t kRows = 4096;
  std::vector<std::optional<int32_t>> first(kRows);
  std::vector<std::optional<int32_t>> second(kRows);
  Ids expected(kRows);
  for (std::size_t i = 0; i < kRows; ++i) {
    first[i] = Narrow<int32_t>(i % 64);
    second[i] = Narrow<int32_t>(i / 64);
    expected[i] = {Narrow<int64_t>(i)};
  }
  const Probe all{.keys = {Int32s(first), Int32s(second)}, .selection = nullptr};
  constexpr int64_t kSplit = 1511;
  data.Add(0, {all.keys[0]->Slice(0, kSplit), all.keys[1]->Slice(0, kSplit)})
      .Add(1, {all.keys[0]->Slice(kSplit), all.keys[1]->Slice(kSplit)});
  // Space hits by a prime stride so they do not line up with the filter's samples.
  Ids sparse_expected(first.size());
  for (std::size_t i = 0; i < first.size(); ++i) {
    if (i % 17 != 0) {
      first[i] = -1;
    } else {
      sparse_expected[i] = expected[i];
    }
  }
  const Probe sparse{.keys = {Int32s(first), all.keys[1]}, .selection = nullptr};
  const plan::LogicalNode group = plan::GroupAggregateNode{.keys = data.keys()};
  MemoryBudget budget(std::nullopt);
  int64_t general_bytes = 0;
  for (bool proven : {false, true}) {
    ASSERT_EQ(budget.bytes_allocated(), 0);
    const auto spec =
        JoinBuildSpec::Make(data.schema(), data.keys(), false, {}, {}, proven ? &group : nullptr);
    ASSERT_TRUE(spec.ok()) << spec.status();
    ASSERT_EQ((*spec)->proven_unique(), proven);
    const auto parts = MakeParts(data, *spec, &budget);
    ASSERT_TRUE(parts.ok()) << parts.status();
    std::atomic<bool> used = false;
    const auto table = Assemble(*spec, *parts, nullptr, {1, 0}, &budget, &used);
    ASSERT_TRUE(table.ok()) << table.status();
    EXPECT_TRUE(used.load());
    EXPECT_TRUE((*table)->packed_integer_pair());
    EXPECT_TRUE((*table)->unique());
    EXPECT_EQ(Matches(**table, all), expected);
    if (!proven) {
      general_bytes = budget.bytes_allocated();
      continue;
    }
    EXPECT_LT(budget.bytes_allocated(), general_bytes);
    ProfileNode profile(true);
    EXPECT_EQ(MatchIds(**table, FindAll(**table, sparse, arrow::default_memory_pool(), &profile)),
              sparse_expected);
    testing::ExpectRuntimeChoice(profile, "composite_filter", "selective",
                                 plan::TraceOutcome::kApplied, {{"min_samples", 8}});
  }
  EXPECT_EQ(budget.bytes_allocated(), 0);
}

TEST_F(JoinTableTest, CompositeFilterInsertsEachHeavilyRepeatedPairOnce) {
  for (const bool packed : {true, false}) {
    SCOPED_TRACE(packed);
    // One pair spans both chunks. The last pair starts in the second chunk and
    // forces the ordinary hash layout when its second key exceeds int32.
    const int64_t last = packed ? 1 : 4'294'967'296;
    std::vector<std::optional<int32_t>> first(128, 7);
    std::vector<std::optional<int64_t>> second(128, -1);
    auto other = second;
    for (std::size_t i = 1; i < first.size(); i += 2) {
      first[i] = 9;
      second[i] = 0;
      other[i] = last;
    }
    BuildData data({LogicalType::kInteger, LogicalType::kBigInt});
    data.Add(0, {Int32s(first), Int64s(second)}).Add(1, {Int32s(first), Int64s(other)});
    const auto spec = JoinBuildSpec::Make(data.schema(), data.keys());
    ASSERT_TRUE(spec.ok()) << spec.status();
    const auto parts = MakeParts(data, *spec);
    ASSERT_TRUE(parts.ok()) << parts.status();
    std::atomic<bool> used = false;
    ProfileNode profile(true);
    const auto table = Assemble(*spec, *parts, nullptr, {1, 0}, nullptr, &used, &profile);
    ASSERT_TRUE(table.ok()) << table.status();
    ASSERT_TRUE(used.load());
    EXPECT_EQ((*table)->packed_integer_pair(), packed);
    testing::ExpectRuntimeChoice(profile, "composite_filter", "speculative_build",
                                 plan::TraceOutcome::kApplied, {{"rows", 256}, {"insertions", 3}});

    // Probe all three pairs among enough misses to activate the filter.
    std::ranges::fill(std::span(first).subspan(3), -1);
    first[2] = 9;
    second[2] = last;
    const Probe probe{.keys = {Int32s(first), Int64s(second)}, .selection = nullptr};
    EXPECT_EQ(MatchIds(**table, FindAll(**table, probe, arrow::default_memory_pool(), &profile)),
              Reference(data, probe));
    testing::ExpectRuntimeChoice(profile, "composite_filter", "selective",
                                 plan::TraceOutcome::kApplied);
  }
}

TEST_F(JoinTableTest, CompositeFilterKeepsDuplicateMatchesAndRespectsSelection) {
  BuildData data({LogicalType::kInteger, LogicalType::kInteger});
  data.Add(0, {Int32s({1, 1, 2, std::nullopt}), Int32s({2, 2, 1, 2})});
  const auto spec = JoinBuildSpec::Make(data.schema(), data.keys(), false, {}, {true, false});
  ASSERT_TRUE(spec.ok()) << spec.status();
  const auto parts = MakeParts(data, *spec);
  ASSERT_TRUE(parts.ok()) << parts.status();
  std::atomic<bool> used = false;
  const auto table = Assemble(*spec, *parts, nullptr, {}, nullptr, &used);
  ASSERT_TRUE(table.ok()) << table.status();
  ASSERT_TRUE(used.load());
  constexpr std::size_t kRows = 256;
  std::vector<std::optional<int32_t>> first(kRows, 1);
  std::vector<std::optional<int32_t>> second(kRows, 1);
  std::vector<std::optional<bool>> selected(kRows, true);
  second[100] = 2;  // A match after the sampled misses.
  second[101] = 2;
  selected[101] = false;
  first[102] = std::nullopt;
  second[102] = std::nullopt;
  first[103] = 2;
  first[104] = std::nullopt;
  second[104] = 2;
  Ids expected(kRows);
  expected[100] = {0, 1};
  expected[103] = {2};
  expected[104] = {3};
  const Probe probe{.keys = {Int32s(first), Int32s(second)}, .selection = Bools(selected)};
  ProfileNode profile(true);
  EXPECT_EQ(MatchIds(**table, FindAll(**table, probe, arrow::default_memory_pool(), &profile)),
            expected);
  const auto metrics = profile.metrics();
  const auto rejected =
      std::ranges::find(metrics, "composite_filter_rejected", &ProfileMetric::name);
  ASSERT_NE(rejected, metrics.end());
  EXPECT_GT(rejected->value, 0);
  testing::ExpectRuntimeChoice(profile, "composite_filter", "selective",
                               plan::TraceOutcome::kApplied, {{"min_samples", 8}});

  const auto bypassed = [&](const Probe& input, const Ids& matches) {
    ProfileNode skipped(true);
    EXPECT_EQ(MatchIds(**table, FindAll(**table, input, arrow::default_memory_pool(), &skipped)),
              matches);
    const auto counts = skipped.metrics();
    ASSERT_EQ(counts.size(), 1U);
    EXPECT_EQ(counts.front().name, "composite_filter_bypassed_batches");
    EXPECT_EQ(counts.front().value, 1);
    if (input.selection == nullptr) {
      testing::ExpectRuntimeChoice(skipped, "composite_filter", "low_rejection",
                                   plan::TraceOutcome::kRejected, {{"min_rejected", 24}});
    }
  };
  bypassed({.keys = {Int32s(std::vector<std::optional<int32_t>>(kRows, 1)),
                     Int32s(std::vector<std::optional<int32_t>>(kRows, 2))},
            .selection = nullptr},
           Ids(kRows, {0, 1}));
  // A leading block of misses does not make the rest of the batch worth filtering.
  constexpr std::size_t kLeadingMisses = 32;
  std::vector<std::optional<int32_t>> clustered(kRows, 2);
  std::ranges::fill(std::span(clustered).first(kLeadingMisses), 1);
  Ids clustered_expected(kRows, {0, 1});
  std::ranges::fill(std::span(clustered_expected).first(kLeadingMisses), std::vector<int64_t>{});
  bypassed({.keys = {Int32s(std::vector<std::optional<int32_t>>(kRows, 1)), Int32s(clustered)},
            .selection = nullptr},
           clustered_expected);
  std::ranges::fill(selected, false);
  selected[100] = true;
  expected[103].clear();
  expected[104].clear();
  bypassed({.keys = probe.keys, .selection = Bools(selected)}, expected);

  constexpr std::size_t kSparseRows = 1'024;
  constexpr std::size_t kSelectedStride = 5;
  std::vector<std::optional<bool>> sparse_selection(kSparseRows, false);
  for (std::size_t row = 0; row < kSparseRows; row += kSelectedStride) {
    sparse_selection[row] = true;
  }
  std::vector<std::optional<int32_t>> sparse_second(kSparseRows, 1);
  sparse_second[100] = 2;
  const Probe sparse{
      .keys = {Int32s(std::vector<std::optional<int32_t>>(kSparseRows, 1)), Int32s(sparse_second)},
      .selection = Bools(sparse_selection)};
  Ids sparse_expected(kSparseRows);
  sparse_expected[100] = {0, 1};
  ProfileNode compact;
  EXPECT_EQ(MatchIds(**table, FindAll(**table, sparse, arrow::default_memory_pool(), &compact)),
            sparse_expected);
  const auto compact_metrics = compact.metrics();
  const auto tested =
      std::ranges::find(compact_metrics, "composite_filter_tested", &ProfileMetric::name);
  ASSERT_NE(tested, compact_metrics.end());
  EXPECT_EQ(tested->value, 205);

  const auto retry = Assemble(*spec, *parts, nullptr);
  ASSERT_TRUE(retry.ok()) << retry.status();
  ProfileNode disabled;
  EXPECT_EQ(MatchIds(**retry, FindAll(**retry, probe, arrow::default_memory_pool(), &disabled)),
            Matches(**table, probe));
  EXPECT_TRUE(disabled.metrics().empty());
}

// Every row of a key's range holds the probe row's key in every key column, byte for byte and never
// NULL. A semi or anti join with alike candidates relies on it (ADR 0022's E2c): one pair stands
// for the others. Over the direct layout (dense integers), the hashed one (sparse integers) and
// every key type, several columns too.
TEST_F(JoinTableTest, TheRowsOfAKeyHoldItsProbeKeyBytes) {
  const auto pool = MakeThreadPool();
  const auto check = [&pool](const BuildData& data, const Probe& probe, JoinTable::Layout layout) {
    for (arrow::internal::Executor* executor : Executors(pool.get())) {
      auto table = BuildTable(data, executor);
      ASSERT_TRUE(table.ok()) << table.status().ToString();
      EXPECT_EQ((*table)->layout(), layout);
      const std::vector<JoinMatches> matches = FindAll(**table, probe);
      int64_t checked = 0;
      for (std::size_t i = 0; i < matches.size(); ++i) {
        const auto row = static_cast<int64_t>(i);
        for (std::uint32_t at = matches[i].begin; at < matches[i].end; ++at) {
          const JoinRowRef ref = (*table)->rows()[at];
          const arrow::RecordBatch& chunk = *(*table)->chunks().at(ref.chunk);
          for (std::size_t k = 0; k < probe.keys.size(); ++k) {
            const arrow::Array& column = *chunk.column(static_cast<int>(k));
            EXPECT_TRUE(column.IsValid(ref.row)) << "probe row " << i << ", key " << k;
            EXPECT_TRUE(probe.keys[k]->RangeEquals(row, row + 1, ref.row, column))
                << "probe row " << i << ", key " << k;
          }
          ++checked;
        }
      }
      EXPECT_GT(checked, 0);
    }
  };
  for (const LogicalType type :
       {LogicalType::kSmallInt, LogicalType::kInteger, LogicalType::kBigInt,
        LogicalType::kUSmallInt, LogicalType::kDate, LogicalType::kTimestamp}) {
    SCOPED_TRACE("dense " + plan::ToString(type));
    BuildData data({type});
    data.Add(0, {IntegersOf(type, {1, 1, 2, std::nullopt, 3})})
        .Add(1, {IntegersOf(type, {2, 1, 4})});
    check(data,
          Probe{.keys = {IntegersOf(type, {1, 2, 3, 4, 5, std::nullopt})}, .selection = nullptr},
          JoinTable::Layout::kDirect);
  }
  {
    SCOPED_TRACE("sparse BIGINT");
    BuildData data({LogicalType::kBigInt});
    data.Add(0, {Int64s({1, 1'000'000'000'000, 1, std::nullopt})})
        .Add(1, {Int64s({-7'000'000'000'000, 1'000'000'000'000})});
    check(data,
          Probe{.keys = {Int64s({1, 1'000'000'000'000, -7'000'000'000'000, 2})},
                .selection = nullptr},
          JoinTable::Layout::kHashed);
  }
  for (const LogicalType type : {LogicalType::Decimal(15, 2), LogicalType::Decimal(30, 2),
                                 LogicalType(LogicalType::kHugeInt)}) {
    SCOPED_TRACE(plan::ToString(type));
    BuildData data({type});
    data.Add(0, {Decimals(type, {"12345", "-1", "12345", std::nullopt})})
        .Add(1, {Decimals(type, {"0", "-1", "12345"})});
    check(data, Probe{.keys = {Decimals(type, {"12345", "-1", "0", "1"})}, .selection = nullptr},
          JoinTable::Layout::kHashed);
  }
  {
    SCOPED_TRACE("VARCHAR");
    const std::string longer = "a string of more than sixteen bytes";
    const std::string nul_b("a\0b", 3);
    BuildData data({LogicalType::kVarchar});
    data.Add(0, {Strings({"", "a", longer, nul_b, std::nullopt, nul_b})})
        .Add(1, {Strings({"a", "", longer, std::string("a\0", 2)})});
    check(data,
          Probe{.keys = {Strings({"", "a", nul_b, std::string("a\0", 2), longer, "zzz"})},
                .selection = nullptr},
          JoinTable::Layout::kHashed);
  }
  {
    SCOPED_TRACE("(BIGINT, VARCHAR) and (INTEGER, DATE)");
    BuildData text({LogicalType::kBigInt, LogicalType::kVarchar});
    text.Add(0, {Int64s({1, 1, 2, 1}), Strings({"x", "y", "x", "x"})})
        .Add(1, {Int64s({2, 1}), Strings({"x", "x"})});
    check(text, Probe{.keys = {Int64s({1, 1, 2}), Strings({"x", "y", "x"})}, .selection = nullptr},
          JoinTable::Layout::kHashed);
    BuildData dated({LogicalType::kInteger, LogicalType::kDate});
    dated.Add(0, {Int32s({7, 7, 8, 7}), Dates({100, 101, 100, 100})})
        .Add(1, {Int32s({7, 8}), Dates({100, 100})});
    check(dated, Probe{.keys = {Int32s({7, 7, 8}), Dates({100, 101, 100})}, .selection = nullptr},
          JoinTable::Layout::kHashed);
  }
}

// Build and probe batches sliced from larger ones: keys, ids and selections at an offset.
TEST_F(JoinTableTest, SlicedBatches) {
  constexpr int64_t kSlice = 3;
  // Keeps one row in `every` (with 5, few enough that only those rows are hashed).
  const auto selection = [](int64_t length, int64_t every) {
    std::vector<std::optional<bool>> keep;
    keep.reserve(static_cast<std::size_t>(length));
    for (int64_t i = 0; i < length; ++i) {
      keep.emplace_back(i % every == 0);
    }
    return Bools(keep);
  };
  const auto sliced = [](const std::shared_ptr<arrow::Array>& array) {
    return array->Slice(kSlice, array->length() - (2 * kSlice));
  };
  const auto sliced_selection = [&](int64_t length, int64_t every) {
    return std::static_pointer_cast<arrow::BooleanArray>(sliced(selection(length, every)));
  };
  const auto check = [&](const BuildData& data,
                         const std::vector<std::shared_ptr<arrow::Array>>& keys,
                         JoinTable::Layout layout) {
    auto table = BuildTable(data, nullptr);
    ASSERT_TRUE(table.ok()) << table.status().ToString();
    EXPECT_EQ((*table)->layout(), layout);
    std::vector<std::shared_ptr<arrow::Array>> probe_keys;
    probe_keys.reserve(keys.size());
    for (const auto& key : keys) {
      probe_keys.push_back(sliced(key));
    }
    const int64_t length = keys.front()->length();
    for (const Probe& probe :
         {Probe{.keys = probe_keys, .selection = nullptr},
          Probe{.keys = probe_keys, .selection = sliced_selection(length, 2)},
          Probe{.keys = probe_keys, .selection = sliced_selection(length, 5)}}) {
      const Ids expected = Reference(data, probe);
      ASSERT_TRUE(std::ranges::any_of(expected, [](const auto& ids) { return !ids.empty(); }));
      EXPECT_EQ(Matches(**table, probe), expected);
    }
  };
  std::vector<std::optional<int64_t>> ints;
  std::vector<std::optional<int64_t>> sparse;
  std::vector<std::optional<std::string>> decimals;
  std::vector<std::optional<std::string>> strings;
  ints.reserve(26);
  sparse.reserve(26);
  decimals.reserve(26);
  strings.reserve(26);
  for (int64_t i = 0; i < 26; ++i) {
    const int64_t k = (i * 7) % 13;
    ints.push_back(i == 4 ? std::nullopt : std::optional<int64_t>(k));
    sparse.emplace_back((k * 1000003) - 5);
    decimals.emplace_back(std::to_string((k * 100) - 7));
    strings.emplace_back(k % 2 == 0 ? "short " + std::to_string(k)
                                    : "a key of more than sixteen bytes " + std::to_string(k));
  }
  const auto every = [&](std::size_t part, BuildData& data, auto make_keys) {
    data.Add(part, make_keys(), part == 0 ? selection(26, 2) : selection(26, 5), kSlice);
  };
  {
    SCOPED_TRACE("hashed BIGINT");
    BuildData data({LogicalType::kBigInt});
    for (std::size_t part = 0; part < 2; ++part) {
      every(part, data, [&] { return std::vector{Int64s(sparse)}; });
    }
    check(data, {Int64s(sparse)}, JoinTable::Layout::kHashed);
  }
  {
    SCOPED_TRACE("direct INTEGER");
    BuildData data({LogicalType::kInteger});
    for (std::size_t part = 0; part < 2; ++part) {
      every(part, data, [&] { return std::vector{IntegersOf(LogicalType::kInteger, ints)}; });
    }
    check(data, {IntegersOf(LogicalType::kInteger, ints)}, JoinTable::Layout::kDirect);
  }
  {
    SCOPED_TRACE("DECIMAL(15,2)");
    BuildData data({LogicalType::Decimal(15, 2)});
    for (std::size_t part = 0; part < 2; ++part) {
      every(part, data, [&] { return std::vector{Decimals(15, 2, decimals)}; });
    }
    check(data, {Decimals(15, 2, decimals)}, JoinTable::Layout::kHashed);
  }
  {
    SCOPED_TRACE("VARCHAR");
    BuildData data({LogicalType::kVarchar});
    for (std::size_t part = 0; part < 2; ++part) {
      every(part, data, [&] { return std::vector{Strings(strings)}; });
    }
    check(data, {Strings(strings)}, JoinTable::Layout::kHashed);
  }
  {
    SCOPED_TRACE("(BIGINT, VARCHAR)");
    BuildData data({LogicalType::kBigInt, LogicalType::kVarchar});
    for (std::size_t part = 0; part < 2; ++part) {
      every(part, data, [&] { return std::vector{Int64s(ints), Strings(strings)}; });
    }
    check(data, {Int64s(ints), Strings(strings)}, JoinTable::Layout::kHashed);
  }
}

// Keys whose hashes share a partition and a bucket: each key's rows end up together and in their
// order, whether they came together or interleaved with another key's.
TEST_F(JoinTableTest, KeysSharingABucketStayTogether) {
  // `count` VARCHAR keys whose hashes (KeyHashes) have the same partition (the low 6 bits) and the
  // same bucket in a partition of `rows` rows (the bits above them, modulo bit_ceil(rows)).
  const auto colliding = [](std::size_t count, std::uint64_t rows) {
    std::vector<std::optional<std::string>> candidates;
    candidates.reserve(4096);
    for (int i = 0; i < 4096; ++i) {
      candidates.emplace_back("key " + std::to_string(i));
    }
    const auto hashes = KeyHashes(
        arrow::compute::ExecBatch({Strings(candidates)}, static_cast<int64_t>(candidates.size())));
    EXPECT_TRUE(hashes.ok());
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::vector<std::string>> cells;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
      const std::uint64_t hash = (*hashes)[i];
      auto& cell = cells[{hash % kJoinPartitions, (hash >> 6U) & (std::bit_ceil(rows) - 1)}];
      cell.push_back(candidates[i].value_or(""));
      if (cell.size() == count) {
        return cell;
      }
    }
    return std::vector<std::string>{};
  };
  {
    // a, b, a, c, b: not together, sorted by key (first seen first) without reordering a key's
    // rows; on every memory limit up to the one the build fits, OutOfMemory first.
    const std::vector<std::string> keys = colliding(3, 5);
    ASSERT_EQ(keys.size(), 3U);
    BuildData data({LogicalType::kVarchar});
    data.Add(0, {Strings({keys[0], keys[1], keys[0], keys[2], keys[1]})});
    const Probe probe{.keys = {Strings({keys[0], keys[1], keys[2], "other"})},
                      .selection = nullptr};
    for (int64_t limit = 0;; limit += 16) {
      MemoryBudget budget(limit);
      bool built = false;
      {
        auto table = BuildTable(data, nullptr, {}, &budget, &budget);
        if (table.ok()) {
          built = true;
          EXPECT_FALSE((*table)->unique());
          EXPECT_EQ(Matches(**table, probe), (Ids{{0, 2}, {1, 4}, {3}, {}}));
        } else {
          EXPECT_TRUE(table.status().IsOutOfMemory()) << table.status().ToString();
        }
      }
      EXPECT_EQ(budget.bytes_allocated(), 0);
      if (built) {
        break;
      }
      ASSERT_LT(limit, 1024 * 1024);
    }
  }
  {
    // a, a, b: together already.
    const std::vector<std::string> keys = colliding(3, 3);
    ASSERT_EQ(keys.size(), 3U);
    BuildData data({LogicalType::kVarchar});
    data.Add(0, {Strings({keys[0], keys[0], keys[1]})});
    auto table = BuildTable(data, nullptr);
    ASSERT_TRUE(table.ok()) << table.status().ToString();
    EXPECT_FALSE((*table)->unique());
    EXPECT_EQ(Matches(**table,
                      Probe{.keys = {Strings({keys[1], keys[0], keys[2]})}, .selection = nullptr}),
              (Ids{{2}, {0, 1}, {}}));
  }
  {
    // a, b: distinct keys in one bucket.
    const std::vector<std::string> keys = colliding(2, 2);
    ASSERT_EQ(keys.size(), 2U);
    BuildData data({LogicalType::kVarchar});
    data.Add(0, {Strings({keys[0], keys[1]})});
    auto table = BuildTable(data, nullptr);
    ASSERT_TRUE(table.ok()) << table.status().ToString();
    EXPECT_TRUE((*table)->unique());
    EXPECT_EQ(Matches(**table, Probe{.keys = {Strings({keys[1], keys[0]})}, .selection = nullptr}),
              (Ids{{1}, {0}}));
  }
}

// ---- Flags ----

// unique() looks at the inserted keys only: NULL keys are not inserted. On the pool the partitions,
// built in parallel, combine their flags into the same answer.
TEST_F(JoinTableTest, UniquenessIgnoresNullKeys) {
  const auto pool = MakeThreadPool();
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "serial" : "pool");
    for (const int64_t step : {1, 1000003}) {  // direct, then hashed
      SCOPED_TRACE(step);
      const JoinTable::Layout layout =
          step == 1 ? JoinTable::Layout::kDirect : JoinTable::Layout::kHashed;
      BuildData unique({LogicalType::kBigInt});
      unique.Add(0, {Int64s({0, std::nullopt, step, std::nullopt})}).Add(1, {Int64s({2 * step})});
      auto table = BuildTable(unique, executor);
      ASSERT_TRUE(table.ok()) << table.status().ToString();
      EXPECT_TRUE((*table)->unique());
      EXPECT_TRUE((*table)->has_null());
      EXPECT_EQ((*table)->null_key_rows(), 2);
      EXPECT_EQ((*table)->num_rows(), 3);
      EXPECT_EQ((*table)->layout(), layout);

      BuildData repeated({LogicalType::kBigInt});
      repeated.Add(0, {Int64s({0, std::nullopt, step})}).Add(1, {Int64s({step})});
      table = BuildTable(repeated, executor);
      ASSERT_TRUE(table.ok()) << table.status().ToString();
      EXPECT_FALSE((*table)->unique());
      EXPECT_TRUE((*table)->has_null());
      EXPECT_EQ((*table)->layout(), layout);
    }
  }
}

// A build without selected rows is empty; one with only NULL keys is not empty but has no rows.
TEST_F(JoinTableTest, FlagsForEmptyAndNullOnlyBuilds) {
  const Probe probe = Int64Probe({1, std::nullopt, 2});
  const auto expect_no_match = [&probe](const JoinTable& table) {
    for (const JoinMatches& match : FindAll(table, probe)) {
      EXPECT_EQ(match.begin, 0U);
      EXPECT_EQ(match.end, 0U);
    }
  };
  {
    BuildData none({LogicalType::kBigInt});
    none.Add(0, {Int64s({1, std::nullopt, 2})}, Bools({false, false, false}));
    for (const bool parts : {true, false}) {
      auto spec = JoinBuildSpec::Make(none.schema(), none.keys());
      ASSERT_TRUE(spec.ok());
      auto table = parts ? BuildTable(none, nullptr) : Assemble(*spec, {}, nullptr);
      ASSERT_TRUE(table.ok()) << table.status().ToString();
      EXPECT_TRUE((*table)->empty());
      EXPECT_FALSE((*table)->has_null());
      EXPECT_TRUE((*table)->unique());
      EXPECT_EQ((*table)->num_rows(), 0);
      EXPECT_EQ((*table)->input_rows(), 0);
      expect_no_match(**table);
    }
  }
  {
    BuildData nulls({LogicalType::kBigInt});
    nulls.Add(0, {Int64s({std::nullopt, std::nullopt})}).Add(1, {Int64s({std::nullopt})});
    auto table = BuildTable(nulls, nullptr);
    ASSERT_TRUE(table.ok()) << table.status().ToString();
    EXPECT_FALSE((*table)->empty());
    EXPECT_TRUE((*table)->has_null());
    EXPECT_TRUE((*table)->unique());
    EXPECT_EQ((*table)->num_rows(), 0);
    EXPECT_EQ((*table)->input_rows(), 3);
    EXPECT_EQ((*table)->null_key_rows(), 3);
    EXPECT_TRUE((*table)->chunks().empty());
    expect_no_match(**table);
  }
}

// With JoinBuildSpec::keep_null_keys the build also retains the rows whose keys are NULL, for the
// join that must emit the build rows which did not match (ADR 0026's C2c). They stay out of
// everything that indexes or probes the table: a NULL key matches nothing, so nothing addresses
// them and Find never returns one. Every count and flag reads as it did without the flag.
TEST_F(JoinTableTest, ABuildMayRetainTheRowsWhoseKeysAreNull) {
  const auto pool = MakeThreadPool();
  const Probe probe = Int64Probe({1, std::nullopt, 2, 3});
  // Part 0 mixes keys and NULLs, part 1 is all NULL (the path where no row is kept at all), part 2
  // has no NULL, and part 3's selection drops one of its NULL keys and one of its keys.
  const auto data = [] {
    BuildData out({LogicalType::kBigInt});
    out.Add(0, {Int64s({1, std::nullopt, 2})})
        .Add(1, {Int64s({std::nullopt, std::nullopt})})
        .Add(2, {Int64s({3})})
        .Add(3, {Int64s({std::nullopt, 4, std::nullopt})}, Bools({true, false, false}));
    return out;
  }();
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    for (const bool keep : {false, true}) {
      SCOPED_TRACE(std::string(executor == nullptr ? "serial" : "pooled") +
                   (keep ? " keeping" : " dropping"));
      auto table = BuildTable(data, executor, {}, nullptr, arrow::default_memory_pool(), keep);
      ASSERT_TRUE(table.ok()) << table.status().ToString();
      // Selected: 3 + 2 + 1 + 1 = 7; keys 1, 2, 3; NULL keys 1 + 2 + 0 + 1 = 4.
      EXPECT_EQ((*table)->input_rows(), 7);
      EXPECT_EQ((*table)->num_rows(), 3);
      EXPECT_EQ((*table)->null_key_rows(), 4) << "counted either way";
      EXPECT_TRUE((*table)->has_null());
      EXPECT_TRUE((*table)->unique()) << "the retained rows are no key of their own";
      // The keyed rows and their chunks are the same either way: a retained row is in neither.
      EXPECT_EQ((*table)->rows().size(), 3U);
      // One chunk per part that kept a key: part 1 kept none and part 3's selection left it only a
      // NULL key, so neither of those two is a chunk however the flag is set.
      EXPECT_EQ((*table)->chunks().size(), 2U);
      // Find never reaches a retained row: keys 1, 2 and 3 match one row each, a NULL key none.
      const std::vector<JoinMatches> matches = FindAll(**table, probe);
      ASSERT_EQ(matches.size(), 4U);
      EXPECT_EQ(matches[0].end - matches[0].begin, 1U) << "key 1";
      EXPECT_EQ(matches[1].end - matches[1].begin, 0U) << "a NULL probe key matches nothing";
      EXPECT_EQ(matches[2].end - matches[2].begin, 1U) << "key 2";
      EXPECT_EQ(matches[3].end - matches[3].begin, 1U) << "key 3";
      int64_t retained = 0;
      for (const std::shared_ptr<arrow::RecordBatch>& chunk : (*table)->null_chunks()) {
        retained += chunk->num_rows();
        // Every retained row really has a NULL key: the selection decided which, not the order.
        const auto& keys = static_cast<const arrow::Int64Array&>(*chunk->column(0));
        for (int64_t row = 0; row < chunk->num_rows(); ++row) {
          EXPECT_TRUE(keys.IsNull(row)) << row;
        }
      }
      EXPECT_EQ(retained, keep ? 4 : 0);
      // Dropping is the default, so nothing that does not ask for them pays for them.
      EXPECT_EQ((*table)->null_chunks().empty(), !keep);
    }
  }
}

// The retained rows are charged to the budget, and a part that fails to take them is unchanged and
// gives every byte back. RunsOutOfMemoryCleanly cannot see this on its own: a MemoryReservation
// hands everything back in its destructor, so its scope-exit assertion holds even for a Resize that
// released too little. This watches the budget while the part is still alive.
TEST_F(JoinTableTest, RetainedNullKeysAreChargedAndGivenBackOnFailure) {
  BuildData data({LogicalType::kBigInt});
  data.Add(0, {Int64s({1, std::nullopt, 2, std::nullopt})});
  const auto spec_of = [&](bool keep) {
    auto spec = JoinBuildSpec::Make(data.schema(), data.keys(), keep);
    EXPECT_TRUE(spec.ok()) << spec.status().ToString();
    return *spec;
  };
  const Batch& batch = data.parts().front().front();

  // What a part costs without the retained rows, and with them: the flag is not free, and it is
  // charged, which is what a budget has to see.
  MemoryBudget plain(std::nullopt);
  MemoryBudget keeping(std::nullopt);
  int64_t plain_bytes = 0;
  int64_t keeping_bytes = 0;
  {
    JoinBuildPart part(spec_of(false), &plain);
    ASSERT_TRUE(part.Append(batch, &plain).ok());
    plain_bytes = plain.bytes_allocated();
  }
  {
    JoinBuildPart part(spec_of(true), &keeping);
    ASSERT_TRUE(part.Append(batch, &keeping).ok());
    keeping_bytes = keeping.bytes_allocated();
  }
  EXPECT_GT(keeping_bytes, plain_bytes) << "the retained rows are charged";
  EXPECT_EQ(plain.bytes_allocated(), 0) << "and given back with the part";
  EXPECT_EQ(keeping.bytes_allocated(), 0);

  // A limit between the two: the append fails and the part holds nothing at all. The retained rows
  // go in before the keyed ones, so a failure among those leaves a batch of the same call behind
  // unless it is dropped -- and the table a failed part builds is where that shows, since its
  // Arrow buffers are charged to the pool rather than to the reservation. Checking bytes alone
  // would not do: a vector whose capacity grew keeps it on purpose, as pieces_ always has.
  int64_t failures = 0;
  for (int64_t limit = plain_bytes; limit < keeping_bytes; limit += 8) {
    SCOPED_TRACE(limit);
    MemoryBudget tight(limit);
    const std::shared_ptr<const JoinBuildSpec> spec = spec_of(true);
    auto part = std::make_shared<JoinBuildPart>(spec, &tight);
    const arrow::Status status = part->Append(batch, &tight);
    if (status.ok()) {
      continue;  // this limit was enough after all
    }
    ++failures;
    EXPECT_TRUE(status.IsOutOfMemory()) << status.ToString();
    EXPECT_EQ(part->input_rows(), 0) << "a part that failed is unchanged";
    EXPECT_EQ(part->null_key_rows(), 0);
    EXPECT_EQ(part->num_rows(), 0);
    const std::vector<std::shared_ptr<const JoinBuildPart>> parts = {part};
    auto table = Assemble(spec, parts, nullptr);
    ASSERT_TRUE(table.ok()) << table.status().ToString();
    EXPECT_TRUE((*table)->null_chunks().empty()) << "it kept a batch of the call that failed";
    EXPECT_TRUE((*table)->chunks().empty());
    EXPECT_EQ((*table)->input_rows(), 0);
  }
  EXPECT_GT(failures, 0) << "no limit in the range failed: the test proves nothing";
}

// A keyless build (a one-row join's, or a nested loop's: ADR 0040) holds every selected row as the
// rows of one key, NULL values included, in (part, row) order: unique() only for a single row, and
// no NULL key. It has nothing to probe: Find is Invalid, and FindEvery gives each selected probe
// row every row and the others none, a build with keys being Invalid there. Keyless needs a
// schema and a `retain` of its width or none, and Make still needs keys. The same on one thread
// and on the pool.
TEST_F(JoinTableTest, KeylessBuildsHoldEveryRowAsOneKey) {
  const auto pool = MakeThreadPool();
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "serial" : "pool");
    // Ids 0 to 4; rows 2 and 4 are not selected.
    BuildData data({LogicalType::kBigInt});
    data.Add(0, {Int64s({5, std::nullopt, 7})}, Bools({true, true, false}))
        .Add(1, {Int64s({8})})
        .Add(2, {Int64s({std::nullopt})}, Bools({false}));
    auto spec = JoinBuildSpec::Keyless(data.schema());
    ASSERT_TRUE(spec.ok()) << spec.status().ToString();
    EXPECT_TRUE((*spec)->keys().empty());
    EXPECT_FALSE((*spec)->direct_candidate());
    auto parts = MakeParts(data, *spec);
    ASSERT_TRUE(parts.ok()) << parts.status().ToString();
    auto table = Assemble(*spec, *parts, executor);
    ASSERT_TRUE(table.ok()) << table.status().ToString();
    EXPECT_EQ((*table)->num_rows(), 3);
    EXPECT_EQ((*table)->input_rows(), 3);
    EXPECT_EQ((*table)->null_key_rows(), 0);
    EXPECT_FALSE((*table)->has_null());
    EXPECT_FALSE((*table)->empty());
    EXPECT_FALSE((*table)->unique());
    const std::array<JoinMatches, 1> all = {JoinMatches{.begin = 0, .end = 3}};
    EXPECT_EQ(MatchIds(**table, all), (Ids{{0, 1, 3}}));
    // Nothing to probe.
    std::vector<JoinMatches> out(1);
    for (const std::vector<std::shared_ptr<arrow::Array>>& keys :
         {std::vector<std::shared_ptr<arrow::Array>>{},
          std::vector<std::shared_ptr<arrow::Array>>{Int64s({5})}}) {
      EXPECT_TRUE((*table)->Find(keys, nullptr, arrow::default_memory_pool(), out).IsInvalid());
    }
    // Every row, for each selected probe row; the entries past `length` are left alone.
    const auto selection = Bools({true, false, std::nullopt, true});
    for (const arrow::BooleanArray* selected :
         std::array<const arrow::BooleanArray*, 2>{selection.get(), nullptr}) {
      std::vector<JoinMatches> every(5, JoinMatches{.begin = 7, .end = 7});
      ASSERT_TRUE((*table)->FindEvery(4, selected, arrow::default_memory_pool(), every).ok());
      for (std::size_t row = 0; row < 4; ++row) {
        const bool chosen = selected == nullptr || row == 0 || row == 3;
        EXPECT_EQ(every[row].begin, 0U) << row;
        EXPECT_EQ(every[row].end, chosen ? 3U : 0U) << row;
      }
      EXPECT_EQ(every[4].begin, 7U) << "past the probe rows";
    }
    EXPECT_TRUE(
        (*table)->FindEvery(3, selection.get(), arrow::default_memory_pool(), out).IsInvalid())
        << "a selection of another length";
    EXPECT_TRUE((*table)->FindEvery(2, nullptr, arrow::default_memory_pool(), out).IsInvalid())
        << "room for one row's matches";
    auto keyed = BuildTable(data, executor);
    ASSERT_TRUE(keyed.ok()) << keyed.status().ToString();
    EXPECT_TRUE((*keyed)->FindEvery(1, nullptr, arrow::default_memory_pool(), out).IsInvalid());
    // One row.
    BuildData one({LogicalType::kBigInt});
    one.Add(0, {Int64s({std::nullopt, 9})}, Bools({false, true}));
    auto one_spec = JoinBuildSpec::Keyless(one.schema());
    ASSERT_TRUE(one_spec.ok());
    auto one_parts = MakeParts(one, *one_spec);
    ASSERT_TRUE(one_parts.ok());
    auto single = Assemble(*one_spec, *one_parts, executor);
    ASSERT_TRUE(single.ok()) << single.status().ToString();
    EXPECT_EQ((*single)->num_rows(), 1);
    EXPECT_TRUE((*single)->unique());
  }
  EXPECT_TRUE(JoinBuildSpec::Keyless(nullptr).status().IsInvalid());
  const auto two =
      arrow::schema({arrow::field("x", arrow::int64()), arrow::field("y", arrow::int64())});
  EXPECT_TRUE(JoinBuildSpec::Keyless(two, {true}).status().IsInvalid());
  auto pruned = JoinBuildSpec::Keyless(two, {false, true});
  ASSERT_TRUE(pruned.ok()) << pruned.status().ToString();
  EXPECT_FALSE((*pruned)->retains(0));
  EXPECT_TRUE((*pruned)->retains(1));
  EXPECT_FALSE((*pruned)->keep_null_keys());
  EXPECT_TRUE(JoinBuildSpec::Make(arrow::schema({arrow::field("x", arrow::int64())}), {})
                  .status()
                  .IsInvalid());
}

// Probes with nothing to look up: no rows, only NULL keys, no selected row.
TEST_F(JoinTableTest, ProbesWithoutCandidates) {
  for (const int64_t step : {1, 1000003}) {  // direct, then hashed
    SCOPED_TRACE(step);
    BuildData data({LogicalType::kBigInt});
    data.Add(0, {Int64s({0, step, 2 * step})});
    auto table = BuildTable(data, nullptr);
    ASSERT_TRUE(table.ok()) << table.status().ToString();
    const std::vector<std::shared_ptr<arrow::Array>> no_rows = {Int64s({})};
    std::vector<JoinMatches> none;
    EXPECT_TRUE((*table)->Find(no_rows, nullptr, arrow::default_memory_pool(), none).ok());
    for (const Probe& probe :
         {Int64Probe({std::nullopt, std::nullopt}), Int64Probe({0, step}, Bools({false, false}))}) {
      EXPECT_EQ(Matches(**table, probe), (Ids{{}, {}}));
    }
  }
}

// ---- Parts and threads ----

constexpr int64_t kRowsPerBatch = 40;

// A build input of `parts` parts of two batches, with duplicates (about 30%, unless not `repeats`)
// and NULL keys: dense keys, or spread out (hashed).
BuildData ManyParts(std::size_t parts, bool hashed, bool repeats = true) {
  BuildData data({LogicalType::kBigInt});
  for (std::size_t part = 0; part < parts; ++part) {
    for (int64_t b = 0; b < 2; ++b) {
      std::vector<std::optional<int64_t>> keys;
      keys.reserve(kRowsPerBatch);
      for (int64_t r = 0; r < kRowsPerBatch; ++r) {
        const int64_t row = (((static_cast<int64_t>(part) * 2) + b) * kRowsPerBatch) + r;
        const int64_t k = repeats && row % 10 < 3 ? row / 3 : row;  // 3 rows in 10 repeat a key
        keys.push_back(row % 17 == 0 ? std::nullopt
                                     : std::optional<int64_t>(hashed ? (k * 7919) + 3 : k));
      }
      data.Add(part, {Int64s(keys)});
    }
  }
  return data;
}

// Every third key of ManyParts' range (hits and misses), and a NULL.
Probe ManyPartsProbe(std::size_t parts, bool hashed) {
  std::vector<std::optional<int64_t>> keys;
  keys.reserve(parts * static_cast<std::size_t>(kRowsPerBatch));
  for (int64_t k = 0; k < static_cast<int64_t>(parts) * 2 * kRowsPerBatch; k += 3) {
    keys.emplace_back(hashed ? (k * 7919) + 3 : k);
  }
  keys.emplace_back(std::nullopt);
  return Int64Probe(keys);
}

// Exercise the medium and large direct indexes on the arrival-order test's executor.
void CheckParallelDirectBuild(arrow::internal::ThreadPool* pool, std::size_t key_parts) {
  SCOPED_TRACE(key_parts);
  constexpr int64_t kRows = 8192;
  constexpr int64_t kStride = 32;
  constexpr int64_t kWidth = kRows * kStride;
  BuildData data({LogicalType::kBigInt});
  for (std::size_t part = 0; part < key_parts; ++part) {
    const int64_t start = (Narrow<int64_t>(part) - 1) * kWidth;
    std::vector<std::optional<int64_t>> keys;
    keys.reserve(kRows);
    for (int64_t row = 0; row < kRows; ++row) {
      keys.emplace_back(start + (row * kStride));
    }
    data.Add(part, {Int64s(keys)});
    if (part == 0) {
      // A repeated key across pieces and another across the first lane boundary.
      data.Add(part, {Int64s({-kWidth, std::nullopt, 0})});
    }
  }
  data.Add(key_parts, {Int64s({std::nullopt})});
  const auto spec = JoinBuildSpec::Make(data.schema(), data.keys());
  ASSERT_TRUE(spec.ok());
  auto parts = MakeParts(data, *spec);
  ASSERT_TRUE(parts.ok());
  std::vector<std::pair<std::uint32_t, std::uint32_t>> reference;
  {
    const auto serial = Assemble(*spec, *parts, nullptr);
    ASSERT_TRUE(serial.ok()) << serial.status().ToString();
    reference = RowRefs(**serial);
  }
  MemoryBudget budget(std::nullopt);
  {
    std::vector<std::size_t> reverse(parts->size());
    std::ranges::iota(reverse, std::size_t{0});
    std::ranges::reverse(reverse);
    ProfileNode profile(true);
    const auto table = Assemble(*spec, *parts, pool, reverse, &budget, nullptr, &profile);
    ASSERT_TRUE(table.ok()) << table.status().ToString();
    // One range per populated part, including both endpoints of the key span.
    const auto span = (Narrow<int64_t>(key_parts) * kWidth) - kStride;
    const auto range_width = (span / Narrow<int64_t>(key_parts)) + 1;
    testing::ExpectRuntimeChoice(profile, "join_layout", "affordable", plan::TraceOutcome::kApplied,
                                 {{"parallel_init", true}, {"range_width", range_width}});
    EXPECT_EQ(RowRefs(**table), reference);
    EXPECT_FALSE((*table)->unique());
    EXPECT_EQ(Matches(**table, Int64Probe({-kWidth, -1, 0, std::nullopt})),
              (Ids{{0, kRows}, {}, {kRows + 2, kRows + 3}, {}}));
    EXPECT_GE(budget.bytes_allocated(), (*table)->key_span() * 4);
  }
  EXPECT_EQ(budget.bytes_allocated(), 0);
  {
    // Keep the full span, but concentrate enough parts on one lane to favor hash partitions.
    std::fill_n(parts->begin() + 2, 5, (*parts)[1]);
    ProfileNode profile(true);
    const auto table = Assemble(*spec, *parts, pool, {}, &budget, nullptr, &profile);
    ASSERT_TRUE(table.ok()) << table.status().ToString();
    testing::ExpectRuntimeChoice(profile, "join_layout", "affordable", plan::TraceOutcome::kApplied,
                                 {{"parallel_init", true}, {"range_width", 0}});
    EXPECT_EQ(Matches(**table, Int64Probe({kStride})).front().size(), 6U);
  }
  EXPECT_EQ(budget.bytes_allocated(), 0);
  // One part submits one task per partition for merging. Fail the fourth initialization
  // task, after three slices have been handed off, and check both arrays are released.
  auto single = std::make_shared<JoinBuildPart>(*spec, nullptr);
  for (const auto& batches : data.parts()) {
    for (const auto& batch : batches) {
      ASSERT_TRUE(single->Append(batch, arrow::default_memory_pool()).ok());
    }
  }
  ThrowingExecutor failing(pool, Narrow<int>(kJoinPartitions) + 3);
  ProfileNode profile(true);
  const auto failed = Assemble(*spec, {single}, &failing, {}, &budget, nullptr, &profile);
  EXPECT_TRUE(failed.status().IsOutOfMemory()) << failed.status().ToString();
  testing::ExpectRuntimeChoice(profile, "join_layout", "affordable", plan::TraceOutcome::kApplied,
                               {{"parallel_init", true}});
  EXPECT_EQ(budget.bytes_allocated(), 0);
}

// Whatever order the parts arrive in, and on any number of threads, the table is the same.
TEST_F(JoinTableTest, PartsMayArriveInAnyOrder) {
  const auto pool = MakeThreadPool();
  CheckParallelDirectBuild(pool.get(), 8);
  CheckParallelDirectBuild(pool.get(), kJoinPartitions);
  for (const bool hashed : {false, true}) {
    SCOPED_TRACE(hashed);
    const BuildData data = ManyParts(6, hashed);
    const Probe probe = ManyPartsProbe(6, hashed);
    std::optional<std::vector<std::pair<std::uint32_t, std::uint32_t>>> rows;
    std::optional<Ids> matches;
    for (arrow::internal::Executor* executor : Executors(pool.get())) {
      for (const std::vector<std::size_t>& order :
           {std::vector<std::size_t>{0, 1, 2, 3, 4, 5}, std::vector<std::size_t>{5, 4, 3, 2, 1, 0},
            std::vector<std::size_t>{3, 0, 5, 1, 4, 2}}) {
        auto table = BuildTable(data, executor, order);
        ASSERT_TRUE(table.ok()) << table.status().ToString();
        if (!rows.has_value() || !matches.has_value()) {
          rows = RowRefs(**table);
          matches = Matches(**table, probe);
          EXPECT_EQ(*matches, Reference(data, probe));
          continue;
        }
        EXPECT_EQ(RowRefs(**table), *rows);
        EXPECT_EQ(Matches(**table, probe), *matches);
      }
    }
  }
}

// Parts without a row kept (only NULL keys, nothing selected, no batch at all) between others, in
// any order and on any number of threads: they add no chunk, the chunks of the parts after them are
// numbered on in part order, and the matches are the reference's, on both layouts.
TEST_F(JoinTableTest, PartsWithoutRowsBetweenOthers) {
  const auto pool = MakeThreadPool();
  for (const bool hashed : {false, true}) {
    SCOPED_TRACE(hashed);
    const auto key = [hashed](int64_t k) -> std::optional<int64_t> {
      return hashed ? (k * 1000003) + 17 : k;
    };
    // Ids: part 0 has 0-3, part 1 4-5, part 2 6-7, part 4 8-11 (10 has a NULL key), part 5 12-13.
    BuildData data({LogicalType::kBigInt});
    data.Add(0, {Int64s({key(0), key(1), key(2), key(1)})})
        .Add(1, {Int64s({std::nullopt, std::nullopt})})
        .Add(2, {Int64s({key(3), key(1)})}, Bools({false, std::nullopt}))
        .Add(4, {Int64s({key(2), key(4), std::nullopt, key(0)})})  // part 3 has no batch
        .Add(5, {Int64s({key(4), key(3)})});
    std::vector<std::optional<int64_t>> probe_keys;
    probe_keys.reserve(8);
    for (int64_t k = -1; k <= 5; ++k) {
      probe_keys.push_back(key(k));
    }
    probe_keys.emplace_back(std::nullopt);
    const Probe probe = Int64Probe(probe_keys);
    const Ids expected = Reference(data, probe);
    std::optional<std::vector<std::pair<std::uint32_t, std::uint32_t>>> rows;
    for (arrow::internal::Executor* executor : Executors(pool.get())) {
      for (const std::vector<std::size_t>& order :
           {std::vector<std::size_t>{0, 1, 2, 3, 4, 5}, std::vector<std::size_t>{1, 3, 2, 5, 0, 4},
            std::vector<std::size_t>{5, 4, 3, 2, 1, 0}}) {
        auto table = BuildTable(data, executor, order);
        ASSERT_TRUE(table.ok()) << table.status().ToString();
        EXPECT_EQ((*table)->layout(),
                  hashed ? JoinTable::Layout::kHashed : JoinTable::Layout::kDirect);
        EXPECT_EQ(Matches(**table, probe), expected);
        EXPECT_EQ((*table)->input_rows(), 12);
        EXPECT_EQ((*table)->null_key_rows(), 3);
        EXPECT_EQ((*table)->num_rows(), 9);
        EXPECT_FALSE((*table)->unique());
        // Chunk c is the c-th batch with rows kept: parts 0, 4 and 5.
        const std::vector<std::vector<int64_t>> chunk_ids = {{0, 1, 2, 3}, {8, 9, 11}, {12, 13}};
        ASSERT_EQ((*table)->chunks().size(), chunk_ids.size());
        for (std::size_t c = 0; c < chunk_ids.size(); ++c) {
          const auto& ids =
              static_cast<const arrow::Int64Array&>(*(*table)->chunks()[c]->column(1));
          std::vector<int64_t> sorted;
          sorted.reserve(static_cast<std::size_t>(ids.length()));
          for (int64_t i = 0; i < ids.length(); ++i) {
            sorted.push_back(ids.Value(i));
          }
          std::ranges::sort(sorted);
          EXPECT_EQ(sorted, chunk_ids[c]) << c;
        }
        for (const JoinRowRef& ref : (*table)->rows()) {
          ASSERT_LT(ref.chunk, (*table)->chunks().size());
          EXPECT_LT(ref.row, (*table)->chunks()[ref.chunk]->num_rows());
        }
        if (!rows.has_value()) {
          rows = RowRefs(**table);
        } else {
          EXPECT_EQ(RowRefs(**table), *rows);
        }
      }
    }
  }
}

// Parts appended in pool tasks (as part tasks do) and added on this thread in a shuffled order give
// the table a serial build gives; Finish, called right after the last Add, waits for the merges
// still running.
TEST_F(JoinTableTest, PartsBuiltOnWorkers) {
  const auto pool = MakeThreadPool();
  for (const bool hashed : {false, true}) {
    SCOPED_TRACE(hashed);
    const BuildData data = ManyParts(12, hashed);
    auto spec = JoinBuildSpec::Make(data.schema(), data.keys());
    ASSERT_TRUE(spec.ok());
    std::vector<std::shared_ptr<const JoinBuildPart>> parts(data.parts().size());
    ASSERT_TRUE(ForEach(pool.get(), parts.size(), [&](std::size_t p) {
                  auto part = std::make_shared<JoinBuildPart>(*spec, nullptr);
                  for (const Batch& batch : data.parts()[p]) {
                    ARROW_RETURN_NOT_OK(part->Append(batch, arrow::default_memory_pool()));
                  }
                  parts[p] = std::move(part);
                  return arrow::Status::OK();
                }).ok());
    auto builder = JoinTableBuilder::Make(*spec, static_cast<int64_t>(parts.size()), pool.get(),
                                          kThreads, nullptr);
    ASSERT_TRUE(builder.ok()) << builder.status().ToString();
    for (const std::size_t p : std::vector<std::size_t>{7, 2, 11, 0, 5, 9, 1, 3, 10, 4, 8, 6}) {
      ASSERT_TRUE((*builder)->Add(static_cast<int64_t>(p), parts[p]).ok());
    }
    auto table = (*builder)->Finish();
    ASSERT_TRUE(table.ok()) << table.status().ToString();
    auto serial = BuildTable(data, nullptr);
    ASSERT_TRUE(serial.ok()) << serial.status().ToString();
    EXPECT_EQ(RowRefs(**table), RowRefs(**serial));
    const Probe probe = ManyPartsProbe(12, hashed);
    EXPECT_EQ(Matches(**table, probe), Matches(**serial, probe));
  }
}

// One thread or four: the same rows in the same order, the same flags and counts, and the same
// matches, with repeated keys and without.
TEST_F(JoinTableTest, SameTableForAnyThreadCount) {
  const auto pool = MakeThreadPool();
  for (const bool hashed : {false, true}) {
    for (const bool repeats : {true, false}) {
      SCOPED_TRACE(::testing::Message() << "hashed " << hashed << ", repeats " << repeats);
      const BuildData data = ManyParts(24, hashed, repeats);
      const Probe probe = ManyPartsProbe(24, hashed);
      auto serial = BuildTable(data, nullptr);
      auto parallel = BuildTable(data, pool.get());
      ASSERT_TRUE(serial.ok()) << serial.status().ToString();
      ASSERT_TRUE(parallel.ok()) << parallel.status().ToString();
      EXPECT_EQ((*serial)->layout(),
                hashed ? JoinTable::Layout::kHashed : JoinTable::Layout::kDirect);
      EXPECT_EQ((*parallel)->layout(), (*serial)->layout());
      EXPECT_EQ(RowRefs(**parallel), RowRefs(**serial));
      EXPECT_EQ((*serial)->unique(), !repeats);
      EXPECT_EQ((*parallel)->unique(), (*serial)->unique());
      EXPECT_EQ((*parallel)->num_rows(), (*serial)->num_rows());
      EXPECT_EQ((*parallel)->input_rows(), (*serial)->input_rows());
      EXPECT_EQ((*parallel)->null_key_rows(), (*serial)->null_key_rows());
      EXPECT_TRUE((*serial)->has_null());
      EXPECT_EQ((*parallel)->has_null(), (*serial)->has_null());
      EXPECT_FALSE((*serial)->empty());
      EXPECT_EQ((*parallel)->empty(), (*serial)->empty());
      const Ids matches = Matches(**serial, probe);
      EXPECT_EQ(Matches(**parallel, probe), matches);
      EXPECT_EQ(matches, Reference(data, probe));
    }
  }
}

// Probes on many threads at once read the one table (no lock, nothing written): each gets the
// matches a probe alone gets.
TEST_F(JoinTableTest, ProbesShareTheTable) {
  const auto pool = MakeThreadPool();
  for (const bool hashed : {false, true}) {
    SCOPED_TRACE(hashed);
    const BuildData data = ManyParts(8, hashed);
    auto table = BuildTable(data, pool.get());
    ASSERT_TRUE(table.ok()) << table.status().ToString();
    const Probe probe = ManyPartsProbe(8, hashed);
    const std::vector<JoinMatches> alone = FindAll(**table, probe);
    constexpr std::size_t kProbes = 16;
    std::vector<std::vector<JoinMatches>> shared(kProbes, std::vector<JoinMatches>(alone.size()));
    ASSERT_TRUE(ForEach(pool.get(), kProbes, [&](std::size_t i) {
                  return (*table)->Find(probe.keys, probe.selection.get(),
                                        arrow::default_memory_pool(), shared[i]);
                }).ok());
    for (const std::vector<JoinMatches>& matches : shared) {
      EXPECT_EQ(MatchIds(**table, matches), MatchIds(**table, alone));
    }
  }
}

// ---- Marks (ADR 0026's C2b) ----

TEST_F(JoinTableTest, MarksStartClearAndRememberEveryMarkedRow) {
  MemoryBudget budget(std::nullopt);
  arrow::Result<std::unique_ptr<JoinMarks>> made = JoinMarks::Make(200, &budget);
  ASSERT_TRUE(made.ok()) << made.status().ToString();
  const std::unique_ptr<JoinMarks> marks = std::move(*made);
  EXPECT_EQ(marks->num_rows(), 200);
  for (std::uint32_t row = 0; row < 200; ++row) {
    EXPECT_FALSE(marks->marked(row)) << row;
  }
  // Both ends of a word and both ends of the bitmap, so an off-by-one in the word or bit index
  // shows up rather than hiding inside one word.
  const std::vector<std::uint32_t> set = {0, 1, 63, 64, 65, 127, 128, 198, 199};
  for (const std::uint32_t row : set) {
    marks->Mark(row);
  }
  for (std::uint32_t row = 0; row < 200; ++row) {
    EXPECT_EQ(marks->marked(row), std::ranges::contains(set, row)) << row;
  }
}

TEST_F(JoinTableTest, RefinesSurvivorsAcrossBitmapWords) {
  const auto active = JoinMarks::Make(131, nullptr).ValueOrDie();
  const auto matches = JoinMarks::Make(131, nullptr).ValueOrDie();
  for (const std::uint32_t position : {0U, 63U, 65U, 130U}) {
    active->Mark(position);
  }
  for (const std::uint32_t position : {63U, 64U, 65U, 130U}) {
    matches->Mark(position);
  }
  EXPECT_EQ(active->KeepMatches(matches.get(), true), 3);
  ASSERT_TRUE(active->IndexMarked(arrow::default_memory_pool()).ok());
  EXPECT_EQ(active->NextMarked(0, 131), 63U);
  EXPECT_EQ(active->NextMarked(64, 65), 65U);
  EXPECT_EQ(active->NextMarked(66, 131), 130U);
  EXPECT_EQ(active->NextMarked(131, 131), 131U);
  const auto rejected = JoinMarks::Make(131, nullptr).ValueOrDie();
  rejected->Mark(65);
  rejected->Mark(130);
  EXPECT_EQ(active->KeepMatches(rejected.get(), false), 1);
  ASSERT_TRUE(active->IndexMarked(arrow::default_memory_pool()).ok());
  EXPECT_EQ(active->NextMarked(64, 131), 131U);
}

TEST_F(JoinTableTest, MarkedBatchStartsPreserveSerialBatchBoundaries) {
  const auto made = JoinMarks::Make(513, nullptr);
  ASSERT_TRUE(made.ok()) << made.status().ToString();
  const auto& marks = **made;
  auto empty = marks.MarkedBatchStarts(1, arrow::default_memory_pool());
  ASSERT_TRUE(empty.ok());
  EXPECT_EQ((*empty)->length(), 0);
  std::vector<int64_t> selected;
  std::vector<int64_t> unmarked;
  for (std::uint32_t row = 0; row < 513; ++row) {
    if (row <= 65 || (row >= 255 && row % 3 == 0) || row == 512) {
      (*made)->Mark(row);
      selected.push_back(row);
    } else {
      unmarked.push_back(row);
    }
  }
  const auto excluded = JoinMarks::Make(513, nullptr);
  ASSERT_TRUE(excluded.ok()) << excluded.status();
  for (const std::uint32_t row : {0U, 63U, 64U, 65U, 511U, 512U}) {
    (*excluded)->Mark(row);
  }
  for (const bool unmatched : {false, true}) {
    for (const JoinMarks* rejected : std::array<const JoinMarks*, 2>{nullptr, excluded->get()}) {
      auto expected = unmatched ? unmarked : selected;
      if (rejected != nullptr) {
        std::erase_if(expected,
                      [&](int64_t row) { return rejected->marked(Narrow<std::uint32_t>(row)); });
      }
      for (const int64_t size : {1, 3, 63, 64, 65, 512}) {
        auto starts =
            marks.MarkedBatchStarts(size, arrow::default_memory_pool(), rejected, unmatched);
        ASSERT_TRUE(starts.ok()) << starts.status().ToString();
        const auto stride = static_cast<std::size_t>(size);
        ASSERT_EQ((*starts)->length(), (expected.size() + stride - 1) / stride);
        for (std::size_t i = 0; i < expected.size(); i += stride) {
          EXPECT_EQ((*starts)->Value(static_cast<int64_t>(i / stride)), expected[i]);
        }
      }
    }
  }
}

TEST_F(JoinTableTest, UnmatchedBatchStartsAreEmptyForZeroRows) {
  const auto marks = JoinMarks::Make(0, nullptr);
  ASSERT_TRUE(marks.ok()) << marks.status();
  const auto starts =
      (*marks)->MarkedBatchStarts(1, arrow::default_memory_pool(), nullptr, /*unmatched=*/true);
  ASSERT_TRUE(starts.ok()) << starts.status();
  EXPECT_EQ((*starts)->length(), 0);
}

TEST_F(JoinTableTest, UnmatchedBatchStartsStopAtTheLastRealBit) {
  for (const std::uint32_t rows : {63U, 64U, 65U, 127U, 128U, 129U}) {
    SCOPED_TRACE(rows);
    const auto marks = JoinMarks::Make(rows, nullptr).ValueOrDie();
    for (std::uint32_t row = 0; row < rows - 1; ++row) {
      marks->Mark(row);
    }
    const auto starts = [&] {
      return marks->MarkedBatchStarts(1, arrow::default_memory_pool(), nullptr, /*unmatched=*/true);
    };
    const auto last = starts().ValueOrDie();
    ASSERT_EQ(last->length(), 1);
    EXPECT_EQ(last->Value(0), rows - 1);
    marks->Mark(rows - 1);
    EXPECT_EQ(starts().ValueOrDie()->length(), 0);
  }
}

// PartScheduler may rerun a part and discard the first run, so a mark must be idempotent.
TEST_F(JoinTableTest, MarkingTheSameRowAgainChangesNothing) {
  arrow::Result<std::unique_ptr<JoinMarks>> made = JoinMarks::Make(70, nullptr);
  ASSERT_TRUE(made.ok()) << made.status().ToString();
  const std::unique_ptr<JoinMarks> marks = std::move(*made);
  marks->Mark(5);
  marks->Mark(69);
  for (int again = 0; again < 3; ++again) {
    marks->Mark(5);
    marks->Mark(69);
  }
  int64_t count = 0;
  for (std::uint32_t row = 0; row < 70; ++row) {
    count += marks->marked(row) ? 1 : 0;
  }
  EXPECT_EQ(count, 2);
}

// Every probe thread of a right-direction join marks into one bitmap at once. Marks that share a
// word are the interesting case: a read-modify-write that is not atomic loses one of them. A lost
// mark is a race, so one round catches it only sometimes (a non-atomic Mark failed one round in
// three here); the rounds make that likely rather than a coin flip, and `pixi run tsan` is the
// deterministic check.
TEST_F(JoinTableTest, ThreadsMarkingAtOnceLoseNoMark) {
  const auto pool = MakeThreadPool();
  constexpr int64_t kRows = 1024;
  constexpr std::size_t kMarkers = 16;
  for (int round = 0; round < 32; ++round) {
    SCOPED_TRACE(round);
    arrow::Result<std::unique_ptr<JoinMarks>> made = JoinMarks::Make(kRows, nullptr);
    ASSERT_TRUE(made.ok()) << made.status().ToString();
    const std::unique_ptr<JoinMarks> marks = std::move(*made);
    // Marker i takes every 16th row, so all 16 threads write the same words throughout.
    ASSERT_TRUE(ForEach(pool.get(), kMarkers, [&](std::size_t i) {
                  for (auto row = static_cast<int64_t>(i); row < kRows;
                       row += static_cast<int64_t>(kMarkers)) {
                    marks->Mark(static_cast<std::uint32_t>(row));
                  }
                  return arrow::Status::OK();
                }).ok());
    for (std::uint32_t row = 0; row < kRows; ++row) {
      ASSERT_TRUE(marks->marked(row)) << row;
    }
  }
}

TEST_F(JoinTableTest, MarksAreChargedToTheBudgetAndRunOutCleanly) {
  MemoryBudget budget(std::nullopt);
  arrow::Result<std::unique_ptr<JoinMarks>> one = JoinMarks::Make(1, &budget);
  ASSERT_TRUE(one.ok()) << one.status().ToString();
  EXPECT_EQ(budget.bytes_allocated(), 8) << "one bit still needs its word";
  arrow::Result<std::unique_ptr<JoinMarks>> bigger = JoinMarks::Make(1025, &budget);
  ASSERT_TRUE(bigger.ok()) << bigger.status().ToString();
  EXPECT_EQ(budget.bytes_allocated(), 8 + (17 * 8));

  MemoryBudget tight(8);
  EXPECT_TRUE(JoinMarks::Make(64, &tight).ok());
  EXPECT_TRUE(JoinMarks::Make(65, &tight).status().IsOutOfMemory());

  // No row at all needs no word, and marks nothing.
  arrow::Result<std::unique_ptr<JoinMarks>> none = JoinMarks::Make(0, nullptr);
  ASSERT_TRUE(none.ok()) << none.status().ToString();
  EXPECT_EQ((*none)->num_rows(), 0);
}

// ---- Errors ----

// What a correct physical plan never sends is Invalid (exit code 1), never NotImplemented.
TEST_F(JoinTableTest, RejectsWhatThePlannerMustNotSend) {
  BuildData data({LogicalType::kBigInt, LogicalType::kVarchar});
  data.Add(0, {Int64s({1, 2}), Strings({"a", "b"})});
  const auto schema = data.schema();
  const auto bigint = Column(0, "k0", LogicalType::kBigInt);
  const auto expect_invalid = [](const arrow::Status& status) {
    EXPECT_TRUE(status.IsInvalid()) << status.ToString();
  };
  // The spec.
  expect_invalid(JoinBuildSpec::Make(nullptr, {bigint}).status());
  expect_invalid(JoinBuildSpec::Make(schema, {}).status());
  expect_invalid(JoinBuildSpec::Make(schema, {Column(-1, "k", LogicalType::kBigInt)}).status());
  expect_invalid(JoinBuildSpec::Make(schema, {Column(3, "k", LogicalType::kBigInt)}).status());
  expect_invalid(JoinBuildSpec::Make(schema, {Column(0, "k0", LogicalType::kInteger)}).status());
  expect_invalid(JoinBuildSpec::Make(arrow::schema({arrow::field("d", arrow::float64())}),
                                     {Column(0, "d", LogicalType::kDouble)})
                     .status());
  expect_invalid(JoinBuildSpec::Make(arrow::schema({arrow::field("b", arrow::boolean())}),
                                     {Column(0, "b", LogicalType::kBoolean)})
                     .status());
  // NULL-equal flags of another count than the keys.
  expect_invalid(JoinBuildSpec::Make(schema, data.keys(), false, {}, {true}).status());
  expect_invalid(JoinBuildSpec::Make(schema, {bigint}, false, {}, {true, false}).status());
  auto spec = JoinBuildSpec::Make(schema, data.keys());
  ASSERT_TRUE(spec.ok()) << spec.status().ToString();
  EXPECT_FALSE((*spec)->direct_candidate());
  // A part.
  JoinBuildPart part(*spec, nullptr);
  expect_invalid(part.Append(Batch{}, arrow::default_memory_pool()));
  expect_invalid(
      part.Append(Batch{.data = arrow::RecordBatch::Make(
                            arrow::schema({arrow::field("x", arrow::int64())}), 1, {Int64s({1})}),
                        .selection = nullptr},
                  arrow::default_memory_pool()));
  expect_invalid(
      part.Append(Batch{.data = data.parts()[0][0].data, .selection = Bools({true, true, true})},
                  arrow::default_memory_pool()));
  EXPECT_EQ(part.input_rows(), 0);  // a part that failed is unchanged
  // The builder.
  expect_invalid(JoinTableBuilder::Make(nullptr, 1, nullptr, 1, nullptr).status());
  expect_invalid(JoinTableBuilder::Make(*spec, -1, nullptr, 1, nullptr).status());
  auto parts = MakeParts(data, *spec);
  ASSERT_TRUE(parts.ok()) << parts.status().ToString();
  auto other_spec = JoinBuildSpec::Make(schema, data.keys());  // equal, but another build's
  ASSERT_TRUE(other_spec.ok());
  auto other_parts = MakeParts(data, *other_spec);
  ASSERT_TRUE(other_parts.ok());
  {
    auto builder = JoinTableBuilder::Make(*spec, 2, nullptr, 1, nullptr);
    ASSERT_TRUE(builder.ok());
    expect_invalid((*builder)->Add(-1, parts->front()));
    expect_invalid((*builder)->Add(2, parts->front()));
    expect_invalid((*builder)->Add(0, nullptr));
    expect_invalid((*builder)->Add(0, other_parts->front()));
    ASSERT_TRUE((*builder)->Add(1, parts->front()).ok());
    expect_invalid((*builder)->Add(1, parts->front()));  // twice
    const arrow::Status missing = (*builder)->Finish().status();
    expect_invalid(missing);
    EXPECT_NE(missing.message().find("part 0 was not added"), std::string::npos)
        << missing.ToString();
    expect_invalid((*builder)->Finish().status());       // twice
    expect_invalid((*builder)->Add(0, parts->front()));  // after Finish
  }
  // A probe.
  auto table = Assemble(*spec, *parts, nullptr);
  ASSERT_TRUE(table.ok()) << table.status().ToString();
  std::vector<JoinMatches> out(3);
  const auto find = [&](const std::vector<std::shared_ptr<arrow::Array>>& keys,
                        const std::shared_ptr<arrow::BooleanArray>& selection,
                        std::span<JoinMatches> matches) {
    return (*table)->Find(keys, selection.get(), arrow::default_memory_pool(), matches);
  };
  const auto ints = Int64s({1, 2, 3});
  const auto strings = Strings({"a", "b", "c"});
  ASSERT_TRUE(find({ints, strings}, nullptr, out).ok());
  expect_invalid(find({ints}, nullptr, out));
  expect_invalid(find({strings, ints}, nullptr, out));
  expect_invalid(find({ints, nullptr}, nullptr, out));
  expect_invalid(find({nullptr, strings}, nullptr, out));
  expect_invalid(find({ints, Strings({"a", "b"})}, nullptr, out));
  expect_invalid(find({ints, strings}, Bools({true, false}), out));
  expect_invalid(find({ints, strings}, nullptr, std::span(out).first(2)));
}

// ---- Memory ----

// Every part, merge, finish and probe that passes the memory limit fails with OutOfMemory and
// leaves nothing behind; a finished table holds its memory until it goes.
// What `retain` means on a spec (ADR 0026's C8a). The set says which of the input's columns the
// build must hold: a column the join carries but nothing above it reads costs the build its bytes
// for the build's whole life, and the plan records which those are.
//
// Only the spec's own rules are here. Whether the right set reaches a build is a property of the
// physical planner over a plan with column ids, which `src/exec/tests`' harness does not build --
// its scans carry fields and no ids, so `OutputIds` of one is empty and the planner keeps every
// column. The end-to-end property lives in the `.slt` suite, which goes through the binder, and it
// earns its place: those cases are what aborted when the first implementation forgot that a
// residual's columns are needed by the join itself.
TEST_F(JoinTableTest, ASpecRetainsEveryKeyAndWhateverElseItWasGiven) {
  BuildData data({LogicalType::kBigInt});  // two fields: the key `k0`, then `id`
  // Nothing asked for: every column held, which is what every build did before this existed.
  {
    auto spec = JoinBuildSpec::Make(data.schema(), data.keys());
    ASSERT_TRUE(spec.ok()) << spec.status().ToString();
    EXPECT_TRUE((*spec)->retains_all());
    EXPECT_TRUE((*spec)->retains(0));
    EXPECT_TRUE((*spec)->retains(1));
  }
  // The payload dropped, the key kept.
  {
    auto spec =
        JoinBuildSpec::Make(data.schema(), data.keys(), /*keep_null_keys=*/false, {true, false});
    ASSERT_TRUE(spec.ok()) << spec.status().ToString();
    EXPECT_FALSE((*spec)->retains_all());
    EXPECT_TRUE((*spec)->retains(0));
    EXPECT_FALSE((*spec)->retains(1));
  }
  // **A key is held whatever the set says**: the build hashes it and the direct layout indexes by
  // it, so a spec that took this at its word would match nothing rather than answer a NULL.
  {
    auto spec =
        JoinBuildSpec::Make(data.schema(), data.keys(), /*keep_null_keys=*/false, {false, false});
    ASSERT_TRUE(spec.ok()) << spec.status().ToString();
    EXPECT_TRUE((*spec)->retains(0)) << "the key";
    EXPECT_FALSE((*spec)->retains(1));
  }
  // Asking for everything is the same as asking for nothing, so a build with nothing to drop takes
  // the path it always took rather than a second one that happens to agree.
  {
    auto spec =
        JoinBuildSpec::Make(data.schema(), data.keys(), /*keep_null_keys=*/false, {true, true});
    ASSERT_TRUE(spec.ok()) << spec.status().ToString();
    EXPECT_TRUE((*spec)->retains_all());
  }
  // A set of the wrong width is a planner bug: Invalid, never a silently ignored request.
  {
    auto spec = JoinBuildSpec::Make(data.schema(), data.keys(), /*keep_null_keys=*/false, {true});
    EXPECT_FALSE(spec.ok());
    EXPECT_EQ(spec.status().code(), arrow::StatusCode::Invalid);
  }
  // Out-of-range positions read as retained, so no caller can turn a bad index into a dropped
  // column.
  {
    auto spec =
        JoinBuildSpec::Make(data.schema(), data.keys(), /*keep_null_keys=*/false, {true, false});
    ASSERT_TRUE(spec.ok()) << spec.status().ToString();
    EXPECT_TRUE((*spec)->retains(-1));
    EXPECT_TRUE((*spec)->retains(2));
  }
}

// A build that retains NULL-keyed rows holds them in null_chunks, which a join emits **directly**
// rather than through a gather -- so the two paths narrow differently and must still read the same.
// A dropped column is a NullArray in a keyed chunk, where every reader asks retains() first; in a
// null chunk it has to keep its declared type, since the batch reaches the output as it is. Both
// read NULL. Without this the same column would read NULL for a row that matched and its real value
// for one that did not, which is a difference no caller is looking for.
TEST_F(JoinTableTest, ADroppedColumnIsNullInARetainedNullKeyedRowToo) {
  // Keys 1 and NULL in one part, so one row is indexed and one is retained.
  const auto data = [] {
    BuildData out({LogicalType::kBigInt});
    out.Add(0, {Int64s({1, std::nullopt})});
    return out;
  }();
  const auto pool = MakeThreadPool();
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "serial" : "pooled");
    // The key retained, the id dropped.
    auto spec = JoinBuildSpec::Make(data.schema(), data.keys(), /*keep_null_keys=*/true,
                                    std::vector<bool>{true, false});
    ASSERT_TRUE(spec.ok()) << spec.status().ToString();
    auto parts = MakeParts(data, *spec, nullptr, arrow::default_memory_pool());
    ASSERT_TRUE(parts.ok()) << parts.status().ToString();
    auto table = Assemble(*spec, *parts, executor, {}, nullptr);
    ASSERT_TRUE(table.ok()) << table.status().ToString();
    ASSERT_EQ((*table)->chunks().size(), 1U);
    ASSERT_EQ((*table)->null_chunks().size(), 1U);
    // The gathered path: a NullArray, which nothing reads because every reader asks retains().
    const auto& keyed = *(*table)->chunks().front();
    ASSERT_EQ(keyed.num_rows(), 1);
    EXPECT_EQ(keyed.column(1)->type_id(), arrow::Type::NA) << "the dropped id of a matched row";
    EXPECT_FALSE(keyed.column(0)->IsNull(0)) << "the key is retained whatever the set says";
    // The emitted path: the declared type, so the batch can leave the join unchanged, all NULL.
    const auto& retained = *(*table)->null_chunks().front();
    ASSERT_EQ(retained.num_rows(), 1);
    EXPECT_TRUE(retained.schema()->field(1)->type()->Equals(arrow::int64()))
        << "an emitted batch keeps its declared type: " << retained.schema()->ToString();
    EXPECT_TRUE(retained.column(1)->IsNull(0)) << "and reads NULL, as the matched row does";
    EXPECT_TRUE(retained.column(0)->IsNull(0)) << "the row is here because its key is NULL";
  }
}

TEST_F(JoinTableTest, RunsOutOfMemoryCleanly) {
  const auto pool = MakeThreadPool();
  const auto expect_oom = [](const arrow::Status& status) {
    EXPECT_TRUE(status.IsOutOfMemory()) << status.ToString();
  };
  for (const bool hashed : {false, true}) {
    SCOPED_TRACE(hashed);
    const BuildData data = ManyParts(4, hashed);
    const Probe probe = ManyPartsProbe(4, hashed);
    auto unlimited = BuildTable(data, nullptr);
    ASSERT_TRUE(unlimited.ok()) << unlimited.status().ToString();
    const Ids expected = Matches(**unlimited, probe);
    auto spec = JoinBuildSpec::Make(data.schema(), data.keys());
    ASSERT_TRUE(spec.ok());

    // A part past a small limit: OutOfMemory, the part unchanged, nothing left once it goes. Its
    // pool too: NULL keys and a selection need a bitmap.
    {
      MemoryBudget budget(1024);
      {
        JoinBuildPart part(*spec, &budget);
        expect_oom(part.Append(data.parts()[0][0], &budget));
        EXPECT_EQ(part.input_rows(), 0);
        EXPECT_EQ(part.num_rows(), 0);
        MemoryBudget empty(0);
        const std::vector<std::optional<bool>> keep(static_cast<std::size_t>(kRowsPerBatch), true);
        expect_oom(
            part.Append(Batch{.data = data.parts()[0][0].data, .selection = Bools(keep)}, &empty));
        EXPECT_EQ(part.input_rows(), 0);
      }
      EXPECT_EQ(budget.bytes_allocated(), 0);
    }
    // Without a limit a budget still counts: a part holds its rows' hashes, and a finished table
    // its row references, until it goes. Their Arrow buffers come from another pool here, so the
    // budget sees only what they reserve.
    {
      MemoryBudget budget(std::nullopt);
      {
        // One batch of many rows: their hashes are most of what the part reserves.
        std::vector<std::optional<int64_t>> keys(4096);
        std::ranges::iota(keys, int64_t{0});
        BuildData many({LogicalType::kBigInt});
        many.Add(0, {Int64s(keys)});
        JoinBuildPart part(*spec, &budget);
        ASSERT_TRUE(part.Append(many.parts()[0][0], arrow::default_memory_pool()).ok());
        ASSERT_EQ(part.num_rows(), 4096);
        EXPECT_GE(budget.bytes_allocated(), part.num_rows() * int64_t{sizeof(std::uint64_t)});
      }
      EXPECT_EQ(budget.bytes_allocated(), 0);
      {
        auto table = BuildTable(data, pool.get(), {}, &budget, arrow::default_memory_pool());
        ASSERT_TRUE(table.ok()) << table.status().ToString();
        ASSERT_GT((*table)->num_rows(), 0);
        EXPECT_GE(budget.bytes_allocated(), (*table)->num_rows() * int64_t{sizeof(JoinRowRef)});
        EXPECT_EQ(Matches(**table, probe), expected);
      }
      EXPECT_EQ(budget.bytes_allocated(), 0);
    }
    // A builder for absurdly many parts.
    {
      MemoryBudget budget(kGiB);
      expect_oom(JoinTableBuilder::Make(*spec, kGiB * 1024, nullptr, 1, &budget).status());
      expect_oom(
          JoinTableBuilder::Make(*spec, std::numeric_limits<int64_t>::max(), nullptr, 1, nullptr)
              .status());
      EXPECT_EQ(budget.bytes_allocated(), 0);
    }
    for (arrow::internal::Executor* executor : Executors(pool.get())) {
      // Every limit up to the one the build fits (in steps of 512 bytes; without an executor also
      // in steps of 16 bytes over the last 8 KiB, where Finish runs out): each failure is
      // OutOfMemory and gives everything back; the build gives the matches of an unlimited one.
      const auto build_within = [&](int64_t limit) {
        MemoryBudget budget(limit);
        bool built = false;
        {
          auto table = BuildTable(data, executor, {}, &budget, &budget);
          if (table.ok()) {
            built = true;
            EXPECT_EQ(Matches(**table, probe), expected);
            // A finished table holds its memory until it goes: with its chunks (buffers of the
            // budget's pool) kept, destroying it gives back at least its row references.
            const std::vector<std::shared_ptr<arrow::RecordBatch>> chunks = (*table)->chunks();
            const int64_t references = (*table)->num_rows() * int64_t{sizeof(JoinRowRef)};
            const int64_t held = budget.bytes_allocated();
            EXPECT_GT(references, 0);
            *table = nullptr;
            EXPECT_LE(budget.bytes_allocated(), held - references);
            EXPECT_FALSE(chunks.empty());  // still held here
          } else {
            expect_oom(table.status());
          }
        }
        EXPECT_EQ(budget.bytes_allocated(), 0) << limit;
        return built;
      };
      int64_t fits = 0;
      while (!build_within(fits)) {
        fits += 512;
        ASSERT_LT(fits, 64 * 1024 * 1024);
      }
      for (int64_t limit = std::max<int64_t>(0, fits - 8192); executor == nullptr && limit < fits;
           limit += 16) {
        build_within(limit);
      }
      // A full budget fails the first merge: Add returns the failure, or Merged() does once the
      // lanes run on the executor; every later call returns it too.
      {
        MemoryBudget budget(kGiB);
        auto parts = MakeParts(data, *spec, &budget, &budget);
        ASSERT_TRUE(parts.ok()) << parts.status().ToString();
        auto builder = JoinTableBuilder::Make(*spec, 4, executor, kThreads, &budget);
        ASSERT_TRUE(builder.ok());
        const int64_t pinned = kGiB - budget.bytes_allocated();
        ASSERT_TRUE(budget.Reserve(pinned).ok());
        const arrow::Status added = (*builder)->Add(0, (*parts)[0]);
        if (added.ok()) {
          EXPECT_NE(executor, nullptr);
          expect_oom((*builder)->Merged());
        } else {
          expect_oom(added);
        }
        expect_oom((*builder)->Add(1, (*parts)[1]));
        expect_oom((*builder)->Finish().status());
        builder->reset();
        parts->clear();
        budget.Release(pinned);
        EXPECT_EQ(budget.bytes_allocated(), 0);
      }
      // A budget that fills up once every part is merged fails Finish.
      {
        MemoryBudget budget(kGiB);
        auto parts = MakeParts(data, *spec, &budget, &budget);
        ASSERT_TRUE(parts.ok()) << parts.status().ToString();
        auto builder = JoinTableBuilder::Make(*spec, 4, executor, kThreads, &budget);
        ASSERT_TRUE(builder.ok());
        for (int64_t p = 0; p < 4; ++p) {
          ASSERT_TRUE((*builder)->Add(p, (*parts)[static_cast<std::size_t>(p)]).ok());
        }
        ASSERT_TRUE((*builder)->Merged().ok());
        const int64_t pinned = kGiB - budget.bytes_allocated();
        ASSERT_TRUE(budget.Reserve(pinned).ok());
        expect_oom((*builder)->Finish().status());
        budget.Release(pinned);
        builder->reset();
        parts->clear();
        EXPECT_EQ(budget.bytes_allocated(), 0);
      }
      // Under memory pressure the partitions are built one at a time: the same table.
      {
        MemoryBudget budget(kGiB);
        ASSERT_TRUE(budget.Reserve((kGiB / 2) + 1).ok());
        ASSERT_TRUE(budget.under_pressure());
        {
          auto table = BuildTable(data, executor, {}, &budget, &budget);
          ASSERT_TRUE(table.ok()) << table.status().ToString();
          EXPECT_EQ(Matches(**table, probe), expected);
          EXPECT_EQ(RowRefs(**table), RowRefs(**unlimited));
        }
        budget.Release((kGiB / 2) + 1);
        EXPECT_EQ(budget.bytes_allocated(), 0);
      }
    }
    // A probe whose pool runs out (NULL keys and a selection need a bitmap) fails, and the table
    // still answers the next probe.
    {
      std::vector<std::optional<int64_t>> keys;
      std::vector<std::optional<bool>> keep;
      keys.reserve(2000);
      keep.reserve(2000);
      for (int64_t i = 0; i < 2000; ++i) {
        keys.push_back(i % 9 == 0 ? std::nullopt
                                  : std::optional<int64_t>(hashed ? (i * 7919) + 3 : i));
        keep.emplace_back(i % 2 == 0);
      }
      const Probe big = Int64Probe(keys, Bools(keep));
      MemoryBudget tiny(64);
      std::vector<JoinMatches> out(keys.size());
      expect_oom((*unlimited)->Find(big.keys, big.selection.get(), &tiny, out));
      EXPECT_EQ(tiny.bytes_allocated(), 0);
      EXPECT_EQ(Matches(**unlimited, big), Reference(data, big));
    }
    // A selective probe (only its rows are hashed, through a copy of their keys) on every pool
    // limit up to the one it fits: OutOfMemory, then the matches.
    {
      std::vector<std::optional<int64_t>> keys;
      std::vector<std::optional<bool>> keep;
      keys.reserve(2000);
      keep.reserve(2000);
      for (int64_t i = 0; i < 2000; ++i) {
        keys.emplace_back(hashed ? (i * 7919) + 3 : i);
        keep.emplace_back(i % 5 == 0);
      }
      const Probe selective = Int64Probe(keys, Bools(keep));
      const Ids found = Reference(data, selective);
      std::vector<JoinMatches> out(keys.size());
      for (int64_t limit = 0;; limit += 64) {
        MemoryBudget budget(limit);
        const arrow::Status status =
            (*unlimited)->Find(selective.keys, selective.selection.get(), &budget, out);
        EXPECT_EQ(budget.bytes_allocated(), 0);
        if (status.ok()) {
          EXPECT_EQ(MatchIds(**unlimited, out), found);
          break;
        }
        expect_oom(status);
        ASSERT_LT(limit, 1024 * 1024);
      }
    }
  }
}

// A part the partitions cannot take (the executor's Submit throws std::bad_alloc, which the
// partition lanes report as OutOfMemory) fails the build, whichever parts came before it: every
// later Add returns that failure, in or out of order, and so do Merged() and Finish() (never a part
// "not added"); nothing is left in the budget once the builder and the parts go. A release that
// throws itself is in bad_alloc_test.cc.
TEST_F(JoinTableTest, APartThePartitionsCannotTakeFailsTheBuild) {
  const auto pool = MakeThreadPool();
  for (const bool hashed : {false, true}) {
    SCOPED_TRACE(hashed);
    const BuildData data = ManyParts(4, hashed);
    auto spec = JoinBuildSpec::Make(data.schema(), data.keys());
    ASSERT_TRUE(spec.ok());
    for (const std::vector<std::size_t>& order :
         {std::vector<std::size_t>{0, 1, 2, 3}, std::vector<std::size_t>{2, 3, 0, 1}}) {
      MemoryBudget budget(std::nullopt);
      {
        auto parts = MakeParts(data, *spec, &budget, &budget);
        ASSERT_TRUE(parts.ok()) << parts.status().ToString();
        // Part 0 is the first released: every lane is idle and gets a task, and lane 5's throws.
        ThrowingExecutor executor(pool.get(), /*throw_at=*/5);
        auto builder = JoinTableBuilder::Make(*spec, 4, &executor, kThreads, &budget);
        ASSERT_TRUE(builder.ok()) << builder.status().ToString();
        std::optional<arrow::Status> failure;
        for (const std::size_t part : order) {
          const arrow::Status added = (*builder)->Add(static_cast<int64_t>(part), (*parts)[part]);
          if (failure.has_value()) {
            EXPECT_EQ(added.ToString(), failure->ToString()) << part;
          } else if (part == 0) {
            EXPECT_TRUE(added.IsOutOfMemory()) << added.ToString();
            failure = added;
          } else {
            EXPECT_TRUE(added.ok()) << added.ToString();  // nothing released yet
          }
        }
        ASSERT_TRUE(failure.has_value());
        EXPECT_EQ((*builder)->Merged().ToString(), failure->ToString());
        EXPECT_EQ((*builder)->Finish().status().ToString(), failure->ToString());
        // Part 0's tasks only: no later part was released, and no table built.
        EXPECT_EQ(executor.spawns(), static_cast<int>(kJoinPartitions));
        builder->reset();
        parts->clear();
      }
      EXPECT_EQ(budget.bytes_allocated(), 0);
    }
  }
}

// A merge that fails on the executor fails the build as soon as it is known: an Add that releases
// only a part without rows, or nothing (out of order), returns it, and so does every later call,
// Merged(), Finish() and an Add after Finish() included.
TEST_F(JoinTableTest, AMergeFailureOnTheExecutorFailsEveryLaterCall) {
  const auto pool = MakeThreadPool();
  BuildData data({LogicalType::kBigInt});
  data.Add(0, {Int64s({1, 2, 3, 4})})
      .Add(1, {Int64s({std::nullopt, std::nullopt})})  // no row kept
      .Add(2, {Int64s({5, 6})})
      .Add(3, {Int64s({7, 8})});
  auto spec = JoinBuildSpec::Make(data.schema(), data.keys());
  ASSERT_TRUE(spec.ok());
  MemoryBudget budget(kGiB);
  {
    auto parts = MakeParts(data, *spec, &budget, &budget);
    ASSERT_TRUE(parts.ok()) << parts.status().ToString();
    auto builder = JoinTableBuilder::Make(*spec, 4, pool.get(), kThreads, &budget);
    ASSERT_TRUE(builder.ok()) << builder.status().ToString();
    const int64_t pinned = kGiB - budget.bytes_allocated();
    ASSERT_TRUE(budget.Reserve(pinned).ok());  // no room for the partitions' runs
    // Add only queues part 0's merges; they fail on the pool, which then goes idle.
    ASSERT_TRUE((*builder)->Add(0, (*parts)[0]).ok());
    pool->WaitForIdle();
    const arrow::Status failure = (*builder)->Add(1, (*parts)[1]);
    EXPECT_TRUE(failure.IsOutOfMemory()) << failure.ToString();
    EXPECT_EQ((*builder)->Add(3, (*parts)[3]).ToString(), failure.ToString());
    EXPECT_EQ((*builder)->Merged().ToString(), failure.ToString());
    EXPECT_EQ((*builder)->Add(2, (*parts)[2]).ToString(), failure.ToString());
    EXPECT_EQ((*builder)->Finish().status().ToString(), failure.ToString());
    EXPECT_EQ((*builder)->Add(2, (*parts)[2]).ToString(), failure.ToString());
    budget.Release(pinned);
    builder->reset();
    parts->clear();
  }
  EXPECT_EQ(budget.bytes_allocated(), 0);
}

TEST_F(JoinTableTest, BloomAllocationCheckUsesKeptKeysAndRemainingBudget) {
  BuildData data({LogicalType::kBigInt});
  data.Add(0, {Int64s({std::nullopt})});
  for (const bool null_equal : {false, true}) {
    MemoryBudget budget(kGiB);
    const auto spec =
        JoinBuildSpec::Make(data.schema(), data.keys(), false, {}, {null_equal}).ValueOrDie();
    const auto parts = MakeParts(data, spec).ValueOrDie();
    auto builder = JoinTableBuilder::Make(spec, 1, nullptr, 1, &budget).ValueOrDie();
    ASSERT_TRUE(builder->Add(0, parts.front()).ok());
    ASSERT_TRUE(builder->Merged().ok());
    const auto before = budget.bytes_allocated();
    EXPECT_EQ(builder->WouldAllocateBloom(), null_equal);
    EXPECT_EQ(budget.bytes_allocated(), before);
    EXPECT_EQ(builder->MakeKeyFilter().ValueOrDie() != nullptr, null_equal);

    MemoryReservation held;
    held.Reset(&budget);
    ASSERT_TRUE(held.Resize(kGiB - before).ok());
    EXPECT_FALSE(builder->WouldAllocateBloom());
    EXPECT_EQ(builder->MakeKeyFilter().ValueOrDie(), nullptr);
  }
}

TEST_F(JoinTableTest, RangePublicationRequiresCompleteBoundsAndOrdinaryEquality) {
  std::vector<std::optional<int64_t>> keys(KeyFilter::kMaxPublishedKeys + 1, 17);
  BuildData data({LogicalType::kBigInt});
  data.Add(0, {Int64s({std::nullopt, -9})}).Add(1, {Int64s(keys)});
  for (const bool null_equal : {false, true}) {
    const auto spec =
        JoinBuildSpec::Make(data.schema(), data.keys(), false, {}, {null_equal}).ValueOrDie();
    const auto parts = MakeParts(data, spec).ValueOrDie();
    auto builder = JoinTableBuilder::Make(spec, 2, nullptr, 1, nullptr).ValueOrDie();
    ASSERT_TRUE(builder->Add(1, parts[1]).ok());
    // Part 1 has arrived out of order. Its bounds have not yet been merged.
    const auto partial = builder->MakeKeyFilter(0).ValueOrDie();
    ASSERT_NE(partial, nullptr);
    EXPECT_FALSE(partial->range_only());
    EXPECT_TRUE(partial->MayHoldAKeyIn(17, 17));
    ASSERT_TRUE(builder->Add(0, parts[0]).ok());
    ASSERT_TRUE(builder->Merged().ok());
    const auto filter = builder->MakeKeyFilter(0).ValueOrDie();
    ASSERT_NE(filter, nullptr);
    EXPECT_EQ(filter->range_only(), !null_equal);
    EXPECT_EQ(filter->prunes_parts(), !null_equal);
    EXPECT_TRUE(filter->MayHoldAKeyIn(-9, -9));
    EXPECT_TRUE(filter->MayHoldAKeyIn(17, 17));
    EXPECT_EQ(filter->MayHoldAKeyIn(18, 19), null_equal);
  }
}

// ---- NULL-equal keys (ADR 0037's OJ5) ----

// A NULL-equal key compares IS NOT DISTINCT FROM: its NULLs are inserted and hashed, and a probe's
// NULL finds them, while a NULL in a key that compares `=` still matches nothing and is counted as
// before. A BIGINT key on both layouts' spans, a VARCHAR key, and two keys of which either or both
// are NULL-equal, with NULLs across parts, in sliced batches (validity at an offset) and under a
// selection, against the nested loops, on one thread and on the pool. A build holding a NULL in a
// NULL-equal key is hashed whatever its span; flags otherwise read as for `=` keys.
TEST_F(JoinTableTest, NullEqualKeysMatchANullToANull) {
  const auto pool = MakeThreadPool();
  const std::optional<int64_t> null;
  const std::optional<std::string> no_text;
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "serial" : "pool");
    for (const int64_t step : {1, 1000003}) {  // direct without a NULL, then hashed
      SCOPED_TRACE(step);
      for (const bool nulls : {true, false}) {
        SCOPED_TRACE(nulls ? "NULL keys" : "no NULL key");
        const std::optional<int64_t> maybe_null = nulls ? null : std::optional<int64_t>(5 * step);
        BuildData data({LogicalType::kBigInt});
        data.Add(0, {Int64s({0, maybe_null, step, maybe_null})})
            .Add(1, {Int64s({7, 2 * step, maybe_null, step, 9})}, nullptr, /*slice=*/1)
            .Add(1, {Int64s({maybe_null, 3 * step})}, Bools({true, true}));
        auto spec = JoinBuildSpec::Make(data.schema(), data.keys(), false, {}, {true});
        ASSERT_TRUE(spec.ok()) << spec.status().ToString();
        EXPECT_TRUE((*spec)->any_null_equal());
        EXPECT_TRUE((*spec)->null_equal(0));
        auto parts = MakeParts(data, *spec);
        ASSERT_TRUE(parts.ok()) << parts.status().ToString();
        auto table = Assemble(*spec, *parts, executor);
        ASSERT_TRUE(table.ok()) << table.status().ToString();
        const auto probe_array = Int64s({null, 0, step, 4, null, 2 * step, 3 * step, 5 * step});
        const Probe probe{.keys = {probe_array->Slice(1)}, .selection = nullptr};
        EXPECT_EQ(Matches(**table, probe), Reference(data, probe, {true}));
        const Probe selected{.keys = {probe_array},
                             .selection = Bools({false, true, true, true, true, true, true, true})};
        EXPECT_EQ(Matches(**table, selected), Reference(data, selected, {true}));
        EXPECT_EQ(Matches(**table, selected)[4].size(), nulls ? 4U : 0U);
        EXPECT_FALSE((*table)->has_null());
        EXPECT_EQ((*table)->null_key_rows(), 0);
        EXPECT_EQ((*table)->num_rows(), 9);
        EXPECT_FALSE((*table)->unique());  // NULL four times, or 5 * step four times
        EXPECT_EQ((*table)->layout(),
                  step == 1 && !nulls ? JoinTable::Layout::kDirect : JoinTable::Layout::kHashed);
      }
    }
    // The bytes under a NULL are no value: Arrow leaves them to whoever made the array, so NULLs
    // over different bytes are one key, and a NULL over a value's bytes is not that value.
    {
      const auto hidden = [](const std::vector<int64_t>& values, const std::vector<bool>& valid) {
        arrow::Int64Builder builder;
        EXPECT_TRUE(builder.AppendValues(values, valid).ok());
        auto array = builder.Finish();
        EXPECT_TRUE(array.ok());
        // AppendValues zeroes nothing under a NULL; the values are copied as given.
        return *array;
      };
      BuildData garbage({LogicalType::kBigInt});
      garbage.Add(0, {hidden({1, 99, 2, 98}, {true, false, true, false})})
          .Add(1, {hidden({97, 3}, {false, true})});
      auto garbage_spec = JoinBuildSpec::Make(garbage.schema(), garbage.keys(), false, {}, {true});
      ASSERT_TRUE(garbage_spec.ok()) << garbage_spec.status().ToString();
      auto garbage_parts = MakeParts(garbage, *garbage_spec);
      ASSERT_TRUE(garbage_parts.ok()) << garbage_parts.status().ToString();
      auto garbage_table = Assemble(*garbage_spec, *garbage_parts, executor);
      ASSERT_TRUE(garbage_table.ok()) << garbage_table.status().ToString();
      const Probe probe{.keys = {hidden({5, 77, 99, 1}, {false, false, true, true})},
                        .selection = nullptr};
      EXPECT_EQ(Matches(**garbage_table, probe), Reference(garbage, probe, {true}));
      EXPECT_EQ(Matches(**garbage_table, probe)[0].size(), 3U);  // every NULL, whatever its bytes
      EXPECT_TRUE(Matches(**garbage_table, probe)[2].empty());   // 99 is no NULL's value
      EXPECT_FALSE((*garbage_table)->unique());
    }
    // One NULL: unique, since a NULL repeats only with another.
    BuildData single({LogicalType::kBigInt});
    single.Add(0, {Int64s({1, null, 2})});
    auto spec = JoinBuildSpec::Make(single.schema(), single.keys(), false, {}, {true});
    ASSERT_TRUE(spec.ok()) << spec.status().ToString();
    auto parts = MakeParts(single, *spec);
    ASSERT_TRUE(parts.ok()) << parts.status().ToString();
    auto table = Assemble(*spec, *parts, executor);
    ASSERT_TRUE(table.ok()) << table.status().ToString();
    EXPECT_TRUE((*table)->unique());
    EXPECT_EQ((*table)->num_rows(), 3);

    // Two keys: a BIGINT and a VARCHAR, each `=` or NULL-equal.
    for (const std::vector<bool>& null_equal :
         {std::vector<bool>{true, true}, std::vector<bool>{false, true},
          std::vector<bool>{true, false}, std::vector<bool>{false, false}}) {
      SCOPED_TRACE(std::format("NULL-equal: {}, {}", null_equal[0], null_equal[1]));
      BuildData two({LogicalType::kBigInt, LogicalType::kVarchar});
      two.Add(0, {Int64s({1, null, 1, null, 2}), Strings({"a", "a", no_text, no_text, ""})})
          .Add(1, {Int64s({0, null, 1, null, 9}), Strings({"z", "a", no_text, no_text, "z"})},
               nullptr, /*slice=*/1);
      auto two_spec = JoinBuildSpec::Make(two.schema(), two.keys(), false, {}, null_equal);
      ASSERT_TRUE(two_spec.ok()) << two_spec.status().ToString();
      auto two_parts = MakeParts(two, *two_spec);
      ASSERT_TRUE(two_parts.ok()) << two_parts.status().ToString();
      auto two_table = Assemble(*two_spec, *two_parts, executor);
      ASSERT_TRUE(two_table.ok()) << two_table.status().ToString();
      const Probe both{.keys = {Int64s({1, null, 1, null, 2, null}),
                                Strings({"a", "a", no_text, no_text, "", "b"})},
                       .selection = nullptr};
      EXPECT_EQ(Matches(**two_table, both), Reference(two, both, null_equal));
      // The rows with a NULL in a key that compares `=` are left out and counted, as before.
      int64_t strict_nulls = 0;
      for (const auto& [number, text] : std::vector<std::pair<bool, bool>>{{false, false},
                                                                           {true, false},
                                                                           {false, true},
                                                                           {true, true},
                                                                           {false, false},
                                                                           {true, false},
                                                                           {false, true},
                                                                           {true, true}}) {
        strict_nulls += ((number && !null_equal[0]) || (text && !null_equal[1])) ? 1 : 0;
      }
      EXPECT_EQ((*two_table)->null_key_rows(), strict_nulls);
      EXPECT_EQ((*two_table)->has_null(), strict_nulls > 0);
      EXPECT_EQ((*two_table)->num_rows(), 8 - strict_nulls);
    }
  }
}

}  // namespace
}  // namespace antb1::exec
