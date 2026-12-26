#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <utility>

#include <arrow/api.h>

#include "antb1/common/check.h"
#include "antb1/common/int128.h"
#include "antb1/exec/memory_budget.h"
#include "antb1/exec/operator.h"
#include "antb1/exec/profile.h"

#include "decimal.h"
#include "group_table.h"
#include "group_vector.h"
#include "part_operators.h"
#include "part_scheduler.h"

namespace antb1::exec {
namespace {

struct SumRun {
  int64_t key;
  Int128 sum = 0;
  bool valid = false;
};

// The pool accounts for the arrays. Charge the retained batch references as well,
// both in worker results and while the consumer waits for all parts to validate.
struct SumBatches {
  MemoryReservation memory;
  arrow::RecordBatchVector batches;

  arrow::Status Keep(std::shared_ptr<arrow::RecordBatch> batch) {
    ARROW_RETURN_NOT_OK(ReserveGroupVector(batches, batches.size() + 1, memory));
    batches.push_back(std::move(batch));
    return arrow::Status::OK();
  }
};

// Only the two ends of a part can meet the same key in another part. With just one
// run, keep it in last alone, so it can extend across any number of part boundaries.
struct SumPart {
  std::optional<SumRun> first;
  std::optional<SumRun> last;
  SumBatches interior;
  int64_t rows = 0;
  bool ordered = true;
};

// BIGINT and narrow DECIMAL inputs both sum to a decimal128 physical column, with
// the result scale already set by the binder. Keep the output in pool-backed chunks.
class SumRows {
 public:
  SumRows(const std::shared_ptr<arrow::Schema>& schema, arrow::MemoryPool* pool,
          MemoryBudget* budget, SumBatches& output)
      : schema_(schema), keys_(pool), totals_(schema->field(1)->type(), pool), output_(output) {
    output_.memory.Reset(budget);
  }

  arrow::Status Append(const SumRun& run) {
    ARROW_RETURN_NOT_OK(keys_.Append(run.key));
    if (run.valid) {
      ARROW_RETURN_NOT_OK(totals_.Append(FromInt128(run.sum)));
    } else {
      ARROW_RETURN_NOT_OK(totals_.AppendNull());
    }
    if (std::cmp_equal(keys_.length(), GroupTable::kMaxMergeChunk)) {
      return Flush();
    }
    return arrow::Status::OK();
  }

  // Only membership is observable. Pack small worker tails with the boundary runs
  // to avoid a join-build task per tiny part, keeping larger batches zero-copy.
  arrow::Status AppendBatch(std::shared_ptr<arrow::RecordBatch> batch) {
    constexpr int64_t kMinBatchRows = 1024;
    const auto count = batch->num_rows();
    if (count >= kMinBatchRows) {
      return output_.Keep(std::move(batch));
    }
    if (std::cmp_greater_equal(keys_.length() + count, GroupTable::kMaxMergeChunk)) {
      ARROW_RETURN_NOT_OK(Flush());
    }
    ARROW_RETURN_NOT_OK(
        keys_.AppendArraySlice(arrow::ArraySpan(*batch->column(0)->data()), 0, count));
    return totals_.AppendArraySlice(arrow::ArraySpan(*batch->column(1)->data()), 0, count);
  }

  arrow::Status Flush() {
    const auto count = keys_.length();
    if (count != 0) {
      ARROW_ASSIGN_OR_RAISE(auto keys, keys_.Finish());
      ARROW_ASSIGN_OR_RAISE(auto totals, totals_.Finish());
      return output_.Keep(arrow::RecordBatch::Make(schema_, count, {keys, totals}));
    }
    return arrow::Status::OK();
  }

