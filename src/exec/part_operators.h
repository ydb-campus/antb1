#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

#include <arrow/compute/exec.h>
#include <arrow/result.h>
#include <arrow/status.h>
#include <arrow/type_fwd.h>

#include "antb1/common/check.h"
#include "antb1/exec/filter.h"
#include "antb1/exec/operator.h"
#include "antb1/exec/sort.h"
#include "antb1/plan/logical_plan.h"

#include "aggregate_set.h"
#include "group_table.h"
#include "grouping_sets_shape.h"
#include "outer_groups.h"
#include "part_scheduler.h"
#include "partition_lanes.h"

// The operators that run a pipeline once per table part (docs/adr/0013-parallel-execution.md). A
// part pipeline is a chain of streaming operators over a TableScanOperator of one part; the
// physical planner builds a fresh one per part, so parts share no operator state.

namespace antb1::exec {

struct GroupKeyDictionary;
class JoinBuild;

// Builds the pipeline of one part. Called concurrently from several threads.
using PartPipeline = std::function<arrow::Result<std::unique_ptr<Operator>>(int64_t part)>;

// The context of a part's pipeline: a part runs single-threaded, its operators never see the
// executor.
ExecContext PartContext(const ExecContext& ctx);

// The number of parts that may run ahead of the consumer: 2 * threads with an executor, else 1.
// For a sink that hands on each part's rows (PartUnionOperator), a join's build and the probe a
// right join schedules itself.
int64_t PartWindow(const ExecContext& ctx);

// The number of parts that may run ahead of a sink that merges each part into partial states (a
// global, grouped or two-level aggregate, or a top-N), and so of every part pipeline under one, a
// join's probe included: 4 * threads with an executor, else 1. A finished part there mostly holds
// far less than its rows (a GROUP BY part that routes its rows holds them, split by partition,
// until every lane has merged it; a top-N part holds at most limit + offset rows), and the window
// decides how long one slow part holds the others up: a part takes as long as the bytes it reads,
// and a part several times the mean fills a window of 2 * threads with finished parts while it
// runs, which leaves the other threads idle (docs/adr/0013-parallel-execution.md, amended
// 2026-10-22). Ordinary grouping that can route raw rows also caps scan lookahead based on the
// share of routed rows and the measured reduction in its local tables. Its merge lanes retain
// the full window.
int64_t MergeWindow(const ExecContext& ctx);

// Opens the part's pipeline, hands every batch with selected rows to `consume` until it returns
// false or the pipeline ends, and closes the pipeline. Once `stop` is set the part is abandoned
// (its status is dropped by the scheduler).
arrow::Status RunPart(const PartPipeline& pipeline, int64_t part, ExecContext ctx,
                      const std::atomic<bool>& stop, PartReads& reads,
                      const std::function<arrow::Result<bool>(Batch)>& consume);

// The sink of a part pipeline: an operator that runs the pipeline's parts (PartScheduler) and
// combines their results in part order. Once it has every part's result, so that no part of its
// pipeline runs any more, it calls its parts-done callback (if one is set), once per run, on the
// consumer thread: the builds a probe pipeline reads are released then
// (docs/adr/0022-joins-and-query-blocks.md). A run whose parts fail, or that its consumer stops
// before its parts are done, does not call it, as long as the consumer stops at the first error
// (calling Next() again after a failed Next() is not supported).
class PartSink : public Operator {
 public:
  void set_parts_done(std::function<void()> parts_done) { parts_done_ = std::move(parts_done); }

 protected:
  void PartsDone() const {
    if (parts_done_) {
      parts_done_();
    }
  }

 private:
  std::function<void()> parts_done_;
};

// The batches of every part in part order: a source that stands for the pipeline's top. Parts
// run ahead on ExecContext::executor, at most 2 * threads of them at a time. With a row cap (a
// LIMIT above it needs at most limit + offset rows), each part stops after that many selected rows.
// Batches keep their selections; batches without selected rows are dropped. Its parts are done
// once it has handed on the last part's batches. A DISTINCT intersection may supply its key
// columns to discard repeats within each part before its rows reach the shared membership table.
class PartUnionOperator final : public PartSink {
 public:
  PartUnionOperator(PartPipeline pipeline, int64_t num_parts, std::shared_ptr<arrow::Schema> schema,
                    std::optional<int64_t> row_cap, std::vector<int> distinct_columns = {});
  ~PartUnionOperator() override;
  // A membership-only consumer can use just the fixed-width set keys in the given order.
  // On success the output schema and local deduplication both use those dense positions.
  [[nodiscard]] bool ProjectSetKeys();
  void CollectTupleIds(int column, std::shared_ptr<const GroupKeyDictionary> dictionary) {
    ANTB1_CHECK(!row_cap_.has_value());
    tuple_column_ = column;
    tuple_dictionary_ = std::move(dictionary);
  }

