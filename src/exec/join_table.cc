#include "antb1/exec/join_table.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <numeric>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/api.h>
#include <arrow/compute/api_vector.h>
#include <arrow/compute/exec.h>
#include <arrow/util/bit_util.h>
#include <arrow/util/bitmap_generate.h>

#include "antb1/common/check.h"
#include "antb1/common/narrow.h"
#include "antb1/exec/memory_budget.h"
#include "antb1/exec/operator.h"
#include "antb1/exec/profile.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/types.h"

#include "group_table.h"
#include "partition_lanes.h"
#include "row_mask.h"

namespace antb1::exec {

// A join's partition count is its own: kJoinPartitions sizes std::arrays, and nothing has measured
// it against GroupTable::kPartitions, which is now 32. The two are independent -- a join partitions
// its build rows, a GROUP BY its groups -- so there is no longer an invariant to assert here.

namespace {

// The most rows a build holds: rows are referenced by 32-bit positions.
constexpr std::uint64_t kMaxRows = std::numeric_limits<std::uint32_t>::max();
constexpr std::uint64_t kMaxCompositeFilterRows = 1'048'576;
// The low bits of a hash pick its partition, the bits above them its bucket.
constexpr unsigned kPartitionBits = 6;
static_assert((std::size_t{1} << kPartitionBits) == kJoinPartitions);
// How sparse the direct layout's index may be, in slots of 4 bytes per row of the build, and how
// much sparser it may be when the query can afford the memory. A filtered build keeps the whole key
// range it was selected from, so the move the join order makes to carry fewer rows -- reduce a
// relation before it joins -- is exactly what makes a key sparse, on the column it was densest on.
// The index stays the cheaper read far past the first bound and past any cache: at SF 100 a build
// of 40,045 rows spanning 1,000,000 (25 slots a row) answers 80M probes in 52ms direct against
// 884ms hashed, and one of 22.8M rows spanning 600M (26 slots a row, a 2.4 GB index) makes its
// query 17% faster. One dependent load beats a hash, a bucket load and a key compare whether or not
// either side fits in cache (ADR 0026's C5a).
constexpr std::uint64_t kDirectSlotsPerRow = 8;
// Past that the index is gigabytes the hashed layout would not spend, so the sparser rule is only
// taken when the budget can carry it: a build that would fail its budget on an index is better
// hashed than failed. At most an eighth of the limit and inside what is free (Affordable), and no
// bound at all when the query has no limit.
constexpr std::uint64_t kSparseDirectSlotsPerRow = 32;
constexpr int64_t kSparseDirectLimitShare = 8;

// Subtracting one sets exactly the zero bits below the first selected row.
int FirstMarkedBit(std::uint64_t bits) { return std::popcount((bits - 1) & ~bits); }

arrow::Status TooManyRows() {
  return arrow::Status::OutOfMemory("a join build of more than ", kMaxRows, " rows");
}

// body(), with std::bad_alloc (a container outside the budget's view) as OutOfMemory: no exception
// leaves the join table.
template <class Body>
auto NoBadAlloc(const char* what, const Body& body) -> decltype(body()) {
  try {
    return body();
  } catch (const std::bad_alloc&) {
    return arrow::Status::OutOfMemory("out of memory in ", what);
  }
}

// The bytes of a key value of `type`: its width, 0 for VARCHAR (binary).
int KeyWidth(const arrow::DataType& type) {
  return type.id() == arrow::Type::BINARY ? 0 : type.byte_width();
}

// Calls visit(T{}) with the C type of a direct key's values.
template <class Visit>
void VisitDirectType(plan::LogicalType type, const Visit& visit) {
  switch (type.id()) {
    case plan::LogicalType::kSmallInt:
      visit(std::int16_t{});
      break;
    case plan::LogicalType::kInteger:
    case plan::LogicalType::kDate:
      visit(std::int32_t{});
      break;
    case plan::LogicalType::kUSmallInt:
      visit(std::uint16_t{});
      break;
    default:  // BIGINT, TIMESTAMP
      visit(std::int64_t{});
      break;
  }
}

// Frees the memory of `values` (clear() keeps it).
template <class T>
void Free(std::vector<T>& values) {
  std::vector<T>().swap(values);
}

// Room for one more element in `values`, reserved on `memory` before it is allocated.
template <class T>
arrow::Status Room(std::vector<T>& values, MemoryReservation& memory) {
  if (values.size() < values.capacity()) {
    return arrow::Status::OK();
  }
  const std::size_t capacity = std::max<std::size_t>(16, 2 * values.capacity());
  ARROW_RETURN_NOT_OK(
      memory.Resize(memory.bytes() + Narrow<int64_t>((capacity - values.capacity()) * sizeof(T))));
  values.reserve(capacity);
  return arrow::Status::OK();
}

// Only the sparse index is subject to the share limit. The whole table must fit in the
// remaining budget, including row references and chunk metadata reserved with the index.
// As with OneAtATime, the budget can change before the reservation, which is the final gate.
bool Affordable(const MemoryBudget* budget, int64_t index_bytes, int64_t other_bytes) {
  if (budget == nullptr) {
    return true;
  }
  const std::optional<int64_t> limit = budget->limit();
  return !limit.has_value() || (index_bytes <= *limit / kSparseDirectLimitShare &&
                                other_bytes <= *limit - index_bytes - budget->bytes_allocated());
}

// Whether a build's partitions are built one at a time: the budget is under pressure, or would be
// with `extra` more bytes in use (what building every partition at once adds).
bool OneAtATime(const MemoryBudget* budget, int64_t extra) {
  if (budget == nullptr) {
    return false;
  }
  const std::optional<int64_t> limit = budget->limit();
  return limit.has_value() && budget->bytes_allocated() + extra > *limit / 2;
}

// The positions of the rows of `mask` (`rows` of them), as Take indices.
arrow::Result<std::shared_ptr<arrow::Array>> Positions(const RowMask& mask, int64_t rows,
                                                       arrow::MemoryPool* pool) {
  ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Buffer> buffer,
                        arrow::AllocateBuffer(rows * int64_t{sizeof(int64_t)}, pool));
  const std::span<int64_t> positions = buffer->mutable_span_as<int64_t>();
  std::size_t next = 0;
  mask.ForEachRun([&](int64_t position, int64_t count) {
    for (int64_t row = position; row < position + count; ++row) {
      positions[next++] = row;
    }
  });
  return std::make_shared<arrow::Int64Array>(rows, std::move(buffer));
}

// The hashes (KeyHashes) of the rows of a RowMask: hashes[i] is the mask's i-th row's when
// `compact`, else hashes[row] is row `row`'s for every row.
struct RowHashes {
  std::vector<std::uint64_t> hashes;
  bool compact = false;
};

// The hashes of the rows of `mask` (`rows` of them) over `keys`, reserved on `scratch`. When the
// mask keeps at most a quarter of the rows, only those rows' keys are hashed, through a copy of
// them (one Take per key), which leaves every hash as it is.
arrow::Result<RowHashes> HashRows(std::span<const std::shared_ptr<arrow::Array>> keys,
                                  const RowMask& mask, int64_t rows, arrow::MemoryPool* pool,
                                  MemoryReservation& scratch) {
  const int64_t length = mask.length();
  const bool compact = rows <= length / 4;
  ARROW_RETURN_NOT_OK(scratch.Resize(scratch.bytes() +
                                     ((compact ? rows : length) * int64_t{sizeof(std::uint64_t)})));
  std::vector<arrow::Datum> columns;
  columns.reserve(keys.size());
  if (!compact) {
    for (const std::shared_ptr<arrow::Array>& key : keys) {
      columns.emplace_back(key);
    }
    ARROW_ASSIGN_OR_RAISE(std::vector<std::uint64_t> hashes,
                          KeyHashes(arrow::compute::ExecBatch(std::move(columns), length)));
    return RowHashes{.hashes = std::move(hashes), .compact = false};
  }
  ARROW_ASSIGN_OR_RAISE(const std::shared_ptr<arrow::Array> positions, Positions(mask, rows, pool));
  arrow::compute::ExecContext kernels(pool);
  for (const std::shared_ptr<arrow::Array>& key : keys) {
    ARROW_ASSIGN_OR_RAISE(
        arrow::Datum taken,
        arrow::compute::Take(key, positions, arrow::compute::TakeOptions::NoBoundsCheck(),
                             &kernels));
    columns.push_back(std::move(taken));
  }
  ARROW_ASSIGN_OR_RAISE(std::vector<std::uint64_t> hashes,
                        KeyHashes(arrow::compute::ExecBatch(std::move(columns), rows)));
  return RowHashes{.hashes = std::move(hashes), .compact = true};
}

// Widens [min, max] over the values of `array` and appends them to `values` when it is not null.
template <class ArrayType>
void CollectValues(const arrow::Array& array, std::vector<Int128>* values,
                   std::optional<Int128>& min, std::optional<Int128>& max) {
  const auto& typed = static_cast<const ArrayType&>(array);
  for (int64_t row = 0; row < typed.length(); ++row) {
    if (typed.IsNull(row)) {
      continue;  // AppendNullKeys keeps NULL-keyed rows out of the pieces; skipped, not trusted
    }
    const Int128 value = typed.Value(row);
    if (!min.has_value() || value < *min) {
      min = value;
    }
    if (!max.has_value() || value > *max) {
      max = value;
    }
    if (values != nullptr) {
      values->push_back(value);
    }
  }
}

// The key values of one piece of a build, for KeyFilter::PublishKeys: in the engine's own domain,
// which is the domain Table::part_stats reports a part's statistics in, because the two are
// compared directly and nothing converts between them. False for an array whose values are not
// integers there, which publishes nothing and so rules out no part.
bool CollectKeyValues(const arrow::Array& keys, std::vector<Int128>* values,
                      std::optional<Int128>& min, std::optional<Int128>& max) {
  switch (keys.type_id()) {
    case arrow::Type::INT16:
      CollectValues<arrow::Int16Array>(keys, values, min, max);
      return true;
    case arrow::Type::UINT16:
      CollectValues<arrow::UInt16Array>(keys, values, min, max);
      return true;
    case arrow::Type::INT32:
      CollectValues<arrow::Int32Array>(keys, values, min, max);
      return true;
    case arrow::Type::INT64:
      CollectValues<arrow::Int64Array>(keys, values, min, max);
      return true;
    case arrow::Type::DATE32:
      CollectValues<arrow::Date32Array>(keys, values, min, max);
      return true;
    default:
      return false;
  }
}

// Calls visit(row, hash) for every row of `mask`, in order.
template <class Visit>
void ForEachRowHash(const RowMask& mask, const RowHashes& hashed, const Visit& visit) {
  std::size_t i = 0;
  mask.ForEachRun([&](int64_t position, int64_t count) {
    for (int64_t row = position; row < position + count; ++row) {
      const std::size_t at = hashed.compact ? i : static_cast<std::size_t>(row);
      ++i;
      visit(row, hashed.hashes[at]);
    }
  });
}

bool UseCompositeFilter(const KeyFilter& filter, const RowMask& mask, const RowHashes& hashed,
                        ProfileNode* profile) {
  constexpr std::size_t kSamples = 32;
  constexpr std::size_t kMinSamples = 8;
  const std::size_t stride = hashed.hashes.size() / kSamples;
  const auto decide = [&](bool use, std::string_view reason, std::size_t sampled = 0,
                          std::size_t rejected = 0) {
    if (profile != nullptr && profile->choices() != nullptr) {
      TraceChoice(profile, "runtime", "composite_filter",
                  use ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected, reason,
                  {{"stride", stride},
                   {"min_stride", 4},
                   {"sampled", sampled},
                   {"min_samples", kMinSamples},
                   {"rejected", rejected},
                   {"min_rejected", ((sampled * 3) + 3) / 4}});
    }
    return use;
  };
  if (stride < 4) {
    return decide(false, "short_batch");
  }
  std::size_t sampled = 0;
  std::size_t rejected = 0;
  for (std::size_t i = 0; i < kSamples; ++i) {
    const std::size_t at = (i * stride) + (stride / 2);
    if (hashed.compact || mask.selected(Narrow<int64_t>(at))) {
      ++sampled;
      if (!filter.MayContain(hashed.hashes[at])) {
        ++rejected;
      }
    }
  }
  if (sampled < kMinSamples) {
    return decide(false, "small_sample", sampled, rejected);
  }
  const bool use = rejected * 4 >= sampled * 3;
  return decide(use, use ? "selective" : "low_rejection", sampled, rejected);
}

// Grouping keys occupy the leading output positions, regardless of their positions
// before aggregation. A window only appends fields. Follow plain projections back
// by position, rejecting constants and any key that no longer names a group column.
bool CoversGroupedPair(const plan::LogicalNode* source, std::span<const plan::BoundColumn> keys) {
  if (source == nullptr || keys.size() != 2 || !std::ranges::all_of(keys, [](const auto& key) {
        return plan::IsInteger(key.type) || key.type == plan::LogicalType::kDate;
      })) {
    return false;
  }
  std::array positions{keys[0].index, keys[1].index};
  while (source != nullptr) {
    if (const auto* window = std::get_if<plan::WindowNode>(source)) {
      source = window->input.get();
    } else if (const auto* project = std::get_if<plan::ProjectNode>(source)) {
      for (std::size_t i = 0; i < positions.size(); ++i) {
        const auto at = TryNarrow<std::size_t>(positions[i]);
        if (!at || *at >= project->columns.size() ||
            (!project->constants.empty() &&
             (*at >= project->constants.size() || project->constants[*at])) ||
            project->columns[*at].type != keys[i].type) {
          return false;
        }
        positions[i] = project->columns[*at].index;
      }
      source = project->input.get();
    } else {
      const auto* group = std::get_if<plan::GroupAggregateNode>(source);
      if (group == nullptr || group->keys.size() != 2 || positions[0] == positions[1]) {
        return false;
      }
      for (std::size_t i = 0; i < positions.size(); ++i) {
        const auto at = TryNarrow<std::size_t>(positions[i]);
        if (!at || *at >= group->keys.size() || group->keys[*at].type != keys[i].type) {
          return false;
        }
      }
      return true;
    }
  }
  return false;
}

}  // namespace

