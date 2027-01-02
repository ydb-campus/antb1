#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <optional>

#include <arrow/array/array_primitive.h>
#include <arrow/memory_pool.h>
#include <arrow/record_batch.h>
#include <arrow/result.h>
#include <arrow/status.h>
#include <arrow/table.h>

// Pull-based, batch-at-a-time physical operators (docs/adr/0003-engine-architecture.md). Every
// operator instance is used by one thread and pulls its input in order. The pipelines below the
// first blocking operator run once per table part, on ExecContext::executor when there is one, and
// their results are combined in part order (docs/adr/0013-parallel-execution.md): the result does
// not depend on the number of threads. Operators that call Arrow compute kernels need
// arrow::compute::Initialize() (engine::Session::Make calls it).

namespace arrow::internal {
class Executor;
}  // namespace arrow::internal

namespace antb1::plan {
class ScanContext;
}  // namespace antb1::plan

namespace antb1::exec {

class MemoryBudget;
class ProfileNode;
struct RankNeighborLayout;

// A shared producer can change the lookup's build or select more rows on its probe.
enum class CombinedJoinFilter : std::uint8_t { kOrdinary, kUnchangedBuild, kWidenedBuild };

// Each task and each speculative producer owns its reads. Only its consumer can transfer
// them to the enclosing attempt, or publish them if this is the outermost attempt.
// With no overrides the journal owns no storage. Transfers never allocate.
class PartReads {
 public:
  void Add(const std::shared_ptr<std::atomic<bool>>& flag) {
    if (flag != nullptr && !flag->load(std::memory_order_relaxed) &&
        !std::ranges::contains(flags_, flag)) {
      flags_.push_back(flag);
    }
  }

  void Commit(PartReads* parent = nullptr) {
    if (parent != nullptr) {
      while (!flags_.empty()) {
        if (std::ranges::contains(parent->flags_, flags_.front())) {
          flags_.pop_front();
        } else {
          parent->flags_.splice(parent->flags_.end(), flags_, flags_.begin());
        }
      }
      return;
    }
    for (const auto& flag : flags_) {
      flag->store(true, std::memory_order_relaxed);
    }
    flags_.clear();
  }

 private:
  std::list<std::shared_ptr<std::atomic<bool>>> flags_;
};

struct ExecContext {
  // Every buffer of the query; the session's MemoryBudget when there is one.
  arrow::MemoryPool* pool = arrow::default_memory_pool();
  int64_t batch_size = int64_t{64} * 1024;
  // Runs the parts of a pipeline; nullptr runs them one after another on the calling thread.
  arrow::internal::Executor* executor = nullptr;
  // The executor's threads (1 without one): parts in flight are bounded by a multiple of this,
  // twice it for a sink that hands on rows and four times it for one that merges partial states.
  int threads = 1;
  // The budget `pool` counts against (nullptr: no limit, nothing to reserve). Operators reserve
  // the memory of their own containers here, and parts are started one at a time under pressure.
  MemoryBudget* budget = nullptr;
  // Shared by every scan of one run; Drain supplies a fresh context for each execution.
  std::shared_ptr<plan::ScanContext> scans = nullptr;
  // A combined equality-domain producer may only scan the union of its members' parts.
  CombinedJoinFilter join_filter = CombinedJoinFilter::kOrdinary;
  // A shared aggregate's result only passed its size estimate with a unique lookup.
  bool require_unique_join_build = false;
  // The caller can retry this execution with a fresh tree after an allocation failure. Set
  // before fetching speculative probe input, including when only the backend limits allocations.
  // A null pointer requests serial probes (the retry, or a caller without a retry boundary).
  std::atomic<bool>* ready_probe_used = nullptr;
  // Set when a join retains an optional scan bitmap or composite filter, or probes early for
  // qualifying quantities. A null pointer disables these optimizations.
  // A caller can use the same retry flag for the filter and probe lookahead.
  std::atomic<bool>* composite_filter_used = nullptr;
  // A hashed join's exact bitmap can be larger than its Bloom filter. Retry
  // without this bitmap first, retaining other builds' range-only filters.
  std::atomic<bool>* hashed_bitmap_used = nullptr;
  // Skipping a Bloom reservation can admit a larger index or another build's exact keys.
  // Under a memory limit, a null flag requests the original Bloom allocation on retry.
  std::atomic<bool>* range_only_filter_used = nullptr;
  // Omitting an unused serial join filter can likewise change later allocation choices.
  std::atomic<bool>* unused_key_filter_used = nullptr;
  // A filtered UNION ALL scan can hold decoded and compacted buffers together.
  // With a budget, a null flag keeps the plain reader and still allows part pruning.
  std::atomic<bool>* union_range_filter_used = nullptr;
  // Set once a shared window result is retained. A null pointer requests the
  // existing aggregate-only sharing path.
  std::atomic<bool>* shared_window_used = nullptr;
  // Test seam: lower the cap for one adaptive window and its already-retained input.
  std::optional<int64_t> shared_window_retention_limit = std::nullopt;
  // Only a shared window producer can publish a sorted layout for its readers.
  RankNeighborLayout* rank_neighbors = nullptr;
  // Set when a set operation uses partition windows. Without a retry boundary, use its
  // streaming implementation for a bounded query.
  std::atomic<bool>* partitioned_set_used = nullptr;
  // When a set operation or a rollup retains an encoded lookup, allow a retry without it.
  std::atomic<bool>* encoded_lookup_used = nullptr;
  // Set when grouping combines partial sums, routes rows across parts or reuses join build
  // rows. A null flag uses per-part grouping, including on a memory retry.
  std::atomic<bool>* multi_part_grouping_used = nullptr;
  // Set when an existence-join chain retains its first hash table across probe phases.
  // A null flag requests separate joins, including on the engine's memory retry.
  std::atomic<bool>* shared_candidates_used = nullptr;
  // Borrowed by one task or speculative operator until Close. Null at the root.
  PartReads* knob_reads = nullptr;
};

// A guarded join order exceeded its intermediate build size. Retry the original logical plan.
[[nodiscard]] bool JoinReassociationRejected(const arrow::Status& status);

// Rows flowing from one operator to the next: the columns and, optionally, a selection. A selection
// is a boolean array of the batch's length without NULLs; a row takes part only where it is true.
// Filter only builds selections; aggregates consume them directly (COUNT(*) is a true count), while
// Project, Limit and Drain materialize the selected rows.
struct Batch {
  std::shared_ptr<arrow::RecordBatch> data;        // nullptr: the end of the stream
  std::shared_ptr<arrow::BooleanArray> selection;  // nullptr: every row

