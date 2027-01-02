#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <numeric>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/compute/api_vector.h>
#include <arrow/compute/cast.h>
#include <arrow/compute/exec.h>
#include <arrow/compute/row/grouper.h>
#include <arrow/stl_allocator.h>
#include <arrow/util/byte_size.h>

#include "antb1/common/check.h"
#include "antb1/common/int128.h"
#include "antb1/common/narrow.h"
#include "antb1/exec/operator.h"
#include "antb1/exec/profile.h"

#include "encoded_lookup_cache.h"
#include "group_table.h"
#include "partition_lanes.h"
#include "pool_vector.h"

namespace antb1::exec {

// The small join build assigns the IDs on its consumer thread before any fact part runs.
// The grouped result owns the dictionary independently of the join build, which is released
// as soon as its probes finish.
struct GroupKeyDictionary {
  std::shared_ptr<arrow::Array> values;
  std::vector<arrow::Datum> tuple_values;
  bool encoding_failed = false;
};

// Keep join column positions fixed. Only the first field carries a payload after encoding.
class EncodeLookupTuple final : public Operator {
 public:
  EncodeLookupTuple(std::unique_ptr<Operator> input, std::vector<int> columns,
                    std::shared_ptr<GroupKeyDictionary> dictionary,
                    std::optional<int64_t> expected_rows = std::nullopt)
      : input_(std::move(input)),
        columns_(std::move(columns)),
        dictionary_(std::move(dictionary)),
        expected_rows_(expected_rows) {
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
    ResetGroupers();
    if (dictionary_ != nullptr) {
      dictionary_->tuple_values.clear();
      dictionary_->encoding_failed = false;
    }
    input_bytes_ = 0;
    sampled_ = false;
    kernels_ = std::make_unique<arrow::compute::ExecContext>(ctx.pool);
    // Only the shared count path can use opaque IDs. A decoder needs the single
    // dense dictionary in GetUniques order. Never wait on our own executor.
    executor_ = nullptr;
    if (dictionary_ == nullptr && expected_rows_.value_or(0) >= kMinLookupRows && ctx.threads > 1 &&
        ctx.executor != nullptr && !ctx.executor->IsCurrentExecutor()) {
      executor_ = ctx.executor;
      lane_count_ = std::bit_ceil(std::min(Narrow<std::size_t>(ctx.threads), kMaxLanes));
    }
    auto grouper = arrow::compute::Grouper::Make(types_, kernels_.get());
    if (!grouper.ok()) {
      if (dictionary_ != nullptr) {
        dictionary_->encoding_failed = grouper.status().IsOutOfMemory();
      }
      return grouper.status();
    }
    grouper_ = std::move(*grouper);
    return input_->Open(ctx);
  }

  arrow::Result<Batch> Next() override {
    ARROW_ASSIGN_OR_RAISE(auto batch, input_->Next());
    auto encoded = Encode(std::move(batch));
    if (dictionary_ != nullptr) {
      dictionary_->encoding_failed = encoded.status().IsOutOfMemory();
    }
    return encoded;
  }

  arrow::Status Close() override {
    ResetGroupers();
    return input_->Close();
  }

 private:
  static constexpr std::size_t kMaxLanes = 16;
  static constexpr int64_t kMinLookupRows = 131'072;
  static constexpr int64_t kMinBatchRows = 8192;
  using Offsets = std::array<std::uint32_t, kMaxLanes + 1>;

  // Both the serial and partitioned groupers borrow the kernel context.
  void ResetGroupers() {
    lanes_.clear();
    grouper_.reset();
    kernels_.reset();
  }