// ---- JoinBuildSpec ----

JoinBuildSpec::JoinBuildSpec(std::shared_ptr<arrow::Schema> schema,
                             std::vector<plan::BoundColumn> keys, bool direct_candidate,
                             bool keep_null_keys, std::vector<bool> retain,
                             std::vector<bool> null_equal, bool proven_unique)
    : schema_(std::move(schema)),
      keys_(std::move(keys)),
      retain_(std::move(retain)),
      null_equal_(std::move(null_equal)),
      direct_candidate_(direct_candidate),
      keep_null_keys_(keep_null_keys),
      proven_unique_(proven_unique) {}

arrow::Result<std::shared_ptr<const JoinBuildSpec>> JoinBuildSpec::Make(
    std::shared_ptr<arrow::Schema> schema, std::vector<plan::BoundColumn> keys, bool keep_null_keys,
    std::vector<bool> retain, std::vector<bool> null_equal, const plan::LogicalNode* source) {
  return NoBadAlloc("a join build", [&] -> arrow::Result<std::shared_ptr<const JoinBuildSpec>> {
    if (schema == nullptr) {
      return arrow::Status::Invalid("a join build without a schema");
    }
    if (keys.empty()) {
      return arrow::Status::Invalid("a join build without keys");
    }
    if (!null_equal.empty() && null_equal.size() != keys.size()) {
      return arrow::Status::Invalid("a join build of ", keys.size(), " keys with ",
                                    null_equal.size(), " NULL-equal flags");
    }
    if (std::ranges::none_of(null_equal, std::identity{})) {
      null_equal.clear();  // every key compares `=`: the build every join took before
    }
    for (const plan::BoundColumn& key : keys) {
      if (key.index < 0 || key.index >= schema->num_fields()) {
        return arrow::Status::Invalid("join key outside its input");
      }
      // A key type that came to be allowed with an equality other than KeysEqual's bytes (DOUBLE's
      // -0.0 = 0.0, say) must also make hash_join.cc's KeyEqualityIsBytewise false for it.
      if (key.type == plan::LogicalType::kDouble || key.type == plan::LogicalType::kBoolean) {
        return arrow::Status::Invalid("a join key of type ", plan::ToString(key.type));
      }
      const std::shared_ptr<arrow::DataType>& type = schema->field(key.index)->type();
      if (!type->Equals(plan::ToArrow(key.type))) {
        return arrow::Status::Invalid("join key of type ", type->ToString(), " declared as ",
                                      plan::ToString(key.type));
      }
    }
    // A key is kept whatever the caller said: the build hashes it and the direct layout reads it.
    // A set of the wrong width is a planner bug, not a NotImplemented.
    if (!retain.empty()) {
      if (retain.size() != static_cast<std::size_t>(schema->num_fields())) {
        return arrow::Status::Invalid("a join build's retain set has ", retain.size(),
                                      " entries for ", schema->num_fields(), " fields");
      }
      for (const plan::BoundColumn& key : keys) {
        retain[static_cast<std::size_t>(key.index)] = true;
      }
      if (std::ranges::all_of(retain, std::identity{})) {
        retain.clear();  // nothing to drop: take the path every build took before
      }
    }
    bool direct = false;
    if (keys.size() == 1) {
      switch (keys.front().type.id()) {
        case plan::LogicalType::kSmallInt:
        case plan::LogicalType::kInteger:
        case plan::LogicalType::kBigInt:
        case plan::LogicalType::kUSmallInt:
        case plan::LogicalType::kDate:
        case plan::LogicalType::kTimestamp:
          direct = true;
          break;
        default:
          break;
      }
    }
    const bool proven_unique = null_equal.empty() && CoversGroupedPair(source, keys);
    return std::shared_ptr<const JoinBuildSpec>(
        new JoinBuildSpec(std::move(schema), std::move(keys), direct, keep_null_keys,
                          std::move(retain), std::move(null_equal), proven_unique));
  });
}

arrow::Result<std::shared_ptr<const JoinBuildSpec>> JoinBuildSpec::Keyless(
    std::shared_ptr<arrow::Schema> schema, std::vector<bool> retain) {
  if (schema == nullptr) {
    return arrow::Status::Invalid("a join build without a schema");
  }
  if (!retain.empty() && std::cmp_not_equal(retain.size(), schema->num_fields())) {
    return arrow::Status::Invalid("a join build retaining ", retain.size(), " of ",
                                  schema->num_fields(), " columns");
  }
  return NoBadAlloc("a join build", [&] -> arrow::Result<std::shared_ptr<const JoinBuildSpec>> {
    return std::shared_ptr<const JoinBuildSpec>(new JoinBuildSpec(std::move(schema), {},
                                                                  /*direct_candidate=*/false,
                                                                  /*keep_null_keys=*/false,
                                                                  std::move(retain),
                                                                  /*null_equal=*/{}));
  });
}

// ---- JoinBuildPart ----

JoinBuildPart::JoinBuildPart(std::shared_ptr<const JoinBuildSpec> spec, MemoryBudget* budget)
    : spec_(std::move(spec)), budget_(budget) {
  ANTB1_CHECK(spec_ != nullptr);
  packed_integer_pair_ =
      spec_->keys().size() == 2 && !spec_->any_null_equal() &&
      std::ranges::all_of(spec_->keys(), [](const auto& key) {
        return key.type == plan::LogicalType::kInteger || key.type == plan::LogicalType::kBigInt;
      });
  memory_.Reset(budget);
}

JoinBuildPart::~JoinBuildPart() = default;

int64_t JoinBuildPart::MemoryUsage(std::size_t capacity, std::size_t null_capacity) const {
  return Narrow<int64_t>((capacity * sizeof(Piece)) +
                         (null_capacity * sizeof(std::shared_ptr<arrow::RecordBatch>))) +
         hash_bytes_;
}

arrow::Status JoinBuildPart::Append(const Batch& batch, arrow::MemoryPool* pool) {
  const std::size_t retained = null_pieces_.size();
  arrow::Status status = NoBadAlloc("a join build", [&] { return AppendRows(batch, pool); });
  if (!status.ok()) {
    // The rows whose keys are NULL are retained before the keyed ones, so a failure among those
    // leaves a batch of this very call behind -- and the part must be unchanged. Dropping it also
    // gives its Arrow buffers back, which the reservation below does not cover: they are charged to
    // the pool by the Take that made them.
    null_pieces_.resize(retained);
    // Gives back what the batch reserved (shrinking never fails); its rows were not kept. Both
    // capacities, or the reservation keeps the room the batch asked for in the other store.
    status &= memory_.Resize(MemoryUsage(pieces_.capacity(), null_pieces_.capacity()));
  }
  return status;
}

arrow::Status JoinBuildPart::AppendNullKeys(const Batch& batch, int64_t remaining,
                                            arrow::MemoryPool* pool) {
  if (!spec_->keep_null_keys() || remaining == 0) {
    return arrow::Status::OK();  // not asked for, or every selected row has its keys
  }
  const arrow::RecordBatch& data = *batch.data;
  const int64_t length = data.num_rows();
  // The rows that are selected, exactly: RowMask folds a selection's values and its validity, so a
  // NULL in a selection counts as false here just as it does in Batch::selected_rows. Walking the
  // selected rows and testing the keys costs O(selected); walking the gaps between the key mask's
  // own runs would cost O(length) and would have to re-derive what a selection's NULL means.
  //
  // The walk is a bitmap read per row, measured at 0.415 ns on this host, and it only happens when
  // a key really has a NULL -- `remaining` is 0 otherwise, which is the common case, including for
  // every TPC-H-derived query. The build it walks is also the small side by construction, since the
  // planner only moves to this side when the other is several times larger: 2.9 ms for a 7.1M-row
  // build, 0.01% of the query that build belongs to. Reading each key's validity bitmap in runs
  // instead would be faster still and is not worth the arithmetic in a path this exact.
  ARROW_ASSIGN_OR_RAISE(
      const RowMask selected,
      RowMask::Make(std::span<const arrow::Array* const>{}, batch.selection.get(), length, pool));
  ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Buffer> index_buffer,
                        arrow::AllocateBuffer(remaining * int64_t{sizeof(std::uint32_t)}, pool));
  const std::span<std::uint32_t> indices = index_buffer->mutable_span_as<std::uint32_t>();
  int64_t found = 0;
  selected.ForEachRun([&](int64_t position, int64_t count) {
    for (int64_t row = position; row < position + count && found < remaining; ++row) {
      bool null_key = false;
      for (std::size_t k = 0; k < spec_->keys().size() && !null_key; ++k) {
        null_key = !spec_->null_equal(k) && data.column(spec_->keys()[k].index)->IsNull(row);
      }
      if (null_key) {
        indices[static_cast<std::size_t>(found)] = Narrow<std::uint32_t>(row);
        ++found;
      }
    }
  });
  // `remaining` came from the mask, which counts the same rows: a mismatch is a programming error
  // in one of the two, and emitting a short batch would silently drop build rows.
  ANTB1_CHECK(found == remaining);
  const std::size_t capacity = null_pieces_.size() < null_pieces_.capacity()
                                   ? null_pieces_.capacity()
                                   : std::max<std::size_t>(4, 2 * null_pieces_.capacity());
  ARROW_RETURN_NOT_OK(memory_.Resize(MemoryUsage(pieces_.capacity(), capacity)));
  null_pieces_.reserve(capacity);
  arrow::compute::ExecContext kernels(pool);
  const auto index_array = std::make_shared<arrow::UInt32Array>(remaining, index_buffer);
  // A column the build does not retain is not taken here either. These pieces are EMITTED rather
  // than gathered from (`NextNullKeyed` hands the batch on as it is), so the stand-in has to be of
  // the declared type rather than the `null` one a keyed chunk uses -- which costs one all-NULL
  // array of the NULL-keyed rows, and those are the rows a build keeps only to emit as unmatched.
  //
  // Worth doing for the consistency more than the bytes: without it the same column reads NULL for
  // a row that matched and its real value for one that did not, which nothing above the join looks
  // at today and which would be a trap for whatever looks first.
  if (!spec_->retains_all()) {
    arrow::ArrayVector arrays;
    arrays.reserve(static_cast<std::size_t>(batch.data->num_columns()));
    for (int c = 0; c < batch.data->num_columns(); ++c) {
      if (!spec_->retains(c)) {
        ARROW_ASSIGN_OR_RAISE(
            std::shared_ptr<arrow::Array> null,
            arrow::MakeArrayOfNull(batch.data->schema()->field(c)->type(), remaining, pool));
        arrays.push_back(std::move(null));
        continue;
      }
      ARROW_ASSIGN_OR_RAISE(
          const arrow::Datum one,
          arrow::compute::Take(batch.data->column(c), index_array,
                               arrow::compute::TakeOptions::NoBoundsCheck(), &kernels));
      arrays.push_back(one.make_array());
    }
    null_pieces_.push_back(
        arrow::RecordBatch::Make(batch.data->schema(), remaining, std::move(arrays)));
    return arrow::Status::OK();
  }
  ARROW_ASSIGN_OR_RAISE(
      const arrow::Datum taken,
      arrow::compute::Take(batch.data, index_array, arrow::compute::TakeOptions::NoBoundsCheck(),
                           &kernels));
  null_pieces_.push_back(taken.record_batch());
  return arrow::Status::OK();
}