  [[nodiscard]] const std::shared_ptr<arrow::Schema>& output_schema() const override {
    return schema_;
  }
  arrow::Status Open(ExecContext& ctx) override;
  arrow::Result<Batch> Next() override;
  arrow::Status Close() override;

 private:
  struct PartBatches {
    std::vector<Batch> batches;
    std::optional<int64_t> distinct_rows_removed;
  };

  std::shared_ptr<const PartPipeline> pipeline_;
  int64_t num_parts_;
  std::shared_ptr<arrow::Schema> schema_;
  std::optional<int64_t> row_cap_;
  std::vector<int> distinct_columns_;
  std::vector<int> input_keys_;
  int tuple_column_ = -1;
  std::shared_ptr<const GroupKeyDictionary> tuple_dictionary_;
  std::optional<PartBatches> current_;
  std::size_t next_ = 0;  // the next batch of current_
  bool ended_ = false;    // every part's batches were handed on
  std::unique_ptr<PartScheduler<PartBatches>> scheduler_;
};

// Global aggregation over a part pipeline: every part is aggregated into its own AggregateSet on
// the executor, and the sets are merged in part order. Output: as ScalarAggregateOperator.
class PartAggregateOperator final : public PartSink {
 public:
  PartAggregateOperator(PartPipeline pipeline, int64_t num_parts, int input_width,
                        std::vector<plan::AggregateCall> aggregates);
  ~PartAggregateOperator() override;

  [[nodiscard]] const std::shared_ptr<arrow::Schema>& output_schema() const override {
    return schema_;
  }
  arrow::Status Open(ExecContext& ctx) override;
  arrow::Result<Batch> Next() override;
  arrow::Status Close() override;

 private:
  using PartStates = std::shared_ptr<AggregateSet>;

  std::shared_ptr<const PartPipeline> pipeline_;
  int64_t num_parts_;
  int input_width_;
  std::shared_ptr<const std::vector<plan::AggregateCall>> aggregates_;
  std::shared_ptr<arrow::Schema> schema_;
  arrow::MemoryPool* pool_ = arrow::default_memory_pool();
  bool done_ = true;
  std::unique_ptr<PartScheduler<PartStates>> scheduler_;
};

// The top-N above a grouped aggregation (Limit over Sort directly over it): the sort keys, over the
// aggregation's output, and the rows the top-N needs (limit + offset).
struct PartitionTopN {
  std::vector<plan::SortKey> keys;
  int64_t keep = 0;
};

// The first `keep` rows of `rows` in `comparator`'s order (a stable sort: ties keep their order),
// as one batch; `rows` unchanged when they hold at most `keep` rows (a stable sort above gives the
// same order). The sort buffer's own containers are reserved on `budget` while it works; nothing
// is left reserved or allocated when it fails.
arrow::Result<std::vector<std::shared_ptr<arrow::RecordBatch>>> KeepFirstRows(
    std::vector<std::shared_ptr<arrow::RecordBatch>> rows, const RowComparator& comparator,
    int64_t keep, arrow::MemoryPool* pool, MemoryBudget* budget);

// One part's groups and any rows routed directly to the final partitions. The adaptive
// layout stores routed batches in rows. A grouped full join can keep packed key pairs
// in partitioned instead. In both cases raw_rows excludes rows grouped locally.
struct PartGroups {
  std::unique_ptr<GroupTable> table;
  std::unique_ptr<PartitionedGroupTables> partitioned;
  int64_t local_rows = 0;
  int64_t raw_rows = 0;
  uint32_t promoted_groups = 0;
  std::vector<std::vector<std::shared_ptr<arrow::RecordBatch>>> rows;  // per partition, or empty
};

// Internal comparison for ordinary part grouping (ADR 0019). The explicit layouts share
// the stored-key backend and destination tables. Only the grouped full join opts in to
// deferring DISTINCT on partitioned inputs.
enum class LocalGroupLayout { kAdaptive, kSingle, kPartitioned, kCardinality };

// Makes the PartGroups of one task, batch by batch. An ordinary task covers one part.
// An ordinary task that does not reduce its first batch enough can route its remaining rows
// to the partitions (MayRouteRows). A task combining partial sums groups everything locally.
// A task routing two short parts together skips local grouping from the start.
class PartGrouper {
 public:
  static arrow::Result<PartGrouper> Make(const std::vector<plan::BoundColumn>& keys,
                                         const std::vector<plan::AggregateCall>& aggregates,
                                         int input_width, const ExecContext& part_ctx,
                                         LocalGroupLayout layout = LocalGroupLayout::kAdaptive,
                                         const RoutedSums* routed_sums = nullptr,
                                         ProfileNode* profile = nullptr,
                                         bool first_seen_order = false);
  void SetRoutingKey(std::optional<std::size_t> key,
                     std::optional<std::size_t> shard = std::nullopt) {
    groups_->table->SetRoutingKey(key, shard);
  }
  void DecideRouting(bool route);
  void AllowDeferredDistinct() {
    ANTB1_CHECK(groups_->partitioned != nullptr);
    groups_->partitioned->AllowDeferredDistinct();
  }
  [[nodiscard]] std::uint32_t local_group_count() const { return groups_->table->num_groups(); }
  arrow::Status Add(const Batch& batch, ProfileNode* profile);
  // Adds a batch's rows (without a selection).
  arrow::Status Add(const arrow::RecordBatch& rows, ProfileNode* profile);
  // An exact rollup can route the tail of its first batch once the prefix proves low reduction.
  arrow::Status AddRollup(const arrow::RecordBatch& rows, ProfileNode* profile);
  // Partitions the part's table and hands the groups and their counts to the consumer.
  arrow::Result<std::shared_ptr<PartGroups>> Finish(ProfileNode* profile);

