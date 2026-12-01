#pragma once

#include <cstdint>
#include <memory>
#include <utility>

#include <arrow/api.h>
#include <arrow/compute/api_vector.h>
#include <arrow/compute/exec.h>

#include "antb1/exec/operator.h"
#include "antb1/exec/profile.h"

namespace antb1::exec {

// The small join build assigns the IDs on its consumer thread before any fact part runs.
// The grouped result owns the dictionary independently of the join build, which is released
// as soon as its probes finish.
struct GroupKeyDictionary {
  std::shared_ptr<arrow::Array> values;
};

class EncodeLookupKey final : public Operator {
 public:
  EncodeLookupKey(std::unique_ptr<Operator> input, int column,
                  std::shared_ptr<GroupKeyDictionary> dictionary, bool guarded = false)
      : input_(std::move(input)),
        column_(column),
        dictionary_(std::move(dictionary)),
        guarded_(guarded) {}

  arrow::Status Init() {
    const auto& schema = input_->output_schema();
    if (guarded_ && schema->field(column_)->type()->id() != arrow::Type::BINARY) {
      return arrow::Status::Invalid("lookup dictionary requires a binary column");
    }
    ARROW_ASSIGN_OR_RAISE(
        schema_, schema->SetField(column_, schema->field(column_)->WithType(arrow::int32())));
    return arrow::Status::OK();
  }

  const std::shared_ptr<arrow::Schema>& output_schema() const override { return schema_; }

  arrow::Status Open(ExecContext& ctx) override {
    dictionary_->values.reset();
    input_bytes_ = 0;
    ids_ = std::make_unique<Indices>(ctx.pool);
    return input_->Open(ctx);
  }

  arrow::Result<Batch> Next() override {
    ARROW_ASSIGN_OR_RAISE(auto batch, input_->Next());
    if (batch.end()) {
      ARROW_ASSIGN_OR_RAISE(const auto encoded, ids_->Finish());
      dictionary_->values = static_cast<const arrow::DictionaryArray&>(*encoded).dictionary();
      return batch;
    }
    if (guarded_) {
      const auto& values = static_cast<const arrow::BinaryArray&>(*batch.data->column(column_));
      // Bound the memo input even when metadata describes few rows of unusually wide strings.
      // The session retries ordinary grouping after releasing the candidate.
      constexpr int64_t kMaxDictionaryInputBytes = int64_t{64} * 1024 * 1024;
      input_bytes_ += values.total_values_length();
      if (input_bytes_ > kMaxDictionaryInputBytes) {
        return arrow::Status::OutOfMemory("lookup dictionary input exceeds its byte limit");
      }
    }
    ARROW_RETURN_NOT_OK(ids_->AppendArray(*batch.data->column(column_)));
    // Positions in the whole memo. FinishDelta would also build the new slice.
    // On an empty slice Arrow reads offsets[size] and offsets[size + 1]: GetView
    // treats size as a value, and size is not the last stored offset. A later
    // batch whose values are already interned hits that read. It faults only
    // when those bytes are unmapped, so one file split crashes and another does
    // not.
    ARROW_ASSIGN_OR_RAISE(const auto indices, ids_->FinishIndices());
    ARROW_ASSIGN_OR_RAISE(batch.data,
                          batch.data->SetColumn(column_, schema_->field(column_), indices));
    return batch;
  }

  arrow::Status Close() override {
    ids_.reset();
    return input_->Close();
  }

 private:
  // Int32 indices, memo kept. Same steps as DictionaryBuilderBase::FinishWithDictOffset
  // except the dictionary slice. Reset() is that class's partial reset: the outer
  // length and the index builder, not the memo (ResetFull would drop it). Finish()
  // at the end of the input builds the dictionary from offset 0.
  class Indices final : public arrow::BinaryDictionary32Builder {
   public:
    using arrow::BinaryDictionary32Builder::BinaryDictionary32Builder;

    arrow::Result<std::shared_ptr<arrow::Array>> FinishIndices() {
      std::shared_ptr<arrow::Int32Array> indices;
      ARROW_RETURN_NOT_OK(indices_builder_.Finish(&indices));
      Reset();
      return indices;
    }
  };

  std::unique_ptr<Operator> input_;
  int column_;
  std::shared_ptr<GroupKeyDictionary> dictionary_;
  std::shared_ptr<arrow::Schema> schema_;
  std::unique_ptr<Indices> ids_;
  bool guarded_;
  int64_t input_bytes_ = 0;
};

class DecodeGroupKey final : public Operator {
 public:
  DecodeGroupKey(std::unique_ptr<Operator> input, int column,
                 std::shared_ptr<GroupKeyDictionary> dictionary, ProfileNode* profile_node)
      : input_(std::move(input)),
        column_(column),
        dictionary_(std::move(dictionary)),
        profile_node_(profile_node) {}

  arrow::Status Init() {
    const auto& schema = input_->output_schema();
    ARROW_ASSIGN_OR_RAISE(
        schema_, schema->SetField(column_, schema->field(column_)->WithType(arrow::binary())));
    return arrow::Status::OK();
  }

  const std::shared_ptr<arrow::Schema>& output_schema() const override { return schema_; }

  arrow::Status Open(ExecContext& ctx) override {
    pool_ = ctx.pool;
    return input_->Open(ctx);
  }

  arrow::Result<Batch> Next() override {
    ARROW_ASSIGN_OR_RAISE(auto batch, input_->Next());
    if (batch.end()) {
      return batch;
    }
    const auto& values = dictionary_->values;
    if (values == nullptr) {
      return arrow::Status::Invalid("group key dictionary was not prepared");
    }
    arrow::compute::ExecContext kernels(pool_);
    ARROW_ASSIGN_OR_RAISE(auto decoded,
                          arrow::compute::Take(*values, *batch.data->column(column_),
                                               arrow::compute::TakeOptions::Defaults(), &kernels));
    ARROW_ASSIGN_OR_RAISE(batch.data,
                          batch.data->SetColumn(column_, schema_->field(column_), decoded));
    if (profile_node_ != nullptr) {
      profile_node_->Max("group_key_dictionary_values", MetricUnit::kCount, values->length());
    }
    return batch;
  }

  arrow::Status Close() override {
    const auto status = input_->Close();
    dictionary_->values.reset();
    return status;
  }

 private:
  std::unique_ptr<Operator> input_;
  int column_;
  std::shared_ptr<GroupKeyDictionary> dictionary_;
  ProfileNode* profile_node_;
  std::shared_ptr<arrow::Schema> schema_;
  arrow::MemoryPool* pool_ = nullptr;
};

}  // namespace antb1::exec