  [[nodiscard]] bool end() const { return data == nullptr; }
  // The number of rows that take part (0 at the end of the stream).
  [[nodiscard]] int64_t selected_rows() const;
};

// A producer accepting a request before Open keeps all rows equal on the requested
// column in one bucket, including NULLs. Each successful Next updates bucket for its
// batch. Different values may share a bucket. The descriptor lives with the producer.
struct BatchPartition {
  std::size_t count;
  std::size_t bucket = 0;
};

enum class PartitionRequest : std::uint8_t { kExisting, kAllowRouting };

class Operator {
 public:
  virtual ~Operator() = default;
  Operator() = default;
  Operator(const Operator&) = delete;
  Operator& operator=(const Operator&) = delete;
  Operator(Operator&&) = delete;
  Operator& operator=(Operator&&) = delete;

  // The schema of every batch's data. Field names are internal: the engine names the result.
  [[nodiscard]] virtual const std::shared_ptr<arrow::Schema>& output_schema() const = 0;
  // A finite LIMIT may stop pulling after any batch. Streaming operators pass this hint to
  // inputs they can stop early; an operator that drains its input need not pass it on.
  virtual void SetMayStopEarly() {}
  virtual const BatchPartition* RequestPartitioning(int /*column*/, PartitionRequest /*request*/) {
    return nullptr;
  }
  // Up to limit consecutive already materialized, selection-free batches with min_rows to
  // max_rows rows each (inclusive). Next() can return them without further input evaluation
  // or allocation from the query pool. The cursor remains owned by its single consumer.
  [[nodiscard]] virtual std::size_t ReadyBatches(std::size_t /*limit*/, int64_t /*min_rows*/,
                                                 int64_t /*max_rows*/) const {
    return 0;
  }
  // Prepares a (re)run; opens the inputs first.
  virtual arrow::Status Open(ExecContext& ctx) = 0;
  // The next batch, or an end() batch once the stream is exhausted.
  virtual arrow::Result<Batch> Next() = 0;
  // Releases the resources of the run; closes the inputs.
  virtual arrow::Status Close() = 0;

  // The node the operator adds its own metrics to (profile.h), set by the physical planner when
  // the query is profiled; nullptr otherwise.
  void set_profile(ProfileNode* profile) { profile_ = profile; }

 protected:
  [[nodiscard]] ProfileNode* profile() const { return profile_; }

 private:
  ProfileNode* profile_ = nullptr;
};

// The selected rows of a batch, without a selection (the data itself when every row is selected).
arrow::Result<std::shared_ptr<arrow::RecordBatch>> Materialize(const Batch& batch,
                                                               arrow::MemoryPool* pool);

// Opens op, pulls every batch into a table (materializing selections), closes op.
arrow::Result<std::shared_ptr<arrow::Table>> Drain(Operator& op, const ExecContext& ctx);

}  // namespace antb1::exec
