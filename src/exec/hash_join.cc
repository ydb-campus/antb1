#include "hash_join.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/compute/api_vector.h>
#include <arrow/compute/exec.h>
#include <arrow/util/bit_util.h>
#include <arrow/util/bitmap_generate.h>
#include <arrow/util/bitmap_ops.h>
#include <arrow/util/hashing.h>

#include "antb1/common/check.h"
#include "antb1/common/narrow.h"
#include "antb1/exec/compute.h"
#include "antb1/exec/join_table.h"
#include "antb1/exec/key_filter.h"
#include "antb1/exec/memory_budget.h"
#include "antb1/exec/operator.h"
#include "antb1/exec/profile.h"
#include "antb1/exec/scan_filter.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/optimizer.h"
#include "antb1/plan/shared_sub_plans.h"

#include "encoded_lookup_cache.h"
#include "gather.h"
#include "key_routing_hash.h"
#include "key_table.h"
#include "part_operators.h"
#include "part_scheduler.h"
#include "partition_lanes.h"
#include "pool_vector.h"
#include "scalar_subquery.h"
#include "slice.h"

namespace antb1::exec {
namespace {

using BuildPart = std::shared_ptr<const JoinBuildPart>;

// SharedSetLookupKeys guarantees the same scan, encoded fields and single-key inner joins.
// Each binding has its own column IDs. Compare the final physical positions and payloads.
bool SameLookupBuild(const JoinBuildSpec& a, const JoinBuildSpec& b) {
  if (a.keys().front().index != b.keys().front().index ||
      a.keys().front().type != b.keys().front().type || a.null_equal(0) != b.null_equal(0) ||
      a.keep_null_keys() != b.keep_null_keys() || !a.schema()->Equals(*b.schema())) {
    return false;
  }
  for (int i = 0; i < a.schema()->num_fields(); ++i) {
    if (a.retains(i) != b.retains(i)) {
      return false;
    }
  }
  return true;
}

// The build owns all strings for the duration of this check. Index its rows directly, without
// copying keys or producing group IDs. On an oversized index or a long probe chain, release
// both temporary arrays before letting the general check retry.
arrow::Result<std::optional<bool>> TryUniqueBinaryKeys(const JoinTable& table, int field,
                                                       arrow::MemoryPool* pool,
                                                       ProfileNode* profile) {
  const auto rows = table.rows();
  constexpr auto kMaxSlots = plan::kMaxSharedResultBytes / sizeof(std::uint32_t);
  if (rows.size() > kMaxSlots / 2) {
    return std::nullopt;
  }
  PoolVector<const arrow::BinaryArray*> columns(pool);
  ARROW_RETURN_NOT_OK(columns.Reserve(table.chunks().size()));
  for (const auto& batch : table.chunks()) {
    const auto& column = batch->columns()[Narrow<std::size_t>(field)];
    if (column->null_count() != 0) {
      return false;
    }
    columns.push_back(static_cast<const arrow::BinaryArray*>(column.get()));
  }
  const auto key_at = [&](std::size_t index) {
    const auto ref = rows[index];
    return columns[ref.chunk]->GetView(ref.row);
  };

  // At most half full, so a one-based row index fits in the mask (zero is empty).
  // The spare bits hold a hash tag to avoid chasing unrelated strings on collisions.
  const auto capacity = std::bit_ceil(2 * rows.size());
  const auto mask = Narrow<std::uint32_t>(capacity - 1);
  PoolVector<std::uint32_t> slots(pool);
  ARROW_RETURN_NOT_OK(slots.Assign(capacity, 0));
  if (profile != nullptr) {
    profile->Max("dimension_key_index", MetricUnit::kBytes,
                 slots.memory_usage() + columns.memory_usage());
  }
  for (std::size_t i = 0; i < rows.size(); ++i) {
    const auto key = key_at(i);
    // Mix short strings with a common prefix before extracting the tag and bucket.
    const auto value =
        arrow::internal::ComputeStringHash<0>(key.data(), Narrow<int64_t>(key.size()));
    const auto hash = FinishGroupKeyHash(MixGroupKeyHash(kGroupKeySeed, value));
    const auto tag = Narrow<std::uint32_t>(hash >> 32U) & ~mask;
    auto pos = Narrow<std::uint32_t>(hash & mask);
    constexpr int kMaxProbes = 64;
    for (int probes = 0; slots[pos] != 0; ++probes) {
      if (probes == kMaxProbes) {
        return std::nullopt;
      }
      const auto entry = slots[pos];
      if ((entry & ~mask) == tag && key_at((entry & mask) - 1) == key) {
        return false;
      }
      pos = (pos + 1) & mask;
    }
    slots[pos] = tag | Narrow<std::uint32_t>(i + 1);
  }
  return true;
}

// Deferred dimension joins replace equality on a business key with equality on the surrogate
// key of this build. Verify the *same retained values* the join probes and gathers. The join
// index already determined uniqueness and counted NULL surrogate keys when it was built.
arrow::Result<bool> VerifyDimension(const JoinTable& table, int business_field,
                                    const ExecContext& ctx, ProfileNode* profile) {
  if (table.empty() || table.has_null() || !table.unique() || business_field < 0 ||
      business_field >= table.spec().schema()->num_fields() ||
      !table.spec().retains(business_field)) {
    return false;
  }
  const auto& type = table.spec().schema()->field(business_field)->type();
  if (type->id() == arrow::Type::BINARY || type->id() == arrow::Type::STRING) {
    // A buffer wrapper can throw even when the pool has room. Keep both the failure
    // and the index's scratch accounting local so the general check can reuse the build.
    const auto result = KeyTableNoBadAlloc([&] {
      MemoryBudget scratch(plan::kMaxSharedResultBytes, ctx.pool);
      return TryUniqueBinaryKeys(table, business_field, &scratch, profile);
    });
    if (result.ok()) {
      const auto& unique = *result;
      if (unique.has_value()) {
        return *unique;
      }
    } else if (!result.status().IsOutOfMemory()) {
      return result.status();
    }
  }
  MemoryBudget scratch(plan::kMaxSharedResultBytes, ctx.pool);
  arrow::compute::ExecContext kernels(&scratch);
  ARROW_ASSIGN_OR_RAISE(auto business_keys,
                        MakeKeyTable({type}, &kernels, {}, ctx.budget, profile));
  for (const auto& batch : table.chunks()) {
    const auto& column = batch->column(business_field);
    if (column->null_count() != 0) {
      return false;
    }
    ARROW_ASSIGN_OR_RAISE(const auto ids, business_keys->Consume({{column}, column->length()}));
    if (ids.after - ids.before != column->length()) {
      return false;
    }
  }
  return true;
}

// Frees the memory of `values` (clear() keeps it).
template <class T>
void Free(std::vector<T>& values) {
  std::vector<T>().swap(values);
}

// `values` resized to `size`, its growth reserved on `memory` before it is allocated.
template <class T>
arrow::Status Fit(std::vector<T>& values, std::size_t size, MemoryReservation& memory) {
  if (size > values.capacity()) {
    ARROW_RETURN_NOT_OK(
        memory.Resize(memory.bytes() + Narrow<int64_t>((size - values.capacity()) * sizeof(T))));
    values.reserve(size);
  }
  values.resize(size);
  return arrow::Status::OK();
}

// The join outputs the left fields, then the right fields. The probe and build nullability
// reflect padding. A preserved build can also emit NULL keys or stand-ins for discarded columns.
std::shared_ptr<arrow::Schema> JoinSchema(const arrow::Schema& probe, const JoinBuildSpec& build,
                                          plan::BuildSide build_side, bool nullable_probe,
                                          bool nullable_build = true) {
  arrow::FieldVector build_fields = build.schema()->fields();
  for (int c = 0; c < build.schema()->num_fields(); ++c) {
    if (nullable_build || !build.retains(c)) {
      auto& field = build_fields[static_cast<std::size_t>(c)];
      field = field->WithNullable(true);
    }
  }
  if (!nullable_build && build.keep_null_keys()) {
    for (const plan::BoundColumn& key : build.keys()) {
      auto& field = build_fields[static_cast<std::size_t>(key.index)];
      field = field->WithNullable(true);
    }
  }
  arrow::FieldVector probe_fields = probe.fields();
  if (nullable_probe) {
    for (std::shared_ptr<arrow::Field>& field : probe_fields) {
      field = field->WithNullable(true);
    }
  }
  const bool build_left = build_side == plan::BuildSide::kLeft;
  arrow::FieldVector fields = build_left ? build_fields : probe_fields;
  const arrow::FieldVector& right = build_left ? probe_fields : build_fields;
  fields.insert(fields.end(), right.begin(), right.end());
  return arrow::schema(std::move(fields));
}

// A candidate (an index of JoinTable::rows()) that names no build row: a left join's padded row.
constexpr std::uint32_t kPadded = std::numeric_limits<std::uint32_t>::max();

// The most bytes of VARCHAR values that one window of a one-row join appends: the values' columns
// repeat each value once per row, so a window holds fewer rows than batch_size when they are long
// (one row at least).
constexpr int64_t kOneRowWindowBytes = int64_t{1024} * 1024;

// The values of the single row of `table` as columns of up to max(ctx.batch_size, 1) rows, fewer
// when its VARCHAR values are long (kOneRowWindowBytes), from ctx.pool.
// Reads every column of the row directly, asking neither `retains()` nor `ChunkColumns`, so a
// dropped column would become a null-typed scalar rather than abort. It cannot happen today -- a
// one-row join's spec comes from `Keyless`, which retains everything -- and the check below says
// so, so that giving one a retain set has to deal with this reader too.
arrow::Result<std::shared_ptr<const OneRowValues>> OneRowValuesOf(const JoinTable& table,
                                                                  const ExecContext& ctx) {
  ANTB1_CHECK(table.spec().retains_all());
  const JoinRowRef ref = table.rows().front();
  const arrow::RecordBatch& chunk = *table.chunks()[ref.chunk];
  std::vector<std::shared_ptr<arrow::Scalar>> scalars;
  scalars.reserve(static_cast<std::size_t>(chunk.num_columns()));
  int64_t varchar_bytes = 0;
  for (int c = 0; c < chunk.num_columns(); ++c) {
    ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Scalar> scalar,
                          chunk.column(c)->GetScalar(ref.row));
    if (scalar->is_valid && scalar->type->id() == arrow::Type::BINARY) {
      varchar_bytes += static_cast<const arrow::BinaryScalar&>(*scalar).value->size();
    }
    scalars.push_back(std::move(scalar));
  }
  const int64_t batch_size = std::max<int64_t>(ctx.batch_size, 1);
  auto values = std::make_shared<OneRowValues>();
  values->rows = varchar_bytes == 0
                     ? batch_size
                     : std::clamp<int64_t>(kOneRowWindowBytes / varchar_bytes, 1, batch_size);
  values->columns.reserve(scalars.size());
  for (const std::shared_ptr<arrow::Scalar>& scalar : scalars) {
    ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Array> column,
                          arrow::MakeArrayFromScalar(*scalar, values->rows, ctx.pool));
    values->columns.push_back(std::move(column));
  }
  return values;
}

// The columns of `table` for its gathers (JoinColumns): every chunk's array of every field of its
// build schema, the vector charged to `budget` before it is made.
arrow::Result<std::shared_ptr<const JoinColumns>> MakeJoinColumns(
    std::shared_ptr<const JoinTable> table, MemoryBudget* budget,
    std::optional<int> tuple_id_field) {
  auto columns = std::make_shared<JoinColumns>();
  const int fields = table->spec().schema()->num_fields();
  columns->memory.Reset(budget);
  ARROW_RETURN_NOT_OK(
      columns->memory.Resize(ChunkColumns::MemoryUsage(table->chunks().size(), fields)));
  columns->arrays = ChunkColumns(table->chunks(), fields);
  if (tuple_id_field && *tuple_id_field >= 0 && *tuple_id_field < fields &&
      table->spec().retains(*tuple_id_field) &&
      table->spec().schema()->field(*tuple_id_field)->type()->id() == arrow::Type::INT32 &&
      std::ranges::all_of(
          columns->arrays.column(*tuple_id_field),
          [](const auto* array) { return array->null_count() == 0; })) {
    columns->tuple_id_field = tuple_id_field;
  }
  columns->table = std::move(table);
  return std::shared_ptr<const JoinColumns>(std::move(columns));
}

// Whether equal keys of `type` hold equal bytes, so that every build row of a key's range holds the
// probe key's bytes: KeysEqual compares bytes, the direct layout one integer (join_table.cc). No
// default: a key type added later -- a DOUBLE, whose -0.0 equals 0.0 -- is decided here first.
bool KeyEqualityIsBytewise(plan::LogicalType type) {
  switch (type.id()) {
    case plan::LogicalType::kSmallInt:
    case plan::LogicalType::kInteger:
    case plan::LogicalType::kBigInt:
    case plan::LogicalType::kUSmallInt:
    case plan::LogicalType::kHugeInt:
    case plan::LogicalType::kDecimal:
    case plan::LogicalType::kVarchar:
    case plan::LogicalType::kDate:
    case plan::LogicalType::kTimestamp:
      return true;
    case plan::LogicalType::kDouble:  // never a join key (JoinBuildSpec::Make)
    case plan::LogicalType::kBoolean:
      return false;
  }
  return false;
}

}  // namespace

namespace {

class JoinReassociationRejection final : public arrow::StatusDetail {
 public:
  static constexpr const char* kTypeId = "antb1::exec::JoinReassociationRejection";
  const char* type_id() const override { return kTypeId; }
  std::string ToString() const override { return "reassociated join build exceeded its row limit"; }
};

arrow::Status CheckBuildRows(std::atomic<int64_t>* remaining, int64_t rows, int64_t limit,
                             ProfileNode* profile) {
  if (remaining == nullptr) {
    return arrow::Status::OK();
  }
  const int64_t before = remaining->fetch_sub(rows, std::memory_order_relaxed);
  if (before < rows) {
    // Report the first crossing only, even when parallel parts exceed the bound together.
    if (before >= 0 && profile != nullptr) {
      TraceChoice(profile, "runtime", "build_guard", plan::TraceOutcome::kRejected, "row_limit",
                  {{"limit", limit},
                   {"before", limit - before},
                   {"batch_rows", rows},
                   {"rows", static_cast<uint64_t>(limit - before) + static_cast<uint64_t>(rows)}});
    }
    return arrow::Status::CapacityError("reassociated join build exceeded its row limit")
        .WithDetail(std::make_shared<JoinReassociationRejection>());
  }
  return arrow::Status::OK();
}

}  // namespace

bool JoinReassociationRejected(const arrow::Status& status) {
  return status.detail() != nullptr &&
         std::string_view(status.detail()->type_id()) == JoinReassociationRejection::kTypeId;
}

// ---- JoinBuild ----

JoinBuild::JoinBuild(std::shared_ptr<const JoinBuildSpec> spec, PartPipeline pipeline,
                     int64_t num_parts, std::vector<std::shared_ptr<JoinBuild>> builds,
                     ProfileNode* profile, plan::JoinKind kind,
                     std::optional<int> verify_dimension_business_field)
    : spec_(std::move(spec)),
      pipeline_(std::make_shared<const PartPipeline>(std::move(pipeline))),
      num_parts_(num_parts),
      builds_(std::move(builds)),
      profile_(profile),
      kind_(kind),
      verify_dimension_business_field_(verify_dimension_business_field) {
  ANTB1_CHECK(spec_ != nullptr && *pipeline_);
}

JoinBuild::JoinBuild(std::shared_ptr<const JoinBuildSpec> spec, std::unique_ptr<Operator> input,
                     ProfileNode* profile, plan::JoinKind kind,
                     std::optional<int> verify_dimension_business_field)
    : spec_(std::move(spec)),
      input_(std::move(input)),
      profile_(profile),
      kind_(kind),
      verify_dimension_business_field_(verify_dimension_business_field) {
  ANTB1_CHECK(spec_ != nullptr && input_ != nullptr);
}

JoinBuild::JoinBuild(std::shared_ptr<const JoinBuild> membership_source, ProfileNode* consumer)
    : profile_(consumer),
      kind_(plan::JoinKind::kSemi),
      membership_source_(std::move(membership_source)) {
  ANTB1_CHECK(membership_source_ != nullptr);
  const auto kind = membership_source_->kind();
  const bool supported = kind == plan::JoinKind::kInner || kind == plan::JoinKind::kLeft;
  ANTB1_CHECK(supported);
  spec_ = membership_source_->spec();
}

JoinBuild::~JoinBuild() = default;

arrow::Status JoinBuild::Prepare(ExecContext& ctx) {
  Release();
  if (filter_use_ == FilterUse::kDirectRange) {
    union_range_filter_used_ = ctx.union_range_filter_used;
    allow_union_range_filter_ = ctx.budget == nullptr || union_range_filter_used_ != nullptr;
  }
  if (membership_source_ != nullptr) {
    // The enclosing join prepares its build before opening this probe. Keep the SEMI's
    // ordinary exact lookup, including NULL handling and one output per matching probe.
    if (!membership_source_->table() || !membership_source_->columns()) {
      return arrow::Status::Invalid("membership probe before its enclosing join build");
    }
    table_ = membership_source_->table();
    columns_ = membership_source_->columns();
    key_filter_ = membership_source_->key_filter();
    needs_pruning_retry_ = membership_source_->needs_pruning_retry();
    if (profile_ != nullptr) {
      profile_->AddNoThrow("reused_membership_build", MetricUnit::kCount, 1);
    }
    return arrow::Status::OK();
  }
  const CpuScope cpu(profile_);
  const auto start = std::chrono::steady_clock::now();
  arrow::Status status;
  try {
    status = lookup_cache_ == nullptr ? BuildTable(ctx) : PrepareLookup(ctx);
  } catch (const std::bad_alloc&) {
    Release();  // before the status, whose message allocates
    status = arrow::Status::OutOfMemory("out of memory in a join build");
  }
  if (!status.ok()) {
    Release();
  }
  if (profile_ != nullptr) {
    profile_->AddTime(std::chrono::steady_clock::now() - start);
    profile_->AddInstance();
  }
  return status;
}

bool JoinBuild::TryUseUnionRangeFilter() const {
  if (union_range_filter_used_ != nullptr) {
    union_range_filter_used_->store(true, std::memory_order_relaxed);
  }
  return allow_union_range_filter_;
}

arrow::Status JoinBuild::PrepareLookup(ExecContext& ctx) {
  auto& cache = *lookup_cache_;
  const bool ordinary = ctx.join_filter == CombinedJoinFilter::kOrdinary;
  if (ordinary && cache.columns != nullptr && cache.columns->tuple_id_field == tuple_id_field_ &&
      SameLookupBuild(cache.columns->table->spec(), *spec_)) {
    columns_ = cache.columns;
    table_ = columns_->table;
    key_filter_ = cache.key_filter;
    if (profile_ != nullptr) {
      profile_->Add("reused_lookup_build", MetricUnit::kCount, 1);
    }
    if (last_lookup_) {
      cache.ReleaseBuild();
    }
    return arrow::Status::OK();
  }
  cache.ReleaseBuild();
  ARROW_RETURN_NOT_OK(BuildTable(ctx));
  // Publish only after a successful drain, close and finish. Speculative builds decide
  // independently whether scan pruning must be retried.
  if (ordinary && !last_lookup_ && cache.complete) {
    cache.columns = columns_;
    cache.key_filter = key_filter_;
  }
  return arrow::Status::OK();
}

arrow::Status JoinBuild::PrepareMarks(ExecContext& ctx) {
  if (table_ == nullptr) {
    return arrow::Status::Invalid("marks for a join build that is not prepared");
  }
  ARROW_ASSIGN_OR_RAISE(marks_, JoinMarks::Make(table_->num_rows(), ctx.budget));
  if (reject_fields_) {
    ARROW_ASSIGN_OR_RAISE(rejected_, JoinMarks::Make(table_->num_rows(), ctx.budget));
  }
  return arrow::Status::OK();
}

int64_t JoinBuild::FinishProbePhase(bool keep_matched) {
  if (active_marks_ == nullptr) {
    active_marks_ = std::move(marks_);
    return active_marks_->KeepMatches(nullptr, true);
  }
  const int64_t survivors = active_marks_->KeepMatches(marks_.get(), keep_matched);
  marks_.reset();
  return survivors;
}