 private:
  arrow::Status AddLocal(const arrow::RecordBatch& rows, const arrow::BooleanArray* selection,
                         ProfileNode* profile);
  std::shared_ptr<PartGroups> groups_;
  std::unique_ptr<CardinalityLocalGroups> cardinality_;
  LocalGroupLayout layout_ = LocalGroupLayout::kAdaptive;
  arrow::MemoryPool* pool_ = nullptr;
  const RoutedSums* routed_sums_ = nullptr;
  int64_t decide_after_ = 0;
  bool decided_ = true;
  bool route_ = false;
  std::chrono::nanoseconds dispatch_elapsed_{};
  std::chrono::nanoseconds promotion_elapsed_{};
};

// Grouped aggregation over a part pipeline: each task groups one or several adjacent parts in a
// local GroupTable and splits its groups by key hash (GroupTable::Partition). The tasks are
// merged in part order into one table per partition, each partition in its own lane on the
// executor (PartitionLanes): a partition never waits for another. Then the partitions' rows are
// built in parallel, as many partitions at a time as threads (one under memory pressure), and
// emitted partition by partition, as GroupAggregateOperator emits them. The partitions are a
// constant, so the result is the same for any number of threads. Output: as
// GroupAggregateOperator. With a PartitionTopN (a top-N above it), each partition keeps only its
// first `keep` rows in the top-N's order (a stable sort, SortBuffer) as it builds them, in
// parallel: the top-N above then reads at most 64 * keep rows, and picks the rows and the order it
// would have picked from all of them (ties stay in partition order, then in group order).
class PartGroupAggregateOperator final : public PartSink {
 public:
  PartGroupAggregateOperator(PartPipeline pipeline, int64_t num_parts, int input_width,
                             std::vector<plan::BoundColumn> keys,
                             std::vector<plan::AggregateCall> aggregates,
                             std::shared_ptr<arrow::Schema> schema,
                             std::optional<PartitionTopN> top_n = std::nullopt,
                             LocalGroupLayout layout = LocalGroupLayout::kAdaptive);
  ~PartGroupAggregateOperator() override;
  using TableHandoff = std::vector<std::unique_ptr<GroupTable>>;
  void HandOffTables(TableHandoff& output) { handoff_ = &output; }
  // Only for an exact SUM whose consumer observes membership, never group order.
  void AllowOrderedSum() { allow_ordered_sum_ = true; }
  // The enclosing join already holds a restriction to whole groups. Retain the
  // source, not a table from a particular run: each Open must verify the lookup.
  void UseBuildRows(std::shared_ptr<const JoinBuild> source, std::vector<int> columns) {
    group_build_ = std::move(source);
    build_columns_ = std::move(columns);
  }
  void SetEncodedStringKeys() { encoded_string_keys_ = true; }
  void SplitDomains(std::vector<PredicateEvaluator> predicates, ProfileNode* counters) {
    domain_predicates_ = std::move(predicates);
    domain_counters_ = counters;
  }
  void RouteConditionalSums(RoutedSums routing) {
    ANTB1_CHECK(requested_layout_ == LocalGroupLayout::kAdaptive);
    routed_sums_ = std::make_shared<const RoutedSums>(std::move(routing));
  }