arrow::Status JoinBuildPart::AppendRows(const Batch& batch, arrow::MemoryPool* pool) {
  if (batch.end()) {
    return arrow::Status::Invalid("the end of a join build input appended as rows");
  }
  const arrow::RecordBatch& data = *batch.data;
  if (!data.schema()->Equals(*spec_->schema(), /*check_metadata=*/false)) {
    return arrow::Status::Invalid("join build input with another schema");
  }
  const int64_t length = data.num_rows();
  if (batch.selection != nullptr && batch.selection->length() != length) {
    return arrow::Status::Invalid("a join build selection of ", batch.selection->length(),
                                  " rows over ", length, " rows");
  }
  const int64_t selected = batch.selected_rows();
  if (selected == 0) {
    return arrow::Status::OK();
  }
  if (std::cmp_greater(length, kMaxRows)) {
    return TooManyRows();
  }
  std::vector<std::shared_ptr<arrow::Array>> keys;
  std::vector<const arrow::Array*> key_arrays;
  keys.reserve(spec_->keys().size());
  key_arrays.reserve(spec_->keys().size());
  for (std::size_t k = 0; k < spec_->keys().size(); ++k) {
    keys.push_back(data.column(spec_->keys()[k].index));
    if (!spec_->null_equal(k)) {  // a NULL in a NULL-equal key is a value of it: the row is kept
      key_arrays.push_back(keys.back().get());
    }
  }
  ARROW_ASSIGN_OR_RAISE(const RowMask mask,
                        RowMask::Make(key_arrays, batch.selection.get(), length, pool));
  const int64_t kept = mask.CountRows();
  if (spec_->keys().empty()) {
    return AppendKeyless(batch, mask, kept, pool);
  }
  if (kept == 0) {
    // Every selected row has a NULL key. The counters move only after the last fallible call, so a
    // failed retention leaves the part unchanged.
    ARROW_RETURN_NOT_OK(AppendNullKeys(batch, selected, pool));
    input_rows_ += selected;
    null_key_rows_ += selected;
    return arrow::Status::OK();
  }
  // Before the keyed rows, so that a failure here leaves no piece behind either. The rows with a
  // NULL key are the selected ones the mask dropped; `kept == selected` means there are none and
  // nothing is walked.
  ARROW_RETURN_NOT_OK(AppendNullKeys(batch, selected - kept, pool));
  MemoryReservation scratch;  // the hashes of the batch, given back on return
  scratch.Reset(budget_);
  ARROW_ASSIGN_OR_RAISE(const RowHashes hashed, HashRows(keys, mask, kept, pool, scratch));

  // The rows in partition order (a stable counting sort), with one Take of every column.
  Piece piece;
  ForEachRowHash(mask, hashed, [&piece](int64_t /*row*/, std::uint64_t hash) {
    ++piece.start[(hash % kJoinPartitions) + 1];
  });
  std::partial_sum(piece.start.begin(), piece.start.end(), piece.start.begin());
  const std::size_t capacity = pieces_.size() < pieces_.capacity()
                                   ? pieces_.capacity()
                                   : std::max<std::size_t>(4, 2 * pieces_.capacity());
  const int64_t hash_bytes = kept * int64_t{sizeof(std::uint64_t)};
  ARROW_RETURN_NOT_OK(memory_.Resize(MemoryUsage(capacity, null_pieces_.capacity()) + hash_bytes));
  pieces_.reserve(capacity);
  piece.hashes.resize(static_cast<std::size_t>(kept));
  ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Buffer> index_buffer,
                        arrow::AllocateBuffer(kept * int64_t{sizeof(std::uint32_t)}, pool));
  const std::span<std::uint32_t> indices = index_buffer->mutable_span_as<std::uint32_t>();
  std::array<std::uint32_t, kJoinPartitions> next{};
  std::ranges::copy(std::span(piece.start).first<kJoinPartitions>(), next.begin());
  ForEachRowHash(mask, hashed, [&](int64_t row, std::uint64_t hash) {
    const std::uint32_t at = next[hash % kJoinPartitions]++;
    indices[at] = Narrow<std::uint32_t>(row);
    piece.hashes[at] = hash;
  });
  arrow::compute::ExecContext kernels(pool);
  const auto index_array = std::make_shared<arrow::UInt32Array>(kept, index_buffer);
  // A column the build does not retain is not taken at all: `Take` copies every column it is given
  // into partition order, so skipping one costs neither the copy nor the bytes -- and it is the
  // only place early enough to matter, a drop made when the table is built having already paid for
  // both. The batch keeps its width, a NullArray standing in, so a JoinRowRef and a key index are
  // unchanged and reading a dropped column aborts in ChunkColumns rather than answering a NULL.
  if (!spec_->retains_all()) {
    arrow::FieldVector fields;
    arrow::ArrayVector arrays;
    fields.reserve(static_cast<std::size_t>(batch.data->num_columns()));
    arrays.reserve(static_cast<std::size_t>(batch.data->num_columns()));
    for (int c = 0; c < batch.data->num_columns(); ++c) {
      if (!spec_->retains(c)) {
        fields.push_back(batch.data->schema()->field(c)->WithType(arrow::null()));
        arrays.push_back(std::make_shared<arrow::NullArray>(kept));
        continue;
      }
      ARROW_ASSIGN_OR_RAISE(
          const arrow::Datum one,
          arrow::compute::Take(batch.data->column(c), index_array,
                               arrow::compute::TakeOptions::NoBoundsCheck(), &kernels));
      fields.push_back(batch.data->schema()->field(c));
      arrays.push_back(one.make_array());
    }
    piece.rows =
        arrow::RecordBatch::Make(arrow::schema(std::move(fields)), kept, std::move(arrays));
  } else {
    ARROW_ASSIGN_OR_RAISE(
        const arrow::Datum taken,
        arrow::compute::Take(batch.data, index_array, arrow::compute::TakeOptions::NoBoundsCheck(),
                             &kernels));
    piece.rows = taken.record_batch();
  }

  // Whether a kept row has a NULL in a NULL-equal key: then the table is hashed (JoinTable::Build).
  bool null_equal_nulls = false;
  for (std::size_t k = 0; k < spec_->keys().size(); ++k) {
    null_equal_nulls =
        null_equal_nulls ||
        (spec_->null_equal(k) && piece.rows->column(spec_->keys()[k].index)->null_count() > 0);
  }
  // The smallest and largest key of a direct candidate (every kept key is a value), unless it holds
  // a NULL, whose bytes are no value: a table with one is not direct.
  int64_t lowest = min_key_;
  int64_t highest = max_key_;
  if (spec_->direct_candidate() && !null_equal_nulls) {
    const plan::BoundColumn& key = spec_->keys().front();
    const arrow::ArrayData& values = *piece.rows->column_data(key.index);
    VisitDirectType(key.type, [&]<class T>(T /*type*/) {
      const std::span<const T> taken_keys(values.GetValues<T>(1), static_cast<std::size_t>(kept));
      const auto [low, high] = std::ranges::minmax(taken_keys);
      lowest = low;
      highest = high;
    });
    if (num_rows_ > 0) {
      lowest = std::min(lowest, min_key_);
      highest = std::max(highest, max_key_);
    }
  }
  min_key_ = lowest;
  max_key_ = highest;
  // Check only inserted rows, while the part's newly taken columns are hot. INTEGER
  // already fits. A single wider BIGINT makes the whole table use ordinary hashes.
  if (packed_integer_pair_) {
    for (const auto& key : spec_->keys()) {
      if (key.type == plan::LogicalType::kBigInt) {
        const auto* values = piece.rows->column_data(key.index)->GetValues<int64_t>(1);
        if (!std::ranges::all_of(std::span(values, Narrow<std::size_t>(kept)),
                                 [](int64_t value) { return std::in_range<int32_t>(value); })) {
          packed_integer_pair_ = false;
          break;
        }
      }
    }
  }
  holds_null_equal_nulls_ = holds_null_equal_nulls_ || null_equal_nulls;
  pieces_.push_back(std::move(piece));
  hash_bytes_ += hash_bytes;
  input_rows_ += selected;
  null_key_rows_ += selected - kept;
  num_rows_ += kept;
  return arrow::Status::OK();
}

arrow::Status JoinBuildPart::AppendKeyless(const Batch& batch, const RowMask& mask, int64_t kept,
                                           arrow::MemoryPool* pool) {
  // Nothing hashes, partitions or probes a keyless build's rows (ADR 0040: a one-row join's, or a
  // nested loop's, whose probe takes every row), so they all go to partition 0 in the order they
  // came, with no hash: the table then lists them in (part, row) order without a directory.
  const arrow::RecordBatch& data = *batch.data;
  const int64_t length = data.num_rows();
  Piece piece;
  std::fill(piece.start.begin() + 1, piece.start.end(), Narrow<std::uint32_t>(kept));
  const std::size_t capacity = pieces_.size() < pieces_.capacity()
                                   ? pieces_.capacity()
                                   : std::max<std::size_t>(4, 2 * pieces_.capacity());
  ARROW_RETURN_NOT_OK(memory_.Resize(MemoryUsage(capacity, null_pieces_.capacity())));
  pieces_.reserve(capacity);
  // The selected rows, taken once; a batch of which every row is selected is kept as it is, its
  // arrays shared rather than copied.
  std::shared_ptr<arrow::UInt32Array> index_array;
  if (kept < length) {
    ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Buffer> index_buffer,
                          arrow::AllocateBuffer(kept * int64_t{sizeof(std::uint32_t)}, pool));
    const std::span<std::uint32_t> indices = index_buffer->mutable_span_as<std::uint32_t>();
    std::size_t at = 0;
    mask.ForEachRun([&](int64_t position, int64_t count) {
      for (int64_t row = position; row < position + count; ++row) {
        indices[at++] = Narrow<std::uint32_t>(row);
      }
    });
    index_array = std::make_shared<arrow::UInt32Array>(kept, std::move(index_buffer));
  }
  arrow::compute::ExecContext kernels(pool);
  arrow::FieldVector fields;
  arrow::ArrayVector arrays;
  fields.reserve(static_cast<std::size_t>(data.num_columns()));
  arrays.reserve(static_cast<std::size_t>(data.num_columns()));
  for (int c = 0; c < data.num_columns(); ++c) {
    if (!spec_->retains(c)) {  // a NullArray stands in, as in a keyed build (AppendRows)
      fields.push_back(data.schema()->field(c)->WithType(arrow::null()));
      arrays.push_back(std::make_shared<arrow::NullArray>(kept));
      continue;
    }
    fields.push_back(data.schema()->field(c));
    if (index_array == nullptr) {
      arrays.push_back(data.column(c));
      continue;
    }
    ARROW_ASSIGN_OR_RAISE(
        const arrow::Datum one,
        arrow::compute::Take(data.column(c), index_array,
                             arrow::compute::TakeOptions::NoBoundsCheck(), &kernels));
    arrays.push_back(one.make_array());
  }
  piece.rows =
      spec_->retains_all()
          ? arrow::RecordBatch::Make(data.schema(), kept, std::move(arrays))
          : arrow::RecordBatch::Make(arrow::schema(std::move(fields)), kept, std::move(arrays));
  pieces_.push_back(std::move(piece));
  input_rows_ += kept;
  num_rows_ += kept;
  return arrow::Status::OK();
}

// ---- JoinTable ----

arrow::Result<std::unique_ptr<JoinMarks>> JoinMarks::Make(int64_t rows, MemoryBudget* budget) {
  ANTB1_CHECK(rows >= 0);
  auto marks = std::unique_ptr<JoinMarks>(new JoinMarks());
  marks->memory_.Reset(budget);
  const int64_t words = (rows + 63) / 64;
  ARROW_RETURN_NOT_OK(marks->memory_.Resize(words * static_cast<int64_t>(sizeof(std::uint64_t))));
  // Value-initialized, so every bit starts clear.
  marks->words_ = std::vector<std::atomic<std::uint64_t>>(static_cast<std::size_t>(words));
  marks->rows_ = rows;
  return marks;
}

void JoinMarks::Mark(std::uint32_t row) {
  ANTB1_CHECK(std::cmp_less(row, rows_));
  std::atomic<std::uint64_t>& word = words_[row / 64];
  const std::uint64_t bit = std::uint64_t{1} << (row % 64);
  // Most probe rows of a right-direction join share a build row with an earlier one -- that is why
  // the join builds on this side -- so the load spares the read-modify-write almost every time.
  // Measured 2026-10-15 against marking unconditionally: 10x to 69x faster where the build holds 1
  // to 64 rows and 4 to 8 threads mark it, because once a bit is set every later mark is a shared
  // read that invalidates nobody's cache line, where an unconditional fetch_or takes the line
  // exclusive and ping-pongs it. A small build is the common case here, since the planner only
  // moves to this side when the other one is at least `build_side_ratio` times larger. The cost is
  // a load that misses where marks rarely repeat: on Q21 at SF 100 that is about 2%, inside the
  // noise band, at both 4 and 8 threads.
  if ((word.load(kOrder) & bit) == 0) {
    word.fetch_or(bit, kOrder);
  }
}

bool JoinMarks::marked(std::uint32_t row) const {
  ANTB1_CHECK(std::cmp_less(row, rows_));
  return (words_[row / 64].load(kOrder) & (std::uint64_t{1} << (row % 64))) != 0;
}

std::uint32_t JoinMarks::NextMarked(std::uint32_t begin, std::uint32_t end) const {
  ANTB1_CHECK(begin <= end);
  ANTB1_CHECK(std::cmp_less_equal(end, rows_));
  constexpr std::uint32_t kBits = 64;
  while (begin < end) {
    const std::uint32_t word = begin / kBits;
    const auto bits = words_[word].load(kOrder) & (~std::uint64_t{0} << (begin % kBits));
    if (bits != 0) {
      return std::min(end, (word * kBits) + Narrow<std::uint32_t>(FirstMarkedBit(bits)));
    }
    if (index_current_) {
      const auto* next = next_marked_word_->data_as<std::uint32_t>();
      const auto next_word = next[word];
      if (next_word > (end - 1) / kBits) {
        return end;
      }
      const auto next_bits = words_[next_word].load(kOrder);
      return std::min(end, (next_word * kBits) + Narrow<std::uint32_t>(FirstMarkedBit(next_bits)));
    }
    if ((end - (word * kBits)) <= kBits) {
      break;
    }
    begin = (word + 1) * kBits;
  }
  return end;
}

arrow::Status JoinMarks::IndexMarked(arrow::MemoryPool* pool) {
  // A single word already has no empty words to skip.
  if (words_.size() <= 1) {
    return arrow::Status::OK();
  }
  if (next_marked_word_ == nullptr) {
    const auto bytes = Narrow<int64_t>(words_.size() * sizeof(std::uint32_t));
    ARROW_ASSIGN_OR_RAISE(next_marked_word_, arrow::AllocateBuffer(bytes, pool));
  }
  auto* index = next_marked_word_->mutable_data_as<std::uint32_t>();
  auto next = Narrow<std::uint32_t>(words_.size());
  for (std::size_t i = words_.size(); i > 0; --i) {
    index[i - 1] = next;
    if (words_[i - 1].load(kOrder) != 0) {
      next = Narrow<std::uint32_t>(i - 1);
    }
  }
  index_current_ = true;
  return arrow::Status::OK();
}