void JoinBuild::PublishSurvivors() { marks_ = std::move(active_marks_); }

arrow::Status JoinBuild::IndexActiveMarks(arrow::MemoryPool* pool) {
  return active_marks_->IndexMarked(pool);
}

void JoinBuild::Release() {
  input_lookup_unique_ = false;
  table_.reset();
  columns_.reset();
  values_.reset();
  marks_.reset();
  rejected_.reset();
  active_marks_.reset();
  key_filter_.reset();
  union_range_filter_used_ = nullptr;
  allow_union_range_filter_ = false;
  if (composite_pruning_) {
    composite_pruning_->ranges.reset();
  }
  if (component_filter_) {
    component_filter_->bitmap.reset();
    component_filter_->column = -1;
  }
  period_routes_.reset();
  needs_pruning_retry_ = false;
  ReleaseBuilds(builds_);
}

arrow::Result<std::vector<Batch>> JoinBuild::DrainInput(ExecContext& ctx, MemoryReservation& memory,
                                                        std::atomic<int64_t>* remaining) {
  std::vector<Batch> batches;
  arrow::Status status;
  bool out_of_memory = false;
  try {
    status = input_->Open(ctx);
    while (status.ok()) {
      arrow::Result<Batch> batch = input_->Next();
      if (!batch.ok()) {
        status = batch.status();
        break;
      }
      if (batch->end()) {
        break;
      }
      const int64_t rows = batch->selected_rows();
      if (rows == 0) {
        continue;
      }
      status = CheckBuildRows(remaining, rows, build_row_limit_.value_or(0), profile_);
      if (!status.ok()) {
        break;
      }
      if (batches.size() == batches.capacity()) {
        const std::size_t capacity = std::max<std::size_t>(16, 2 * batches.capacity());
        status = memory.Resize(Narrow<int64_t>(capacity * sizeof(Batch)));
        if (!status.ok()) {
          break;
        }
        batches.reserve(capacity);
      }
      batches.push_back(*std::move(batch));
    }
  } catch (const std::bad_alloc&) {
    out_of_memory = true;  // the input is closed first: nothing allocates before
  }
  const arrow::Status closed = input_->Close();  // also after a failure: it holds nothing
  if (out_of_memory) {
    return arrow::Status::OutOfMemory("out of memory in a join build");
  }
  ARROW_RETURN_NOT_OK(status);
  ARROW_RETURN_NOT_OK(closed);
  return batches;
}

arrow::Status JoinBuild::BuildTable(ExecContext& ctx) {
  // The builds the input probes come first (post-order).
  ARROW_RETURN_NOT_OK(PrepareBuilds(builds_, ctx));
  MemoryReservation batch_memory;  // the vector of `batches`
  batch_memory.Reset(ctx.budget);
  // A drained input's batches, one per part. Its tasks read them through a pointer and own none:
  // a worker may destroy a task's closure after its run, and so after Prepare has returned. The
  // scheduler, gone first, waits for every task it started, and the batches go on this thread.
  std::vector<Batch> batches;
  PartScheduler<BuildPart>::Task task;
  int64_t num_parts = num_parts_;
  std::atomic<int64_t> remaining{build_row_limit_.value_or(0)};
  auto* row_cap = build_row_limit_ ? &remaining : nullptr;
  if (pipeline_ != nullptr) {
    task = [pipeline = pipeline_, part_ctx = PartContext(ctx), spec = spec_, profile = profile_,
            row_cap,
            limit = build_row_limit_.value_or(0)](int64_t part, const std::atomic<bool>& stop,
                                                  PartReads& reads) -> arrow::Result<BuildPart> {
      const ProfileTimer part_time(profile, "part_time");
      auto rows = std::make_shared<JoinBuildPart>(spec, part_ctx.budget);
      ARROW_RETURN_NOT_OK(RunPart(
          *pipeline, part, part_ctx, stop, reads, [&](const Batch& batch) -> arrow::Result<bool> {
            if (row_cap != nullptr) {
              ARROW_RETURN_NOT_OK(CheckBuildRows(row_cap, batch.selected_rows(), limit, profile));
            }
            ARROW_RETURN_NOT_OK(rows->Append(batch, part_ctx.pool));
            return true;
          }));
      return rows;
    };
  } else {
    ARROW_ASSIGN_OR_RAISE(batches, DrainInput(ctx, batch_memory, row_cap));
    num_parts = static_cast<int64_t>(batches.size());
    task = [drained = &batches, spec = spec_, pool = ctx.pool, budget = ctx.budget,
            profile = profile_](int64_t part, const std::atomic<bool>& /*stop*/,
                                PartReads& /*reads*/) -> arrow::Result<BuildPart> {
      const ProfileTimer part_time(profile, "part_time");
      auto rows = std::make_shared<JoinBuildPart>(spec, budget);
      ARROW_RETURN_NOT_OK(rows->Append((*drained)[static_cast<std::size_t>(part)], pool));
      return rows;
    };
  }
  if (profile_ != nullptr) {
    profile_->Max("parts", MetricUnit::kCount, num_parts);
  }
  const int64_t window = PartWindow(ctx);
  ARROW_ASSIGN_OR_RAISE(
      std::unique_ptr<JoinTableBuilder> builder,
      JoinTableBuilder::Make(spec_, num_parts, ctx.executor, window, ctx.budget, profile_));
  arrow::Status status;
  {
    PartScheduler<BuildPart> scheduler(num_parts, std::move(task), ctx.executor, window, ctx.budget,
                                       ctx.knob_reads);
    // A part that runs out of memory runs again alone once the parts before it are merged. A
    // merge failure found here stays the build's: the next Add returns it.
    scheduler.set_profile(profile_);
    scheduler.set_before_retry([&builder] { static_cast<void>(builder->Merged()); });
    for (int64_t part = 0; !scheduler.done(); ++part) {
      arrow::Result<BuildPart> rows = [&] {
        const ProfileTimer wait(profile_, "wait");
        return scheduler.Next();
      }();
      if (!rows.ok()) {
        status = rows.status();
        break;
      }
      status = builder->Add(part, *std::move(rows));
      if (!status.ok()) {
        break;
      }
      if (pipeline_ == nullptr) {
        batches[static_cast<std::size_t>(part)] = Batch{};  // appended: no run of it is left
      }
    }
  }
  {
    // A merge failure is of an earlier part than any failure of the scheduler seen after it.
    const ProfileTimer tail(profile_, "lanes_tail");
    ARROW_RETURN_NOT_OK(builder->Merged());
  }
  ARROW_RETURN_NOT_OK(status);
  std::shared_ptr<KeyFilter> key_filter;
  std::shared_ptr<const KeyFilter> direct_range;
  {
    const ProfileTimer finish(profile_, "finish");
    const bool publishable = CanPublishKeyFilter(spec_);
    const bool ordinary =
        lookup_cache_ == nullptr && ctx.join_filter == CombinedJoinFilter::kOrdinary;
    // The freed Bloom bytes may admit optional state that leaves too little room for
    // this table or a later build. A bounded run must be able to retry with the Bloom.
    const bool bounded = ctx.budget != nullptr && ctx.budget->limit().has_value();
    const bool omit_bloom = publishable && ordinary && filter_use_ != FilterUse::kFull &&
                            (!bounded || ctx.unused_key_filter_used != nullptr);
    if (omit_bloom) {
      // Restoring an empty or unaffordable filter would repeat the same execution.
      if (bounded && builder->WouldAllocateBloom()) {
        ctx.unused_key_filter_used->store(true, std::memory_order_relaxed);
      }
    } else if (publishable) {
      // Finish frees the parts containing the per-row hashes (ADR 0029's D1).
      const ProfileTimer filter(profile_, "key_filter_build");
      auto* const retry = bounded ? ctx.range_only_filter_used : nullptr;
      const bool can_skip = !bounded || retry != nullptr;
      const auto limit = ordinary && can_skip ? max_bloom_rows_ : std::nullopt;
      const bool allow_bitmap = allow_bitmap_ && ctx.hashed_bitmap_used != nullptr;
      ARROW_ASSIGN_OR_RAISE(key_filter, builder->MakeKeyFilter(limit, allow_bitmap));
      const bool bitmap = key_filter != nullptr && key_filter->has_exact_bitmap();
      if (bitmap) {
        ctx.hashed_bitmap_used->store(true, std::memory_order_relaxed);
      }
      const bool range = key_filter != nullptr && key_filter->range_only();
      if (range && retry != nullptr) {
        retry->store(true, std::memory_order_relaxed);
      }
      if (profile_ != nullptr && key_filter != nullptr) {
        if (range) {
          profile_->Add("range_only_filter", MetricUnit::kCount, 1);
        }
        if (bitmap) {
          profile_->Add("hashed_bitmap", MetricUnit::kBytes, key_filter->bits_bytes());
        }
        const std::string_view reason = bitmap ? "hashed_bitmap" : "bloom";
        TraceChoice(profile_, "runtime", "key_filter_build", plan::TraceOutcome::kApplied,
                    range ? "range_only" : reason,
                    {{"rows", key_filter->keys()},
                     {"max_bloom_rows", limit.value_or(-1)},
                     {"exact_limit", KeyFilter::kMaxPublishedKeys},
                     {"direct_candidate", spec_->direct_candidate()},
                     {"null_equal", spec_->any_null_equal()}});
      }
    }
    {
      const ProfileTimer table(profile_, "table_build");
      ARROW_ASSIGN_OR_RAISE(table_, builder->Finish(ctx.composite_filter_used, profile_));
    }
    if (omit_bloom) {
      // Only the finished index can supply bounds. A hashed build has no
      // range, and both layouts preserve the usual unused-Bloom retry.
      if (filter_use_ == FilterUse::kDirectRange) {
        direct_range = table_->TryMakeDirectRange();
      }
      TraceChoice(profile_, "runtime", "key_filter_build", plan::TraceOutcome::kSkipped,
                  direct_range ? "direct_range" : "no_consumer");
    }
    if (profile_ != nullptr && build_row_limit_) {
      TraceChoice(profile_, "runtime", "build_guard", plan::TraceOutcome::kApplied, "within_limit",
                  {{"limit", *build_row_limit_},
                   {"rows", *build_row_limit_ - remaining.load(std::memory_order_relaxed)}});
    }
    if (route_periods_) {
      auto routes = MakePeriodRoutes(*table_, ctx.pool);
      if (routes.ok()) {
        period_routes_ = *std::move(routes);
      } else if (!routes.status().IsOutOfMemory()) {
        return routes.status();
      }
    }
    if (ctx.join_filter != CombinedJoinFilter::kOrdinary && !table_->empty()) {
      // Above the publication limit independent copies of the same build also have at most its
      // range. Below it, a reservation refusal here could lose exact keys a reader would retain.
      const bool same_range = ctx.join_filter == CombinedJoinFilter::kUnchangedBuild &&
                              key_filter != nullptr &&
                              key_filter->keys() > KeyFilter::kMaxPublishedKeys;
      needs_pruning_retry_ =
          !same_range && (key_filter == nullptr || !key_filter->has_exact_keys());
    }
    if (verify_dimension_business_field_) {
      const ProfileTimer check(profile_, "dimension_check");
      ARROW_ASSIGN_OR_RAISE(
          const bool verified,
          VerifyDimension(*table_, *verify_dimension_business_field_, ctx, profile_));
      if (!verified) {
        return arrow::Status::Invalid("dimension keys do not identify unique non-NULL rows");
      }
    }
    ARROW_ASSIGN_OR_RAISE(columns_, MakeJoinColumns(table_, ctx.budget, tuple_id_field_));
    if (plan::Traits(kind_).one_row) {
      // A planner bug, never an answer: SQL plans only an aggregate without groups here, a scalar
      // subquery's single value included, which raises its own error first. A bare NotImplemented
      // carries no SqlErrorDetail, so it exits 70, an internal error (ADR 0041's decision 23).
      if (table_->num_rows() != 1) {
        return arrow::Status::NotImplemented("a one-row join's right input returned ",
                                             table_->num_rows(), " rows");
      }
      ARROW_ASSIGN_OR_RAISE(values_, OneRowValuesOf(*table_, ctx));
    }
  }
  // Uniqueness of the lookup proves that the inner join did not multiply fact rows.
  // The resulting build itself can (and usually does) contain repeated keys.
  input_lookup_unique_ = builds_.size() == 1 && builds_.front()->table() != nullptr &&
                         builds_.front()->table()->unique();
  ReleaseBuilds(builds_);  // the input's parts are done: the tables they probed are not needed
  if (key_filter != nullptr && table_->layout() == JoinTable::Layout::kDirect) {
    // The bitmap uses the budget left after releasing the input's builds.
    const ProfileTimer finish(profile_, "finish");
    const ProfileTimer filter(profile_, "key_filter_build");
    key_filter->TryBuildExactBitmap();
  }
  key_filter_ = direct_range ? std::move(direct_range) : std::move(key_filter);
  if (composite_pruning_) {
    composite_pruning_->ranges = table_->CompositeRanges();
  }
  if (profile_ != nullptr) {
    for (const std::shared_ptr<arrow::RecordBatch>& chunk : table_->chunks()) {
      profile_->AddRows(chunk->num_rows());
    }
    // The retained NULL-key rows are rows the build holds and will emit, so they belong in the one
    // line a reader looks at to see how large a build is.
    for (const std::shared_ptr<arrow::RecordBatch>& chunk : table_->null_chunks()) {
      profile_->AddRows(chunk->num_rows());
    }
    profile_->Add("null_keys", MetricUnit::kCount, table_->null_key_rows());
    profile_->Max("unique", MetricUnit::kCount, table_->unique() ? 1 : 0);
    profile_->Max("direct", MetricUnit::kCount,
                  table_->layout() == JoinTable::Layout::kDirect ? 1 : 0);
    // How many of its input's columns the build did not have to hold (JoinBuildSpec's `retain`):
    // the one number that says whether the plan's `needed_above` reached this build at all.
    int dropped = 0;
    for (int c = 0; c < spec_->schema()->num_fields(); ++c) {
      dropped += spec_->retains(c) ? 0 : 1;
    }
    profile_->Max("cols_dropped", MetricUnit::kCount, dropped);
  }
  return arrow::Status::OK();
}

bool JoinBuild::PrepareComponentFilter(const ExecContext& ctx) {
  if (!component_filter_) {
    return false;
  }
  const bool single = spec_->keys().size() == 1;
  // Smaller builds already publish their keys. Leave their existing filter choices alone.
  if (single && (key_filter_ == nullptr || table_->layout() != JoinTable::Layout::kDirect ||
                 table_->num_rows() <= KeyFilter::kMaxPublishedKeys)) {
    return false;
  }
  // Only an ordinary build owns the exact input of this probe pipeline. On a memory retry,
  // composite_filter_used is null and the probe runs without the optional bitmap.
  auto& candidate = *component_filter_;
  if (ctx.composite_filter_used == nullptr || ctx.join_filter != CombinedJoinFilter::kOrdinary) {
    TraceChoice(profile_, "runtime", "composite_filter", plan::TraceOutcome::kSkipped,
                "component_disabled",
                {{"retry_enabled", ctx.composite_filter_used != nullptr},
                 {"combined", ctx.join_filter != CombinedJoinFilter::kOrdinary}});
    return false;
  }
  if (table_->num_rows() == 0 || table_->num_rows() > candidate.max_rows) {
    TraceChoice(profile_, "runtime", "composite_filter", plan::TraceOutcome::kRejected,
                "component_build_size",
                {{"rows", table_->num_rows()}, {"limit", candidate.max_rows}});
    return false;
  }
  const CpuScope cpu(profile_);
  const auto start = std::chrono::steady_clock::now();
  for (std::size_t i = 0; i < candidate.columns.size(); ++i) {
    if (candidate.columns[i] < 0) {
      continue;
    }
    candidate.bitmap = single ? table_->TryMakeDirectBitmap(ctx.budget)
                              : KeyFilter::TryMakeComponentBitmap(
                                    table_->chunks(), spec_->keys()[i].index, ctx.budget);
    if (candidate.bitmap != nullptr) {
      candidate.column = candidate.columns[i];
      ctx.composite_filter_used->store(true, std::memory_order_relaxed);
      TraceChoice(profile_, "runtime", "composite_filter", plan::TraceOutcome::kApplied,
                  "component_bitmap", {{"component", i}, {"bytes", candidate.bitmap->bytes()}});
      break;
    }
    TraceChoice(profile_, "runtime", "composite_filter", plan::TraceOutcome::kRejected,
                "component_unavailable", {{"component", i}});
  }
  // Prepare has already recorded this build's instance and elapsed time.
  if (profile_ != nullptr) {
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - start);
    profile_->AddTime(elapsed);
    profile_->AddNoThrow("finish", MetricUnit::kNanos, elapsed.count());
    profile_->AddNoThrow("key_filter_build", MetricUnit::kNanos, elapsed.count());
  }
  return candidate.bitmap != nullptr;
}

bool EmptiesJoin(plan::JoinKind kind, const JoinTable& table) {
  return plan::EmptyBuildEmptiesJoin(kind) && table.num_rows() == 0;
}

bool JoinBuild::ProbeBuildIsEmpty() const {
  return probe_build_ != nullptr && probe_build_->table() != nullptr &&
         EmptiesJoin(probe_build_->kind(), *probe_build_->table());
}

arrow::Status PrepareBuilds(std::span<const std::shared_ptr<JoinBuild>> builds, ExecContext& ctx) {
  const auto prepare = [&](JoinBuild& build) {
    const auto status = build.Prepare(ctx);
    if (!status.ok()) {
      ReleaseBuilds(builds);
    }
    return status;
  };
  for (std::size_t i = 0; i < builds.size(); ++i) {
    const auto& build = builds[i];
    if (build->probe_build() != nullptr) {
      // The moved INNER is immediately below this ANTI in the pipeline. Keep its original
      // build priority and skip both the anti build and later builds if it proves the probe empty.
      ++i;
      ANTB1_CHECK(i < builds.size());
      ANTB1_CHECK(builds[i].get() == build->probe_build());
      ARROW_RETURN_NOT_OK(prepare(*builds[i]));
      if (build->ProbeBuildIsEmpty()) {
        TraceChoice(builds[i]->profile(), "runtime", "empty_join", plan::TraceOutcome::kApplied,
                    "empty_probe_build",
                    {{"skipped_builds", builds.size() - i},
                     {"kind", std::to_underlying(builds[i]->kind())}});
        return arrow::Status::OK();
      }
    }
    ARROW_RETURN_NOT_OK(prepare(*build));
    const bool stop = EmptiesJoin(build->kind(), *build->table());
    if (build->profile() != nullptr) {
      const std::string_view keep = build->table()->num_rows() == 0 ? "preserved" : "nonempty";
      TraceChoice(build->profile(), "runtime", "empty_join",
                  stop ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected,
                  stop ? "empty_build" : keep,
                  {{"kind", std::to_underlying(build->kind())},
                   {"rows", build->table()->num_rows()},
                   {"skipped_builds", stop ? builds.size() - i - 1 : 0}});
    }
    if (stop) {
      return arrow::Status::OK();  // no row comes out of this join, so the scan never opens
    }
  }
  // Wait for all builds to fit before reserving one bitmap. Give the existing two-key
  // fallback priority, even when a particular part might decline it when sampling.
  for (const auto& build : builds | std::views::reverse) {
    if (build->component_filter() && build->spec()->keys().size() == 2 &&
        build->PrepareComponentFilter(ctx)) {
      return arrow::Status::OK();
    }
  }
  // Only pair a single-key bitmap with an innermost hashed build. The innermost direct
  // probe normally offers no row filter in a multi-join pipeline.
  if (builds.empty() || !builds.back()->key_filter() ||
      builds.back()->table()->layout() != JoinTable::Layout::kHashed ||
      builds.back()->key_filter()->range_only()) {
    return arrow::Status::OK();
  }
  for (const auto& build : builds | std::views::reverse) {
    if (build->component_filter() && build->spec()->keys().size() == 1 &&
        build->CanPairWithBloom(*builds.back()->table()) && build->PrepareComponentFilter(ctx)) {
      break;
    }
  }
  return arrow::Status::OK();
}

void ReleaseBuilds(std::span<const std::shared_ptr<JoinBuild>> builds) {
  for (const std::shared_ptr<JoinBuild>& build : builds) {
    build->Release();
  }
}

// ---- BuildsFirstOperator ----