  // Partition just the row numbers. Each worker gathers its own keys and writes
  // the IDs back at the original positions, leaving unrelated columns untouched.
  arrow::Status Route(const arrow::compute::ExecBatch& keys, PoolVector<std::uint32_t>& order,
                      Offsets& offsets) const {
    // The tuple byte cap bounds the number of binary offsets in a batch.
    const auto count = Narrow<std::uint32_t>(keys.length);
    PoolVector<std::uint64_t> hashes(kernels_->memory_pool());
    ARROW_RETURN_NOT_OK(hashes.Resize(count));
    const auto chunks = std::min(lanes_.size(), std::max<std::size_t>(1, count / 4096));
    ARROW_RETURN_NOT_OK(ForEach(executor_, chunks, [&](std::size_t i) {
      const auto begin = count * i / chunks;
      const auto length = (count * (i + 1) / chunks) - begin;
      return KeyHashes(keys.Slice(Narrow<int64_t>(begin), Narrow<int64_t>(length)),
                       std::span(hashes.data(), count).subspan(begin, length));
    }));
    const auto lane = [&](std::size_t row) { return hashes[row] & (lanes_.size() - 1); };
    for (std::size_t j = 0; j < count; ++j) {
      ++offsets[lane(j) + 1];
    }
    std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());
    auto next = offsets;
    ARROW_RETURN_NOT_OK(order.Resize(count));
    for (std::uint32_t j = 0; j < count; ++j) {
      order[next[lane(j)]++] = j;
    }
    return arrow::Status::OK();
  }

  arrow::Status EncodeLane(const arrow::compute::ExecBatch& keys, std::size_t lane,
                           std::span<const std::uint32_t> rows, std::int32_t* out) {
    if (rows.empty()) {
      return arrow::Status::OK();
    }
    const auto length = Narrow<int64_t>(rows.size());
    const arrow::UInt32Array indices(length, arrow::Buffer::Wrap(rows.data(), length));
    arrow::compute::ExecContext ctx(kernels_->memory_pool());
    std::vector<arrow::Datum> columns;
    columns.reserve(keys.values.size());
    for (const auto& key : keys.values) {
      ARROW_ASSIGN_OR_RAISE(
          auto values, arrow::compute::Take(*key.make_array(), indices,
                                            arrow::compute::TakeOptions::NoBoundsCheck(), &ctx));
      columns.emplace_back(std::move(values));
    }
    const arrow::compute::ExecBatch compact(std::move(columns), length);
    ARROW_ASSIGN_OR_RAISE(const auto ids, lanes_[lane]->Consume(arrow::compute::ExecSpan(compact)));
    if (lanes_[lane]->num_groups() > std::numeric_limits<std::int32_t>::max() / lanes_.size()) {
      return arrow::Status::OutOfMemory("tuple group key dictionary exceeds its ID limit");
    }
    // Hashes only choose a lane. The Grouper checks full tuples, including NULLs.
    // The pair (local ID, lane) is unique across every batch and cache replay.
    const auto* local = ids.array()->GetValues<std::uint32_t>(1);
    for (std::size_t j = 0; j < rows.size(); ++j) {
      out[rows[j]] = Narrow<std::int32_t>((local[j] * lanes_.size()) + lane);
    }
    return arrow::Status::OK();
  }

  arrow::Result<std::shared_ptr<arrow::Array>> TupleIds(const arrow::compute::ExecBatch& keys) {
    if (lanes_.empty()) {
      ARROW_ASSIGN_OR_RAISE(const auto ids, grouper_->Consume(arrow::compute::ExecSpan(keys)));
      ARROW_ASSIGN_OR_RAISE(
          const auto signed_ids,
          arrow::compute::Cast(ids, arrow::int32(), arrow::compute::CastOptions::Safe(),
                               kernels_.get()));
      return signed_ids.make_array();
    }
    PoolVector<std::uint32_t> order(kernels_->memory_pool());
    Offsets offsets{};
    ARROW_RETURN_NOT_OK(Route(keys, order, offsets));
    const auto bytes = keys.length * static_cast<int64_t>(sizeof(std::int32_t));
    ARROW_ASSIGN_OR_RAISE(auto buffer, arrow::AllocateBuffer(bytes, kernels_->memory_pool()));
    auto* out = buffer->mutable_data_as<std::int32_t>();
    const auto rows = std::span(order.data(), order.size());
    auto* executor = keys.length < kMinBatchRows ? nullptr : executor_;
    ARROW_RETURN_NOT_OK(ForEach(executor, lanes_.size(), [&](std::size_t i) {
      return EncodeLane(keys, i, rows.subspan(offsets[i], offsets[i + 1] - offsets[i]), out);
    }));
    return std::make_shared<arrow::Int32Array>(keys.length, std::move(buffer));
  }