arrow::Result<std::shared_ptr<arrow::Int64Array>> JoinMarks::MarkedBatchStarts(
    int64_t batch_size, arrow::MemoryPool* pool, const JoinMarks* rejected, bool unmatched) const {
  ANTB1_CHECK(batch_size > 0);
  if (rejected != nullptr) {
    ANTB1_CHECK(rejected->rows_ == rows_);
  }
  arrow::Int64Builder starts(pool);
  int64_t skip = 0;  // selected rows before the next batch starts
  int64_t base = 0;
  for (std::size_t word = 0; word < words_.size(); ++word) {
    std::uint64_t bits = words_[word].load(kOrder);
    if (unmatched) {
      bits = ~bits;
      // Complementing a partial word also selects the padding beyond the last build row.
      if (rows_ - base < 64) {
        bits &= (std::uint64_t{1} << Narrow<unsigned>(rows_ - base)) - 1;
      }
    }
    if (rejected != nullptr) {
      bits &= ~rejected->words_[word].load(kOrder);
    }
    int remaining = std::popcount(bits);
    while (remaining > skip) {
      for (int64_t i = 0; i < skip; ++i) {
        bits &= bits - 1;
      }
      remaining -= Narrow<int>(skip);
      ARROW_RETURN_NOT_OK(starts.Append(base + FirstMarkedBit(bits)));
      skip = batch_size;
    }
    skip -= remaining;
    base += 64;
  }
  std::shared_ptr<arrow::Int64Array> result;
  ARROW_RETURN_NOT_OK(starts.Finish(&result));
  return result;
}

int64_t JoinMarks::KeepMatches(const JoinMarks* probe, bool keep_matched) {
  if (probe != nullptr) {
    ANTB1_CHECK(probe->num_rows() == num_rows());
    index_current_ = false;
  }
  int64_t survivors = 0;
  for (std::size_t i = 0; i < words_.size(); ++i) {
    auto bits = words_[i].load(kOrder);
    if (probe != nullptr) {
      const auto matched = probe->words_[i].load(kOrder);
      bits &= keep_matched ? matched : ~matched;
      words_[i].store(bits, kOrder);
    }
    survivors += std::popcount(bits);
  }
  return survivors;
}

JoinTable::JoinTable(std::shared_ptr<const JoinBuildSpec> spec, MemoryBudget* budget)
    : spec_(std::move(spec)), budget_(budget) {
  memory_.Reset(budget);
  for (Directory& directory : directories_) {
    directory.memory.Reset(budget);
  }
}

template <class T>
void JoinTable::ReleaseStorage::operator()(T* data) const noexcept {
  std::allocator<T>{}.deallocate(data, count);
}

JoinTable::~JoinTable() = default;

JoinTable::KeyView JoinTable::ViewOf(const arrow::ArrayData& data, int width, bool with_validity) {
  KeyView view = width > 0 ? KeyView{.values = data.GetValues<std::uint8_t>(1, data.offset * width)}
                           : KeyView{.values = data.GetValues<std::uint8_t>(2, 0),
                                     .offsets = data.GetValues<std::int32_t>(1)};
  if (with_validity && data.MayHaveNulls()) {
    view.validity = data.buffers[0]->data();
    view.validity_offset = data.offset;
  }
  return view;
}

std::vector<JoinTable::KeyView> JoinTable::ViewsOf(
    std::span<const std::shared_ptr<arrow::Array>> keys) const {
  std::vector<KeyView> views;
  views.reserve(keys.size());
  for (std::size_t k = 0; k < keys.size(); ++k) {
    views.push_back(
        ViewOf(*keys[k]->data(), widths_[k], null_equal_nulls_ && spec_->null_equal(k)));
  }
  return views;
}

std::span<const JoinTable::KeyView> JoinTable::ChunkKeys(std::uint32_t chunk) const {
  const std::size_t keys = widths_.size();
  return std::span<const KeyView>(chunk_keys_).subspan(chunk * keys, keys);
}

// Build rows have already passed the range check. A wider probe cannot match,
// even if its low bits agree. Both halves are values, with no reserved sentinel.
std::optional<std::uint64_t> JoinTable::PackIntegerPair(std::span<const KeyView> keys,
                                                        int64_t row) const {
  const auto read = [&](std::size_t k) -> std::optional<int32_t> {
    const auto* bytes = keys[k].values + (row * widths_[k]);
    if (widths_[k] == 4) {
      int32_t value;
      std::memcpy(&value, bytes, sizeof(value));
      return value;
    }
    int64_t value;
    std::memcpy(&value, bytes, sizeof(value));
    return TryNarrow<int32_t>(value);
  };
  const auto high = read(0);
  const auto low = read(1);
  if (!high || !low) {
    return std::nullopt;
  }
  return (std::uint64_t{std::bit_cast<std::uint32_t>(*high)} << 32U) |
         std::bit_cast<std::uint32_t>(*low);
}

// Equal means equal bytes, so every row of a key's range holds its probe rows' key bytes: a semi or
// anti join whose deterministic residuals read no build column but the keys meets one candidate per
// probe row (hash_join.h's candidates_alike_). An equality that normalized or collated would end
// that. A NULL of a NULL-equal key equals a NULL and no value, so a NULL key's range holds NULLs
// only, which keeps the same promise.
template <bool kValidity>
bool JoinTable::KeysEqual(std::span<const KeyView> keys, int64_t row, JoinRowRef ref) const {
  const std::span<const KeyView> build = ChunkKeys(ref.chunk);
  const int64_t build_row = ref.row;
  for (std::size_t k = 0; k < keys.size(); ++k) {
    const KeyView& a = keys[k];
    const KeyView& b = build[k];
    if constexpr (kValidity) {
      // The bytes under a NULL are no value, so validity decides before they are read.
      const bool a_valid =
          a.validity == nullptr ||
          arrow::bit_util::GetBit(a.validity, Narrow<std::uint64_t>(a.validity_offset + row));
      const bool b_valid =
          b.validity == nullptr ||
          arrow::bit_util::GetBit(b.validity, Narrow<std::uint64_t>(b.validity_offset + build_row));
      if (!a_valid || !b_valid) {
        if (a_valid != b_valid) {
          return false;
        }
        continue;  // both NULL
      }
    }
    const int width = widths_[k];
    if (width > 0) {  // the same type on both sides: equal values have equal bytes
      if (std::memcmp(a.values + (row * width), b.values + (build_row * width),
                      static_cast<std::size_t>(width)) != 0) {
        return false;
      }
      continue;
    }
    const std::int32_t a_begin = a.offsets[row];
    const std::int32_t a_length = a.offsets[row + 1] - a_begin;
    const std::int32_t b_begin = b.offsets[build_row];
    const std::int32_t b_length = b.offsets[build_row + 1] - b_begin;
    if (a_length != b_length) {
      return false;
    }
    if (a_length > 0 && std::memcmp(a.values + a_begin, b.values + b_begin,
                                    static_cast<std::size_t>(a_length)) != 0) {
      return false;
    }
  }
  return true;
}

int64_t JoinTable::MemoryUsage() const {
  return Narrow<int64_t>((widths_.capacity() * sizeof(int)) +
                         (chunks_.capacity() * sizeof(std::shared_ptr<arrow::RecordBatch>)) +
                         (null_chunks_.capacity() * sizeof(std::shared_ptr<arrow::RecordBatch>)) +
                         (chunk_keys_.capacity() * sizeof(KeyView)) +
                         (rows_.size() * sizeof(JoinRowRef)) +
                         (offsets_.size() * sizeof(std::uint32_t)));
}

// JoinRowRef's default member initializers would touch every page on the consumer thread
// even with make_unique_for_overwrite. Allocate the array first and let each task construct
// its own slice. ForEach waits for all submitted tasks, including on an error path.
arrow::Status JoinTable::InitializeStorage(std::size_t rows, std::size_t offsets,
                                           arrow::internal::Executor* executor) {
  if (rows == 0) {
    return arrow::Status::OK();
  }
  const auto allocate = []<class T>(Storage<T>& storage, std::size_t count) {
    static_assert(std::is_trivially_destructible_v<T>);
    static_assert(std::is_nothrow_default_constructible_v<T>);
    storage = Storage<T>{std::allocator<T>{}.allocate(count), ReleaseStorage{count}};
    return std::span<T>(storage.get(), count);
  };
  rows_ = allocate(rows_storage_, rows);
  if (offsets > 0) {
    offsets_ = allocate(offsets_storage_, offsets);
  }
  const std::size_t lanes = executor == nullptr ? 1 : kJoinPartitions;
  const auto initialize = [&](std::size_t lane) {
    const auto begin = (rows * lane) / lanes;
    const auto end = (rows * (lane + 1)) / lanes;
    std::uninitialized_default_construct_n(rows_.data() + begin, end - begin);
    if (offsets > 0) {
      const auto start = (offsets * lane) / lanes;
      const auto stop = (offsets * (lane + 1)) / lanes;
      std::uninitialized_value_construct_n(offsets_.data() + start, stop - start);
    }
    return arrow::Status::OK();
  };
  return executor == nullptr ? initialize(0) : ForEach(executor, lanes, initialize);
}

std::uint64_t JoinTable::DirectRangeWidth(
    std::span<const std::shared_ptr<const JoinBuildPart>> parts, std::size_t rows) const {
  // Use fewer ranges for a build with only a few clustered parts. Splitting one part
  // among many lanes makes each of them read the same keys. Use a target of at least
  // eight so the skew check rules out any lane reading more than half the rows.
  constexpr std::size_t kMinRangeLanes = 8;
  const auto lanes = std::bit_floor(std::min(parts.size(), kJoinPartitions));
  if (lanes < kMinRangeLanes || parts.size() > rows / kJoinPartitions) {
    return 0;
  }
  const auto width = (span_ / lanes) + 1;
  const auto lane_of = [&](int64_t key) {
    return (static_cast<std::uint64_t>(key) - static_cast<std::uint64_t>(min_key_)) / width;
  };
  std::array<std::size_t, kJoinPartitions> visits{};
  std::size_t total = 0;
  for (const auto& part : parts) {
    if (part->num_rows_ == 0) {
      continue;
    }
    const auto count = Narrow<std::size_t>(part->num_rows_);
    const auto last = lane_of(part->max_key_);
    for (auto lane = lane_of(part->min_key_); lane <= last; ++lane) {
      total += count;
      visits[lane] += count;
      if (total > 2 * rows || visits[lane] > 4 * rows / lanes) {
        return 0;
      }
    }
  }
  return width;
}