BuildsFirstOperator::BuildsFirstOperator(std::unique_ptr<PartSink> sink,
                                         std::vector<std::shared_ptr<JoinBuild>> builds)
    : builds_(std::move(builds)), sink_(std::move(sink)) {
  ANTB1_CHECK(sink_ != nullptr);
  // The sink calls it from its Next, on this operator's thread, once no part of it runs.
  sink_->set_parts_done([this] { ReleaseBuilds(builds_); });
}

BuildsFirstOperator::~BuildsFirstOperator() = default;

arrow::Status BuildsFirstOperator::Open(ExecContext& ctx) {
  ARROW_RETURN_NOT_OK(Close());
  ctx_ = ctx;
  opened_ = true;
  return arrow::Status::OK();
}

arrow::Result<Batch> BuildsFirstOperator::Next() {
  if (!opened_) {
    return arrow::Status::Invalid("builds first: Next() before Open() or after Close()");
  }
  if (!sink_opened_) {
    ARROW_RETURN_NOT_OK(PrepareBuilds(builds_, ctx_));
    if (ctx_.require_unique_join_build && !std::ranges::all_of(builds_, [](const auto& build) {
          return build->table() != nullptr && build->table()->unique();
        })) {
      return arrow::Status::Invalid("shared aggregate requires a unique join build");
    }
    sink_opened_ = true;  // Close closes it even if its Open fails
    ARROW_RETURN_NOT_OK(sink_->Open(ctx_));
  }
  return sink_->Next();
}

arrow::Status BuildsFirstOperator::Close() {
  arrow::Status status;
  if (sink_opened_) {
    status = sink_->Close();  // stops its parts and waits for them
    sink_opened_ = false;
  }
  ReleaseBuilds(builds_);
  opened_ = false;
  return status;
}

// ---- BuildRowEmitter ----

BuildRowEmitter::BuildRowEmitter(std::shared_ptr<arrow::Schema> schema, int build_offset,
                                 bool unmatched)
    : schema_(std::move(schema)), build_offset_(build_offset), unmatched_(unmatched) {}

void BuildRowEmitter::Reset(int64_t position) {
  gathers_.reset();  // join workers before their build or context can be released
  starts_.reset();
  next_gather_ = 0;
  position_ = position;
  null_chunk_ = 0;
  null_row_ = 0;
  Free(rows_);
}

arrow::Status BuildRowEmitter::StartGather(const std::shared_ptr<JoinBuild>& build,
                                           const ExecContext& ctx, ProfileNode* profile) {
  if (ctx.executor == nullptr || build->table()->num_rows() <= ctx.batch_size ||
      (ctx.budget != nullptr && ctx.budget->under_pressure())) {
    return arrow::Status::OK();
  }
  // A FULL join can put a parent over its budget while prefetched results are live,
  // even when every individual gather fits. It needs a serial retry boundary.
  constexpr int64_t kMinGatherBatchRows = 512;
  if (unmatched_ && (ctx.ready_probe_used == nullptr || ctx.threads <= 1 ||
                     ctx.executor->IsCurrentExecutor() || ctx.batch_size < kMinGatherBatchRows)) {
    return arrow::Status::OK();
  }
  auto index =
      build->marks()->MarkedBatchStarts(ctx.batch_size, ctx.pool, build->rejected(), unmatched_);
  if (!index.ok() && index.status().IsOutOfMemory()) {
    return arrow::Status::OK();
  }
  ARROW_RETURN_NOT_OK(index.status());
  if ((*index)->length() < 2) {
    return arrow::Status::OK();
  }
  if (unmatched_) {
    ctx.ready_probe_used->store(true, std::memory_order_relaxed);
  }
  starts_ = *std::move(index);
  // Reset joins the scheduler before freeing the index. Keep its last owning reference
  // on the consumer even if the executor holds a completed task a little longer.
  auto task = [starts = starts_.get(), schema = schema_, offset = build_offset_,
               unmatched = unmatched_, build, ctx,
               profile](int64_t i, const std::atomic<bool>& stop) -> arrow::Result<Batch> {
    if (stop.load(std::memory_order_relaxed)) {
      return Batch{};
    }
    const ProfileTimer work(profile, "gather_range_work");
    const int64_t end =
        i + 1 < starts->length() ? starts->Value(i + 1) : build->table()->num_rows();
    return MarkedBatch(*build, schema, starts->Value(i), end, ctx, offset, unmatched);
  };
  gathers_ = std::make_unique<PartScheduler<Batch>>(starts_->length(), std::move(task),
                                                    ctx.executor, ctx.threads, ctx.budget);
  gathers_->set_profile(profile);
  return arrow::Status::OK();
}

arrow::Result<std::optional<Batch>> BuildRowEmitter::Next(JoinBuild& build, int64_t batch_size,
                                                          arrow::MemoryPool* pool,
                                                          ProfileNode* profile) {
  const std::shared_ptr<const JoinTable>& table = build.table();
  const std::shared_ptr<const JoinColumns>& build_columns = build.columns();
  const JoinMarks* marks = build.marks();
  const JoinMarks* rejected = build.rejected();
  if (table == nullptr || build_columns == nullptr || marks == nullptr) {
    return arrow::Status::Invalid("a join that emits its build rows lost its build");
  }
  const int64_t num_rows = table->num_rows();
  if (gathers_ != nullptr) {
    if (gathers_->done()) {
      // Workers only gather keyed rows. The consumer still owns the NULL-key suffix.
      Reset(num_rows);
    } else {
      auto batch = gathers_->Next();
      if (batch.ok()) {
        ++next_gather_;
        if (profile != nullptr) {
          profile->Add("emitted", MetricUnit::kCount, batch->data->num_rows());
          if (unmatched_) {
            profile->Add("parallel_emit_batches", MetricUnit::kCount, 1);
          }
        }
        return *std::move(batch);
      }
      if (!batch.status().IsOutOfMemory()) {
        return batch.status();
      }
      // Drop the optional index and prefetched batches. Resume exactly at the first
      // result that the consumer did not receive, even if refilling the window failed.
      Reset(starts_->Value(next_gather_));
    }
  }
  rows_.clear();
  while (position_ < num_rows && std::cmp_less(rows_.size(), batch_size)) {
    const auto at = static_cast<std::uint32_t>(position_);
    ++position_;
    if (marks->marked(at) != unmatched_ && (rejected == nullptr || !rejected->marked(at))) {
      rows_.push_back(table->rows()[at]);
    }
  }
  if (rows_.empty()) {
    // The keyed rows are done. A join that emits unmatched rows then emits the retained NULL-key
    // ones, every one of which is unmatched; the two never share a batch, since these are slices of
    // their own batches and a JoinRowRef addresses chunks() alone.
    return unmatched_ ? NextNullKeyed(*table, batch_size, pool, profile)
                      : arrow::Result<std::optional<Batch>>(std::nullopt);
  }
  if (profile != nullptr) {
    profile->Add("emitted", MetricUnit::kCount, static_cast<int64_t>(rows_.size()));
  }
  const ProfileTimer gather(profile, "gather");
  const auto rows = static_cast<int64_t>(rows_.size());
  arrow::ArrayVector columns;
  columns.reserve(static_cast<std::size_t>(schema_->num_fields()));
  const JoinBuildSpec& spec = build_columns->table->spec();
  for (int c = 0; c < schema_->num_fields(); ++c) {
    const int b = c - build_offset_;  // the build's column
    // A column the build did not retain: the schema still has the field and nothing above the join
    // reads it, which is why it was dropped, so NULLs of its type satisfy the contract without the
    // build having held the data. Cheaper than the gather it replaces, not just smaller.
    if (b < 0 || b >= spec.schema()->num_fields() || !spec.retains(b)) {
      ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Array> null,
                            arrow::MakeArrayOfNull(schema_->field(c)->type(), rows, pool));
      columns.push_back(std::move(null));
      continue;
    }
    ARROW_ASSIGN_OR_RAISE(std::unique_ptr<arrow::ArrayBuilder> builder,
                          arrow::MakeBuilder(schema_->field(c)->type(), pool));
    ARROW_RETURN_NOT_OK(
        (GatherRows<false, JoinRowRef>(build_columns->arrays.column(b), rows_, *builder)));
    ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Array> column, builder->Finish());
    columns.push_back(std::move(column));
  }
  return Batch{.data = arrow::RecordBatch::Make(schema_, rows, std::move(columns)),
               .selection = {}};
}

arrow::Result<std::optional<Batch>> BuildRowEmitter::NextNullKeyed(const JoinTable& table,
                                                                   int64_t batch_size,
                                                                   arrow::MemoryPool* pool,
                                                                   ProfileNode* profile) {
  const std::vector<std::shared_ptr<arrow::RecordBatch>>& chunks = table.null_chunks();
  while (null_chunk_ < chunks.size()) {
    const std::shared_ptr<arrow::RecordBatch>& chunk = chunks[null_chunk_];
    const int64_t left = chunk->num_rows() - null_row_;
    if (left <= 0) {
      ++null_chunk_;
      null_row_ = 0;
      continue;
    }
    const int64_t rows = std::min(left, batch_size);
    const std::shared_ptr<arrow::RecordBatch> slice = chunk->Slice(null_row_, rows);
    null_row_ += rows;
    if (profile != nullptr) {
      profile->Add("emitted", MetricUnit::kCount, rows);
    }
    // The slice's own schema is the build input's; the output carries the join's, whose key fields
    // are nullable because of exactly these rows. The build's columns are the same arrays: no copy.
    arrow::ArrayVector columns;
    columns.reserve(static_cast<std::size_t>(schema_->num_fields()));
    for (int c = 0; c < schema_->num_fields(); ++c) {
      const int b = c - build_offset_;
      if (b >= 0 && b < slice->num_columns()) {
        columns.push_back(slice->column(b));
      } else {
        ARROW_ASSIGN_OR_RAISE(auto nulls,
                              arrow::MakeArrayOfNull(schema_->field(c)->type(), rows, pool));
        columns.push_back(std::move(nulls));
      }
    }
    return Batch{.data = arrow::RecordBatch::Make(schema_, rows, std::move(columns)),
                 .selection = {}};
  }
  return std::nullopt;
}

arrow::Result<Batch> BuildRowEmitter::MarkedBatch(JoinBuild& build,
                                                  std::shared_ptr<arrow::Schema> schema,
                                                  int64_t begin, int64_t end,
                                                  const ExecContext& ctx, int build_offset,
                                                  bool unmatched) {
  MemoryReservation scratch;
  BuildRowEmitter emitter(std::move(schema), build_offset, unmatched);
  emitter.position_ = begin;
  const int64_t capacity = std::min(end - begin, ctx.batch_size);
  scratch.Reset(ctx.budget);
  ARROW_RETURN_NOT_OK(scratch.Resize(capacity * static_cast<int64_t>(sizeof(JoinRowRef))));
  emitter.rows_.reserve(Narrow<std::size_t>(capacity));
  ARROW_ASSIGN_OR_RAISE(auto batch, emitter.Next(build, ctx.batch_size, ctx.pool, nullptr));
  ANTB1_CHECK(batch.has_value());
  return *std::move(batch);
}

// ---- PartRightJoinOperator ----

PartRightJoinOperator::PartRightJoinOperator(PartPipeline pipeline, int64_t num_parts,
                                             std::shared_ptr<arrow::Schema> schema,
                                             std::shared_ptr<JoinBuild> build,
                                             plan::BuildSide build_side)
    : pipeline_(std::make_shared<const PartPipeline>(std::move(pipeline))),
      num_parts_(num_parts),
      schema_(std::move(schema)),
      build_(std::move(build)) {
  ANTB1_CHECK(build_ != nullptr);
  ANTB1_CHECK(build_->spec() != nullptr);
  const plan::JoinKind kind = build_->kind();
  hands_on_ = plan::EmitsProbeAndBuildRows(kind, build_side);
  const int build_offset = hands_on_ && build_side == plan::BuildSide::kRight
                               ? schema_->num_fields() - build_->spec()->schema()->num_fields()
                               : 0;
  ANTB1_CHECK(build_offset >= 0);
  emitter_ = BuildRowEmitter(schema_, build_offset, EmitsUnmatchedBuildRows(kind, build_side));
}

PartRightJoinOperator::~PartRightJoinOperator() = default;

arrow::Status PartRightJoinOperator::Open(ExecContext& ctx) {
  ARROW_RETURN_NOT_OK(Close());
  context_ = ctx;
  context_.batch_size = std::max<int64_t>(ctx.batch_size, 1);
  // The operator above prepared the build (BuildsFirstOperator) before opening this one, and no
  // part runs before the scheduler below exists, so this is the one moment at which the marks can
  // be made: every part's probe then finds them through the build they share.
  const auto& table = build_->table();
  const bool empty = !probes_.empty() && table != nullptr && EmptiesJoin(build_->kind(), *table);
  if (!empty) {
    ARROW_RETURN_NOT_OK(PrepareBuilds(first_builds_, ctx));
  }
  ARROW_RETURN_NOT_OK(build_->PrepareMarks(ctx));
  StartProbe(pipeline_, empty ? 0 : num_parts_);
  return arrow::Status::OK();
}

void PartRightJoinOperator::StartProbe(const std::shared_ptr<const PartPipeline>& pipeline,
                                       int64_t count) {
  const auto& ctx = context_;
  auto task = [pipeline, part_ctx = PartContext(ctx), profile = profile(), hands_on = hands_on_](
                  int64_t part, const std::atomic<bool>& stop,
                  PartReads& reads) -> arrow::Result<PartBatches> {
    const ProfileTimer part_time(profile, "part_time");
    auto batches = std::make_shared<std::vector<Batch>>();
    // A marking probe hands nothing on: a batch with no selected row never reaches `consume`
    // (RunPart drops it), so this asks for every batch and expects none. A FULL join's probe hands
    // on its pairs and padded rows, which this keeps for the part's turn.
    ARROW_RETURN_NOT_OK(
        RunPart(*pipeline, part, part_ctx, stop, reads, [&](Batch batch) -> arrow::Result<bool> {
          if (!hands_on) {
            return arrow::Status::Invalid(
                "a join that emits its build rows handed on a probe batch");
          }
          batches->push_back(std::move(batch));
          return true;
        }));
    return batches;
  };
  scheduler_ = std::make_unique<PartScheduler<PartBatches>>(
      count, std::move(task), ctx.executor, PartWindow(ctx), ctx.budget, ctx.knob_reads);
  scheduler_->set_profile(profile());
}

arrow::Status PartRightJoinOperator::FinishProbePhase() {
  const bool first = phases_started_ == 0;
  ReleaseBuilds(first ? first_builds_ : probes_[phases_started_ - 1].auxiliary_builds);
  const int64_t survivors =
      build_->FinishProbePhase(first || probes_[phases_started_ - 1].keep_matched);
  if (profile() != nullptr) {
    profile()->Max(std::format("survivors_phase_{}", phases_started_ + 1), MetricUnit::kCount,
                   survivors);
  }
  if (survivors > 0 && phases_started_ < probes_.size()) {
    const auto& next = probes_[phases_started_++];
    ARROW_RETURN_NOT_OK(build_->IndexActiveMarks(context_.pool));
    ARROW_RETURN_NOT_OK(PrepareBuilds(next.auxiliary_builds, context_));
    ARROW_RETURN_NOT_OK(build_->PrepareMarks(context_));
    StartProbe(next.pipeline, next.parts);
    return arrow::Status::OK();
  }
  if (survivors == 0) {
    // A separate left-built anti join still prepares auxiliary builds even when its probe never
    // opens. Preserve any error from preparing those builds.
    for (const auto& next : std::span(probes_).subspan(phases_started_)) {
      if (!next.keep_matched) {
        ARROW_RETURN_NOT_OK(PrepareBuilds(next.auxiliary_builds, context_));
        ReleaseBuilds(next.auxiliary_builds);
      }
    }
  }
  build_->PublishSurvivors();
  return arrow::Status::OK();
}

arrow::Result<Batch> PartRightJoinOperator::Next() {
  if (scheduler_ == nullptr && !probed_) {
    return arrow::Status::Invalid("right join: Next() before Open()");
  }
  while (!probed_) {
    if (current_ != nullptr && next_ < current_->size()) {
      return std::move((*current_)[next_++]);  // released as it is handed on
    }
    current_.reset();
    next_ = 0;
    if (scheduler_->done()) {
      scheduler_.reset();  // every part is in, so the marks of this phase are final
      if (!probes_.empty()) {
        ARROW_RETURN_NOT_OK(FinishProbePhase());
        if (scheduler_ != nullptr) {
          continue;
        }
      }
      probed_ = true;
      const ProfileTimer emit_wall(profile(), "emit_wall");
      if (build_->kind() == plan::JoinKind::kSemi) {
        ARROW_RETURN_NOT_OK(emitter_.StartGather(build_, context_, profile()));
      }
      break;
    }
    arrow::Result<PartBatches> part = [&] {
      const ProfileTimer wait(profile(), "wait");
      return scheduler_->Next();
    }();
    if (!part.ok()) {
      ended_ = true;  // a failed run: its parts are not done, so the build is not released here
      return part.status();
    }
    current_ = *std::move(part);
  }
  if (ended_) {
    return Batch{};
  }
  const ProfileTimer emit_wall(profile(), "emit_wall");
  ARROW_ASSIGN_OR_RAISE(auto out,
                        emitter_.Next(*build_, context_.batch_size, context_.pool, profile()));
  if (out.has_value()) {
    return *std::move(out);
  }
  ended_ = true;
  PartsDone();  // after the last row: the callback releases the build, whose rows this just read
  return Batch{};
}

arrow::Status PartRightJoinOperator::Close() {
  emitter_.Reset();
  scheduler_.reset();  // stops the parts still running and waits for them
  if (phases_started_ > 0) {
    ReleaseBuilds(probes_[phases_started_ - 1].auxiliary_builds);
  }
  phases_started_ = 0;
  ReleaseBuilds(first_builds_);
  context_ = {};
  current_.reset();
  next_ = 0;
  probed_ = false;
  ended_ = false;
  return arrow::Status::OK();
}

// ---- HashJoinOperator ----

