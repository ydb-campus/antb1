#include "part_operators.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/array/concatenate.h>
#include <arrow/compute/api_vector.h>
#include <arrow/compute/exec.h>
#include <arrow/stl_allocator.h>
#include <arrow/util/thread_pool.h>

#include "antb1/common/check.h"
#include "antb1/common/narrow.h"
#include "antb1/exec/operator.h"
#include "antb1/exec/profile.h"
#include "antb1/exec/sort.h"
#include "antb1/exec/table_scan.h"
#include "antb1/plan/logical_plan.h"

#include "aggregate_set.h"
#include "group_key_dictionary.h"
#include "hash_join.h"
#include "heavy_hitters.h"
#include "key_routing_hash.h"
#include "outer_groups.h"
#include "part_pruning.h"
#include "part_scheduler.h"
#include "partition_lanes.h"
#include "pool_vector.h"
#include "slice.h"
#include "tuple_id_bitmap.h"
#include "union_distinct.h"
#include "variance.h"
#include "work_splits.h"

namespace antb1::exec {

ExecContext PartContext(const ExecContext& ctx) {
  ExecContext part = ctx;
  part.executor = nullptr;
  part.threads = 1;
  part.knob_reads = nullptr;
  return part;
}

int64_t PartWindow(const ExecContext& ctx) {
  return ctx.executor == nullptr ? 1 : int64_t{2} * (ctx.threads < 1 ? 1 : ctx.threads);
}

int64_t MergeWindow(const ExecContext& ctx) {
  return ctx.executor == nullptr ? 1 : int64_t{4} * (ctx.threads < 1 ? 1 : ctx.threads);
}

arrow::Status RunPart(const PartPipeline& pipeline, int64_t part, ExecContext ctx,
                      const std::atomic<bool>& stop, PartReads& reads,
                      const std::function<arrow::Result<bool>(Batch)>& consume) {
  ARROW_ASSIGN_OR_RAISE(std::unique_ptr<Operator> op, pipeline(part));
  // Only this invocation's pipeline sees the borrowed journal. The task outlives the pipeline.
  ctx.knob_reads = &reads;
  arrow::Status status = op->Open(ctx);
  while (status.ok()) {
    if (stop) {
      status = arrow::Status::Cancelled("the query stopped reading parts");
      break;
    }
    arrow::Result<Batch> batch = op->Next();
    if (!batch.ok()) {
      status = batch.status();
      break;
    }
    if (batch->end()) {
      break;
    }
    if (batch->selected_rows() == 0) {
      continue;
    }
    arrow::Result<bool> more = consume(*std::move(batch));
    if (!more.ok()) {
      status = more.status();
    } else if (!*more) {
      break;
    }
  }
  arrow::Status closed = op->Close();
  ARROW_RETURN_NOT_OK(status);
  return closed;
}

// ---- PartUnionOperator ----

namespace {

// Sample selected rows across input batches. Bound speculative key state even if a part starts
// with many repeats and its remaining rows are unique.
constexpr int64_t kDistinctProbeRows = 256;
constexpr int64_t kDistinctSampleRows = 8192;
constexpr int64_t kMaxPartDistinctBytes = int64_t{8} * 1024 * 1024;

int64_t DistinctAllowance(const ExecContext& ctx, int64_t window) {
  const auto limit = ctx.budget == nullptr ? std::nullopt : ctx.budget->limit();
  if (!limit.has_value()) {
    return kMaxPartDistinctBytes;
  }
  const auto headroom = *limit - ctx.budget->bytes_allocated();
  return std::min(kMaxPartDistinctBytes, std::max<int64_t>(0, headroom) / window / 8);
}

// Stop exactly at the end of the selected sample, also for sparse masks.
int64_t DistinctChunkSize(const Batch& batch, int64_t start, int64_t remaining_sample) {
  const auto count = std::min(kDistinctSampleRows, batch.data->num_rows() - start);
  if (remaining_sample <= 0 || remaining_sample >= count) {
    return count;
  }
  if (batch.selection == nullptr) {
    return remaining_sample;
  }
  for (int64_t i = 0; i < count; ++i) {
    if (batch.selection->IsValid(start + i) && batch.selection->Value(start + i) &&
        --remaining_sample == 0) {
      return i + 1;
    }
  }
  return count;
}

// Mark first occurrences back in the original batch. Positions are in selected-row order,
// so an existing selection must map them back to physical rows.
void MarkDistinctRows(uint8_t* mask, int64_t start, const arrow::BooleanArray* selection,
                      const arrow::UInt32Array& positions) {
  if (selection == nullptr) {
    for (int64_t i = 0; i < positions.length(); ++i) {
      arrow::bit_util::SetBit(mask, start + positions.Value(i));
    }
    return;
  }
  int64_t next = 0;
  uint32_t selected = 0;
  for (int64_t i = 0; next < positions.length(); ++i) {
    if (selection->IsValid(i) && selection->Value(i)) {
      if (selected == positions.Value(next)) {
        arrow::bit_util::SetBit(mask, start + i);
        ++next;
      }
      ++selected;
    }
  }
}

// A positive width bounds the output of filtering the full physical batch. Only copy it when
// every column is a checked set key; the original batch may carry unread payload columns.
int64_t DistinctRowWidth(const arrow::Schema& schema, const std::vector<int>& columns) {
  if (columns.size() != Narrow<std::size_t>(schema.num_fields())) {
    return 0;
  }
  int64_t width = 0;
  for (int i = 0; i < schema.num_fields(); ++i) {
    const auto& type = *schema.field(i)->type();
    if ((type.id() != arrow::Type::BOOL && type.byte_width() <= 0) ||
        (columns[Narrow<std::size_t>(i)] != i && !std::ranges::contains(columns, i))) {
      return 0;
    }
    width += int64_t{1} + std::max(1, type.byte_width());  // validity plus value
  }
  return width;
}

// Release the raw buffers before the global set operation, when the worker can bound the
// output and the filter's temporary indices. The selection already represents the same rows.
int64_t CompactDistinctBatch(Batch& batch, int64_t kept, int64_t width, int64_t mask_bytes,
                             int64_t available, arrow::MemoryPool* pool) {
  const int64_t padding = ((int64_t{2} * batch.data->num_columns()) + 2) * 64;
  const int64_t free = available - mask_bytes - padding;
  if (width == 0 || free <= 0 || batch.data->num_rows() > free / 8) {
    return mask_bytes;
  }
  if (kept > (free - (8 * batch.data->num_rows())) / width) {
    return mask_bytes;
  }
  auto compact = KeyTableNoBadAlloc([&] { return Materialize(batch, pool); });
  if (!compact.ok()) {
    return mask_bytes;
  }
  batch = {.data = *std::move(compact), .selection = {}};
  return (kept * width) + padding;
}

// Drop unread payload before filtering. Keep the selection for the consumer when filtering
// exceeds this part's allowance, the pool refuses the allocation or a values buffer is absent.
arrow::Status ProjectDistinctBatch(Batch& batch, const std::vector<int>& columns,
                                   const std::shared_ptr<arrow::Schema>& schema, int64_t kept,
                                   int64_t width, int64_t& available, arrow::MemoryPool* pool) {
  arrow::ArrayVector keys;
  keys.reserve(columns.size());
  bool compact = batch.selection != nullptr && available > 0;
  for (const int column : columns) {
    if (column >= batch.data->num_columns() ||
        !batch.data->column(column)->type()->Equals(
            *schema->field(Narrow<int>(keys.size()))->type())) {
      return arrow::Status::Invalid("set key outside its part batch schema");
    }
    const auto& key = batch.data->column(column);
    compact = compact && !LacksValues(*key->data());
    keys.push_back(key);
  }
  batch.data = arrow::RecordBatch::Make(schema, batch.data->num_rows(), std::move(keys));
  if (compact) {
    available -= CompactDistinctBatch(batch, kept, width, 0, available, pool);
  }
  return arrow::Status::OK();
}

// Keep each original batch until the whole part qualifies. Return at most one result per
// original batch, preserving its first surviving rows in input order.
arrow::Result<int64_t> DeduplicatePart(std::vector<Batch>& batches, int64_t rows,
                                       const std::vector<int>& columns, const arrow::Schema& schema,
                                       const ExecContext& ctx, int64_t window,
                                       const std::atomic<bool>& stop, ProfileNode* profile) {
  const auto decide = [&](std::string_view reason, int64_t sampled = 0, int64_t removed = 0,
                          bool apply = false) -> int64_t {
    if (profile != nullptr && profile->choices() != nullptr) {
      int64_t minimum = 0;
      if (sampled == kDistinctProbeRows) {
        minimum = 1;
      } else if (sampled >= kDistinctSampleRows) {
        minimum = ((sampled - 1) / 8) + 1;
      }
      TraceChoice(profile, "runtime", "local_distinct",
                  apply ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected, reason,
                  {{"rows", rows},
                   {"probe_rows", kDistinctProbeRows},
                   {"sample_rows", kDistinctSampleRows},
                   {"examined", sampled},
                   {"removed", removed},
                   {"min_removed", minimum}});
    }
    return apply ? removed : 0;
  };
  if (rows <= kDistinctSampleRows) {
    return decide("short_part");
  }
  const auto allowance = DistinctAllowance(ctx, window);
  MemoryBudget scratch(allowance, ctx.pool);
  arrow::compute::ExecContext kernels(&scratch);
  std::unique_ptr<KeyTable> table;
  std::vector<Batch> reduced;
  const auto row_width = DistinctRowWidth(schema, columns);
  int64_t retained_bytes = 0;
  int64_t consumed = 0;
  for (const auto& batch : batches) {
    for (const int column : columns) {
      if (column < 0 || column >= batch.data->num_columns() || column >= schema.num_fields() ||
          !batch.data->column(column)->type()->Equals(*schema.field(column)->type()) ||
          LacksValues(*batch.data->column_data(column))) {
        return decide("unsupported_column",
                      consumed);  // Let the regular set operation handle the original columns.
      }
    }
    ARROW_ASSIGN_OR_RAISE(const auto keys, batch.data->SelectColumns(columns));
    std::shared_ptr<arrow::Buffer> mask;
    int64_t kept = 0;
    for (int64_t start = 0; start < keys->num_rows();) {
      if (stop.load() || (ctx.budget != nullptr && ctx.budget->under_pressure())) {
        return decide("cancelled_or_pressure", consumed);
      }
      const auto target = consumed < kDistinctProbeRows ? kDistinctProbeRows : kDistinctSampleRows;
      const auto count = DistinctChunkSize(batch, start, target - consumed);
      ARROW_ASSIGN_OR_RAISE(auto chunk, SliceBatch(keys, start, count));
      auto selection = batch.selection;
      if (selection != nullptr && count != keys->num_rows()) {
        ARROW_ASSIGN_OR_RAISE(const auto slice, SliceColumn(*selection, start, count));
        selection = std::static_pointer_cast<arrow::BooleanArray>(slice);
      }
      ARROW_ASSIGN_OR_RAISE(
          const auto selected,
          Materialize({.data = std::move(chunk), .selection = selection}, &scratch));
      const auto offset = start;
      start += count;
      if (selected->num_rows() == 0) {
        continue;
      }
      ARROW_ASSIGN_OR_RAISE(const auto ids,
                            ConsumeDistinctKeys(*selected, table, kernels, ctx.budget, profile));
      consumed += selected->num_rows();
      const auto removed = consumed - ids.after;
      // Stop on a completely unique short probe. A longer sample needs at least one eighth
      // duplicates to pay for the full pass.
      if ((consumed == kDistinctProbeRows && removed == 0) ||
          (consumed >= kDistinctSampleRows && removed <= (consumed - 1) / 8)) {
        return decide(consumed == kDistinctProbeRows ? "unique_probe" : "low_reduction", consumed,
                      removed);
      }
      if (ids.before == ids.after) {
        continue;
      }
      if (mask == nullptr) {
        const auto bytes = arrow::bit_util::BytesForBits(keys->num_rows());
        if (bytes > allowance - retained_bytes) {
          return decide("mask_budget", consumed, removed);
        }
        ARROW_ASSIGN_OR_RAISE(mask, arrow::AllocateEmptyBitmap(keys->num_rows(), ctx.pool));
        if (mask->capacity() > allowance - retained_bytes) {
          return decide("capacity", consumed, removed);
        }
      }
      ARROW_ASSIGN_OR_RAISE(const auto positions, FirstDistinctRows(ids, &scratch));
      MarkDistinctRows(mask->mutable_data(), offset, selection.get(), *positions);
      kept += positions->length();
    }
    if (kept == batch.selected_rows()) {
      reduced.push_back(batch);
    } else if (kept != 0) {
      Batch candidate{.data = batch.data,
                      .selection = std::make_shared<arrow::BooleanArray>(keys->num_rows(), mask)};
      const auto width = batch.data->num_columns() == schema.num_fields() ? row_width : 0;
      retained_bytes += CompactDistinctBatch(candidate, kept, width, mask->capacity(),
                                             allowance - retained_bytes, ctx.pool);
      reduced.push_back(std::move(candidate));
    }
  }
  if (ctx.budget != nullptr && ctx.budget->under_pressure()) {
    return decide("pressure", consumed);
  }
  batches.swap(reduced);
  return decide("deduplicate", consumed, consumed - table->num_groups(), true);
}

}  // namespace

PartUnionOperator::PartUnionOperator(PartPipeline pipeline, int64_t num_parts,
                                     std::shared_ptr<arrow::Schema> schema,
                                     std::optional<int64_t> row_cap,
                                     std::vector<int> distinct_columns)
    : pipeline_(std::make_shared<const PartPipeline>(std::move(pipeline))),
      num_parts_(num_parts),
      schema_(std::move(schema)),
      row_cap_(row_cap),
      distinct_columns_(std::move(distinct_columns)) {}

PartUnionOperator::~PartUnionOperator() = default;

bool PartUnionOperator::ProjectSetKeys() {
  if (distinct_columns_.empty() || row_cap_.has_value() || !input_keys_.empty()) {
    return false;
  }
  arrow::FieldVector fields;
  for (const int column : distinct_columns_) {
    if (column < 0 || column >= schema_->num_fields() ||
        schema_->field(column)->type()->byte_width() <= 0) {
      return false;
    }
    fields.push_back(schema_->field(column));
  }
  schema_ = arrow::schema(std::move(fields));
  input_keys_ = distinct_columns_;
  std::ranges::iota(distinct_columns_, 0);
  return true;
}

arrow::Status PartUnionOperator::Open(ExecContext& ctx) {
  ARROW_RETURN_NOT_OK(Close());
  int64_t tuple_domain = 0;
  if (tuple_dictionary_ != nullptr) {
    if (tuple_dictionary_->tuple_values.empty()) {
      return arrow::Status::Invalid("part tuple ID dictionary was not prepared");
    }
    tuple_domain = tuple_dictionary_->tuple_values.front().length();
  }
  // The set marks the speculative run before opening its inputs. Keep the original
  // selections on a memory retry, even though its part pipelines can still run in parallel.
  const bool can_compact =
      !input_keys_.empty() && ctx.executor != nullptr && ctx.threads > 1 &&
      (ctx.budget == nullptr || (ctx.partitioned_set_used != nullptr &&
                                 ctx.partitioned_set_used->load(std::memory_order_relaxed)));
  const auto width = can_compact ? DistinctRowWidth(*schema_, distinct_columns_) : 0;
  auto task = [pipeline = pipeline_, part_ctx = PartContext(ctx), cap = row_cap_,
               input_keys = input_keys_, width, columns = distinct_columns_, schema = schema_,
               window = PartWindow(ctx), profile = profile(), tuple_column = tuple_column_,
               tuple_domain](int64_t part, const std::atomic<bool>& stop,
                             PartReads& reads) -> arrow::Result<PartBatches> {
    const ProfileTimer part_time(profile, "part_time");
    PartBatches result;
    if (tuple_column >= 0) {
      TupleIdBitmap seen(part_ctx.pool);
      ARROW_RETURN_NOT_OK(seen.Reset(tuple_domain));
      arrow::Int32Builder order(part_ctx.pool);
      ARROW_RETURN_NOT_OK(RunPart(*pipeline, part, part_ctx, stop, reads,
                                  [&](const Batch& batch) -> arrow::Result<bool> {
                                    ARROW_RETURN_NOT_OK(seen.Add(batch, tuple_column, &order));
                                    return true;
                                  }));
      if (order.length() != 0) {
        ARROW_ASSIGN_OR_RAISE(auto ids, order.Finish());
        const auto length = ids->length();
        result.batches.push_back(
            {.data = arrow::RecordBatch::Make(schema, length, {std::move(ids)})});
      }
      return result;
    }
    int64_t rows = 0;
    if (cap.has_value() && *cap <= 0) {
      return result;
    }
    int64_t available = width == 0 ? 0 : DistinctAllowance(part_ctx, window);
    ARROW_RETURN_NOT_OK(
        RunPart(*pipeline, part, part_ctx, stop, reads, [&](Batch batch) -> arrow::Result<bool> {
          const auto kept = batch.selected_rows();
          rows += kept;
          if (!input_keys.empty()) {
            ARROW_RETURN_NOT_OK(ProjectDistinctBatch(batch, input_keys, schema, kept, width,
                                                     available, part_ctx.pool));
          }
          result.batches.push_back(std::move(batch));
          return !cap.has_value() || rows < *cap;
        }));
    if (!columns.empty() && !cap.has_value() && rows > 0) {
      const auto removed = KeyTableNoBadAlloc([&] {
        return DeduplicatePart(result.batches, rows, columns, *schema, part_ctx, window, stop,
                               profile);
      });
      if (!removed.ok()) {
        TraceChoice(profile, "runtime", "local_distinct", plan::TraceOutcome::kRejected,
                    removed.status().IsOutOfMemory() ? "budget" : "failed", {{"rows", rows}});
      }
      result.distinct_rows_removed = removed.ValueOr(0);
    }
    return result;
  };
  scheduler_ = std::make_unique<PartScheduler<PartBatches>>(
      num_parts_, std::move(task), ctx.executor, PartWindow(ctx), ctx.budget, ctx.knob_reads);
  scheduler_->set_profile(profile());
  return arrow::Status::OK();
}

arrow::Result<Batch> PartUnionOperator::Next() {
  if (scheduler_ == nullptr) {
    return arrow::Status::Invalid("part union: Next() before Open()");
  }
  while (true) {
    if (current_.has_value() && next_ < current_->batches.size()) {
      return std::move(current_->batches[next_++]);  // released as it is handed on
    }
    current_.reset();
    next_ = 0;
    if (scheduler_->done()) {
      if (!ended_) {
        ended_ = true;
        PartsDone();
      }
      return Batch{};
    }
    arrow::Result<PartBatches> part = [&] {
      const ProfileTimer wait(profile(), "wait");
      return scheduler_->Next();
    }();
    if (!part.ok()) {
      ended_ = true;  // a failed run: its parts are not done
      return part.status();
    }
    current_ = *std::move(part);
    // A memory retry can discard completed lookahead parts. Count each accepted part once.
    if (auto* node = profile(); node != nullptr && current_->distinct_rows_removed.has_value()) {
      const auto saved = *current_->distinct_rows_removed;
      node->Add("local_distinct_rows_removed", MetricUnit::kCount, saved);
      node->Add("local_distinct_parts_bypassed", MetricUnit::kCount, saved == 0 ? 1 : 0);
    }
  }
}

arrow::Status PartUnionOperator::Close() {
  scheduler_.reset();  // stops the parts still running and waits for them
  current_.reset();
  next_ = 0;
  ended_ = false;
  return arrow::Status::OK();
}

// ---- PartAggregateOperator ----

PartAggregateOperator::PartAggregateOperator(PartPipeline pipeline, int64_t num_parts,
                                             int input_width,
                                             std::vector<plan::AggregateCall> aggregates)
    : pipeline_(std::make_shared<const PartPipeline>(std::move(pipeline))),
      num_parts_(num_parts),
      input_width_(input_width),
      aggregates_(std::make_shared<const std::vector<plan::AggregateCall>>(std::move(aggregates))),
      schema_(AggregateSet::ResultSchema(*aggregates_)) {}

PartAggregateOperator::~PartAggregateOperator() = default;

arrow::Status PartAggregateOperator::Open(ExecContext& ctx) {
  ARROW_RETURN_NOT_OK(Close());
  pool_ = ctx.pool;
  done_ = false;
  auto task = [pipeline = pipeline_, part_ctx = PartContext(ctx), aggregates = aggregates_,
               width = input_width_,
               profile = profile()](int64_t part, const std::atomic<bool>& stop,
                                    PartReads& reads) -> arrow::Result<PartStates> {
    const ProfileTimer part_time(profile, "part_time");
    ARROW_ASSIGN_OR_RAISE(AggregateSet states,
                          AggregateSet::Make(*aggregates, width, part_ctx.pool));
    auto shared = std::make_shared<AggregateSet>(std::move(states));
    ARROW_RETURN_NOT_OK(RunPart(*pipeline, part, part_ctx, stop, reads,
                                [&](const Batch& batch) -> arrow::Result<bool> {
                                  ARROW_RETURN_NOT_OK(shared->Consume(batch));
                                  return true;
                                }));
    return shared;
  };
  scheduler_ = std::make_unique<PartScheduler<PartStates>>(
      num_parts_, std::move(task), ctx.executor, MergeWindow(ctx), ctx.budget, ctx.knob_reads);
  scheduler_->set_profile(profile());
  return arrow::Status::OK();
}

arrow::Result<Batch> PartAggregateOperator::Next() {
  if (done_) {
    return Batch{};
  }
  if (scheduler_ == nullptr) {
    return arrow::Status::Invalid("part aggregate: Next() before Open()");
  }
  ARROW_ASSIGN_OR_RAISE(AggregateSet total, AggregateSet::Make(*aggregates_, input_width_, pool_));
  while (!scheduler_->done()) {
    PartStates part;
    {
      const ProfileTimer wait(profile(), "wait");
      ARROW_ASSIGN_OR_RAISE(part, scheduler_->Next());
    }
    const ProfileTimer merge(profile(), "merge");
    ARROW_RETURN_NOT_OK(total.Merge(*part));
  }
  done_ = true;
  PartsDone();
  ARROW_ASSIGN_OR_RAISE(auto row, total.Finalize(schema_, pool_));
  return Batch{.data = std::move(row), .selection = {}};
}

arrow::Status PartAggregateOperator::Close() {
  scheduler_.reset();
  done_ = true;
  return arrow::Status::OK();
}

namespace {

// Whether a part's rows may go straight to the partitions (unaggregated) when its own table does
// not reduce them: with keys, and without a DOUBLE SUM or AVG, whose rounding follows the parts
// (docs/adr/0013-parallel-execution.md), a HUGEINT one or one of a DECIMAL beyond 18 digits, or a
// variance aggregate, whose DOUBLE moments follow the parts too (ADR 0037's AG2).
bool MayRouteRows(const std::vector<plan::BoundColumn>& keys,
                  const std::vector<plan::AggregateCall>& calls) {
  return !keys.empty() && std::ranges::none_of(calls, [](const plan::AggregateCall& call) {
    if (IsVarianceKind(call.kind)) {
      return true;
    }
    // These sums check for a 128-bit overflow at every addition, so the grouping of the additions
    // decides whether a query fails (values of at most 18 digits cannot reach it).
    if ((call.kind != plan::AggKind::kSum && call.kind != plan::AggKind::kAvg) ||
        !call.arg.has_value()) {
      return false;
    }
    const plan::LogicalType type = call.arg->type;
    return type == plan::LogicalType::kDouble || type == plan::LogicalType::kHugeInt ||
           (type == plan::LogicalType::kDecimal && type.width() > 18);
  });
}

// Judge reduction over a full sample. A part's first few thousand rows can look more distinct
// than the part, even when it eventually reduces by a factor of four.
constexpr int64_t kRouteDecisionRows = int64_t{64} * 1024;
constexpr int64_t kRouteReduction = 4;

// Whether a part's table has to keep its groups' first-seen key values, rather than let the merge
// take them from the normalized keys it hands over anyway (GroupTable::AddUniqueGroups): only for
// a DOUBLE key, the one type whose normalized value is not the value to output (-0.0 groups with
// 0.0, every NaN with every other). A part that keeps them copies every new group's keys out of
// every batch and holds them until it is merged, which for a VARCHAR key is the bytes of the key
// twice over -- the grouper has them too.
bool PartKeepsFirstKeys(const std::vector<plan::BoundColumn>& keys) {
  return std::ranges::any_of(
      keys, [](const plan::BoundColumn& key) { return key.type == plan::LogicalType::kDouble; });
}

// Keep hashing, state arithmetic, and sizing identical in the all-local layouts.
constexpr KeyTableOptions kLocalFixedKeys{.kind = KeyTableKind::kFixed, .estimate = false};

arrow::Result<std::unique_ptr<GroupTable>> MakePartTable(
    const std::vector<plan::BoundColumn>& keys, const std::vector<plan::AggregateCall>& calls,
    int width, arrow::MemoryPool* pool, MemoryBudget* budget, bool first_keys,
    LocalGroupLayout layout, ProfileNode* profile, bool first_seen_order = false) {
  if (layout == LocalGroupLayout::kAdaptive) {
    return GroupTable::Make(keys, calls, width, pool, budget, first_keys, GroupTable::kPartitions,
                            {.estimate = false, .first_seen_order = first_seen_order},
                            GroupTableMode::kSeparate, profile);
  }
  return GroupTable::MakeLocal(keys, calls, width, pool, budget, first_keys,
                               GroupTable::kPartitions, kLocalFixedKeys);
}

// The scheduler may discard finished parts and replay them after an earlier allocation fails.
// Count rows, groups and layouts when Next() hands the accepted result to its consumer.
void RecordLocalCounts(ProfileNode& profile, const PartGroups& part) {
  profile.Add("local_rows", MetricUnit::kCount, part.local_rows);
  const auto groups = part.partitioned ? part.partitioned->num_groups() : part.table->num_groups();
  profile.Add("local_groups", MetricUnit::kCount, Narrow<int64_t>(groups));
}

void RecordGroupCounts(ProfileNode& profile, const PartGroups& part, LocalGroupLayout layout,
                       int64_t routed_parts = 1) {
  RecordLocalCounts(profile, part);
  if (part.raw_rows > 0) {
    profile.Add("raw_parts", MetricUnit::kCount, routed_parts);
    profile.Add("raw_rows", MetricUnit::kCount, part.raw_rows);
  }
  if (layout != LocalGroupLayout::kAdaptive) {
    profile.Add(part.partitioned ? "partitioned_local_parts" : "single_local_parts",
                MetricUnit::kCount, 1);
  }
  if (layout == LocalGroupLayout::kCardinality) {
    profile.Add("hybrid_local_parts", MetricUnit::kCount, 1);
    if (part.promoted_groups > 0) {
      profile.Add("promoted_local_parts", MetricUnit::kCount, 1);
      profile.Add("promoted_groups", MetricUnit::kCount, part.promoted_groups);
    }
  }
}

// A task reads adjacent parts in order. Exact sums of narrow inputs can move partial-sum
// boundaries without changing rounding or the range of any checked subtotal.
constexpr int64_t kGroupPartsPerTask = 32;
constexpr int64_t kCompositeStringPartsPerTask = 16;
constexpr int64_t kMinGroupSampleParts = 4;
constexpr int64_t kGroupSampleRows = 4096;

// Use fixed part boundaries for routing: Arrow can number new groups differently
// when the same keys arrive in different batches.
constexpr int64_t kRoutingSampleParts = 16;
constexpr int64_t kRoutedPartsPerTask = 2;
constexpr int64_t kRoutingCheckInterval = 32;

bool ReducesGroups(int64_t remaining, int64_t original) {
  return original > 0 && Int128{4} * remaining <= Int128{3} * original;
}

bool CanGroupMultipleParts(const std::vector<plan::AggregateCall>& aggregates, bool allow_counts) {
  return !aggregates.empty() && std::ranges::all_of(aggregates, [allow_counts](const auto& call) {
    if (allow_counts &&
        (call.kind == plan::AggKind::kCountStar || call.kind == plan::AggKind::kCount)) {
      return true;
    }
    if (call.kind != plan::AggKind::kSum || !call.arg) {
      return false;
    }
    const auto type = call.arg->type;
    return (plan::IsInteger(type) && type != plan::LogicalType::kHugeInt) ||
           (type == plan::LogicalType::kDecimal &&
            type.width() <= plan::LogicalType::kMaxNarrowDecimalWidth);
  });
}

// In a grouped full join, many deferred rows suggest that distinct keys will keep arriving.
// Sample the first eighth of accepted parts, including empty ones, to bound the projection at 8x.
class DistinctMergeSample {
 public:
  explicit DistinctMergeSample(int64_t parts) : count_(parts > 1 ? 1 + ((parts - 1) / 8) : 0) {}