arrow::Status JoinTable::Build(std::span<const std::shared_ptr<const JoinBuildPart>> parts,
                               const Segments& segments, int64_t min_key, int64_t max_key,
                               arrow::internal::Executor* executor, ProfileNode* profile) {
  const std::vector<plan::BoundColumn>& keys = spec_->keys();
  std::size_t num_chunks = 0;
  std::size_t num_rows = 0;
  std::size_t num_null_chunks = 0;
  for (const std::shared_ptr<const JoinBuildPart>& part : parts) {
    num_chunks += part->pieces_.size();
    num_rows += static_cast<std::size_t>(part->num_rows_);
    num_null_chunks += part->null_pieces_.size();
  }
  const auto row_bytes = num_rows * sizeof(JoinRowRef);
  const auto base_bytes =
      (keys.size() * sizeof(int)) +
      (num_chunks *
       (sizeof(std::shared_ptr<arrow::RecordBatch>) + (keys.size() * sizeof(KeyView)))) +
      (num_null_chunks * sizeof(std::shared_ptr<arrow::RecordBatch>)) + row_bytes;
  // Direct for one dense integer key; the span is counted in 64 bits, so that keys from INT64_MIN
  // to INT64_MAX do not overflow it.
  const std::uint64_t span =
      static_cast<std::uint64_t>(max_key) - static_cast<std::uint64_t>(min_key);
  // The second clause only multiplies and adds inside the first's bound, so neither overflows.
  const bool direct = spec_->direct_candidate() && num_rows > 0 && !null_equal_nulls_ &&
                      (span < kDirectSlotsPerRow * num_rows ||
                       (span < kSparseDirectSlotsPerRow * num_rows &&
                        Affordable(budget_, Narrow<int64_t>((span + 3) * sizeof(std::uint32_t)),
                                   Narrow<int64_t>(base_bytes))));
  layout_ = direct ? Layout::kDirect : Layout::kHashed;
  // Reserve everything but the hashed directories before allocation, including the direct
  // index's spare counting slot.
  const auto offsets = direct ? Narrow<std::size_t>(span + 3) : 0;
  const auto index_bytes = offsets * sizeof(std::uint32_t);
  ARROW_RETURN_NOT_OK(memory_.Resize(Narrow<int64_t>(base_bytes + index_bytes)));
  if (direct) {
    min_key_ = min_key;
    span_ = span;
  }
  auto* const build_executor = OneAtATime(budget_, 0) ? nullptr : executor;
  // Direct builds initialize both arrays before counting keys. Even at 128 KiB per
  // task, initializing them serially can take longer than the parallel count and fill.
  constexpr std::size_t kKiB = 1024;
  const auto bytes_per_task = direct ? 128 * kKiB : 1024 * kKiB;
  const bool parallel_init =
      build_executor != nullptr && row_bytes + index_bytes >= kJoinPartitions * bytes_per_task;
  const auto range_width = direct && parallel_init ? DirectRangeWidth(parts, num_rows) : 0;
  if (profile != nullptr && profile->choices() != nullptr) {
    std::string_view reason;
    if (keys.empty()) {
      reason = "keyless";
    } else if (!spec_->direct_candidate()) {
      reason = "key_shape";
    } else if (num_rows == 0) {
      reason = "empty";
    } else if (null_equal_nulls_) {
      reason = "null_equal";
    } else if (span < kDirectSlotsPerRow * num_rows) {
      reason = "dense";
    } else if (span >= kSparseDirectSlotsPerRow * num_rows) {
      reason = "sparse";
    } else {
      reason = direct ? "affordable" : "budget";
    }
    const bool valid_span = spec_->direct_candidate() && num_rows > 0 && !null_equal_nulls_;
    TraceChoice(profile, "runtime", "join_layout",
                direct ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected, reason,
                {{"keys", keys.size()},
                 {"rows", num_rows},
                 {"known_span", valid_span},
                 {"span", valid_span ? span : 0},
                 {"dense_limit", kDirectSlotsPerRow * num_rows},
                 {"sparse_limit", kSparseDirectSlotsPerRow * num_rows},
                 {"null_equal_nulls", null_equal_nulls_},
                 {"direct", direct},
                 {"parallel_init", parallel_init},
                 {"range_width", range_width}});
  }
  widths_.reserve(keys.size());
  for (const plan::BoundColumn& key : keys) {
    widths_.push_back(KeyWidth(*spec_->schema()->field(key.index)->type()));
  }
  chunks_.reserve(num_chunks);
  null_chunks_.reserve(num_null_chunks);
  chunk_keys_.reserve(num_chunks * keys.size());
  for (const std::shared_ptr<const JoinBuildPart>& part : parts) {
    for (const JoinBuildPart::Piece& piece : part->pieces_) {
      chunks_.push_back(piece.rows);  // already narrowed when the piece was taken
      for (std::size_t k = 0; k < keys.size(); ++k) {
        chunk_keys_.push_back(ViewOf(*piece.rows->column_data(keys[k].index), widths_[k],
                                     null_equal_nulls_ && spec_->null_equal(k)));
      }
    }
    // In the same part-ordered walk, so that the rows a tail emits from them are the same rows in
    // the same order for any number of threads. They get no chunk number and no key view: nothing
    // indexes or probes them.
    for (const std::shared_ptr<arrow::RecordBatch>& rows : part->null_pieces_) {
      null_chunks_.push_back(rows);
    }
  }
  ARROW_RETURN_NOT_OK(InitializeStorage(num_rows, offsets, parallel_init ? executor : nullptr));
  if (keys.empty()) {
    // A keyless build (AppendKeyless): every row in partition 0, in (part, row) order, as rows of
    // one key that nothing looks up -- no directory.
    std::size_t at = 0;
    for (const std::vector<Segment>& partition : segments) {
      for (const Segment& segment : partition) {
        for (std::uint32_t row = segment.begin; row < segment.end; ++row) {
          rows_[at++] = JoinRowRef{.chunk = segment.chunk, .row = row};
        }
      }
    }
    unique_ = num_rows <= 1;
    return memory_.Resize(MemoryUsage());
  }
  if (direct) {
    ARROW_RETURN_NOT_OK(BuildDirect(parts, segments, range_width, build_executor));
  } else {
    packed_integer_pair_ = num_rows > 0 && std::ranges::all_of(parts, [](const auto& part) {
                             return part->packed_integer_pair_;
                           });
    ARROW_RETURN_NOT_OK(BuildHashed(segments, executor));
    if (profile != nullptr && packed_integer_pair_) {
      profile->Max("packed_integer_pair", MetricUnit::kCount, 1);
    }
    if (profile != nullptr && spec_->proven_unique() && !rows_.empty()) {
      profile->Max("proven_unique", MetricUnit::kCount, 1);
    }
  }
  return memory_.Resize(MemoryUsage());
}

arrow::Status JoinTable::BuildDirect(std::span<const std::shared_ptr<const JoinBuildPart>> parts,
                                     const Segments& segments, std::uint64_t range_width,
                                     arrow::internal::Executor* executor) {
  const plan::BoundColumn& key = spec_->keys().front();
  // Both passes give each key to exactly one lane. When parts cover narrow ranges, lanes
  // own contiguous slices of the index to avoid bouncing cache lines between writers.
  // Equal keys retain their original order within a piece (stable hash partitioning).
  const auto index_of = [this](int64_t value) {
    return static_cast<std::uint64_t>(value) - static_cast<std::uint64_t>(min_key_);
  };
  const auto lanes =
      range_width == 0 ? kJoinPartitions : Narrow<std::size_t>(span_ / range_width) + 1;
  const auto for_each_row = [&](std::size_t partition, const auto& visit) {
    VisitDirectType(key.type, [&]<class T>(T /*type*/) {
      if (range_width > 0) {
        const auto first = range_width * partition;
        const auto past = first + range_width;
        std::size_t chunk = 0;
        for (const auto& part : parts) {
          if (part->num_rows_ == 0 || index_of(part->max_key_) < first ||
              index_of(part->min_key_) >= past) {
            chunk += part->pieces_.size();
            continue;
          }
          for (const auto& piece : part->pieces_) {
            const T* values = piece.rows->column_data(key.index)->GetValues<T>(1);
            const auto count = Narrow<std::uint32_t>(piece.rows->num_rows());
            const auto id = Narrow<std::uint32_t>(chunk++);
            for (std::uint32_t row = 0; row < count; ++row) {
              const auto index = index_of(values[row]);
              if (first <= index && index < past) {
                visit(index, JoinRowRef{.chunk = id, .row = row});
              }
            }
          }
        }
        return;
      }
      for (const Segment& segment : segments[partition]) {
        const T* values = chunks_[segment.chunk]->column_data(key.index)->GetValues<T>(1);
        for (std::uint32_t row = segment.begin; row < segment.end; ++row) {
          visit(index_of(values[row]), JoinRowRef{.chunk = segment.chunk, .row = row});
        }
      }
    });
  };
  // Each key's rows counted at offsets_[index + 2]; after the prefix sums offsets_[index + 1] is
  // where its rows start, and placing them moves it to where they end.
  const std::size_t total = offsets_.size();
  // Below this the serial scan costs less than handing out kJoinPartitions tasks: one million
  // entries is 4 MiB, which a single core scans in well under a millisecond.
  constexpr std::size_t kLeastParallelOffsets = std::size_t{1024} * 1024;
  const std::size_t block = (total + kJoinPartitions - 1) / kJoinPartitions;
  arrow::internal::Executor* const scan_executor =
      total >= kLeastParallelOffsets ? executor : nullptr;
  std::array<bool, kJoinPartitions> repeats{};
  ARROW_RETURN_NOT_OK(ForEach(executor, lanes, [&](std::size_t partition) {
    // A nonzero previous count means a duplicate. Publish once per lane so workers
    // do not write to the same cache line for every repeated key.
    std::uint32_t previous_counts = 0;
    for_each_row(partition, [&](std::uint64_t index, JoinRowRef /*ref*/) {
      previous_counts |= offsets_[index + 2]++;
    });
    repeats[partition] = previous_counts != 0;
    return arrow::Status::OK();
  }));
  // The prefix sum, in blocks rather than one sequential pass: each block scans its own slice and
  // reports its total, then every block is offset by the exclusive scan of the totals before it.
  // Integer addition is associative, so `offsets_` comes out bit-identical to `std::partial_sum`
  // whatever order the blocks ran in -- which is why the arms of every direct-build test agree.
  //
  // It is worth blocking because this pass is the one part of a direct build that scales with the
  // key SPAN rather than the rows: the span of the largest build of the 22 is 600,000,000, so the
  // array is 2.24 GiB and one core scans it in about 152 ms of pure driving-thread wall clock,
  // between two passes that were already parallel. Blocked it is about 60 ms.
  {
    std::array<std::uint32_t, kJoinPartitions> block_sum{};
    ARROW_RETURN_NOT_OK(ForEach(scan_executor, kJoinPartitions, [&](std::size_t chunk) {
      const std::size_t from = std::min(chunk * block, total);
      const std::size_t to = std::min(from + block, total);
      std::uint32_t sum = 0;
      for (std::size_t i = from; i < to; ++i) {
        sum += offsets_[i];
        offsets_[i] = sum;
      }
      block_sum[chunk] = sum;
      return arrow::Status::OK();
    }));
    std::array<std::uint32_t, kJoinPartitions> base{};
    for (std::size_t c = 1; c < kJoinPartitions; ++c) {
      base[c] = base[c - 1] + block_sum[c - 1];
    }
    ARROW_RETURN_NOT_OK(ForEach(scan_executor, kJoinPartitions, [&](std::size_t chunk) {
      if (chunk == 0 || base[chunk] == 0) {
        return arrow::Status::OK();
      }
      const std::size_t from = std::min(chunk * block, total);
      const std::size_t to = std::min(from + block, total);
      const std::uint32_t add = base[chunk];
      for (std::size_t i = from; i < to; ++i) {
        offsets_[i] += add;
      }
      return arrow::Status::OK();
    }));
  }

  ARROW_RETURN_NOT_OK(ForEach(executor, lanes, [&](std::size_t partition) {
    for_each_row(partition,
                 [&](std::uint64_t index, JoinRowRef ref) { rows_[offsets_[index + 1]++] = ref; });
    return arrow::Status::OK();
  }));
  unique_ = std::ranges::none_of(repeats, std::identity{});
  return arrow::Status::OK();
}

arrow::Status JoinTable::BuildHashed(const Segments& segments,
                                     arrow::internal::Executor* executor) {
  // Partition p's rows go to rows_[first[p], first[p + 1]).
  std::array<std::uint32_t, kJoinPartitions> first{};
  std::uint64_t rows = 0;
  int64_t parallel_bytes = 0;  // what building every partition at once holds at its peak
  for (std::size_t p = 0; p < kJoinPartitions; ++p) {
    first[p] = Narrow<std::uint32_t>(rows);
    std::uint64_t partition_rows = 0;
    for (const Segment& segment : segments[p]) {
      partition_rows += segment.end - segment.begin;
    }
    rows += partition_rows;
    if (partition_rows > 0) {
      parallel_bytes +=
          Narrow<int64_t>((partition_rows * sizeof(std::uint64_t)) +
                          ((std::bit_ceil(partition_rows) + 2) * sizeof(std::uint32_t)));
    }
  }
  std::array<bool, kJoinPartitions> repeats{};
  ARROW_RETURN_NOT_OK(
      ForEach(OneAtATime(budget_, parallel_bytes) ? nullptr : executor, kJoinPartitions,
              [&](std::size_t p) { return BuildDirectory(p, segments[p], first[p], repeats[p]); }));
  unique_ = std::ranges::none_of(repeats, std::identity{});
  return arrow::Status::OK();
}

std::shared_ptr<const KeyFilter> JoinTable::TryMakeDirectBitmap(MemoryBudget* budget) const {
  // Only a nonempty direct build has a span. It indexes exactly one key, excluding NULLs
  // under ordinary equality, even if the build retains them separately in null_chunks_.
  const int64_t span = key_span();
  if (span == 0 || spec_->any_null_equal()) {
    return nullptr;
  }
  const auto type = spec_->keys().front().type;
  if (type != plan::LogicalType::kInteger && type != plan::LogicalType::kBigInt) {
    return nullptr;
  }
  // BuildDirect uses one extra offset as scratch space. Only pass the finished prefix sums.
  return KeyFilter::TryMakeOffsetBitmap(min_key_, offsets_.first(Narrow<std::size_t>(span + 1)),
                                        budget);
}

std::shared_ptr<const KeyFilter> JoinTable::TryMakeDirectRange() const {
  const int64_t span = key_span();
  if (span == 0 || spec_->any_null_equal()) {
    return nullptr;
  }
  try {
    auto filter = std::shared_ptr<KeyFilter>(new KeyFilter());
    // Both endpoints are actual keys. Subtract first so even INT64_MAX fits.
    const int64_t high = min_key_ + (span - 1);
    filter->keys_ = num_rows();
    filter->PublishKeys({}, min_key_, high);
    if (span <= kMaxDenseFilterSpan) {
      // Repeated offsets mean a missing key, not duplicate build rows.
      // Exclude the scratch slot following the last prefix sum.
      const auto offsets = offsets_.first(Narrow<std::size_t>(span + 1));
      if (std::ranges::adjacent_find(offsets) == offsets.end()) {
        filter->dense_range_ = std::pair{min_key_, high};
      }
    }
    return filter;
  } catch (const std::bad_alloc&) {
    return nullptr;
  }
}

std::optional<JoinTable::KeyRanges> JoinTable::CompositeRanges() const {
  KeyRanges ranges;
  if (spec_->keys().size() != ranges.size() || spec_->any_null_equal() ||
      rows_.size() > kMaxCompositeFilterRows) {
    return std::nullopt;
  }
  // A row with either key NULL lives in null_chunks_, so neither of its values can
  // widen these bounds. No Bloom allocation or retained key set is needed.
  for (std::size_t i = 0; i < ranges.size(); ++i) {
    const int column = spec_->keys()[i].index;
    std::optional<Int128> min;
    std::optional<Int128> max;
    for (const auto& chunk : chunks_) {
      if (!CollectKeyValues(*chunk->column(column), nullptr, min, max)) {
        return std::nullopt;
      }
    }
    if (!min || !max) {
      return std::nullopt;
    }
    ranges[i] = {.min = *min, .max = *max};
  }
  return ranges;
}