  [[nodiscard]] const std::shared_ptr<arrow::Schema>& output_schema() const override {
    return schema_;
  }
  const BatchPartition* RequestPartitioning(int column, PartitionRequest request) override;
  [[nodiscard]] std::size_t ReadyBatches(std::size_t limit, int64_t min_rows,
                                         int64_t max_rows) const override;
  arrow::Status Open(ExecContext& ctx) override;
  arrow::Result<Batch> Next() override;
  arrow::Status Close() override;

 private:
  std::optional<std::size_t> routing_key_;
  BatchPartition partition_{.count = GroupTable::kPartitions};

  struct PartTable {
    std::shared_ptr<PartGroups> first;
    // A split producer routes rows into two independent part tables. A reader sees the
    // same grouping order and the same per-part subtotals as in its standalone aggregation.
    std::shared_ptr<PartGroups> second;
    std::uint32_t first_part_groups = 0;
    int64_t routed_parts = 1;  // counted only for tasks with routed rows
  };

  using GroupTask = std::function<arrow::Result<PartTable>(
      int64_t begin, int64_t end, bool route, const std::atomic<bool>& stop, PartReads& reads)>;
  void ScheduleGroupTasks(int64_t begin, int64_t end, int64_t parts_per_task, bool route = false);

  std::shared_ptr<const PartPipeline> pipeline_;
  int64_t num_parts_;
  int input_width_;
  std::vector<plan::BoundColumn> keys_;
  std::vector<plan::AggregateCall> aggregates_;
  std::shared_ptr<arrow::Schema> schema_;
  std::optional<PartitionTopN> top_n_;
  LocalGroupLayout requested_layout_;
  bool encoded_string_keys_ = false;
  bool allow_ordered_sum_ = false;
  std::optional<ExecContext> speculative_ctx_;
  std::shared_ptr<const JoinBuild> group_build_;
  std::vector<int> build_columns_;
  std::shared_ptr<const RoutedSums> routed_sums_;
  std::vector<PredicateEvaluator> domain_predicates_;
  ProfileNode* domain_counters_ = nullptr;
  LocalGroupLayout layout_ = LocalGroupLayout::kAdaptive;
  std::optional<RowComparator> comparator_;  // with top_n_: its order, over schema_
  arrow::MemoryPool* pool_ = arrow::default_memory_pool();
  MemoryBudget* budget_ = nullptr;
  arrow::internal::Executor* executor_ = nullptr;
  // The merged groups of each partition (created with the first part), until emitted.
  std::vector<std::unique_ptr<GroupTable>> tables_;
  TableHandoff* handoff_ = nullptr;
  // Ordered SUM holds one partition's batch references until it is drained or closed.
  std::optional<MemoryReservation> ordered_memory_;
  // After the merge: every partition's rows, built in parallel, until emitted.
  std::vector<std::vector<std::shared_ptr<arrow::RecordBatch>>> rows_;
  std::size_t next_table_ = 0;  // the partition being emitted
  std::size_t next_chunk_ = 0;  // and its next batch
  std::size_t built_ = 0;       // the partitions whose rows are built
  int64_t sample_parts_ = 0;
  bool can_route_pairs_ = false;
  bool sample_combining_ = false;
  int64_t group_parts_per_task_ = 1;
  std::atomic<bool>* multi_part_grouping_used_ = nullptr;
  PartReads* knob_reads_ = nullptr;
  GroupTask group_task_;
  std::size_t threads_ = 1;
  bool opened_ = false;
  bool merged_ = false;

