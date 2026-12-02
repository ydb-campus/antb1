#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/compute/api_vector.h>
#include <arrow/compute/cast.h>
#include <arrow/compute/exec.h>
#include <arrow/compute/row/grouper.h>
#include <arrow/util/byte_size.h>

#include "antb1/exec/operator.h"
#include "antb1/exec/profile.h"

namespace antb1::exec {

// The small join build assigns the IDs on its consumer thread before any fact part runs.
// The grouped result owns the dictionary independently of the join build, which is released
// as soon as its probes finish.
struct GroupKeyDictionary {
  std::shared_ptr<arrow::Array> values;
  std::vector<arrow::Datum> tuple_values;
};

// Keep join column positions fixed. Only the first field carries a payload after encoding.
class EncodeLookupTuple final : public Operator {
 public:
  EncodeLookupTuple(std::unique_ptr<Operator> input, std::vector<int> columns,
                    std::shared_ptr<GroupKeyDictionary> dictionary)
      : input_(std::move(input)), columns_(std::move(columns)), dictionary_(std::move(dictionary)) {
    auto fields = input_->output_schema()->fields();
    types_.reserve(columns_.size());
    for (const int column : columns_) {
      auto& field = fields[static_cast<std::size_t>(column)];
      types_.emplace_back(field->type());
      field = field->WithType(column == columns_.front() ? arrow::int32() : arrow::null());
    }
    schema_ = arrow::schema(std::move(fields));
  }

  const std::shared_ptr<arrow::Schema>& output_schema() const override { return schema_; }

  arrow::Status Open(ExecContext& ctx) override {
    dictionary_->tuple_values.clear();
    input_bytes_ = 0;
    kernels_ = std::make_unique<arrow::compute::ExecContext>(ctx.pool);
    ARROW_ASSIGN_OR_RAISE(grouper_, arrow::compute::Grouper::Make(types_, kernels_.get()));
    return input_->Open(ctx);
  }

  arrow::Result<Batch> Next() override {
    ARROW_ASSIGN_OR_RAISE(auto batch, input_->Next());
    if (batch.end()) {
      ARROW_ASSIGN_OR_RAISE(auto unique, grouper_->GetUniques());
      dictionary_->tuple_values = std::move(unique.values);
      return batch;
    }
    auto arrays = batch.data->columns();
    std::vector<arrow::Datum> input;
    input.reserve(columns_.size());
    for (const int column : columns_) {
      const auto& array = arrays[static_cast<std::size_t>(column)];
      const auto bytes = arrow::util::TotalBufferSize(*array);
      if (bytes > kMaxTupleInputBytes - input_bytes_) {
        return arrow::Status::OutOfMemory("tuple group key dictionary input exceeds its byte cap");
      }
      input_bytes_ += bytes;
      input.emplace_back(array);
    }
    const auto length = batch.data->num_rows();
    const arrow::compute::ExecBatch keys(std::move(input), length);
    ARROW_ASSIGN_OR_RAISE(const auto ids, grouper_->Consume(arrow::compute::ExecSpan(keys)));
    ARROW_ASSIGN_OR_RAISE(
        const auto signed_ids,
        arrow::compute::Cast(ids, arrow::int32(), arrow::compute::CastOptions::Safe(),
                             kernels_.get()));
    arrays[static_cast<std::size_t>(columns_.front())] = signed_ids.make_array();
    for (std::size_t i = 1; i < columns_.size(); ++i) {
      arrays[static_cast<std::size_t>(columns_[i])] = std::make_shared<arrow::NullArray>(length);
    }
    batch.data = arrow::RecordBatch::Make(schema_, length, std::move(arrays));
    return batch;
  }

  arrow::Status Close() override {
    grouper_.reset();
    kernels_.reset();
    return input_->Close();
  }

 private:
  static constexpr int64_t kMaxTupleInputBytes = int64_t{64} * 1024 * 1024;
  int64_t input_bytes_ = 0;
  std::unique_ptr<Operator> input_;
  std::vector<int> columns_;
  std::shared_ptr<GroupKeyDictionary> dictionary_;
  std::vector<arrow::TypeHolder> types_;
  std::shared_ptr<arrow::Schema> schema_;
  std::unique_ptr<arrow::compute::ExecContext> kernels_;
  std::unique_ptr<arrow::compute::Grouper> grouper_;
};

class DecodeGroupTuple final : public Operator {
 public:
  using Fallback = std::function<arrow::Result<std::unique_ptr<Operator>>(ProfileNode*)>;
  struct Tuple {
    std::vector<int> columns;
    std::shared_ptr<GroupKeyDictionary> dictionary;
  };