  [[nodiscard]] int64_t count() const { return count_; }

  // Only the last sampled part carries an allowance into the ordered merge lanes.
  int64_t Observe(int64_t index, const PartGroups& part, const MemoryBudget* budget) {
    if (index >= count_) {
      return 0;
    }
    local_ += part.local_rows;
    deferred_ += part.raw_rows;
    if (index + 1 != count_ || deferred_ == 0 || deferred_ < local_) {
      return 0;
    }
    const auto limit = budget == nullptr ? std::nullopt : budget->limit();
    if (!limit) {
      return std::numeric_limits<int64_t>::max();
    }
    // Divide the space below the pressure threshold once, before the lanes can race for it.
    const auto available = (*limit / 2) - budget->bytes_allocated();
    return std::max<int64_t>(0, available) / Narrow<int64_t>(GroupTable::kPartitions);
  }

 private:
  int64_t count_;
  Int128 local_ = 0;
  Int128 deferred_ = 0;
};

// Scan and merge share the executor. Start with one scan per worker; retain a short lookahead
// when the destinations receive many raw rows and local grouping removes few duplicates.
class GroupScanWindow {
 public:
  [[nodiscard]] bool narrow() const { return narrow_; }

  void Observe(int64_t index, int64_t local_rows, std::uint32_t local_groups, int64_t raw_rows) {
    constexpr int64_t kSampleParts = 8;
    local_rows_ += local_rows;
    local_groups_ += local_groups;
    raw_rows_ += raw_rows;
    if (index != 0 && (index + 1) % kSampleParts != 0) {
      return;
    }
    const bool qualifies =
        raw_rows_ > 0 && raw_rows_ >= local_rows_ && 4 * local_groups_ >= 3 * local_rows_;
    if (index == 0) {
      narrow_ = qualifies;  // widen early; this part still contributes to the first full sample
      return;
    }
    // A wide window narrows after two consecutive qualifying samples. A narrow window widens
    // immediately if a full sample stops qualifying.
    narrow_ = qualifies && (narrow_ || previous_qualified_);
    previous_qualified_ = qualifies;
    local_rows_ = 0;
    local_groups_ = 0;
    raw_rows_ = 0;
  }