  // The ordered attempt publishes rows_ only after validating the whole scan.
  arrow::Result<bool> TryOrderedSum(const ExecContext& ctx);
  arrow::Result<bool> TryBuildRows();
  arrow::Status OpenHash(const ExecContext& ctx);
  // Runs every part and merges it into tables_, each partition in its own lane (PartitionLanes).
  arrow::Status Merge();
  // Builds the rows of the next partitions (from built_ on) in parallel.
  arrow::Status BuildRows();
  int64_t window_ = 1;
  std::unique_ptr<PartScheduler<PartTable>> scheduler_;
};

// Whether the first subtotal's 65,536-group prefix predicts sufficient reduction
// to justify merging private tables of the proposed range size.
bool ReducingSubtotalSample(std::uint32_t sample_groups, std::size_t range_size);

// ROLLUP, CUBE and GROUPING SETS over a part pipeline (plan::GroupingSetsNode;
// docs/adr/0038-grouping-sets.md), as GroupingSetsOperator answers them, in parallel. Each part
// aggregates every root set (a set aggregated from the input: every set no other set contains when
// every call merges exactly, else every distinct set) into a table of its own (PartGrouper, as
// PartGroupAggregateOperator's parts do); the parts merge in part order, each partition in its own
// lane, every root's partition p in lane p. Then the second level, in batches of the other sets
// (NextBatch: as many as fit half of the memory budget's free bytes by the probe's estimate, all of
// them without a limit), each in one pass and one barrier: each partition merges its root groups
// into a table per set of the batch, reusing adjacent levels for a reducing rollup. After the
// barrier, each of those sets' final tables gathers one of its own partitions from every
// partition's table, in partition order, in parallel over the sets and their partitions. A batch
// is emitted before the next is built, and a root stays until the last set merged from it is. The
// roots' and the first batch's finalize errors come before the first row, a later batch's when it
// is built. Output: as GroupingSetsOperator, each set's rows partition by partition, built as many
// partitions at a time as threads. The partitions are a constant and a set's rows do not depend on
// its batch, so the result is the same for any number of threads and any memory limit; for a set
// merged from another it is the same as for that set's own partitioned GROUP BY (the calls merge
// exactly), and a root's rows are those of PartGroupAggregateOperator.
class PartGroupingSetsOperator final : public PartSink {
 public:
  PartGroupingSetsOperator(PartPipeline pipeline, int64_t num_parts, int input_width,
                           std::vector<plan::BoundColumn> keys,
                           std::vector<std::vector<std::size_t>> sets,
                           std::vector<plan::AggregateCall> aggregates,
                           std::vector<plan::GroupingCall> grouping, bool per_set = false,
                           std::function<std::optional<int64_t>()> checked_decimal_rows = {});
  ~PartGroupingSetsOperator() override;

  // Every key of the single root is a label from the same lookup, in dictionary order.
  void SetRootDictionary(std::shared_ptr<GroupKeyDictionary> dictionary) {
    dictionary_ = std::move(dictionary);
  }

  [[nodiscard]] const std::shared_ptr<arrow::Schema>& output_schema() const override {
    return schema_;
  }
  const BatchPartition* RequestPartitioning(int column, PartitionRequest request) override;
  arrow::Status Open(ExecContext& ctx) override;
  arrow::Result<Batch> Next() override;
  arrow::Status Close() override;

 private:
  std::optional<std::size_t> routing_key_;
  BatchPartition partition_{.count = GroupTable::kPartitions};

  bool sharded_ = false;  // The finest levels have two tables per downstream bucket.

  // A part's groups, per root (in roots_ order).
  using PartRoots = std::shared_ptr<std::vector<std::shared_ptr<PartGroups>>>;

  // The first Next(): the first level, the probes and the first batch of the second level, the
  // roots' and that batch's finalize checked.
  arrow::Status Prepare();
  // Runs every part and merges it into the roots' tables, each partition in its own lane.
  arrow::Status Merge();
  std::vector<plan::BoundColumn> RootKeys(std::size_t root) const;
  arrow::Status MergeDense(const ExecContext& ctx);
  arrow::Status DecodeGroups(GroupTable& decoded, const GroupTable& source, const arrow::Datum& ids,
                             std::span<const std::uint32_t> from) const;
  arrow::Status DecodeRoot();
  // Decides each other set's way (reduced per partition first, or merged straight from the root)
  // and returns the first batch. A colocated rollup can build its first level while probing.
  arrow::Result<std::vector<std::size_t>> Probe();
  arrow::Result<std::vector<std::size_t>> TryParallelRollup(int64_t groups, std::size_t largest);
  arrow::Status SplitFirstSubtotal(std::span<const std::size_t> active,
                                   std::span<std::size_t> counts);
  arrow::Result<std::unique_ptr<GroupTable>> MakeSubtotal(std::size_t set, bool ordered) const;
  // The other sets to merge next, by their entries from `from_entry` on: as many as fit half of the
  // budget's free bytes by their estimates, at least one; all of them without a limit.
  [[nodiscard]] std::vector<std::size_t> NextBatch(std::size_t from_entry) const;
  // Builds partial tables per bucket, then combines them for sets spanning multiple buckets.
  arrow::Status DeriveBatch(const std::vector<std::size_t>& batch);
  // Project the two shards of one routing bucket straight into its single-key subtotal.
  arrow::Status MergeRollupSingleton(std::size_t set, std::size_t bucket, bool chained);
  // A root partition's groups projected to `set`'s keys.
  [[nodiscard]] arrow::compute::ExecBatch Projected(const std::optional<KeySnapshot>& uniques,
                                                    std::size_t set, std::size_t groups) const;
  // Builds the rows of set `set`'s next partitions (from built_ on) in parallel.
  arrow::Status BuildRows(std::size_t set);