  DecodeGroupTuple(std::unique_ptr<Operator> input, std::vector<Tuple> tuples,
                   std::shared_ptr<arrow::Schema> schema, ProfileNode* profile_node,
                   Fallback fallback)
      : input_(std::move(input)),
        tuples_(std::move(tuples)),
        schema_(std::move(schema)),
        profile_node_(profile_node),
        fallback_(std::move(fallback)) {
    std::vector<bool> omitted(static_cast<std::size_t>(schema_->num_fields()));
    for (const auto& tuple : tuples_) {
      for (std::size_t i = 1; i < tuple.columns.size(); ++i) {
        omitted[static_cast<std::size_t>(tuple.columns[i])] = true;
      }
    }
    kept_.reserve(omitted.size());
    for (std::size_t i = 0; i < omitted.size(); ++i) {
      if (!omitted[i]) {
        kept_.push_back(i);
      }
    }
  }

  const std::shared_ptr<arrow::Schema>& output_schema() const override { return schema_; }

  arrow::Status Open(ExecContext& ctx) override {
    pool_ = ctx.pool;
    retry_ = ctx;
    independent_.reset();
    if (profile_node_ != nullptr) {
      profile_node_->set_fallback_plan(nullptr);
    }
    return input_->Open(ctx);
  }

  arrow::Result<Batch> Next() override {
    if (independent_ != nullptr) {
      return independent_->Next();
    }
    auto encoded = NextEncoded();
    if (encoded.status().IsOutOfMemory() && retry_) {
      auto& retry_context = *retry_;
      // The join builds and the grouped input are blocking. No row has reached a consumer.
      ARROW_RETURN_NOT_OK(input_->Close());
      ReleaseDictionaries();
      ProfileNode* slot = nullptr;
      if (profile_node_ != nullptr) {
        slot = profile_node_->Child(profile_node_->children().size());
      }
      ARROW_ASSIGN_OR_RAISE(independent_, fallback_(slot));
      if (slot != nullptr) {
        slot->AddNoThrow("tuple_group_key_fallbacks", MetricUnit::kCount, 1);
        profile_node_->set_fallback_plan(slot);
      }
      ARROW_RETURN_NOT_OK(independent_->Open(retry_context));
      return independent_->Next();
    }
    retry_.reset();
    return encoded;
  }

  arrow::Status Close() override {
    const auto status = independent_ != nullptr ? independent_->Close() : input_->Close();
    retry_.reset();
    ReleaseDictionaries();
    return status;
  }

 private:
  void ReleaseDictionaries() {
    for (const auto& tuple : tuples_) {
      tuple.dictionary->tuple_values.clear();
    }
  }

  arrow::Result<Batch> NextEncoded() {
    ARROW_ASSIGN_OR_RAISE(auto batch, input_->Next());
    if (batch.end()) {
      return batch;
    }
    if (!std::cmp_equal(batch.data->num_columns(), kept_.size())) {
      return arrow::Status::Invalid("unexpected width of encoded grouping result");
    }
    arrow::ArrayVector arrays(static_cast<std::size_t>(schema_->num_fields()));
    for (std::size_t i = 0; i < kept_.size(); ++i) {
      arrays[kept_[i]] = batch.data->columns()[i];
    }
    arrow::compute::ExecContext kernels(pool_);
    int64_t entries = 0;
    for (const auto& tuple : tuples_) {
      const auto& values = tuple.dictionary->tuple_values;
      if (values.size() != tuple.columns.size()) {
        return arrow::Status::Invalid("group key tuple dictionary was not prepared");
      }
      const auto ids = arrays[static_cast<std::size_t>(tuple.columns.front())];
      for (std::size_t i = 0; i < tuple.columns.size(); ++i) {
        ARROW_ASSIGN_OR_RAISE(
            const auto decoded,
            arrow::compute::Take(values[i], ids, arrow::compute::TakeOptions::Defaults(),
                                 &kernels));
        arrays[static_cast<std::size_t>(tuple.columns[i])] = decoded.make_array();
      }
      entries += values.front().length();
    }
    batch.data = arrow::RecordBatch::Make(schema_, batch.data->num_rows(), std::move(arrays));
    if (profile_node_ != nullptr) {
      profile_node_->Max("group_key_dictionary_values", MetricUnit::kCount, entries);
    }
    return batch;
  }

  std::unique_ptr<Operator> input_;
  std::vector<Tuple> tuples_;
  std::vector<std::size_t> kept_;
  std::shared_ptr<arrow::Schema> schema_;
  ProfileNode* profile_node_;
  Fallback fallback_;
  std::unique_ptr<Operator> independent_;
  std::optional<ExecContext> retry_;
  arrow::MemoryPool* pool_ = nullptr;
};

class EncodeLookupKey final : public Operator {
 public:
  EncodeLookupKey(std::unique_ptr<Operator> input, int column,
                  std::shared_ptr<GroupKeyDictionary> dictionary)
      : input_(std::move(input)), column_(column), dictionary_(std::move(dictionary)) {}

  arrow::Status Init() {
    const auto& schema = input_->output_schema();
    ARROW_ASSIGN_OR_RAISE(
        schema_, schema->SetField(column_, schema->field(column_)->WithType(arrow::int32())));
    return arrow::Status::OK();
  }

  const std::shared_ptr<arrow::Schema>& output_schema() const override { return schema_; }

  arrow::Status Open(ExecContext& ctx) override {
    dictionary_->values.reset();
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