arrow::Result<std::unique_ptr<HashJoinOperator>> HashJoinOperator::Make(
    std::unique_ptr<Operator> probe, std::shared_ptr<JoinBuild> build, std::vector<int> probe_keys,
    plan::BuildSide build_side, std::vector<plan::ExprPtr> residual, bool prepares) {
  if (probe == nullptr || build == nullptr) {
    return arrow::Status::Invalid("a hash join without its inputs");
  }
  const plan::JoinKind kind = build->kind();
  const std::string_view kind_name = plan::ToString(kind);
  const JoinBuildSpec& spec = *build->spec();
  const plan::JoinKindTraits traits = plan::Traits(kind);
  const bool emits_build = EmitsBuildRows(kind, build_side);
  const bool emits_unmatched = EmitsUnmatchedBuildRows(kind, build_side);
  if (build_side == plan::BuildSide::kLeft && !traits.may_build_left) {
    // A kind the operator cannot build on its left input (plan::JoinKindTraits::may_build_left). A
    // null-aware anti join would have to suppress every row once any probe key is NULL, a
    // one-row join builds its single row, and a mark join marks the rows it probes.
    return arrow::Status::Invalid("a ", kind_name,
                                  " hash join that builds on its left input is not implemented");
  }
  if (emits_unmatched && !spec.keep_null_keys() && !spec.keys().empty()) {
    // It must emit the build rows that did not match, and a row whose key is NULL is one of them,
    // so a build that left those behind cannot answer. The planner decides both from
    // EmitsUnmatchedBuildRows; this is what makes a path that forgets one of them fail loudly
    // rather than lose rows.
    return arrow::Status::Invalid("a ", kind_name,
                                  " hash join over a build that did not keep its NULL keys");
  }
  // A one-row join has no keys, a nested loop may have none (ADR 0040), and every other join has
  // at least one. (A keyless build has no NULL keys to keep: the check above is for keyed ones.)
  if (spec.keys().empty() ? !traits.one_row && !traits.nested_loop : traits.one_row) {
    return arrow::Status::Invalid("a ", kind_name, " hash join over a build ",
                                  spec.keys().empty() ? "without" : "with", " keys");
  }
  if (traits.null_aware && spec.keys().size() != 1) {
    return arrow::Status::Invalid("a ", kind_name, " hash join of ", spec.keys().size(), " keys");
  }
  if (traits.null_aware && spec.any_null_equal()) {
    // NOT IN's NULL rules are of `=`: a NULL in the set suppresses every row, which a key on which
    // a NULL matches a NULL would contradict.
    return arrow::Status::Invalid("a ", kind_name, " hash join with a NULL-equal key");
  }
  if (!traits.residuals && !residual.empty()) {
    return arrow::Status::Invalid("a ", kind_name, " hash join with residuals");
  }
  const arrow::Schema& probe_schema = *probe->output_schema();
  if (probe_keys.size() != spec.keys().size()) {
    return arrow::Status::Invalid("a hash join probe of ", probe_keys.size(), " keys for ",
                                  spec.keys().size(), " build keys");
  }
  for (std::size_t k = 0; k < probe_keys.size(); ++k) {
    const int key = probe_keys[k];
    if (key < 0 || key >= probe_schema.num_fields()) {
      return arrow::Status::Invalid("hash join probe key outside its input");
    }
    const arrow::DataType& probe_type = *probe_schema.field(key)->type();
    const arrow::DataType& build_type = *spec.schema()->field(spec.keys()[k].index)->type();
    if (!probe_type.Equals(build_type)) {
      return arrow::Status::Invalid("a hash join probe key of type ", probe_type.ToString(),
                                    " for a build key of type ", build_type.ToString());
    }
  }
  // A join that filters its left input (semi, anti and null-aware anti) passes the probe's batches
  // on: its schema, the same object, so that a build of their output takes it (JoinBuildPart checks
  // the schema).
  const bool pass_through = traits.filters_left;
  // A join that emits its build rows and none of its probe's outputs the build's own schema object,
  // for the same reason the pass-through kinds output the probe's: a build above it takes the
  // object as it is. An outer join that emits both outputs both inputs' columns.
  const bool both = plan::EmitsProbeAndBuildRows(kind, build_side);
  std::shared_ptr<arrow::Schema> schema;
  if (both) {
    schema = JoinSchema(probe_schema, spec, build_side, /*nullable_probe=*/true,
                        /*nullable_build=*/traits.pads_left);
  } else if (emits_build) {
    schema = PreservedBuildSchema(spec, emits_unmatched);
  } else if (pass_through) {
    schema = probe->output_schema();
  } else if (traits.appends_mark) {
    // The probe's columns, then its mark (ADR 0041's decision 13), nullable for either kind: only
    // a null-aware mark's values are ever NULL.
    arrow::FieldVector fields = probe_schema.fields();
    fields.push_back(arrow::field("mark", arrow::boolean(), /*nullable=*/true));
    schema = arrow::schema(std::move(fields));
  } else {
    schema = JoinSchema(probe_schema, spec, build_side, /*nullable_probe=*/false);
  }
  // A residual reads the left input's columns, then the right one's (the probe's and the build's,
  // in the order of the sides).
  const int width = probe_schema.num_fields() + spec.schema()->num_fields();
  for (const plan::ExprPtr& expr : residual) {
    if (expr == nullptr || expr->type != plan::LogicalType::kBoolean) {
      return arrow::Status::Invalid("a hash join residual that is not BOOLEAN");
    }
    std::vector<int> columns;
    plan::CollectColumns(*expr, columns);
    if (std::ranges::any_of(columns, [&](int column) { return column < 0 || column >= width; })) {
      return arrow::Status::Invalid("a hash join residual reads a column outside the join");
    }
  }
  return std::unique_ptr<HashJoinOperator>(
      new HashJoinOperator(std::move(probe), std::move(build), std::move(probe_keys), build_side,
                           std::move(residual), prepares, std::move(schema)));
}

HashJoinOperator::HashJoinOperator(std::unique_ptr<Operator> probe,
                                   std::shared_ptr<JoinBuild> build, std::vector<int> probe_keys,
                                   plan::BuildSide build_side, std::vector<plan::ExprPtr> residual,
                                   bool prepares, std::shared_ptr<arrow::Schema> schema)
    : input_(std::move(probe)),
      build_(std::move(build)),
      probe_keys_(std::move(probe_keys)),
      build_side_(build_side),
      residual_(std::move(residual)),
      prepares_(prepares),
      schema_(std::move(schema)),
      kind_(build_->kind()),
      emits_build_(EmitsBuildRows(build_->kind(), build_side)) {
  if (prepares_ && plan::EmitsProbeAndBuildRows(kind_, build_side)) {
    own_tail_ = true;
    const int build_offset = build_side == plan::BuildSide::kLeft
                                 ? 0
                                 : schema_->num_fields() - build_->spec()->schema()->num_fields();
    tail_rows_ = BuildRowEmitter(schema_, build_offset, EmitsUnmatchedBuildRows(kind_, build_side));
  }
  // A join whose output is its matches alone (inner) filters the pairs by its residuals as it
  // forms them; any other kind reads them per candidate, to decide what to keep or pad.
  if (plan::OutputsMatchesOnly(kind_) || residual_.empty()) {
    return;
  }
  const plan::JoinKindTraits traits = plan::Traits(kind_);
  // The columns the residuals read, of the probe's columns, then the build's (Make checked them),
  // in order: a column's place among them is its index in a batch of candidate pairs.
  std::vector<int> read;
  for (const plan::ExprPtr& expr : residual_) {
    plan::CollectColumns(*expr, read);
  }
  std::ranges::sort(read);
  read.erase(std::ranges::unique(read).begin(), read.end());
  const arrow::Schema& probe_schema = *input_->output_schema();
  const arrow::Schema& build_schema = *build_->spec()->schema();
  // A residual's columns are the join's left input's, then its right input's, whichever side it
  // builds on. Which of the two is the probe does depend on the build side: a join that builds on
  // its left input probes with its right, so there the low indices are the build's, not the
  // probe's. A batch of candidate pairs (PairBatch) holds the probe's columns first, then the
  // build's, so each column is collected in that order and `original` keeps the index it had in
  // the residual -- which is not its place among the sorted `read` in the left-building direction.
  const bool builds_left = build_side_ == plan::BuildSide::kLeft;
  const int left_width = builds_left ? build_schema.num_fields() : probe_schema.num_fields();
  const auto side_of = [&](int column) {
    const bool left = column < left_width;
    return std::pair(left == builds_left, left ? column : column - left_width);
  };
  arrow::FieldVector fields;
  std::vector<int> original;
  for (const int column : read) {
    const auto [on_build, index] = side_of(column);
    if (!on_build) {
      pair_probe_.push_back(index);
      fields.push_back(probe_schema.field(index));
      original.push_back(column);
    }
  }
  for (const int column : read) {
    const auto [on_build, index] = side_of(column);
    if (on_build) {
      pair_build_.push_back(index);
      fields.push_back(build_schema.field(index)->WithNullable(true));
      original.push_back(column);
    }
  }
  pair_schema_ = arrow::schema(std::move(fields));
  for (const plan::ExprPtr& expr : residual_) {
    pair_residual_.push_back(plan::MapColumns(expr, [&original](const plan::ColumnExpr& column) {
      const auto at = std::ranges::find(original, column.index) - original.begin();
      return plan::ColumnExpr{.index = Narrow<int>(at), .id = column.id};
    }));
  }
  if ((traits.filters_left || traits.appends_mark) && !traits.null_aware) {
    const std::vector<plan::BoundColumn>& keys = build_->spec()->keys();
    const auto is_key = [&keys](int column) {
      return std::ranges::any_of(
          keys, [column](const plan::BoundColumn& key) { return key.index == column; });
    };
    candidates_alike_ =
        std::ranges::all_of(pair_build_, is_key) &&
        std::ranges::all_of(
            keys, [](const plan::BoundColumn& key) { return KeyEqualityIsBytewise(key.type); }) &&
        std::ranges::all_of(residual_,
                            [](const plan::ExprPtr& e) { return plan::IsDeterministic(e); });
    // A membership mark can add a key that gates probes while leaving many candidates per key.
    may_stop_at_match_ =
        !emits_build_ && (keys.empty() || kind_ == plan::JoinKind::kMark) && !candidates_alike_ &&
        std::ranges::all_of(residual_, [](const plan::ExprPtr& expr) {
          return plan::IsDeterministic(expr) && plan::CanEvaluateOnUnmatchedRow(*expr, nullptr);
        });
  }
}

HashJoinOperator::~HashJoinOperator() = default;

void HashJoinOperator::UseFullJoinCounts(FullJoinCounts counts,
                                         std::shared_ptr<arrow::Schema> schema) {
  ANTB1_CHECK(own_tail_);
  ANTB1_CHECK(kind_ == plan::JoinKind::kFull);
  ANTB1_CHECK(residual_.empty());
  full_counts_.emplace(std::move(counts));
  schema_ = std::move(schema);
}

arrow::Status HashJoinOperator::Open(ExecContext& ctx) {
  ARROW_RETURN_NOT_OK(Close());
  ctx_ = ctx;
  batch_size_ = std::max<int64_t>(ctx.batch_size, 1);
  memory_.Reset(ctx.budget);
  ready_memory_.Reset(ctx.budget);
  opened_ = true;
  if (prepares_) {
    return arrow::Status::OK();  // the first Next prepares the build
  }
  ARROW_RETURN_NOT_OK(Start());
  started_ = true;
  return arrow::Status::OK();
}

arrow::Status HashJoinOperator::Start() {
  if (build_->ProbeBuildIsEmpty()) {
    End();
    return arrow::Status::OK();
  }
  if (prepares_) {
    ARROW_RETURN_NOT_OK(build_->Prepare(ctx_));
  }
  table_ = build_->table();
  columns_ = build_->columns();
  if (table_ == nullptr || columns_ == nullptr) {
    return arrow::Status::Invalid("a hash join probe before its build is prepared");
  }
  if (prepares_ && ctx_.require_unique_join_build && !table_->unique()) {
    return arrow::Status::Invalid("shared aggregate requires a unique join build");
  }
  if (EmptiesJoin(kind_, *table_)) {
    End();  // no row can come out: the input is never opened
    return arrow::Status::OK();
  }
  grouped_mode_ = ChooseGroupedLookup();
  direct_lookup_ = (allow_probe_mask_ || columns_->tuple_id_field) && CanUseDirectLookup();
  // The probe side's unmatched rows are padded where the kind pads that side (a right probe for a
  // left build, a left probe for a right one): such a join must still read its probe.
  const plan::JoinKindTraits traits = plan::Traits(kind_);
  const bool pads_probe =
      build_side_ == plan::BuildSide::kLeft ? traits.pads_left : traits.pads_right;
  if (emits_build_ && EmitsUnmatchedBuildRows(kind_, build_side_) && !pads_probe &&
      table_->num_rows() == 0) {
    // No mark can be set. Skip opening the probe, but emit the retained NULL-key rows.
    if (own_tail_) {
      ARROW_RETURN_NOT_OK(build_->PrepareMarks(ctx_));
      done_ = true;
      tailing_ = true;
    } else {
      End();
    }
    return arrow::Status::OK();
  }
  if (emits_build_) {
    ARROW_ASSIGN_OR_RAISE(empty_, arrow::RecordBatch::MakeEmpty(schema_, ctx_.pool));
    if (own_tail_) {
      // No sink makes them: this serial probe emits its own tail once its input ends.
      ARROW_RETURN_NOT_OK(build_->PrepareMarks(ctx_));
    }
    marks_ = build_->marks();
    if (marks_ == nullptr) {
      // The sink makes them after the build is prepared and before any part runs; without them a
      // probe would mark nothing and the join would emit no row at all.
      return arrow::Status::Invalid("a hash join that emits its build rows without its marks");
    }
  }
  switch (kind_) {
    case plan::JoinKind::kAnti:
      keep_ = table_->num_rows() == 0 ? Keep::kAll : Keep::kUnmatched;
      break;
    case plan::JoinKind::kNullAwareAnti:
      // A NULL in the set leaves no row (each one's NOT IN is false or NULL), yet the input is read
      // to its end, as DuckDB reads it; an empty set keeps every row, a NULL key included.
      if (table_->has_null()) {
        keep_ = Keep::kNone;
      } else {
        keep_ = table_->empty() ? Keep::kAll : Keep::kUnmatchedNotNull;
      }
      break;
    case plan::JoinKind::kOneRow:
      values_ = build_->values();  // made with the table, which holds its one row
      ANTB1_CHECK(values_ != nullptr);
      keep_ = Keep::kAll;
      break;
    case plan::JoinKind::kNullAwareMark:
      // Every row is marked and none dropped. Over an empty build input every mark is FALSE, a NULL
      // key's too; over NULL keys alone every one is NULL; else each row looks its key up (empty(),
      // not num_rows() == 0: a build of NULL keys alone has rows but holds none).
      if (table_->empty()) {
        mark_mode_ = MarkMode::kFalse;
      } else {
        mark_mode_ = table_->num_rows() == 0 ? MarkMode::kNull : MarkMode::kLookup;
      }
      keep_ = mark_mode_ == MarkMode::kLookup ? Keep::kMatched : Keep::kAll;  // kAll: no lookup
      break;
    case plan::JoinKind::kMark:
      // Every row is marked and none dropped, two-valued (ADR 0041's decision 12): FALSE for every
      // row over a build that holds no row (num_rows() == 0: an empty build input, or one whose
      // `=` keys are all NULL, which no probe row matches; NULL keys a NULL-equal key holds are
      // rows), else a lookup: TRUE when a candidate passes every residual, else FALSE.
      mark_mode_ = table_->num_rows() == 0 ? MarkMode::kFalse : MarkMode::kLookup;
      keep_ = mark_mode_ == MarkMode::kLookup ? Keep::kMatched : Keep::kAll;
      break;
    // Listed rather than left to a `default:` so that a new kind, or a build-side direction that
    // outputs the build's rows (ADR 0026's C2b and C2c), does not compile until it is handled here.
    case plan::JoinKind::kInner:
    case plan::JoinKind::kSemi:
    case plan::JoinKind::kLeft:
    case plan::JoinKind::kSingle:
    case plan::JoinKind::kFull:
      keep_ = Keep::kMatched;
      break;
  }
  done_ = false;
  input_opened_ = true;  // Close closes it even if its Open fails
  return input_->Open(ctx_);
}

std::size_t HashJoinOperator::ReadyBatches(std::size_t limit, int64_t min_rows,
                                           int64_t max_rows) const {
  if (ready_probes_) {
    return 0;  // FULL joins stream each wave from their workers.
  }
  std::size_t count = 0;
  for (std::size_t i = next_ready_; i < ready_batches_.size() && count < limit; ++i) {
    const auto rows = ready_batches_[i].data->num_rows();
    if (rows < min_rows || rows > max_rows) {
      break;
    }
    ++count;
  }
  return count;
}

arrow::Result<Batch> HashJoinOperator::Next() {
  if (!opened_) {
    return arrow::Status::Invalid("hash join: Next() before Open() or after Close()");
  }
  if (!started_) {
    ARROW_RETURN_NOT_OK(Start());
    started_ = true;
  }
  if (full_counts_) {
    return NextFullJoinCounts(*full_counts_);
  }
  while (!done_) {
    if (batch_.data == nullptr) {
      if (ready_batches_.empty()) {
        ARROW_RETURN_NOT_OK(Pull());
      }
      if (!ready_batches_.empty()) {
        Batch& slot = ready_batches_[next_ready_];
        Batch out;
        if (ready_probes_) {
          const ProfileTimer wait(profile(), "ready_probe_wait");
          ARROW_ASSIGN_OR_RAISE(out, ready_probes_->Next());
          slot = {};
        } else {
          out = std::move(slot);
        }
        if (++next_ready_ == ready_batches_.size()) {
          ready_probes_.reset();
          Free(ready_batches_);
          ready_memory_.Release();
        }
        if (out.data->num_rows() == 0) {
          continue;
        }
        if (profile() != nullptr) {
          profile()->Add("parallel_probe_batches", MetricUnit::kCount, 1);
          profile()->Add("window_rows", MetricUnit::kCount, out.data->num_rows());
        }
        return out;
      }
      continue;
    }
    ARROW_ASSIGN_OR_RAISE(std::optional<Batch> out, NextOutput());
    if (out.has_value()) {
      return *std::move(out);
    }
  }
  if (tailing_) {
    ARROW_ASSIGN_OR_RAISE(auto out, [&] {
      const ProfileTimer emit_wall(profile(), "emit_wall");
      return tail_rows_.Next(*build_, batch_size_, ctx_.pool, profile());
    }());
    if (out.has_value()) {
      return *std::move(out);
    }
    tailing_ = false;
    End();
  }
  return Batch{};
}

arrow::Result<std::optional<Batch>> HashJoinOperator::NextOutput() {
  if (direct_lookup_) {
    return NextDirectWindow();
  }
  if (grouped_mode_ == GroupedLookupMode::kDirect) {
    return NextGroupedValues();
  }
  switch (kind_) {
    case plan::JoinKind::kInner:
      return table_->unique() ? NextWindow() : NextPairs();
    case plan::JoinKind::kSingle:
      return residual_.empty() ? NextLeftWindow() : NextPadded();
    case plan::JoinKind::kLeft:
      if (build_side_ == plan::BuildSide::kLeft) {
        return table_->unique() && residual_.empty() ? NextWindow() : NextPadded();
      }
      [[fallthrough]];
    // A FULL join probes as a left join does, and marks the build rows its pairs match on the way
    // (marks_), so that the rows no mark selects come out after the probe (ADR 0037's OJ2).
    case plan::JoinKind::kFull:
      return table_->unique() && residual_.empty() ? NextLeftWindow() : NextPadded();
    case plan::JoinKind::kOneRow:
      return NextOneRow();
    case plan::JoinKind::kNullAwareMark:
      return NextMarked();
    case plan::JoinKind::kMark:
      if (!residual_.empty() && keep_ != Keep::kAll && !evaluated_) {
        ARROW_RETURN_NOT_OK(EvaluatePairs());  // before the batch's first window, as semi's
      }
      return NextMarked();
    // Semi, anti and null-aware anti, which output the probe's rows and none of the build's. Listed
    // rather than left to a `default:`: this is the arm a build-side direction (ADR 0026's C2b and
    // C2c) would otherwise fall into silently, emitting slices of the probe batch -- the left-sided
    // answer -- with no error and no assert. A kind or direction that belongs elsewhere must now
    // fail to compile instead.
    case plan::JoinKind::kSemi:
    case plan::JoinKind::kAnti:
    case plan::JoinKind::kNullAwareAnti:
      if (emits_build_) {
        return MarkMatches();  // a semi join on its left input: the sink emits, this only marks
      }
      if (!residual_.empty() && keep_ != Keep::kAll && !evaluated_) {
        ARROW_RETURN_NOT_OK(EvaluatePairs());  // before the batch's first window
      }
      return NextSelected();
  }
  return arrow::Status::Invalid("hash join: unhandled join kind");  // unreachable
}