  arrow::Result<Batch> Encode(Batch batch) {
    if (batch.end()) {
      if (dictionary_ != nullptr) {
        ARROW_ASSIGN_OR_RAISE(auto unique, grouper_->GetUniques());
        dictionary_->tuple_values = std::move(unique.values);
      }
      return batch;
    }
    ARROW_ASSIGN_OR_RAISE(batch.data, Materialize(batch, kernels_->memory_pool()));
    batch.selection.reset();
    auto arrays = batch.data->columns();
    std::vector<arrow::Datum> input;
    input.reserve(columns_.size());
    for (const int column : columns_) {
      const auto& array = arrays[static_cast<std::size_t>(column)];
      ARROW_ASSIGN_OR_RAISE(const auto bytes, arrow::util::ReferencedBufferSize(*array));
      if (bytes > kMaxTupleInputBytes - input_bytes_) {
        return arrow::Status::OutOfMemory("tuple group key dictionary input exceeds its byte cap");
      }
      input_bytes_ += bytes;
      input.emplace_back(array);
    }
    const auto length = batch.data->num_rows();
    if (!sampled_ && expected_rows_ && length > 0) {
      sampled_ = true;
      // Use decoded widths. Parquet's encoded byte sizes can be far smaller than these arrays.
      if (static_cast<Int128>(input_bytes_) * *expected_rows_ >
          static_cast<Int128>(kMaxTupleInputBytes) * length) {
        return arrow::Status::OutOfMemory("sampled lookup tuple exceeds its estimated byte cap");
      }
      // Decide once. Even a small final batch must use the same dictionaries.
      if (executor_ != nullptr && length >= kMinBatchRows) {
        lanes_.reserve(lane_count_);
        lanes_.push_back(std::move(grouper_));
        while (lanes_.size() < lane_count_) {
          ARROW_ASSIGN_OR_RAISE(auto lane, arrow::compute::Grouper::Make(types_, kernels_.get()));
          lanes_.push_back(std::move(lane));
        }
      }
    }
    const arrow::compute::ExecBatch keys(std::move(input), length);
    ARROW_ASSIGN_OR_RAISE(arrays[static_cast<std::size_t>(columns_.front())], TupleIds(keys));
    for (std::size_t i = 1; i < columns_.size(); ++i) {
      arrays[static_cast<std::size_t>(columns_[i])] = std::make_shared<arrow::NullArray>(length);
    }
    batch.data = arrow::RecordBatch::Make(schema_, length, std::move(arrays));
    return batch;
  }

  static constexpr int64_t kMaxTupleInputBytes = int64_t{64} * 1024 * 1024;
  int64_t input_bytes_ = 0;
  bool sampled_ = false;
  std::unique_ptr<Operator> input_;
  std::vector<int> columns_;
  std::shared_ptr<GroupKeyDictionary> dictionary_;
  std::optional<int64_t> expected_rows_;
  std::vector<arrow::TypeHolder> types_;
  std::shared_ptr<arrow::Schema> schema_;
  std::unique_ptr<arrow::compute::ExecContext> kernels_;
  std::unique_ptr<arrow::compute::Grouper> grouper_;
  arrow::internal::Executor* executor_ = nullptr;
  std::size_t lane_count_ = 1;
  std::vector<std::unique_ptr<arrow::compute::Grouper>> lanes_;
};

class ReplayEncodedLookup final : public Operator {
 public:
  ReplayEncodedLookup(std::unique_ptr<Operator> input, std::shared_ptr<EncodedLookupCache> cache)
      : input_(std::move(input)), cache_(std::move(cache)) {}

  const std::shared_ptr<arrow::Schema>& output_schema() const override {
    return input_->output_schema();
  }

  arrow::Status Open(ExecContext& ctx) override {
    next_ = 0;
    reading_cache_ = cache_->complete;
    if (reading_cache_) {
      return arrow::Status::OK();
    }
    cache_->batches.emplace(arrow::stl::allocator<Batch>(ctx.pool));
    used_ = ctx.encoded_lookup_used;
    const auto status = KeyTableNoBadAlloc([&] { return input_->Open(ctx); });
    cache_->out_of_memory = status.IsOutOfMemory();
    return status;
  }