arrow::Status JoinTable::MakeCompositeFilter(const Segments& segments,
                                             std::atomic<bool>* speculative_memory_used,
                                             ProfileNode* profile) {
  // Two integer keys are the measured shape. At most 1M build rows cap the filter at 2 MiB.
  if (speculative_memory_used == nullptr || layout_ != Layout::kHashed ||
      spec_->keys().size() != 2 || rows_.size() > kMaxCompositeFilterRows ||
      (budget_ != nullptr && budget_->under_pressure()) ||
      !std::ranges::all_of(spec_->keys(),
                           [](const auto& key) { return plan::IsInteger(key.type); })) {
    return arrow::Status::OK();
  }
  auto filter = NoBadAlloc("a composite join filter",
                           [&] { return KeyFilter::Make(Narrow<int64_t>(rows_.size()), budget_); });
  if (!filter.ok()) {
    return filter.status().IsOutOfMemory() ? arrow::Status::OK() : filter.status();
  }
  if (*filter != nullptr) {
    std::size_t insertions = 0;
    for (std::size_t p = 0; p < kJoinPartitions; ++p) {
      const Directory& directory = directories_[p];
      const auto& slots = directory.slots;
      if (!packed_integer_pair_) {
        // The directory already holds one routing hash per distinct key.
        for (const KeySlot& slot : slots) {
          (*filter)->Add(slot.word);
        }
        (*filter)->Add(directory.unique_words);
        insertions += slots.size() + directory.unique_words.size();
        continue;
      }

      // Packed words are not routing hashes. For heavily repeated pairs, look up the
      // first row of each slot in the partition's chunk-ordered runs. Charge eight
      // sequential insertions per binary search step to favor streaming near uniqueness.
      const auto& partition = segments[p];
      const std::size_t lookup_cost = 8 * Narrow<std::size_t>(std::bit_width(partition.size()));
      if (!slots.empty() && slots.size() * lookup_cost <= slots.back().end - slots.front().begin) {
        for (const KeySlot& slot : slots) {
          const JoinRowRef ref = rows_[slot.begin];
          const auto run = std::ranges::lower_bound(partition, ref.chunk, {}, &Segment::chunk);
          ANTB1_DCHECK(run != partition.end());
          ANTB1_DCHECK(run->chunk == ref.chunk);
          ANTB1_DCHECK(ref.row >= run->begin);
          ANTB1_DCHECK(ref.row < run->end);
          (*filter)->Add(run->hashes[ref.row - run->begin]);
        }
        insertions += slots.size();
        continue;
      }
      for (const Segment& segment : partition) {
        (*filter)->Add(std::span(segment.hashes, segment.end - segment.begin));
        insertions += segment.end - segment.begin;
      }
    }
    composite_filter_ = std::move(*filter);
    speculative_memory_used->store(true, std::memory_order_relaxed);
    TraceChoice(
        profile, "runtime", "composite_filter", plan::TraceOutcome::kApplied, "speculative_build",
        {{"rows", rows_.size()}, {"limit", kMaxCompositeFilterRows}, {"insertions", insertions}});
  }
  return arrow::Status::OK();
}

arrow::Status JoinTable::BuildDirectory(std::size_t partition, std::span<const Segment> segments,
                                        std::uint32_t first, bool& repeats) {
  std::uint32_t n = 0;
  for (const Segment& segment : segments) {
    n += segment.end - segment.begin;
  }
  if (n == 0) {
    return arrow::Status::OK();
  }
  Directory& directory = directories_[partition];
  const std::uint64_t buckets = std::bit_ceil(std::uint64_t{n});
  directory.mask = buckets - 1;
  const auto bucket_of = [&directory](std::uint64_t hash) {
    return (hash >> kPartitionBits) & directory.mask;
  };
  // The words are temporary unless each entry is known to have exactly one row.
  MemoryReservation scratch;
  scratch.Reset(budget_);
  ARROW_RETURN_NOT_OK(
      directory.memory.Resize(Narrow<int64_t>((buckets + 2) * sizeof(std::uint32_t))));
  auto& word_memory = spec_->proven_unique() ? directory.memory : scratch;
  ARROW_RETURN_NOT_OK(
      word_memory.Resize(word_memory.bytes() + Narrow<int64_t>(n * sizeof(std::uint64_t))));
  std::vector<std::uint32_t>& starts = directory.buckets;
  starts.assign(buckets + 2, 0);
  std::vector<std::uint64_t> words(n);
  for (const Segment& segment : segments) {
    const std::uint32_t length = segment.end - segment.begin;
    for (std::uint32_t i = 0; i < length; ++i) {
      ++starts[bucket_of(segment.hashes[i]) + 2];
    }
  }
  std::partial_sum(starts.begin(), starts.end(), starts.begin());
  // The entries in bucket order, each bucket's in (part, row) order (a stable counting sort).
  for (const Segment& segment : segments) {
    const std::uint32_t length = segment.end - segment.begin;
    const auto keys = ChunkKeys(segment.chunk);
    for (std::uint32_t i = 0; i < length; ++i) {
      const std::uint64_t hash = segment.hashes[i];
      const std::uint32_t at = starts[bucket_of(hash) + 1]++;
      rows_[first + at] = JoinRowRef{.chunk = segment.chunk, .row = segment.begin + i};
      if (packed_integer_pair_) {
        const auto pair = PackIntegerPair(keys, segment.begin + i);
        ANTB1_CHECK(pair.has_value());  // Every part checked its inserted rows.
        words[at] = *pair;
      } else {
        words[at] = hash;
      }
    }
  }
  if (spec_->proven_unique()) {
    // The stable scatter is already the final directory.
    starts.pop_back();
    directory.first = first;
    directory.unique_words = std::move(words);
    return directory.memory.Resize(
        Narrow<int64_t>((starts.capacity() * sizeof(std::uint32_t)) +
                        (directory.unique_words.capacity() * sizeof(std::uint64_t))));
  }
  // starts[b] is now bucket b's first entry. Each key's entries together, and the keys counted.
  std::vector<std::uint32_t> heads;
  std::size_t keys = 0;
  for (std::uint64_t b = 0; b < buckets; ++b) {
    const std::uint32_t begin = starts[b];
    const std::uint32_t size = starts[b + 1] - begin;
    if (size <= 1) {
      keys += size;
      continue;
    }
    ARROW_ASSIGN_OR_RAISE(
        const std::size_t bucket_keys,
        GroupBucket(first + begin, std::span(words).subspan(begin, size), heads, scratch));
    keys += bucket_keys;
  }
  // One slot per key, bucket by bucket; starts[b] becomes bucket b's first slot.
  ARROW_RETURN_NOT_OK(
      directory.memory.Resize(directory.memory.bytes() + Narrow<int64_t>(keys * sizeof(KeySlot))));
  directory.slots.reserve(keys);
  std::uint32_t begin = 0;
  for (std::uint64_t b = 0; b < buckets; ++b) {
    const std::uint32_t end = starts[b + 1];
    starts[b] = Narrow<std::uint32_t>(directory.slots.size());
    for (std::uint32_t at = begin; at < end;) {
      const JoinRowRef key = rows_[first + at];
      std::uint32_t stop = at + 1;
      while (stop < end && words[stop] == words[at] &&
             EqualAfterWordMatch(key, rows_[first + stop])) {
        ++stop;
      }
      if (stop - at > 1) {
        repeats = true;
      }
      directory.slots.push_back(
          KeySlot{.word = words[at], .begin = first + at, .end = first + stop});
      at = stop;
    }
    begin = end;
  }
  starts[buckets] = Narrow<std::uint32_t>(directory.slots.size());
  starts.pop_back();
  return directory.memory.Resize(Narrow<int64_t>((starts.capacity() * sizeof(std::uint32_t)) +
                                                 (directory.slots.capacity() * sizeof(KeySlot))));
}

bool JoinTable::EqualAfterWordMatch(JoinRowRef a, JoinRowRef b) const {
  return packed_integer_pair_ ||
         (null_equal_nulls_ ? KeysEqual<true>(ChunkKeys(a.chunk), a.row, b)
                            : KeysEqual<false>(ChunkKeys(a.chunk), a.row, b));
}

arrow::Result<std::size_t> JoinTable::GroupBucket(std::uint32_t first,
                                                  std::span<std::uint64_t> words,
                                                  std::vector<std::uint32_t>& heads,
                                                  MemoryReservation& scratch) {
  const std::span<JoinRowRef> rows = std::span(rows_).subspan(first, words.size());
  const auto same = [&](std::size_t a, std::size_t b) {
    return words[a] == words[b] && EqualAfterWordMatch(rows[a], rows[b]);
  };
  // The key of entry i among the keys seen before it (heads: their first entries, in the order
  // they appear), starting with the key of the entry before it; nullopt for a new key.
  const auto key_of = [&](std::size_t i, std::size_t previous) -> std::optional<std::size_t> {
    if (same(i, heads[previous])) {
      return previous;
    }
    for (std::size_t k = 0; k < heads.size(); ++k) {
      if (k != previous && same(i, heads[k])) {
        return k;
      }
    }
    return std::nullopt;
  };
  // Usually each key's entries are together already (distinct keys, or a key's rows in a row).
  heads.clear();
  ARROW_RETURN_NOT_OK(Room(heads, scratch));
  heads.push_back(0);
  std::size_t current = 0;
  bool together = true;
  for (std::size_t i = 1; i < rows.size() && together; ++i) {
    const std::optional<std::size_t> key = key_of(i, current);
    if (!key.has_value()) {
      ARROW_RETURN_NOT_OK(Room(heads, scratch));
      heads.push_back(Narrow<std::uint32_t>(i));
      current = heads.size() - 1;
    } else if (*key != current) {
      together = false;
    }
  }
  if (together) {
    return heads.size();
  }
  // Otherwise a stable counting sort of the entries by key, through copies of them.
  MemoryReservation sort;
  sort.Reset(budget_);
  ARROW_RETURN_NOT_OK(sort.Resize(Narrow<int64_t>(
      rows.size() * (sizeof(std::uint32_t) + sizeof(JoinRowRef) + sizeof(std::uint64_t)))));
  std::vector<std::uint32_t> keys(rows.size());
  heads.resize(1);
  current = 0;
  for (std::size_t i = 1; i < rows.size(); ++i) {
    const std::optional<std::size_t> key = key_of(i, current);
    if (key.has_value()) {
      current = *key;
    } else {
      ARROW_RETURN_NOT_OK(Room(heads, scratch));
      heads.push_back(Narrow<std::uint32_t>(i));
      current = heads.size() - 1;
    }
    keys[i] = Narrow<std::uint32_t>(current);
  }
  ARROW_RETURN_NOT_OK(
      sort.Resize(sort.bytes() + Narrow<int64_t>((heads.size() + 1) * sizeof(std::uint32_t))));
  std::vector<std::uint32_t> start(heads.size() + 1, 0);
  for (const std::uint32_t key : keys) {
    ++start[key + 1];
  }
  std::partial_sum(start.begin(), start.end(), start.begin());
  std::vector<JoinRowRef> sorted_rows(rows.size());
  std::vector<std::uint64_t> sorted_words(rows.size());
  for (std::size_t i = 0; i < rows.size(); ++i) {
    const std::uint32_t at = start[keys[i]]++;
    sorted_rows[at] = rows[i];
    sorted_words[at] = words[i];
  }
  std::ranges::copy(sorted_rows, rows.begin());
  std::ranges::copy(sorted_words, words.begin());
  return heads.size();
}

arrow::Status JoinTable::Find(std::span<const std::shared_ptr<arrow::Array>> keys,
                              const arrow::BooleanArray* selection, arrow::MemoryPool* pool,
                              std::span<JoinMatches> out, ProfileNode* profile) const {
  return NoBadAlloc("a join probe", [&] { return DoFind(keys, selection, pool, out, profile); });
}

