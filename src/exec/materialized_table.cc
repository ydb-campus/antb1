#include "materialized_table.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include <arrow/array.h>
#include <arrow/record_batch.h>
#include <arrow/scalar.h>
#include <arrow/status.h>
#include <arrow/type.h>
#include <arrow/util/byte_size.h>

#include "antb1/common/narrow.h"

#include "group_vector.h"

namespace antb1::exec {

// The snapshot owns its reservations. An open reader can outlive the table's current fill.
struct MaterializedTable::Batches {
  explicit Batches(MemoryBudget* budget) {
    payload.Reset(budget);
    index.Reset(budget);
  }
  MemoryReservation payload;
  MemoryReservation index;
  arrow::RecordBatchVector rows;
};

// Project only the next slice. Readers share the immutable index and keep independent cursors.
class MaterializedTable::BatchesReader final : public arrow::RecordBatchReader {
 public:
  BatchesReader(std::shared_ptr<arrow::Schema> schema, std::shared_ptr<const Batches> batches,
                std::vector<int> fields, int64_t batch_size, int key,
                std::shared_ptr<arrow::Scalar> value)
      : schema_(std::move(schema)),
        batches_(std::move(batches)),
        fields_(std::move(fields)),
        batch_size_(batch_size),
        key_(key),
        value_(std::move(value)) {}

  [[nodiscard]] std::shared_ptr<arrow::Schema> schema() const override { return schema_; }

  arrow::Status ReadNext(std::shared_ptr<arrow::RecordBatch>* out) override {
    while (next_ < batches_->rows.size()) {
      const auto& batch = batches_->rows[next_];
      if (offset_ == 0 && value_ != nullptr) {
        // Split aggregate producers emit batches for a single key.
        ARROW_ASSIGN_OR_RAISE(auto actual, batch->column(key_)->GetScalar(0));
        if (!actual->Equals(*value_)) {
          ++next_;
          continue;
        }
      }
      const int64_t length = std::min(batch_size_, batch->num_rows() - offset_);
      arrow::ArrayVector columns;
      columns.reserve(fields_.size());
      for (const int field : fields_) {
        columns.push_back(batch->column(field)->Slice(offset_, length));
      }
      *out = arrow::RecordBatch::Make(schema_, length, std::move(columns));
      offset_ += length;
      if (offset_ == batch->num_rows()) {
        ++next_;
        offset_ = 0;
      }
      return arrow::Status::OK();
    }
    *out = nullptr;
    return arrow::Status::OK();
  }

 private:
  std::shared_ptr<arrow::Schema> schema_;
  std::shared_ptr<const Batches> batches_;
  std::vector<int> fields_;
  int64_t batch_size_;
  int key_;
  std::shared_ptr<arrow::Scalar> value_;
  std::size_t next_ = 0;
  int64_t offset_ = 0;
};

void MaterializedTable::Reset(MemoryBudget* budget) {
  const std::scoped_lock lock(mutex_);
  batches_ = std::make_shared<Batches>(budget);
  rows_ = 0;
  filled_ = false;
}

arrow::Result<bool> MaterializedTable::TryAppend(std::shared_ptr<arrow::RecordBatch> batch) {
  const std::scoped_lock lock(mutex_);
  if (batches_ == nullptr || filled_) {
    return arrow::Status::Invalid("a shared sub-plan is not being filled");
  }
  if (batch->num_rows() == 0) {
    return true;
  }
  // Arrow counts the referenced buffers. Also account for the retained batch and its per-column
  // metadata, and reserve the actual pointer-vector capacity as it grows.
  constexpr auto kChunkBytes = static_cast<int64_t>(sizeof(arrow::RecordBatch));
  constexpr auto kColumnBytes =
      static_cast<int64_t>(sizeof(arrow::ArrayData) + sizeof(std::shared_ptr<arrow::Array>));
  const int64_t metadata = kChunkBytes + (int64_t{batch->num_columns()} * kColumnBytes);
  const int64_t bytes = arrow::util::TotalBufferSize(*batch);
  auto& storage = *batches_;
  constexpr auto kEntryBytes = static_cast<int64_t>(sizeof(std::shared_ptr<arrow::RecordBatch>));
  const auto remaining = [&] {
    return kMaxBytes - storage.payload.bytes() - storage.index.bytes();
  };
  if (bytes > remaining() - metadata - kEntryBytes) {
    return false;
  }
  const auto grown = ReserveGroupVector(storage.rows, storage.rows.size() + 1, storage.index);
  if (grown.IsOutOfMemory() || bytes > remaining() - metadata) {
    return false;
  }
  ARROW_RETURN_NOT_OK(grown);
  const auto retained = storage.payload.Resize(storage.payload.bytes() + bytes + metadata);
  if (retained.IsOutOfMemory()) {
    return false;
  }
  ARROW_RETURN_NOT_OK(retained);
  storage.rows.push_back(std::move(batch));
  rows_ += storage.rows.back()->num_rows();
  return true;
}

void MaterializedTable::Release() {
  const std::scoped_lock lock(mutex_);
  batches_.reset();
  rows_ = 0;
  filled_ = false;
}

void MaterializedTable::Finish() {
  const std::scoped_lock lock(mutex_);
  filled_ = batches_ != nullptr;
}

std::optional<int64_t> MaterializedTable::exact_row_count() const {
  const std::scoped_lock lock(mutex_);
  // Only once filled: before that it is not that the table has no rows, it is that nobody knows,
  // and a planner that read 0 would make decisions from a number that is about to change.
  return filled_ ? std::optional<int64_t>(rows_) : std::nullopt;
}

arrow::Result<std::unique_ptr<arrow::RecordBatchReader>> MaterializedTable::DoScan(
    const std::vector<int>& fields, int64_t batch_size, arrow::MemoryPool* /*pool*/,
    const std::shared_ptr<plan::ScanContext>& /*context*/) const {
  return ProjectBatches(fields, batch_size);
}

arrow::Result<std::unique_ptr<arrow::RecordBatchReader>> MaterializedTable::ProjectBatches(
    const std::vector<int>& fields, int64_t batch_size, int key,
    std::shared_ptr<arrow::Scalar> value) const {
  if (batch_size <= 0) {
    return arrow::Status::Invalid("shared scan batch size must be positive");
  }
  std::shared_ptr<const Batches> batches;
  {
    const std::scoped_lock lock(mutex_);
    if (!filled_) {
      return arrow::Status::Invalid("a shared sub-plan was read before it was computed");
    }
    batches = batches_;
  }
  arrow::FieldVector out_fields;
  out_fields.reserve(fields.size());
  for (const int field : fields) {
    if (field < 0 || field >= schema_->num_fields()) {
      return arrow::Status::Invalid("no field ", field, " of a shared sub-plan");
    }
    out_fields.push_back(schema_->field(field));
  }
  return std::make_unique<BatchesReader>(arrow::schema(std::move(out_fields)), std::move(batches),
                                         fields, batch_size, key, std::move(value));
}

}  // namespace antb1::exec