  arrow::Result<Batch> Next() override {
    if (!cache_->batches) {
      return arrow::Status::Invalid("encoded lookup is not open");
    }
    auto& batches = *cache_->batches;
    if (reading_cache_) {
      if (next_ == batches.size()) {
        return Batch{};
      }
      return batches[next_++];
    }
    auto batch = KeyTableNoBadAlloc([&] -> arrow::Result<Batch> {
      ARROW_ASSIGN_OR_RAISE(auto result, input_->Next());
      if (result.end()) {
        cache_->complete = true;
      } else {
        batches.push_back(result);
        if (used_ != nullptr && batches.size() == 1) {
          used_->store(true, std::memory_order_relaxed);
        }
      }
      return result;
    });
    cache_->out_of_memory = batch.status().IsOutOfMemory();
    return batch;
  }

  arrow::Status Close() override {
    if (reading_cache_) {
      return arrow::Status::OK();
    }
    if (!cache_->complete) {
      cache_->ReleaseBatches();
    }
    return input_->Close();
  }

 private:
  std::unique_ptr<Operator> input_;
  std::shared_ptr<EncodedLookupCache> cache_;
  std::size_t next_ = 0;
  bool reading_cache_ = false;
  std::atomic<bool>* used_ = nullptr;
};

// The original plan can be retried until the encoded plan has returned its first batch.
class WithEncodedLookup final : public Operator {
 public:
  using Fallback = std::function<arrow::Result<std::unique_ptr<Operator>>(ProfileNode*)>;

  WithEncodedLookup(std::unique_ptr<Operator> encoded, std::shared_ptr<EncodedLookupCache> cache,
                    Fallback fallback)
      : encoded_(std::move(encoded)), cache_(std::move(cache)), fallback_(std::move(fallback)) {}

  // A rollup keeps the dictionary until it has expanded the merged root. It needs no replay
  // cache and cannot promise a partitioning on any one of the decoded columns.
  WithEncodedLookup(std::unique_ptr<Operator> encoded,
                    std::shared_ptr<GroupKeyDictionary> dictionary, Fallback fallback)
      : encoded_(std::move(encoded)),
        dictionary_(std::move(dictionary)),
        fallback_(std::move(fallback)) {}

  const std::shared_ptr<arrow::Schema>& output_schema() const override {
    return encoded_->output_schema();
  }

  arrow::Status Open(ExecContext& ctx) override {
    ARROW_RETURN_NOT_OK(Close());
    if (profile() != nullptr) {
      profile()->set_fallback_plan(nullptr);
    }
    if (ctx.budget != nullptr && ctx.encoded_lookup_used == nullptr) {
      return OpenFallback(ctx, "disabled");
    }
    if (dictionary_ != nullptr && ctx.encoded_lookup_used != nullptr) {
      ctx.encoded_lookup_used->store(true, std::memory_order_relaxed);
    }
    retry_ = ctx;
    active_ = encoded_.get();
    auto status = KeyTableNoBadAlloc([&] { return active_->Open(ctx); });
    if (status.IsOutOfMemory() && cache_ != nullptr && cache_->out_of_memory) {
      return OpenFallback(ctx, "cache_open_oom");
    }
    TraceChoice(profile(), "runtime", "encoded_lookup",
                status.ok() ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kFailed,
                status.ok() ? "encoded" : "open_failed");
    return status;
  }

  arrow::Result<Batch> Next() override {
    if (active_ == nullptr) {
      return arrow::Status::Invalid("encoded lookup plan is not open");
    }
    auto result = active_->Next();
    // Both the build and root expansion run in the rollup's first Next().
    if (result.status().IsOutOfMemory() && retry_ &&
        (dictionary_ != nullptr || cache_->out_of_memory)) {
      auto ctx = *retry_;
      ARROW_RETURN_NOT_OK(OpenFallback(ctx, dictionary_ ? "rollup_oom" : "cache_read_oom"));
      return active_->Next();
    }
    retry_.reset();
    return result;
  }

  arrow::Status Close() override {
    arrow::Status status;
    if (active_ != nullptr) {
      status = active_->Close();
      active_ = nullptr;
    }
    if (dictionary_) {
      dictionary_->tuple_values.clear();
      dictionary_->encoding_failed = false;
    } else {
      cache_->ReleaseBatches();
      cache_->out_of_memory = false;
    }
    retry_.reset();
    return status;
  }