 private:
  bool narrow_ = true;
  bool previous_qualified_ = false;
  Int128 local_rows_ = 0;
  Int128 local_groups_ = 0;
  Int128 raw_rows_ = 0;
};

}  // namespace

// ---- PartGrouper ----

arrow::Result<PartGrouper> PartGrouper::Make(const std::vector<plan::BoundColumn>& keys,
                                             const std::vector<plan::AggregateCall>& aggregates,
                                             int input_width, const ExecContext& part_ctx,
                                             LocalGroupLayout layout, const RoutedSums* routed_sums,
                                             ProfileNode* profile, bool first_seen_order) {
  PartGrouper grouper;
  grouper.layout_ = layout;
  grouper.pool_ = part_ctx.pool;
  grouper.routed_sums_ = routed_sums;
  if (layout != LocalGroupLayout::kAdaptive) {
    ARROW_ASSIGN_OR_RAISE(
        grouper.groups_, KeyTableNoBadAlloc([&] -> arrow::Result<std::shared_ptr<PartGroups>> {
          return std::allocate_shared<PartGroups>(arrow::stl::allocator<PartGroups>(part_ctx.pool));
        }));
    if (layout == LocalGroupLayout::kCardinality) {
      ARROW_ASSIGN_OR_RAISE(grouper.cardinality_,
                            CardinalityLocalGroups::Make(
                                keys, aggregates, input_width, part_ctx.pool, part_ctx.budget,
                                PartKeepsFirstKeys(keys), GroupTable::kPartitions, kLocalFixedKeys,
                                kLocalPromotionGroups));
    } else if (layout == LocalGroupLayout::kPartitioned) {
      ARROW_ASSIGN_OR_RAISE(
          grouper.groups_->partitioned,
          PartitionedGroupTables::Make(keys, aggregates, input_width, part_ctx.pool,
                                       part_ctx.budget, PartKeepsFirstKeys(keys),
                                       GroupTable::kPartitions, kLocalFixedKeys));
    } else {
      ARROW_ASSIGN_OR_RAISE(
          grouper.groups_->table,
          MakePartTable(keys, aggregates, input_width, part_ctx.pool, part_ctx.budget,
                        PartKeepsFirstKeys(keys), layout, profile));
    }
    return grouper;
  }
  grouper.groups_ = std::make_shared<PartGroups>();
  ARROW_ASSIGN_OR_RAISE(
      grouper.groups_->table,
      GroupTable::Make(keys, aggregates, input_width, part_ctx.pool, part_ctx.budget,
                       PartKeepsFirstKeys(keys), GroupTable::kPartitions,
                       {.first_seen_order = first_seen_order}, GroupTableMode::kSeparate, profile));
  grouper.decide_after_ = std::min<int64_t>(kRouteDecisionRows, part_ctx.batch_size);
  grouper.decided_ = !MayRouteRows(keys, aggregates);
  if (profile != nullptr && profile->choices() != nullptr) {
    const std::string_view blocked = keys.empty() ? "no_keys" : "order_sensitive_aggregate";
    TraceChoice(profile, "runtime", "raw_groups",
                grouper.decided_ ? plan::TraceOutcome::kRejected : plan::TraceOutcome::kApplied,
                grouper.decided_ ? blocked : "sample_allowed",
                {{"keys", keys.size()},
                 {"calls", aggregates.size()},
                 {"sample_rows", grouper.decide_after_}});
  }
  return grouper;
}

void PartGrouper::DecideRouting(bool route) {
  ANTB1_CHECK(!(route && decided_));
  decided_ = true;
  route_ = route;
  if (route) {
    groups_->rows.resize(groups_->table->routing_count());
  }
}

arrow::Status PartGrouper::Add(const Batch& batch, ProfileNode* profile) {
  if (layout_ == LocalGroupLayout::kAdaptive) {
    ARROW_ASSIGN_OR_RAISE(const auto rows, Materialize(batch, pool_));
    return Add(*rows, profile);
  }
  return AddLocal(*batch.data, batch.selection.get(), profile);
}

arrow::Status PartGrouper::AddLocal(const arrow::RecordBatch& rows,
                                    const arrow::BooleanArray* selection, ProfileNode* profile) {
  const ProfileTimer timer(profile, "local_update");
  auto* dispatch = profile != nullptr ? &dispatch_elapsed_ : nullptr;
  if (cardinality_) {
    ARROW_RETURN_NOT_OK(cardinality_->Consume(
        rows, selection, dispatch, profile != nullptr ? &promotion_elapsed_ : nullptr, profile));
  } else if (groups_->partitioned) {
    return groups_->partitioned->Consume(rows, selection, dispatch);
  } else {
    ARROW_RETURN_NOT_OK(groups_->table->ConsumeSelected(rows, selection));
  }
  if (profile != nullptr) {
    groups_->local_rows += selection != nullptr ? selection->true_count() : rows.num_rows();
  }
  return arrow::Status::OK();
}

arrow::Status PartGrouper::AddRollup(const arrow::RecordBatch& rows, ProfileNode* profile) {
  // Only split a large first batch that fills the sample. Filtered fragments keep accumulating
  // in Add, and aggregates excluded by MayRouteRows are already decided.
  if (decided_ || groups_->local_rows != 0 || rows.num_rows() != decide_after_ ||
      decide_after_ < kRouteDecisionRows / 2) {
    return Add(rows, profile);
  }
  // At one third of the batch this catches prefixes with over 75% distinct keys. Compare
  // against the FULL batch: even if every remaining row repeats, the group count cannot fall.
  const int64_t prefix = decide_after_ / 3;
  ARROW_RETURN_NOT_OK(Add(*rows.Slice(0, prefix), profile));
  if (int64_t{local_group_count()} * kRouteReduction > decide_after_) {
    DecideRouting(true);
    TraceChoice(profile, "runtime", "raw_groups", plan::TraceOutcome::kApplied, "rollup_prefix",
                {{"rows", prefix},
                 {"groups", local_group_count()},
                 {"sample_rows", decide_after_},
                 {"ratio", kRouteReduction}});
  }
  return Add(*rows.Slice(prefix), profile);
}

arrow::Status PartGrouper::Add(const arrow::RecordBatch& rows, ProfileNode* profile) {
  if (layout_ != LocalGroupLayout::kAdaptive) {
    return AddLocal(rows, nullptr, profile);
  }
  GroupTable& table = *groups_->table;
  if (route_) {
    // Routed rows are Arrow buffers of the query's pool: the budget counts them.
    const ProfileTimer routing(profile, "routed_path");
    ARROW_ASSIGN_OR_RAISE(auto split, table.RouteRows(rows));
    for (std::size_t p = 0; p < split.size(); ++p) {
      if (split[p]->num_rows() > 0) {
        groups_->rows[p].push_back(std::move(split[p]));
      }
    }
    groups_->raw_rows += rows.num_rows();
    return arrow::Status::OK();
  }
  {
    const ProfileTimer local(profile, "local_path");
    ARROW_RETURN_NOT_OK(routed_sums_ == nullptr ? table.Consume(rows)
                                                : table.ConsumeRouted(rows, *routed_sums_));
  }
  groups_->local_rows += rows.num_rows();
  // A part that reduces less than 4 to 1 would insert most of its groups twice (its table, then the
  // partition's), which costs more than inserting its rows once in the partitions. The decision
  // waits for enough rows (a selective filter can leave a batch a few rows, which never reduce),
  // and is made once, from the part's data alone.
  if (!decided_ && groups_->local_rows >= decide_after_) {
    DecideRouting(int64_t{table.num_groups()} * kRouteReduction > groups_->local_rows);
    TraceChoice(profile, "runtime", "raw_groups",
                route_ ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected,
                route_ ? "low_reduction" : "local_reduction",
                {{"rows", groups_->local_rows},
                 {"groups", table.num_groups()},
                 {"sample_rows", decide_after_},
                 {"ratio", kRouteReduction}});
  }
  return arrow::Status::OK();
}

arrow::Result<std::shared_ptr<PartGroups>> PartGrouper::Finish(ProfileNode* profile) {
  {
    const ProfileTimer partitioning(
        profile, layout_ == LocalGroupLayout::kAdaptive ? "local_path" : "local_handoff");
    if (cardinality_) {
      ARROW_RETURN_NOT_OK(cardinality_->Finish(groups_->table, groups_->partitioned, profile));
    } else if (groups_->partitioned) {
      ARROW_RETURN_NOT_OK(groups_->partitioned->Finish());
      groups_->raw_rows = groups_->partitioned->deferred_rows();
      groups_->local_rows = groups_->partitioned->local_rows();
    } else {
      ARROW_RETURN_NOT_OK(groups_->table->Partition());
    }
  }
  if (profile != nullptr) {
    if (cardinality_ && cardinality_->promoted()) {
      groups_->promoted_groups = cardinality_->promoted_groups();
      profile->Add("local_promotion", MetricUnit::kNanos, promotion_elapsed_.count());
    }
    if (groups_->partitioned) {
      profile->Add("local_hash_dispatch", MetricUnit::kNanos, dispatch_elapsed_.count());
    }
  }
  return std::move(groups_);
}

namespace {

// A filtered part can end before the per-part sample fills. Amortize each split
// and the lane updates across a pair, retaining at most eight input batches.
// The scheduler can replay this task one part at a time before any lane sees it.
arrow::Result<int64_t> RouteShortParts(PartGrouper& grouper, const PartPipeline& pipeline,
                                       const ExecContext& ctx, int64_t begin, int64_t end,
                                       const std::atomic<bool>& stop, PartReads& reads,
                                       ProfileNode* profile) {
  grouper.DecideRouting(true);
  arrow::RecordBatchVector pending;
  int64_t rows = 0;
  const auto flush = [&] -> arrow::Status {
    if (pending.size() == 1) {
      ARROW_RETURN_NOT_OK(grouper.Add(*pending.front(), profile));
    } else if (!pending.empty()) {
      ARROW_ASSIGN_OR_RAISE(auto combined, arrow::ConcatenateRecordBatches(pending, ctx.pool));
      ARROW_RETURN_NOT_OK(grouper.Add(*combined, profile));
    }
    rows = 0;
    pending.clear();
    return arrow::Status::OK();
  };
  int64_t nonempty = 0;
  for (int64_t part = begin; part < end; ++part) {
    bool found = false;
    ARROW_RETURN_NOT_OK(
        RunPart(pipeline, part, ctx, stop, reads, [&](const Batch& batch) -> arrow::Result<bool> {
          // Variable-width offsets can overflow across batches. A fixed-width all-NULL
          // array may omit its values buffer, which concatenation needs for every row.
          for (const auto& column : batch.data->columns()) {
            if (!arrow::is_fixed_width(column->type_id()) || LacksValues(*column->data())) {
              return arrow::Status::CapacityError("group routing needs fixed-width values buffers");
            }
          }
          found = true;
          ARROW_ASSIGN_OR_RAISE(auto data, Materialize(batch, ctx.pool));
          if (data->num_rows() > kRouteDecisionRows - rows) {
            ARROW_RETURN_NOT_OK(flush());
          }
          rows += data->num_rows();
          pending.push_back(std::move(data));
          if (rows >= kRouteDecisionRows || pending.size() == 8) {
            ARROW_RETURN_NOT_OK(flush());
          }
          return true;
        }));
    nonempty += found ? 1 : 0;
  }
  ARROW_RETURN_NOT_OK(flush());
  return nonempty;
}

// Every lookup match belongs to exactly one reader. Keep the original row order within
// each part, including duplicate matches to a fact row.
arrow::Status AddPartition(PartGrouper& grouper, const PredicateEvaluator& predicate,
                           const Batch& batch, arrow::MemoryPool* pool, ProfileNode* profile) {
  const auto& rows = batch.data;
  ARROW_ASSIGN_OR_RAISE(auto selected, predicate.Evaluate(*rows, pool, /*kleene=*/false));
  if (batch.selection != nullptr) {
    // Unmatched lookup slots contain zero, which can itself be a reader's key.
    arrow::compute::ExecContext kernels(pool);
    ARROW_ASSIGN_OR_RAISE(
        selected, arrow::compute::CallFunction("and", {batch.selection, selected}, &kernels));
  }
  auto mask = std::static_pointer_cast<arrow::BooleanArray>(selected.make_array());
  const int64_t count = mask->true_count();
  if (count == 0) {
    return arrow::Status::OK();
  }
  if (count == rows->num_rows()) {
    return grouper.Add(*rows, profile);
  }
  return grouper.Add(Batch{.data = rows, .selection = std::move(mask)}, profile);
}

}  // namespace

// ---- PartGroupAggregateOperator ----

PartGroupAggregateOperator::PartGroupAggregateOperator(
    PartPipeline pipeline, int64_t num_parts, int input_width, std::vector<plan::BoundColumn> keys,
    std::vector<plan::AggregateCall> aggregates, std::shared_ptr<arrow::Schema> schema,
    std::optional<PartitionTopN> top_n, LocalGroupLayout layout)
    : pipeline_(std::make_shared<const PartPipeline>(std::move(pipeline))),
      num_parts_(num_parts),
      input_width_(input_width),
      keys_(std::move(keys)),
      aggregates_(std::move(aggregates)),
      schema_(std::move(schema)),
      top_n_(std::move(top_n)),
      requested_layout_(layout) {}

PartGroupAggregateOperator::~PartGroupAggregateOperator() = default;

const BatchPartition* PartGroupAggregateOperator::RequestPartitioning(int column,
                                                                      PartitionRequest request) {
  if (column < 0 || std::cmp_greater_equal(column, keys_.size()) ||
      requested_layout_ != LocalGroupLayout::kAdaptive || top_n_ || !domain_predicates_.empty()) {
    return nullptr;
  }
  const auto key = static_cast<std::size_t>(column);
  if (routing_key_ != key && (routing_key_.has_value() || request == PartitionRequest::kExisting)) {
    return nullptr;
  }
  routing_key_ = key;
  return &partition_;
}

arrow::Status PartGroupAggregateOperator::Open(ExecContext& ctx) {
  ARROW_RETURN_NOT_OK(Close());
  knob_reads_ = ctx.knob_reads;
  layout_ = LocalGroupLayout::kAdaptive;
  if (num_parts_ > 0 && requested_layout_ != LocalGroupLayout::kAdaptive && !top_n_ &&
      !keys_.empty()) {
    ARROW_ASSIGN_OR_RAISE(const auto probe, KeyTableNoBadAlloc([&] {
                            return GroupTable::Make(keys_, aggregates_, input_width_, ctx.pool,
                                                    ctx.budget, false, GroupTable::kPartitions,
                                                    kLocalFixedKeys, GroupTableMode::kBatch);
                          }));
    if (probe->supports_local_dispatch()) {
      layout_ = requested_layout_;
    }
  }
  if (top_n_.has_value() && !comparator_.has_value()) {
    ARROW_ASSIGN_OR_RAISE(comparator_, RowComparator::Make(schema_, top_n_->keys));
  }
  pool_ = ctx.pool;
  budget_ = ctx.budget;
  executor_ = ctx.executor;
  window_ = MergeWindow(ctx);
  threads_ = ctx.executor == nullptr ? 1 : static_cast<std::size_t>(std::max(ctx.threads, 1));
  merged_ = false;
  opened_ = true;
  if ((allow_ordered_sum_ || group_build_) && ctx.multi_part_grouping_used != nullptr &&
      layout_ == LocalGroupLayout::kAdaptive && !top_n_ && !routing_key_ && !routed_sums_ &&
      domain_predicates_.empty() && handoff_ == nullptr) {
    speculative_ctx_ = ctx;
    return arrow::Status::OK();
  }
  return OpenHash(ctx);
}

arrow::Status PartGroupAggregateOperator::OpenHash(const ExecContext& ctx) {
  if (routed_sums_ && profile() != nullptr) {
    profile()->Max("routed_sums", MetricUnit::kCount,
                   Narrow<int64_t>(routed_sums_->buckets.size()));
  }
  // Measure ordinary per-part grouping in parallel before committing to larger tasks.
  const auto workers = Narrow<int64_t>(threads_);
  const bool composite_strings =
      keys_.size() > 1 && (encoded_string_keys_ || std::ranges::any_of(keys_, [](const auto& key) {
                             return key.type == plan::LogicalType::kVarchar;
                           }));
  group_parts_per_task_ = composite_strings ? kCompositeStringPartsPerTask : kGroupPartsPerTask;
  const bool enabled = ctx.multi_part_grouping_used != nullptr;
  const bool pressure = enabled && ctx.budget != nullptr && ctx.budget->under_pressure();
  const bool eligible =
      layout_ == LocalGroupLayout::kAdaptive && !top_n_ && !routing_key_ && !routed_sums_ &&
      domain_predicates_.empty() && ctx.join_filter == CombinedJoinFilter::kOrdinary &&
      !ctx.require_unique_join_build && CanGroupMultipleParts(aggregates_, composite_strings);
  // Local and final tables must agree on first-seen order even on a retry
  // with speculation disabled. Pressure can change where routing stops.
  can_route_pairs_ = eligible && !composite_strings && keys_.size() == 2 &&
                     num_parts_ >= 2 * kRoutingSampleParts && ctx.batch_size >= kGroupSampleRows &&
                     MayRouteRows(keys_, aggregates_) &&
                     std::ranges::all_of(keys_, [](const auto& key) {
                       return plan::IsInteger(key.type) || key.type == plan::LogicalType::kDate;
                     });
  const auto sample_parts =
      can_route_pairs_ ? kRoutingSampleParts : std::max(kMinGroupSampleParts, workers);
  sample_combining_ =
      eligible && (num_parts_ - sample_parts) / group_parts_per_task_ >= 4 * workers;
  const bool sample = enabled && !pressure && (sample_combining_ || can_route_pairs_);
  if (profile() != nullptr && profile()->choices() != nullptr) {
    std::string_view reason = "sample";
    if (!enabled) {
      reason = "speculation_disabled";
    } else if (pressure) {
      reason = "pressure";
    } else if (can_route_pairs_) {
      reason = "sample_routing";
    } else if ((num_parts_ - sample_parts) / group_parts_per_task_ < 4 * workers) {
      reason = "few_parts";
    } else if (layout_ != LocalGroupLayout::kAdaptive || top_n_ || routing_key_ || routed_sums_) {
      reason = "layout";
    } else if (!domain_predicates_.empty() || ctx.join_filter != CombinedJoinFilter::kOrdinary ||
               ctx.require_unique_join_build) {
      reason = "join_guard";
    } else if (!sample) {
      reason = "aggregate";
    }
    TraceChoice(profile(), "runtime", "group_tasks",
                sample ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected, reason,
                {{"parts", num_parts_},
                 {"sample_parts", sample_parts},
                 {"task_parts", group_parts_per_task_},
                 {"min_tasks", 4 * workers},
                 {"allow_counts", composite_strings}});
  }
  sample_parts_ = sample ? sample_parts : 0;
  multi_part_grouping_used_ = ctx.multi_part_grouping_used;
  group_task_ = [pipeline = pipeline_, part_ctx = PartContext(ctx), keys = keys_,
                 aggregates = aggregates_, width = input_width_, profile = profile(),
                 layout = layout_, routing_key = routing_key_, routed_sums = routed_sums_,
                 defer_distinct = handoff_ != nullptr && layout_ == LocalGroupLayout::kPartitioned,
                 ordered = can_route_pairs_, predicates = domain_predicates_](
                    int64_t begin, int64_t end, bool route, const std::atomic<bool>& stop,
                    PartReads& reads) -> arrow::Result<PartTable> {
    const ProfileTimer part_time(profile, "part_time");
    ARROW_ASSIGN_OR_RAISE(PartGrouper grouper,
                          PartGrouper::Make(keys, aggregates, width, part_ctx, layout,
                                            routed_sums.get(), profile, ordered));
    if (defer_distinct) {
      grouper.AllowDeferredDistinct();
    }
    if (routing_key) {
      grouper.SetRoutingKey(routing_key);
    }
    PartTable result;
    if (route) {
      ARROW_ASSIGN_OR_RAISE(result.routed_parts, RouteShortParts(grouper, *pipeline, part_ctx,
                                                                 begin, end, stop, reads, profile));
    } else if (predicates.empty()) {
      if (end - begin > 1) {
        grouper.DecideRouting(false);
        TraceChoice(profile, "runtime", "raw_groups", plan::TraceOutcome::kSkipped,
                    "multi_part_task", {{"parts", end - begin}});
      }
      for (int64_t i = begin; i < end; ++i) {
        ARROW_RETURN_NOT_OK(RunPart(*pipeline, i, part_ctx, stop, reads,
                                    [&](const Batch& batch) -> arrow::Result<bool> {
                                      ARROW_RETURN_NOT_OK(grouper.Add(batch, profile));
                                      return true;
                                    }));
        if (i == begin && end - begin > 1) {
          result.first_part_groups = grouper.local_group_count();
        }
      }
    } else {
      ANTB1_CHECK(end - begin == 1);
      const bool separate_states =
          predicates.size() == 2 && !routing_key &&
          (layout == LocalGroupLayout::kAdaptive || layout == LocalGroupLayout::kSingle);
      ANTB1_CHECK(separate_states);
      // Both readers use the layout admitted by Open and keep independent part subtotals.
      ARROW_ASSIGN_OR_RAISE(auto second, PartGrouper::Make(keys, aggregates, width, part_ctx,
                                                           layout, nullptr, profile));
      ARROW_RETURN_NOT_OK(RunPart(
          *pipeline, begin, part_ctx, stop, reads, [&](const Batch& batch) -> arrow::Result<bool> {
            ARROW_RETURN_NOT_OK(
                AddPartition(grouper, predicates[0], batch, part_ctx.pool, profile));
            ARROW_RETURN_NOT_OK(AddPartition(second, predicates[1], batch, part_ctx.pool, profile));
            return true;
          }));
      ARROW_ASSIGN_OR_RAISE(result.second, second.Finish(profile));
    }
    ARROW_ASSIGN_OR_RAISE(result.first, grouper.Finish(profile));
    return result;
  };
  ScheduleGroupTasks(0, sample ? sample_parts_ : num_parts_, 1);
  return arrow::Status::OK();
}

void PartGroupAggregateOperator::ScheduleGroupTasks(int64_t begin, int64_t end,
                                                    int64_t parts_per_task, bool route) {
  const auto count = end - begin;
  const auto tasks = (count / parts_per_task) + (count % parts_per_task != 0 ? 1 : 0);
  // Close stops the scheduler before releasing the task and its scan context.
  auto run = [this, begin, end, parts_per_task, route](int64_t index, const std::atomic<bool>& stop,
                                                       PartReads& reads) {
    const auto start = begin + (index * parts_per_task);
    // Periodically group a whole pair locally to detect a change in key repetition.
    const bool direct = route && (index + 1) % kRoutingCheckInterval != 0;
    return group_task_(start, start + std::min(parts_per_task, end - start), direct, stop, reads);
  };
  const auto scans = parts_per_task == 1 || route ? window_ : Narrow<int64_t>(threads_);
  scheduler_ = std::make_unique<PartScheduler<PartTable>>(tasks, std::move(run), executor_, scans,
                                                          budget_, knob_reads_);
  scheduler_->set_profile(profile());
  scheduler_->set_retry_alone(parts_per_task == 1);
}

arrow::Status PartGroupAggregateOperator::Merge() {
  // Partitions are disjoint: each merges the parts in part order in its own lane.
  std::unique_ptr<PartitionLanes> lanes;
  // A part that runs out of memory runs again alone once the earlier parts are merged and freed.
  const auto before_retry = [&lanes] {
    if (lanes != nullptr) {
      lanes->Wait();
    }
  };
  scheduler_->set_before_retry(before_retry);
  arrow::Status status;
  const bool may_tune_scans = executor_ != nullptr && layout_ == LocalGroupLayout::kAdaptive &&
                              MayRouteRows(keys_, aggregates_);
  const auto narrow_window = Narrow<int64_t>(threads_);
  const auto under_pressure = [this] { return budget_ != nullptr && budget_->under_pressure(); };
  DistinctMergeSample merge_sample(
      handoff_ != nullptr && layout_ == LocalGroupLayout::kPartitioned ? num_parts_ : 0);
  GroupScanWindow scan_window;
  int64_t scan_index = 0;
  int64_t next_part = 0;
  int64_t stride = 1;
  int64_t sample_rows = 0;
  int64_t sample_groups = 0;
  bool sample_routed = false;
  bool sampling = sample_parts_ != 0;
  bool routing = false;
  const auto schedule = [&](int64_t new_stride, bool route = false) {
    stride = new_stride;
    routing = route;
    ScheduleGroupTasks(next_part, num_parts_, stride, route);
    scheduler_->set_before_retry(before_retry);
  };
  const auto finish_lanes = [&] -> arrow::Status {
    auto merged = lanes->Finish();
    if (stride > 1 && merged.IsCapacityError()) {
      // A lane may have merged part of a task already. Only a fresh query can replay it.
      return arrow::Status::OutOfMemory("multi-part merge exceeded capacity: ", merged.message());
    }
    return merged;
  };
  const auto reset_lanes = [&](int64_t backlog) {
    lanes = std::make_unique<PartitionLanes>(tables_.size(), executor_, backlog, budget_);
    lanes->set_profile(profile());
  };
  const auto resume_per_part = [&](std::string_view metric) -> arrow::Status {
    ARROW_RETURN_NOT_OK(finish_lanes());
    reset_lanes(window_);
    scan_index = 0;
    scan_window = GroupScanWindow{};
    schedule(1);
    if (profile() != nullptr) {
      profile()->Add(metric, MetricUnit::kCount, 1);
    }
    return arrow::Status::OK();
  };
  while (!scheduler_->done()) {
    const bool tune_scans = stride == 1 && may_tune_scans;
    const bool narrow = tune_scans && scan_window.narrow();
    // A multi-part task may be replayed as individual parts after the reduction check.
    PartReads staged;
    arrow::Result<PartTable> part = [&] {
      const ProfileTimer wait(profile(), "wait");
      return scheduler_->Next(narrow ? narrow_window : window_, stride > 1 ? &staged : nullptr);
    }();
    if (!part.ok()) {
      status = part.status();
      if (stride == 1 || (!status.IsOutOfMemory() && !status.IsCapacityError())) {
        break;
      }
      // The scheduler dropped the failed task and the tasks ahead. Earlier tasks are still
      // valid. Finish their merges, then retry from this task's first part.
      TraceChoice(profile(), "runtime", "group_tasks", plan::TraceOutcome::kRejected,
                  status.IsOutOfMemory() ? "retry_memory" : "retry_capacity",
                  {{"first_part", next_part}, {"task_parts", stride}});
      ARROW_RETURN_NOT_OK(resume_per_part("group_task_retries"));
      status = arrow::Status::OK();
      continue;
    }
    const int64_t part_local_rows = part->first->local_rows;
    const int64_t part_raw_rows = part->first->raw_rows;
    const auto part_local_groups =
        (sampling || stride > 1 || tune_scans) ? part->first->table->num_groups() : 0;
    const auto task_parts = std::min(stride, num_parts_ - next_part);
    if (task_parts > 1 && part_local_rows > 0) {
      // The first part's group count estimates the number of per-part groups across this task.
      // Also reject nearly unique tasks outright, including ones whose first part is atypical.
      const int64_t estimated_groups = int64_t{part->first_part_groups} * task_parts;
      const bool reduces = ReducesGroups(part_local_groups, part_local_rows);
      const bool downgrade =
          routing ? reduces
                  : !reduces || (estimated_groups > 0 &&
                                 !ReducesGroups(part_local_groups, estimated_groups));
      if (downgrade) {
        TraceChoice(profile(), "runtime", "group_tasks", plan::TraceOutcome::kRejected,
                    "task_reduction",
                    {{"first_part", next_part},
                     {"task_parts", task_parts},
                     {"rows", part_local_rows},
                     {"groups", part_local_groups},
                     {"estimated_groups", estimated_groups}});
        part->first.reset();
        scheduler_->Stop();
        ARROW_RETURN_NOT_OK(resume_per_part("group_task_downgrades"));
        continue;
      }
    }
    staged.Commit(knob_reads_);
    if (profile() != nullptr) {
      RecordGroupCounts(*profile(), *part->first, layout_, part->routed_parts);
      if (part->second) {
        // The second state contributes rows and groups, but shares the same physical part.
        RecordLocalCounts(*profile(), *part->second);
      }
    }
    const std::size_t per_domain =
        part->first->partitioned ? GroupTable::kPartitions : part->first->table->num_partitions();
    const std::size_t partitions = part->second ? 2 * per_domain : per_domain;
    if (domain_counters_ != nullptr && part->second) {
      domain_counters_->Add("split_scan_parts", MetricUnit::kCount, 1);
      domain_counters_->Add("split_rows_0", MetricUnit::kCount, part->first->local_rows);
      domain_counters_->Add("split_rows_1", MetricUnit::kCount, part->second->local_rows);
    }
    if (lanes == nullptr) {
      tables_.reserve(partitions);
      for (std::size_t p = 0; p < partitions; ++p) {
        ARROW_ASSIGN_OR_RAISE(
            auto table, MakePartTable(keys_, aggregates_, input_width_, pool_, budget_,
                                      /*first_keys=*/true, layout_, profile(), can_route_pairs_));
        tables_.push_back(std::move(table));
      }
      reset_lanes(window_);
    }
    ANTB1_CHECK(tables_.size() == partitions);
    const auto allowance = merge_sample.Observe(next_part, *part->first, budget_);
    status = lanes->Add(
        next_part,
        [this, domains = *std::move(part), per_domain, allowance,
         sampled = merge_sample.count()](std::size_t lane) -> arrow::Status {
          const auto& groups = lane < per_domain ? domains.first : domains.second;
          const std::size_t p = lane < per_domain ? lane : lane - per_domain;
          // The rest of each path's cost: a part's groups re-inserted here, against its routed rows
          // inserted here for the first time. Both add into the same metric as their part-side
          // halves, so local_path and routed_path are each one path's whole cost.
          {
            const ProfileTimer merging(
                profile(), layout_ == LocalGroupLayout::kAdaptive ? "local_path" : "lane_merge");
            if (groups->partitioned) {
              ARROW_RETURN_NOT_OK(groups->partitioned->MergeInto(p, *tables_[lane]));
              if (allowance > 0 && (budget_ == nullptr || !budget_->under_pressure())) {
                // This lane has now seen the exact prefix. Project its distinct groups,
                // widening the product before division even when the part count is large.
                const auto groups_seen = tables_[lane]->num_groups();
                const auto target =
                    static_cast<std::size_t>(Int128{groups_seen} * num_parts_ / sampled);
                ARROW_ASSIGN_OR_RAISE(const bool grew,
                                      tables_[lane]->TryReserveGroups(target, allowance));
                if (grew && profile() != nullptr) {
                  profile()->Add("merge_presized_partitions", MetricUnit::kCount, 1);
                }
              }
            } else {
              ARROW_RETURN_NOT_OK(tables_[lane]->MergePartition(*groups->table, p));
            }
          }
          if (p < groups->rows.size()) {  // the part's other rows, after its first batch's groups
            const ProfileTimer merging(profile(), "routed_path");
            for (const auto& rows : groups->rows[p]) {
              ARROW_RETURN_NOT_OK(routed_sums_ ? tables_[lane]->ConsumeRouted(*rows, *routed_sums_)
                                               : tables_[lane]->Consume(*rows));
            }
          }
          return arrow::Status::OK();
        });
    if (!status.ok()) {
      break;
    }
    if (tune_scans) {
      if (profile() != nullptr) {
        profile()->Add(narrow ? "narrow_scan_parts" : "wide_scan_parts", MetricUnit::kCount, 1);
      }
      scan_window.Observe(scan_index++, part_local_rows, part_local_groups, part_raw_rows);
    }
    next_part += task_parts;
    if (sampling) {
      sample_rows += part_local_rows + part_raw_rows;
      sample_groups += part_local_groups;
      sample_routed |= part_raw_rows > 0;
      if (!scheduler_->done()) {
        continue;
      }
      sampling = false;
      // Check both local and cross-part reduction. Distinct keys within each part
      // can still repeat across parts, in which case combining sums is cheaper.
      const bool short_parts = can_route_pairs_ &&
                               sample_rows >= sample_parts_ * kGroupSampleRows &&
                               sample_rows < sample_parts_ * kRouteDecisionRows &&
                               Int128{sample_groups} * 10 >= Int128{sample_rows} * 9;
      int64_t merged = 0;
      if ((sample_combining_ || short_parts) && !sample_routed && sample_rows >= kGroupSampleRows &&
          !under_pressure()) {
        ARROW_RETURN_NOT_OK(finish_lanes());
        for (const auto& table : tables_) {
          merged += table->num_groups();
        }
      }
      if (profile() != nullptr) {
        profile()->Add("group_sample_rows", MetricUnit::kCount, sample_rows);
        profile()->Add("group_sample_local_groups", MetricUnit::kCount, sample_groups);
        profile()->Add("group_sample_groups", MetricUnit::kCount, merged);
      }
      const bool reduces = merged > 0 && ReducesGroups(merged, sample_groups);
      if (short_parts && merged > 0 && !reduces && !under_pressure()) {
        TraceChoice(profile(), "runtime", "group_tasks", plan::TraceOutcome::kApplied,
                    "route_pairs",
                    {{"rows", sample_rows},
                     {"groups", sample_groups},
                     {"merged", merged},
                     {"task_parts", kRoutedPartsPerTask}});
        multi_part_grouping_used_->store(true, std::memory_order_relaxed);
        schedule(kRoutedPartsPerTask, true);
        continue;
      }
      const bool combine = sample_combining_ && reduces && !under_pressure();
      if (profile() != nullptr && profile()->choices() != nullptr) {
        std::string_view reason = "combine";
        if (sample_routed) {
          reason = "raw_rows";
        } else if (sample_rows < kGroupSampleRows) {
          reason = "short_sample";
        } else if (!sample_combining_ && !short_parts) {
          reason = "routing_declined";
        } else if (!sample_combining_ && reduces) {
          reason = "few_parts";
        } else if (merged > 0 && !reduces) {
          reason = "low_reduction";
        } else if (!combine) {
          reason = "pressure";
        }
        TraceChoice(profile(), "runtime", "group_tasks",
                    combine ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected, reason,
                    {{"rows", sample_rows},
                     {"min_rows", kGroupSampleRows},
                     {"groups", sample_groups},
                     {"merged", merged},
                     {"max_percent", 75},
                     {"task_parts", combine ? group_parts_per_task_ : 1}});
      }
      if (combine) {
        multi_part_grouping_used_->store(true, std::memory_order_relaxed);
        reset_lanes(narrow_window);
        if (profile() != nullptr) {
          profile()->Max("group_parts_per_task", MetricUnit::kCount, group_parts_per_task_);
          profile()->Max("group_task_backlog", MetricUnit::kCount, narrow_window);
        }
        schedule(group_parts_per_task_);
      } else {
        schedule(1);
      }
    } else if (stride > 1 && next_part < num_parts_) {
      if (under_pressure()) {
        TraceChoice(profile(), "runtime", "group_tasks", plan::TraceOutcome::kRejected,
                    "return_to_parts", {{"first_part", next_part}, {"task_parts", stride}});
        scheduler_->StopSubmitting();
      }
      if (scheduler_->done()) {
        ARROW_RETURN_NOT_OK(resume_per_part("group_task_downgrades"));
      }
    }
  }
  scheduler_->set_before_retry(nullptr);
  // A merge failure is of an earlier part than any failure of the scheduler seen after it.
  if (lanes != nullptr) {
    const ProfileTimer tail(profile(), "lanes_tail");  // merging after the last part came
    ARROW_RETURN_NOT_OK(finish_lanes());
  }
  return status;
}

std::size_t PartGroupAggregateOperator::ReadyBatches(std::size_t limit, int64_t min_rows,
                                                     int64_t max_rows) const {
  if (top_n_.has_value()) {
    return 0;
  }
  // Only inspect the current wave of materialized partitions, in Next() order. A small or
  // oversized batch ends this prefix and remains available to the serial consumer.
  std::size_t ready = 0;
  std::size_t chunk = next_chunk_;
  for (std::size_t p = next_table_; p < built_ && ready < limit; ++p, chunk = 0) {
    for (; chunk < rows_[p].size() && ready < limit; ++chunk) {
      const auto rows = rows_[p][chunk]->num_rows();
      if (rows < min_rows || rows > max_rows) {
        return ready;
      }
      ++ready;
    }
  }
  return ready;
}

// A single group table can consume the retained batches directly. Keep the parallel
// scan for large builds, a lookup that multiplied rows, or a tight budget.
arrow::Result<bool> PartGroupAggregateOperator::TryBuildRows() {
  constexpr int64_t kMaxRows = 1'048'576;
  const auto& build = group_build_->table();
  if (!group_build_->input_lookup_unique() || build == nullptr || build->num_rows() > kMaxRows ||
      (budget_ != nullptr && budget_->under_pressure())) {
    return false;
  }
  auto keys = keys_;
  auto calls = aggregates_;
  for (auto& key : keys) {
    key.index = build_columns_[Narrow<std::size_t>(key.index)];
  }
  for (auto& call : calls) {
    if (call.arg) {
      call.arg->index = build_columns_[Narrow<std::size_t>(call.arg->index)];
    }
  }
  ARROW_ASSIGN_OR_RAISE(auto table,
                        GroupTable::Make(std::move(keys), std::move(calls),
                                         build->spec().schema()->num_fields(), pool_, budget_));
  for (const auto& chunk : build->chunks()) {
    ARROW_RETURN_NOT_OK(table->Consume(*chunk));
  }
  ARROW_RETURN_NOT_OK(table->CheckFinalize());
  // Commit only after all fallible work. The normal BuildRows path emits this table.
  tables_.reserve(1);
  rows_.resize(1);
  tables_.push_back(std::move(table));
  if (profile() != nullptr) {
    profile()->AddNoThrow("reused_build_rows", MetricUnit::kCount, build->num_rows());
    profile()->AddNoThrow("groups", MetricUnit::kCount, tables_.front()->num_groups());
  }
  return true;
}

arrow::Result<Batch> PartGroupAggregateOperator::Next() {
  if (!opened_) {
    return arrow::Status::Invalid("part group aggregate: Next() before Open() or after Close()");
  }
  if (speculative_ctx_) {
    // Dropping the attempt drains outstanding scans and releases all speculative output
    // before a replay. Scan errors other than memory exhaustion remain errors.
    const auto& ctx = *speculative_ctx_;
    const auto attempt =
        KeyTableNoBadAlloc([&] { return group_build_ ? TryBuildRows() : TryOrderedSum(ctx); });
    if (!attempt.ok() && !attempt.status().IsOutOfMemory()) {
      return attempt.status();
    }
    merged_ = attempt.ok() && *attempt;
    if (!group_build_ && profile() != nullptr) {
      profile()->AddNoThrow(merged_ ? "ordered_sum" : "ordered_sum_fallback", MetricUnit::kCount,
                            1);
    }
    if (merged_) {
      // The batches or group table survive until consumed. A later OOM can retry per part.
      ctx.multi_part_grouping_used->store(true, std::memory_order_relaxed);
      PartsDone();
    } else {
      ARROW_RETURN_NOT_OK(OpenHash(ctx));
    }
    speculative_ctx_.reset();
  }
  if (!merged_) {
    ARROW_RETURN_NOT_OK(Merge());
    merged_ = true;
    scheduler_.reset();
    PartsDone();
    // Every partition's finalize errors before the first row: BuildRows builds the partitions
    // lazily, as many at a time as threads, and a LIMIT may stop before the failing one.
    for (const auto& table : tables_) {
      ARROW_RETURN_NOT_OK(table->CheckFinalize());
    }
    if (profile() != nullptr) {
      int64_t groups = 0;
      for (const auto& table : tables_) {
        groups += table->num_groups();
      }
      profile()->Add("groups", MetricUnit::kCount, groups);
    }
    if (handoff_ != nullptr) {
      *handoff_ = std::move(tables_);
      return Batch{};
    }
    rows_.assign(tables_.size(), {});
  }
  for (; next_table_ < rows_.size(); ++next_table_, next_chunk_ = 0) {
    if (next_table_ == built_) {
      const ProfileTimer build(profile(), "build");
      ARROW_RETURN_NOT_OK(BuildRows());
    }
    std::vector<std::shared_ptr<arrow::RecordBatch>>& rows = rows_[next_table_];
    if (next_chunk_ < rows.size()) {
      partition_.bucket = next_table_;
      return Batch{.data = std::move(rows[next_chunk_++]), .selection = {}};
    }
    rows = arrow::RecordBatchVector{};
    ordered_memory_.reset();
  }
  return Batch{};
}

arrow::Status PartGroupAggregateOperator::BuildRows() {
  // The next partitions' rows, in parallel: as many partitions as threads (one under memory
  // pressure), so that the rows built ahead of the consumer stay bounded. Each table goes once
  // its rows are built.
  const bool pressure = budget_ != nullptr && budget_->under_pressure();
  const std::size_t wave = pressure ? 1 : std::max<std::size_t>(1, threads_);
  const std::size_t first = built_;
  const std::size_t count = std::min(wave, tables_.size() - first);
  built_ += count;
  return ForEach(executor_, count, [this, first](std::size_t i) -> arrow::Status {
    const std::size_t p = first + i;
    while (true) {
      ARROW_ASSIGN_OR_RAISE(auto chunk, tables_[p]->NextChunk(schema_));
      if (chunk == nullptr) {
        break;
      }
      rows_[p].push_back(std::move(chunk));
    }
    tables_[p].reset();
    if (top_n_.has_value() && comparator_.has_value()) {
      // Only the partition's first rows in the top-N's order go on; the others are freed here.
      ARROW_ASSIGN_OR_RAISE(
          rows_[p], KeepFirstRows(std::move(rows_[p]), *comparator_, top_n_->keep, pool_, budget_));
    }
    return arrow::Status::OK();
  });
}

arrow::Result<std::vector<std::shared_ptr<arrow::RecordBatch>>> KeepFirstRows(
    std::vector<std::shared_ptr<arrow::RecordBatch>> rows, const RowComparator& comparator,
    int64_t keep, arrow::MemoryPool* pool, MemoryBudget* budget) {
  int64_t total = 0;
  for (const auto& chunk : rows) {
    total += chunk->num_rows();
  }
  if (total <= keep) {
    return rows;
  }
  SortBuffer buffer(comparator, keep);
  MemoryReservation memory;
  memory.Reset(budget);
  for (auto& chunk : rows) {
    ARROW_RETURN_NOT_OK(buffer.Add(std::move(chunk), pool));
    ARROW_RETURN_NOT_OK(memory.Resize(buffer.memory_usage()));
  }
  rows.clear();
  ARROW_RETURN_NOT_OK(memory.Resize(buffer.memory_usage() + buffer.sort_memory()));
  ARROW_RETURN_NOT_OK(buffer.Sort(pool));
  ARROW_RETURN_NOT_OK(memory.Resize(buffer.memory_usage()));
  ARROW_ASSIGN_OR_RAISE(auto kept, buffer.Slice(0, buffer.num_rows(), pool));
  rows.push_back(std::move(kept));
  return rows;
}

arrow::Status PartGroupAggregateOperator::Close() {
  scheduler_.reset();
  speculative_ctx_.reset();
  knob_reads_ = nullptr;
  group_task_ = {};
  tables_.clear();
  rows_.clear();
  ordered_memory_.reset();
  next_table_ = 0;
  next_chunk_ = 0;
  built_ = 0;
  opened_ = false;
  return arrow::Status::OK();
}

// ---- PartGroupingSetsOperator ----

PartGroupingSetsOperator::PartGroupingSetsOperator(
    PartPipeline pipeline, int64_t num_parts, int input_width, std::vector<plan::BoundColumn> keys,
    std::vector<std::vector<std::size_t>> sets, std::vector<plan::AggregateCall> aggregates,
    std::vector<plan::GroupingCall> grouping, bool per_set,
    std::function<std::optional<int64_t>()> checked_decimal_rows)
    : pipeline_(std::make_shared<const PartPipeline>(std::move(pipeline))),
      num_parts_(num_parts),
      input_width_(input_width),
      keys_(std::move(keys)),
      aggregates_(std::move(aggregates)),
      sets_(std::move(sets)),
      grouping_calls_(std::move(grouping)),
      checked_decimal_rows_(std::move(checked_decimal_rows)),
      per_set_(per_set),
      schema_(GroupingSetsSchema(keys_, aggregates_, grouping_calls_.size())) {}

PartGroupingSetsOperator::~PartGroupingSetsOperator() = default;

const BatchPartition* PartGroupingSetsOperator::RequestPartitioning(int column,
                                                                    PartitionRequest request) {
  // Tuple IDs distribute whole tuples, not individual labels.
  if (dictionary_ || column < 0 || std::cmp_greater_equal(column, keys_.size())) {
    return nullptr;
  }
  const auto key = static_cast<std::size_t>(column);
  if (routing_key_ != key && (routing_key_.has_value() || request == PartitionRequest::kExisting)) {
    return nullptr;
  }
  routing_key_ = key;
  return &partition_;
}

namespace {

// Position of the output distribution key in this set's compact key tuple.
// Sets omitting it still aggregate across the input and emit a NULL key.
std::optional<std::size_t> SetRoutingKey(const std::vector<std::size_t>& set,
                                         std::optional<std::size_t> key) {
  if (key) {
    const auto it = std::ranges::find(set, *key);
    if (it != set.end()) {
      return static_cast<std::size_t>(it - set.begin());
    }
  }
  return std::nullopt;
}

// Subdivide a routed bucket on the other key of the two-key subtotal. In a
// nested rollup every finer level retains both keys. Only the single-key
// subtotal now needs an extra merge. Amortize the extra tables over at least
// two finer levels and a scan large enough for a full routing sample per lane.
// Many tiny parts alone do not justify the fixed cost under a memory limit.
// Keep the decision independent of worker count and available memory.
std::optional<std::size_t> RollupShard(const GroupingSetsShape& shape,
                                       std::optional<std::size_t> route, int64_t parts,
                                       std::optional<int64_t> rows) {
  constexpr int64_t kMinRows = GroupTable::kRollupBuckets * kRouteDecisionRows;
  if (!route || shape.rollup.empty() || std::cmp_less(parts, GroupTable::kRollupBuckets) ||
      rows.value_or(0) < kMinRows || shape.sets[shape.rollup.front().set].size() < 3) {
    return std::nullopt;
  }
  std::optional<std::size_t> shard;
  for (const auto& level : shape.rollup) {
    const auto& set = shape.sets[level.set];
    if (!set.empty() && !SetRoutingKey(set, route)) {
      return std::nullopt;
    }
    if (set.size() == 2) {
      shard = set.front() == *route ? set.back() : set.front();
    }
  }
  return SetRoutingKey(shape.sets[shape.rollup.front().parent], shard);
}

}  // namespace

std::vector<plan::BoundColumn> PartGroupingSetsOperator::RootKeys(std::size_t root) const {
  if (!dictionary_) {
    return SetKeys(keys_, shape_.sets[root]);
  }
  ANTB1_CHECK(!shape_.rollup.empty());
  ANTB1_CHECK(shape_.sets[root].size() == keys_.size());
  auto id = keys_.front();
  id.type = plan::LogicalType::kInteger;
  return {std::move(id)};
}

namespace {

// Only exact sums whose value and count fit regardless of how parts share a slot.
// Budget for a private accumulator for every task in the scan window.
bool UseDenseRollup(const GroupKeyDictionary& dictionary,
                    std::span<const plan::AggregateCall> calls, int64_t parts,
                    const ExecContext& ctx) {
  if (calls.size() != 1 || !calls.front().arg || dictionary.tuple_values.empty() || parts <= 0) {
    return false;
  }
  const auto& call = calls.front();
  const auto input = call.arg->type;
  if ((call.kind != plan::AggKind::kSum && call.kind != plan::AggKind::kAvg) ||
      (input != plan::LogicalType::kInteger && input != plan::LogicalType::kBigInt)) {
    return false;
  }
  constexpr int64_t kMaxIds = 262'144;
  constexpr int64_t kBytesPerId = 32;  // 128-bit sum, 64-bit count, presence and padding
  const auto domain = dictionary.tuple_values.front().length();
  if (domain <= 0 || domain > kMaxIds) {
    return false;
  }
  int64_t allowance = int64_t{512} * 1024 * 1024;
  const auto limit = ctx.budget == nullptr ? std::nullopt : ctx.budget->limit();
  if (limit) {
    allowance = std::min(allowance, (*limit - ctx.budget->bytes_allocated()) / 4);
  }
  return domain * kBytesPerId * std::min(parts, PartWindow(ctx)) <= allowance;
}

struct DenseTupleGroups {
  std::unique_ptr<GroupTable> table;
  GroupedAggregateProgram program;
  TupleIdBitmap seen;