  std::shared_ptr<const PartPipeline> pipeline_;
  int64_t num_parts_;
  int input_width_;
  std::vector<plan::BoundColumn> keys_;
  std::vector<plan::AggregateCall> aggregates_;
  std::vector<std::vector<std::size_t>> sets_;
  std::vector<plan::GroupingCall> grouping_calls_;
  std::function<std::optional<int64_t>()> checked_decimal_rows_;
  std::optional<ExecContext> dense_ctx_;  // runs the dense scheduler on first Next
  std::shared_ptr<GroupKeyDictionary> dictionary_;
  bool per_set_;
  GroupingSetsShape shape_;
  std::vector<std::size_t> roots_;                           // the root sets
  std::vector<std::shared_ptr<arrow::Schema>> set_schemas_;  // per distinct set: its table's
  std::vector<std::vector<std::int64_t>> grouping_;          // per distinct set: GROUPING values
  std::shared_ptr<arrow::Schema> schema_;
  arrow::MemoryPool* pool_ = arrow::default_memory_pool();
  MemoryBudget* budget_ = nullptr;
  arrow::internal::Executor* executor_ = nullptr;
  // Per distinct set, per partition: the set's merged groups, until its rows are built.
  std::vector<std::vector<std::unique_ptr<GroupTable>>> tables_;
  // Per distinct set, per partition: its rows, kept to the set's last entry.
  std::vector<std::vector<std::vector<std::shared_ptr<arrow::RecordBatch>>>> rows_;
  std::vector<bool> emitted_;  // per distinct set: whether an entry has emitted it
  // The second level's state (Probe, DeriveBatch), per distinct set: its merge strategy,
  // its estimated groups, its probe's first merge until merged, whether merged, and per root the
  // sets left to merge from it.
  enum class Derivation : std::uint8_t { kReduce, kSplit, kLocal, kSibling };
  bool chain_rollup_ = false;  // the first subtotal reduced the sampled root bucket at least 4:1
  std::vector<Derivation> derivation_;
  std::vector<int64_t> estimate_;
  std::vector<std::vector<std::unique_ptr<GroupTable>>> partial_;
  std::vector<bool> derived_;
  std::vector<std::size_t> pending_;
  int64_t group_bytes_ = 0;  // a root group's bytes, by the budget's charge after the first level
  int64_t batches_ = 0;      // the second level's batches, for the profile
  int64_t groups_ = 0;       // every set's groups, for the profile
  std::size_t next_entry_ = 0;      // the entry of the list being emitted
  std::size_t next_partition_ = 0;  // its partition being emitted
  std::size_t next_batch_ = 0;      // and that partition's next batch
  std::size_t built_ = 0;           // the partitions of the entry's set whose rows are built
  std::size_t threads_ = 1;
  bool opened_ = false;
  bool merged_ = false;
  int64_t window_ = 1;
  std::unique_ptr<PartScheduler<PartRoots>> scheduler_;
};

// Whether PartTwoLevelAggregateOperator runs an aggregation by `keys` (none: a global one) with
// `calls`: some COUNT(DISTINCT) call whose column is not a key, no DOUBLE key, and every other call
// independent of the order its rows merge in (COUNT, integer SUM and AVG, DATE and TIMESTAMP AVG,
// MIN and MAX but of DOUBLE), so that the result is the serial one exactly.
bool TwoLevelAggregation(const std::vector<plan::BoundColumn>& keys,
                         const std::vector<plan::AggregateCall>& calls);

// The input rows (by part_rows) the two-level aggregation samples its heavy keys from.
inline constexpr int64_t kTwoLevelSampleRows = int64_t{4} * 1000 * 1000;

// An aggregation with COUNT(DISTINCT) over a part pipeline in two levels
// (docs/adr/0014-two-level-aggregation.md): an inner GROUP BY of the keys K and each distinct
// column x (one inner table per column, plus a plain table by K for the other calls), then an outer
// GROUP BY K over the inner groups, which counts each column's inner groups with a non-NULL x.
// Every part groups into its own inner tables on the executor. The first `sample_parts` parts
// decide the heavy keys (a K with a large share of the sample's inner groups, HeavyHitters). Every
// table splits into kTwoLevelPartitions partitions by the hash of K, but the inner groups of a
// heavy K by the hash of K and x, so that no partition holds most of the pairs. Parts merge in part
// order, each partition in its own lane (PartitionLanes); then each partition groups its inner
// groups by K in
// parallel. The groups of a light K are complete in their partition; those of a heavy K are merged
// across the partitions, in partition order. Output: the light groups partition by partition, then
// the heavy ones; the columns of GroupAggregateOperator (`global`: of ScalarAggregateOperator, one
// row even without input). The same for any number of threads.
class PartTwoLevelAggregateOperator final : public PartSink {
 public:
  PartTwoLevelAggregateOperator(PartPipeline pipeline, int64_t num_parts, int64_t sample_parts,
                                int input_width, std::vector<plan::BoundColumn> keys,
                                std::vector<plan::AggregateCall> aggregates,
                                std::shared_ptr<arrow::Schema> schema, bool global);
  ~PartTwoLevelAggregateOperator() override;