arrow::Status JoinTable::DoFind(std::span<const std::shared_ptr<arrow::Array>> keys,
                                const arrow::BooleanArray* selection, arrow::MemoryPool* pool,
                                std::span<JoinMatches> out, ProfileNode* profile) const {
  const std::vector<plan::BoundColumn>& build_keys = spec_->keys();
  if (build_keys.empty()) {  // before any key is read: there is none
    return arrow::Status::Invalid("a probe of a join build without keys");
  }
  if (keys.size() != build_keys.size()) {
    return arrow::Status::Invalid("a join probe of ", keys.size(), " keys for ", build_keys.size(),
                                  " build keys");
  }
  const int64_t length = keys.front() == nullptr ? 0 : keys.front()->length();
  for (std::size_t k = 0; k < keys.size(); ++k) {
    if (keys[k] == nullptr || keys[k]->length() != length) {
      return arrow::Status::Invalid("join probe keys of different lengths");
    }
    const std::shared_ptr<arrow::DataType>& type =
        spec_->schema()->field(build_keys[k].index)->type();
    if (!keys[k]->type()->Equals(*type)) {
      return arrow::Status::Invalid("a join probe key of type ", keys[k]->type()->ToString(),
                                    " for a key of type ", type->ToString());
    }
  }
  if (selection != nullptr && selection->length() != length) {
    return arrow::Status::Invalid("a join probe selection of ", selection->length(), " rows over ",
                                  length, " rows");
  }
  if (std::cmp_less(out.size(), length)) {
    return arrow::Status::Invalid("room for the matches of ", out.size(), " of ", length,
                                  " probe rows");
  }
  const std::span<JoinMatches> matches = out.first(static_cast<std::size_t>(length));
  std::ranges::fill(matches, JoinMatches{});
  if (length == 0 || rows_.empty()) {
    return arrow::Status::OK();
  }
  // A NULL in a key that compares `=` matches nothing, and neither does one in a NULL-equal key of
  // a table that holds no NULL there: such a row is masked out. Only a table that holds one probes
  // a NULL, as the NULL hash, and compares validity.
  std::vector<const arrow::Array*> arrays;
  arrays.reserve(keys.size());
  for (std::size_t k = 0; k < keys.size(); ++k) {
    if (!null_equal_nulls_ || !spec_->null_equal(k)) {
      arrays.push_back(keys[k].get());
    }
  }
  ARROW_ASSIGN_OR_RAISE(const RowMask mask, RowMask::Make(arrays, selection, length, pool));
  if (layout_ == Layout::kDirect) {
    const arrow::ArrayData& data = *keys.front()->data();
    VisitDirectType(build_keys.front().type, [&]<class T>(T /*type*/) {
      const T* values = data.GetValues<T>(1);
      mask.ForEachRun([&](int64_t position, int64_t count) {
        for (int64_t row = position; row < position + count; ++row) {
          const int64_t value = values[row];
          const std::uint64_t index =
              static_cast<std::uint64_t>(value) - static_cast<std::uint64_t>(min_key_);
          if (index <= span_ && offsets_[index] != offsets_[index + 1]) {
            matches[static_cast<std::size_t>(row)] =
                JoinMatches{.begin = offsets_[index], .end = offsets_[index + 1]};
          }
        }
      });
    });
    return arrow::Status::OK();
  }
  const int64_t kept = mask.CountRows();
  if (kept == 0) {
    return arrow::Status::OK();
  }
  MemoryReservation scratch;  // a probe's own: counted, not charged
  ARROW_ASSIGN_OR_RAISE(const RowHashes hashed, HashRows(keys, mask, kept, pool, scratch));
  const std::vector<KeyView> views = ViewsOf(keys);
  const KeyFilter* filter = composite_filter_.get();
  const bool use_filter = filter != nullptr && UseCompositeFilter(*filter, mask, hashed, profile);
  int64_t rejected = 0;
  enum class Equality { kBytes, kValidity, kPacked };
  const auto probe = [&]<Equality kEqual, bool kFiltered, bool kUnique = false> {
    ForEachRowHash(mask, hashed, [&](int64_t row, std::uint64_t hash) {
      if constexpr (kFiltered) {
        if (!filter->MayContain(hash)) {
          ++rejected;
          return;
        }
      }
      const Directory& directory = directories_[hash % kJoinPartitions];
      if (directory.buckets.empty()) {
        return;
      }
      const std::uint64_t bucket = (hash >> kPartitionBits) & directory.mask;
      std::uint64_t word = hash;
      if constexpr (kEqual == Equality::kPacked) {
        const auto pair = PackIntegerPair(views, row);
        if (!pair) {
          return;
        }
        word = *pair;
      }
      for (std::uint32_t s = directory.buckets[bucket]; s < directory.buckets[bucket + 1]; ++s) {
        KeySlot slot;
        if constexpr (kUnique) {
          const auto at = directory.first + s;
          slot = {.word = directory.unique_words[s], .begin = at, .end = at + 1};
        } else {
          slot = directory.slots[s];
        }
        if (slot.word == word &&
            (kEqual == Equality::kPacked ||
             KeysEqual<kEqual == Equality::kValidity>(views, row, rows_[slot.begin]))) {
          matches[static_cast<std::size_t>(row)] =
              JoinMatches{.begin = slot.begin, .end = slot.end};
          return;
        }
      }
    });
  };
  const auto lookup = [&]<bool kFiltered> {
    if (packed_integer_pair_ && spec_->proven_unique()) {
      probe.operator()<Equality::kPacked, kFiltered, true>();
    } else if (packed_integer_pair_) {
      probe.operator()<Equality::kPacked, kFiltered>();
    } else if (spec_->proven_unique()) {
      probe.operator()<Equality::kBytes, kFiltered, true>();
    } else if (null_equal_nulls_) {
      probe.operator()<Equality::kValidity, kFiltered>();
    } else {
      probe.operator()<Equality::kBytes, kFiltered>();
    }
  };
  if (use_filter) {
    lookup.operator()<true>();
    if (profile != nullptr) {
      profile->AddNoThrow("composite_filter_tested", MetricUnit::kCount, kept);
      profile->AddNoThrow("composite_filter_rejected", MetricUnit::kCount, rejected);
    }
  } else {
    lookup.operator()<false>();
    if (filter != nullptr && profile != nullptr) {
      profile->AddNoThrow("composite_filter_bypassed_batches", MetricUnit::kCount, 1);
    }
  }
  return arrow::Status::OK();
}

arrow::Status JoinTable::DirectMatches(const arrow::Array& key,
                                       const arrow::BooleanArray* selection, std::uint8_t* bits,
                                       arrow::MemoryPool* pool) const {
  const auto& column = spec_->keys().front();
  if (!key.type()->Equals(*spec_->schema()->field(column.index)->type())) {
    return arrow::Status::Invalid("direct lookup key type differs from build key");
  }
  ARROW_ASSIGN_OR_RAISE(auto mask, RowMask::Make(&key, selection, key.length(), pool));
  VisitDirectType(column.type, [&]<class T>(T /*type*/) {
    const auto* values = key.data()->GetValues<T>(1);
    mask.ForEachRun([&](int64_t start, int64_t count) {
      auto row = start;
      arrow::internal::GenerateBitsUnrolled(bits, start, count, [&] {
        const auto index =
            static_cast<std::uint64_t>(values[row++]) - static_cast<std::uint64_t>(min_key_);
        return index <= span_ && offsets_[index] != offsets_[index + 1];
      });
    });
  });
  return arrow::Status::OK();
}

const JoinRowRef* JoinTable::DirectRow(int64_t value) const {
  const auto index = static_cast<std::uint64_t>(value) - static_cast<std::uint64_t>(min_key_);
  if (index > span_ || offsets_[index] == offsets_[index + 1]) {
    return nullptr;
  }
  return &rows_[offsets_[index]];
}

arrow::Result<int64_t> JoinTable::DirectTupleIds(const arrow::Array& key,
                                                 const arrow::BooleanArray* selection,
                                                 std::span<const arrow::Array* const> payload,
                                                 std::int32_t* ids, arrow::MemoryPool* pool) const {
  const auto& column = spec_->keys().front();
  if (!key.type()->Equals(*spec_->schema()->field(column.index)->type())) {
    return arrow::Status::Invalid("tuple lookup key type differs from build key");
  }
  ARROW_ASSIGN_OR_RAISE(const auto mask, RowMask::Make(&key, selection, key.length(), pool));
  int64_t matched = 0;
  VisitDirectType(column.type, [&]<class T>(T /*type*/) {
    const auto* values = key.data()->GetValues<T>(1);
    mask.ForEachRun([&](int64_t start, int64_t count) {
      for (int64_t row = start; row < start + count; ++row) {
        if (const auto* ref = DirectRow(values[row])) {
          ids[matched++] =
              static_cast<const arrow::Int32Array&>(*payload[ref->chunk]).Value(ref->row);
        }
      }
    });
  });
  return matched;
}

arrow::Result<int64_t> JoinTable::FindGroupedValues(const arrow::Int64Array& key,
                                                    const arrow::BooleanArray* selection,
                                                    std::span<const arrow::Array* const> payload,
                                                    std::int64_t* values, std::uint8_t* selected,
                                                    arrow::MemoryPool* pool) const {
  const arrow::Array* key_array = &key;
  ARROW_ASSIGN_OR_RAISE(const auto mask,
                        RowMask::Make(std::span(&key_array, 1), selection, key.length(), pool));
  std::fill_n(values, key.length(), int64_t{0});
  const auto* input = key.raw_values();
  int64_t matched = 0;
  mask.ForEachRun([&](int64_t start, int64_t count) {
    for (int64_t row = start; row < start + count; ++row) {
      if (const auto* ref = DirectRow(input[row])) {
        values[row] = static_cast<const arrow::Int64Array&>(*payload[ref->chunk]).Value(ref->row);
        arrow::bit_util::SetBit(selected, row);
        ++matched;
      }
    }
  });
  return matched;
}

arrow::Status JoinTable::FindEvery(int64_t length, const arrow::BooleanArray* selection,
                                   arrow::MemoryPool* pool, std::span<JoinMatches> out) const {
  if (!spec_->keys().empty()) {
    return arrow::Status::Invalid("a probe of every row of a join build with keys");
  }
  if (length < 0 || (selection != nullptr && selection->length() != length)) {
    return arrow::Status::Invalid("a join probe selection over ", length, " rows");
  }
  if (std::cmp_less(out.size(), length)) {
    return arrow::Status::Invalid("room for the matches of ", out.size(), " of ", length,
                                  " probe rows");
  }
  const std::span<JoinMatches> matches = out.first(static_cast<std::size_t>(length));
  std::ranges::fill(matches, JoinMatches{});
  if (length == 0 || rows_.empty()) {
    return arrow::Status::OK();
  }
  const JoinMatches every{.begin = 0, .end = Narrow<std::uint32_t>(rows_.size())};
  return NoBadAlloc("a join probe", [&] -> arrow::Status {
    ARROW_ASSIGN_OR_RAISE(const RowMask mask, RowMask::Make(std::span<const arrow::Array* const>{},
                                                            selection, length, pool));
    mask.ForEachRun([&](int64_t position, int64_t count) {
      std::fill_n(matches.begin() + position, count, every);
    });
    return arrow::Status::OK();
  });
}

// ---- JoinTableBuilder ----

JoinTableBuilder::JoinTableBuilder(std::shared_ptr<const JoinBuildSpec> spec, int64_t num_parts,
                                   arrow::internal::Executor* executor, MemoryBudget* budget)
    : spec_(std::move(spec)), num_parts_(num_parts), executor_(executor), budget_(budget) {}

JoinTableBuilder::~JoinTableBuilder() = default;

arrow::Result<std::unique_ptr<JoinTableBuilder>> JoinTableBuilder::Make(
    std::shared_ptr<const JoinBuildSpec> spec, int64_t num_parts,
    arrow::internal::Executor* executor, int64_t max_pending, MemoryBudget* budget,
    ProfileNode* profile) {
  if (spec == nullptr) {
    return arrow::Status::Invalid("a join build without a spec");
  }
  if (num_parts < 0) {
    return arrow::Status::Invalid("a join build of ", num_parts, " parts");
  }
  return NoBadAlloc("a join build", [&] -> arrow::Result<std::unique_ptr<JoinTableBuilder>> {
    std::unique_ptr<JoinTableBuilder> builder(
        new JoinTableBuilder(std::move(spec), num_parts, executor, budget));
    builder->memory_.Reset(budget);
    int64_t bytes = 0;
    if (__builtin_mul_overflow(num_parts, int64_t{sizeof(std::shared_ptr<const JoinBuildPart>)},
                               &bytes)) {
      return arrow::Status::OutOfMemory("a join build of ", num_parts, " parts");
    }
    ARROW_RETURN_NOT_OK(builder->memory_.Resize(bytes));
    builder->out_of_memory_ = arrow::Status::OutOfMemory("out of memory in a join build");
    builder->parts_.resize(static_cast<std::size_t>(num_parts));
    for (MemoryReservation& memory : builder->segment_memory_) {
      memory.Reset(budget);
    }
    builder->lanes_ =
        std::make_unique<PartitionLanes>(kJoinPartitions, executor, max_pending, budget);
    builder->lanes_->set_profile(profile);
    return builder;
  });
}

arrow::Status JoinTableBuilder::Add(int64_t part, std::shared_ptr<const JoinBuildPart> rows) {
  return NoBadAlloc("a join build", [&] -> arrow::Status {
    // The build's failure comes first. A merge that failed on the executor is one as soon as it is
    // known, whatever this part is: Merged() waits for the other merges and keeps the failure.
    if (failed_.ok() && lanes_->failed()) {
      return Merged();
    }
    ARROW_RETURN_NOT_OK(failed_);
    if (finished_) {
      return arrow::Status::Invalid("join build part ", part, " added after the build finished");
    }
    if (part < 0 || part >= num_parts_) {
      return arrow::Status::Invalid("join build part ", part, " of ", num_parts_, " parts");
    }
    if (rows == nullptr || rows->spec() != spec_) {
      return arrow::Status::Invalid("join build part ", part, " of another build");
    }
    std::shared_ptr<const JoinBuildPart>& slot = parts_[static_cast<std::size_t>(part)];
    if (slot != nullptr) {
      return arrow::Status::Invalid("join build part ", part, " added twice");
    }
    slot = std::move(rows);
    // Each part is released once, in order: it counts as released before Release runs. A release
    // that fails fails the build, std::bad_alloc included (out_of_memory_ was made ahead: nothing
    // is allocated here), so no exception leaves a part to release again or the build going on.
    while (next_part_ < num_parts_ && parts_[static_cast<std::size_t>(next_part_)] != nullptr) {
      const int64_t releasing = next_part_++;
      try {
        failed_ = Release(releasing);
      } catch (const std::bad_alloc&) {
        failed_ = std::move(out_of_memory_);  // once: the build stops at its first failure
      }
      if (!failed_.ok()) {
        return Merged();  // a merge of an earlier part may have failed: it comes first
      }
    }
    return arrow::Status::OK();
  });
}

