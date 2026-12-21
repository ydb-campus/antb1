#include "union_distinct.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/compute/api_vector.h>

#include "antb1/common/check.h"
#include "antb1/common/narrow.h"
#include "antb1/exec/profile.h"

#include "double_key.h"
#include "group_table.h"
#include "partition_lanes.h"
#include "pool_vector.h"

namespace antb1::exec {
namespace {
constexpr std::size_t kMaxUnionLanes = 16;
constexpr std::size_t kMaxLanes = 32;
constexpr std::uint32_t kFirst = 1U << 31U;
constexpr int64_t kTileRows = 32'768;
constexpr int64_t kMinUnionGroups = kTileRows / 2;
constexpr int64_t kWindowRows = 16 * kTileRows;
constexpr int64_t kMaxPieces = 64;
constexpr int64_t kTileBinaryBytes = GroupTable::kMaxJoinedKeyBytes;

// Up to 16 MiB of narrow fixed-width keys can share one round of worker dispatch.
// Retain the smaller window for wide rows and variable-length payloads.
int64_t MembershipWindow(const arrow::RecordBatch& rows) {
  int remaining = 8;
  for (const auto& column : rows.columns()) {
    const int width = column->type()->byte_width();
    if (width <= 0 || width > remaining) {
      return kWindowRows;
    }
    remaining -= width;
  }
  return kMaxPieces * kTileRows;
}

int64_t BinaryBytes(const arrow::RecordBatch& rows, int64_t start, int64_t count) {
  int64_t bytes = 0;
  for (const auto& column : rows.columns()) {
    if (column->type_id() == arrow::Type::BINARY || column->type_id() == arrow::Type::STRING) {
      const auto& binary = static_cast<const arrow::BinaryArray&>(*column);
      bytes += binary.value_offset(start + count) - binary.value_offset(start);
      if (bytes >= kTileBinaryBytes) {
        return kTileBinaryBytes;
      }
    }
  }
  return bytes;
}

arrow::Result<std::unique_ptr<arrow::Buffer>> Hashes(const arrow::compute::ExecBatch& keys,
                                                     arrow::MemoryPool* pool) {
  ARROW_ASSIGN_OR_RAISE(
      auto buffer,
      arrow::AllocateBuffer(keys.length * static_cast<int64_t>(sizeof(std::uint64_t)), pool));
  ARROW_RETURN_NOT_OK(KeyHashes(
      keys, std::span(buffer->mutable_data_as<std::uint64_t>(), Narrow<std::size_t>(keys.length))));
  return buffer;
}
arrow::Result<arrow::compute::ExecBatch> NormalizedKeys(const arrow::RecordBatch& rows,
                                                        arrow::MemoryPool* pool) {
  arrow::compute::ExecBatch keys(rows);
  for (auto& key : keys.values) {
    if (key.type()->id() == arrow::Type::DOUBLE) {
      ARROW_ASSIGN_OR_RAISE(auto normalized, NormalizeDoubleKey(key.make_array(), pool));
      key = normalized;
    }
  }
  return keys;
}

}  // namespace

// Index a union's retained rows by hash. Equal hashes still compare the complete row.
// Each worker owns one directory. Dense entries let a window translate its newly inserted
// locations to the compact output without probing a second time.
class DistinctSet::Index {
 public:
  struct Entry {
    std::uint64_t hash;
    std::uint32_t batch;
    std::uint32_t row;
  };
  explicit Index(arrow::MemoryPool* pool)
      : pool_(pool), slots_(pool), entries_(pool), matched_(pool) {}
  std::size_t size() const { return entries_.size(); }
  void Prefetch(std::uint64_t hash) const {
    if (!slots_.empty()) {
      __builtin_prefetch(slots_.data() + (static_cast<std::size_t>(hash) & (slots_.size() - 1)));
    }
  }
  Entry& entry(std::size_t id) { return entries_[id]; }

  arrow::Status TrackMatches() { return matched_.Assign(entries_.size(), 0); }
  bool Matched(std::size_t id, std::uint32_t input) const { return matched_[id] == input; }

