#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>

#include <arrow/api.h>

#include "antb1/common/check.h"
#include "antb1/common/narrow.h"
#include "antb1/exec/operator.h"

#include "pool_vector.h"

namespace antb1::exec {

// The dictionary is complete before a fact part opens. Every selected ID is non-null and lies
// in this domain, including the IDs assigned to tuples with one or more NULL fields.
class TupleIdBitmap {
 public:
  explicit TupleIdBitmap(arrow::MemoryPool* pool) : words_(pool) {}

  arrow::Status Reset(int64_t domain) {
    if (domain < 0 || domain > int64_t{std::numeric_limits<int32_t>::max()} + 1) {
      return arrow::Status::Invalid("invalid tuple ID dictionary size");
    }
    domain_ = domain;
    constexpr int64_t kBitsPerWord = 64;
    return words_.Assign(Narrow<std::size_t>((domain + kBitsPerWord - 1) / kBitsPerWord), 0);
  }

  arrow::Status Add(const Batch& batch, int column, arrow::Int32Builder* order = nullptr) {
    if (column < 0 || column >= batch.data->num_columns() ||
        batch.data->column(column)->type_id() != arrow::Type::INT32) {
      return arrow::Status::Invalid("tuple ID column must be INT32");
    }
    const auto& ids = static_cast<const arrow::Int32Array&>(*batch.data->column(column));
    const bool nullable = ids.null_count() != 0;
    if (order != nullptr) {
      ARROW_RETURN_NOT_OK(order->Reserve(std::min(ids.length(), domain_ - order->length())));
    }
    const auto* values = ids.raw_values();
    const auto* selection = batch.selection.get();
    for (int64_t row = 0; row < ids.length(); ++row) {
      if (selection != nullptr && (!selection->IsValid(row) || !selection->Value(row))) {
        continue;
      }
      if (nullable && ids.IsNull(row)) {
        return arrow::Status::Invalid("NULL encoded tuple ID");
      }
      const auto id = values[row];
      if (id < 0 || id >= domain_) {
        return arrow::Status::Invalid("encoded tuple ID outside its dictionary");
      }
      const auto index = Narrow<std::uint32_t>(id);
      auto& word = words_[index >> 6U];
      const auto bit = std::uint64_t{1} << (index & 63U);
      if (order != nullptr && (word & bit) == 0) {
        order->UnsafeAppend(id);
      }
      word |= bit;
    }
    return arrow::Status::OK();
  }

  int64_t Intersect(const TupleIdBitmap& other) {
    ANTB1_CHECK(domain_ == other.domain_);
    int64_t count = 0;
    for (std::size_t i = 0; i < words_.size(); ++i) {
      words_[i] &= other.words_[i];
      count += std::popcount(words_[i]);
    }
    return count;
  }

  [[nodiscard]] bool Contains(int32_t id) const {
    const auto index = Narrow<std::uint32_t>(id);
    return (words_[index >> 6U] & (std::uint64_t{1} << (index & 63U))) != 0;
  }

 private:
  PoolVector<std::uint64_t> words_;
  int64_t domain_ = 0;
};

}  // namespace antb1::exec