 private:
  arrow::Status OpenFallback(ExecContext ctx, std::string_view reason) {
    TraceChoice(profile(), "runtime", "encoded_lookup", plan::TraceOutcome::kRejected, reason);
    ARROW_RETURN_NOT_OK(Close());
    ctx.ready_probe_used = nullptr;
    ctx.composite_filter_used = nullptr;
    ctx.hashed_bitmap_used = nullptr;
    ctx.range_only_filter_used = nullptr;
    ctx.unused_key_filter_used = nullptr;
    ctx.union_range_filter_used = nullptr;
    ctx.shared_window_used = nullptr;
    ctx.partitioned_set_used = nullptr;
    ctx.encoded_lookup_used = nullptr;
    ctx.multi_part_grouping_used = nullptr;
    ctx.shared_candidates_used = nullptr;
    return KeyTableNoBadAlloc([&] -> arrow::Status {
      if (independent_ == nullptr) {
        if (profile() != nullptr && fallback_profile_ == nullptr) {
          fallback_profile_ = profile()->Child(profile()->children().size());
        }
        ARROW_ASSIGN_OR_RAISE(independent_, fallback_(fallback_profile_));
      }
      if (profile() != nullptr && fallback_profile_ != nullptr) {
        profile()->set_fallback_plan(fallback_profile_, reason);
        if (dictionary_ != nullptr) {
          // EXPLAIN ANALYZE renders the replacement plan in place of the encoded one.
          fallback_profile_->AddNoThrow("tuple_group_key_fallbacks", MetricUnit::kCount, 1);
        }
      }
      active_ = independent_.get();
      return active_->Open(ctx);
    });
  }