  enum class Match : std::uint8_t { kMiss, kHit, kAdvanced };
  template <class Equal>
  Match Mark(std::uint64_t hash, std::uint32_t input, const Equal& equal) {
    if (slots_.empty()) {
      return Match::kMiss;
    }
    const auto packed = slots_[FindSlot(hash, equal)];
    if (packed == 0) {
      return Match::kMiss;
    }
    auto& matched = matched_[static_cast<std::uint32_t>(packed) - 1];
    if (matched == input - 1) {
      matched = input;
      return Match::kAdvanced;
    }
    return Match::kHit;
  }

  template <class Equal>
  arrow::Result<bool> Insert(Entry value, const Equal& equal) {
    if (slots_.empty()) {
      ARROW_RETURN_NOT_OK(slots_.Assign(256, 0));
    }
    auto slot = FindSlot(value.hash, equal);
    const auto tag = value.hash & kTagMask;
    if (slots_[slot] != 0) {
      return false;
    }
    if (entries_.size() >= kMaxKeyTableGroups) {
      return arrow::Status::OutOfMemory("too many distinct rows in a set operation partition");
    }
    if (entries_.size() == entries_.capacity()) {
      ARROW_RETURN_NOT_OK(entries_.Reserve(std::max<std::size_t>(256, 2 * entries_.size())));
    }
    if (entries_.size() >= slots_.size() - (slots_.size() / 4)) {
      PoolVector<std::uint64_t> larger(pool_);
      ARROW_RETURN_NOT_OK(larger.Assign(2 * slots_.size(), 0));
      for (std::size_t i = 0; i < entries_.size(); ++i) {
        larger[Vacant(entries_[i].hash, larger)] = (entries_[i].hash & kTagMask) | (i + 1);
      }
      slots_ = std::move(larger);
      slot = Vacant(value.hash, slots_);
    }
    entries_.push_back(value);
    slots_[slot] = tag | entries_.size();
    return true;
  }

  int64_t hits = 0;
  int64_t advanced = 0;
  std::chrono::nanoseconds elapsed{};

 private:
  template <class Equal>
  std::size_t FindSlot(std::uint64_t hash, const Equal& equal) const {
    const auto mask = slots_.size() - 1;
    auto slot = static_cast<std::size_t>(hash) & mask;
    const auto tag = hash & kTagMask;
    while (const auto packed = slots_[slot]) {
      if ((packed & kTagMask) == tag) {
        const auto& previous = entries_[static_cast<std::uint32_t>(packed) - 1];
        if (hash == previous.hash && equal(previous)) {
          break;
        }
      }
      slot = (slot + 1) & mask;
    }
    return slot;
  }