arrow::Status JoinTableBuilder::Release(int64_t part) {
  const std::shared_ptr<const JoinBuildPart>& rows = parts_[static_cast<std::size_t>(part)];
  const std::uint64_t num_rows = num_rows_ + static_cast<std::uint64_t>(rows->num_rows_);
  if (num_rows > kMaxRows) {
    return TooManyRows();
  }
  // Every piece has a row: the chunks are no more than the rows.
  const auto first_chunk = Narrow<std::uint32_t>(num_chunks_);
  // The merge function is made before any count changes.
  PartitionLanes::Merge merge;
  if (!rows->pieces_.empty()) {
    merge = [this, rows, first_chunk](std::size_t partition) {
      return Merge(partition, *rows, first_chunk);
    };
  }
  if (rows->num_rows_ > 0) {
    min_key_ = num_rows_ == 0 ? rows->min_key_ : std::min(min_key_, rows->min_key_);
    max_key_ = num_rows_ == 0 ? rows->max_key_ : std::max(max_key_, rows->max_key_);
  }
  num_rows_ = num_rows;
  input_rows_ += rows->input_rows_;
  null_key_rows_ += rows->null_key_rows_;
  holds_null_equal_nulls_ = holds_null_equal_nulls_ || rows->holds_null_equal_nulls_;
  num_chunks_ += rows->pieces_.size();
  if (!merge) {
    return arrow::Status::OK();
  }
  return lanes_->Add(part, std::move(merge));
}

arrow::Status JoinTableBuilder::Merge(std::size_t partition, const JoinBuildPart& part,
                                      std::uint32_t first_chunk) {
  std::vector<JoinTable::Segment>& segments = segments_[partition];
  std::size_t added = 0;
  for (const JoinBuildPart::Piece& piece : part.pieces_) {
    if (piece.start[partition + 1] > piece.start[partition]) {
      ++added;
    }
  }
  if (segments.size() + added > segments.capacity()) {
    const std::size_t capacity = std::max(segments.size() + added, 2 * segments.capacity());
    ARROW_RETURN_NOT_OK(
        segment_memory_[partition].Resize(Narrow<int64_t>(capacity * sizeof(JoinTable::Segment))));
    segments.reserve(capacity);
  }
  std::uint32_t chunk = first_chunk;
  for (const JoinBuildPart::Piece& piece : part.pieces_) {
    const std::uint32_t begin = piece.start[partition];
    const std::uint32_t end = piece.start[partition + 1];
    if (end > begin) {
      segments.push_back(JoinTable::Segment{
          .hashes = piece.hashes.data() + begin, .chunk = chunk, .begin = begin, .end = end});
    }
    ++chunk;
  }
  return arrow::Status::OK();
}

arrow::Status JoinTableBuilder::Merged() {
  return NoBadAlloc("a join build", [this] {
    // The failure of the earliest part decides, as in the serial order. A failed release hands no
    // later part to the merges, so a merge failure is of that part or an earlier one: it wins.
    arrow::Status merged = lanes_->Finish();
    if (!merged.ok()) {
      failed_ = std::move(merged);
    }
    return failed_;
  });
}

bool CanPublishKeyFilter(const std::shared_ptr<const JoinBuildSpec>& spec) {
  // One key, and of a type a Parquet scan decodes to the same values the build hashed: the probe
  // side hashes with KeyHashes over the scan's own array, so the two agree only when the one key
  // column is there to hash. (The same restriction LeadingKeyField states for a sort key.)
  return spec != nullptr && spec->keys().size() == 1 &&
         (plan::IsInteger(spec->keys().front().type) ||
          spec->keys().front().type == plan::LogicalType::kDate);
}

std::shared_ptr<KeyFilter> JoinTableBuilder::TryMakeJoinBitmap(int64_t rows) const {
  // Outside even the sparse direct layout, the table is guaranteed to be hashed.
  // A small bitmap can stay cache-resident even for a sparse key domain. Bound
  // outliers relative to the build and retain the original limit for larger bitmaps.
  constexpr int64_t kSmallSpan = int64_t{4} * 1024 * 1024 * 8;
  constexpr int64_t kMaxSpan = int64_t{96} * 1024 * 1024 * 8;
  const auto& key = spec_->keys().front();
  const Int128 span = Int128{max_key_} - min_key_ + 1;
  const int64_t slots_per_row = span <= kSmallSpan ? 1024 : 64;
  if ((key.type != plan::LogicalType::kInteger && key.type != plan::LogicalType::kBigInt) ||
      span <= Int128{kSparseDirectSlotsPerRow} * rows || span > kMaxSpan ||
      span > Int128{slots_per_row} * rows || KeyFilter::BloomBytes(rows, budget_) == 0) {
    return nullptr;
  }
  const bool publish_keys = rows <= KeyFilter::kMaxPublishedKeys;
  const auto limit = budget_ == nullptr ? std::nullopt : budget_->limit();
  if (limit) {
    // The filter is built before Finish. If the finished table puts the probe
    // under pressure, the scan runs one task at a time even if the bits fit.
    // BuildDirectory needs at most one slot per row and rounds up to fewer
    // than two buckets per row, plus two sentinels per partition.
    using Chunk = std::shared_ptr<arrow::RecordBatch>;
    const auto chunks = num_chunks_ * (sizeof(Chunk) + sizeof(JoinTable::KeyView));
    const auto entries = num_rows_ * (sizeof(JoinRowRef) + sizeof(JoinTable::KeySlot));
    const auto buckets = 2 * (num_rows_ + kJoinPartitions) * sizeof(std::uint32_t);
    auto extra = Narrow<int64_t>(sizeof(int) + chunks + entries + buckets);
    for (const auto& part : parts_) {
      extra += Narrow<int64_t>(part->null_pieces_.size() * sizeof(Chunk));
      // Finish frees the temporary hashes when it drops the last reference.
      if (part->budget_ == budget_ && part.use_count() == 1) {
        extra -= part->hash_bytes_;
      }
    }
    // Include the bitmap's whole words and the sorted list before allocating either.
    extra += arrow::bit_util::BytesForBits(
        arrow::bit_util::RoundUpToMultipleOf64(static_cast<int64_t>(span)));
    if (publish_keys) {
      extra += rows * Narrow<int64_t>(sizeof(Int128));
    }
    if (extra > (*limit / 2) - budget_->bytes_allocated()) {
      return nullptr;
    }
  }
  try {
    auto bitmap = KeyFilter::AllocateBitmap(min_key_, static_cast<int64_t>(span), budget_);
    if (!bitmap) {
      return nullptr;
    }
    std::vector<Int128> published;
    if (publish_keys) {
      if (!bitmap->ReserveKeys(rows) || (budget_ != nullptr && budget_->under_pressure())) {
        return nullptr;
      }
      published.reserve(Narrow<std::size_t>(rows));
    }
    // Release combined the bounds over these same non-NULL pieces.
    for (const auto& part : parts_) {
      for (const auto& piece : part->pieces_) {
        const auto& values = *piece.rows->column_data(key.index);
        VisitDirectType(key.type, [&]<class T>(T /*type*/) {
          const std::span<const T> keys(values.GetValues<T>(1), Narrow<std::size_t>(values.length));
          for (const auto value : keys) {
            bitmap->AddExact(value);
          }
          if (publish_keys) {
            published.insert(published.end(), keys.begin(), keys.end());
          }
        });
      }
    }
    bitmap->keys_ = rows;
    bitmap->PublishKeys(std::move(published), min_key_, max_key_);
    return bitmap;
  } catch (const std::bad_alloc&) {
    return nullptr;  // Release both reservations and let the caller try Bloom.
  }
}

bool JoinTableBuilder::WouldAllocateBloom() const {
  return CanPublishKeyFilter(spec_) &&
         KeyFilter::BloomBytes(Narrow<int64_t>(num_rows_), budget_) != 0;
}

arrow::Result<std::shared_ptr<KeyFilter>> JoinTableBuilder::MakeKeyFilter(
    std::optional<int64_t> max_bloom_rows, bool allow_bitmap) const {
  if (!CanPublishKeyFilter(spec_)) {
    return nullptr;
  }
  // Release has already combined the bounds of all nonempty parts for a direct
  // candidate, even if a sparse domain ultimately requires a hashed table. Below
  // the publication limit the exact key list can prune gaps within that range.
  const auto& key = spec_->keys().front();
  if (max_bloom_rows && next_part_ == num_parts_ && failed_.ok() && num_rows_ > 0 &&
      spec_->direct_candidate() && !spec_->any_null_equal()) {
    const auto rows = Narrow<int64_t>(num_rows_);
    if (rows > KeyFilter::kMaxPublishedKeys && rows > *max_bloom_rows) {
      return KeyFilter::Make(rows, budget_, std::pair{min_key_, max_key_});
    }
    if (allow_bitmap && rows <= *max_bloom_rows) {
      if (auto bitmap = TryMakeJoinBitmap(rows)) {
        return bitmap;
      }
    }
  }
  int64_t rows = 0;
  for (const std::shared_ptr<const JoinBuildPart>& part : parts_) {
    if (part != nullptr) {
      rows += part->num_rows();
    }
  }
  ARROW_ASSIGN_OR_RAISE(std::shared_ptr<KeyFilter> filter, KeyFilter::Make(rows, budget_));
  if (filter == nullptr) {
    return nullptr;  // no keys, or no room: the probe runs as it does without one
  }
  // In part order, though the order cannot matter: setting a bit twice sets it once, so the filter
  // is the same whatever order the parts arrived in or the merges ran in. The key values are
  // collected in the same walk, and sorting them is PublishKeys's, so their order does not matter
  // either.
  //
  // Only up to kMaxPublishedKeys of them are kept: past that the interval is published alone, which
  // costs one pass and no memory. The pieces are read for both because they are about to be freed
  // -- Finish keeps no hash, and the direct layout keeps no key either.
  const int key_column = key.index;
  // The budget approves the values before they are held, not after: ReserveKeys charges them, and
  // only then are they collected. Asked in this order so that a budget too tight for them costs
  // neither the memory nor the pass -- and so that the bytes are never briefly unaccounted, which
  // a reservation made after the fact would leave them.
  const bool keep_values = rows <= KeyFilter::kMaxPublishedKeys && filter->ReserveKeys(rows);
  std::vector<Int128> values;
  if (keep_values) {
    values.reserve(static_cast<std::size_t>(rows));
  }
  std::optional<Int128> min;
  std::optional<Int128> max;
  bool integer_keys = true;
  for (const std::shared_ptr<const JoinBuildPart>& part : parts_) {
    if (part == nullptr) {
      continue;
    }
    // A NULL of a NULL-equal key is in the bits, as the NULL hash a probe's NULL has, but it is no
    // value to publish: a part of NULLs, or of values outside the others, may hold a match.
    integer_keys = integer_keys && !part->holds_null_equal_nulls_;
    for (const JoinBuildPart::Piece& piece : part->pieces_) {
      filter->Add(piece.hashes);
      if (!integer_keys || piece.rows == nullptr || key_column < 0 ||
          key_column >= piece.rows->num_columns()) {
        integer_keys = false;
        continue;
      }
      integer_keys = CollectKeyValues(*piece.rows->column(key_column),
                                      keep_values ? &values : nullptr, min, max);
    }
  }
  // A part of the probe's scan is ruled out by these (D2). Nothing is published when the keys are
  // not integers in the engine's domain, or when every one of them was NULL -- a part can only be
  // compared against a value, and a build of NULL keys alone matches nothing in any case.
  if (integer_keys && min.has_value() && max.has_value()) {
    filter->PublishKeys(keep_values ? std::move(values) : std::vector<Int128>{}, *min, *max);
  }
  return filter;
}

arrow::Result<std::shared_ptr<const JoinTable>> JoinTableBuilder::Finish(
    std::atomic<bool>* speculative_memory_used, ProfileNode* profile) {
  if (finished_) {
    return arrow::Status::Invalid("a join build finished twice");
  }
  finished_ = true;
  arrow::Result<std::shared_ptr<const JoinTable>> table = NoBadAlloc(
      "a join build",
      [this, speculative_memory_used, profile] -> arrow::Result<std::shared_ptr<const JoinTable>> {
        ARROW_RETURN_NOT_OK(Merged());
        if (next_part_ < num_parts_) {
          return arrow::Status::Invalid("join build part ", next_part_, " was not added");
        }
        std::shared_ptr<JoinTable> built(new JoinTable(spec_, budget_));
        built->input_rows_ = input_rows_;
        built->null_key_rows_ = null_key_rows_;
        built->null_equal_nulls_ = holds_null_equal_nulls_;
        ARROW_RETURN_NOT_OK(
            built->Build(parts_, segments_, min_key_, max_key_, executor_, profile));
        ARROW_RETURN_NOT_OK(
            built->MakeCompositeFilter(segments_, speculative_memory_used, profile));
        return built;
      });
  // Whatever the outcome, the parts' hashes and the runs go; a table holds the parts' rows it
  // needs.
  Free(parts_);
  memory_.Release();
  for (std::size_t p = 0; p < kJoinPartitions; ++p) {
    Free(segments_[p]);
    segment_memory_[p].Release();
  }
  return table;
}

}  // namespace antb1::exec
