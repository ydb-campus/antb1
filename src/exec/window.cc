#include "window.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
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
#include <arrow/util/byte_size.h>

#include "antb1/common/narrow.h"
#include "antb1/exec/memory_budget.h"
#include "antb1/exec/profile.h"
#include "antb1/exec/sort.h"
#include "antb1/plan/sql_status.h"
#include "antb1/plan/types.h"

#include "gather.h"
#include "group_table.h"
#include "grouped_aggregate_program.h"
#include "packed_order.h"
#include "partition_lanes.h"
#include "pool_vector.h"
#include "rank_neighbors.h"
#include "slice.h"
#include "window_prefix.h"
#include "work_splits.h"

namespace antb1::exec {
namespace {

using RowRef = SortBuffer::RowRef;
constexpr std::uint32_t kChunkRows = 64 * 1024;

arrow::Status Charge(MemoryReservation& memory, std::size_t count, std::size_t width) {
  const auto remaining =
      static_cast<std::size_t>(std::numeric_limits<int64_t>::max() - memory.bytes());
  if (count > remaining / width) {
    return arrow::Status::CapacityError("window container size overflow");
  }
  return memory.Resize(memory.bytes() + Narrow<int64_t>(count * width));
}

// Charge container growth before allocating it, including the brief coexistence of the old
// and new storage. Capacity is implementation-defined, so account for the actual allocation too.
template <class T>
arrow::Status Reserve(std::vector<T>& values, std::size_t size, MemoryReservation& memory) {
  if (size <= values.capacity()) {
    return arrow::Status::OK();
  }
  const std::size_t old = values.capacity();
  const std::size_t capacity = std::max(size, old + (old / 2));
  ARROW_RETURN_NOT_OK(Charge(memory, capacity, sizeof(T)));
  values.reserve(capacity);
  ARROW_RETURN_NOT_OK(Charge(memory, values.capacity() - capacity, sizeof(T)));
  return memory.Resize(memory.bytes() - Narrow<int64_t>(old * sizeof(T)));
}

bool SamePartition(const plan::WindowCall& a, const plan::WindowCall& b) {
  return std::ranges::equal(a.partition_by, b.partition_by,
                            [](const plan::BoundColumn& x, const plan::BoundColumn& y) {
                              return x.index == y.index && x.type == y.type;
                            });
}

bool UsesRowsPrefix(const plan::WindowCall& call) {
  return call.kind == plan::WindowCall::Kind::kRowNumber ||
         call.frame == plan::WindowCall::Frame::kRowsPrefix;
}

bool SameSpecification(const plan::WindowCall& a, const plan::WindowCall& b) {
  const auto whole = [](const plan::WindowCall& call) {
    return call.frame == plan::WindowCall::Frame::kWholePartition;
  };
  return whole(a) == whole(b) && SamePartition(a, b) &&
         std::ranges::equal(a.order_by, b.order_by, [](const auto& x, const auto& y) {
           return x.column.index == y.column.index && x.column.type == y.column.type &&
                  x.descending == y.descending && x.nulls_first == y.nulls_first;
         });
}

struct Results {
  std::vector<std::shared_ptr<arrow::Array>> chunks;
  std::vector<const arrow::Array*> arrays;
};

struct Specification {
  explicit Specification(arrow::MemoryPool* pool)
      : ids(pool), groups(pool), positions(pool), direct_first(pool) {}
  std::vector<std::size_t> calls;
  PoolVector<std::uint32_t> ids;  // input row -> group
  PoolVector<RowRef> groups;      // group -> finalized chunk/row
  PoolVector<RowRef> positions;   // input row -> running result chunk/row
  int64_t packed_rows = 0;
  std::size_t rank_splits = 0;
  bool local_rank_order = false;
  bool input_row_numbers = false;
  std::vector<Results> results;
  std::vector<arrow::ArrayVector> direct;
  PoolVector<std::size_t> direct_first;
  std::shared_ptr<arrow::Array> ranks;         // shared by identical RANK calls, in input row order
  std::unique_ptr<arrow::Buffer> row_numbers;  // sorted ordinals in input row order
  std::shared_ptr<arrow::Array> ordered_average;  // one value per consecutive sorted partition
};

bool SharesRankOrder(const plan::WindowCall& average, const plan::WindowCall& rank) {
  if (average.kind != plan::WindowCall::Kind::kAggregate ||
      average.frame != plan::WindowCall::Frame::kWholePartition ||
      average.aggregate != plan::AggKind::kAvg || average.arguments.size() != 1 ||
      rank.kind != plan::WindowCall::Kind::kRank || rank.order_by.empty()) {
    return false;
  }
  const auto type = average.arguments.front().type;
  if (!plan::IsInteger(type) && type != plan::LogicalType::kDecimal) {
    return false;
  }
  const auto n = rank.partition_by.size();
  const auto m = average.partition_by.size();
  if (m < n || m - n > rank.order_by.size()) {
    return false;
  }
  const auto same_column = [](const auto& a, const auto& b) {
    return a.index == b.index && a.type == b.type;
  };
  return std::ranges::equal(rank.partition_by, std::span(average.partition_by).first(n),
                            same_column) &&
         std::ranges::equal(std::span(average.partition_by).subspan(n),
                            std::span(rank.order_by).first(m - n), same_column, std::identity{},
                            &plan::SortKey::column);
}

struct DirectColumn {
  struct Storage {
    std::shared_ptr<arrow::Buffer> values;
    std::shared_ptr<arrow::Buffer> validity;
    int64_t size;
  };
  DirectColumn(const plan::WindowCall& value, arrow::MemoryPool* pool)
      : call(value), arguments(pool), first(pool), pieces(pool) {}
  const plan::WindowCall& call;
  PoolVector<const arrow::Array*> arguments;
  PoolVector<std::size_t> first;
  PoolVector<WindowPrefixPiece> pieces;
  std::vector<Storage> buffers;
  std::size_t width = 0;
  std::size_t batch_rows = 0;
};

arrow::Result<std::vector<DirectColumn>> MakeDirectColumns(
    const Specification& spec, const std::vector<plan::WindowCall>& calls,
    const arrow::RecordBatchVector& input, const ExecContext& ctx, MemoryReservation& scratch) {
  std::vector<DirectColumn> result;
  ARROW_RETURN_NOT_OK(Reserve(result, spec.calls.size(), scratch));
  for (auto index : spec.calls) {
    const auto& call = calls[index];
    const auto type = plan::ToArrow(call.type);
    if (!UsesRowsPrefix(call) || type->byte_width() <= 0) {
      return std::vector<DirectColumn>{};
    }
    auto& column = result.emplace_back(call, ctx.pool);
    column.width = Narrow<std::size_t>(type->byte_width());
    column.batch_rows =
        std::min(Narrow<std::size_t>(ctx.batch_size), static_cast<std::size_t>(kChunkRows));
    ARROW_RETURN_NOT_OK(column.first.Resize(input.size()));
    std::size_t pieces = 0;
    for (std::size_t j = 0; j < input.size(); ++j) {
      column.first[j] = pieces;
      const auto length = Narrow<std::size_t>(input[j]->num_rows());
      pieces += 1 + ((length - 1) / column.batch_rows);
    }
    ARROW_RETURN_NOT_OK(column.pieces.Resize(pieces));
    ARROW_RETURN_NOT_OK(Reserve(column.buffers, pieces, scratch));
    for (const auto& batch : input) {
      for (std::size_t offset = 0; offset < Narrow<std::size_t>(batch->num_rows());
           offset += column.batch_rows) {
        const auto length =
            std::min(column.batch_rows, Narrow<std::size_t>(batch->num_rows()) - offset);
        ARROW_ASSIGN_OR_RAISE(
            auto values, arrow::AllocateBuffer(Narrow<int64_t>(length * column.width), ctx.pool));
        ARROW_ASSIGN_OR_RAISE(auto validity,
                              arrow::AllocateBuffer(Narrow<int64_t>((length + 7) / 8), ctx.pool));
        std::memset(validity->mutable_data(), 0xff, Narrow<std::size_t>(validity->size()));
        column.pieces[column.buffers.size()] = {
            .values = values->mutable_data(), .validity = validity->mutable_data(), .nulls = 0};
        column.buffers.push_back({.values = std::move(values),
                                  .validity = std::move(validity),
                                  .size = Narrow<int64_t>(length)});
      }
    }
    if (!call.arguments.empty()) {
      ARROW_RETURN_NOT_OK(column.arguments.Resize(input.size()));
      for (std::size_t j = 0; j < input.size(); ++j) {
        column.arguments[j] =
            input[j]->columns()[Narrow<std::size_t>(call.arguments.front().index)].get();
      }
    }
  }
  return result;
}

struct OrderedLayout {
  explicit OrderedLayout(arrow::MemoryPool* pool)
      : permutation(pool), offsets(pool), starts(pool) {}
  int64_t packed_rows = 0;
  std::size_t parallel_bucket_chunks = 0;
  std::size_t rank_splits = 0;
  PoolVector<RowRef> permutation;
  PoolVector<std::size_t> offsets;
  PoolVector<std::uint8_t> starts;
  std::shared_ptr<arrow::Array> ranks;
};

struct WindowBuckets {
  const BatchPartition* source = nullptr;
  std::vector<std::size_t> chunks;  // one bucket per input batch, in stream order
};

// Each endpoint initially belongs to an upstream hash bucket. Keep equal SQL partition keys
// together. Even with every worker busy, separating a mixed bucket can let its sorts skip
// the partition keys. Use the spare endpoints for extra tasks on the same executor.
std::size_t SplitRankBuckets(std::span<RowRef> rows, std::span<std::size_t> ends,
                             const RowComparator& partition,
                             std::span<const RowComparator::KeyArrays> arrays, std::size_t threads,
                             std::size_t& splits, ProfileNode* profile) {
  std::size_t tasks = 0;
  std::size_t previous = 0;
  for (const auto end : ends) {
    if (end != previous) {
      ends[tasks++] = end;
      previous = end;
    }
  }
  const auto populated = tasks;
  constexpr std::size_t kTasksPerWorker = 4;
  const auto max_tasks = std::min(threads * kTasksPerWorker, ends.size());
  // Keep the per-worker size threshold when there are more workers than upstream buckets.
  const auto minimum =
      std::max<std::size_t>(kChunkRows, rows.size() / std::max(threads, max_tasks));
  const auto less = [&](RowRef a, RowRef b) {
    return partition.Compare(arrays[a.chunk], a.row, arrays[b.chunk], b.row) < 0;
  };
  for (std::size_t i = 0; i < populated && tasks < max_tasks; ++i) {
    const auto begin = i == 0 ? 0 : ends[i - 1];
    auto bucket = rows.subspan(begin, ends[i] - begin);
    const auto observe = [&](bool split, std::string_view reason) {
      TraceChoice(profile, "runtime", "rank_split",
                  split ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected, reason,
                  {{"bucket", i},
                   {"rows", bucket.size()},
                   {"min_half", minimum},
                   {"tasks", tasks},
                   {"task_limit", max_tasks}});
    };
    if (bucket.size() / 2 < minimum) {
      observe(false, "small_bucket");
      continue;
    }
    std::array<RowRef, 16> sample;
    const auto stride = bucket.size() / sample.size();
    for (std::size_t j = 0; j < sample.size(); ++j) {
      sample[j] = bucket[j * stride];
    }
    std::ranges::sort(sample, less);
    if (!less(sample[3], sample[12])) {
      observe(false, "same_quartiles");
      continue;
    }
    // The sampled quartiles straddle a partition boundary even if the median equals the first
    // quartile. Both sides of the actual partition therefore contain at least one sampled row.
    observe(true, "different_partitions");
    const RowRef pivot = less(sample[3], sample[8]) ? sample[8] : sample[12];
    const auto right = std::ranges::partition(bucket, [&](RowRef row) { return less(row, pivot); });
    ends[tasks++] = begin + Narrow<std::size_t>(right.begin() - bucket.begin());
  }
  splits = tasks - populated;
  if (splits > 0) {
    std::ranges::sort(ends.first(tasks));
  }
  return tasks;
}

// A split never changes the logical bucket. Its runs initially own disjoint spans of
// the permutation and later own the same spans of the merged output. Only split
// buckets need a second array of references.
struct RankRun {
  std::size_t begin;
  std::size_t end;
  std::size_t first;   // index of the first run in this bucket
  std::size_t count;   // runs in this bucket
  std::size_t buffer;  // start of this bucket in the scratch array
  std::size_t first_key = 0;
};

arrow::Status PrepareRankRuns(std::span<const std::size_t> ends, const ExecContext& ctx,
                              PoolVector<RankRun>& runs, PoolVector<RowRef>& buffer,
                              ProfileNode* profile) {
  constexpr auto kBuckets = GroupTable::kPartitions;
  if (ends.size() > kBuckets) {
    return arrow::Status::OK();
  }
  std::array<std::size_t, kBuckets> weights{};
  std::array<std::size_t, kBuckets> counts{};
  std::adjacent_difference(ends.begin(), ends.end(), weights.begin());
  const auto plan = PlanWorkSplits(
      std::span(weights).first(ends.size()), std::span(counts).first(ends.size()),
      Narrow<std::size_t>(ctx.threads), ctx.budget != nullptr && ctx.budget->under_pressure(),
      profile, kChunkRows, /*max_splits=*/4);
  if (plan.extra == 0) {
    return arrow::Status::OK();
  }
  // Reserve everything before sorting. A refusal leaves the original ranges intact.
  ARROW_RETURN_NOT_OK(runs.Reserve(ends.size() + plan.extra));
  std::size_t scratch = 0;
  for (std::size_t i = 0; i < ends.size(); ++i) {
    const auto first = runs.size();
    auto begin = ends[i] - weights[i];
    for (std::size_t r = 0; r < counts[i]; ++r) {
      const auto end = begin + (weights[i] / counts[i]) + (r < weights[i] % counts[i] ? 1 : 0);
      runs.push_back(
          {.begin = begin, .end = end, .first = first, .count = counts[i], .buffer = scratch});
      begin = end;
    }
    if (counts[i] > 1) {
      scratch += weights[i];
    }
  }
  ARROW_RETURN_NOT_OK(buffer.Resize(scratch));
  if (profile != nullptr) {
    profile->Add("rank_extra_runs", MetricUnit::kCount, Narrow<int64_t>(plan.extra));
    profile->Max("rank_merge_buffer", MetricUnit::kBytes, buffer.memory_usage());
  }
  return arrow::Status::OK();
}

// How many references from the left run precede output position n? The identity
// tie-breaker makes the cut unique, even if a single peer group spans both runs.
template <class Less>
std::size_t LeftPrefix(std::span<const RowRef> left, std::span<const RowRef> right, std::size_t n,
                       const Less& less) {
  std::size_t lo = n > right.size() ? n - right.size() : 0;
  std::size_t hi = std::min(n, left.size());
  while (lo < hi) {
    const auto mid = std::midpoint(lo, hi);
    if (less(left[mid], right[n - mid - 1])) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo;
}

// The same number of tasks can share the last merge as the first. Each task
// binary-searches its two boundaries in the immutable input runs.
template <class Less>
void MergeRankSlice(std::span<const RankRun> runs, std::size_t index, std::size_t width,
                    RowRef* permutation, RowRef* buffer, const Less& less) {
  const auto& run = runs[index];
  if (run.count <= width) {
    return;
  }
  const auto pair = run.first + (((index - run.first) / (2 * width)) * (2 * width));
  const auto end = std::min(pair + (2 * width), run.first + run.count);
  const auto begin = runs[pair].begin;
  const auto middle = runs[std::min(pair + width, end) - 1].end;
  auto* scratch = buffer + run.buffer + (begin - runs[run.first].begin);
  auto* result = permutation + begin;
  // Alternating destinations put the last pass back in the permutation.
  if (run.count > 2 * width) {
    std::swap(scratch, result);
  }
  const std::span<const RowRef> left(scratch, middle - begin);
  const std::span<const RowRef> right(scratch + left.size(), runs[end - 1].end - middle);
  const auto from = run.begin - begin;
  const auto to = run.end - begin;
  const auto a = LeftPrefix(left, right, from, less);
  const auto b = LeftPrefix(left, right, to, less);
  std::ranges::merge(left.subspan(a, b - a), right.subspan(from - a, (to - b) - (from - a)),
                     result + from, less);
}

arrow::Result<std::unique_ptr<arrow::Buffer>> AllocateOrdinalValues(std::size_t rows,
                                                                    arrow::MemoryPool* pool) {
  if (rows > static_cast<std::size_t>(std::numeric_limits<int64_t>::max()) / sizeof(int64_t)) {
    return arrow::Status::CapacityError("window ordinal result size overflow");
  }
  return arrow::AllocateBuffer(Narrow<int64_t>(rows * sizeof(int64_t)), pool);
}

// Balance by row count even when the input batches have very different sizes. Each
// worker visits its own contiguous range twice, in input order both times.
arrow::Status PrepareLocalBuckets(const arrow::RecordBatchVector& input, int key,
                                  const ExecContext& ctx, OrderedLayout& layout,
                                  PoolVector<std::size_t>& ends, ProfileNode* profile) {
  const ProfileTimer timer(profile, "bucket_prepare");
  const auto rows = layout.permutation.size();
  constexpr auto kBuckets = GroupTable::kPartitions;
  const auto workers = std::min({Narrow<std::size_t>(ctx.threads), rows / kChunkRows, kBuckets});
  const auto boundary = [&](std::size_t i) {
    return ((rows / workers) * i) + std::min(i, rows % workers);
  };
  const std::span<const std::size_t> offsets(layout.offsets.data(), input.size());
  const auto visit = [&](std::size_t worker, const auto& consume) -> arrow::Status {
    auto begin = boundary(worker);
    const auto end = boundary(worker + 1);
    auto chunk =
        Narrow<std::size_t>(std::ranges::upper_bound(offsets, begin) - offsets.begin()) - 1;
    while (begin < end) {
      const auto limit = chunk + 1 < offsets.size() ? std::min(end, offsets[chunk + 1]) : end;
      ARROW_RETURN_NOT_OK(consume(chunk, begin, limit));
      begin = limit;
      ++chunk;
    }
    return arrow::Status::OK();
  };

  // Sorting overwrites every partition-start flag after the scatter. Borrow these
  // bytes for bucket IDs until then, and bound hash scratch to 64 KiB per worker.
  auto* ids = layout.starts.data();
  PoolVector<std::array<std::size_t, kBuckets>> counts(ctx.pool);
  ARROW_RETURN_NOT_OK(counts.Assign(workers, {}));
  ARROW_RETURN_NOT_OK(ForEach(ctx.executor, workers, [&](std::size_t worker) -> arrow::Status {
    constexpr std::size_t kBlock = 8192;
    PoolVector<std::uint64_t> hashes(ctx.pool);
    ARROW_RETURN_NOT_OK(hashes.Resize(kBlock));
    auto& histogram = counts[worker];
    return visit(
        worker, [&](std::size_t chunk, std::size_t begin, std::size_t end) -> arrow::Status {
          const auto column = input[chunk]->column(key);
          while (begin < end) {
            const auto count = std::min(kBlock, end - begin);
            const auto length = Narrow<int64_t>(count);
            const auto slice = column->Slice(Narrow<int64_t>(begin - offsets[chunk]), length);
            ARROW_RETURN_NOT_OK(
                KeyHashes(arrow::compute::ExecBatch({slice}, length), {hashes.data(), count}));
            for (std::size_t i = 0; i < count; ++i) {
              const auto bucket = static_cast<std::uint8_t>(hashes[i] & (kBuckets - 1));
              ids[begin + i] = bucket;
              ++histogram[bucket];
            }
            begin += count;
          }
          return arrow::Status::OK();
        });
  }));

  // Prefix in range order so that each worker owns disjoint output slots and
  // equal keys arrive in the same order as in a serial scatter.
  std::size_t start = 0;
  for (std::size_t bucket = 0; bucket < kBuckets; ++bucket) {
    for (std::size_t worker = 0; worker < workers; ++worker) {
      auto& cursor = counts[worker][bucket];
      const auto length = cursor;
      cursor = start;
      start += length;
    }
    ends[bucket] = start;
  }
  ARROW_RETURN_NOT_OK(ForEach(ctx.executor, workers, [&](std::size_t worker) {
    auto& cursors = counts[worker];
    return visit(worker, [&](std::size_t chunk, std::size_t begin, std::size_t end) {
      const auto chunk_id = Narrow<std::uint32_t>(chunk);
      auto row = Narrow<std::uint32_t>(begin - offsets[chunk]);
      for (auto i = begin; i < end; ++i) {
        layout.permutation[cursors[ids[i]]++] = {.chunk = chunk_id, .row = row++};
      }
      return arrow::Status::OK();
    });
  }));
  layout.parallel_bucket_chunks = workers;
  return arrow::Status::OK();
}

arrow::Result<OrderedLayout> OrderRows(const plan::WindowCall& call,
                                       const arrow::RecordBatchVector& input, std::size_t rows,
                                       bool rank, const ExecContext& ctx,
                                       const WindowBuckets& buckets, bool local,
                                       std::span<DirectColumn> direct, ProfileNode* profile) {
  OrderedLayout layout(ctx.pool);
  int64_t* ranks = nullptr;
  if (rank) {
    ARROW_ASSIGN_OR_RAISE(auto buffer, AllocateOrdinalValues(rows, ctx.pool));
    ranks = buffer->mutable_data_as<int64_t>();
    layout.ranks = std::make_shared<arrow::Int64Array>(Narrow<int64_t>(rows), std::move(buffer));
  }
  MemoryReservation scratch;
  scratch.Reset(ctx.budget);
  std::vector<plan::SortKey> keys;
  ARROW_RETURN_NOT_OK(Reserve(keys, call.partition_by.size() + call.order_by.size(), scratch));
  for (const auto& column : call.partition_by) {
    keys.push_back({.column = {.index = column.index, .type = column.type}});
  }
  ARROW_ASSIGN_OR_RAISE(const auto partition,
                        RowComparator::Make(input.front()->schema(), keys, &scratch));
  for (const auto& key : call.order_by) {
    keys.push_back({.column = {.index = key.column.index, .type = key.column.type},
                    .descending = key.descending,
                    .nulls_first = key.nulls_first});
  }
  ARROW_ASSIGN_OR_RAISE(const auto order,
                        RowComparator::Make(input.front()->schema(), keys, &scratch));
  std::vector<RowComparator::KeyArrays> arrays;
  ARROW_RETURN_NOT_OK(Reserve(arrays, input.size(), scratch));
  ARROW_RETURN_NOT_OK(layout.offsets.Resize(input.size()));
  ARROW_RETURN_NOT_OK(layout.permutation.Resize(rows));
  ARROW_RETURN_NOT_OK(layout.starts.Resize(rows));
  const std::size_t local_buckets = local ? GroupTable::kPartitions : 1;
  const std::size_t count_buckets =
      buckets.source != nullptr ? buckets.source->count : local_buckets;
  PoolVector<std::size_t> ends(ctx.pool);
  ARROW_RETURN_NOT_OK(ends.Assign(count_buckets, 0));
  std::size_t fill_tasks = 1;
  if (buckets.source != nullptr) {
    for (std::size_t i = 0; i < input.size(); ++i) {
      ends[buckets.chunks[i]] += static_cast<std::size_t>(input[i]->num_rows());
    }
    std::size_t populated = 0;
    std::size_t start = 0;
    for (std::size_t b = 0; b < count_buckets; ++b) {
      const std::size_t length = ends[b];
      populated += length != 0 ? 1U : 0U;
      ends[b] = start;
      start += length;
    }
    if (rank && ctx.executor != nullptr && ctx.threads > 1 && rows >= std::size_t{2} * kChunkRows &&
        populated < Narrow<std::size_t>(ctx.threads) &&
        (ctx.budget == nullptr || !ctx.budget->under_pressure())) {
      fill_tasks = std::min({Narrow<std::size_t>(ctx.threads), input.size(), rows / kChunkRows});
    }
  }
  const auto fill = [&](std::size_t chunk, std::size_t start, std::size_t count) {
    const auto id = Narrow<std::uint32_t>(chunk);
    for (std::size_t row = 0; row < count; ++row) {
      layout.permutation[start + row] = {.chunk = id, .row = Narrow<std::uint32_t>(row)};
    }
  };
  std::size_t offset = 0;
  for (std::size_t chunk = 0; chunk < input.size(); ++chunk) {
    const auto count = static_cast<std::size_t>(input[chunk]->num_rows());
    const auto chunk_id = TryNarrow<std::uint32_t>(chunk);
    if (!chunk_id || count > std::numeric_limits<std::uint32_t>::max()) {
      return arrow::Status::CapacityError("window sort row reference overflow");
    }
    layout.offsets[chunk] = offset;
    arrays.emplace_back();
    ARROW_RETURN_NOT_OK(Reserve(arrays.back(), keys.size(), scratch));
    for (const auto& key : keys) {
      arrays.back().push_back(input[chunk]->column(key.column.index).get());
    }
    if (!local) {
      auto& cursor = ends[buckets.source != nullptr ? buckets.chunks[chunk] : 0];
      if (fill_tasks > 1) {
        // Borrow offsets for disjoint destinations assigned in input order.
        layout.offsets[chunk] = cursor;
      } else {
        fill(chunk, cursor, count);
      }
      cursor += count;
    }
    offset += count;
  }
  if (fill_tasks > 1) {
    ARROW_RETURN_NOT_OK(ForEach(ctx.executor, fill_tasks, [&](std::size_t task) {
      for (auto chunk = task; chunk < input.size(); chunk += fill_tasks) {
        fill(chunk, layout.offsets[chunk], static_cast<std::size_t>(input[chunk]->num_rows()));
      }
      return arrow::Status::OK();
    }));
    offset = 0;
    for (std::size_t chunk = 0; chunk < input.size(); ++chunk) {
      layout.offsets[chunk] = offset;
      offset += static_cast<std::size_t>(input[chunk]->num_rows());
    }
    if (profile != nullptr) {
      profile->Add("rank_fill_tasks", MetricUnit::kCount, Narrow<int64_t>(fill_tasks));
    }
  } else if (local) {
    ARROW_RETURN_NOT_OK(
        PrepareLocalBuckets(input, call.partition_by.front().index, ctx, layout, ends, profile));
  }
  std::size_t tasks = count_buckets;
  PoolVector<RankRun> runs(ctx.pool);
  PoolVector<RowRef> merge_buffer(ctx.pool);
  if (rank && buckets.source != nullptr && ctx.executor != nullptr && ctx.threads > 1) {
    tasks =
        SplitRankBuckets({layout.permutation.data(), rows}, {ends.data(), ends.size()}, partition,
                         arrays, Narrow<std::size_t>(ctx.threads), layout.rank_splits, profile);
    const auto status = KeyTableNoBadAlloc(
        [&] { return PrepareRankRuns({ends.data(), tasks}, ctx, runs, merge_buffer, profile); });
    if (status.IsOutOfMemory()) {
      runs.Reset();
      merge_buffer.Reset();
      TraceChoice(profile, "runtime", "rank_merge", plan::TraceOutcome::kRejected, "memory");
      if (profile != nullptr) {
        profile->Add("rank_merge_fallbacks", MetricUnit::kCount, 1);
      }
    } else {
      ARROW_RETURN_NOT_OK(status);
    }
  }
  // Each bucket owns a disjoint range of the permutation and disjoint result rows.
  // Compare actual partition keys inside it, since distinct SQL partitions can collide.
  std::atomic<int64_t> packed_rows{0};
  const PackedOrder all_keys(order, arrays);
  const PackedOrder within_partition(order, arrays, call.partition_by.size());
  const auto less = [&](RowRef a, RowRef b, std::size_t first_key) {
    const int compare = order.Compare(arrays[a.chunk], a.row, arrays[b.chunk], b.row, first_key);
    if (compare != 0) {
      return compare < 0;
    }
    return a.chunk < b.chunk || (a.chunk == b.chunk && a.row < b.row);
  };
  const auto sort_range = [&](std::size_t begin, std::size_t end) -> arrow::Result<std::size_t> {
    std::size_t first_key = 0;
    if (buckets.source != nullptr) {
      const RowRef first = layout.permutation[begin];
      const auto same = [&](RowRef row) {
        return partition.Compare(arrays[first.chunk], first.row, arrays[row.chunk], row.row) == 0;
      };
      if (std::all_of(layout.permutation.data() + begin, layout.permutation.data() + end, same)) {
        first_key = call.partition_by.size();
      }
    }
    // Row identity stabilizes traversal without stable_sort's unbudgeted allocation. It does
    // not participate in partition/peer comparisons, including when RANK shares this layout.
    const auto& packing = first_key == 0 ? all_keys : within_partition;
    ARROW_ASSIGN_OR_RAISE(
        const bool packed,
        packing.TrySort({layout.permutation.data() + begin, end - begin}, arrays, ctx.pool));
    if (packed) {
      packed_rows.fetch_add(Narrow<int64_t>(end - begin), std::memory_order_relaxed);
    }
    if (!packed && !keys.empty()) {
      std::sort(layout.permutation.data() + begin, layout.permutation.data() + end,
                [&](RowRef a, RowRef b) { return less(a, b, first_key); });
    }
    return first_key;
  };
  const auto scatter = [&](std::size_t begin, std::size_t end, std::size_t bucket_begin,
                           std::size_t first_key) -> arrow::Status {
    std::size_t partition_start = begin;
    int64_t current_rank = 1;
    if (begin != bucket_begin) {
      // The completed merge is immutable. Locate the first row's partition and
      // peer group in the sorted prefix, without waiting for the preceding task.
      const auto* base = layout.permutation.data();
      const auto current = base[begin];
      const auto* start =
          std::lower_bound(base + bucket_begin, base + begin, current, [&](RowRef a, RowRef b) {
            return partition.Compare(arrays[a.chunk], a.row, arrays[b.chunk], b.row) < 0;
          });
      const auto* peer = std::lower_bound(start, base + begin, current, [&](RowRef a, RowRef b) {
        return order.Compare(arrays[a.chunk], a.row, arrays[b.chunk], b.row,
                             call.partition_by.size()) < 0;
      });
      partition_start = Narrow<std::size_t>(start - base);
      current_rank = Narrow<int64_t>(peer - start + 1);
    }
    for (std::size_t i = begin; i < end; ++i) {
      const RowRef current = layout.permutation[i];
      bool start = i == bucket_begin;
      if (!start) {
        const RowRef previous = layout.permutation[i - 1];
        start = first_key == 0 && partition.Compare(arrays[previous.chunk], previous.row,
                                                    arrays[current.chunk], current.row) != 0;
        if (start) {
          partition_start = i;
          current_rank = 1;
        } else if (ranks != nullptr &&
                   order.Compare(arrays[previous.chunk], previous.row, arrays[current.chunk],
                                 current.row, call.partition_by.size()) != 0) {
          current_rank = Narrow<int64_t>(i - partition_start + 1);
        }
      }
      layout.starts[i] = start ? 1 : 0;
      if (ranks != nullptr) {
        ranks[layout.offsets[current.chunk] + current.row] = current_rank;
      }
    }
    for (auto& column : direct) {
      WindowPrefixState state;
      WindowPrefixTarget target{.first = {column.first.data(), column.first.size()},
                                .pieces = {column.pieces.data(), column.pieces.size()},
                                .width = column.width,
                                .batch_rows = column.batch_rows};
      ARROW_RETURN_NOT_OK(
          WindowPrefixes(column.call, {column.arguments.data(), column.arguments.size()},
                         {layout.permutation.data() + begin, end - begin},
                         {layout.starts.data() + begin, end - begin}, state, ctx.pool, &target)
              .status());
    }
    return arrow::Status::OK();
  };
  const auto sort_task = [&](std::size_t i) -> arrow::Status {
    const auto end_at = [&](std::size_t at) { return runs.empty() ? ends[at] : runs[at].end; };
    const auto begin = i == 0 ? 0 : end_at(i - 1);
    const auto end = end_at(i);
    if (begin == end) {
      return arrow::Status::OK();
    }
    ARROW_ASSIGN_OR_RAISE(const auto first_key, sort_range(begin, end));
    if (runs.empty() || runs[i].count == 1) {
      return scatter(begin, end, begin, first_key);
    }
    auto& run = runs[i];
    run.first_key = first_key;
    if (run.count == 2) {
      // A single merge reads scratch and writes the final permutation.
      std::copy_n(layout.permutation.data() + begin, end - begin,
                  merge_buffer.data() + run.buffer + (begin - runs[run.first].begin));
    }
    return arrow::Status::OK();
  };
  auto* executor = rows >= kChunkRows ? ctx.executor : nullptr;
  ARROW_RETURN_NOT_OK(ForEach(executor, runs.empty() ? tasks : runs.size(), sort_task));
  if (!runs.empty()) {
    std::size_t widest = 0;
    std::span<RankRun> groups(runs.data(), runs.size());
    while (!groups.empty()) {
      auto group = groups.first(groups.front().count);
      widest = std::max(widest, group.size());
      // A key constant within each run can still differ between two runs.
      const auto first = layout.permutation[group.front().begin];
      if (group.size() > 1 && !std::ranges::all_of(group, [&](const RankRun& run) {
            const auto row = layout.permutation[run.begin];
            return run.first_key != 0 && partition.Compare(arrays[first.chunk], first.row,
                                                           arrays[row.chunk], row.row) == 0;
          })) {
        for (auto& run : group) {
          run.first_key = 0;
        }
      }
      groups = groups.subspan(group.size());
    }
    for (std::size_t width = 1; width < widest; width *= 2) {
      const ProfileTimer timer(profile, "rank_merge");
      ARROW_RETURN_NOT_OK(ForEach(executor, runs.size(), [&](std::size_t i) {
        MergeRankSlice({runs.data(), runs.size()}, i, width, layout.permutation.data(),
                       merge_buffer.data(),
                       [&](RowRef a, RowRef b) { return less(a, b, runs[i].first_key); });
        return arrow::Status::OK();
      }));
    }
    merge_buffer.Reset();
    ARROW_RETURN_NOT_OK(ForEach(executor, runs.size(), [&](std::size_t i) {
      const auto& run = runs[i];
      return run.count == 1 ? arrow::Status::OK()
                            : scatter(run.begin, run.end, runs[run.first].begin, run.first_key);
    }));
  }
  layout.packed_rows = packed_rows.load(std::memory_order_relaxed);
  return layout;
}

arrow::Status PrepareAverageFromRank(Specification& spec, const plan::WindowCall& average,
                                     const plan::WindowCall& rank, const OrderedLayout& layout,
                                     const arrow::RecordBatchVector& input,
                                     const ExecContext& ctx) {
  MemoryReservation scratch;
  scratch.Reset(ctx.budget);
  std::vector<plan::SortKey> extra;
  const auto prefix = rank.partition_by.size();
  ARROW_RETURN_NOT_OK(Reserve(extra, average.partition_by.size() - prefix, scratch));
  for (const auto& key : std::span(average.partition_by).subspan(prefix)) {
    extra.push_back({.column = key});
  }
  ARROW_ASSIGN_OR_RAISE(const auto compare,
                        RowComparator::Make(input.front()->schema(), extra, &scratch));
  std::vector<RowComparator::KeyArrays> arrays;
  ARROW_RETURN_NOT_OK(Reserve(arrays, input.size(), scratch));
  for (const auto& batch : input) {
    auto& keys = arrays.emplace_back();
    ARROW_RETURN_NOT_OK(Reserve(keys, extra.size(), scratch));
    for (const auto& key : extra) {
      keys.push_back(batch->columns()[Narrow<std::size_t>(key.column.index)].get());
    }
  }
  PoolVector<std::uint32_t> ids(ctx.pool);
  ARROW_RETURN_NOT_OK(ids.Resize(layout.permutation.size()));
  std::uint32_t groups = 0;
  RowRef previous{};
  for (std::size_t i = 0; i < ids.size(); ++i) {
    const RowRef row = layout.permutation[i];
    if (layout.starts[i] != 0 ||
        (!extra.empty() &&
         compare.Compare(arrays[previous.chunk], previous.row, arrays[row.chunk], row.row) != 0)) {
      if (groups == std::numeric_limits<std::uint32_t>::max()) {
        return arrow::Status::CapacityError("window rank layout has too many average groups");
      }
      ++groups;
    }
    ids[layout.offsets[row.chunk] + row.row] = groups - 1;
    previous = row;
  }
  const std::array calls{plan::AggregateCall{
      .kind = average.aggregate, .arg = average.arguments.front(), .type = average.type}};
  std::array<std::unique_ptr<GroupedAggregateState>, 1> states;
  ARROW_ASSIGN_OR_RAISE(states.front(),
                        MakeGroupedAggregateState(average.aggregate, average.arguments.front().type,
                                                  average.type, ctx.pool, &scratch));
  ARROW_ASSIGN_OR_RAISE(const auto program, GroupedAggregateProgram::Make(calls, states, ctx.pool));
  if (!program.supports_updates()) {
    return arrow::Status::OK();
  }
  ARROW_RETURN_NOT_OK(program.Resize(groups, scratch));
  // The sort only finds the partitions. Accumulate in the original input order so the
  // same values trigger checked overflow, including wide integers and decimals.
  for (std::size_t i = 0; i < input.size(); ++i) {
    ARROW_ASSIGN_OR_RAISE(const auto batch, program.Bind(*input[i]));
    ARROW_RETURN_NOT_OK(batch.Consume(
        0, {ids.data() + layout.offsets[i], Narrow<std::size_t>(input[i]->num_rows())}));
  }
  ARROW_RETURN_NOT_OK(states.front()->CheckFinalize());
  ARROW_ASSIGN_OR_RAISE(spec.ordered_average, states.front()->Finalize(ctx.pool));
  spec.ids = std::move(ids);
  return arrow::Status::OK();
}

arrow::Status PrepareOrdered(Specification& spec, const std::vector<plan::WindowCall>& calls,
                             const arrow::RecordBatchVector& input, std::size_t rows,
                             MemoryReservation& memory, const ExecContext& ctx,
                             const WindowBuckets& buckets, Specification* average,
                             ProfileNode* profile) {
  const bool rank = std::ranges::any_of(
      spec.calls, [&](std::size_t i) { return calls[i].kind == plan::WindowCall::Kind::kRank; });
  const bool row_number = std::ranges::any_of(spec.calls, [&](std::size_t i) {
    return calls[i].kind == plan::WindowCall::Kind::kRowNumber;
  });
  const bool prefix = std::ranges::any_of(spec.calls, [&](std::size_t i) {
    return calls[i].frame == plan::WindowCall::Frame::kRowsPrefix;
  });
  const auto& first = calls[spec.calls.front()];
  if (first.order_by.empty()) {
    spec.input_row_numbers = row_number && first.partition_by.empty() && !prefix;
    if ((!prefix && !row_number) || spec.input_row_numbers) {
      TraceChoice(profile, "runtime", "window_order", plan::TraceOutcome::kApplied,
                  "input_positions", {{"call", spec.calls.front()}, {"rows", rows}});
      // These calls can use input positions directly, with no permutation.
      if (!std::in_range<int64_t>(rows)) {
        return arrow::Status::CapacityError("window row count overflow");
      }
      if (rank) {
        arrow::Int64Builder builder(ctx.pool);
        ARROW_RETURN_NOT_OK(builder.Reserve(Narrow<int64_t>(rows)));
        for (std::size_t i = 0; i < rows; ++i) {
          builder.UnsafeAppend(1);
        }
        ARROW_ASSIGN_OR_RAISE(spec.ranks, builder.Finish());
      }
      return arrow::Status::OK();
    }
  }
  // Raw DOUBLE hashes distinguish signed zeros and NaN payloads that the comparator treats
  // as peers. Other first keys route an entire SQL partition to the same worker.
  const bool local =
      (!rank || average != nullptr) && buckets.source == nullptr && !first.partition_by.empty() &&
      first.partition_by.front().type != plan::LogicalType::kDouble && ctx.executor != nullptr &&
      ctx.threads > 1 && rows >= (rank ? std::size_t{2} : std::size_t{4}) * kChunkRows;
  MemoryReservation direct_memory;
  direct_memory.Reset(ctx.budget);
  std::vector<DirectColumn> direct;
  if (local && !rank && prefix) {
    auto made = MakeDirectColumns(spec, calls, input, ctx, direct_memory);
    if (made.ok()) {
      direct = *std::move(made);
    } else if (!made.status().IsOutOfMemory()) {
      return made.status();
    }
    if (direct.empty()) {
      direct_memory.Release();
    }
  }
  if (profile != nullptr && profile->choices() != nullptr) {
    std::string_view reason;
    if (buckets.source != nullptr) {
      reason = "upstream_partition";
    } else if (rank && average == nullptr) {
      reason = "standalone_rank";
    } else if (first.partition_by.empty()) {
      reason = "unpartitioned";
    } else if (first.partition_by.front().type == plan::LogicalType::kDouble) {
      reason = "double_peers";
    } else if (ctx.executor == nullptr || ctx.threads <= 1) {
      reason = "serial";
    } else {
      reason = local ? "local_hash" : "small_input";
    }
    TraceChoice(profile, "runtime", "window_order", plan::TraceOutcome::kApplied, reason,
                {{"call", spec.calls.front()},
                 {"rows", rows},
                 {"threads", ctx.threads},
                 {"rank", rank},
                 {"local", local},
                 {"min_local_rows", (rank ? std::size_t{2} : std::size_t{4}) * kChunkRows},
                 {"upstream_buckets", buckets.source != nullptr ? buckets.source->count : 0}});
  }
  auto ordered = OrderRows(first, input, rows, rank, ctx, buckets, local, direct, profile);
  spec.local_rank_order = local && rank && ordered.ok();
  if (local && ordered.status().IsOutOfMemory()) {
    std::vector<DirectColumn>().swap(direct);
    direct_memory.Release();
    TraceChoice(profile, "runtime", "window_order", plan::TraceOutcome::kRejected, "local_memory",
                {{"call", spec.calls.front()}});
    ordered = OrderRows(first, input, rows, rank, ctx, buckets, false, {}, profile);
  }
  ARROW_ASSIGN_OR_RAISE(auto layout, std::move(ordered));
  if (profile != nullptr && layout.parallel_bucket_chunks > 0) {
    profile->Add("parallel_bucket_chunks", MetricUnit::kCount,
                 Narrow<int64_t>(layout.parallel_bucket_chunks));
  }
  TraceChoice(profile, "runtime", "window_order", plan::TraceOutcome::kApplied,
              layout.packed_rows > 0 ? "packed_sort" : "comparator_sort",
              {{"call", spec.calls.front()},
               {"rows", rows},
               {"packed_rows", layout.packed_rows},
               {"splits", layout.rank_splits}});
  spec.packed_rows = layout.packed_rows;
  spec.rank_splits = layout.rank_splits;
  if (!direct.empty()) {
    spec.direct_first = std::move(direct.front().first);
    ARROW_RETURN_NOT_OK(Reserve(spec.direct, direct.size(), memory));
    for (auto& column : direct) {
      auto& chunks = spec.direct.emplace_back();
      ARROW_RETURN_NOT_OK(Reserve(chunks, column.pieces.size(), memory));
      for (std::size_t j = 0; j < column.pieces.size(); ++j) {
        const auto& buffers = column.buffers[j];
        const int64_t nulls = column.pieces[j].nulls;
        chunks.push_back(arrow::MakeArray(arrow::ArrayData::Make(
            plan::ToArrow(column.call.type), buffers.size,
            {nulls > 0 ? buffers.validity : nullptr, buffers.values}, nulls)));
      }
    }
    return arrow::Status::OK();
  }
  spec.ranks = std::move(layout.ranks);
  if (row_number) {
    // Allocate after releasing the sort scratch. Write directly in input order so the
    // output needs no inverse permutation or per-row gather.
    ARROW_ASSIGN_OR_RAISE(auto buffer, AllocateOrdinalValues(rows, ctx.pool));
    auto* numbers = buffer->mutable_data_as<int64_t>();
    int64_t number = 0;
    for (std::size_t i = 0; i < rows; ++i) {
      number = layout.starts[i] != 0 ? 1 : number + 1;
      const auto ref = layout.permutation[i];
      numbers[layout.offsets[ref.chunk] + ref.row] = number;
    }
    spec.row_numbers = std::move(buffer);
  }
  if (ctx.rank_neighbors != nullptr && spec.ranks != nullptr &&
      std::ranges::any_of(
          spec.calls, [&](std::size_t i) { return calls[i].id == ctx.rank_neighbors->rank_id; })) {
    auto& neighbors = *ctx.rank_neighbors;
    if (std::in_range<std::uint32_t>(rows)) {
      ARROW_RETURN_NOT_OK(neighbors.order.Resize(rows));
      ARROW_RETURN_NOT_OK(neighbors.positions.Resize(rows));
      const auto& ranks = static_cast<const arrow::Int64Array&>(*spec.ranks);
      int64_t expected = 0;
      std::size_t i = 0;
      for (; i < rows; ++i) {
        expected = layout.starts[i] != 0 ? 1 : expected + 1;
        const RowRef ref = layout.permutation[i];
        const auto row = layout.offsets[ref.chunk] + ref.row;
        if (ranks.Value(Narrow<int64_t>(row)) != expected) {
          // Defensive check for peers before making the map visible to readers.
          break;
        }
        neighbors.order[i] = Narrow<std::uint32_t>(row);
        neighbors.positions[row] = Narrow<std::uint32_t>(i);
      }
      if (i == rows) {
        ARROW_RETURN_NOT_OK(neighbors.starts.Resize(rows));
        std::ranges::copy(std::span(layout.starts.data(), rows), neighbors.starts.data());
        neighbors.ready = true;
      }
    }
  }
  if (average != nullptr) {
    const auto status = KeyTableNoBadAlloc([&] {
      return PrepareAverageFromRank(*average, calls[average->calls.front()], first, layout, input,
                                    ctx);
    });
    TraceChoice(
        profile, "runtime", "window_reuse",
        average->ordered_average ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected,
        average->ordered_average ? "rank_average" : "rank_average_refused",
        {{"call", average->calls.front()},
         {"source", spec.calls.front()},
         {"budget", status.IsOutOfMemory()},
         {"capacity", status.IsCapacityError()}});
    if (!status.ok() && !status.IsOutOfMemory() && !status.IsCapacityError()) {
      return status;
    }
  }
  if (!prefix) {
    return arrow::Status::OK();
  }
  ARROW_RETURN_NOT_OK(spec.positions.Resize(rows));
  ARROW_RETURN_NOT_OK(Reserve(spec.results, spec.calls.size(), memory));
  spec.results.resize(spec.calls.size());
  MemoryReservation scratch;
  scratch.Reset(ctx.budget);
  std::vector<WindowPrefixState> states;
  std::vector<WindowPrefixState> saved;
  std::vector<PoolVector<const arrow::Array*>> arguments;
  arrow::ArrayVector columns;
  ARROW_RETURN_NOT_OK(Reserve(states, spec.calls.size(), scratch));
  ARROW_RETURN_NOT_OK(Reserve(saved, spec.calls.size(), scratch));
  ARROW_RETURN_NOT_OK(Reserve(arguments, spec.calls.size(), scratch));
  ARROW_RETURN_NOT_OK(Reserve(columns, spec.calls.size(), scratch));
  states.resize(spec.calls.size());
  // Cache argument arrays once for every output range and capacity retry. The retained input
  // owns the arrays; prefix loops avoid RecordBatch's locking, reference-counted column accessor.
  for (const auto index : spec.calls) {
    auto& arrays = arguments.emplace_back(ctx.pool);
    const auto& call = calls[index];
    if (!call.arguments.empty()) {
      ARROW_RETURN_NOT_OK(arrays.Resize(input.size()));
      const auto column = Narrow<std::size_t>(call.arguments.front().index);
      for (std::size_t k = 0; k < input.size(); ++k) {
        arrays[k] = input[k]->columns()[column].get();
      }
    }
  }
  std::uint32_t chunk = 0;
  for (std::size_t begin = 0; begin < rows; ++chunk) {
    auto count = std::min<std::size_t>(kChunkRows, rows - begin);
    saved = states;
    while (true) {
      columns.clear();
      states = saved;
      arrow::Status status;
      for (std::size_t i = 0; i < spec.calls.size(); ++i) {
        const auto& call = calls[spec.calls[i]];
        if (call.kind != plan::WindowCall::Kind::kAggregate) {
          columns.push_back(nullptr);
          continue;
        }
        auto result = WindowPrefixes(call, {arguments[i].data(), arguments[i].size()},
                                     {layout.permutation.data() + begin, count},
                                     {layout.starts.data() + begin, count}, states[i], ctx.pool);
        if (!result.ok()) {
          status = result.status();
          break;
        }
        columns.push_back(*std::move(result));
      }
      if (status.ok()) {
        break;
      }
      if (!status.IsCapacityError() || count == 1) {
        return status;
      }
      count /= 2;
    }
    for (std::size_t i = 0; i < count; ++i) {
      const RowRef row = layout.permutation[begin + i];
      spec.positions[layout.offsets[row.chunk] + row.row] = {.chunk = chunk,
                                                             .row = Narrow<std::uint32_t>(i)};
    }
    for (std::size_t i = 0; i < columns.size(); ++i) {
      if (columns[i] == nullptr) {
        continue;
      }
      auto& result = spec.results[i];
      ARROW_RETURN_NOT_OK(Reserve(result.chunks, result.chunks.size() + 1, memory));
      ARROW_RETURN_NOT_OK(Reserve(result.arrays, result.arrays.size() + 1, memory));
      result.arrays.push_back(columns[i].get());
      result.chunks.push_back(std::move(columns[i]));
    }
    begin += count;
    if (begin != rows && chunk == std::numeric_limits<std::uint32_t>::max()) {
      return arrow::Status::CapacityError("window prefix result reference overflow");
    }
  }
  return arrow::Status::OK();
}

}  // namespace

struct WindowOperator::State {
  explicit State(ExecContext& context) : ctx(context), refs(context.pool) {
    memory.Reset(ctx.budget);
  }
  ExecContext ctx;
  MemoryReservation memory;
  arrow::RecordBatchVector input;
  WindowBuckets buckets;
  std::vector<Specification> specifications;
  std::span<const std::shared_ptr<arrow::Array>> ready;
  PoolVector<RowRef> refs;
  std::size_t rows = 0;
  std::size_t chunk = 0;
  std::size_t row = 0;
  std::size_t offset = 0;
  bool prepared = false;
};

WindowOperator::WindowOperator(std::unique_ptr<Operator> input, std::vector<plan::WindowCall> calls)
    : input_(std::move(input)), calls_(std::move(calls)) {
  auto fields = input_->output_schema()->fields();
  for (const auto& call : calls_) {
    fields.push_back(arrow::field(call.name, plan::ToArrow(call.type)));
  }
  schema_ = arrow::schema(std::move(fields));
  if (!calls_.empty()) {
    for (const auto& key : calls_.front().partition_by) {
      if (RequestPartitioning(key.index, PartitionRequest::kAllowRouting) != nullptr) {
        break;
      }
    }
  }
}

WindowOperator::~WindowOperator() = default;

const BatchPartition* WindowOperator::RequestPartitioning(int column, PartitionRequest request) {
  if (input_partition_ != nullptr) {
    return column == distribution_column_ ? &output_partition_ : nullptr;
  }
  // A ranking window preserves peer ranks when grouping changes its output order.
  // Other window functions can observe the input order inside peers.
  if (request == PartitionRequest::kExisting || calls_.empty() ||
      !std::ranges::all_of(calls_, [column](const auto& call) {
        return call.kind == plan::WindowCall::Kind::kRank && !call.order_by.empty() &&
               std::ranges::contains(call.partition_by, column, &plan::BoundColumn::index);
      })) {
    return nullptr;
  }
  input_partition_ = input_->RequestPartitioning(column, request);
  if (input_partition_ == nullptr) {
    return nullptr;
  }
  distribution_column_ = column;
  output_partition_.count = input_partition_->count;
  return &output_partition_;
}

arrow::Status WindowOperator::Open(ExecContext& ctx) {
  ARROW_RETURN_NOT_OK(Close());
  done_ = false;
  try {
    const auto validate_column = [&](const plan::BoundColumn& column) {
      const auto& schema = input_->output_schema();
      if (column.index < 0 || column.index >= schema->num_fields() ||
          !schema->field(column.index)->type()->Equals(plan::ToArrow(column.type))) {
        return arrow::Status::Invalid("window: bound column does not match its input schema");
      }
      return arrow::Status::OK();
    };
    for (const auto& call : calls_) {
      if (call.kind != plan::WindowCall::Kind::kAggregate) {
        if (call.frame || !call.frame_omitted) {
          return plan::UnsupportedError("W8: explicit ranking frames are not supported",
                                        call.over_span);
        }
        if (!call.arguments.empty() || call.type != plan::LogicalType::kBigInt) {
          return arrow::Status::Invalid("window: invalid bound ranking call");
        }
      } else {
        const bool whole = call.frame == plan::WindowCall::Frame::kWholePartition &&
                           call.frame_omitted && call.order_by.empty();
        const bool prefix =
            call.frame == plan::WindowCall::Frame::kRowsPrefix && !call.frame_omitted;
        if ((!whole && !prefix) || call.aggregate == plan::AggKind::kCountDistinct) {
          return plan::UnsupportedError("W6–W10: deferred window execution", call.over_span);
        }
        if (call.arguments.size() != (call.aggregate == plan::AggKind::kCountStar ? 0U : 1U)) {
          return arrow::Status::Invalid("window: wrong aggregate argument count");
        }
      }
      if (!call.arguments.empty() && call.arguments.front().type == plan::LogicalType::kBoolean) {
        return plan::UnsupportedError("W11b: BOOLEAN window arguments are not supported",
                                      call.span);
      }
      if (std::ranges::any_of(
              call.partition_by,
              [](const auto& key) { return key.type == plan::LogicalType::kBoolean; }) ||
          std::ranges::any_of(call.order_by, [](const auto& key) {
            return key.column.type == plan::LogicalType::kBoolean;
          })) {
        return plan::UnsupportedError("W11b: BOOLEAN window keys are not supported",
                                      call.over_span);
      }
      for (const auto& argument : call.arguments) {
        ARROW_RETURN_NOT_OK(validate_column(argument));
      }
      for (const auto& key : call.partition_by) {
        ARROW_RETURN_NOT_OK(validate_column(key));
      }
      for (const auto& key : call.order_by) {
        ARROW_RETURN_NOT_OK(validate_column(key.column));
      }
      if (call.frame == plan::WindowCall::Frame::kRowsPrefix) {
        if (call.aggregate == plan::AggKind::kSumCounts ||
            call.aggregate == plan::AggKind::kSingleValue) {
          return arrow::Status::Invalid("window: internal aggregate is not a prefix function");
        }
        ARROW_RETURN_NOT_OK(
            MakeGroupedAggregateState(
                call.aggregate,
                call.arguments.empty() ? std::nullopt : std::optional(call.arguments.front().type),
                call.type, ctx.pool)
                .status());
      }
    }
    if (ctx.batch_size <= 0) {
      return arrow::Status::Invalid("window: batch size must be positive");
    }
    state_ = std::make_unique<State>(ctx);
    state_->buckets.source = input_partition_;
    input_open_ = true;  // even a partially opened upstream must be closed on failure
    arrow::Status status = input_->Open(ctx);
    if (status.ok()) {
      return status;
    }
    const arrow::Status closed = Close();
    return status & closed;
  } catch (const std::bad_alloc&) {
    const arrow::Status closed = Close();
    return arrow::Status::OutOfMemory("opening a window") & closed;
  }
}

arrow::Status WindowOperator::Prepare() {
  State& s = *state_;
  while (true) {
    ARROW_ASSIGN_OR_RAISE(const Batch batch, input_->Next());
    if (batch.end()) {
      break;
    }
    ARROW_ASSIGN_OR_RAISE(auto rows, Materialize(batch, s.ctx.pool));
    if (rows->num_rows() == 0) {
      continue;
    }
    const auto count = static_cast<std::size_t>(rows->num_rows());
    if (count > static_cast<std::size_t>(std::numeric_limits<int64_t>::max()) - s.rows) {
      return arrow::Status::CapacityError("window row count overflow");
    }
    // Sources may hand us buffers allocated outside the query pool. Conservatively charge
    // retained input as well as pooled allocations, as other blocking operators do; no size cap.
    ARROW_RETURN_NOT_OK(
        Charge(s.memory, static_cast<std::size_t>(arrow::util::TotalBufferSize(*rows)), 1));
    ARROW_RETURN_NOT_OK(Reserve(s.input, s.input.size() + 1, s.memory));
    if (s.buckets.source != nullptr) {
      ARROW_RETURN_NOT_OK(Reserve(s.buckets.chunks, s.input.size() + 1, s.memory));
      s.buckets.chunks.push_back(s.buckets.source->bucket);
    }
    s.input.push_back(std::move(rows));
    s.rows += count;
  }
  input_open_ = false;
  ARROW_RETURN_NOT_OK(input_->Close());
  if (s.rows == 0) {
    s.prepared = true;
    return arrow::Status::OK();
  }
  if (s.buckets.source != nullptr && profile() != nullptr) {
    PoolVector<std::uint8_t> used(s.ctx.pool);
    ARROW_RETURN_NOT_OK(used.Assign(s.buckets.source->count, 0));
    for (const auto bucket : s.buckets.chunks) {
      used[bucket] = 1;
    }
    profile()->Add("rank_buckets", MetricUnit::kCount,
                   std::count(used.data(), used.data() + used.size(), 1));
  }
  for (std::size_t i = 0; i < calls_.size(); ++i) {
    auto at = std::ranges::find_if(s.specifications, [&](const Specification& spec) {
      return SameSpecification(calls_[spec.calls.front()], calls_[i]);
    });
    if (at == s.specifications.end()) {
      ARROW_RETURN_NOT_OK(Reserve(s.specifications, s.specifications.size() + 1, s.memory));
      s.specifications.emplace_back(s.ctx.pool);
      at = s.specifications.end() - 1;
    } else {
      TraceChoice(profile(), "runtime", "window_reuse", plan::TraceOutcome::kApplied,
                  "same_specification", {{"call", i}, {"source", at->calls.front()}});
    }
    ARROW_RETURN_NOT_OK(Reserve(at->calls, at->calls.size() + 1, s.memory));
    at->calls.push_back(i);
  }
  const auto order = [&](Specification& spec, Specification* average) -> arrow::Status {
    ARROW_RETURN_NOT_OK(PrepareOrdered(spec, calls_, s.input, s.rows, s.memory, s.ctx, s.buckets,
                                       average, profile()));
    if (profile() != nullptr && spec.rank_splits > 0) {
      profile()->Add("rank_bucket_splits", MetricUnit::kCount, Narrow<int64_t>(spec.rank_splits));
    }
    if (profile() != nullptr && spec.packed_rows > 0) {
      profile()->Add("packed_sort_rows", MetricUnit::kCount, spec.packed_rows);
    }
    if (profile() != nullptr && spec.local_rank_order) {
      profile()->Add("local_rank_order_rows", MetricUnit::kCount, Narrow<int64_t>(s.rows));
    }
    if (profile() != nullptr && !spec.direct.empty()) {
      profile()->Add("direct_prefix_columns", MetricUnit::kCount,
                     Narrow<int64_t>(spec.direct.size()));
    }
    if (profile() != nullptr && average != nullptr && average->ordered_average) {
      profile()->Add("rank_layout_average_rows", MetricUnit::kCount, Narrow<int64_t>(s.rows));
    }
    return arrow::Status::OK();
  };
  const auto pure_rank = [&](const Specification& spec) {
    return std::ranges::all_of(
        spec.calls, [&](std::size_t i) { return calls_[i].kind == plan::WindowCall::Kind::kRank; });
  };
  for (Specification& spec : s.specifications) {
    if (spec.ranks || spec.ordered_average) {
      continue;
    }
    const auto& first_call = calls_[spec.calls.front()];
    if (first_call.frame != plan::WindowCall::Frame::kWholePartition) {
      const auto average =
          pure_rank(spec)
              ? std::ranges::find_if(
                    s.specifications,
                    [&](const Specification& candidate) {
                      return candidate.calls.size() == 1 && candidate.ids.empty() &&
                             SharesRankOrder(calls_[candidate.calls.front()], first_call);
                    })
              : s.specifications.end();
      ARROW_RETURN_NOT_OK(order(spec, average != s.specifications.end() ? &*average : nullptr));
      continue;
    }
    if (spec.calls.size() == 1) {
      const auto rank = std::ranges::find_if(s.specifications, [&](const Specification& candidate) {
        return !candidate.ranks && pure_rank(candidate) &&
               SharesRankOrder(first_call, calls_[candidate.calls.front()]);
      });
      if (rank != s.specifications.end()) {
        ARROW_RETURN_NOT_OK(order(*rank, &spec));
        if (spec.ordered_average) {
          continue;
        }
      }
    }
    MemoryReservation scratch;
    scratch.Reset(s.ctx.budget);
    std::vector<plan::AggregateCall> aggregates;
    ARROW_RETURN_NOT_OK(Reserve(aggregates, spec.calls.size(), scratch));
    for (const std::size_t i : spec.calls) {
      const auto& call = calls_[i];
      aggregates.push_back(
          {.kind = call.aggregate,
           .arg = call.arguments.empty() ? std::nullopt : std::optional(call.arguments.front()),
           .type = call.type,
           .id = call.id,
           .span = call.span});
    }
    ARROW_ASSIGN_OR_RAISE(
        auto table,
        GroupTable::Make(calls_[spec.calls.front()].partition_by, std::move(aggregates),
                         input_->output_schema()->num_fields(), s.ctx.pool, s.ctx.budget,
                         /*first_keys=*/false, GroupTable::kPartitions, {},
                         GroupTableMode::kSeparate, profile()));
    ARROW_RETURN_NOT_OK(spec.ids.Resize(s.rows));
    std::vector<std::uint32_t> ids;
    ARROW_RETURN_NOT_OK(Reserve(ids, std::min<std::size_t>(s.rows, kChunkRows), scratch));
    // GroupTable's no-key path also temporarily holds one group ID per input row.
    ARROW_RETURN_NOT_OK(Charge(scratch, ids.capacity(), sizeof(std::uint32_t)));
    std::size_t offset = 0;
    for (const auto& batch : s.input) {
      for (int64_t start = 0; start < batch->num_rows(); start += kChunkRows) {
        ARROW_ASSIGN_OR_RAISE(const auto piece, SliceBatch(batch, start, kChunkRows));
        ARROW_RETURN_NOT_OK(table->Consume(*piece, &ids));
        std::ranges::copy(ids, spec.ids.data() + offset);
        offset += ids.size();
      }
    }
    ARROW_RETURN_NOT_OK(table->CheckFinalize());
    ARROW_RETURN_NOT_OK(spec.groups.Resize(table->num_groups()));
    ARROW_RETURN_NOT_OK(Reserve(spec.results, spec.calls.size(), s.memory));
    spec.results.resize(spec.calls.size());
    // Finalize in bounded ranges. VARCHAR results can exceed a binary array's offset width
    // even with few groups; retry a smaller range without retaining partially finalized columns.
    arrow::ArrayVector columns;
    ARROW_RETURN_NOT_OK(Reserve(columns, spec.calls.size(), scratch));
    for (std::uint32_t begin = 0; begin < table->num_groups();) {
      auto count = std::min(kChunkRows, table->num_groups() - begin);
      while (true) {
        columns.clear();
        arrow::Status status;
        for (std::size_t i = 0; i < spec.calls.size(); ++i) {
          auto result = table->state(i).Finalize(begin, begin + count, s.ctx.pool);
          if (!result.ok()) {
            status = result.status();
            break;
          }
          columns.push_back(*std::move(result));
        }
        if (status.ok()) {
          break;
        }
        if (!status.IsCapacityError() || count == 1) {
          return status;
        }
        count /= 2;
      }
      const auto chunk = Narrow<std::uint32_t>(spec.results.front().chunks.size());
      for (std::uint32_t row = 0; row < count; ++row) {
        spec.groups[begin + row] = {.chunk = chunk, .row = row};
      }
      for (std::size_t i = 0; i < columns.size(); ++i) {
        Results& results = spec.results[i];
        ARROW_RETURN_NOT_OK(Reserve(results.chunks, results.chunks.size() + 1, s.memory));
        ARROW_RETURN_NOT_OK(Reserve(results.arrays, results.arrays.size() + 1, s.memory));
        results.arrays.push_back(columns[i].get());
        results.chunks.push_back(std::move(columns[i]));
      }
      begin += count;
    }
    // table and its aggregate states die here; only finalized chunks and row mappings remain.
  }
  // Direct columns all have the same piece boundaries, including short tails at input
  // batch boundaries. A gather in even one specification can still shorten the next batch.
  if (!s.specifications.empty() && std::ranges::all_of(s.specifications, [](const auto& spec) {
        return !spec.direct.empty();
      })) {
    // Reserve the column references for one pull up front. Only heap metadata is needed to
    // wrap the existing arrays, even if a consumer spends the remaining budget between pulls.
    ARROW_RETURN_NOT_OK(Charge(s.memory, Narrow<std::size_t>(schema_->num_fields()),
                               sizeof(arrow::ArrayVector::value_type)));
    s.ready = s.specifications.front().direct.front();
  }
  s.prepared = true;
  return arrow::Status::OK();
}

std::size_t WindowOperator::ReadyBatches(std::size_t limit, int64_t min_rows,
                                         int64_t max_rows) const {
  if (!state_) {
    return 0;
  }
  std::size_t count = 0;
  for (const auto& piece : state_->ready.first(std::min(limit, state_->ready.size()))) {
    if (piece->length() < min_rows || piece->length() > max_rows) {
      break;
    }
    ++count;
  }
  return count;
}

arrow::Result<Batch> WindowOperator::NextBatch() {
  State& s = *state_;
  if (!s.prepared) {
    ARROW_RETURN_NOT_OK(Prepare());
  }
  if (s.chunk == s.input.size()) {
    return Batch{};
  }
  const auto& input = s.input[s.chunk];
  auto count =
      std::min({static_cast<std::size_t>(input->num_rows()) - s.row,
                static_cast<std::size_t>(s.ctx.batch_size), static_cast<std::size_t>(kChunkRows)});
  while (true) {
    const auto piece_rows =
        std::min(Narrow<std::size_t>(s.ctx.batch_size), static_cast<std::size_t>(kChunkRows));
    count = std::min(count, piece_rows - (s.row % piece_rows));
    MemoryReservation scratch;
    scratch.Reset(s.ctx.budget);
    arrow::ArrayVector columns;
    if (s.ready.empty()) {
      ARROW_RETURN_NOT_OK(
          Reserve(columns, static_cast<std::size_t>(schema_->num_fields()), scratch));
    }
    columns.resize(static_cast<std::size_t>(schema_->num_fields()));
    const auto width = static_cast<std::size_t>(input->num_columns());
    for (std::size_t i = 0; i < width; ++i) {
      ARROW_ASSIGN_OR_RAISE(columns[i],
                            SliceColumn(*input->column(Narrow<int>(i)), Narrow<int64_t>(s.row),
                                        Narrow<int64_t>(count)));
    }
    arrow::Status status;
    for (const auto& spec : s.specifications) {
      if (spec.ordered_average) {
        const auto ids = std::make_shared<arrow::UInt32Array>(
            Narrow<int64_t>(count), arrow::Buffer::Wrap(spec.ids.data() + s.offset, count));
        arrow::compute::ExecContext kernels(s.ctx.pool);
        ARROW_ASSIGN_OR_RAISE(
            auto values,
            arrow::compute::Take(spec.ordered_average, ids,
                                 arrow::compute::TakeOptions::NoBoundsCheck(), &kernels));
        columns[width + spec.calls.front()] = values.make_array();
        continue;
      }
      if (!spec.direct.empty()) {
        for (std::size_t i = 0; i < spec.calls.size(); ++i) {
          const auto& chunk = spec.direct[i][spec.direct_first[s.chunk] + (s.row / piece_rows)];
          const auto offset = Narrow<int64_t>(s.row % piece_rows);
          if (offset == 0 && Narrow<int64_t>(count) == chunk->length()) {
            columns[width + spec.calls[i]] = chunk;
          } else {
            ARROW_ASSIGN_OR_RAISE(columns[width + spec.calls[i]],
                                  SliceColumn(*chunk, offset, Narrow<int64_t>(count)));
          }
        }
        continue;
      }
      if (spec.ranks) {
        // A buffer slice lets a shared table charge just the rows owned by this output.
        constexpr int64_t kRankBytes = sizeof(int64_t);
        auto values = arrow::SliceBuffer(spec.ranks->data()->buffers[1],
                                         Narrow<int64_t>(s.offset) * kRankBytes,
                                         Narrow<int64_t>(count) * kRankBytes);
        const auto ranks =
            std::make_shared<arrow::Int64Array>(Narrow<int64_t>(count), std::move(values));
        for (const auto call : spec.calls) {
          if (calls_[call].kind == plan::WindowCall::Kind::kRank) {
            columns[width + call] = ranks;
          }
        }
      }
      if (spec.row_numbers) {
        // A batch retained by LIMIT or UNION must not pin the whole ordinal buffer.
        const auto bytes = count * sizeof(int64_t);
        ARROW_ASSIGN_OR_RAISE(auto values,
                              arrow::AllocateBuffer(Narrow<int64_t>(bytes), s.ctx.pool));
        const auto* numbers = spec.row_numbers->data_as<int64_t>();
        std::memcpy(values->mutable_data(), numbers + s.offset, bytes);
        const auto array =
            std::make_shared<arrow::Int64Array>(Narrow<int64_t>(count), std::move(values));
        for (const auto call : spec.calls) {
          if (calls_[call].kind == plan::WindowCall::Kind::kRowNumber) {
            columns[width + call] = array;
          }
        }
      }
      if (spec.input_row_numbers) {
        arrow::Int64Builder builder(s.ctx.pool);
        ARROW_RETURN_NOT_OK(builder.Reserve(Narrow<int64_t>(count)));
        for (std::size_t i = 0; i < count; ++i) {
          builder.UnsafeAppend(Narrow<int64_t>(s.offset + i + 1));
        }
        ARROW_ASSIGN_OR_RAISE(const auto numbers, builder.Finish());
        for (const auto call : spec.calls) {
          if (calls_[call].kind == plan::WindowCall::Kind::kRowNumber) {
            columns[width + call] = numbers;
          }
        }
        continue;
      }
      if ((spec.ranks || spec.row_numbers) && spec.positions.empty()) {
        continue;
      }
      ARROW_RETURN_NOT_OK(s.refs.Resize(count));
      for (std::size_t i = 0; i < count; ++i) {
        s.refs[i] = spec.positions.empty() ? spec.groups[spec.ids[s.offset + i]]
                                           : spec.positions[s.offset + i];
      }
      for (std::size_t i = 0; i < spec.calls.size(); ++i) {
        if (calls_[spec.calls[i]].kind != plan::WindowCall::Kind::kAggregate) {
          continue;
        }
        ARROW_ASSIGN_OR_RAISE(
            auto builder,
            arrow::MakeBuilder(plan::ToArrow(calls_[spec.calls[i]].type), s.ctx.pool));
        status = GatherRows<false, RowRef>(spec.results[i].arrays, std::span(s.refs.data(), count),
                                           *builder);
        if (!status.ok()) {
          break;
        }
        ARROW_ASSIGN_OR_RAISE(columns[width + spec.calls[i]], builder->Finish());
      }
      if (!status.ok()) {
        break;
      }
    }
    if (!status.ok()) {
      if (status.IsCapacityError() && count > 1) {
        count /= 2;
        continue;
      }
      return status;
    }
    auto batch = arrow::RecordBatch::Make(schema_, Narrow<int64_t>(count), std::move(columns));
    if (!s.ready.empty()) {
      s.ready = s.ready.subspan(1);
    }
    if (input_partition_ != nullptr) {
      output_partition_.bucket = s.buckets.chunks[s.chunk];
    }
    s.offset += count;
    s.row += count;
    if (std::cmp_equal(s.row, input->num_rows())) {
      s.input[s.chunk++].reset();
      s.row = 0;
    }
    return Batch{.data = std::move(batch), .selection = {}};
  }
}

arrow::Result<Batch> WindowOperator::Next() {
  if (state_ == nullptr) {
    return done_ ? arrow::Result<Batch>(Batch{})
                 : arrow::Status::Invalid("window: Next() before Open() or after Close()");
  }
  try {
    auto result = NextBatch();
    if (result.ok() && !result->end()) {
      return result;
    }
    const arrow::Status status = result.status();
    const arrow::Status closed = Close();
    done_ = status.ok() && closed.ok();
    ARROW_RETURN_NOT_OK(status & closed);
    return Batch{};
  } catch (const std::bad_alloc&) {
    const arrow::Status closed = Close();
    return arrow::Status::OutOfMemory("evaluating a window") & closed;
  }
}

arrow::Status WindowOperator::Close() {
  arrow::Status status;
  if (input_open_) {
    input_open_ = false;
    status = input_->Close();
  }
  state_.reset();
  done_ = false;
  return status;
}

}  // namespace antb1::exec