  static std::size_t Vacant(std::uint64_t hash, const PoolVector<std::uint64_t>& slots) {
    const auto mask = slots.size() - 1;
    auto at = static_cast<std::size_t>(hash) & mask;
    while (slots[at] != 0) {
      at = (at + 1) & mask;
    }
    return at;
  }
  arrow::MemoryPool* pool_;
  static constexpr std::uint64_t kTagMask = 0xffffffff00000000ULL;
  PoolVector<std::uint64_t> slots_;
  PoolVector<Entry> entries_;
  PoolVector<std::uint32_t> matched_;
};

struct DistinctSet::Piece {
  std::shared_ptr<arrow::RecordBatch> rows;
  arrow::RecordBatchVector fragments;
  int64_t length = 0;
  int64_t binary_bytes = 0;
  std::unique_ptr<arrow::Buffer> hashes;
  std::array<std::uint32_t, kMaxLanes + 1> offsets{};
  std::unique_ptr<arrow::Buffer> order;
  std::unique_ptr<arrow::Buffer> ranks;
  std::uint32_t output = 0;
};

DistinctSet::~DistinctSet() = default;

DistinctSet::DistinctSet(const ExecContext& ctx, Kind kind, ProfileNode* profile)
    : ctx_(ctx),
      kind_(kind),
      profile_(profile),
      kernels_(ctx.pool),
      output_(arrow::stl::allocator<std::shared_ptr<arrow::RecordBatch>>(ctx.pool)) {}

arrow::Status DistinctSet::Append(const std::shared_ptr<arrow::RecordBatch>& rows) {
  if (no_matches_) {
    return arrow::Status::OK();
  }
  const auto limit = ctx_.budget == nullptr ? std::nullopt : ctx_.budget->limit();
  const auto max_rows = kind_ == Kind::kUnion ? kWindowRows : MembershipWindow(*rows);
  for (int64_t start = 0; start < rows->num_rows();) {
    if (lanes_.empty()) {
      // Observe actual distinct rows before paying to repartition. A union running inside an
      // executor task must consume serially: nested waits could exhaust the shared executor.
      if (kind_ == Kind::kUnion &&
          (groups_ < kMinUnionGroups || ctx_.threads <= 1 || ctx_.executor == nullptr ||
           ctx_.executor->IsCurrentExecutor())) {
        // A serial union can test this gate on every tile. Report only its first refusal
        // after the distinct count qualifies, using the executor check already made.
        if (profile_ != nullptr && profile_->choices() != nullptr && !reported_lane_refusal_ &&
            groups_ >= kMinUnionGroups) {
          std::string_view reason = "on_worker";
          if (ctx_.threads <= 1) {
            reason = "single_thread";
          } else if (ctx_.executor == nullptr) {
            reason = "no_executor";
          }
          TraceChoice(profile_, "runtime", "distinct_lanes", plan::TraceOutcome::kRejected, reason,
                      {{"groups", groups_},
                       {"min_groups", kMinUnionGroups},
                       {"threads", ctx_.threads},
                       {"lanes", 1}});
          reported_lane_refusal_ = true;
        }
        const auto count = std::min(kTileRows, rows->num_rows() - start);
        ARROW_RETURN_NOT_OK(ConsumeSerial(rows->Slice(start, count)));
        start += count;
        continue;
      }
      ARROW_RETURN_NOT_OK(SeedLanes());
    }
    // Route retains a hash and an order for every candidate, and a rank for rows it can insert.
    // Leave the other half of the available space for input, directory growth and compaction.
    int64_t window = max_rows;
    if (limit.has_value()) {
      const int64_t route_bytes = static_cast<int64_t>(sizeof(std::uint64_t)) +
                                  ((kind_ != Kind::kUnion && input_ != 0 ? 1 : 2) *
                                   static_cast<int64_t>(sizeof(std::uint32_t)));
      const auto available = *limit - ctx_.budget->bytes_allocated();
      window = std::clamp<int64_t>(available / (2 * route_bytes), 1, max_rows);
      if (pending_rows_ >= window) {
        ARROW_RETURN_NOT_OK(Flush());
        continue;
      }
    }
    if (pending_.empty() || pending_.back().length == kTileRows ||
        pending_.back().fragments.size() >= 64) {
      pending_.emplace_back();
    }
    const auto count = std::min(
        {kTileRows - pending_.back().length, rows->num_rows() - start, window - pending_rows_});
    const auto binary_bytes = BinaryBytes(*rows, start, count);
    // Keep an oversized valid slice on its own. Only concatenate fragments whose total
    // variable-width bytes fit the tile limit, well below a binary array's 32-bit offset limit.
    if (pending_.back().length != 0 &&
        binary_bytes >= kTileBinaryBytes - pending_.back().binary_bytes) {
      pending_.emplace_back();
    }
    auto& piece = pending_.back();
    piece.fragments.push_back(rows->Slice(start, count));
    piece.binary_bytes += binary_bytes;
    start += count;
    piece.length += count;
    pending_rows_ += count;
    if (pending_rows_ >= window || pending_.size() >= kMaxPieces ||
        (ctx_.budget != nullptr && ctx_.budget->under_pressure())) {
      ARROW_RETURN_NOT_OK(Flush());
    }
  }
  return arrow::Status::OK();
}

arrow::internal::Executor* DistinctSet::ExecutorFor(int64_t rows) const {
  auto* executor = ctx_.executor;
  if (executor == nullptr || executor->IsCurrentExecutor() ||
      (kind_ != Kind::kUnion && rows < kTileRows / 2)) {
    return nullptr;
  }
  return executor;
}

arrow::Status DistinctSet::Flush() {
  if (pending_.empty()) {
    return arrow::Status::OK();
  }
  if (output_.size() > std::numeric_limits<std::uint32_t>::max() - pending_.size()) {
    return arrow::Status::OutOfMemory("too many batches of distinct set operation rows");
  }
  auto* executor = ExecutorFor(pending_rows_);
  if (kind_ != Kind::kUnion && executor != nullptr) {
    ++parallel_windows_;
  }
  ARROW_RETURN_NOT_OK(ForEach(executor, pending_.size(), [&](std::size_t i) {
    auto& piece = pending_[i];
    if (piece.fragments.size() == 1) {
      piece.rows = std::move(piece.fragments.front());
    } else {
      ARROW_ASSIGN_OR_RAISE(piece.rows,
                            arrow::ConcatenateRecordBatches(piece.fragments, ctx_.pool));
    }
    piece.fragments.clear();
    // Box columns before more than one worker reads the batch.
    (void)piece.rows->columns();
    return arrow::Status::OK();
  }));
  ARROW_RETURN_NOT_OK(
      ForEach(executor, pending_.size(), [&](std::size_t i) { return Route(pending_[i]); }));
  std::array<std::size_t, kMaxLanes> before{};
  ARROW_RETURN_NOT_OK(ForEach(executor, lanes_.size(), [&](std::size_t lane) {
    before[lane] = lanes_[lane].size();
    if (profile_ == nullptr || kind_ == Kind::kUnion) {
      return ProcessLane(lane);
    }
    const auto start = std::chrono::steady_clock::now();
    const auto status = ProcessLane(lane);
    lanes_[lane].elapsed += std::chrono::steady_clock::now() - start;
    return status;
  }));
  if (kind_ != Kind::kUnion && input_ != 0) {
    pending_.clear();
    pending_rows_ = 0;
    return arrow::Status::OK();
  }
  ARROW_RETURN_NOT_OK(
      ForEach(executor, pending_.size(), [&](std::size_t i) { return Compact(pending_[i]); }));
  const auto base = output_.size();
  for (auto& piece : pending_) {
    if (piece.rows != nullptr) {
      piece.output = Narrow<std::uint32_t>(output_.size());
      groups_ += piece.rows->num_rows();
      output_.push_back(std::move(piece.rows));
    }
  }
  ARROW_RETURN_NOT_OK(ForEach(executor, lanes_.size(), [&](std::size_t lane) {
    auto& index = lanes_[lane];
    const auto end = index.size();
    for (auto i = before[lane]; i < end; ++i) {
      auto& ref = index.entry(i);
      const auto& piece = pending_[ref.batch - base];
      ref.batch = piece.output;
      ref.row = piece.ranks->data_as<std::uint32_t>()[ref.row];
    }
    return arrow::Status::OK();
  }));
  pending_.clear();
  pending_rows_ = 0;
  return arrow::Status::OK();
}

arrow::Status DistinctSet::EndInput() {
  ARROW_RETURN_NOT_OK(Flush());
  if (kind_ != Kind::kUnion && !no_matches_) {
    if (input_ == 0) {
      no_matches_ = groups_ == 0;
      ARROW_RETURN_NOT_OK(ForEach(ExecutorFor(groups_), lanes_.size(),
                                  [&](std::size_t lane) { return lanes_[lane].TrackMatches(); }));
    } else if (kind_ == Kind::kIntersect) {
      no_matches_ =
          std::ranges::none_of(lanes_, [](const auto& lane) { return lane.advanced > 0; });
      for (auto& lane : lanes_) {
        lane.advanced = 0;
      }
    }
    ++input_;
  }
  return arrow::Status::OK();
}

arrow::Status DistinctSet::FinishMembership() {
  if (no_matches_) {
    output_.clear();
    return arrow::Status::OK();
  }
  auto* executor = ExecutorFor(groups_);
  const auto keep_mark = kind_ == Kind::kExcept ? 0U : input_ - 1;
  PoolVector<std::size_t> offsets(ctx_.pool);
  ARROW_RETURN_NOT_OK(offsets.Resize(output_.size()));
  std::size_t offset = 0;
  for (std::size_t batch = 0; batch < output_.size(); ++batch) {
    offsets[batch] = offset;
    offset += Narrow<std::size_t>(output_[batch]->num_rows());
  }
  PoolVector<std::uint8_t> kept(ctx_.pool);
  ARROW_RETURN_NOT_OK(kept.Assign(offset, 0));
  ARROW_RETURN_NOT_OK(ForEach(executor, lanes_.size(), [&](std::size_t lane) {
    auto& index = lanes_[lane];
    for (std::size_t id = 0; id < index.size(); ++id) {
      if (index.Matched(id, keep_mark)) {
        const auto& ref = index.entry(id);
        // Each first-seen location has exactly one owner even when batches span lanes.
        kept[offsets[ref.batch] + ref.row] = 1;
      }
    }
    return arrow::Status::OK();
  }));
  lanes_.clear();
  return ForEach(executor, output_.size(), [&](std::size_t batch) -> arrow::Status {
    auto& rows = output_[batch];
    arrow::UInt32Builder selected(ctx_.pool);
    for (std::uint32_t row = 0; row < rows->num_rows(); ++row) {
      if (kept[offsets[batch] + row] != 0) {
        ARROW_RETURN_NOT_OK(selected.Append(row));
      }
    }
    if (selected.length() == 0) {
      rows.reset();
    } else if (selected.length() != rows->num_rows()) {
      ARROW_ASSIGN_OR_RAISE(auto ids, selected.Finish());
      arrow::compute::ExecContext kernels(ctx_.pool);
      ARROW_ASSIGN_OR_RAISE(
          auto taken,
          arrow::compute::Take(rows, ids, arrow::compute::TakeOptions::NoBoundsCheck(), &kernels));
      rows = taken.record_batch();
    }
    return arrow::Status::OK();
  });
}

arrow::Status DistinctSet::Finish(int64_t* difference_count) {
  if (profile_ != nullptr) {
    if (profile_->choices() != nullptr && lanes_.empty() && !reported_lane_refusal_) {
      std::string_view reason = "empty";
      if (serial_ != nullptr) {
        reason = groups_ < kMinUnionGroups ? "few_groups" : "no_more_rows";
      }
      TraceChoice(profile_, "runtime", "distinct_lanes", plan::TraceOutcome::kSkipped, reason,
                  {{"groups", groups_},
                   {"min_groups", kind_ == Kind::kUnion ? kMinUnionGroups : 0},
                   {"threads", ctx_.threads},
                   {"lanes", serial_ != nullptr ? 1 : 0}});
    }
    profile_->Add("groups", MetricUnit::kCount, groups_);
    profile_->Add("distinct_lanes", MetricUnit::kCount,
                  Narrow<int64_t>(serial_ != nullptr ? 1U : lanes_.size()));
    if (kind_ != Kind::kUnion) {
      const std::string prefix = kind_ == Kind::kExcept ? "except" : "intersect";
      profile_->Add(prefix + "_parallel_windows", MetricUnit::kCount, parallel_windows_);
      for (std::size_t lane = 0; lane < lanes_.size(); ++lane) {
        profile_->Add("lookup_hits", MetricUnit::kCount, lanes_[lane].hits);
        profile_->Add(prefix + "_lane_" + std::to_string(lane) + "_ns", MetricUnit::kNanos,
                      lanes_[lane].elapsed.count());
      }
    }
  }
  if (difference_count != nullptr) {
    ANTB1_CHECK(kind_ == Kind::kExcept);
    // Every later input sets the same mark. Only the first hit on a key advances it.
    *difference_count = groups_;
    for (const auto& lane : lanes_) {
      *difference_count -= lane.advanced;
    }
    output_.clear();
  } else if (kind_ != Kind::kUnion) {
    ARROW_RETURN_NOT_OK(FinishMembership());
  }
  lanes_.clear();
  serial_.reset();
  return arrow::Status::OK();
}
Batch DistinctSet::Next() {
  while (next_ < output_.size() && output_[next_] == nullptr) {
    ++next_;
  }
  if (next_ == output_.size()) {
    return {};
  }
  return {.data = std::move(output_[next_++]), .selection = nullptr};
}

std::size_t DistinctSet::Lane(std::uint64_t hash) const {
  return (hash >> 32U) & (lanes_.size() - 1);
}
arrow::Result<KeyIds> ConsumeDistinctKeys(const arrow::RecordBatch& rows,
                                          std::unique_ptr<KeyTable>& table,
                                          arrow::compute::ExecContext& kernels,
                                          MemoryBudget* budget, ProfileNode* profile) {
  ARROW_ASSIGN_OR_RAISE(auto keys, NormalizedKeys(rows, kernels.memory_pool()));
  if (table == nullptr) {
    ARROW_ASSIGN_OR_RAISE(table, MakeKeyTable(keys.GetTypes(), &kernels, {}, budget, profile));
  }
  return table->Consume(keys);
}

arrow::Result<std::shared_ptr<arrow::UInt32Array>> FirstDistinctRows(const KeyIds& ids,
                                                                     arrow::MemoryPool* pool) {
  const auto added = ids.after - ids.before;
  arrow::UInt32Builder selected(pool);
  ARROW_RETURN_NOT_OK(selected.Reserve(added));
  ARROW_ASSIGN_OR_RAISE(auto seen, arrow::AllocateEmptyBitmap(added, pool));
  for (std::uint32_t row = 0; row < ids.ids.size(); ++row) {
    const auto id = ids.ids[row];
    if (id >= ids.before && !arrow::bit_util::GetBit(seen->data(), id - ids.before)) {
      arrow::bit_util::SetBit(seen->mutable_data(), id - ids.before);
      selected.UnsafeAppend(row);
    }
  }
  std::shared_ptr<arrow::UInt32Array> positions;
  ARROW_RETURN_NOT_OK(selected.Finish(&positions));
  return positions;
}

arrow::Status DistinctSet::ConsumeSerial(const std::shared_ptr<arrow::RecordBatch>& rows) {
  ARROW_ASSIGN_OR_RAISE(const auto ids,
                        ConsumeDistinctKeys(*rows, serial_, kernels_, ctx_.budget, profile_));
  const auto added = ids.after - ids.before;
  if (added == 0) {
    return arrow::Status::OK();
  }
  ARROW_ASSIGN_OR_RAISE(const auto positions, FirstDistinctRows(ids, ctx_.pool));
  ARROW_ASSIGN_OR_RAISE(
      const auto taken,
      arrow::compute::Take(rows, positions, arrow::compute::TakeOptions::NoBoundsCheck(),
                           &kernels_));
  (void)taken.record_batch()->columns();
  output_.push_back(taken.record_batch());
  groups_ += added;
  return arrow::Status::OK();
}

arrow::Status DistinctSet::SeedLanes() {
  // Reuse the first occurrences already retained for output. Release the serial hash table
  // before allocating its replacements under the same query memory limit.
  serial_.reset();
  const auto max_lanes = kind_ != Kind::kUnion ? kMaxLanes : kMaxUnionLanes;
  const auto count = std::bit_ceil(std::min(max_lanes, Narrow<std::size_t>(ctx_.threads)));
  for (std::size_t i = 0; i < count; ++i) {
    lanes_.emplace_back(ctx_.pool);
  }
  for (std::size_t batch = 0; batch < output_.size(); ++batch) {
    ARROW_ASSIGN_OR_RAISE(const auto keys, NormalizedKeys(*output_[batch], ctx_.pool));
    ARROW_ASSIGN_OR_RAISE(const auto hashes, Hashes(keys, ctx_.pool));
    const auto count_rows = Narrow<std::uint32_t>(keys.length);
    for (std::uint32_t row = 0; row < count_rows; ++row) {
      const Index::Entry ref{.hash = hashes->data_as<std::uint64_t>()[row],
                             .batch = Narrow<std::uint32_t>(batch),
                             .row = row};
      ARROW_RETURN_NOT_OK(
          lanes_[Lane(ref.hash)].Insert(ref, [](const auto&) { return false; }).status());
    }
  }
  TraceChoice(profile_, "runtime", "distinct_lanes", plan::TraceOutcome::kApplied,
              kind_ == Kind::kUnion ? "promote_union" : "membership_index",
              {{"groups", groups_},
               {"min_groups", kind_ == Kind::kUnion ? kMinUnionGroups : 0},
               {"threads", ctx_.threads},
               {"lanes", count},
               {"max_lanes", max_lanes}});
  return arrow::Status::OK();
}

arrow::Status DistinctSet::Route(Piece& piece) {
  ARROW_ASSIGN_OR_RAISE(const auto keys, NormalizedKeys(*piece.rows, ctx_.pool));
  ARROW_ASSIGN_OR_RAISE(piece.hashes, Hashes(keys, ctx_.pool));
  const auto hashes =
      std::span(piece.hashes->data_as<std::uint64_t>(), Narrow<std::size_t>(keys.length));
  const auto bytes = piece.rows->num_rows() * static_cast<int64_t>(sizeof(std::uint32_t));
  if (kind_ == Kind::kUnion || input_ == 0) {
    ARROW_ASSIGN_OR_RAISE(piece.ranks, arrow::AllocateBuffer(bytes, ctx_.pool));
  }
  for (const auto hash : hashes) {
    ++piece.offsets[Lane(hash) + 1];
  }
  std::partial_sum(piece.offsets.begin(), piece.offsets.end(), piece.offsets.begin());
  auto next = piece.offsets;
  ARROW_ASSIGN_OR_RAISE(piece.order, arrow::AllocateBuffer(bytes, ctx_.pool));
  auto* order = piece.order->mutable_data_as<std::uint32_t>();
  for (std::uint32_t i = 0; i < hashes.size(); ++i) {
    order[next[Lane(hashes[i])]++] = i;
  }
  return arrow::Status::OK();
}

arrow::Status DistinctSet::ProcessLane(std::size_t lane) {
  const auto base = output_.size();
  auto& index = lanes_[lane];
  int64_t hits = 0;
  int64_t advanced = 0;
  for (std::size_t j = 0; j < pending_.size(); ++j) {
    auto& piece = pending_[j];
    const auto& columns = piece.rows->columns();
    const auto batch_id = Narrow<std::uint32_t>(base + j);
    const auto* hashes = piece.hashes->data_as<std::uint64_t>();
    auto* order = piece.order->mutable_data_as<std::uint32_t>();
    for (auto i = piece.offsets[lane]; i < piece.offsets[lane + 1]; ++i) {
      constexpr std::uint32_t kPrefetch = 16;
      if (i + kPrefetch < piece.offsets[lane + 1]) {
        index.Prefetch(hashes[order[i + kPrefetch]]);
      }
      const auto row = order[i];
      const auto equal = [&](const Index::Entry& ref) {
        const auto& other =
            ref.batch < base ? *output_[ref.batch] : *pending_[ref.batch - base].rows;
        const auto options =
            arrow::EqualOptions::Defaults().nans_equal(true).signed_zeros_equal(true);
        const auto& other_columns = other.columns();
        for (std::size_t c = 0; c < columns.size(); ++c) {
          if (!columns[c]->RangeEquals(row, row + 1, ref.row, *other_columns[c], options)) {
            return false;
          }
        }
        return true;
      };
      if (kind_ != Kind::kUnion && input_ != 0) {
        // Every later EXCEPT operand excludes keys independently.
        const auto mark = kind_ == Kind::kExcept ? 1U : input_;
        const auto match = index.Mark(hashes[row], mark, equal);
        hits += match != Index::Match::kMiss ? 1 : 0;
        advanced += match == Index::Match::kAdvanced ? 1 : 0;
      } else {
        ARROW_ASSIGN_OR_RAISE(
            const bool first,
            index.Insert({.hash = hashes[row], .batch = batch_id, .row = row}, equal));
        if (first) {
          order[i] |= kFirst;
        }
      }
    }
  }
  index.hits += hits;
  index.advanced += advanced;
  return arrow::Status::OK();
}

arrow::Status DistinctSet::Compact(Piece& piece) const {
  arrow::UInt32Builder selected(ctx_.pool);
  ARROW_RETURN_NOT_OK(selected.Reserve(piece.rows->num_rows()));
  auto* flags = piece.ranks->mutable_data_as<std::uint32_t>();
  const auto* order = piece.order->data_as<std::uint32_t>();
  for (int64_t i = 0; i < piece.length; ++i) {
    flags[order[i] & ~kFirst] = order[i] >> 31U;
  }
  for (std::uint32_t row = 0; row < piece.rows->num_rows(); ++row) {
    if (flags[row] != 0) {
      flags[row] = Narrow<std::uint32_t>(selected.length());
      selected.UnsafeAppend(row);
    }
  }
  if (selected.length() == 0) {
    piece.rows.reset();
  } else {
    ARROW_ASSIGN_OR_RAISE(const auto positions, selected.Finish());
    arrow::compute::ExecContext kernels(ctx_.pool);
    ARROW_ASSIGN_OR_RAISE(
        const auto taken,
        arrow::compute::Take(piece.rows, positions, arrow::compute::TakeOptions::NoBoundsCheck(),
                             &kernels));
    piece.rows = taken.record_batch();
    (void)piece.rows->columns();
  }
  return arrow::Status::OK();
}

}  // namespace antb1::exec
