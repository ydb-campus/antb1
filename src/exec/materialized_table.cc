#include "materialized_table.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <arrow/array.h>
#include <arrow/builder.h>
#include <arrow/record_batch.h>
#include <arrow/scalar.h>
#include <arrow/status.h>
#include <arrow/type.h>
#include <arrow/util/byte_size.h>
#include <arrow/util/decimal.h>

#include "antb1/common/narrow.h"
#include "antb1/exec/join_table.h"

#include "gather.h"
#include "group_vector.h"
#include "key_table.h"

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
  std::optional<RankNeighborLayout> rank_layout;
};

// Project only the next slice. Readers share the immutable index and keep independent cursors.
class MaterializedTable::BatchesReader final : public arrow::RecordBatchReader {
 public:
  BatchesReader(std::shared_ptr<arrow::Schema> schema, std::shared_ptr<const Batches> batches,
                std::vector<int> fields, int64_t batch_size, int key,
                std::shared_ptr<arrow::Scalar> value, std::size_t begin, std::size_t end)
      : schema_(std::move(schema)),
        batches_(std::move(batches)),
        fields_(std::move(fields)),
        batch_size_(batch_size),
        key_(key),
        value_(std::move(value)),
        next_(begin),
        end_(end) {}

  [[nodiscard]] std::shared_ptr<arrow::Schema> schema() const override { return schema_; }