  std::unique_ptr<Operator> encoded_;
  std::shared_ptr<EncodedLookupCache> cache_;
  std::shared_ptr<GroupKeyDictionary> dictionary_;
  Fallback fallback_;
  std::unique_ptr<Operator> independent_;
  Operator* active_ = nullptr;
  ProfileNode* fallback_profile_ = nullptr;
  std::optional<ExecContext> retry_;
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
    if (fallback_) {
      retry_ = ctx;
    }
    using_independent_ = false;
    rows_per_chunk_ = 0;
    if (profile_node_ != nullptr) {
      profile_node_->set_fallback_plan(nullptr);
    }
    return input_->Open(ctx);
  }

  arrow::Result<Batch> Next() override {
    if (using_independent_) {
      return independent_->Next();
    }
    if (pending_.end()) {
      auto input = input_->Next();
      if (!input.ok()) {
        if (input.status().IsOutOfMemory() && retry_ &&
            std::ranges::any_of(
                tuples_, [](const auto& tuple) { return tuple.dictionary->encoding_failed; })) {
          return Retry("encoding_oom");
        }
        TraceChoice(profile_node_, "runtime", "decode_retry", plan::TraceOutcome::kRejected,
                    "input_failure",
                    {{"replay_safe", retry_.has_value()}, {"oom", input.status().IsOutOfMemory()}});
        return input.status();
      }
      pending_ = std::move(*input);
      if (pending_.end()) {
        return pending_;
      }
      if (pending_.selection != nullptr) {
        ARROW_ASSIGN_OR_RAISE(pending_.data, Materialize(pending_, pool_));
        pending_.selection.reset();
      }
    }
    auto decoded = DecodeChunk();
    if (decoded.status().IsOutOfMemory()) {
      if (retry_) {
        return Retry("decoding_oom");
      }
      TraceChoice(profile_node_, "runtime", "decode_retry", plan::TraceOutcome::kRejected,
                  "output_started", {{"replay_safe", false}});
    }
    retry_.reset();
    return decoded;
  }

  arrow::Status Close() override {
    const auto status = using_independent_ ? independent_->Close() : input_->Close();
    retry_.reset();
    ReleaseDictionaries();
    return status;
  }

 private:
  arrow::Result<Batch> Retry(std::string_view reason) {
    TraceChoice(profile_node_, "runtime", "decode_retry", plan::TraceOutcome::kApplied, reason,
                {{"replay_safe", true}});
    ANTB1_CHECK(retry_.has_value());
    auto& context = *retry_;
    ARROW_RETURN_NOT_OK(input_->Close());
    ReleaseDictionaries();
    context.ready_probe_used = nullptr;
    context.composite_filter_used = nullptr;
    context.hashed_bitmap_used = nullptr;
    context.range_only_filter_used = nullptr;
    context.unused_key_filter_used = nullptr;
    context.union_range_filter_used = nullptr;
    context.multi_part_grouping_used = nullptr;
    try {
      if (independent_ == nullptr) {
        if (profile_node_ != nullptr && fallback_profile_ == nullptr) {
          fallback_profile_ = profile_node_->Child(profile_node_->children().size());
        }
        ARROW_ASSIGN_OR_RAISE(independent_, fallback_(fallback_profile_));
        if (independent_ == nullptr) {
          return arrow::Status::Invalid("tuple group fallback has no operator");
        }
      }
      using_independent_ = true;
      if (fallback_profile_ != nullptr) {
        fallback_profile_->AddNoThrow("tuple_group_key_fallbacks", MetricUnit::kCount, 1);
        profile_node_->set_fallback_plan(fallback_profile_, reason);
      }
      ARROW_RETURN_NOT_OK(independent_->Open(context));
      return independent_->Next();
    } catch (const std::bad_alloc&) {
      return arrow::Status::OutOfMemory("running the tuple group fallback");
    }
  }

  void ReleaseDictionaries() {
    pending_ = {};
    offset_ = 0;
    for (const auto& tuple : tuples_) {
      tuple.dictionary->tuple_values.clear();
      tuple.dictionary->encoding_failed = false;
    }
  }

  // Bound each decoded batch even when one dictionary entry repeats in every group.
  arrow::Status SizeChunks() {
    int64_t bytes_per_row = 0;
    for (const auto& tuple : tuples_) {
      const auto& values = tuple.dictionary->tuple_values;
      if (values.size() != tuple.columns.size()) {
        return arrow::Status::Invalid("group key tuple dictionary was not prepared");
      }
      for (const auto& value : values) {
        const auto width = value.type()->byte_width();
        if (width > 0) {
          bytes_per_row += width;
          continue;
        }
        const auto array = value.array_as<arrow::BinaryArray>();
        int64_t widest = 0;
        for (int64_t row = 0; row < array->length(); ++row) {
          widest = std::max<int64_t>(widest, array->value_length(row));
        }
        bytes_per_row += widest;
      }
    }
    rows_per_chunk_ =
        std::max<int64_t>(1, GroupTable::kMaxJoinedKeyBytes / std::max<int64_t>(1, bytes_per_row));
    return arrow::Status::OK();
  }

  arrow::Result<Batch> DecodeChunk() {
    if (!std::cmp_equal(pending_.data->num_columns(), kept_.size())) {
      return arrow::Status::Invalid("unexpected width of encoded grouping result");
    }
    if (rows_per_chunk_ == 0) {
      ARROW_RETURN_NOT_OK(SizeChunks());
    }
    const auto remaining = pending_.data->num_rows() - offset_;
    const auto length = std::min(rows_per_chunk_, remaining);
    const auto slice =
        length == remaining && offset_ == 0 ? pending_.data : pending_.data->Slice(offset_, length);
    arrow::ArrayVector arrays(static_cast<std::size_t>(schema_->num_fields()));
    for (std::size_t i = 0; i < kept_.size(); ++i) {
      arrays[kept_[i]] = slice->columns()[i];
    }
    arrow::compute::ExecContext kernels(pool_);
    int64_t entries = 0;
    for (const auto& tuple : tuples_) {
      const auto& values = tuple.dictionary->tuple_values;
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
    offset_ += length;
    if (offset_ == pending_.data->num_rows()) {
      pending_ = {};
      offset_ = 0;
    }
    if (profile_node_ != nullptr) {
      profile_node_->Max("group_key_dictionary_values", MetricUnit::kCount, entries);
    }
    return Batch{.data = arrow::RecordBatch::Make(schema_, length, std::move(arrays))};
  }

  std::unique_ptr<Operator> input_;
  std::vector<Tuple> tuples_;
  std::vector<std::size_t> kept_;
  std::shared_ptr<arrow::Schema> schema_;
  ProfileNode* profile_node_;
  Fallback fallback_;
  std::unique_ptr<Operator> independent_;
  ProfileNode* fallback_profile_ = nullptr;
  bool using_independent_ = false;
  Batch pending_;
  int64_t offset_ = 0;
  int64_t rows_per_chunk_ = 0;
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