 private:
  const std::shared_ptr<arrow::Schema>& schema_;
  arrow::Int64Builder keys_;
  arrow::Decimal128Builder totals_;
  SumBatches& output_;
};

arrow::Result<bool> ConsumeRuns(const arrow::Array& key, const arrow::Array& value, SumPart& part,
                                SumRows& interior) {
  // Check the actual row count too. At most INT64_MAX signed 64-bit addends
  // fit in both Int128 and DECIMAL(38, scale), in any accumulation order.
  if (key.type_id() != arrow::Type::INT64 || key.null_count() != 0 ||
      (value.type_id() != arrow::Type::INT64 && value.type_id() != arrow::Type::DECIMAL64) ||
      __builtin_add_overflow(part.rows, key.length(), &part.rows)) {
    return false;
  }
  const auto* keys = static_cast<const arrow::Int64Array&>(key).raw_values();
  // DECIMAL64 stores the signed, unscaled value as eight bytes of fixed-size binary.
  constexpr int64_t kStride = sizeof(int64_t);
  const auto* values = value.data()->GetValues<std::uint8_t>(1, 0);
  for (int64_t i = 0; i < key.length(); ++i) {
    if (!part.last || keys[i] != part.last->key) {
      if (part.last) {
        if (keys[i] < part.last->key) {
          return false;
        }
        if (!part.first) {
          part.first = part.last;
        } else {
          ARROW_RETURN_NOT_OK(interior.Append(*part.last));
        }
      }
      part.last = SumRun{.key = keys[i]};
    }
    if (value.IsValid(i)) {
      int64_t unscaled = 0;
      std::memcpy(&unscaled, values + ((value.offset() + i) * kStride), sizeof(unscaled));
      part.last->sum += unscaled;
      part.last->valid = true;
    }
  }
  return true;
}

}  // namespace

arrow::Result<bool> PartGroupAggregateOperator::TryOrderedSum(const ExecContext& ctx) {
  const auto& arg = aggregates_.front().arg;
  ANTB1_CHECK(arg.has_value());
  auto run = [this, part_ctx = PartContext(ctx), key = keys_.front().index, value = arg->index](
                 int64_t index, const std::atomic<bool>& stop,
                 PartReads& reads) -> arrow::Result<SumPart> {
    const ProfileTimer part_time(profile(), "part_time");
    SumPart part;
    SumRows interior(schema_, pool_, budget_, part.interior);
    ARROW_RETURN_NOT_OK(RunPart(
        *pipeline_, index, part_ctx, stop, reads, [&](const Batch& batch) -> arrow::Result<bool> {
          ARROW_ASSIGN_OR_RAISE(auto rows, Materialize(batch, pool_));
          ARROW_ASSIGN_OR_RAISE(
              part.ordered, ConsumeRuns(*rows->column(key), *rows->column(value), part, interior));
          return part.ordered;
        }));
    ARROW_RETURN_NOT_OK(interior.Flush());
    return part;
  };

  // Min/max metadata suggests order, but cannot prove it. Keep all output and knob reads
  // private until each part and every boundary have passed the check, in scan order.
  PartReads staged;
  PartScheduler<SumPart> scheduler(num_parts_, std::move(run), executor_, window_, budget_,
                                   &staged);
  scheduler.set_profile(profile());
  SumBatches ready;
  SumRows boundaries(schema_, pool_, budget_, ready);
  std::optional<SumRun> pending;
  int64_t rows = 0;
  while (!scheduler.done()) {
    ARROW_ASSIGN_OR_RAISE(auto part, scheduler.Next());
    if (!part.ordered || __builtin_add_overflow(rows, part.rows, &rows)) {
      return false;
    }
    if (!part.last) {
      continue;
    }
    const auto& head = part.first ? *part.first : *part.last;
    if (pending && pending->key > head.key) {
      return false;
    }
    if (pending && pending->key == head.key) {
      pending->sum += head.sum;
      pending->valid = pending->valid || head.valid;
    } else {
      if (pending) {
        ARROW_RETURN_NOT_OK(boundaries.Append(*pending));
      }
      pending = head;
    }
    if (part.first) {
      ARROW_RETURN_NOT_OK(boundaries.Append(*pending));
      pending = part.last;
      for (auto& batch : part.interior.batches) {
        ARROW_RETURN_NOT_OK(boundaries.AppendBatch(std::move(batch)));
      }
    }
  }
  if (pending) {
    ARROW_RETURN_NOT_OK(boundaries.Append(*pending));
  }
  ARROW_RETURN_NOT_OK(boundaries.Flush());
  // A failed publication replays the hash path, which counts its own groups.
  rows_.push_back(std::move(ready.batches));
  ordered_memory_.emplace(std::move(ready.memory));
  built_ = rows_.size();
  if (profile() != nullptr) {
    int64_t groups = 0;
    for (const auto& batch : rows_.back()) {
      groups += batch->num_rows();
    }
    profile()->AddNoThrow("groups", MetricUnit::kCount, groups);
  }
  staged.Commit(knob_reads_);
  return true;
}

}  // namespace antb1::exec