  [[nodiscard]] const std::shared_ptr<arrow::Schema>& output_schema() const override {
    return schema_;
  }
  arrow::Status Open(ExecContext& ctx) override;
  arrow::Result<Batch> Next() override;
  arrow::Status Close() override;

 private:
  // A part's inner tables: one per distinct column, then the plain table if there are plain calls.
  // A sampled part also has the hash of K of every group of its distinct tables, table after
  // table (computed on its worker).
  struct InnerPart {
    std::vector<std::unique_ptr<GroupTable>> tables;
    std::vector<std::uint64_t> key_hashes;
  };
  using PartTables = std::shared_ptr<InnerPart>;

  // Runs every part and both levels.
  arrow::Status Aggregate();
  // The merge of a part's partition p into tables_[*][p], for PartitionLanes.
  PartitionLanes::Merge MergeOf(PartTables inner);
  // The outer groups of partition `partition`: the light ones as output batches (rows_), the
  // heavy ones left for the merge across partitions.
  arrow::Status Outer(std::size_t partition);

  std::shared_ptr<const PartPipeline> pipeline_;
  int64_t num_parts_;
  int64_t sample_parts_;
  int input_width_;
  std::vector<plan::BoundColumn> keys_;
  std::vector<plan::AggregateCall> aggregates_;
  std::shared_ptr<arrow::Schema> schema_;
  bool global_;
  std::vector<plan::BoundColumn> distinct_;   // the distinct columns, in order of first use
  std::vector<plan::AggregateCall> plain_;    // the other calls
  std::vector<OuterSlot> slots_;              // per call: its count or plain state
  std::vector<plan::LogicalType> key_types_;  // K's
  arrow::MemoryPool* pool_ = arrow::default_memory_pool();
  MemoryBudget* budget_ = nullptr;
  arrow::internal::Executor* executor_ = nullptr;
  ExecContext part_ctx_;
  PartReads* knob_reads_ = nullptr;
  int64_t window_ = 1;
  bool opened_ = false;
  bool aggregated_ = false;
  std::vector<std::uint64_t> heavy_;  // the hashes of the heavy K, sorted
  // Per inner table, per partition: the merged inner groups, until their partition's outer step.
  std::vector<std::vector<std::unique_ptr<GroupTable>>> tables_;
  // Per partition: the outer groups and which of them are heavy, until merged.
  std::vector<std::unique_ptr<OuterGroups>> outer_;
  std::vector<std::vector<std::uint32_t>> heavy_groups_;
  // The output: per partition, its light groups' batches; then the heavy K's groups.
  std::vector<std::vector<std::shared_ptr<arrow::RecordBatch>>> rows_;
  std::unique_ptr<OuterGroups> heavy_table_;
  std::size_t next_partition_ = 0;  // emitting: the partition (rows_.size(): heavy_table_),
  std::size_t next_rows_ = 0;       // its next batch,
  std::uint32_t next_group_ = 0;    // or the first heavy group of the next chunk
};

// ORDER BY with a LIMIT (top-N) over a part pipeline: every part keeps its first limit + offset
// rows of the order in its own SortBuffer on the executor, and the buffers are merged in part order
// into one, which keeps the first limit + offset rows again. Ties keep their input order, parts in
// part order: exactly the rows and order of SortOperator's top-N over the part union, for any
// number of threads. Output: the window [offset, offset + limit) of the order, in the pipeline's
// schema.
// Late materialization of a top-N (docs/adr/0016-late-materialization.md): the part pipelines scan
// narrowly (LateScan), so their rows hold NULL placeholders in the late columns and row ids in one
// of them; the top-N keeps and orders those rows; then the late columns of the window's rows are
// read from their parts (one task per part and column, on the executor) and put in place.
struct LateColumns {
  std::shared_ptr<plan::Table> table;
  std::vector<int> slots;   // the late output columns
  std::vector<int> fields;  // the table field of each
  int row_id = -1;          // the slot that carries the row ids through the pipeline
  // The table part of each part number (the parts the pipeline reads, in order).
  std::shared_ptr<const std::vector<int64_t>> parts;
  std::shared_ptr<arrow::Schema> narrow_schema;  // of the narrow pipeline's rows
};

// What a top-N needs to skip a part while it runs (exec::PartMayBeat): the statistics of its first
// sort key. Absent -- and then no part is ever skipped -- unless that key is a column of the scan
// the part pipelines read, which the physical planner decides (LeadingKeyField).
struct TopNPruning {
  std::shared_ptr<plan::Table> table;
  int field = -1;  // the table field of the first sort key
  // The table part of each part number (the parts the pipeline reads, in order).
  std::shared_ptr<const std::vector<int64_t>> parts;
};

class PartTopNOperator final : public PartSink {
 public:
  PartTopNOperator(PartPipeline pipeline, int64_t num_parts, std::shared_ptr<arrow::Schema> schema,
                   std::vector<plan::SortKey> keys, int64_t limit, int64_t offset,
                   std::optional<LateColumns> late = std::nullopt,
                   std::optional<TopNPruning> pruning = std::nullopt);
  ~PartTopNOperator() override;