  arrow::Status Add(const std::shared_ptr<arrow::RecordBatch>& rows, int column) {
    // The presence bitmap includes tuples for which all aggregate arguments are NULL.
    // It also validates the signed dictionary IDs before using them as group indices.
    ARROW_RETURN_NOT_OK(seen.Add({.data = rows}, column));
    const auto& ids = rows->column(column);
    ARROW_ASSIGN_OR_RAISE(auto bound, program.Bind(*rows));
    return bound.Consume(
        0, {ids->data()->GetValues<std::uint32_t>(1), Narrow<std::size_t>(ids->length())});
  }
};

using TupleIdBuckets = std::array<std::optional<arrow::UInt32Builder>, GroupTable::kPartitions>;

// Probe chooses the subtotal strategy from the largest root bucket. Adjacent dictionary
// IDs can share a prefix, so assigning contiguous ranges can make a subtotal appear to
// reduce well enough to build extra partial tables. Match the ordinary encoded root's
// hash partitions, paying for routing only once per distinct ID that reached the rollup.
arrow::Status PartitionDenseIds(std::span<const std::unique_ptr<DenseTupleGroups>> slots,
                                std::uint32_t domain, arrow::MemoryPool* pool,
                                TupleIdBuckets& buckets) {
  if (slots.empty()) {
    return arrow::Status::OK();
  }
  arrow::UInt32Builder present(pool);
  ARROW_RETURN_NOT_OK(present.Reserve(domain));
  for (std::uint32_t id = 0; id < domain; ++id) {
    if (std::ranges::any_of(
            slots, [id](const auto& slot) { return slot->seen.Contains(Narrow<int32_t>(id)); })) {
      present.UnsafeAppend(id);
    }
  }
  ARROW_ASSIGN_OR_RAISE(const auto ids, present.Finish());
  PoolVector<std::uint64_t> hashes(pool);
  ARROW_RETURN_NOT_OK(hashes.Resize(Narrow<std::size_t>(ids->length())));
  ARROW_RETURN_NOT_OK(
      KeyHashes(arrow::compute::ExecBatch({ids}, ids->length()), {hashes.data(), hashes.size()}));
  const auto* values = ids->data()->GetValues<std::uint32_t>(1);
  for (std::size_t i = 0; i < hashes.size(); ++i) {
    auto& bucket = buckets[hashes[i] & (GroupTable::kPartitions - 1)];
    if (!bucket) {
      bucket.emplace(pool);
    }
    ARROW_RETURN_NOT_OK(bucket->Append(values[i]));
  }
  return arrow::Status::OK();
}

}  // namespace

arrow::Status PartGroupingSetsOperator::Open(ExecContext& ctx) {
  ARROW_RETURN_NOT_OK(Close());
  pool_ = ctx.pool;
  budget_ = ctx.budget;
  executor_ = ctx.executor;
  window_ = MergeWindow(ctx);
  threads_ = ctx.executor == nullptr ? 1 : static_cast<std::size_t>(std::max(ctx.threads, 1));
  merged_ = false;
  opened_ = true;
  // BuildsFirstOperator has prepared the probe pipeline's join tables by this point.
  const auto max_rows = checked_decimal_rows_ ? checked_decimal_rows_() : std::nullopt;
  shape_ = PlanGroupingSets(
      sets_, !per_set_ && MergesExactly(keys_, aggregates_, max_rows, profile()), profile());
  roots_.clear();
  set_schemas_.clear();
  grouping_.clear();
  for (std::size_t s = 0; s < shape_.sets.size(); ++s) {
    if (shape_.root(s)) {
      roots_.push_back(s);
    }
    set_schemas_.push_back(SetSchema(keys_, shape_.sets[s], aggregates_));
    grouping_.push_back(GroupingValues(shape_.sets[s], grouping_calls_));
  }
  if (dictionary_ && !shape_.rollup.empty() && dictionary_->tuple_values.size() == keys_.size() &&
      UseDenseRollup(*dictionary_, aggregates_, num_parts_, ctx)) {
    dense_ctx_ = ctx;
    return arrow::Status::OK();
  }
  const auto shard = RollupShard(shape_, routing_key_, num_parts_, max_rows);
  sharded_ = shard.has_value();
  if (sharded_ && profile() != nullptr) {
    profile()->Max("rollup_shards_per_bucket", MetricUnit::kCount, 2);
  }
  std::vector<std::vector<plan::BoundColumn>> root_keys;
  root_keys.reserve(roots_.size());
  std::vector<std::optional<std::size_t>> root_routing;
  for (const std::size_t r : roots_) {
    root_routing.push_back(SetRoutingKey(shape_.sets[r], routing_key_));
    root_keys.push_back(RootKeys(r));
  }
  auto task = [pipeline = pipeline_, part_ctx = PartContext(ctx), keys_of = std::move(root_keys),
               routing = std::move(root_routing), aggregates = aggregates_, width = input_width_,
               shard, rollup = !shape_.rollup.empty(),
               profile = profile()](int64_t part, const std::atomic<bool>& stop,
                                    PartReads& reads) -> arrow::Result<PartRoots> {
    const ProfileTimer part_time(profile, "part_time");
    std::vector<PartGrouper> groupers;
    groupers.reserve(keys_of.size());
    for (const std::vector<plan::BoundColumn>& keys : keys_of) {
      ARROW_ASSIGN_OR_RAISE(PartGrouper grouper,
                            PartGrouper::Make(keys, aggregates, width, part_ctx,
                                              LocalGroupLayout::kAdaptive, nullptr, profile));
      grouper.SetRoutingKey(routing[groupers.size()], shard);
      groupers.push_back(std::move(grouper));
    }
    ARROW_RETURN_NOT_OK(RunPart(
        *pipeline, part, part_ctx, stop, reads, [&](const Batch& batch) -> arrow::Result<bool> {
          ARROW_ASSIGN_OR_RAISE(const auto rows, Materialize(batch, part_ctx.pool));
          for (PartGrouper& grouper : groupers) {
            ARROW_RETURN_NOT_OK(rollup ? grouper.AddRollup(*rows, profile)
                                       : grouper.Add(*rows, profile));
          }
          return true;
        }));
    auto roots = std::make_shared<std::vector<std::shared_ptr<PartGroups>>>();
    roots->reserve(groupers.size());
    for (PartGrouper& grouper : groupers) {
      ARROW_ASSIGN_OR_RAISE(auto groups, grouper.Finish(profile));
      roots->push_back(std::move(groups));
    }
    return roots;
  };
  scheduler_ = std::make_unique<PartScheduler<PartRoots>>(num_parts_, std::move(task), ctx.executor,
                                                          window_, ctx.budget, ctx.knob_reads);
  scheduler_->set_profile(profile());
  return arrow::Status::OK();
}

arrow::Status PartGroupingSetsOperator::MergeDense(const ExecContext& ctx) {
  const auto domain = Narrow<std::uint32_t>(dictionary_->tuple_values.front().length());
  const auto make = [&](std::uint32_t count) -> arrow::Result<std::unique_ptr<DenseTupleGroups>> {
    ARROW_ASSIGN_OR_RAISE(auto table, GroupTable::Make({}, aggregates_, input_width_, pool_,
                                                       budget_, /*first_keys=*/false));
    ARROW_ASSIGN_OR_RAISE(auto program, table->PrepareDense(count));
    return std::make_unique<DenseTupleGroups>(DenseTupleGroups{
        .table = std::move(table), .program = std::move(program), .seen = TupleIdBitmap(pool_)});
  };

  // Reuse accumulators across parts. Only the worker holding a slot can update it.
  std::mutex mutex;
  std::vector<std::unique_ptr<DenseTupleGroups>> slots;
  const auto consume = [&](const Batch& batch) -> arrow::Result<bool> {
    const ProfileTimer local(profile(), "local_path");
    ARROW_ASSIGN_OR_RAISE(auto rows, Materialize(batch, pool_));
    std::unique_ptr<DenseTupleGroups> slot;
    std::unique_lock lock(mutex);
    if (!slots.empty()) {
      slot = std::move(slots.back());
      slots.pop_back();
    }
    // With only a handful of matches, finish under the lock so sparse
    // batches can share one slot instead of zeroing a whole
    // dictionary per worker.
    if (rows->num_rows() > domain / 1024) {
      lock.unlock();
    }
    if (!slot) {
      ARROW_ASSIGN_OR_RAISE(slot, make(domain));
      ARROW_RETURN_NOT_OK(slot->seen.Reset(domain));
    }
    ARROW_RETURN_NOT_OK(slot->Add(rows, keys_.front().index));
    if (!lock.owns_lock()) {
      lock.lock();
    }
    slots.push_back(std::move(slot));
    return true;
  };
  auto task = [&, part_ctx = PartContext(ctx)](int64_t part, const std::atomic<bool>& stop,
                                               PartReads& reads) -> arrow::Result<bool> {
    const ProfileTimer part_time(profile(), "part_time");
    ARROW_RETURN_NOT_OK(RunPart(*pipeline_, part, part_ctx, stop, reads, consume));
    return true;
  };
  PartScheduler<bool> parts(num_parts_, std::move(task), executor_, PartWindow(ctx), budget_,
                            ctx.knob_reads);
  parts.set_profile(profile());
  // A slot can already contain earlier parts. On OOM the encoded lookup retries the
  // entire operator before output, never a part against partially updated state.
  parts.set_retry_alone(false);
  while (!parts.done()) {
    const ProfileTimer wait(profile(), "wait");
    ARROW_RETURN_NOT_OK(parts.Next().status());
  }
  PartsDone();

  const ProfileTimer timer(profile(), "decode_root");
  if (profile() != nullptr) {
    profile()->Max("group_key_dictionary_values", MetricUnit::kCount, domain);
    profile()->Add("dense_tuple_slots", MetricUnit::kCount, Narrow<int64_t>(slots.size()));
  }
  tables_.clear();
  tables_.resize(shape_.sets.size());
  const auto root = roots_.front();
  auto& tables = tables_[root];
  tables.resize(GroupTable::kPartitions);
  TupleIdBuckets buckets;
  ARROW_RETURN_NOT_OK(PartitionDenseIds(slots, domain, pool_, buckets));
  // One owner per hash bucket. Combine only present states and expand each matched label
  // tuple once. Subtotals still see the original sum and non-null count.
  ARROW_RETURN_NOT_OK(ForEach(executor_, tables.size(), [&](std::size_t p) -> arrow::Status {
    ARROW_ASSIGN_OR_RAISE(tables[p], MakeSubtotal(root, false));
    if (!buckets[p]) {
      return arrow::Status::OK();
    }
    ARROW_ASSIGN_OR_RAISE(auto indices, buckets[p]->Finish());
    const auto count = Narrow<std::uint32_t>(indices->length());
    const std::span from(indices->data()->GetValues<std::uint32_t>(1), count);
    PoolVector<std::uint32_t> order(pool_);
    ARROW_RETURN_NOT_OK(order.Resize(count));
    const std::span to(order.data(), order.size());
    std::ranges::iota(to, 0U);
    ARROW_ASSIGN_OR_RAISE(auto merged, make(count));
    for (const auto& source : slots) {
      // Absent groups contribute a zero sum and a zero count.
      ARROW_RETURN_NOT_OK(merged->program.MergeGroups(source->program, from, to));
    }
    return DecodeGroups(*tables[p], *merged->table, indices, to);
  }));
  dictionary_->tuple_values.clear();
  return arrow::Status::OK();
}

arrow::Status PartGroupingSetsOperator::DecodeGroups(GroupTable& decoded, const GroupTable& source,
                                                     const arrow::Datum& ids,
                                                     std::span<const std::uint32_t> from) const {
  if (from.empty()) {
    return arrow::Status::OK();
  }
  arrow::compute::ExecContext kernels(pool_);
  std::vector<arrow::Datum> keys;
  keys.reserve(keys_.size());
  for (const auto& label : dictionary_->tuple_values) {
    ARROW_ASSIGN_OR_RAISE(
        auto values,
        arrow::compute::Take(label, ids, arrow::compute::TakeOptions::Defaults(), &kernels));
    keys.push_back(std::move(values));
  }
  return decoded.MergeProjected(source, arrow::compute::ExecBatch(std::move(keys), ids.length()),
                                from);
}

arrow::Status PartGroupingSetsOperator::Merge() {
  // Every root's partitions, made before the first part so that a run over no parts has them: a
  // table without keys has one partition (GroupTable::Partition).
  tables_.clear();
  tables_.resize(shape_.sets.size());
  std::size_t lanes_count = 1;
  const auto buckets = sharded_ ? GroupTable::kRollupBuckets : GroupTable::kPartitions;
  for (const std::size_t r : roots_) {
    const std::size_t partitions = shape_.sets[r].empty() ? 1 : buckets;
    lanes_count = std::max(lanes_count, partitions);
    for (std::size_t p = 0; p < partitions; ++p) {
      ARROW_ASSIGN_OR_RAISE(
          auto table, GroupTable::Make(RootKeys(r), aggregates_, input_width_, pool_, budget_,
                                       /*first_keys=*/!dictionary_, GroupTable::kPartitions,
                                       {.estimate = false}, GroupTableMode::kSeparate, profile()));
      tables_[r].push_back(std::move(table));
    }
  }
  // Partitions are disjoint: each merges the parts in part order in its own lane, every root's
  // partition p in lane p.
  PartitionLanes lanes(lanes_count, executor_, window_, budget_);
  lanes.set_profile(profile());
  scheduler_->set_before_retry([&lanes] { lanes.Wait(); });
  arrow::Status status;
  for (int64_t index = 0; !scheduler_->done(); ++index) {
    arrow::Result<PartRoots> part = [&] {
      const ProfileTimer wait(profile(), "wait");
      return scheduler_->Next();
    }();
    if (!part.ok()) {
      status = part.status();
      break;
    }
    for (std::size_t i = 0; i < roots_.size(); ++i) {
      const auto& root = *(**part)[i];
      ANTB1_CHECK(root.table->num_partitions() == tables_[roots_[i]].size());
      if (profile() != nullptr) {
        RecordGroupCounts(*profile(), root, LocalGroupLayout::kAdaptive);
      }
    }
    // A sharded rollup has one root and can have many empty lanes. Avoid
    // submitting a task for each empty lane on every part.
    std::array<bool, GroupTable::kRollupBuckets> active{};
    std::span<const bool> mask;
    if (sharded_) {
      const auto& groups = *(**part).front();
      for (std::size_t p = 0; p < lanes_count; ++p) {
        active[p] = !groups.table->partition_groups(p).empty() ||
                    (p < groups.rows.size() && !groups.rows[p].empty());
      }
      mask = active;
    }
    status = lanes.Add(
        index,
        [this, roots = *std::move(part)](std::size_t p) -> arrow::Status {
          for (std::size_t i = 0; i < roots_.size(); ++i) {
            std::vector<std::unique_ptr<GroupTable>>& tables = tables_[roots_[i]];
            if (p >= tables.size()) {
              continue;
            }
            const PartGroups& groups = *(*roots)[i];
            {
              const ProfileTimer merging(profile(), "local_path");
              ARROW_RETURN_NOT_OK(tables[p]->MergePartition(*groups.table, p));
            }
            if (p < groups.rows.size()) {  // the part's routed rows follow its local groups
              const ProfileTimer merging(profile(), "routed_path");
              for (const auto& rows : groups.rows[p]) {
                ARROW_RETURN_NOT_OK(tables[p]->Consume(*rows));
              }
            }
          }
          return arrow::Status::OK();
        },
        mask);
    if (!status.ok()) {
      break;
    }
  }
  scheduler_->set_before_retry(nullptr);
  // A merge failure is of an earlier part than any failure of the scheduler seen after it.
  {
    const ProfileTimer tail(profile(), "lanes_tail");  // merging after the last part came
    ARROW_RETURN_NOT_OK(lanes.Finish());
  }
  return status;
}

namespace {

constexpr std::size_t kMaxSubtotalRanges = 4;
constexpr std::uint32_t kSubtotalSample = 65'536;

// Estimate the cost of a group from the budget's current charge, with a floor for keys
// and aggregate states so even a small root contributes to the batch allowance.
int64_t EstimatedGroupBytes(const MemoryBudget* budget, int64_t groups) {
  constexpr int64_t kMinGroupBytes = 64;
  return std::max(kMinGroupBytes,
                  budget != nullptr && groups > 0 ? budget->bytes_allocated() / groups : 0);
}

// All of a table's groups, as MergeProjected takes them.
std::vector<std::uint32_t> EveryGroup(const GroupTable& table) {
  std::vector<std::uint32_t> groups(table.num_groups());
  std::ranges::iota(groups, 0U);
  return groups;
}

}  // namespace

arrow::compute::ExecBatch PartGroupingSetsOperator::Projected(
    const std::optional<KeySnapshot>& uniques, std::size_t set, std::size_t groups) const {
  // The projected keys of a root partition's groups, or a batch of no columns for the empty set.
  return uniques.has_value() ? ProjectKeys(uniques->batch, shape_.columns[set])
                             : arrow::compute::ExecBatch({}, static_cast<int64_t>(groups));
}

arrow::Result<std::unique_ptr<GroupTable>> PartGroupingSetsOperator::MakeSubtotal(
    std::size_t set, bool ordered) const {
  return GroupTable::Make(
      SetKeys(keys_, shape_.sets[set]), aggregates_, input_width_, pool_, budget_,
      /*first_keys=*/true, GroupTable::kPartitions,
      {.estimate = false, .first_seen_order = ordered && !shape_.rollup.empty()},
      GroupTableMode::kSeparate, profile());
}

bool ReducingSubtotalSample(std::uint32_t sample_groups, std::size_t range_size) {
  // A small prefix of a large bucket can still be filling its key domain. Under
  // uniform sampling the first n rows collide about n*(n-1)/(2*domain) times.
  // Admit only if we expect at least four rows per key in a single range.
  const auto duplicates = kSubtotalSample - sample_groups;
  return sample_groups <= kSubtotalSample / 4 ||
         std::uint64_t{duplicates} * range_size >= 2ULL * kSubtotalSample * (kSubtotalSample - 1);
}

arrow::Status PartGroupingSetsOperator::SplitFirstSubtotal(std::span<const std::size_t> active,
                                                           std::span<std::size_t> counts) {
  const auto& first = shape_.rollup.front();
  const auto& root = tables_[first.parent];
  constexpr auto kBuckets = GroupTable::kRollupBuckets;
  std::array<std::array<std::unique_ptr<GroupTable>, kMaxSubtotalRanges>, kBuckets> ranges;
  std::array<std::size_t, kBuckets> split{};
  std::size_t candidates = 0;
  for (const auto p : active) {
    if (counts[p] > 1) {
      split[candidates++] = p;
    }
  }
  // Start every bucket together so that unsplit buckets also make progress while
  // we sample. Keep each prefix even if the sample rules out a split.
  ARROW_RETURN_NOT_OK(ForEach(executor_, active.size(), [&](std::size_t i) -> arrow::Status {
    const auto p = active[i];
    auto& prefix = ranges[p][0];
    ARROW_ASSIGN_OR_RAISE(prefix, MakeSubtotal(first.set, true));
    const auto end = std::min(kSubtotalSample, root[p]->num_groups());
    ARROW_RETURN_NOT_OK(prefix->MergeProjectedRange(*root[p], first.columns, 0, end));
    if (counts[p] == 1) {
      return arrow::Status::OK();
    }
    const auto size = (root[p]->num_groups() - end) / counts[p];
    if (profile() != nullptr) {
      profile()->Max("rollup_sample_groups", MetricUnit::kCount, prefix->num_groups());
    }
    if (!ReducingSubtotalSample(prefix->num_groups(), size)) {
      counts[p] = 1;
    }
    return arrow::Status::OK();
  }));
  // A rejected bucket can now dominate the whole phase. In that case keep
  // every prefix, but don't pay to split and recombine the smaller buckets.
  const auto largest = root[active.front()]->num_groups();
  if (std::ranges::any_of(std::span(split).first(candidates), [&](auto p) {
        return counts[p] == 1 && !ReducesLongestTask(largest, root[p]->num_groups());
      })) {
    for (const auto p : active) {
      counts[p] = 1;
    }
  }
  std::array<std::pair<std::size_t, std::size_t>, kBuckets * kMaxSubtotalRanges> tasks{};
  std::size_t total = 0;
  std::size_t admitted = 0;
  std::size_t extra = 0;
  for (const auto p : active) {
    if (root[p]->num_groups() <= kSubtotalSample) {
      continue;
    }
    if (counts[p] > 1) {
      split[admitted++] = p;
      extra += counts[p] - 1;
    }
    for (std::size_t i = 0; i < counts[p]; ++i) {
      tasks[total++] = {p, i};
    }
  }
  TraceChoice(profile(), "runtime", "rollup_split",
              admitted > 0 ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected,
              admitted > 0 ? "reducing" : "low_reduction",
              {{"candidates", candidates}, {"buckets", admitted}, {"tasks", total}});
  {
    const ProfileTimer timer(profile(), "rollup_split");
    ARROW_RETURN_NOT_OK(ForEach(executor_, total, [&](std::size_t task) -> arrow::Status {
      const auto [p, i] = tasks[task];
      auto& table = ranges[p][i];
      const auto remaining = root[p]->num_groups() - kSubtotalSample;
      const auto boundary = [&](std::size_t j) {
        return kSubtotalSample + Narrow<std::uint32_t>(std::uint64_t{remaining} * j / counts[p]);
      };
      if (!table) {
        ARROW_ASSIGN_OR_RAISE(table, MakeSubtotal(first.set, true));
      }
      return table->MergeProjectedRange(*root[p], first.columns, boundary(i), boundary(i + 1));
    }));
  }
  if (admitted > 0) {
    // Both sides are already projected. The root's column map is the identity.
    // Combining in range order preserves the first-seen IDs of the unsplit bucket.
    const auto identity = std::span(shape_.columns[first.parent]).first(first.columns.size());
    const ProfileTimer timer(profile(), "rollup_combine");
    ARROW_RETURN_NOT_OK(ForEach(executor_, admitted, [&](std::size_t i) -> arrow::Status {
      const auto p = split[i];
      auto& tables = ranges[p];
      for (std::size_t j = 1; j < counts[p]; ++j) {
        ARROW_RETURN_NOT_OK(tables[0]->MergeProjectedChunks(*tables[j], identity));
        tables[j].reset();
      }
      return arrow::Status::OK();
    }));
    if (profile() != nullptr) {
      profile()->Add("rollup_extra_tasks", MetricUnit::kCount, Narrow<int64_t>(extra));
    }
  }
  // Publish only after all merges succeed. On allocation failure the caller can retry
  // from the immutable root with the usual single writer per bucket.
  for (const auto p : active) {
    partial_[first.set][p] = std::move(ranges[p][0]);
  }
  return arrow::Status::OK();
}

arrow::Result<std::vector<std::size_t>> PartGroupingSetsOperator::TryParallelRollup(
    int64_t groups, std::size_t largest) {
  // When every nonempty subtotal keeps the routing key, the probe only has to decide
  // whether to chain levels. Build the first level in all buckets at once, so the largest
  // bucket's merge overlaps the others. Small roots rarely pay for the extra barrier.
  constexpr int64_t kMinRollupGroups = 4096;
  if (threads_ <= 1 || groups < kMinRollupGroups ||
      !std::ranges::all_of(
          shape_.rollup,
          [&](const auto& level) {
            const auto& set = shape_.sets[level.set];
            return set.empty() || SetRoutingKey(set, routing_key_).has_value();
          })) {
    return std::vector<std::size_t>{};
  }
  const auto& first = shape_.rollup.front();
  const auto& root = tables_[first.parent];
  std::array<std::size_t, GroupTable::kRollupBuckets> weights{};
  std::array<std::size_t, GroupTable::kRollupBuckets> counts{};
  std::vector<std::size_t> active;
  for (std::size_t p = 0; p < root.size(); ++p) {
    weights[p] = root[p]->num_groups();
    if (weights[p] != 0) {
      active.push_back(p);
    }
  }
  const auto work =
      PlanWorkSplits(weights, counts, threads_, budget_ != nullptr && budget_->under_pressure(),
                     profile(), kSubtotalSample, kMaxSubtotalRanges, /*prefix=*/kSubtotalSample);
  if (active.size() < 2 && work.extra == 0) {
    return std::vector<std::size_t>{};
  }
  // Admit the entire batch before allocating any partials. Even a non-reducing
  // subtotal has at most as many groups as the root. Otherwise keep the normal
  // largest-bucket probe, which can get a tighter estimate or split the batch.
  group_bytes_ = EstimatedGroupBytes(budget_, groups);
  for (const auto& level : shape_.rollup) {
    estimate_[level.set] = shape_.sets[level.set].empty() ? 1 : groups;
  }
  auto batch = NextBatch(0);
  if (batch.size() != shape_.rollup.size()) {
    return std::vector<std::size_t>{};
  }
  std::ranges::sort(active, std::greater{}, [&](auto p) { return root[p]->num_groups(); });
  bool built = false;
  if (work.extra > 0) {
    // A provisional set of ranges can hold as many groups as the root in addition to
    // the complete batch. Use the same half-free allowance as NextBatch.
    Int128 bytes = Int128{groups} * group_bytes_;
    for (const auto s : batch) {
      bytes += Int128{estimate_[s]} * group_bytes_;
    }
    const auto limit = budget_ == nullptr ? std::nullopt : budget_->limit();
    const bool fits = !limit || bytes <= (*limit - budget_->bytes_allocated()) / 2;
    if (fits) {
      const auto status = KeyTableNoBadAlloc([&] { return SplitFirstSubtotal(active, counts); });
      if (!status.IsOutOfMemory()) {
        ARROW_RETURN_NOT_OK(status);
        built = true;
      }
    }
    if (!built) {
      TraceChoice(profile(), "runtime", "rollup_split", plan::TraceOutcome::kRejected,
                  fits ? "retry_memory" : "budget");
      if (profile() != nullptr) {
        profile()->Add("rollup_split_fallbacks", MetricUnit::kCount, 1);
      }
    }
  }
  if (!built) {
    if (active.size() < 2) {
      return std::vector<std::size_t>{};
    }
    ARROW_RETURN_NOT_OK(ForEach(executor_, active.size(), [&](std::size_t i) -> arrow::Status {
      const auto p = active[i];
      ARROW_ASSIGN_OR_RAISE(auto table, MakeSubtotal(first.set, true));
      ARROW_RETURN_NOT_OK(table->MergeProjectedChunks(*root[p], first.columns));
      partial_[first.set][p] = std::move(table);
      return arrow::Status::OK();
    }));
  }
  chain_rollup_ =
      int64_t{partial_[first.set][largest]->num_groups()} * 4 <= root[largest]->num_groups();
  if (profile() != nullptr) {
    profile()->Max("rollup_first_groups", MetricUnit::kCount,
                   partial_[first.set][largest]->num_groups());
    profile()->Add("parallel_rollup_buckets", MetricUnit::kCount, Narrow<int64_t>(active.size()));
  }
  return batch;
}

arrow::Result<std::vector<std::size_t>> PartGroupingSetsOperator::Probe() {
  const GroupingSetsShape& shape = shape_;
  const std::size_t sets = shape.sets.size();
  // A set retaining the routing key can finish within each root bucket. For the others,
  // choose between two ways of merging from the root's largest partition
  // (a pure function of the data, so the same on any number of threads). Where a partition's groups
  // reduce at least 4 to 1 by the set's keys (always for the empty set), each partition first
  // merges them into a table of its own, partitioned by the set's keys, whose partitions the final
  // tables then gather: two merges, but the second over few groups. Otherwise each partition only
  // splits its groups by the hash of the set's keys and the final tables merge them straight from
  // the root's, once: a set about as fine as its root gains nothing from a first merge, which would
  // insert every group twice (the RU2 update of ADR 0038). The probe also estimates each set's
  // groups, by which the sets are merged in batches (DeriveBatch).
  derivation_.assign(sets, Derivation::kReduce);
  estimate_.assign(sets, 1);
  derived_.assign(sets, false);
  pending_.assign(sets, 0);
  partial_.clear();
  partial_.resize(sets);
  std::vector<std::size_t> probes;  // the other sets whose way the probe decides
  for (std::size_t s = 0; s < sets; ++s) {
    if (!shape.root(s)) {
      // Only the singleton loses the shard key while keeping the routing key.
      if (SetRoutingKey(shape.sets[s], routing_key_)) {
        derivation_[s] =
            sharded_ && shape.sets[s].size() == 1 ? Derivation::kSibling : Derivation::kLocal;
      }
      partial_[s].resize(tables_[shape.sources[s]].size());
      ++pending_[shape.sources[s]];
      if (!shape.sets[s].empty()) {
        probes.push_back(s);
      }
    }
  }
  std::vector<std::size_t> largest(sets, 0);  // per root: its largest partition
  std::vector<int64_t> root_groups(sets, 0);  // per root: its groups
  for (const std::size_t r : roots_) {
    for (std::size_t p = 0; p < tables_[r].size(); ++p) {
      root_groups[r] += tables_[r][p]->num_groups();
      if (tables_[r][p]->num_groups() > tables_[r][largest[r]]->num_groups()) {
        largest[r] = p;
      }
    }
  }
  const bool limited = budget_ != nullptr && budget_->limit().has_value();
  const auto probe = [&](std::size_t s, const GroupTable& source,
                         const std::vector<std::size_t>& columns) -> arrow::Status {
    const std::size_t r = shape.sources[s];
    const GroupTable& root = *tables_[r][largest[r]];
    if (root.num_groups() == 0) {
      return arrow::Status::OK();  // no groups: either way merges nothing
    }
    ARROW_ASSIGN_OR_RAISE(auto table, MakeSubtotal(s, true));
    ARROW_RETURN_NOT_OK(table->MergeProjectedChunks(source, columns));
    const int64_t groups = table->num_groups();
    // The set's groups over the whole root, at the partition's ratio, and at most the root's.
    const Int128 scaled = Int128{groups} * root_groups[r] / std::max<int64_t>(root.num_groups(), 1);
    estimate_[s] =
        std::min<int64_t>(root_groups[r], Int128ToInt64(scaled).value_or(root_groups[r]));
    if (derivation_[s] == Derivation::kSibling) {
      return arrow::Status::OK();  // Only the estimate is needed for batch admission.
    }
    const bool reduces = groups * 4 <= int64_t{root.num_groups()};
    if (!reduces && derivation_[s] == Derivation::kReduce) {
      derivation_[s] = Derivation::kSplit;
    } else if (!limited || reduces) {
      // Under a limit keep only the estimate of a non-reducing probe.
      // Build the table once its batch is admitted.
      if (derivation_[s] != Derivation::kLocal) {
        ARROW_RETURN_NOT_OK(table->Partition());
      }
      partial_[s][largest[r]] = std::move(table);
    }
    return arrow::Status::OK();
  };
  const auto probe_root = [&](std::size_t s) {
    const auto r = shape.sources[s];
    return probe(s, *tables_[r][largest[r]], shape.columns[s]);
  };
  chain_rollup_ = false;
  if (!shape.rollup.empty()) {
    const auto& first = shape.rollup.front();
    ARROW_ASSIGN_OR_RAISE(auto batch,
                          TryParallelRollup(root_groups[first.parent], largest[first.parent]));
    if (!batch.empty()) {
      return batch;
    }
    ARROW_RETURN_NOT_OK(probe_root(first.set));
    std::erase(probes, first.set);
    const auto p = largest[first.parent];
    const auto& subtotal = partial_[first.set][p];
    chain_rollup_ = subtotal != nullptr &&
                    int64_t{subtotal->num_groups()} * 4 <= tables_[first.parent][p]->num_groups();
    if (chain_rollup_) {
      // Every coarser set reduces at least as much. Keep each sampled partial for the batch.
      for (const auto& level : shape.rollup) {
        if (level.set != first.set && !shape.sets[level.set].empty()) {
          ARROW_RETURN_NOT_OK(probe(level.set, *partial_[level.parent][p], level.columns));
        }
      }
    }
  }
  if (!chain_rollup_) {
    // Limit simultaneous probe tables too: several large colocated sets may share one bucket.
    const bool local_probes = std::ranges::any_of(
        probes, [&](std::size_t s) { return derivation_[s] == Derivation::kLocal; });
    ARROW_RETURN_NOT_OK(ForEach(limited && local_probes ? nullptr : executor_, probes.size(),
                                [&](std::size_t i) { return probe_root(probes[i]); }));
  }
  int64_t groups = 0;
  for (const std::size_t r : roots_) {
    groups += root_groups[r];
  }
  group_bytes_ = EstimatedGroupBytes(budget_, groups);
  return NextBatch(0);
}

std::vector<std::size_t> PartGroupingSetsOperator::NextBatch(std::size_t from_entry) const {
  // The sets not merged yet, by their entries from `from_entry` on, while their estimated bytes fit
  // half of the budget's free bytes (every one without a limit), and always the first.
  const GroupingSetsShape& shape = shape_;
  const std::optional<int64_t> limit = budget_ == nullptr ? std::nullopt : budget_->limit();
  const int64_t allowance =
      limit.has_value() ? std::max<int64_t>(0, (*limit - budget_->bytes_allocated()) / 2) : 0;
  std::vector<std::size_t> batch;
  Int128 bytes = 0;
  for (std::size_t e = from_entry; e < shape.entries.size(); ++e) {
    const std::size_t s = shape.entries[e];
    if (shape.root(s) || derived_[s] || std::ranges::find(batch, s) != batch.end()) {
      continue;
    }
    const Int128 set_bytes = Int128{estimate_[s]} * group_bytes_;
    if (!batch.empty() && limit.has_value() && bytes + set_bytes > allowance) {
      break;
    }
    bytes += set_bytes;
    batch.push_back(s);
  }
  return batch;
}

arrow::Status PartGroupingSetsOperator::MergeRollupSingleton(std::size_t set, std::size_t bucket,
                                                             bool chained) {
  // A complete chain keeps the two-key level alive. In a later batch only the
  // root is guaranteed to remain, and emitting it consumes its key chunks.
  std::size_t source = shape_.sources[set];
  std::span<const std::size_t> columns = shape_.columns[set];
  if (chained) {
    const auto level = std::ranges::find(shape_.rollup, set, &GroupingSetsShape::RollupLevel::set);
    ANTB1_CHECK(level != shape_.rollup.end());
    source = level->parent;
    columns = level->columns;
  }
  ARROW_ASSIGN_OR_RAISE(auto table, MakeSubtotal(set, true));
  for (std::size_t p = bucket; p < tables_[source].size(); p += GroupTable::kPartitions) {
    const auto& groups = *tables_[source][p];
    if (groups.num_groups() == 0) {
      continue;
    }
    if (emitted_[source]) {
      ARROW_ASSIGN_OR_RAISE(const auto snapshot, groups.uniques());
      ARROW_RETURN_NOT_OK(table->MergeProjected(
          groups, ProjectKeys(snapshot.batch, shape_.columns[set]), EveryGroup(groups)));
    } else {
      ARROW_RETURN_NOT_OK(table->MergeProjectedChunks(groups, columns));
    }
  }
  if (profile() != nullptr && table->num_groups() != 0) {
    profile()->Add("rollup_singleton_buckets", MetricUnit::kCount, 1);
  }
  tables_[set][bucket] = std::move(table);
  return arrow::Status::OK();
}

arrow::Status PartGroupingSetsOperator::DeriveBatch(const std::vector<std::size_t>& batch) {
  const GroupingSetsShape& shape = shape_;
  const std::size_t sets = shape.sets.size();
  std::size_t partitions = 1;
  for (const std::size_t r : roots_) {
    partitions = std::max(partitions, tables_[r].size());
  }
  std::vector<std::vector<std::optional<KeyBuckets>>> buckets(sets);
  for (const std::size_t s : batch) {
    buckets[s].resize(tables_[shape.sources[s]].size());
  }
  std::vector<std::size_t> active;
  std::size_t most_pending = 0;
  for (std::size_t p = 0; p < partitions; ++p) {
    const auto pending = std::ranges::count_if(batch, [&](std::size_t s) {
      const auto& root = tables_[shape.sources[s]];
      return derivation_[s] != Derivation::kSibling && p < root.size() &&
             root[p]->num_groups() != 0 && partial_[s][p] == nullptr;
    });
    if (pending > 0) {
      active.push_back(p);
      most_pending = std::max(most_pending, Narrow<std::size_t>(pending));
    }
  }
  // Schedule a complete rollup finest first, even when levels are independent. This keeps
  // the prebuilt subtotal at the start, so the remaining work stripes evenly across lanes.
  // Only a complete batch can retain every parent until its children are built.
  const bool complete_rollup = batch.size() == shape.rollup.size();
  const bool chained = chain_rollup_ && complete_rollup;
  // If the buckets alone leave workers idle, independent subtotals can read the same immutable
  // source chunks. A split set or an emitted root needs a shared key snapshot: keep that work
  // on one lane per bucket, since an Arrow Grouper reuses scratch in GetUniques().
  std::size_t lanes = 1;
  if (!chained && most_pending > 1 && active.size() < threads_ &&
      std::ranges::none_of(batch, [&](std::size_t s) {
        return emitted_[shape.sources[s]] || derivation_[s] == Derivation::kSplit;
      })) {
    lanes = std::min(threads_, most_pending);
  }
  if (profile() != nullptr) {
    if (chained) {
      profile()->Add("chained_sets", MetricUnit::kCount, Narrow<int64_t>(batch.size() - 1));
    }
    if (!active.empty()) {
      profile()->Max("subtotal_lanes", MetricUnit::kCount, Narrow<int64_t>(lanes));
    }
  }
  ARROW_RETURN_NOT_OK(
      ForEach(executor_, active.size() * lanes, [&](std::size_t task) -> arrow::Status {
        const auto p = active[task / lanes];
        for (const std::size_t r : roots_) {
          if (p >= tables_[r].size() || tables_[r][p]->num_groups() == 0) {
            continue;
          }
          const GroupTable& root = *tables_[r][p];
          std::optional<KeySnapshot> uniques;
          for (std::size_t i = task % lanes; i < batch.size(); i += lanes) {
            const auto s = complete_rollup ? shape.rollup[i].set : batch[i];
            if (shape.sources[s] != r || derivation_[s] == Derivation::kSibling ||
                partial_[s][p] != nullptr) {
              continue;
            }
            if (!uniques.has_value() && (emitted_[r] || derivation_[s] == Derivation::kSplit)) {
              ARROW_ASSIGN_OR_RAISE(auto snapshot, root.uniques());
              uniques.emplace(std::move(snapshot));
            }
            if (derivation_[s] == Derivation::kSplit) {
              ARROW_ASSIGN_OR_RAISE(buckets[s][p],
                                    SplitByKeys(Projected(uniques, s, root.num_groups()),
                                                GroupTable::kPartitions, pool_));
              continue;
            }
            ARROW_ASSIGN_OR_RAISE(auto table, MakeSubtotal(s, true));
            if (chained && i > 0) {
              const auto& level = shape.rollup[i];
              // The grand total can still reduce locally from the pair. The
              // singleton has no shard-local table and runs after the barrier.
              const auto parent = derivation_[level.parent] == Derivation::kSibling
                                      ? shape.rollup[i - 1].parent
                                      : level.parent;
              ARROW_RETURN_NOT_OK(table->MergeProjectedChunks(*partial_[parent][p], level.columns));
            } else if (emitted_[r]) {
              ARROW_RETURN_NOT_OK(table->MergeProjected(
                  root, Projected(uniques, s, root.num_groups()), EveryGroup(root)));
            } else {
              ARROW_RETURN_NOT_OK(table->MergeProjectedChunks(root, shape.columns[s]));
            }
            if (derivation_[s] != Derivation::kLocal) {
              ARROW_RETURN_NOT_OK(table->Partition());
            }
            partial_[s][p] = std::move(table);
          }
        }
        return arrow::Status::OK();
      }));
  // (b) The barrier: every partition is merged or split. (c) Per set and partition of its own keys,
  // in parallel: the final table gathers that partition from every root partition, in order.
  struct Final {
    std::size_t set = 0;
    std::size_t partition = 0;
  };
  std::vector<Final> finals;
  for (const std::size_t s : batch) {
    if (derivation_[s] == Derivation::kLocal) {
      tables_[s] = std::move(partial_[s]);
      for (auto& table : tables_[s]) {
        if (table == nullptr) {  // empty root bucket
          ARROW_ASSIGN_OR_RAISE(table, MakeSubtotal(s, false));
        }
      }
      continue;
    }
    const std::size_t own = shape.sets[s].empty() ? 1 : GroupTable::kPartitions;
    tables_[s].resize(own);
    for (std::size_t q = 0; q < own; ++q) {
      finals.push_back(Final{.set = s, .partition = q});
    }
  }
  ARROW_RETURN_NOT_OK(ForEach(executor_, finals.size(), [&](std::size_t i) -> arrow::Status {
    const auto [s, q] = finals[i];
    if (derivation_[s] == Derivation::kSibling) {
      return MergeRollupSingleton(s, q, chained);
    }
    const std::vector<std::unique_ptr<GroupTable>>& roots = tables_[shape.sources[s]];
    ARROW_ASSIGN_OR_RAISE(auto table, MakeSubtotal(s, false));
    for (std::size_t p = 0; p < roots.size(); ++p) {
      if (partial_[s][p] != nullptr) {
        ARROW_RETURN_NOT_OK(table->MergePartition(*partial_[s][p], q));
      } else if (buckets[s][p].has_value()) {
        ARROW_RETURN_NOT_OK(
            table->MergeProjected(*roots[p], buckets[s][p]->keys[q], buckets[s][p]->rows[q]));
      }
    }
    tables_[s][q] = std::move(table);
    return arrow::Status::OK();
  }));
  // The batch's sets are merged: their first merges go, their finalize errors come before their
  // rows, and a root nothing else merges from goes once its own rows are built.
  for (const std::size_t s : batch) {
    partial_[s].clear();
    derived_[s] = true;
    if (shape.sets[s].empty()) {
      ARROW_RETURN_NOT_OK(tables_[s].front()->EnsureGroup());  // a row even over no input
    }
    for (const auto& table : tables_[s]) {
      ARROW_RETURN_NOT_OK(table->CheckFinalize());
      groups_ += table->num_groups();
    }
    const std::size_t r = shape.sources[s];
    if (--pending_[r] == 0 && emitted_[r]) {
      tables_[r].clear();
    }
  }
  ++batches_;
  return arrow::Status::OK();
}

// An inner lookup maps every row to one non-null ID, even for an all-NULL tuple. Each ID
// occurs in just one merged bucket, so expanding the entire root is bounded by the lookup.
// Rebuild the logical keys before projecting any subtotal. Merge the states directly to
// preserve the sum and non-null count of an AVG.
arrow::Status PartGroupingSetsOperator::DecodeRoot() {
  const ProfileTimer timer(profile(), "decode_root");
  const auto root = roots_.front();
  const auto& labels = dictionary_->tuple_values;
  if (labels.size() != keys_.size()) {
    return arrow::Status::Invalid("rollup lookup dictionary was not prepared");
  }
  if (profile() != nullptr) {
    profile()->Max("group_key_dictionary_values", MetricUnit::kCount, labels.front().length());
  }
  auto& tables = tables_[root];
  ARROW_RETURN_NOT_OK(ForEach(executor_, tables.size(), [&](std::size_t p) -> arrow::Status {
    auto& encoded = tables[p];
    ARROW_ASSIGN_OR_RAISE(auto decoded, MakeSubtotal(root, false));
    if (encoded->num_groups() != 0) {
      ARROW_ASSIGN_OR_RAISE(const auto ids, encoded->uniques());
      PoolVector<std::uint32_t> from(pool_);
      ARROW_RETURN_NOT_OK(from.Resize(encoded->num_groups()));
      const std::span groups(from.data(), from.size());
      std::ranges::iota(groups, 0U);
      ARROW_RETURN_NOT_OK(DecodeGroups(*decoded, *encoded, ids.batch.values.front(), groups));
    }
    encoded = std::move(decoded);
    return arrow::Status::OK();
  }));
  dictionary_->tuple_values.clear();
  return arrow::Status::OK();
}

arrow::Status PartGroupingSetsOperator::Prepare() {
  const GroupingSetsShape& shape = shape_;
  if (dense_ctx_) {
    ARROW_RETURN_NOT_OK(KeyTableNoBadAlloc([&] { return MergeDense(*dense_ctx_); }));
    dense_ctx_.reset();
  } else {
    ARROW_RETURN_NOT_OK(Merge());
    scheduler_.reset();
    PartsDone();
    if (dictionary_) {
      ARROW_RETURN_NOT_OK(DecodeRoot());
    }
  }
  merged_ = true;
  rows_.assign(shape.sets.size(), {});
  emitted_.assign(shape.sets.size(), false);
  batches_ = 0;
  groups_ = 0;
  for (const std::size_t r : roots_) {
    if (shape.sets[r].empty()) {
      ARROW_RETURN_NOT_OK(tables_[r].front()->EnsureGroup());  // a row even over no input
    }
    // Every root's finalize errors before the first row, which a LIMIT may stop before.
    for (const auto& table : tables_[r]) {
      ARROW_RETURN_NOT_OK(table->CheckFinalize());
      groups_ += table->num_groups();
    }
  }
  const ProfileTimer derive(profile(), "derive");
  ARROW_ASSIGN_OR_RAISE(const auto first, Probe());
  if (profile() != nullptr) {
    profile()->Add("direct_sets", MetricUnit::kCount,
                   std::ranges::count(derivation_, Derivation::kSplit));
    profile()->Add("colocated_sets", MetricUnit::kCount,
                   std::ranges::count(derivation_, Derivation::kLocal));
  }
  // The first batch before the first row, so that without a memory limit (one batch) every set's
  // finalize errors come first.
  if (!first.empty()) {
    ARROW_RETURN_NOT_OK(DeriveBatch(first));
  }
  return arrow::Status::OK();
}

arrow::Result<Batch> PartGroupingSetsOperator::Next() {
  if (!opened_) {
    return arrow::Status::Invalid("part grouping sets: Next() before Open() or after Close()");
  }
  const GroupingSetsShape& shape = shape_;
  // A failure leaves the operator closed: its tables are not all made, so a later Next() fails
  // rather than read them.
  const auto failed = [this](arrow::Status status) {
    opened_ = false;
    return status;
  };
  if (!merged_) {
    if (auto status = Prepare(); !status.ok()) {
      return failed(std::move(status));
    }
  }
  for (; next_entry_ < shape.entries.size();
       ++next_entry_, next_partition_ = 0, next_batch_ = 0, built_ = 0) {
    const std::size_t s = shape.entries[next_entry_];
    if (!shape.root(s) && !derived_[s]) {  // the next batch, the sets after it waiting
      const ProfileTimer derive(profile(), "derive");
      if (auto status = DeriveBatch(NextBatch(next_entry_)); !status.ok()) {
        return failed(std::move(status));
      }
    }
    if (!emitted_[s] && rows_[s].empty()) {
      rows_[s].resize(tables_[s].size());
    }
    for (; next_partition_ < rows_[s].size(); ++next_partition_, next_batch_ = 0) {
      if (!emitted_[s] && next_partition_ == built_) {
        const ProfileTimer build(profile(), "build");
        ARROW_RETURN_NOT_OK(BuildRows(s));
      }
      std::vector<std::shared_ptr<arrow::RecordBatch>>& rows = rows_[s][next_partition_];
      if (next_batch_ < rows.size()) {
        // NULL in the source and NULL introduced by a grouping set are peers for a window.
        if (routing_key_) {
          partition_.bucket =
              SetRoutingKey(shape.sets[s], routing_key_).has_value()
                  ? next_partition_ % partition_.count
                  : FinishGroupKeyHash(MixGroupKeyHash(kGroupKeySeed, kNullGroupKeyHash)) &
                        (GroupTable::kPartitions - 1);
        }
        return Batch{.data = rows[next_batch_++], .selection = {}};
      }
      if (shape.last_entries[s] == next_entry_) {
        rows = {};  // gives the memory back
      }
    }
    emitted_[s] = true;
    if (shape.root(s) && pending_[s] == 0) {
      tables_[s].clear();  // nothing left to merge from it
    }
  }
  if (profile() != nullptr && batches_ > 0) {
    profile()->Add("set_batches", MetricUnit::kCount, batches_);
    profile()->Add("groups", MetricUnit::kCount, groups_);
    batches_ = 0;
    groups_ = 0;
  }
  return Batch{};
}

arrow::Status PartGroupingSetsOperator::BuildRows(std::size_t set) {
  // As PartGroupAggregateOperator::BuildRows: as many partitions as threads (one under memory
  // pressure), each table gone once its rows are built -- but a root's only once every set merged
  // from it is (its NextChunk moves out its first-seen keys alone: its key table and states stay).
  const bool pressure = budget_ != nullptr && budget_->under_pressure();
  const std::size_t wave = pressure ? 1 : std::max<std::size_t>(1, threads_);
  const bool keep = shape_.root(set) && pending_[set] > 0;
  // Sparse routed rollups can fit in one wave even when their physical bucket IDs
  // span several waves. Keep the IDs for emission, but give empty slots to real work.
  const bool routed = routing_key_.has_value() && !shape_.rollup.empty();
  std::array<std::size_t, GroupTable::kRollupBuckets> active;
  std::size_t count = 0;
  while (built_ < tables_[set].size() && count < wave) {
    const auto p = built_++;
    if (routed && wave > 1 && tables_[set][p]->num_groups() == 0) {
      if (!keep) {
        tables_[set][p].reset();
      }
    } else {
      active[count++] = p;
    }
  }
  if (routed && count > 0 && profile() != nullptr) {
    profile()->Add("rollup_build_waves", MetricUnit::kCount, 1);
  }
  return ForEach(executor_, count, [this, set, &active, keep](std::size_t i) -> arrow::Status {
    const std::size_t p = active[i];
    while (true) {
      ARROW_ASSIGN_OR_RAISE(auto chunk, tables_[set][p]->NextChunk(set_schemas_[set]));
      if (chunk == nullptr) {
        break;
      }
      ARROW_ASSIGN_OR_RAISE(auto rows,
                            SetRows(*chunk, shape_.sets[set], grouping_[set], schema_, pool_));
      rows_[set][p].push_back(std::move(rows));
    }
    if (!keep) {
      tables_[set][p].reset();
    }
    return arrow::Status::OK();
  });
}

arrow::Status PartGroupingSetsOperator::Close() {
  dense_ctx_.reset();
  scheduler_.reset();
  partial_.clear();
  tables_.clear();
  rows_.clear();
  emitted_.clear();
  next_entry_ = 0;
  next_partition_ = 0;
  next_batch_ = 0;
  built_ = 0;
  opened_ = false;
  return arrow::Status::OK();
}

// ---- PartTwoLevelAggregateOperator ----

namespace {

// The partitions the two-level aggregation merges through, which is not GroupTable::kPartitions:
// its inner tables are keyed by K and a distinct column together, so each lane's table grows as the
// count falls, and 32 cost q13 5% where the plain path gained. Measured per docs/adr/0014.
constexpr std::size_t kTwoLevelPartitions = 64;

// The summary of the sample's K hashes: every K with more than 1 / (2 * kTwoLevelPartitions) of the
// sample's inner groups is heavy (it would take more than half a fair partition's share).
constexpr std::size_t kHeavyCounters = 512;
constexpr double kHeavyShare = 1.0 / (2.0 * static_cast<double>(kTwoLevelPartitions));

// What every part builds its inner tables from.
struct InnerSpec {
  std::vector<plan::BoundColumn> keys;
  std::vector<plan::BoundColumn> distinct;
  std::vector<plan::AggregateCall> plain;
  int width = 0;
};

// One inner table per distinct column (keys K and the column, no calls), then the plain table (K,
// the plain calls) if there are plain calls. They keep no first-seen keys: the outer level reads
// their normalized keys, and no key it outputs is DOUBLE.
arrow::Result<std::vector<std::unique_ptr<GroupTable>>> MakeInnerTables(const InnerSpec& spec,
                                                                        arrow::MemoryPool* pool,
                                                                        MemoryBudget* budget,
                                                                        bool estimate,
                                                                        ProfileNode* profile) {
  const KeyTableOptions key_table{.estimate = estimate};
  std::vector<std::unique_ptr<GroupTable>> tables;
  for (const plan::BoundColumn& column : spec.distinct) {
    std::vector<plan::BoundColumn> keys = spec.keys;
    keys.push_back(column);
    ARROW_ASSIGN_OR_RAISE(auto table,
                          GroupTable::Make(std::move(keys), {}, spec.width, pool, budget,
                                           /*first_keys=*/false, kTwoLevelPartitions, key_table,
                                           GroupTableMode::kSeparate, profile));
    tables.push_back(std::move(table));
  }
  if (!spec.plain.empty()) {
    ARROW_ASSIGN_OR_RAISE(auto table,
                          GroupTable::Make(spec.keys, spec.plain, spec.width, pool, budget,
                                           /*first_keys=*/false, kTwoLevelPartitions, key_table,
                                           GroupTableMode::kSeparate, profile));
    tables.push_back(std::move(table));
  }
  return tables;
}

}  // namespace

bool TwoLevelAggregation(const std::vector<plan::BoundColumn>& keys,
                         const std::vector<plan::AggregateCall>& calls) {
  if (std::ranges::any_of(keys, [](const plan::BoundColumn& key) {
        return key.type == plan::LogicalType::kDouble;
      })) {
    return false;
  }
  const auto exact_integer = [](plan::LogicalType type) {
    return plan::IsInteger(type) && type != plan::LogicalType::kHugeInt;
  };
  bool distinct = false;
  for (const plan::AggregateCall& call : calls) {
    const std::optional<plan::LogicalType> input =
        call.arg.has_value() ? std::optional(call.arg->type) : std::nullopt;
    bool order_independent = false;
    if (call.kind == plan::AggKind::kCountDistinct) {
      order_independent =
          call.arg.has_value() && std::ranges::none_of(keys, [&](const plan::BoundColumn& key) {
            return key.index == call.arg->index;
          });
      distinct = true;
    } else if (call.kind == plan::AggKind::kCountStar || call.kind == plan::AggKind::kCount ||
               call.kind == plan::AggKind::kSumCounts) {
      order_independent = true;  // counts add exactly, and so do sums of them
    } else if (call.kind == plan::AggKind::kMin || call.kind == plan::AggKind::kMax) {
      // -0.0 and 0.0 compare equal: which one a DOUBLE MIN keeps depends on the order.
      order_independent = input.has_value() && *input != plan::LogicalType::kDouble;
    } else if (call.kind == plan::AggKind::kSum) {
      order_independent = input.has_value() && exact_integer(*input);
    } else if (call.kind == plan::AggKind::kAvg) {
      order_independent =
          input.has_value() && (exact_integer(*input) || *input == plan::LogicalType::kDate ||
                                *input == plan::LogicalType::kTimestamp);
    }
    if (!order_independent) {
      return false;
    }
  }
  return distinct;
}

PartTwoLevelAggregateOperator::PartTwoLevelAggregateOperator(
    PartPipeline pipeline, int64_t num_parts, int64_t sample_parts, int input_width,
    std::vector<plan::BoundColumn> keys, std::vector<plan::AggregateCall> aggregates,
    std::shared_ptr<arrow::Schema> schema, bool global)
    : pipeline_(std::make_shared<const PartPipeline>(std::move(pipeline))),
      num_parts_(num_parts),
      sample_parts_(sample_parts),
      input_width_(input_width),
      keys_(std::move(keys)),
      aggregates_(std::move(aggregates)),
      schema_(std::move(schema)),
      global_(global) {
  for (const plan::BoundColumn& key : keys_) {
    key_types_.push_back(key.type);
  }
  for (const plan::AggregateCall& call : aggregates_) {
    if (call.kind == plan::AggKind::kCountDistinct && call.arg.has_value()) {
      auto it = std::ranges::find_if(distinct_, [&](const plan::BoundColumn& column) {
        return column.index == call.arg->index;
      });
      if (it == distinct_.end()) {
        distinct_.push_back(*call.arg);
        it = distinct_.end() - 1;
      }
      slots_.push_back(
          OuterSlot{.distinct = true, .index = static_cast<std::size_t>(it - distinct_.begin())});
    } else {
      plain_.push_back(call);
      slots_.push_back(OuterSlot{.distinct = false, .index = plain_.size() - 1});
    }
  }
}

PartTwoLevelAggregateOperator::~PartTwoLevelAggregateOperator() = default;

arrow::Status PartTwoLevelAggregateOperator::Open(ExecContext& ctx) {
  ARROW_RETURN_NOT_OK(Close());
  if (!TwoLevelAggregation(keys_, aggregates_) || (global_ && !keys_.empty())) {
    return arrow::Status::Invalid("a two-level aggregation of calls it cannot run");
  }
  pool_ = ctx.pool;
  budget_ = ctx.budget;
  executor_ = ctx.executor;
  part_ctx_ = PartContext(ctx);
  knob_reads_ = ctx.knob_reads;
  window_ = MergeWindow(ctx);
  opened_ = true;
  return arrow::Status::OK();
}

PartitionLanes::Merge PartTwoLevelAggregateOperator::MergeOf(PartTables inner) {
  ANTB1_CHECK(inner->tables.size() == tables_.size());
  return [this, part = std::move(inner)](std::size_t p) -> arrow::Status {
    const std::vector<std::unique_ptr<GroupTable>>& tables = part->tables;
    for (std::size_t t = 0; t < tables.size(); ++t) {
      if (p < tables[t]->num_partitions()) {  // a plain table without keys has one partition
        ARROW_RETURN_NOT_OK(tables_[t][p]->MergePartition(*tables[t], p));
      }
    }
    return arrow::Status::OK();
  };
}

arrow::Status PartTwoLevelAggregateOperator::Outer(std::size_t partition) {
  ARROW_ASSIGN_OR_RAISE(auto outer,
                        OuterGroups::Make(key_types_, distinct_.size(), plain_, pool_, budget_));
  for (std::size_t t = 0; t < tables_.size(); ++t) {
    const std::unique_ptr<GroupTable> inner = std::move(tables_[t][partition]);  // freed here
    if (t < distinct_.size()) {
      ARROW_ASSIGN_OR_RAISE(const auto uniques, inner->uniques());
      ARROW_RETURN_NOT_OK(outer->AddDistinct(t, uniques.batch));
    } else {
      ARROW_RETURN_NOT_OK(outer->AddPlain(*inner));
    }
  }
  // Without keys the one group is heavy: its inner groups are in every partition.
  std::vector<bool> heavy(outer->num_groups(), keys_.empty());
  if (!keys_.empty() && !heavy_.empty()) {
    ARROW_ASSIGN_OR_RAISE(const std::vector<std::uint64_t> hashes, outer->Hashes());
    for (std::size_t g = 0; g < hashes.size(); ++g) {
      heavy[g] = std::ranges::binary_search(heavy_, hashes[g]);
    }
  }
  // The light groups' rows, in chunks of at most kMaxMergeChunk groups.
  const std::uint32_t groups = outer->num_groups();
  for (std::uint32_t begin = 0; begin < groups;) {
    const auto end = static_cast<std::uint32_t>(
        std::min<std::size_t>(groups, begin + GroupTable::kMaxMergeChunk));
    std::vector<std::uint32_t> chunk;
    chunk.reserve(end - begin);
    for (std::uint32_t g = begin; g < end; ++g) {
      (heavy[g] ? heavy_groups_[partition] : chunk).push_back(g);
    }
    if (!chunk.empty()) {
      ARROW_ASSIGN_OR_RAISE(auto batch, outer->Rows(begin, end, chunk, slots_, schema_, !global_));
      rows_[partition].push_back(std::move(batch));
    }
    begin = end;
  }
  outer_[partition] = std::move(outer);
  return arrow::Status::OK();
}

arrow::Status PartTwoLevelAggregateOperator::Aggregate() {
  const auto spec = std::make_shared<const InnerSpec>(
      InnerSpec{.keys = keys_, .distinct = distinct_, .plain = plain_, .width = input_width_});
  const std::size_t prefix = keys_.size();
  // The parts from `first` on. A sampled part hashes its K; the others are partitioned by the
  // heavy keys. Both on the worker, not on the merging thread.
  const auto run = [&](int64_t first, int64_t count,
                       std::shared_ptr<const std::vector<std::uint64_t>> heavy_keys) {
    auto task = [pipeline = pipeline_, part_ctx = part_ctx_, spec, first, prefix,
                 heavy = std::move(heavy_keys),
                 profile = profile()](int64_t i, const std::atomic<bool>& stop,
                                      PartReads& reads) -> arrow::Result<PartTables> {
      const ProfileTimer part_time(profile, "part_time");
      auto part = std::make_shared<InnerPart>();
      ARROW_ASSIGN_OR_RAISE(part->tables, MakeInnerTables(*spec, part_ctx.pool, part_ctx.budget,
                                                          /*estimate=*/true, profile));
      ARROW_RETURN_NOT_OK(RunPart(*pipeline, first + i, part_ctx, stop, reads,
                                  [&](const Batch& batch) -> arrow::Result<bool> {
                                    ARROW_ASSIGN_OR_RAISE(const auto rows,
                                                          Materialize(batch, part_ctx.pool));
                                    for (const auto& table : part->tables) {
                                      ARROW_RETURN_NOT_OK(table->Consume(*rows));
                                    }
                                    return true;
                                  }));
      if (heavy != nullptr) {
        for (const auto& table : part->tables) {
          ARROW_RETURN_NOT_OK(table->Partition(prefix, *heavy));
        }
      } else if (prefix > 0) {
        for (std::size_t t = 0; t < spec->distinct.size(); ++t) {
          ARROW_ASSIGN_OR_RAISE(const std::vector<std::uint64_t> hashes,
                                part->tables[t]->PrefixHashes(prefix));
          part->key_hashes.insert(part->key_hashes.end(), hashes.begin(), hashes.end());
        }
      }
      return part;
    };
    auto scheduler = std::make_unique<PartScheduler<PartTables>>(count, std::move(task), executor_,
                                                                 window_, budget_, knob_reads_);
    scheduler->set_profile(profile());
    return scheduler;
  };

  // Per inner table, one merged table per partition.
  tables_.clear();
  for (std::size_t p = 0; p < kTwoLevelPartitions; ++p) {
    ARROW_ASSIGN_OR_RAISE(auto made,
                          MakeInnerTables(*spec, pool_, budget_, /*estimate=*/false, profile()));
    tables_.resize(made.size());
    for (std::size_t t = 0; t < made.size(); ++t) {
      tables_[t].push_back(std::move(made[t]));
    }
  }

  // The sample: its parts in part order decide the heavy keys, then partition and merge.
  const int64_t sample = std::clamp<int64_t>(sample_parts_, 0, num_parts_);
  std::vector<PartTables> sampled;
  {
    auto scheduler = run(0, sample, nullptr);
    while (!scheduler->done()) {
      PartTables part;
      {
        const ProfileTimer wait(profile(), "wait");
        ARROW_ASSIGN_OR_RAISE(part, scheduler->Next());
      }
      sampled.push_back(std::move(part));
    }
  }
  heavy_.clear();
  if (keys_.empty()) {
    // The one outer group is heavy: every table spreads its groups by the hash of its column.
    ARROW_ASSIGN_OR_RAISE(heavy_, KeyHashes(arrow::compute::ExecBatch({}, 1)));
    TraceChoice(profile(), "runtime", "distinct_skew", plan::TraceOutcome::kApplied, "global_group",
                {{"sample_parts", sample}});
  } else {
    HeavyHitters summary(kHeavyCounters);
    for (const PartTables& part : sampled) {
      for (const std::uint64_t hash : part->key_hashes) {
        summary.Add(hash);
      }
      part->key_hashes = {};
    }
    heavy_ = summary.Above(kHeavyShare);
    TraceChoice(profile(), "runtime", "distinct_skew",
                heavy_.empty() ? plan::TraceOutcome::kRejected : plan::TraceOutcome::kApplied,
                heavy_.empty() ? "no_heavy_keys" : "spread_heavy_keys",
                {{"sample_parts", sample},
                 {"sampled", summary.count()},
                 {"counters", kHeavyCounters},
                 {"share_denominator", 2 * kTwoLevelPartitions},
                 {"heavy_keys", heavy_.size()}});
    if (profile() != nullptr) {
      profile()->Add("sample_parts", MetricUnit::kCount, sample);
      profile()->Add("heavy_keys", MetricUnit::kCount, static_cast<int64_t>(heavy_.size()));
    }
  }
  ARROW_RETURN_NOT_OK(ForEach(executor_, sampled.size(), [&](std::size_t i) -> arrow::Status {
    for (const auto& table : sampled[i]->tables) {
      ARROW_RETURN_NOT_OK(table->Partition(prefix, heavy_));
    }
    return arrow::Status::OK();
  }));
  // Every part merges in part order, each partition in its own lane: the sample's parts, then the
  // others, partitioned on their workers.
  PartitionLanes lanes(kTwoLevelPartitions, executor_, window_, budget_);
  lanes.set_profile(profile());
  int64_t index = 0;
  arrow::Status status;
  for (PartTables& part : sampled) {
    status = lanes.Add(index++, MergeOf(std::move(part)));  // the lanes free it once merged
    if (!status.ok()) {
      break;
    }
  }
  sampled.clear();
  if (status.ok()) {
    auto scheduler = run(sample, num_parts_ - sample,
                         std::make_shared<const std::vector<std::uint64_t>>(heavy_));
    // A part that runs out of memory runs again alone once the earlier parts are merged and freed.
    scheduler->set_before_retry([&lanes] { lanes.Wait(); });
    while (!scheduler->done()) {
      arrow::Result<PartTables> part = [&] {
        const ProfileTimer wait(profile(), "wait");
        return scheduler->Next();
      }();
      if (!part.ok()) {
        status = part.status();
        break;
      }
      status = lanes.Add(index++, MergeOf(*std::move(part)));
      if (!status.ok()) {
        break;
      }
    }
  }
  // A merge failure is of an earlier part than any failure of the scheduler seen after it.
  {
    const ProfileTimer tail(profile(), "lanes_tail");  // merging after the last part came
    ARROW_RETURN_NOT_OK(lanes.Finish());
  }
  ARROW_RETURN_NOT_OK(status);
  PartsDone();

  // The outer level, partitions in parallel; then the heavy K's groups across the partitions.
  outer_.clear();
  outer_.resize(kTwoLevelPartitions);
  heavy_groups_.assign(kTwoLevelPartitions, {});
  rows_.assign(kTwoLevelPartitions, {});
  {
    const ProfileTimer outer(profile(), "outer");
    ARROW_RETURN_NOT_OK(
        ForEach(executor_, kTwoLevelPartitions, [&](std::size_t p) { return Outer(p); }));
  }
  tables_.clear();
  ARROW_ASSIGN_OR_RAISE(heavy_table_,
                        OuterGroups::Make(key_types_, distinct_.size(), plain_, pool_, budget_));
  int64_t light = 0;
  for (std::size_t p = 0; p < kTwoLevelPartitions; ++p) {
    light += static_cast<int64_t>(outer_[p]->num_groups()) -
             static_cast<int64_t>(heavy_groups_[p].size());
    ARROW_RETURN_NOT_OK(heavy_table_->Merge(*outer_[p], heavy_groups_[p]));
    outer_[p].reset();  // gives the memory back
  }
  outer_.clear();
  heavy_groups_.clear();
  if (global_) {
    ARROW_RETURN_NOT_OK(heavy_table_->EnsureGroup());
  }
  // The light groups are finalized in Outer; the heavy ones only after every light row, which a
  // LIMIT may never read. No call TwoLevelAggregation accepts can fail today (its sums are of exact
  // integers), so this guards a wider rule.
  ARROW_RETURN_NOT_OK(heavy_table_->CheckFinalize());
  if (profile() != nullptr) {
    profile()->Add("groups", MetricUnit::kCount, light + heavy_table_->num_groups());
    profile()->Add("heavy_groups", MetricUnit::kCount, heavy_table_->num_groups());
  }
  return arrow::Status::OK();
}

arrow::Result<Batch> PartTwoLevelAggregateOperator::Next() {
  if (!opened_) {
    return arrow::Status::Invalid("two-level aggregate: Next() before Open() or after Close()");
  }
  if (!aggregated_) {
    ARROW_RETURN_NOT_OK(Aggregate());
    aggregated_ = true;
  }
  for (; next_partition_ < rows_.size(); ++next_partition_, next_rows_ = 0) {
    std::vector<std::shared_ptr<arrow::RecordBatch>>& rows = rows_[next_partition_];
    if (next_rows_ < rows.size()) {
      return Batch{.data = std::move(rows[next_rows_++]), .selection = {}};
    }
    rows = {};
  }
  const std::uint32_t groups = heavy_table_ == nullptr ? 0 : heavy_table_->num_groups();
  if (next_group_ < groups) {
    const std::uint32_t begin = next_group_;
    const auto end = static_cast<std::uint32_t>(
        std::min<std::size_t>(groups, begin + GroupTable::kMaxMergeChunk));
    next_group_ = end;
    std::vector<std::uint32_t> chunk(end - begin);
    std::ranges::iota(chunk, begin);
    ARROW_ASSIGN_OR_RAISE(auto rows,
                          heavy_table_->Rows(begin, end, chunk, slots_, schema_, !global_));
    return Batch{.data = std::move(rows), .selection = {}};
  }
  heavy_table_.reset();  // gives the memory back
  return Batch{};
}

arrow::Status PartTwoLevelAggregateOperator::Close() {
  knob_reads_ = nullptr;
  tables_.clear();
  outer_.clear();
  heavy_groups_.clear();
  rows_.clear();
  heavy_table_.reset();
  heavy_.clear();
  next_partition_ = 0;
  next_rows_ = 0;
  next_group_ = 0;
  aggregated_ = false;
  opened_ = false;
  return arrow::Status::OK();
}

// ---- PartTopNOperator ----

PartTopNOperator::PartTopNOperator(PartPipeline pipeline, int64_t num_parts,
                                   std::shared_ptr<arrow::Schema> schema,
                                   std::vector<plan::SortKey> keys, int64_t limit, int64_t offset,
                                   std::optional<LateColumns> late,
                                   std::optional<TopNPruning> pruning)
    : pipeline_(std::make_shared<const PartPipeline>(std::move(pipeline))),
      num_parts_(num_parts),
      schema_(std::move(schema)),
      keys_(std::move(keys)),
      limit_(limit),
      offset_(offset),
      late_(std::move(late)),
      pruning_(std::move(pruning)) {}

PartTopNOperator::~PartTopNOperator() = default;

arrow::Status PartTopNOperator::Open(ExecContext& ctx) {
  ARROW_RETURN_NOT_OK(Close());
  if (keys_.empty()) {
    return arrow::Status::Invalid("sort without keys");
  }
  if (limit_ < 1 || offset_ < 0) {
    return arrow::Status::Invalid("a top-N needs a positive LIMIT and no negative OFFSET");
  }
  pool_ = ctx.pool;
  scans_ = ctx.scans;
  executor_ = ctx.executor;
  batch_size_ = std::max<int64_t>(ctx.batch_size, 1);
  int64_t keep = 0;
  if (__builtin_add_overflow(limit_, offset_, &keep)) {
    keep = std::numeric_limits<int64_t>::max();
  }
  // The rows the parts keep: the narrow pipeline's with late columns.
  const std::shared_ptr<arrow::Schema>& rows_schema =
      late_.has_value() ? late_->narrow_schema : schema_;
  if (late_.has_value()) {
    const LateColumns& late = late_.value();
    if (late.table == nullptr || late.parts == nullptr || late.slots.empty() ||
        late.slots.size() != late.fields.size() || rows_schema == nullptr ||
        rows_schema->num_fields() != schema_->num_fields() || late.row_id < 0 ||
        late.row_id >= rows_schema->num_fields() ||
        rows_schema->field(late.row_id)->type()->id() != arrow::Type::INT64) {
      return arrow::Status::Invalid("a late top-N without its late columns");
    }
  }
  ARROW_ASSIGN_OR_RAISE(RowComparator comparator, RowComparator::Make(rows_schema, keys_));
  merged_ = std::make_unique<SortBuffer>(std::move(comparator), keep);
  memory_.Reset(ctx.budget);
  sorted_ = false;
  next_ = 0;
  end_ = 0;
  window_.reset();
  // Only with statistics of the first sort key is there anything to skip a part by.
  const bool prunes = pruning_.has_value() && pruning_->table != nullptr && pruning_->field >= 0 &&
                      pruning_->parts != nullptr;
  bound_ = prunes ? std::make_shared<Bound>() : nullptr;
  auto task = [pipeline = pipeline_, part_ctx = PartContext(ctx), schema = rows_schema,
               keys = keys_, keep, profile = profile(), pruning = pruning_,
               bound = bound_](int64_t part, const std::atomic<bool>& stop,
                               PartReads& reads) -> arrow::Result<PartBuffer> {
    const ProfileTimer part_time(profile, "part_time");
    ARROW_ASSIGN_OR_RAISE(RowComparator part_comparator, RowComparator::Make(schema, keys));
    auto rows =
        std::make_shared<PartRows>(SortBuffer(std::move(part_comparator), keep), part_ctx.budget);
    SortBuffer& buffer = rows->buffer;
    // A part none of whose rows can reach the rows merged so far is not read at all: no scan, no
    // decoding, no filtering. The bound only tightens, so a part skipped here would be skipped by
    // every later bound too.
    if (bound != nullptr && std::cmp_less(part, pruning->parts->size())) {
      std::optional<Int128> worst;
      {
        const std::scoped_lock lock(bound->mutex);
        worst = bound->value;
      }
      const std::optional<plan::PartStats> stats = pruning->table->part_stats(
          (*pruning->parts)[static_cast<std::size_t>(part)], pruning->field);
      if (worst.has_value() && stats.has_value() &&
          !PartMayBeat(*stats, keys.front(), *worst, profile)) {
        if (profile != nullptr) {
          profile->Add("pruned", MetricUnit::kCount, 1);
        }
        return rows;  // an empty buffer, which merges as nothing
      }
    }
    ARROW_RETURN_NOT_OK(RunPart(
        *pipeline, part, part_ctx, stop, reads, [&](const Batch& batch) -> arrow::Result<bool> {
          ARROW_ASSIGN_OR_RAISE(auto data, Materialize(batch, part_ctx.pool));
          ARROW_RETURN_NOT_OK(buffer.Add(std::move(data), part_ctx.pool));
          ARROW_RETURN_NOT_OK(rows->memory.Resize(buffer.memory_usage()));
          return true;
        }));
    ARROW_RETURN_NOT_OK(rows->memory.Resize(buffer.memory_usage() + buffer.sort_memory()));
    ARROW_RETURN_NOT_OK(buffer.Sort(part_ctx.pool));  // keeps the part's first `keep` rows
    ARROW_RETURN_NOT_OK(rows->memory.Resize(buffer.memory_usage()));
    return rows;
  };
  scheduler_ = std::make_unique<PartScheduler<PartBuffer>>(
      num_parts_, std::move(task), ctx.executor, MergeWindow(ctx), ctx.budget, ctx.knob_reads);
  scheduler_->set_profile(profile());
  return arrow::Status::OK();
}

arrow::Result<Batch> PartTopNOperator::Next() {
  if (merged_ == nullptr) {
    return arrow::Status::Invalid("top-N: Next() before Open() or after Close()");
  }
  if (!sorted_) {
    while (!scheduler_->done()) {
      PartBuffer part;
      {
        const ProfileTimer wait(profile(), "wait");
        ARROW_ASSIGN_OR_RAISE(part, scheduler_->Next());
      }
      const ProfileTimer merge(profile(), "merge");
      ARROW_RETURN_NOT_OK(merged_->Merge(part->buffer, pool_));  // after the earlier parts' rows
      if (bound_ != nullptr) {
        // The parts keep at most `keep` rows each, far too few to reach Add's own compaction
        // threshold, so the bound has to be asked for rather than waited for.
        ARROW_RETURN_NOT_OK(merged_->Tighten(pool_));
        const std::optional<Int128> worst = merged_->ThresholdKey();
        const std::scoped_lock lock(bound_->mutex);
        bound_->value = worst;
      }
      ARROW_RETURN_NOT_OK(memory_.Resize(merged_->memory_usage()));
    }
    scheduler_.reset();
    PartsDone();
    ARROW_RETURN_NOT_OK(memory_.Resize(merged_->memory_usage() + merged_->sort_memory()));
    ARROW_RETURN_NOT_OK(merged_->Sort(pool_));
    ARROW_RETURN_NOT_OK(memory_.Resize(merged_->memory_usage()));
    sorted_ = true;
    next_ = std::min(offset_, merged_->num_rows());
    int64_t end = 0;
    end_ = __builtin_add_overflow(next_, limit_, &end) ? merged_->num_rows()
                                                       : std::min(merged_->num_rows(), end);
  }
  if (next_ >= end_) {
    return Batch{};
  }
  const int64_t stop = end_ - next_ > batch_size_ ? next_ + batch_size_ : end_;
  if (late_.has_value()) {
    if (window_ == nullptr) {  // the whole window at once: its late columns in one fetch
      const int64_t begin = next_;
      ARROW_ASSIGN_OR_RAISE(auto narrow, merged_->Slice(begin, end_, pool_));
      ARROW_ASSIGN_OR_RAISE(window_, Fetch(*narrow, late_.value()));
      window_start_ = begin;
    }
    auto rows = window_->Slice(next_ - window_start_, stop - next_);
    next_ = stop;
    return Batch{.data = std::move(rows), .selection = {}};
  }
  ARROW_ASSIGN_OR_RAISE(auto rows, merged_->Slice(next_, stop, pool_));
  next_ = stop;
  return Batch{.data = std::move(rows), .selection = {}};
}

arrow::Result<std::shared_ptr<arrow::RecordBatch>> PartTopNOperator::Fetch(
    const arrow::RecordBatch& window, const LateColumns& late) {
  const ProfileTimer fetch(profile(), "late_fetch");
  const int64_t rows = window.num_rows();
  const auto& ids = static_cast<const arrow::Int64Array&>(*window.column(late.row_id));
  // The window's rows by part, the parts in order of their first row.
  std::vector<int64_t> ordinals;
  std::vector<std::vector<int64_t>> offsets;  // per part, the rows' positions in the part
  std::vector<std::vector<int64_t>> members;  // per part, the rows' positions in the window
  std::unordered_map<int64_t, std::size_t> group_of;
  for (int64_t r = 0; r < rows; ++r) {
    const int64_t id = ids.Value(r);
    const int64_t ordinal = RowIdOrdinal(id);
    if (ordinal < 0 || std::cmp_greater_equal(ordinal, late.parts->size())) {
      return arrow::Status::Invalid("a row id of part ", ordinal, " of ", late.parts->size());
    }
    const auto [it, added] = group_of.try_emplace(ordinal, ordinals.size());
    if (added) {
      ordinals.push_back(ordinal);
      offsets.emplace_back();
      members.emplace_back();
    }
    offsets[it->second].push_back(RowIdOffset(id));
    members[it->second].push_back(r);
  }
  // Where each window row lands when the parts' rows are put one part after another.
  std::vector<int64_t> order(static_cast<std::size_t>(rows));
  int64_t position = 0;
  for (const std::vector<int64_t>& part : members) {
    for (const int64_t r : part) {
      order[static_cast<std::size_t>(r)] = position++;
    }
  }
  if (profile() != nullptr) {
    profile()->Add("late_columns", MetricUnit::kCount, static_cast<int64_t>(late.slots.size()));
    profile()->Add("late_parts", MetricUnit::kCount, static_cast<int64_t>(ordinals.size()));
  }
  // One task per part and late column: the column of that part, then its rows.
  const std::size_t columns = late.slots.size();
  std::vector<std::shared_ptr<arrow::Array>> pieces(ordinals.size() * columns);
  arrow::compute::ExecContext kernels(pool_);
  ARROW_RETURN_NOT_OK(ForEach(executor_, pieces.size(), [&](std::size_t task) -> arrow::Status {
    const std::size_t part = task / columns;
    const std::size_t column = task % columns;
    ARROW_ASSIGN_OR_RAISE(
        auto reader, late.table->ScanPart((*late.parts)[static_cast<std::size_t>(ordinals[part])],
                                          {late.fields[column]}, batch_size_, pool_, scans_));
    arrow::ArrayVector read;
    while (true) {
      std::shared_ptr<arrow::RecordBatch> batch;
      ARROW_RETURN_NOT_OK(reader->ReadNext(&batch));
      if (batch == nullptr) {
        break;
      }
      read.push_back(batch->column(0));
    }
    ARROW_RETURN_NOT_OK(reader->Close());
    if (read.empty()) {
      return arrow::Status::IOError("part ", ordinals[part], " has no rows to fetch");
    }
    ARROW_ASSIGN_OR_RAISE(
        auto whole, read.size() == 1 ? arrow::Result<std::shared_ptr<arrow::Array>>(read.front())
                                     : arrow::Concatenate(read, pool_));
    arrow::Int64Builder indices(pool_);
    ARROW_RETURN_NOT_OK(indices.AppendValues(offsets[part]));
    ARROW_ASSIGN_OR_RAISE(auto positions, indices.Finish());
    arrow::compute::ExecContext task_kernels(pool_);
    ARROW_ASSIGN_OR_RAISE(
        const arrow::Datum taken,
        arrow::compute::Take(whole, positions, arrow::compute::TakeOptions::BoundsCheck(),
                             &task_kernels));
    pieces[task] = taken.make_array();
    return arrow::Status::OK();
  }));
  arrow::ArrayVector out = window.columns();
  arrow::Int64Builder order_builder(pool_);
  ARROW_RETURN_NOT_OK(order_builder.AppendValues(order));
  ARROW_ASSIGN_OR_RAISE(auto window_order, order_builder.Finish());
  for (std::size_t column = 0; column < columns; ++column) {
    arrow::ArrayVector parts;
    parts.reserve(ordinals.size());
    for (std::size_t part = 0; part < ordinals.size(); ++part) {
      parts.push_back(pieces[(part * columns) + column]);
    }
    std::shared_ptr<arrow::Array> joined;
    if (parts.empty()) {
      ARROW_ASSIGN_OR_RAISE(
          joined, arrow::MakeEmptyArray(schema_->field(late.slots[column])->type(), pool_));
    } else if (parts.size() == 1) {
      joined = parts.front();
    } else {
      ARROW_ASSIGN_OR_RAISE(joined, arrow::Concatenate(parts, pool_));
    }
    ARROW_ASSIGN_OR_RAISE(
        const arrow::Datum placed,
        arrow::compute::Take(joined, window_order, arrow::compute::TakeOptions::NoBoundsCheck(),
                             &kernels));
    out[static_cast<std::size_t>(late.slots[column])] = placed.make_array();
  }
  return arrow::RecordBatch::Make(schema_, rows, std::move(out));
}

arrow::Status PartTopNOperator::Close() {
  scheduler_.reset();
  merged_.reset();
  window_.reset();
  bound_.reset();  // a task still running holds its own reference
  scans_.reset();
  memory_.Release();
  return arrow::Status::OK();
}

}  // namespace antb1::exec