arrow::Status HashJoinOperator::StartReadyProbes(Batch& first) {
  // A worker must have enough rows to repay dispatch, and its whole output must fit one batch.
  constexpr int64_t kMinProbeTaskRows = 512;
  const auto max_rows = std::min<int64_t>(batch_size_, std::numeric_limits<std::uint32_t>::max());
  const int64_t rows = first.data->num_rows();
  const auto decide = [&](std::string_view reason, std::size_t ready = 0, bool dispatch = false) {
    if (profile() != nullptr && profile()->choices() != nullptr) {
      TraceChoice(profile(), "runtime", "ready_probes",
                  dispatch ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected, reason,
                  {{"rows", rows},
                   {"min_rows", kMinProbeTaskRows},
                   {"max_rows", max_rows},
                   {"successors", ready},
                   {"threads", ctx_.threads},
                   {"reference_bytes", ready == 0 ? 0 : (ready + 1) * sizeof(Batch)}});
    }
    return arrow::Status::OK();
  };
  if (first.selection != nullptr) {
    return decide("selection");
  }
  if (rows < kMinProbeTaskRows || rows > max_rows) {
    return decide(rows < kMinProbeTaskRows ? "too_small" : "too_large");
  }
  if (ctx_.executor->IsCurrentExecutor()) {
    return decide("on_worker");
  }
  // Pulling the first batch may have finished an entire wave of grouped output. Let the first
  // batch use a worker too, even when only one other partition is ready.
  const auto successors =
      input_->ReadyBatches(static_cast<std::size_t>(ctx_.threads - 1), kMinProbeTaskRows, max_rows);
  if (successors == 0) {
    return decide("no_successor");
  }
  // If the extra references cannot fit, Pull still owns the first batch for its serial probe.
  const auto count = successors + 1;
  const auto status = ready_memory_.Resize(Narrow<int64_t>(count * sizeof(Batch)));
  if (status.IsOutOfMemory()) {
    return decide("budget", successors);
  }
  ARROW_RETURN_NOT_OK(status);
  try {
    ready_batches_.reserve(count);
  } catch (const std::bad_alloc&) {
    ready_memory_.Release();
    return decide("allocation", successors);
  }
  // Even a ready projection may allocate heap metadata when Next() wraps its arrays.
  ctx_.ready_probe_used->store(true, std::memory_order_relaxed);
  ready_batches_.push_back(std::move(first));
  for (std::size_t i = 0; i < successors; ++i) {
    ARROW_ASSIGN_OR_RAISE(auto in, input_->Next());
    ANTB1_CHECK(!in.end());
    ANTB1_CHECK(in.selection == nullptr);
    ANTB1_CHECK(in.data->num_rows() >= kMinProbeTaskRows);
    ANTB1_CHECK(in.data->num_rows() <= max_rows);
    ready_batches_.push_back(std::move(in));
  }
  // This path and the serial probe use the same scratch in different places. Release the
  // caller's last serial workspace before workers allocate theirs, including on a solo retry.
  Free(matches_);
  Free(build_rows_);
  keys_.clear();
  memory_.Release();
  const auto parts = Narrow<int64_t>(ready_batches_.size());
  next_ready_ = 0;
  auto task = [this](int64_t part, const std::atomic<bool>&) {
    return ProbeReady(ready_batches_[static_cast<std::size_t>(part)]);
  };
  ready_probes_ = std::make_unique<PartScheduler<Batch>>(parts, std::move(task), ctx_.executor,
                                                         parts, ctx_.budget);
  ready_probes_->set_profile(profile());
  if (kind_ == plan::JoinKind::kLeft) {
    // Each result is published after its worker finishes reading that slot. Materialize this
    // wave so the join above can submit its own probes without pulling from in-flight workers.
    for (Batch& slot : ready_batches_) {
      ARROW_ASSIGN_OR_RAISE(slot, ready_probes_->Next());
    }
    ready_probes_.reset();
  }
  return decide("dispatch", successors, true);
}

arrow::Result<Batch> HashJoinOperator::ProbeReady(const Batch& input) const {
  MemoryReservation memory;
  memory.Reset(ctx_.budget);
  arrow::ArrayVector keys;
  std::vector<JoinMatches> matches;
  std::vector<JoinRowRef> refs;
  ARROW_RETURN_NOT_OK(FindMatches(input, keys, matches, memory));
  if (full_counts_) {
    static const auto schema = arrow::schema({arrow::field("neither", arrow::uint64()),
                                              arrow::field("probe", arrow::uint64()),
                                              arrow::field("both", arrow::uint64())});
    arrow::ArrayVector counts;
    for (const auto count : CountFullProbe(full_counts_->probe_key, input, matches)) {
      ARROW_ASSIGN_OR_RAISE(auto array,
                            arrow::MakeArrayFromScalar(arrow::UInt64Scalar(count), 1, ctx_.pool));
      counts.push_back(std::move(array));
    }
    return Batch{.data = arrow::RecordBatch::Make(schema, 1, std::move(counts)), .selection = {}};
  }
  if (quantity_filter_) {
    const auto& other = quantity_filter_->other->columns();
    if (other != nullptr && other->table->unique() &&
        table_->spec().retains(quantity_filter_->quantity) &&
        other->table->spec().retains(quantity_filter_->other_quantity)) {
      return ProbeQuantityFilter(input, matches, *other, memory);
    }
  }
  return LeftWindow(input, 0, matches, refs, memory, nullptr);
}

std::array<std::uint64_t, 3> HashJoinOperator::CountFullProbe(
    int probe_key, const Batch& input, std::span<const JoinMatches> matches) const {
  const auto& key = *input.data->column(probe_key);
  std::array<std::uint64_t, 3> counts{};
  const bool all_valid = key.null_count() == 0;
  for (int64_t row = 0; row < key.length(); ++row) {
    const auto match = matches[static_cast<std::size_t>(row)];
    if (match.end > match.begin) {
      counts[2] += match.end - match.begin;
      for (auto position = match.begin; position < match.end; ++position) {
        marks_->Mark(position);
      }
    } else if (input.selection == nullptr ||
               (input.selection->IsValid(row) && input.selection->Value(row))) {
      ++counts[all_valid || key.IsValid(row) ? 1 : 0];
    }
  }
  return counts;
}

namespace {

arrow::Result<Batch> FullJoinCountBatch(const std::array<Int128, 4>& totals,
                                        std::span<const unsigned> masks,
                                        const std::shared_ptr<arrow::Schema>& schema,
                                        arrow::MemoryPool* pool) {
  const bool empty = std::ranges::all_of(totals, [](Int128 count) { return count == 0; });
  arrow::ArrayVector result;
  result.reserve(masks.size());
  for (const unsigned mask : masks) {
    Int128 sum = 0;
    for (std::size_t i = 0; i < totals.size(); ++i) {
      if ((mask & (1U << i)) != 0) {
        sum += totals[i];
      }
    }
    plan::Constant value{.type = plan::LogicalType::kHugeInt, .value = sum};
    if (empty) {
      value.value = std::monostate{};
    }
    ARROW_ASSIGN_OR_RAISE(const auto scalar, plan::ToArrowScalar(value));
    ARROW_ASSIGN_OR_RAISE(auto array, arrow::MakeArrayFromScalar(*scalar, 1, pool));
    result.push_back(std::move(array));
  }
  return Batch{.data = arrow::RecordBatch::Make(schema, 1, std::move(result)), .selection = {}};
}

}  // namespace

arrow::Result<Batch> HashJoinOperator::NextFullJoinCounts(const FullJoinCounts& count_plan) {
  if (full_counts_emitted_) {
    return Batch{};
  }
  // Counts of rows with neither key, the probe key, the build key, or both keys present.
  std::array<Int128, 4> totals{};
  while (!done_) {
    ARROW_RETURN_NOT_OK(Pull());
    if (ready_probes_) {
      for (Batch& slot : ready_batches_) {
        ARROW_ASSIGN_OR_RAISE(const Batch counts, ready_probes_->Next());
        totals[0] += static_cast<const arrow::UInt64Array&>(*counts.data->column(0)).Value(0);
        totals[1] += static_cast<const arrow::UInt64Array&>(*counts.data->column(1)).Value(0);
        totals[3] += static_cast<const arrow::UInt64Array&>(*counts.data->column(2)).Value(0);
        slot = {};
      }
      if (profile() != nullptr) {
        profile()->Add("parallel_probe_batches", MetricUnit::kCount,
                       Narrow<int64_t>(ready_batches_.size()));
      }
      ready_probes_.reset();
      Free(ready_batches_);
      ready_memory_.Release();
    } else if (batch_.data != nullptr) {
      const auto counts = CountFullProbe(count_plan.probe_key, batch_, matches_);
      totals[0] += counts[0];
      totals[1] += counts[1];
      totals[3] += counts[2];
      batch_ = {};
    }
  }
  if (tailing_) {
    totals[2] = table_->num_rows() - marks_->KeepMatches(nullptr, true);
    for (const auto& chunk : table_->null_chunks()) {
      // Another equality key may be NULL while the key tested by the aggregate is present.
      const auto nulls = chunk->column(count_plan.build_key)->null_count();
      totals[0] += nulls;
      totals[2] += chunk->num_rows() - nulls;
    }
    tailing_ = false;
    End();
  }
  full_counts_emitted_ = true;
  return FullJoinCountBatch(totals, count_plan.masks, schema_, ctx_.pool);
}

GroupedFullJoinCountsOperator::GroupedFullJoinCountsOperator(
    std::unique_ptr<Operator> probe, std::unique_ptr<Operator> build,
    std::unique_ptr<Handoff> probe_tables, std::unique_ptr<Handoff> build_tables,
    HashJoinOperator::FullJoinCounts counts, std::shared_ptr<arrow::Schema> schema,
    MakeFallback make_fallback)
    : probe_tables_(std::move(probe_tables)),
      build_tables_(std::move(build_tables)),
      probe_(std::move(probe)),
      build_(std::move(build)),
      counts_(std::move(counts)),
      schema_(std::move(schema)),
      make_fallback_(std::move(make_fallback)) {}

arrow::Status GroupedFullJoinCountsOperator::Open(ExecContext& ctx) {
  ARROW_RETURN_NOT_OK(Close());
  ctx_ = &ctx;
  emitted_ = false;
  if (profile() != nullptr) {
    profile()->set_fallback_plan(nullptr);
  }
  return arrow::Status::OK();
}

arrow::Result<Batch> GroupedFullJoinCountsOperator::Next() {
  if (ctx_ == nullptr) {
    return arrow::Status::Invalid(
        "grouped full join counts: Next() before Open() or after Close()");
  }
  if (emitted_) {
    return Batch{};
  }
  if (fallback_ != nullptr) {
    return fallback_->Next();
  }
  auto result = CountGroups();
  if (!result.status().IsOutOfMemory()) {
    return result;
  }
  // The handoff keeps the build partitions alive during probe grouping. Release all of them
  // before retrying with an ordinary join build and the count-only probe.
  auto* ctx = ctx_;
  ARROW_RETURN_NOT_OK(Close());
  ctx_ = ctx;
  ProfileNode* fallback_profile = profile() == nullptr ? nullptr : profile()->Park();
  ARROW_ASSIGN_OR_RAISE(fallback_, make_fallback_(fallback_profile));
  if (profile() != nullptr) {
    profile()->set_fallback_plan(fallback_profile, "full_counts_oom");
  }
  ARROW_RETURN_NOT_OK(fallback_->Open(*ctx_));
  return fallback_->Next();
}

arrow::Result<Batch> GroupedFullJoinCountsOperator::CountGroups() {
  build_opened_ = true;
  ARROW_RETURN_NOT_OK(build_->Open(*ctx_));
  ARROW_ASSIGN_OR_RAISE(const Batch built, build_->Next());
  ANTB1_CHECK(built.end());
  ARROW_RETURN_NOT_OK(build_->Close());
  build_opened_ = false;
  probe_opened_ = true;
  ARROW_RETURN_NOT_OK(probe_->Open(*ctx_));
  ARROW_ASSIGN_OR_RAISE(const Batch probed, probe_->Next());
  ANTB1_CHECK(probed.end());
  ARROW_RETURN_NOT_OK(probe_->Close());
  probe_opened_ = false;

  if (!build_tables_->empty() && !probe_tables_->empty()) {
    ANTB1_CHECK(build_tables_->size() == probe_tables_->size());
  }
  const auto lanes = std::max(build_tables_->size(), probe_tables_->size());
  std::array<std::array<Int128, 4>, GroupTable::kPartitions> counts{};
  ANTB1_CHECK(lanes <= counts.size());
  // Both sides have an index on the same unique key. Keep each side's presence column and
  // NULL count together so the lookup direction does not change the meaning of the masks.
  struct Side {
    std::unique_ptr<GroupTable> table;
    const Operator& input;
    int presence_key;
    int64_t nulls = 0;

    [[nodiscard]] int64_t rows() const { return table ? table->num_groups() : 0; }
  };
  ARROW_RETURN_NOT_OK(ForEach(ctx_->executor, lanes, [&](std::size_t lane) -> arrow::Status {
    const ProfileTimer timer(profile(), "group_lookup");
    Side build{.table = build_tables_->empty() ? nullptr : std::move((*build_tables_)[lane]),
               .input = *build_,
               .presence_key = counts_.build_key};
    Side probe{.table = probe_tables_->empty() ? nullptr : std::move((*probe_tables_)[lane]),
               .input = *probe_,
               .presence_key = counts_.probe_key};
    const bool scan_build = build.rows() < probe.rows();
    auto& scan = scan_build ? build : probe;
    auto& index = scan_build ? probe : build;
    if (index.table) {
      index.nulls = index.table->KeyNulls(Narrow<std::size_t>(index.presence_key));
    }
    int64_t matched = 0;
    if (scan.rows() != 0) {
      if (const auto packed = index.table->CountPackedMatches(
              *scan.table, Narrow<std::size_t>(scan.presence_key))) {
        matched = packed->matches;
        scan.nulls = packed->probe_nulls;
        if (profile() != nullptr) {
          profile()->Add("packed_lookup_rows", MetricUnit::kCount, scan.rows());
        }
      } else {
        while (true) {
          ARROW_ASSIGN_OR_RAISE(auto rows, scan.table->NextChunk(scan.input.output_schema()));
          if (rows == nullptr) {
            break;
          }
          scan.nulls += rows->column(scan.presence_key)->null_count();
          ARROW_ASSIGN_OR_RAISE(auto ids, index.table->LookupOutputKeys(*rows));
          if (std::ranges::none_of(rows->columns(),
                                   [](const auto& column) { return column->null_count() != 0; })) {
            matched += ids->length() - ids->null_count();
            continue;
          }
          for (int64_t row = 0; row < ids->length(); ++row) {
            // GROUP BY equates NULL keys. The ordinary equality join must reject them.
            if (ids->IsValid(row) &&
                std::ranges::all_of(rows->columns(),
                                    [row](const auto& column) { return column->IsValid(row); })) {
              ++matched;
            }
          }
        }
      }
      if (profile() != nullptr) {
        profile()->Add("group_lookup_rows", MetricUnit::kCount, scan.rows());
      }
    }
    counts[lane] = {Int128{build.nulls} + probe.nulls, probe.rows() - probe.nulls - matched,
                    build.rows() - build.nulls - matched, matched};
    return arrow::Status::OK();
  }));
  std::array<Int128, 4> totals{};
  for (const auto& lane : counts) {
    for (std::size_t i = 0; i < totals.size(); ++i) {
      totals[i] += lane[i];
    }
  }
  ARROW_ASSIGN_OR_RAISE(auto result,
                        FullJoinCountBatch(totals, counts_.masks, schema_, ctx_->pool));
  emitted_ = true;
  return result;
}

arrow::Status GroupedFullJoinCountsOperator::Close() {
  arrow::Status status;
  if (probe_opened_) {
    status = probe_->Close();
  }
  if (build_opened_) {
    status &= build_->Close();
  }
  if (fallback_ != nullptr) {
    status &= fallback_->Close();
    fallback_.reset();
  }
  probe_opened_ = false;
  build_opened_ = false;
  probe_tables_->clear();
  build_tables_->clear();
  ctx_ = nullptr;
  return status;
}

namespace {

JoinRowRef FirstMatch(JoinMatches match, std::span<const JoinRowRef> rows) {
  return match.end > match.begin ? rows[match.begin] : JoinRowRef{.chunk = kNoChunk, .row = 0};
}

bool PositiveQuantity(std::span<const arrow::Array* const> arrays, JoinRowRef ref) {
  if (ref.chunk == kNoChunk || arrays[ref.chunk]->IsNull(ref.row)) {
    return false;
  }
  const auto& array = *arrays[ref.chunk];
  if (array.type_id() == arrow::Type::INT64) {
    return static_cast<const arrow::Int64Array&>(array).Value(ref.row) > 0;
  }
  ANTB1_CHECK(array.type_id() == arrow::Type::DECIMAL128);
  return arrow::Decimal128(static_cast<const arrow::Decimal128Array&>(array).GetValue(ref.row)) >
         arrow::Decimal128(0);
}

}  // namespace

arrow::Result<Batch> HashJoinOperator::ProbeQuantityFilter(const Batch& input,
                                                           std::span<const JoinMatches> matches,
                                                           const JoinColumns& other,
                                                           MemoryReservation& memory) const {
  ANTB1_CHECK(quantity_filter_.has_value());
  const auto& filter = *quantity_filter_;
  const auto own_values = columns_->arrays.column(filter.quantity);
  const auto other_values = other.arrays.column(filter.other_quantity);
  arrow::ArrayVector keys;
  keys.reserve(filter.other_keys.size());
  for (const int key : filter.other_keys) {
    keys.push_back(input.data->column(key));
  }
  std::vector<JoinMatches> other_matches;
  ARROW_RETURN_NOT_OK(Fit(other_matches, matches.size(), memory));
  {
    const ProfileTimer find(profile(), "quantity_filter_find");
    ARROW_RETURN_NOT_OK(other.table->Find(keys, nullptr, ctx_.pool, other_matches));
  }

  const auto own_rows = table_->rows();
  const auto other_rows = other.table->rows();
  arrow::UInt32Builder selected(ctx_.pool);
  ARROW_RETURN_NOT_OK(selected.Reserve(Narrow<int64_t>(matches.size())));
  std::vector<JoinRowRef> refs;
  ARROW_RETURN_NOT_OK(Fit(refs, matches.size(), memory));
  std::size_t kept_refs = 0;
  for (std::size_t row = 0; row < matches.size(); ++row) {
    const auto ref = FirstMatch(matches[row], own_rows);
    if (PositiveQuantity(own_values, ref) ||
        PositiveQuantity(other_values, FirstMatch(other_matches[row], other_rows))) {
      selected.UnsafeAppend(Narrow<std::uint32_t>(row));
      refs[kept_refs++] = ref;
    }
  }
  if (profile() != nullptr) {
    profile()->Add("quantity_filter_rows", MetricUnit::kCount, Narrow<int64_t>(matches.size()));
    profile()->Add("quantity_filter_kept", MetricUnit::kCount, selected.length());
  }
  const auto count = selected.length();
  auto kept = input.data;
  if (count < input.data->num_rows()) {
    ARROW_ASSIGN_OR_RAISE(const auto indices, selected.Finish());
    arrow::compute::ExecContext kernels(ctx_.pool);
    ARROW_ASSIGN_OR_RAISE(
        const auto taken,
        arrow::compute::Take(input.data, indices, arrow::compute::TakeOptions::NoBoundsCheck(),
                             &kernels));
    kept = taken.record_batch();
  }
  ARROW_ASSIGN_OR_RAISE(const auto build, GatherBuild<true>(std::span(refs).first(kept_refs)));
  return Batch{.data = Assemble(kept->columns(), build, count), .selection = {}};
}

arrow::Status HashJoinOperator::FilterProbeQuantities(Batch& input) {
  ANTB1_CHECK(early_quantity_filter_ != nullptr);
  const auto& probes = *early_quantity_filter_;
  for (const auto& probe : probes) {
    const auto& build = probe.build->columns();
    if (build == nullptr || !build->table->unique() ||
        !build->table->spec().retains(probe.quantity)) {
      TraceChoice(profile(), "runtime", "quantity_filter", plan::TraceOutcome::kRejected,
                  "build_unavailable", {{"field", probe.quantity}});
      return arrow::Status::OK();
    }
  }

  ctx_.composite_filter_used->store(true, std::memory_order_relaxed);
  TraceChoice(profile(), "runtime", "quantity_filter", plan::TraceOutcome::kApplied, "speculative",
              {{"probes", probes.size()}});
  const ProfileTimer timer(profile(), "early_quantity_filter");
  const auto before = input.selected_rows();
  // Check a short prefix before paying for two lookups on every row of a large part. A
  // high retention rate only disables the optimization. The joins above still filter exactly.
  constexpr int64_t kSampleRows = 64;
  if (early_quantity_mode_ == EarlyQuantityMode::kSample &&
      input.data->num_rows() >= 4 * kSampleRows) {
    Batch sample{.data = input.data->Slice(0, kSampleRows)};
    if (input.selection != nullptr) {
      sample.selection =
          std::static_pointer_cast<arrow::BooleanArray>(input.selection->Slice(0, kSampleRows));
    }
    const int64_t sampled = sample.selected_rows();
    if (sampled >= kSampleRows / 2) {
      ARROW_ASSIGN_OR_RAISE(const auto kept, QuantitySelection(sample));
      const auto retained = kept->true_count();
      const bool bypass = retained * 2 >= sampled;
      TraceChoice(
          profile(), "runtime", "quantity_filter",
          bypass ? plan::TraceOutcome::kRejected : plan::TraceOutcome::kApplied,
          bypass ? "low_rejection" : "selective",
          {{"sampled", sampled}, {"retained", retained}, {"min_rejected", (sampled / 2) + 1}});
      if (bypass) {
        early_quantity_mode_ = EarlyQuantityMode::kBypass;
        if (profile() != nullptr) {
          profile()->AddNoThrow("early_quantity_bypassed_parts", MetricUnit::kCount, 1);
        }
        return arrow::Status::OK();
      }
      early_quantity_mode_ = EarlyQuantityMode::kFilter;
    }
  }
  ARROW_ASSIGN_OR_RAISE(auto selection, QuantitySelection(input));
  const int64_t kept = selection->true_count();
  if (kept != before) {
    input.selection = std::move(selection);
  }
  if (profile() != nullptr) {
    profile()->AddNoThrow("early_quantity_tested", MetricUnit::kCount, before);
    profile()->AddNoThrow("early_quantity_kept", MetricUnit::kCount, kept);
  }
  return arrow::Status::OK();
}

