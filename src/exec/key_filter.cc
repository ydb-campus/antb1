#include "antb1/exec/key_filter.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <arrow/array.h>
#include <arrow/record_batch.h>

#include "antb1/common/check.h"
#include "antb1/common/narrow.h"

namespace antb1::exec {
namespace {

constexpr int64_t kSpanPerKey = 8;
// Cap both kinds of direct-index bitmap at 512 KiB.
constexpr int64_t kMaxBitmapSpan = int64_t{4} * 1024 * 1024;

// Visit one component a chunk at a time. Both passes can decline the filter early.
template <class Visit>
bool VisitComponent(std::span<const std::shared_ptr<arrow::RecordBatch>> chunks, int column,
                    const Visit& visit) {
  return std::ranges::all_of(chunks, [&](const auto& chunk) {
    if (!chunk || column < 0 || column >= chunk->num_columns()) {
      return false;
    }
    const auto& array = chunk->column(column);
    if (array->null_count() != 0) {
      return false;
    }
    if (array->type_id() == arrow::Type::INT32) {
      return visit(static_cast<const arrow::Int32Array&>(*array));
    }
    return array->type_id() == arrow::Type::INT64 &&
           visit(static_cast<const arrow::Int64Array&>(*array));
  });
}

}  // namespace

KeyFilter::KeyFilter() {
  // Range-only filters and standalone bitmaps have no hashes. With a zero block
  // mask, every hash selects this all-ones block and passes the ordinary Bloom test.
  static constexpr auto kPassThrough = [] {
    std::array<std::uint32_t, kWordsPerBlock> block{};
    block.fill(std::numeric_limits<std::uint32_t>::max());
    return block;
  }();
  blocks_ = kPassThrough.data();
}

int64_t KeyFilter::BloomBytes(int64_t num_keys, const MemoryBudget* budget) {
  if (num_keys <= 0 || num_keys > kMaxBytes * 8 / kBitsPerKey) {
    return 0;
  }
  // Whole blocks, rounded up to a power of two so the block index is a mask and not a division.
  const int64_t bits = num_keys * kBitsPerKey;
  const int64_t words = (bits + 31) / 32;
  const auto blocks_wanted = static_cast<std::uint64_t>(
      (words + Narrow<int64_t>(kWordsPerBlock) - 1) / Narrow<int64_t>(kWordsPerBlock));
  const std::uint64_t blocks = std::bit_ceil(blocks_wanted);
  const int64_t bytes = Narrow<int64_t>(blocks) * Narrow<int64_t>(kWordsPerBlock) *
                        Narrow<int64_t>(sizeof(std::uint32_t));
  // A filter the budget cannot hold is one the probe does without, which is what it does today.
  // Checked before reserving so that a build is never failed by a filter it did not need.
  if (budget != nullptr) {
    const std::optional<int64_t> limit = budget->limit();
    if (limit.has_value() && (bytes > *limit / 8 || budget->bytes_allocated() > *limit - bytes)) {
      return 0;
    }
  }
  return bytes;
}

arrow::Result<std::shared_ptr<KeyFilter>> KeyFilter::Make(
    int64_t num_keys, MemoryBudget* budget, std::optional<std::pair<int64_t, int64_t>> range_only) {
  const int64_t bytes = BloomBytes(num_keys, budget);
  if (bytes == 0) {
    return nullptr;
  }
  auto filter = std::shared_ptr<KeyFilter>(new KeyFilter());
  filter->memory_.Reset(budget);
  filter->keys_ = num_keys;
  // Keep the size and budget checks above even for an interval. Publishing a filter
  // where there was none could skip a probe part and hide an evaluation error.
  if (range_only) {
    filter->PublishKeys({}, range_only->first, range_only->second);
    return filter;
  }
  ARROW_RETURN_NOT_OK(filter->memory_.Resize(bytes));
  filter->words_.assign(Narrow<std::size_t>(bytes) / sizeof(std::uint32_t), 0);
  filter->blocks_ = filter->words_.data();
  filter->block_mask_ = (filter->words_.size() / kWordsPerBlock) - 1;
  filter->bits_bytes_ = bytes;
  return filter;
}

std::shared_ptr<KeyFilter> KeyFilter::AllocateBitmap(int64_t low, int64_t span,
                                                     MemoryBudget* budget) {
  const int64_t words = (span + 63) / 64;
  const int64_t bytes = words * Narrow<int64_t>(sizeof(std::uint64_t));
  // SampleRejectsKeys declines under pressure. Avoid charging a bitmap that would
  // itself cross that threshold, then recheck in case another task reserved memory.
  if (budget != nullptr) {
    const auto limit = budget->limit();
    if (limit && budget->bytes_allocated() > (*limit / 2) - bytes) {
      return nullptr;
    }
  }
  auto filter = std::shared_ptr<KeyFilter>(new KeyFilter());
  filter->memory_.Reset(budget);
  if (!filter->memory_.Resize(bytes).ok() || (budget != nullptr && budget->under_pressure())) {
    return nullptr;
  }
  filter->exact_bits_.resize(Narrow<std::size_t>(words));
  filter->exact_base_ = static_cast<std::uint64_t>(low);
  filter->bits_bytes_ = bytes;
  return filter;
}

std::shared_ptr<KeyFilter> KeyFilter::TryMakeJoinBitmap(int64_t rows, int64_t low, int64_t high,
                                                        MemoryBudget* budget) {
  // Keep the Bloom publication gates and bound both the absolute working set and
  // the cost of outliers. At 64 bits per row we spend at most 4x the Bloom target.
  constexpr int64_t kMaxSpan = int64_t{96} * 1024 * 1024 * 8;
  const Int128 span = Int128{high} - low + 1;
  if (span > kMaxSpan || span > Int128{64} * rows || BloomBytes(rows, budget) == 0) {
    return nullptr;
  }
  try {
    auto filter = AllocateBitmap(low, static_cast<int64_t>(span), budget);
    if (filter) {
      filter->keys_ = rows;
      filter->PublishKeys({}, low, high);
    }
    return filter;
  } catch (const std::bad_alloc&) {
    return nullptr;
  }
}

std::shared_ptr<const KeyFilter> KeyFilter::TryMakeOffsetBitmap(
    int64_t low, std::span<const std::uint32_t> offsets, MemoryBudget* budget) {
  // The last offset counts all indexed rows. Even with duplicates it bounds the number
  // of distinct keys, so a dense or oversized index can decline before allocating.
  const auto span = Narrow<int64_t>(offsets.size() - 1);
  if (span > kMaxBitmapSpan || offsets.back() > span / kSpanPerKey) {
    return nullptr;
  }
  try {
    auto filter = AllocateBitmap(low, span, budget);
    if (!filter) {
      return nullptr;
    }
    for (std::size_t i = 0; i + 1 < offsets.size(); ++i) {
      if (offsets[i] != offsets[i + 1]) {
        filter->exact_bits_[i / 64] |= std::uint64_t{1} << (i % 64);
        ++filter->keys_;
      }
    }
    return filter;
  } catch (const std::bad_alloc&) {
    return nullptr;
  }
}

std::shared_ptr<const KeyFilter> KeyFilter::TryMakeComponentBitmap(
    std::span<const std::shared_ptr<arrow::RecordBatch>> chunks, int column, MemoryBudget* budget) {
  if (budget != nullptr && budget->under_pressure()) {
    return nullptr;
  }
  try {
    // At most 4 MiB. Widen before subtracting so even opposite int64 extremes safely decline.
    constexpr int64_t kMaxSpan = int64_t{32} * 1024 * 1024;
    int64_t low = std::numeric_limits<int64_t>::max();
    int64_t high = std::numeric_limits<int64_t>::min();
    const auto bounds = [&](const auto& values) {
      for (int64_t row = 0; row < values.length(); ++row) {
        const int64_t key = values.Value(row);
        low = std::min(low, key);
        high = std::max(high, key);
      }
      return Int128{high} - low < kMaxSpan;
    };
    if (!VisitComponent(chunks, column, bounds) || high < low) {
      return nullptr;
    }
    const int64_t span = high - low + 1;
    auto filter = AllocateBitmap(low, span, budget);
    if (!filter) {
      return nullptr;
    }
    // Repeated component values are common in composite keys. Only count the first insertion.
    const auto insert = [&](const auto& values) {
      for (int64_t row = 0; row < values.length(); ++row) {
        const auto index = static_cast<std::uint64_t>(values.Value(row)) - filter->exact_base_;
        const auto bit = std::uint64_t{1} << (index % 64);
        auto& word = filter->exact_bits_[index / 64];
        filter->keys_ += (word & bit) == 0 ? 1 : 0;
        word |= bit;
      }
      return filter->keys_ <= span / kSpanPerKey;
    };
    if (!VisitComponent(chunks, column, insert)) {
      return nullptr;
    }
    return filter;
  } catch (const std::bad_alloc&) {
    return nullptr;
  }
}

bool KeyFilter::ReserveKeys(int64_t count) {
  return count > 0 && memory_.Resize(bits_bytes_ + (count * Narrow<int64_t>(sizeof(Int128)))).ok();
}

void KeyFilter::Add(std::uint64_t hash) {
  if (words_.empty()) {
    return;  // A completed range has no Bloom bits to set.
  }
  std::uint32_t* block = words_.data() + BlockAt(hash);
  for (std::size_t word = 0; word < kWordsPerBlock; ++word) {
    block[word] |= MaskWord(hash, word);
  }
}

void KeyFilter::Add(std::span<const std::uint64_t> hashes) {
  for (const std::uint64_t hash : hashes) {
    Add(hash);
  }
}

void KeyFilter::PublishKeys(std::vector<Int128> keys, const Int128& min, const Int128& max) {
  key_range_ = KeyRange{.min = min, .max = max};
  dense_range_.reset();
  if (keys.empty()) {
    return;  // the interval alone: above kMaxPublishedKeys the values were never collected
  }
  // The bits plus exactly these values, as an absolute charge: a ReserveKeys of the same count
  // already made it, and this asks for the same total again, which costs nothing. A refusal keeps
  // the old reservation (MemoryReservation::Resize), so dropping the values is all that is needed:
  // the interval still prunes, and a filter that prunes fewer parts is slower and never wrong.
  const int64_t bytes =
      bits_bytes_ + (Narrow<int64_t>(keys.size()) * Narrow<int64_t>(sizeof(Int128)));
  if (!memory_.Resize(bytes).ok()) {
    return;
  }
  std::ranges::sort(keys);
  const auto low = Int128ToInt64(min);
  const auto high = Int128ToInt64(max);
  if (low && high && keys.front() == min && keys.back() == max &&
      std::ranges::adjacent_find(keys, [](Int128 a, Int128 b) { return a < b && a != b - 1; }) ==
          keys.end()) {
    dense_range_ = std::pair{*low, *high};
  }
  keys.erase(std::ranges::unique(keys).begin(), keys.end());
  key_values_ = std::move(keys);
}

void KeyFilter::TryBuildExactBitmap() {
  // The bitmap is optional. Leave room for the rest of the query, even when the reservation
  // would fit by itself.
  const auto* budget = memory_.budget();
  if (key_values_.empty() || !exact_bits_.empty() ||
      (budget != nullptr && budget->under_pressure())) {
    return;
  }
  const int64_t bytes = memory_.bytes();
  const auto low = Int128ToInt64(key_values_.front());
  const auto high = Int128ToInt64(key_values_.back());
  // For a sparse, bounded integer span the bitmap gives an exact scan test without hashing.
  // Limit it to 512 KiB so a wider span can keep using the Bloom filter.
  if (low && high) {
    const Int128 span = Int128{*high} - Int128{*low} + 1;
    if (span <= kMaxBitmapSpan &&
        span >= Int128{Narrow<int64_t>(key_values_.size())} * kSpanPerKey) {
      const auto words = (static_cast<int64_t>(span) + 63) / 64;
      const auto bitmap_bytes = words * Narrow<int64_t>(sizeof(std::uint64_t));
      if (memory_.Resize(bytes + bitmap_bytes).ok()) {
        try {
          exact_bits_.resize(Narrow<std::size_t>(words));
        } catch (const std::bad_alloc&) {
          // The optional bitmap must not turn a usable Bloom filter into a failed build.
          static_cast<void>(memory_.Resize(bytes));
        }
        if (!exact_bits_.empty()) {
          exact_base_ = static_cast<std::uint64_t>(*low);
          for (const Int128 key : key_values_) {
            AddExact(static_cast<int64_t>(key));
          }
        }
      }
    }
  }
}

bool KeyFilter::MayHoldAKeyIn(const Int128& min, const Int128& max) const {
  if (!key_range_.has_value()) {
    return true;  // nothing published: this filter rules out no part
  }
  if (!key_values_.empty()) {
    // The first key at or after the part's lowest value; the part holds it when it is also at or
    // before the part's highest. One binary search a part, which is why publishing the values is
    // worth it even when they rule out nothing.
    const auto key = std::ranges::lower_bound(key_values_, min);
    return key != key_values_.end() && *key <= max;
  }
  return max >= key_range_->min && min <= key_range_->max;
}

}  // namespace antb1::exec