  arrow::Status ReadNext(std::shared_ptr<arrow::RecordBatch>* out) override {
    while (next_ < end_) {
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
  std::size_t next_;
  std::size_t end_;
  int64_t offset_ = 0;
};

class MaterializedTable::RankNeighborReader final : public arrow::RecordBatchReader {
 public:
  RankNeighborReader(std::shared_ptr<arrow::Schema> schema, std::shared_ptr<const Batches> batches,
                     std::vector<RankNeighborField> fields, std::vector<int> partition_fields,
                     int width, int first_distance, int64_t rows, int64_t batch_size,
                     arrow::MemoryPool* pool)
      : schema_(std::move(schema)),
        batches_(std::move(batches)),
        fields_(std::move(fields)),
        partition_fields_(std::move(partition_fields)),
        width_(width),
        first_distance_(first_distance),
        rows_(Narrow<std::size_t>(rows)),
        batch_size_(std::min(batch_size, int64_t{64} * 1024)),
        pool_(pool),
        positions_(pool),
        refs_{PoolVector<JoinRowRef>(pool), PoolVector<JoinRowRef>(pool),
              PoolVector<JoinRowRef>(pool)} {
    memory_.Reset(batches_->payload.budget());
  }

  arrow::Status Init() {
    if (rows_ == 0) {
      return arrow::Status::OK();
    }
    using PartitionColumn = std::span<const arrow::Array* const>;
    const auto partition_bytes =
        Narrow<int64_t>(partition_fields_.size()) * Narrow<int64_t>(sizeof(PartitionColumn));
    ARROW_RETURN_NOT_OK(
        memory_.Resize(ChunkColumns::MemoryUsage(batches_->rows.size(), width_) + partition_bytes));
    columns_ = ChunkColumns(batches_->rows, width_);
    partition_columns_.reserve(partition_fields_.size());
    for (const int field : partition_fields_) {
      partition_columns_.push_back(columns_.column(field));
    }
    ARROW_RETURN_NOT_OK(positions_.Resize(rows_));
    const auto capacity = std::min(rows_, Narrow<std::size_t>(batch_size_));
    for (auto& refs : refs_) {
      ARROW_RETURN_NOT_OK(refs.Resize(capacity));
    }
    std::size_t at = 0;
    for (std::size_t chunk = 0; chunk < batches_->rows.size(); ++chunk) {
      const auto count = batches_->rows[chunk]->num_rows();
      for (int64_t row = 0; row < count; ++row) {
        positions_[at++] = {.chunk = Narrow<std::uint32_t>(chunk),
                            .row = Narrow<std::uint32_t>(row)};
      }
    }
    return arrow::Status::OK();
  }

  [[nodiscard]] std::shared_ptr<arrow::Schema> schema() const override { return schema_; }

  arrow::Status ReadNext(std::shared_ptr<arrow::RecordBatch>* out) override {
    return KeyTableNoBadAlloc([&] -> arrow::Status {
      if (next_ == rows_) {
        *out = nullptr;
        return arrow::Status::OK();
      }
      const auto& layout = batches_->rank_layout;
      if (!layout) {
        return arrow::Status::Invalid("rank neighbors require a finished layout");
      }
      std::size_t count = 0;
      while (next_ < rows_ && count < Narrow<std::size_t>(batch_size_)) {
        const auto row = next_++;
        const auto origin = positions_[row];
        const auto first = layout->Neighbor(row, first_distance_);
        const auto last = layout->Neighbor(row, first_distance_ + 2);
        if (!first || !last || std::ranges::any_of(partition_columns_, [&](const auto column) {
              return column[origin.chunk]->IsNull(origin.row);
            })) {
          continue;
        }
        // Both endpoints are inside the partition, so the intermediate rank is present too.
        const auto center = layout->order[Narrow<std::size_t>(
            static_cast<int64_t>(layout->positions[row]) + first_distance_ + 1)];
        refs_[0][count] = positions_[*first];
        refs_[1][count] = positions_[center];
        refs_[2][count++] = positions_[*last];
      }
      if (count == 0) {
        *out = nullptr;
        return arrow::Status::OK();
      }
      arrow::ArrayVector values;
      values.reserve(fields_.size());
      for (std::size_t i = 0; i < fields_.size(); ++i) {
        ARROW_ASSIGN_OR_RAISE(auto gathered,
                              Gather(fields_[i], schema_->field(Narrow<int>(i)), count));
        values.push_back(std::move(gathered));
      }
      *out = arrow::RecordBatch::Make(schema_, Narrow<int64_t>(count), std::move(values));
      return arrow::Status::OK();
    });
  }

 private:
  arrow::Result<std::shared_ptr<arrow::Array>> Gather(const RankNeighborField& field,
                                                      const std::shared_ptr<arrow::Field>& output,
                                                      std::size_t count) const {
    const auto& refs = refs_[Narrow<std::size_t>(field.distance - first_distance_)];
    const auto arrays = columns_.column(field.source);
    if (field.rank_shift != 0) {
      arrow::Int64Builder builder(pool_);
      ARROW_RETURN_NOT_OK(builder.Reserve(Narrow<int64_t>(count)));
      for (const auto& ref : std::span(refs.data(), count)) {
        const auto& ranks = static_cast<const arrow::Int64Array&>(*arrays[ref.chunk]);
        builder.UnsafeAppend(ranks.Value(ref.row) + field.rank_shift);
      }
      return builder.Finish();
    }
    ARROW_ASSIGN_OR_RAISE(auto builder, arrow::MakeBuilder(output->type(), pool_));
    ARROW_RETURN_NOT_OK((GatherRows<false, JoinRowRef>(arrays, {refs.data(), count}, *builder)));
    return builder->Finish();
  }

  std::shared_ptr<arrow::Schema> schema_;
  std::shared_ptr<const Batches> batches_;
  std::vector<RankNeighborField> fields_;
  std::vector<int> partition_fields_;
  int width_;
  int first_distance_;
  std::size_t rows_;
  int64_t batch_size_;
  arrow::MemoryPool* pool_;
  MemoryReservation memory_;
  ChunkColumns columns_;
  std::vector<std::span<const arrow::Array* const>> partition_columns_;
  PoolVector<JoinRowRef> positions_;
  std::array<PoolVector<JoinRowRef>, 3> refs_;
  std::size_t next_ = 0;
};

void MaterializedTable::Reset(MemoryBudget* budget, arrow::MemoryPool* pool) {
  const std::scoped_lock lock(mutex_);
  batches_ = std::make_shared<Batches>(budget);
  if (rank_neighbors_enabled_ && rank_keys_) {
    batches_->rank_layout.emplace(rank_keys_->rank_id, pool);
  }
  rows_ = 0;
  filled_ = false;
}

arrow::Result<MaterializedTable::AppendResult> MaterializedTable::TryAppend(
    std::shared_ptr<arrow::RecordBatch> batch, int64_t max_bytes) {
  const std::scoped_lock lock(mutex_);
  if (batches_ == nullptr || filled_) {
    return arrow::Status::Invalid("a shared sub-plan is not being filled");
  }
  if (batch->num_rows() == 0) {
    return AppendResult::kAppended;
  }
  if (parallel_decimal_columns_) {
    // At most INT64_MAX summands fitting int64 cannot overflow Int128 in any partition or
    // merge order. Decline the speculative plan if the actual values do not prove that.
    for (const int column : *parallel_decimal_columns_) {
      if (column < 0 || column >= batch->num_columns()) {
        return AppendResult::kDecimalBound;
      }
      const auto& array = *batch->column(column);
      if (array.type_id() != arrow::Type::DECIMAL128) {
        return AppendResult::kDecimalBound;
      }
      const auto& decimals = static_cast<const arrow::Decimal128Array&>(array);
      for (int64_t row = 0; row < decimals.length(); ++row) {
        if (decimals.IsValid(row)) {
          const arrow::Decimal128 value(decimals.GetValue(row));
          const auto sign = (value.low_bits() >> 63U) == 0 ? 0 : -1;
          if (value.high_bits() != sign) {
            return AppendResult::kDecimalBound;
          }
        }
      }
    }
  }
  // Arrow counts the referenced buffers. Also account for the retained batch and its per-column
  // metadata, and reserve the actual pointer-vector capacity as it grows.
  constexpr auto kChunkBytes = Narrow<int64_t>(sizeof(arrow::RecordBatch));
  constexpr auto kColumnBytes =
      Narrow<int64_t>(sizeof(arrow::ArrayData) + sizeof(std::shared_ptr<arrow::Array>));
  const int64_t metadata = kChunkBytes + (int64_t{batch->num_columns()} * kColumnBytes);
  const int64_t bytes = arrow::util::TotalBufferSize(*batch);
  auto& storage = *batches_;
  constexpr auto kEntryBytes = Narrow<int64_t>(sizeof(std::shared_ptr<arrow::RecordBatch>));
  const auto remaining = [&] {
    const auto rank_bytes = storage.rank_layout ? storage.rank_layout->bytes() : 0;
    return max_bytes - storage.payload.bytes() - storage.index.bytes() - rank_bytes;
  };
  if (bytes > remaining() - metadata - kEntryBytes) {
    return AppendResult::kRetentionLimit;
  }
  const auto grown = ReserveGroupVector(storage.rows, storage.rows.size() + 1, storage.index);
  if (grown.IsOutOfMemory() || bytes > remaining() - metadata) {
    return AppendResult::kRetentionLimit;
  }
  ARROW_RETURN_NOT_OK(grown);
  const auto retained = storage.payload.Resize(storage.payload.bytes() + bytes + metadata);
  if (retained.IsOutOfMemory()) {
    return AppendResult::kRetentionLimit;
  }
  ARROW_RETURN_NOT_OK(retained);
  storage.rows.push_back(std::move(batch));
  rows_ += storage.rows.back()->num_rows();
  return AppendResult::kAppended;
}

int64_t MaterializedTable::retained_bytes() const {
  const std::scoped_lock lock(mutex_);
  if (batches_ == nullptr) {
    return 0;
  }
  const auto rank_bytes = batches_->rank_layout ? batches_->rank_layout->bytes() : 0;
  return batches_->payload.bytes() + batches_->index.bytes() + rank_bytes;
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

RankNeighborLayout* MaterializedTable::rank_layout() {
  const std::scoped_lock lock(mutex_);
  return batches_ != nullptr && batches_->rank_layout ? &*batches_->rank_layout : nullptr;
}

bool MaterializedTable::RankLayoutReady() const {
  const std::scoped_lock lock(mutex_);
  return !rank_neighbors_enabled_ || rows_ == 0 ||
         (batches_ != nullptr && batches_->rank_layout && batches_->rank_layout->ready &&
          std::cmp_equal(batches_->rank_layout->order.size(), rows_));
}

arrow::Result<std::unique_ptr<arrow::RecordBatchReader>> MaterializedTable::ReadRankNeighbors(
    std::shared_ptr<arrow::Schema> schema, std::vector<RankNeighborField> fields,
    int first_distance, int64_t batch_size, arrow::MemoryPool* pool) const {
  return KeyTableNoBadAlloc([&] -> arrow::Result<std::unique_ptr<arrow::RecordBatchReader>> {
    const std::scoped_lock lock(mutex_);
    if (!filled_ || !rank_keys_ || !batches_->rank_layout || batch_size <= 0) {
      return arrow::Status::Invalid("rank neighbors require a finished shared layout");
    }
    auto reader = std::make_unique<RankNeighborReader>(
        std::move(schema), batches_, std::move(fields), rank_keys_->partition_fields,
        schema_->num_fields(), first_distance, rows_, batch_size, pool);
    ARROW_RETURN_NOT_OK(reader->Init());
    return reader;
  });
}

arrow::Result<std::unique_ptr<arrow::RecordBatchReader>> MaterializedRankJoin::DoScan(
    const std::vector<int>& fields, int64_t batch_size, arrow::MemoryPool* pool,
    const std::shared_ptr<plan::ScanContext>& /*context*/) const {
  return KeyTableNoBadAlloc([&] -> arrow::Result<std::unique_ptr<arrow::RecordBatchReader>> {
    arrow::FieldVector schema;
    std::vector<RankNeighborField> projected;
    schema.reserve(fields.size());
    projected.reserve(fields.size());
    for (const int index : fields) {
      if (index < 0 || !std::cmp_less(index, fields_.size())) {
        return arrow::Status::Invalid("no field ", index, " of the rank-neighbor join");
      }
      schema.push_back(schema_->field(index));
      projected.push_back(fields_[Narrow<std::size_t>(index)]);
    }
    const auto first = std::ranges::min(fields_, {}, &RankNeighborField::distance).distance;
    return table_->ReadRankNeighbors(arrow::schema(std::move(schema)), std::move(projected), first,
                                     batch_size, pool);
  });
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

arrow::Result<std::unique_ptr<arrow::RecordBatchReader>> MaterializedTable::DoScanPart(
    int64_t part, const std::vector<int>& fields, int64_t batch_size, arrow::MemoryPool* /*pool*/,
    const std::shared_ptr<plan::ScanContext>& /*context*/) const {
  if (part < 0 || part >= num_parts()) {
    return arrow::Status::Invalid("no part ", part, " of a shared sub-plan");
  }
  return ProjectBatches(fields, batch_size, -1, nullptr, part);
}

arrow::Result<std::unique_ptr<arrow::RecordBatchReader>> MaterializedTable::ProjectBatches(
    const std::vector<int>& fields, int64_t batch_size, int key,
    std::shared_ptr<arrow::Scalar> value, std::optional<int64_t> part) const {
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
  const std::size_t size = batches->rows.size();
  std::size_t begin = 0;
  std::size_t end = size;
  if (part && size != 0) {
    const auto count = std::min(Narrow<std::size_t>(num_parts()), size);
    const auto index = std::min(Narrow<std::size_t>(*part), count);
    const auto boundary = [size, count](std::size_t p) {
      return (p * (size / count)) + std::min(p, size % count);
    };
    begin = boundary(index);
    end = boundary(std::min(index + 1, count));
  }
  return std::make_unique<BatchesReader>(arrow::schema(std::move(out_fields)), std::move(batches),
                                         fields, batch_size, key, std::move(value), begin, end);
}

}  // namespace antb1::exec