arrow::Result<std::shared_ptr<arrow::BooleanArray>> HashJoinOperator::QuantitySelection(
    const Batch& input) const {
  const auto& probes = *early_quantity_filter_;
  const auto length = input.data->num_rows();
  MemoryReservation memory;
  memory.Reset(ctx_.budget);
  std::array<std::vector<JoinMatches>, 2> matches;
  for (std::size_t p = 0; p < probes.size(); ++p) {
    const auto& probe = probes[p];
    arrow::ArrayVector keys;
    keys.reserve(probe.keys.size());
    for (const int key : probe.keys) {
      keys.push_back(input.data->column(key));
    }
    ARROW_RETURN_NOT_OK(Fit(matches[p], Narrow<std::size_t>(length), memory));
    ARROW_RETURN_NOT_OK(
        probe.build->table()->Find(keys, input.selection.get(), ctx_.pool, matches[p]));
  }

  const auto left_rows = probes[0].build->table()->rows();
  const auto right_rows = probes[1].build->table()->rows();
  const auto left_values = probes[0].build->columns()->arrays.column(probes[0].quantity);
  const auto right_values = probes[1].build->columns()->arrays.column(probes[1].quantity);
  ARROW_ASSIGN_OR_RAISE(auto bits, arrow::AllocateEmptyBitmap(length, ctx_.pool));
  std::size_t row = 0;
  arrow::internal::GenerateBitsUnrolled(bits->mutable_data(), 0, length, [&] {
    const std::size_t i = row++;
    // Find returns an empty range for unselected input rows, preserving the original mask.
    return PositiveQuantity(left_values, FirstMatch(matches[0][i], left_rows)) ||
           PositiveQuantity(right_values, FirstMatch(matches[1][i], right_rows));
  });
  return std::make_shared<arrow::BooleanArray>(length, std::move(bits));
}

arrow::Status HashJoinOperator::FindMatches(const Batch& in, arrow::ArrayVector& keys,
                                            std::vector<JoinMatches>& matches,
                                            MemoryReservation& memory) const {
  keys.clear();
  for (const int key : probe_keys_) {
    keys.push_back(in.data->column(key));
  }
  ARROW_RETURN_NOT_OK(Fit(matches, static_cast<std::size_t>(in.data->num_rows()), memory));
  const ProfileTimer find(profile(), "find");
  if (probe_keys_.empty()) {
    // A nested loop (ADR 0040): every build row is a candidate of every selected row.
    return table_->FindEvery(in.data->num_rows(), in.selection.get(), ctx_.pool, matches);
  }
  return table_->Find(keys, in.selection.get(), ctx_.pool, matches, profile());
}

arrow::Status HashJoinOperator::Pull() {
  ARROW_ASSIGN_OR_RAISE(Batch in, input_->Next());
  if (in.end()) {
    if (own_tail_) {
      // The marks are final: the build rows no probe row matched come next, and the build stays
      // until they have (End releases it).
      if (kind_ == plan::JoinKind::kLeft) {
        // The grouped COUNT may have produced very few matches. Reuse the probe's
        // charged references and allow for a whole batch of unmatched outer rows.
        const auto capacity = Narrow<std::size_t>(std::min(batch_size_, table_->num_rows()));
        ARROW_RETURN_NOT_OK(Fit(build_rows_, capacity, memory_));
        tail_rows_.TakeScratch(std::move(build_rows_));
      } else if (kind_ == plan::JoinKind::kFull && !full_counts_ && !bounded_consumer_) {
        const ProfileTimer emit_wall(profile(), "emit_wall");
        ARROW_RETURN_NOT_OK(tail_rows_.StartGather(build_, ctx_, profile()));
      }
      done_ = true;
      tailing_ = true;
      batch_ = Batch{};
      return arrow::Status::OK();
    }
    End();
    return arrow::Status::OK();
  }
  if (keep_ == Keep::kNone || in.selected_rows() == 0) {
    return arrow::Status::OK();  // read, and dropped
  }
  if (std::cmp_greater(in.data->num_rows(), std::numeric_limits<std::uint32_t>::max())) {
    return arrow::Status::CapacityError("a join probe batch of ", in.data->num_rows(), " rows");
  }
  if (early_quantity_filter_ != nullptr && early_quantity_mode_ != EarlyQuantityMode::kBypass &&
      ctx_.composite_filter_used != nullptr &&
      (ctx_.budget == nullptr || !ctx_.budget->under_pressure())) {
    ARROW_RETURN_NOT_OK(FilterProbeQuantities(in));
    if (in.selected_rows() == 0) {
      return arrow::Status::OK();
    }
  }
  const bool ready_join =
      (own_tail_ && kind_ == plan::JoinKind::kFull) ||
      (prepares_ && kind_ == plan::JoinKind::kLeft && build_side_ == plan::BuildSide::kRight);
  if (ready_join && !bounded_consumer_ && ctx_.ready_probe_used != nullptr &&
      ctx_.executor != nullptr && ctx_.threads > 1 && table_->unique() && residual_.empty() &&
      !probe_keys_.empty() && (ctx_.budget == nullptr || !ctx_.budget->under_pressure())) {
    try {
      ARROW_RETURN_NOT_OK(StartReadyProbes(in));
    } catch (const std::bad_alloc&) {
      return arrow::Status::OutOfMemory("preparing grouped hash join probes");
    }
    if (!ready_batches_.empty()) {
      return arrow::Status::OK();
    }
  }
  // Direct lookups can produce a selection, grouped values or dense IDs in one pass.
  if (direct_lookup_ || grouped_mode_ == GroupedLookupMode::kDirect) {
    if (in.data->column(probe_keys_.front())->length() != in.data->num_rows()) {
      return arrow::Status::Invalid("join probe key length differs from its batch");
    }
  } else if (keep_ != Keep::kAll) {
    ARROW_RETURN_NOT_OK(FindMatches(in, keys_, matches_, memory_));
  }
  // Find gives unselected rows empty ranges. Duplicates of unprobed keys never reach this check.
  if (plan::Traits(kind_).single_match && residual_.empty() && !table_->unique() &&
      std::ranges::any_of(std::span(matches_).first(static_cast<std::size_t>(in.data->num_rows())),
                          [](const JoinMatches& m) { return m.end - m.begin > 1; })) {
    return ScalarCardinalityError();
  }
  batch_ = std::move(in);
  row_ = 0;
  taken_ = 0;
  window_ = 0;
  evaluated_ = false;
  row_passed_ = false;
  return arrow::Status::OK();
}

std::optional<std::pair<int64_t, int64_t>> HashJoinOperator::NextRange(int64_t limit) {
  const int64_t length = batch_.data->num_rows();
  if (window_ >= length) {
    batch_ = Batch{};
    return std::nullopt;
  }
  const int64_t begin = window_;
  const int64_t rows = std::min(limit, length - begin);
  window_ = begin + rows;
  return std::pair(begin, rows);
}

arrow::Result<std::optional<std::shared_ptr<arrow::BooleanArray>>> HashJoinOperator::SelectionOf(
    int64_t begin, int64_t rows) const {
  auto selection = batch_.selection;
  if (!selection) {
    return selection;
  }
  if (selection->length() != batch_.data->num_rows()) {
    return arrow::Status::Invalid("join probe selection length differs from its batch");
  }
  if (rows != selection->length()) {
    ARROW_ASSIGN_OR_RAISE(auto slice, SliceColumn(*selection, begin, rows));
    selection = std::static_pointer_cast<arrow::BooleanArray>(std::move(slice));
  }
  const int64_t selected = selection->true_count();
  if (selected == 0) {
    return std::nullopt;
  }
  if (selected == rows) {
    selection = nullptr;
  }
  return selection;
}

bool HashJoinOperator::Selected(int64_t row) const {
  return batch_.selection == nullptr ||
         (batch_.selection->IsValid(row) && batch_.selection->Value(row));
}

arrow::Result<std::optional<Batch>> HashJoinOperator::NextSelected() {
  const std::optional<std::pair<int64_t, int64_t>> range = NextRange(batch_size_);
  if (!range.has_value()) {
    return std::nullopt;
  }
  const auto [begin, rows] = *range;
  // The rows the window keeps: one pass counts them, a second sets their bits if some are not.
  const auto window = [&](const auto& keeps) -> arrow::Result<std::optional<Batch>> {
    int64_t kept = 0;
    for (int64_t row = begin; row < begin + rows; ++row) {
      kept += keeps(row) ? 1 : 0;
    }
    if (kept == 0) {
      return std::nullopt;
    }
    std::shared_ptr<arrow::BooleanArray> selection;
    if (kept < rows) {
      ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Buffer> bits,
                            arrow::AllocateEmptyBitmap(rows, ctx_.pool));
      for (int64_t row = begin; row < begin + rows; ++row) {
        if (keeps(row)) {
          arrow::bit_util::SetBit(bits->mutable_data(), row - begin);
        }
      }
      selection = std::make_shared<arrow::BooleanArray>(rows, std::move(bits));
    }
    return Batch{.data = batch_.data->Slice(begin, rows), .selection = std::move(selection)};
  };
  const auto matched = [this](int64_t row) { return Matched(row); };
  switch (keep_) {
    case Keep::kMatched:  // Find gives no match to a row that is not selected
      return window(matched);
    case Keep::kUnmatched:
      return window([&](int64_t row) { return Selected(row) && !matched(row); });
    case Keep::kUnmatchedNotNull:
      return window(
          [&](int64_t row) { return Selected(row) && keys_[0]->IsValid(row) && !matched(row); });
    default:  // kAll (kNone never keeps a batch)
      return window([this](int64_t row) { return Selected(row); });
  }
}

arrow::Result<std::optional<Batch>> HashJoinOperator::NextOneRow() {
  const std::optional<std::pair<int64_t, int64_t>> range =
      NextRange(std::min(batch_size_, values_->rows));
  if (!range.has_value()) {
    return std::nullopt;
  }
  const auto [begin, rows] = *range;
  ARROW_ASSIGN_OR_RAISE(auto selection, SelectionOf(begin, rows));
  if (!selection.has_value()) {
    return std::nullopt;
  }
  arrow::ArrayVector build;
  {
    const ProfileTimer gather(profile(), "gather");
    build.reserve(values_->columns.size());
    for (const std::shared_ptr<arrow::Array>& column : values_->columns) {
      build.push_back(column->Slice(0, rows));
    }
  }
  const std::shared_ptr<arrow::RecordBatch> probe = batch_.data->Slice(begin, rows);
  return Batch{.data = Assemble(probe->columns(), build, rows), .selection = *std::move(selection)};
}

arrow::Result<std::optional<Batch>> HashJoinOperator::NextMarked() {
  const std::optional<std::pair<int64_t, int64_t>> range = NextRange(batch_size_);
  if (!range.has_value()) {
    return std::nullopt;
  }
  const auto [begin, rows] = *range;
  ARROW_ASSIGN_OR_RAISE(auto selection, SelectionOf(begin, rows));
  if (!selection.has_value()) {
    return std::nullopt;
  }
  std::shared_ptr<arrow::Array> mark;
  switch (mark_mode_) {
    case MarkMode::kFalse: {
      ARROW_ASSIGN_OR_RAISE(
          mark, arrow::MakeArrayFromScalar(arrow::BooleanScalar(false), rows, ctx_.pool));
      break;
    }
    case MarkMode::kNull: {
      ARROW_ASSIGN_OR_RAISE(mark, arrow::MakeArrayOfNull(arrow::boolean(), rows, ctx_.pool));
      break;
    }
    case MarkMode::kLookup: {
      // TRUE on a match (with residuals: a candidate that passed them all, Matched); a mark join
      // (kMark) is FALSE otherwise. A null-aware one is NULL where the key is NULL or the build
      // holds a NULL key, else FALSE. Find gives a NULL key, and a row that is not selected, no
      // match. So the values are the matches, written a byte at a time; and a null-aware mark's
      // validity, where the build holds a NULL key, is the matches too (every other row NULL),
      // else the key's own (a NULL key never matches).
      ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Buffer> values,
                            arrow::AllocateEmptyBitmap(rows, ctx_.pool));
      auto next = begin;
      arrow::internal::GenerateBitsUnrolled(values->mutable_data(), 0, rows,
                                            [this, &next] { return Matched(next++); });
      std::shared_ptr<arrow::Buffer> validity;
      if (plan::Traits(kind_).null_aware) {
        const arrow::Array& key = *keys_[0];
        if (table_->has_null()) {
          validity = values;
        } else if (key.null_count() > 0) {
          ARROW_ASSIGN_OR_RAISE(validity,
                                arrow::internal::CopyBitmap(ctx_.pool, key.null_bitmap_data(),
                                                            key.offset() + begin, rows));
        }
      }
      const int64_t nulls =
          validity == nullptr ? 0 : rows - arrow::internal::CountSetBits(validity->data(), 0, rows);
      mark = arrow::MakeArray(arrow::ArrayData::Make(
          arrow::boolean(), rows, {std::move(validity), std::move(values)}, nulls));
      break;
    }
  }
  const std::shared_ptr<arrow::RecordBatch> probe = batch_.data->Slice(begin, rows);
  return Batch{.data = Assemble(probe->columns(), {std::move(mark)}, rows),
               .selection = *std::move(selection)};
}

arrow::Result<std::optional<Batch>> HashJoinOperator::NextLeftWindow() {
  const std::optional<std::pair<int64_t, int64_t>> range = NextRange(batch_size_);
  if (!range.has_value()) {
    return std::nullopt;
  }
  const auto [begin, rows] = *range;
  ARROW_ASSIGN_OR_RAISE(auto selection, SelectionOf(begin, rows));
  if (!selection.has_value()) {
    return std::nullopt;
  }
  if (profile() != nullptr) {
    profile()->Add("window_rows", MetricUnit::kCount, rows);
  }
  return LeftWindow(
      batch_, begin,
      std::span(matches_).subspan(static_cast<std::size_t>(begin), static_cast<std::size_t>(rows)),
      build_rows_, memory_, *std::move(selection));
}

arrow::Result<Batch> HashJoinOperator::LeftWindow(
    const Batch& input, int64_t begin, std::span<const JoinMatches> matches,
    std::vector<JoinRowRef>& refs, MemoryReservation& memory,
    std::shared_ptr<arrow::BooleanArray> selection) const {
  const auto rows = Narrow<int64_t>(matches.size());
  ARROW_RETURN_NOT_OK(Fit(refs, matches.size(), memory));
  const std::span<const JoinRowRef> table_rows = table_->rows();
  for (int64_t i = 0; i < rows; ++i) {  // NULL where a row has no match (padded)
    const JoinMatches& m = matches[static_cast<std::size_t>(i)];
    refs[static_cast<std::size_t>(i)] =
        m.end > m.begin ? table_rows[m.begin] : JoinRowRef{.chunk = kNoChunk, .row = 0};
    if (marks_ != nullptr && m.end > m.begin) {
      marks_->Mark(m.begin);  // a FULL join: the build row this one matched
    }
  }
  ARROW_ASSIGN_OR_RAISE(const arrow::ArrayVector build, GatherBuild<true>(refs));
  const std::shared_ptr<arrow::RecordBatch> probe = input.data->Slice(begin, rows);
  return Batch{.data = Assemble(probe->columns(), build, rows), .selection = std::move(selection)};
}

arrow::Result<std::optional<Batch>> HashJoinOperator::NextPadded() {
  const bool continues = taken_ > 0;
  ARROW_ASSIGN_OR_RAISE(int64_t rows, NextSlots());
  if (rows == 0) {
    batch_ = Batch{};
    return std::nullopt;
  }
  // An outer join with a build tail marks the build rows of the pairs it emits: every candidate
  // without residuals, the pairs that pass them otherwise -- before the slots are compacted to the
  // rows that come out.
  if (marks_ != nullptr && residual_.empty()) {
    for (int64_t slot = 0; slot < rows; ++slot) {
      const std::uint32_t at = build_positions_[static_cast<std::size_t>(slot)];
      if (at != kPadded) {
        marks_->Mark(at);
      }
    }
  }
  if (!residual_.empty()) {
    ARROW_ASSIGN_OR_RAISE(const int64_t passing, PassingSlots(rows));
    if (marks_ != nullptr) {
      for (int64_t i = 0; i < passing; ++i) {
        marks_->Mark(build_positions_[pair_slots_[static_cast<std::size_t>(i)]]);
      }
    }
    if (kind_ == plan::JoinKind::kLeft && build_side_ == plan::BuildSide::kLeft) {
      // The right probe is not preserved. Compact to the passing pairs without reading last_,
      // which NextSlots allocates only when the probe needs padding.
      for (int64_t i = 0; i < passing; ++i) {
        const auto slot = pair_slots_[static_cast<std::size_t>(i)];
        probe_rows_[static_cast<std::size_t>(i)] = probe_rows_[slot];
        build_rows_[static_cast<std::size_t>(i)] = build_rows_[slot];
      }
      rows = passing;
    } else {
      ARROW_ASSIGN_OR_RAISE(rows, KeepPassingOrPadded(rows, passing, continues));
    }
    if (rows == 0) {
      return std::nullopt;
    }
  }
  ARROW_ASSIGN_OR_RAISE(const arrow::ArrayVector probe,
                        TakeProbe(std::span<const std::uint32_t>(probe_rows_.data(),
                                                                 static_cast<std::size_t>(rows))));
  ARROW_ASSIGN_OR_RAISE(const arrow::ArrayVector build, GatherBuild<true>(rows));
  return Batch{.data = Assemble(probe, build, rows), .selection = {}};
}

arrow::Result<int64_t> HashJoinOperator::KeepPassingOrPadded(int64_t count, int64_t passing,
                                                             bool continues) {
  // Each row's pairs come in slot order, its last candidate last; `any`: one of the current row's
  // pairs passed, in these slots or (for a row that continues) in the slots before.
  int64_t current = -1;
  bool any = false;
  if (continues) {
    current = probe_rows_.front();
    any = row_passed_;
  }
  int64_t next_passing = 0;  // in pair_slots_
  int64_t kept = 0;
  for (int64_t s = 0; s < count; ++s) {
    const auto slot = static_cast<std::size_t>(s);
    const std::uint32_t row = probe_rows_[slot];
    if (std::cmp_not_equal(row, current)) {
      current = row;
      any = false;
    }
    JoinRowRef ref = build_rows_[slot];
    if (ref.chunk != kNoChunk) {  // a candidate: kept when it passed
      if (next_passing < passing &&
          std::cmp_equal(pair_slots_[static_cast<std::size_t>(next_passing)], s)) {
        ++next_passing;
        if (plan::Traits(kind_).single_match) {
          if (any) {
            return ScalarCardinalityError();
          }
          single_row_ = ref;
        }
        any = true;
      } else if (last_[slot] != 0 && any && plan::Traits(kind_).single_match) {
        ref = single_row_;
      } else if (last_[slot] != 0 && !any) {
        ref = JoinRowRef{.chunk = kNoChunk, .row = 0};  // no candidate of the row passed
      } else {
        continue;
      }
    }
    if (plan::Traits(kind_).single_match && last_[slot] == 0) {
      continue;  // another window may still contain the second passing candidate
    }
    probe_rows_[static_cast<std::size_t>(kept)] = row;
    build_rows_[static_cast<std::size_t>(kept)] = ref;
    ++kept;
  }
  // A row whose candidates go on in the next slots carries whether one of them passed.
  row_passed_ = taken_ > 0 && any;
  return kept;
}