  [[nodiscard]] const std::shared_ptr<arrow::Schema>& output_schema() const override {
    return schema_;
  }
  arrow::Status Open(ExecContext& ctx) override;
  arrow::Result<Batch> Next() override;
  arrow::Status Close() override;

 private:
  // A part's first rows, and the reservation of the buffer's own containers, which lasts until
  // the part is merged (while it waits in the scheduler's window, too).
  struct PartRows {
    PartRows(SortBuffer rows, MemoryBudget* budget) : buffer(std::move(rows)) {
      memory.Reset(budget);
    }
    SortBuffer buffer;
    MemoryReservation memory;
  };
  using PartBuffer = std::shared_ptr<PartRows>;

  // The value a part has to beat on the first sort key, as the merged rows tighten it: read by the
  // part tasks before they scan, written by Next() after every merge. Shared with the tasks, which
  // outlive a Close() that races with them.
  struct Bound {
    mutable std::mutex mutex;
    std::optional<Int128> value;
  };

  std::shared_ptr<const PartPipeline> pipeline_;
  int64_t num_parts_;
  std::shared_ptr<arrow::Schema> schema_;
  std::vector<plan::SortKey> keys_;
  int64_t limit_;
  int64_t offset_;
  arrow::MemoryPool* pool_ = arrow::default_memory_pool();
  int64_t batch_size_ = 1;
  std::optional<LateColumns> late_;
  std::shared_ptr<plan::ScanContext> scans_;
  std::optional<TopNPruning> pruning_;
  std::shared_ptr<Bound> bound_;  // nullptr without pruning_
  arrow::internal::Executor* executor_ = nullptr;
  std::unique_ptr<SortBuffer> merged_;  // the parts' first rows, until emitted
  MemoryReservation memory_;            // merged_'s own containers
  bool sorted_ = false;
  int64_t next_ = 0;  // the next sorted row to emit
  int64_t end_ = 0;   // one past the last
  // With late_: the window's rows with their late columns, emitted from next_ - offset on.
  std::shared_ptr<arrow::RecordBatch> window_;
  int64_t window_start_ = 0;
  std::unique_ptr<PartScheduler<PartBuffer>> scheduler_;

  // The window's narrow rows with their late columns read from their parts.
  arrow::Result<std::shared_ptr<arrow::RecordBatch>> Fetch(const arrow::RecordBatch& window,
                                                           const LateColumns& late);
};

}  // namespace antb1::exec