std::shared_ptr<arrow::Schema> HashJoinOperator::PreservedBuildSchema(const JoinBuildSpec& spec,
                                                                      bool emits_unmatched) {
  if (!emits_unmatched) {
    return spec.schema();
  }
  arrow::FieldVector fields = spec.schema()->fields();
  for (const plan::BoundColumn& key : spec.keys()) {
    auto& field = fields[static_cast<std::size_t>(key.index)];
    field = field->WithNullable(true);
  }
  return arrow::schema(std::move(fields));
}

arrow::Result<int64_t> HashJoinOperator::NextSlots(std::span<const std::uint8_t> already_matched,
                                                   bool first_only, const JoinMarks* active) {
  const int64_t length = batch_.data->num_rows();
  // A keyless scalar needs at most two passing pairs to report a cardinality error.
  // Test short vectorized windows before allocating space for further candidates.
  constexpr int64_t kKeylessCandidateRows = 2048;
  const plan::JoinKindTraits traits = plan::Traits(kind_);
  int64_t limit = std::min<int64_t>(batch_size_, std::numeric_limits<std::uint32_t>::max());
  if ((probe_keys_.empty() || (traits.appends_mark && may_stop_at_match_)) &&
      (traits.single_match || traits.filters_left || traits.appends_mark)) {
    limit = std::min(limit, kKeylessCandidateRows);
    const auto budget = ctx_.budget == nullptr ? std::nullopt : ctx_.budget->limit();
    if (!traits.single_match && budget.has_value()) {
      // Leave room for the persistent build and the other workers. This estimates temporary
      // slot, gather and residual storage, with extra room for each gathered column.
      constexpr int64_t kBytesPerField = 64;
      const int64_t bytes_per_pair = kBytesPerField * (int64_t{pair_schema_->num_fields()} + 1);
      const int64_t slots = *budget / ctx_.threads / bytes_per_pair;
      limit = std::min(limit, std::max<int64_t>(1, slots));
    }
  }
  // A probe row without a match is padded where the kind pads the probe's side: the left input's
  // rows (`pads_right`) for a right build, the right input's (`pads_left`) for a left one.
  const bool pads = build_side_ == plan::BuildSide::kRight ? traits.pads_right : traits.pads_left;
  // Calls emit(probe row, candidate (kPadded: none), slot, whether it is the row's last candidate)
  // for the slots from (row_, taken_) on, at most `limit` of them; the position after the last.
  const auto walk = [&](const auto& emit) {
    int64_t row = row_;
    std::uint32_t taken = taken_;
    int64_t count = 0;
    while (row < length && count < limit) {
      if (!already_matched.empty() && already_matched[static_cast<std::size_t>(row)] != 0) {
        ++row;
        taken = 0;
        continue;
      }
      const JoinMatches& m = matches_[static_cast<std::size_t>(row)];
      if (active != nullptr) {
        std::uint32_t at = active->NextMarked(m.begin + taken, m.end);
        while (at < m.end && count < limit) {
          emit(row, at, count++, false);  // only marking probes use an active bitmap
          at = candidates_alike_ ? m.end : active->NextMarked(at + 1, m.end);
        }
        if (at < m.end) {
          taken = at - m.begin;
          break;
        }
        ++row;
        taken = 0;
        continue;
      }
      // An alike row takes one slot, its first candidate, which stands for the others.
      const std::uint32_t candidates = (first_only || candidates_alike_)
                                           ? std::min(m.end - m.begin, std::uint32_t{1})
                                           : m.end - m.begin;
      if (candidates == 0) {
        if (pads && Selected(row)) {
          emit(row, kPadded, count, true);
          ++count;
        }
        ++row;
        continue;
      }
      const auto take =
          static_cast<std::uint32_t>(std::min<int64_t>(candidates - taken, limit - count));
      for (std::uint32_t k = 0; k < take; ++k) {
        emit(row, m.begin + taken + k, count + k, taken + k + 1 == candidates);
      }
      count += take;
      taken += take;
      if (taken == candidates) {
        ++row;
        taken = 0;
      }
    }
    return std::tuple(row, taken, count);
  };
  const auto [row, taken, count] = walk(
      [](int64_t /*probe_row*/, std::uint32_t /*candidate*/, int64_t /*at*/, bool /*last*/) {});
  if (count > 0) {
    const auto size = static_cast<std::size_t>(count);
    ARROW_RETURN_NOT_OK(Fit(probe_rows_, size, memory_));
    ARROW_RETURN_NOT_OK(Fit(build_rows_, size, memory_));
    const bool marks = pads && !residual_.empty();
    if (marks) {
      ARROW_RETURN_NOT_OK(Fit(last_, size, memory_));
    }
    if (emits_build_) {
      ARROW_RETURN_NOT_OK(Fit(build_positions_, size, memory_));
    }
    const std::span<const JoinRowRef> table_rows = table_->rows();
    walk([&](int64_t probe_row, std::uint32_t candidate, int64_t at, bool last) {
      const auto slot = static_cast<std::size_t>(at);
      probe_rows_[slot] = Narrow<std::uint32_t>(probe_row);
      build_rows_[slot] =
          candidate == kPadded ? JoinRowRef{.chunk = kNoChunk, .row = 0} : table_rows[candidate];
      if (marks) {
        last_[slot] = last ? 1 : 0;
      }
      if (emits_build_) {
        build_positions_[slot] = candidate;  // kPadded for a FULL join's padded slot: not marked
      }
    });
  }
  row_ = row;
  taken_ = taken;
  return count;
}

arrow::Result<int64_t> HashJoinOperator::PassingSlots(int64_t count) {
  // The candidate slots: those with a build row. Counted by the same test as the loop below, before
  // the vectors of pairs are fit to them, so a left join's padded slots take no room in those
  // vectors, and slots that are all padded reserve nothing.
  const auto size = static_cast<std::size_t>(count);
  const std::span<const JoinRowRef> slots(build_rows_.data(), size);
  const auto candidates = static_cast<std::size_t>(
      std::ranges::count_if(slots, [](const JoinRowRef& ref) { return ref.chunk != kNoChunk; }));
  if (candidates == 0) {
    return 0;
  }
  if (profile() != nullptr) {  // the candidate pairs the residuals meet
    profile()->Add("pairs", MetricUnit::kCount, Narrow<int64_t>(candidates));
  }
  ARROW_RETURN_NOT_OK(Fit(pair_rows_, candidates, memory_));
  ARROW_RETURN_NOT_OK(Fit(pair_builds_, candidates, memory_));
  ARROW_RETURN_NOT_OK(Fit(pair_slots_, candidates, memory_));
  std::size_t pairs = 0;
  for (std::size_t s = 0; s < size; ++s) {
    if (build_rows_[s].chunk != kNoChunk) {
      pair_rows_[pairs] = probe_rows_[s];
      pair_builds_[pairs] = build_rows_[s];
      pair_slots_[pairs] = static_cast<std::uint32_t>(s);  // s < 2^32 - 1 (NextSlots)
      ++pairs;
    }
  }
  auto live = static_cast<int64_t>(pairs);  // pair_slots_[0, live): the slots of batch's rows
  ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::RecordBatch> batch, PairBatch(live));
  const ProfileTimer residual(profile(), "residual");
  arrow::compute::ExecContext kernels(ctx_.pool);
  for (std::size_t r = 0; r < pair_residual_.size(); ++r) {
    // Only the pairs the residuals before passed: a later one never fails on a dropped pair.
    ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Array> values,
                          EvaluateExpr(*pair_residual_[r], *batch, ctx_.pool));
    const auto& passed = static_cast<const arrow::BooleanArray&>(*values);
    const int64_t passing = passed.true_count();  // NULL is false
    if (passing == 0) {
      return 0;
    }
    if (passing == live) {
      continue;
    }
    int64_t kept = 0;
    for (int64_t i = 0; i < live; ++i) {
      if (passed.IsValid(i) && passed.Value(i)) {
        pair_slots_[static_cast<std::size_t>(kept)] = pair_slots_[static_cast<std::size_t>(i)];
        ++kept;
      }
    }
    live = kept;
    if (r + 1 < pair_residual_.size()) {  // the next residual's pairs (Filter drops NULL too)
      ARROW_ASSIGN_OR_RAISE(
          const arrow::Datum next,
          arrow::compute::Filter(batch, values, arrow::compute::FilterOptions::Defaults(),
                                 &kernels));
      batch = next.record_batch();
    }
  }
  return live;
}

arrow::Result<std::shared_ptr<arrow::RecordBatch>> HashJoinOperator::PairBatch(int64_t pairs) {
  const ProfileTimer gather(profile(), "gather");
  const auto size = static_cast<std::size_t>(pairs);
  arrow::ArrayVector columns;
  columns.reserve(pair_probe_.size() + pair_build_.size());
  const auto rows =
      std::make_shared<arrow::UInt32Array>(pairs, arrow::Buffer::Wrap(pair_rows_.data(), size));
  arrow::compute::ExecContext kernels(ctx_.pool);
  for (const int c : pair_probe_) {
    ARROW_ASSIGN_OR_RAISE(
        const arrow::Datum taken,
        arrow::compute::Take(batch_.data->column(c), rows,
                             arrow::compute::TakeOptions::NoBoundsCheck(), &kernels));
    columns.push_back(taken.make_array());
  }
  const arrow::Schema& schema = *table_->spec().schema();
  const std::span<const JoinRowRef> refs(pair_builds_.data(), size);
  for (const int c : pair_build_) {
    ARROW_ASSIGN_OR_RAISE(std::unique_ptr<arrow::ArrayBuilder> builder,
                          arrow::MakeBuilder(schema.field(c)->type(), ctx_.pool));
    ARROW_RETURN_NOT_OK(
        (GatherRows<false, JoinRowRef>(columns_->arrays.column(c), refs, *builder)));
    ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Array> column, builder->Finish());
    columns.push_back(std::move(column));
  }
  return arrow::RecordBatch::Make(pair_schema_, pairs, std::move(columns));
}

arrow::Status HashJoinOperator::EvaluatePairs() {
  ARROW_RETURN_NOT_OK(Fit(passed_, static_cast<std::size_t>(batch_.data->num_rows()), memory_));
  std::ranges::fill(passed_, std::uint8_t{0});
  const std::span<const std::uint8_t> already_matched =
      may_stop_at_match_ ? std::span<const std::uint8_t>(passed_) : std::span<const std::uint8_t>{};
  const auto evaluate = [&](bool first_only) -> arrow::Status {
    while (true) {
      ARROW_ASSIGN_OR_RAISE(const int64_t count, NextSlots(already_matched, first_only));
      if (count == 0) {
        return arrow::Status::OK();
      }
      ARROW_ASSIGN_OR_RAISE(const int64_t passing, PassingSlots(count));
      for (int64_t i = 0; i < passing; ++i) {
        passed_[probe_rows_[pair_slots_[static_cast<std::size_t>(i)]]] = 1;
      }
      if (first_only) {
        // Each slot visited one probe row's first candidate. Leave only its untested range.
        for (const std::uint32_t row :
             std::span(probe_rows_).first(static_cast<std::size_t>(count))) {
          ++matches_[row].begin;
        }
      }
    }
  };
  if (may_stop_at_match_) {
    ARROW_RETURN_NOT_OK(evaluate(/*first_only=*/true));
    row_ = 0;
  }
  ARROW_RETURN_NOT_OK(evaluate(/*first_only=*/false));
  evaluated_ = true;
  return arrow::Status::OK();
}

arrow::Result<std::optional<Batch>> HashJoinOperator::MarkMatches() {
  const JoinMarks* active = build_->active_marks();
  const auto mark_range = [active](JoinMarks& marks, JoinMatches range) {
    if (active == nullptr) {
      for (std::uint32_t at = range.begin; at < range.end; ++at) {
        marks.Mark(at);
      }
      return;
    }
    for (auto at = active->NextMarked(range.begin, range.end); at < range.end;
         at = active->NextMarked(at + 1, range.end)) {
      marks.Mark(at);
    }
  };
  if (residual_.empty()) {
    const int64_t length = batch_.data->num_rows();
    for (int64_t row = 0; row < length; ++row) {
      // Find left an empty range for a row that the batch does not select, so no guard is needed.
      const JoinMatches& m = matches_[static_cast<std::size_t>(row)];
      mark_range(*marks_, m);
    }
  } else {
    JoinMarks* rejected = build_->rejected();
    const arrow::Date32Array* later = nullptr;
    const arrow::Date32Array* earlier = nullptr;
    if (const auto& reject_fields = build_->reject_fields(); reject_fields.has_value()) {
      const auto [later_field, earlier_field] = *reject_fields;
      later = dynamic_cast<const arrow::Date32Array*>(batch_.data->column(later_field).get());
      earlier = dynamic_cast<const arrow::Date32Array*>(batch_.data->column(earlier_field).get());
      if (later == nullptr || earlier == nullptr) {
        return arrow::Status::Invalid("fused join requires DATE probe columns");
      }
    }
    // The pairs that pass every residual are the matches, the same ones a left-sided semi join
    // would have counted: walk them as EvaluatePairs does, and mark each passing pair's build row.
    while (true) {
      ARROW_ASSIGN_OR_RAISE(const int64_t count, NextSlots({}, false, active));
      if (count == 0) {
        break;
      }
      ARROW_ASSIGN_OR_RAISE(const int64_t passing, PassingSlots(count));
      for (int64_t i = 0; i < passing; ++i) {
        const std::uint32_t slot = pair_slots_[static_cast<std::size_t>(i)];
        const std::uint32_t probe_row = probe_rows_[slot];
        const bool reject = rejected != nullptr && later->IsValid(probe_row) &&
                            earlier->IsValid(probe_row) &&
                            later->Value(probe_row) > earlier->Value(probe_row);
        // A rejecting match already proves existence. The rejection bit alone is sufficient,
        // and both bitmaps use idempotent ORs if a probe part has to be retried.
        JoinMarks* marks = reject ? rejected : marks_;
        if (candidates_alike_) {  // the row's one pair passed, so every candidate of it does
          mark_range(*marks, matches_[static_cast<std::size_t>(probe_row)]);
        } else {
          marks->Mark(build_positions_[slot]);
        }
      }
    }
  }
  batch_ = Batch{};  // the whole batch is marked: nothing of it is left to walk
  // No row, but a batch rather than nothing: RunPart drops a batch with no selected row and then
  // looks at the part's stop flag, which it would not reach if this drained the part in one call.
  return Batch{.data = empty_, .selection = {}};
}

arrow::Result<arrow::ArrayVector> HashJoinOperator::TakeProbe(std::span<const std::uint32_t> rows) {
  const ProfileTimer gather(profile(), "gather");
  const auto indices = std::make_shared<arrow::UInt32Array>(
      static_cast<int64_t>(rows.size()), arrow::Buffer::Wrap(rows.data(), rows.size()));
  arrow::compute::ExecContext kernels(ctx_.pool);
  ARROW_ASSIGN_OR_RAISE(
      const arrow::Datum taken,
      arrow::compute::Take(batch_.data, indices, arrow::compute::TakeOptions::NoBoundsCheck(),
                           &kernels));
  return taken.record_batch()->columns();
}

// A window with enough misses to justify copying the probe: emit the matched rows densely.
// The window path leaves the probe where it is and gathers the build for every row of the window,
// which is the cheaper pair when most rows match -- it copies no probe column at all. When most
// rows do not, it is the build of rows nobody keeps: across the 22 TPC-H-derived queries at SF 100,
// 169.9s of 235.3s of `gather` went on probe rows with no match (ADR 0026's C8). This pays a Take
// over the probe to gather only the rows that matched, and emits them with no selection to mask.
arrow::Result<std::optional<Batch>> HashJoinOperator::CompactWindow(
    int64_t begin, std::span<const JoinMatches> matches, int64_t matched,
    std::span<const JoinRowRef> table_rows) {
  const auto kept = static_cast<std::size_t>(matched);
  ARROW_RETURN_NOT_OK(Fit(probe_rows_, kept, memory_));
  ARROW_RETURN_NOT_OK(Fit(build_rows_, kept, memory_));
  std::size_t at = 0;
  for (std::size_t i = 0; i < matches.size(); ++i) {  // in probe order, so the output order holds
    if (matches[i].end <= matches[i].begin) {
      continue;
    }
    probe_rows_[at] = Narrow<std::uint32_t>(begin + static_cast<int64_t>(i));
    build_rows_[at] = table_rows[matches[i].begin];
    ++at;
  }
  ANTB1_CHECK(at == kept);  // `matched` counted the same rows this walk keeps
  ARROW_ASSIGN_OR_RAISE(const arrow::ArrayVector probe,
                        TakeProbe(std::span(probe_rows_).first(kept)));
  ARROW_ASSIGN_OR_RAISE(const arrow::ArrayVector build, GatherBuild<false>(build_rows_, probe));
  return ApplyResiduals(Batch{.data = Assemble(probe, build, matched), .selection = {}});
}

HashJoinOperator::GroupedLookupMode HashJoinOperator::ChooseGroupedLookup() const {
  constexpr int64_t kMaxLookupRows = 1024;
  const auto field = grouped_lookup_;
  const auto& spec = table_->spec();
  const auto choose = [&](std::string_view reason,
                          GroupedLookupMode mode = GroupedLookupMode::kOrdinary) {
    if (profile() != nullptr && profile()->choices() != nullptr) {
      TraceChoice(profile(), "runtime", "grouped_lookup",
                  mode == GroupedLookupMode::kOrdinary ? plan::TraceOutcome::kRejected
                                                       : plan::TraceOutcome::kApplied,
                  reason,
                  {{"field", field.value_or(-1)},
                   {"rows", table_->num_rows()},
                   {"limit", kMaxLookupRows},
                   {"keys", spec.keys().size()}});
    }
    return mode;
  };
  if (!field) {
    return choose("no_field");
  }
  if (kind_ != plan::JoinKind::kInner) {
    return choose("not_inner");
  }
  if (!residual_.empty()) {
    return choose("residual");
  }
  if (!table_->unique()) {
    return choose("duplicates");
  }
  if (table_->layout() != JoinTable::Layout::kDirect) {
    return choose("hashed");
  }
  if (table_->num_rows() > kMaxLookupRows) {
    return choose("row_limit");
  }
  if (spec.keys().size() != 1 || spec.any_null_equal()) {
    return choose("key_shape");
  }
  const auto& schema = *spec.schema();
  if (*field < 0 || *field >= schema.num_fields() || !spec.retains(*field)) {
    return choose("unavailable_field");
  }
  if (schema.field(*field)->type()->id() != arrow::Type::INT64) {
    return choose("field_type");
  }
  if (!std::ranges::all_of(columns_->arrays.column(*field),
                           [](const auto* array) { return array->null_count() == 0; })) {
    return choose("nullable_values");
  }
  return spec.keys().front().type == plan::LogicalType::kBigInt
             ? choose("one_pass", GroupedLookupMode::kDirect)
             : choose("window", GroupedLookupMode::kWindow);
}

namespace {

// Arrow 26's AllocateEmptyBitmap converts unique_ptr to shared_ptr inside a noexcept
// Result constructor. Allocate the control block here so a heap failure can reach the retry.
arrow::Result<std::shared_ptr<arrow::Buffer>> GroupedLookupMask(int64_t rows,
                                                                arrow::MemoryPool* pool) {
  ARROW_ASSIGN_OR_RAISE(auto mask,
                        arrow::AllocateBuffer(arrow::bit_util::BytesForBits(rows), pool));
  std::fill_n(mask->mutable_data(), mask->size(), std::uint8_t{0});
  return std::shared_ptr<arrow::Buffer>(std::move(mask));
}

}  // namespace

arrow::Result<std::optional<Batch>> HashJoinOperator::NextGroupedValues() {
  const auto range = NextRange(batch_size_);
  if (!range) {
    return std::nullopt;
  }
  const auto [begin, rows] = *range;
  ARROW_ASSIGN_OR_RAISE(auto selection, SelectionOf(begin, rows));
  if (!selection) {
    return std::nullopt;
  }
  ANTB1_CHECK(grouped_lookup_.has_value());
  const auto field = *grouped_lookup_;
  ARROW_ASSIGN_OR_RAISE(auto key,
                        SliceColumn(*batch_.data->column(probe_keys_.front()), begin, rows));
  ARROW_ASSIGN_OR_RAISE(auto values,
                        arrow::AllocateBuffer(rows * Narrow<int64_t>(sizeof(int64_t)), ctx_.pool));
  ARROW_ASSIGN_OR_RAISE(auto mask, GroupedLookupMask(rows, ctx_.pool));
  int64_t matched = 0;
  {
    const ProfileTimer find(profile(), "grouped_lookup_find");
    ARROW_ASSIGN_OR_RAISE(
        matched, table_->FindGroupedValues(static_cast<const arrow::Int64Array&>(*key),
                                           selection->get(), columns_->arrays.column(field),
                                           values->mutable_data_as<int64_t>(), mask->mutable_data(),
                                           ctx_.pool));
  }
  if (matched == 0) {
    return std::nullopt;
  }
  if (profile() != nullptr) {
    profile()->Add("one_pass_lookup_rows", MetricUnit::kCount, matched);
  }
  return AssembleGroupedValues(field, begin, rows, matched, std::move(values), mask);
}

arrow::Result<Batch> HashJoinOperator::GroupedWindow(int field, int64_t begin,
                                                     std::span<const JoinMatches> matches,
                                                     int64_t matched) {
  const auto arrays = columns_->arrays.column(field);
  const auto table_rows = table_->rows();
  const auto rows = Narrow<int64_t>(matches.size());
  ARROW_ASSIGN_OR_RAISE(auto value_buf,
                        arrow::AllocateBuffer(rows * Narrow<int64_t>(sizeof(int64_t)), ctx_.pool));
  ARROW_ASSIGN_OR_RAISE(auto mask, GroupedLookupMask(rows, ctx_.pool));
  auto* values = value_buf->mutable_data_as<int64_t>();
  for (std::size_t i = 0; i < matches.size(); ++i) {
    const auto& match = matches[i];
    if (match.begin < match.end) {
      const auto& ref = table_rows[match.begin];
      values[i] = static_cast<const arrow::Int64Array&>(*arrays[ref.chunk]).Value(ref.row);
      arrow::bit_util::SetBit(mask->mutable_data(), Narrow<int64_t>(i));
    } else {
      values[i] = 0;
    }
  }
  return AssembleGroupedValues(field, begin, rows, matched, std::move(value_buf), mask);
}

arrow::Result<Batch> HashJoinOperator::AssembleGroupedValues(
    int field, int64_t begin, int64_t rows, int64_t matched,
    const std::shared_ptr<arrow::Buffer>& values, const std::shared_ptr<arrow::Buffer>& mask) {
  ARROW_ASSIGN_OR_RAISE(auto build,
                        LookupColumns(field, std::make_shared<arrow::Int64Array>(rows, values)));
  if (profile() != nullptr) {
    profile()->Add("grouped_lookup_rows", MetricUnit::kCount, matched);
  }
  ARROW_ASSIGN_OR_RAISE(auto probe, SliceBatch(batch_.data, begin, rows));
  return Batch{
      .data = Assemble(probe->columns(), build, rows),
      .selection = matched == rows ? nullptr : std::make_shared<arrow::BooleanArray>(rows, mask)};
}

// Keep the join schema for a lookup with only one output field from the build. The other
// fields are typed NULLs. Reuse their buffers across windows of this part.
arrow::Result<arrow::ArrayVector> HashJoinOperator::LookupColumns(
    int field, std::shared_ptr<arrow::Array> values) {
  const auto& schema = *table_->spec().schema();
  const auto rows = values->length();
  const auto width = Narrow<std::size_t>(schema.num_fields());
  lookup_placeholders_.resize(width);
  arrow::ArrayVector build;
  build.reserve(width);
  for (int c = 0; c < schema.num_fields(); ++c) {
    if (c == field) {
      build.push_back(std::move(values));
    } else {
      auto& unused = lookup_placeholders_[Narrow<std::size_t>(c)];
      if (!unused || unused->length() < rows) {
        ARROW_ASSIGN_OR_RAISE(unused,
                              arrow::MakeArrayOfNull(schema.field(c)->type(), rows, ctx_.pool));
      }
      if (unused->length() == rows) {
        build.push_back(unused);
      } else {
        ARROW_ASSIGN_OR_RAISE(auto slice, SliceColumn(*unused, 0, rows));
        build.push_back(std::move(slice));
      }
    }
  }
  return build;
}

arrow::Result<std::optional<Batch>> HashJoinOperator::TupleIdWindow(
    int field, int64_t begin, int64_t rows, const arrow::BooleanArray* selection) {
  ARROW_ASSIGN_OR_RAISE(auto key,
                        SliceColumn(*batch_.data->column(probe_keys_.front()), begin, rows));
  ARROW_ASSIGN_OR_RAISE(auto ids,
                        arrow::AllocateBuffer(rows * Narrow<int64_t>(sizeof(int32_t)), ctx_.pool));
  int64_t matched = 0;
  {
    const ProfileTimer find(profile(), "find");
    ARROW_ASSIGN_OR_RAISE(matched,
                          table_->DirectTupleIds(*key, selection, columns_->arrays.column(field),
                                                 ids->mutable_data_as<int32_t>(), ctx_.pool));
  }
  if (matched == 0) {
    return std::nullopt;
  }
  if (profile() != nullptr) {
    profile()->Add("set_id_rows", MetricUnit::kCount, matched);
    profile()->Add("window_rows", MetricUnit::kCount, rows);
    profile()->Add("window_matched", MetricUnit::kCount, matched);
  }
  // Only the ID is live. A zero-copy prefix fills the dead probe slots so the column
  // indices still work through a projection without copying or padding the probe.
  ARROW_ASSIGN_OR_RAISE(auto probe, SliceBatch(batch_.data, begin, matched));
  ARROW_ASSIGN_OR_RAISE(auto build, LookupColumns(field, std::make_shared<arrow::Int32Array>(
                                                             matched, std::move(ids))));
  return Batch{.data = Assemble(probe->columns(), build, matched), .selection = nullptr};
}

bool HashJoinOperator::CanUseDirectLookup() const {
  const auto& spec = table_->spec();
  if (kind_ != plan::JoinKind::kInner || build_side_ != plan::BuildSide::kRight ||
      !residual_.empty() || !table_->unique() || table_->layout() != JoinTable::Layout::kDirect ||
      spec.any_null_equal() || grouped_lookup_) {
    return false;
  }
  if (columns_->tuple_id_field) {
    return true;  // the part sink only observes the verified ID column
  }
  // A probe mask alone cannot replace a retained payload with NULLs.
  for (int c = 0; c < spec.schema()->num_fields(); ++c) {
    if (c != spec.keys().front().index && spec.retains(c)) {
      return false;
    }
  }
  return true;
}

arrow::Result<std::optional<Batch>> HashJoinOperator::NextDirectWindow() {
  const auto range = NextRange(batch_size_);
  if (!range) {
    return std::nullopt;
  }
  const auto [begin, rows] = *range;
  ARROW_ASSIGN_OR_RAISE(auto incoming, SelectionOf(begin, rows));
  if (!incoming) {
    return std::nullopt;
  }
  if (columns_->tuple_id_field) {
    return TupleIdWindow(*columns_->tuple_id_field, begin, rows, incoming->get());
  }
  ARROW_ASSIGN_OR_RAISE(auto probe, SliceBatch(batch_.data, begin, rows));
  ARROW_ASSIGN_OR_RAISE(auto mask, arrow::AllocateEmptyBitmap(rows, ctx_.pool));
  {
    const ProfileTimer find(profile(), "find");
    ARROW_RETURN_NOT_OK(table_->DirectMatches(*probe->column(probe_keys_.front()), incoming->get(),
                                              mask->mutable_data(), ctx_.pool));
  }
  const int64_t matched = arrow::internal::CountSetBits(mask->data(), 0, rows);
  if (matched == 0) {
    return std::nullopt;
  }
  std::shared_ptr<arrow::BooleanArray> selection;
  if (matched < rows) {
    selection = std::make_shared<arrow::BooleanArray>(rows, std::move(mask));
  }
  // Keeping a window saves copying the matches, but the next operator must still visit
  // the misses. Bound that extra work to one miss per match, including incoming holes.
  const bool compact = matched < rows - matched;
  if (compact) {
    const ProfileTimer gather(profile(), "gather");
    ARROW_ASSIGN_OR_RAISE(probe,
                          Materialize(Batch{.data = probe, .selection = selection}, ctx_.pool));
    selection.reset();
  }
  auto key = probe->column(probe_keys_.front());
  if (selection) {
    // The aligned probe key supplies every matching build key. Use the same bits for its
    // validity, rebasing the values buffer to the bitmap's zero offset for sliced inputs.
    const auto width = key->type()->byte_width();
    auto values = arrow::SliceBuffer(key->data()->buffers[1], key->offset() * width, rows * width);
    key = arrow::MakeArray(
        arrow::ArrayData::Make(key->type(), rows, {selection->values(), values}, rows - matched));
  }
  ARROW_ASSIGN_OR_RAISE(auto build,
                        LookupColumns(table_->spec().keys().front().index, std::move(key)));
  if (profile() != nullptr) {
    profile()->Add("window_rows", MetricUnit::kCount, rows);
    profile()->Add("window_matched", MetricUnit::kCount, matched);
    profile()->Add(compact ? "probe_compact_rows" : "probe_mask_rows", MetricUnit::kCount, matched);
    profile()->Add("reused_key_rows", MetricUnit::kCount, matched);
  }
  return Batch{.data = Assemble(probe->columns(), build, probe->num_rows()),
               .selection = std::move(selection)};
}

arrow::Result<std::optional<Batch>> HashJoinOperator::NextWindow() {
  const std::optional<std::pair<int64_t, int64_t>> range = NextRange(batch_size_);
  if (!range.has_value()) {
    return std::nullopt;
  }
  const auto [begin, rows] = *range;
  const std::span<const JoinMatches> matches = std::span<const JoinMatches>(matches_).subspan(
      static_cast<std::size_t>(begin), static_cast<std::size_t>(rows));
  const int64_t matched =
      std::ranges::count_if(matches, [](const JoinMatches& m) { return m.end > m.begin; });
  if (matched == 0) {
    return std::nullopt;
  }
  if (marks_ != nullptr) {
    for (const JoinMatches& match : matches) {
      if (match.end > match.begin) {
        marks_->Mark(match.begin);
      }
    }
  }
  if (profile() != nullptr) {
    profile()->Add("window_rows", MetricUnit::kCount, rows);
    // The rows of the window that matched, beside the rows it holds: together they say how much of
    // the gather the join keeps, which is what sent this path's build gather to CompactWindow.
    profile()->Add("window_matched", MetricUnit::kCount, matched);
  }
  if (grouped_mode_ == GroupedLookupMode::kWindow) {
    ANTB1_CHECK(grouped_lookup_.has_value());
    return GroupedWindow(*grouped_lookup_, begin, matches, matched);
  }
  const std::span<const JoinRowRef> table_rows = table_->rows();
  // Keep the probe's buffers when almost every row matches. In a chain of lookup joins, a few
  // misses would otherwise cause each join to copy every probe column into a new dense batch.
  constexpr int64_t kDenseWindowDivisor = 8;
  if (matched < rows &&
      (!keep_dense_probe_ || !residual_.empty() || rows - matched > rows / kDenseWindowDivisor)) {
    return CompactWindow(begin, matches, matched, table_rows);
  }
  ARROW_RETURN_NOT_OK(Fit(build_rows_, static_cast<std::size_t>(rows), memory_));
  const std::shared_ptr<arrow::RecordBatch> probe = batch_.data->Slice(begin, rows);
  if (matched < rows) {
    ARROW_ASSIGN_OR_RAISE(auto mask, arrow::AllocateEmptyBitmap(rows, ctx_.pool));
    for (std::size_t i = 0; i < matches.size(); ++i) {
      const auto& match = matches[i];
      build_rows_[i] = JoinRowRef{.chunk = kNoChunk, .row = 0};
      if (match.end > match.begin) {
        build_rows_[i] = table_rows[match.begin];
        arrow::bit_util::SetBit(mask->mutable_data(), Narrow<int64_t>(i));
      }
    }
    ARROW_ASSIGN_OR_RAISE(const arrow::ArrayVector build, GatherBuild<true>(rows));
    if (profile() != nullptr) {
      profile()->Add("masked_window_rows", MetricUnit::kCount, rows);
    }
    return Batch{.data = Assemble(probe->columns(), build, rows),
                 .selection = std::make_shared<arrow::BooleanArray>(rows, std::move(mask))};
  }
  // Every row matched. No selection or NULL build slots are needed.
  for (std::size_t i = 0; i < matches.size(); ++i) {
    build_rows_[i] = table_rows[matches[i].begin];
  }
  ARROW_ASSIGN_OR_RAISE(const arrow::ArrayVector build,
                        GatherBuild<false>(build_rows_, probe->columns()));
  return ApplyResiduals(Batch{.data = Assemble(probe->columns(), build, rows), .selection = {}});
}

arrow::Result<std::optional<Batch>> HashJoinOperator::NextPairs() {
  const int64_t length = batch_.data->num_rows();
  // Calls emit(probe row, match) for the pairs from (row_, taken_) on, at most batch_size_ of them;
  // the position after the last one.
  const auto walk = [&](const auto& emit) {
    int64_t row = row_;
    std::uint32_t taken = taken_;
    int64_t count = 0;
    while (row < length && count < batch_size_) {
      const JoinMatches& m = matches_[static_cast<std::size_t>(row)];
      const std::uint32_t remaining = m.end - m.begin - taken;
      const auto take =
          static_cast<std::uint32_t>(std::min<int64_t>(remaining, batch_size_ - count));
      for (std::uint32_t k = 0; k < take; ++k) {
        emit(row, m.begin + taken + k, count + k);
      }
      count += take;
      taken += take;
      if (taken == m.end - m.begin) {
        ++row;
        taken = 0;
      }
    }
    return std::tuple(row, taken, count);
  };
  const auto [row, taken, count] =
      walk([](int64_t /*probe_row*/, std::uint32_t /*match*/, int64_t /*at*/) {});
  if (count == 0) {
    batch_ = Batch{};
    return std::nullopt;
  }
  ARROW_RETURN_NOT_OK(Fit(probe_rows_, static_cast<std::size_t>(count), memory_));
  ARROW_RETURN_NOT_OK(Fit(build_rows_, static_cast<std::size_t>(count), memory_));
  const std::span<const JoinRowRef> table_rows = table_->rows();
  walk([&](int64_t probe_row, std::uint32_t match, int64_t at) {
    probe_rows_[static_cast<std::size_t>(at)] = Narrow<std::uint32_t>(probe_row);
    build_rows_[static_cast<std::size_t>(at)] = table_rows[match];
  });
  row_ = row;
  taken_ = taken;
  // Take repeats each probe row once per match, in the same order as build_rows_.
  ARROW_ASSIGN_OR_RAISE(const arrow::ArrayVector probe, TakeProbe(probe_rows_));
  ARROW_ASSIGN_OR_RAISE(const arrow::ArrayVector build, GatherBuild<false>(build_rows_, probe));
  return ApplyResiduals(Batch{.data = Assemble(probe, build, count), .selection = {}});
}

template <bool kWithNulls>
arrow::Result<arrow::ArrayVector> HashJoinOperator::GatherBuild(
    std::span<const JoinRowRef> refs,
    std::span<const std::shared_ptr<arrow::Array>> matched_probe) const {
  const auto rows = Narrow<int64_t>(refs.size());
  const ProfileTimer gather(profile(), "gather");
  const auto& spec = table_->spec();
  const arrow::Schema& schema = *spec.schema();
  // Make checks the two keys have the same Arrow type. For matched rows the aligned
  // probe already holds the exact integer values in output order, including duplicates.
  int reused_key = -1;
  if (!kWithNulls && !matched_probe.empty() && kind_ == plan::JoinKind::kInner &&
      residual_.empty() && spec.keys().size() == 1 && !spec.any_null_equal() &&
      arrow::is_integer(schema.field(spec.keys().front().index)->type()->id())) {
    reused_key = spec.keys().front().index;
    if (profile() != nullptr) {
      profile()->Add("reused_key_rows", MetricUnit::kCount, rows);
    }
  }
  arrow::ArrayVector columns;
  columns.reserve(static_cast<std::size_t>(schema.num_fields()));
  for (int c = 0; c < schema.num_fields(); ++c) {
    if (c == reused_key) {
      columns.push_back(matched_probe[Narrow<std::size_t>(probe_keys_.front())]);
      continue;
    }
    // As in the sink above: a dropped column is NULLs of its type, which is what nothing above the
    // join reading it means.
    if (!spec.retains(c)) {
      ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Array> null,
                            arrow::MakeArrayOfNull(schema.field(c)->type(), rows, ctx_.pool));
      columns.push_back(std::move(null));
      continue;
    }
    ARROW_ASSIGN_OR_RAISE(std::unique_ptr<arrow::ArrayBuilder> builder,
                          arrow::MakeBuilder(schema.field(c)->type(), ctx_.pool));
    ARROW_RETURN_NOT_OK(
        (GatherRows<kWithNulls, JoinRowRef>(columns_->arrays.column(c), refs, *builder)));
    ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Array> column, builder->Finish());
    columns.push_back(std::move(column));
  }
  return columns;
}

std::shared_ptr<arrow::RecordBatch> HashJoinOperator::Assemble(const arrow::ArrayVector& probe,
                                                               const arrow::ArrayVector& build,
                                                               int64_t rows) const {
  const bool build_left = build_side_ == plan::BuildSide::kLeft;
  arrow::ArrayVector columns = build_left ? build : probe;
  const arrow::ArrayVector& right = build_left ? probe : build;
  columns.insert(columns.end(), right.begin(), right.end());
  return arrow::RecordBatch::Make(schema_, rows, std::move(columns));
}

arrow::Result<std::optional<Batch>> HashJoinOperator::ApplyResiduals(Batch out) {
  if (residual_.empty()) {
    return out;
  }
  const ProfileTimer residual(profile(), "residual");
  ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::RecordBatch> rows, Materialize(out, ctx_.pool));
  if (profile() != nullptr) {  // the candidate pairs the residuals meet, on every inner path
    profile()->Add("pairs", MetricUnit::kCount, rows->num_rows());
  }
  arrow::compute::ExecContext kernels(ctx_.pool);
  for (const plan::ExprPtr& expr : residual_) {
    // Only the rows the residuals before passed: a later one never fails on a dropped row.
    ARROW_ASSIGN_OR_RAISE(std::shared_ptr<arrow::Array> values,
                          EvaluateExpr(*expr, *rows, ctx_.pool));
    const int64_t passing = static_cast<const arrow::BooleanArray&>(*values).true_count();
    if (passing == 0) {
      return std::nullopt;
    }
    if (passing < rows->num_rows()) {  // the filter drops NULL as it drops false
      ARROW_ASSIGN_OR_RAISE(const arrow::Datum kept,
                            arrow::compute::Filter(
                                rows, values, arrow::compute::FilterOptions::Defaults(), &kernels));
      rows = kept.record_batch();
    }
  }
  return Batch{.data = std::move(rows), .selection = {}};
}

void HashJoinOperator::End() {
  tail_rows_.Reset();
  ready_probes_.reset();
  Free(ready_batches_);
  ready_memory_.Release();
  done_ = true;
  batch_ = Batch{};
  Free(keys_);
  Free(matches_);
  grouped_mode_ = GroupedLookupMode::kOrdinary;
  early_quantity_mode_ = EarlyQuantityMode::kSample;
  Free(lookup_placeholders_);
  Free(probe_rows_);
  Free(build_rows_);
  Free(build_positions_);
  Free(last_);
  Free(passed_);
  Free(pair_rows_);
  Free(pair_builds_);
  Free(pair_slots_);
  memory_.Release();
  evaluated_ = false;
  row_passed_ = false;
  table_.reset();
  columns_.reset();
  values_.reset();
  marks_ = nullptr;  // the build's, which outlives this run only while it holds its table
  empty_.reset();
  if (prepares_) {
    build_->Release();
  }
}

arrow::Status HashJoinOperator::Close() {
  ready_probes_.reset();  // an early LIMIT can close with later probe batches still in flight
  arrow::Status status;
  if (input_opened_) {
    status = input_->Close();
    input_opened_ = false;
  }
  End();
  tailing_ = false;
  full_counts_emitted_ = false;
  opened_ = false;
  started_ = false;
  done_ = false;
  return status;
}

}  // namespace antb1::exec
