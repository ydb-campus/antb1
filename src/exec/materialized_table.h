#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <arrow/record_batch.h>
#include <arrow/result.h>
#include <arrow/status.h>
#include <arrow/type.h>

#include "antb1/exec/memory_budget.h"
#include "antb1/plan/shared_sub_plans.h"
#include "antb1/plan/table.h"

#include "rank_neighbors.h"

// A table whose rows are held in memory: a sub-plan computed once and read by several consumers
// (docs/adr/0030-shared-sub-plans.md, E2).

namespace antb1::exec {

class ProfileNode;

// Made empty, filled once, then read. The planner makes it and rewrites each consumer to a scan of
// it; the operator that owns it fills it before the consumers run and releases it with the query.
//
// The planner reads num_parts() before the table holds any rows. Parallel readers use a fixed
// number of slots, each an ordered range of batches assigned once the snapshot is complete.
class MaterializedTable final : public plan::Table {
 public:
  // The planner estimates fixed-width storage. Enforce the cap on actual batches as they arrive.
  static constexpr int64_t kMaxBytes = plan::kMaxSharedResultBytes;

  explicit MaterializedTable(std::shared_ptr<arrow::Schema> schema,
                             std::optional<std::vector<int>> parallel_decimal_columns = {})
      : schema_(std::move(schema)),
        parallel_decimal_columns_(std::move(parallel_decimal_columns)) {}

  // The profile of the operator tree that fills this table. Scans of the table point at it.
  void set_shared_profile(ProfileNode* node) { shared_profile_ = node; }
  [[nodiscard]] ProfileNode* shared_profile() const { return shared_profile_; }
  // 1-based index among the shared results of one plan. 0 until the planner assigns it.
  // EXPLAIN prints it so every consumer of this result can be matched to the others.
  void set_shared_id(std::size_t id) { shared_id_ = id; }
  [[nodiscard]] std::size_t shared_id() const { return shared_id_; }

  // Charges what it holds to `budget` from now on (nullptr: no budget).
  void Reset(MemoryBudget* budget, arrow::MemoryPool* pool = arrow::default_memory_pool());
  // A parallel reader can fail its exact-merge proof even when the batch fits.
  enum class AppendResult { kAppended, kRetentionLimit, kDecimalBound };
  [[nodiscard]] arrow::Result<AppendResult> TryAppend(std::shared_ptr<arrow::RecordBatch> batch,
                                                      int64_t max_bytes = kMaxBytes);
  [[nodiscard]] int64_t retained_bytes() const;
  // Says the rows are all here. Until this, a scan is an error rather than an empty answer, and
  // exact_row_count() is unknown rather than zero.
  void Finish();
  // Gives the rows and the bytes back.
  void Release();
  void set_rank_keys(RankNeighborKeys keys) { rank_keys_ = std::move(keys); }
  [[nodiscard]] const std::optional<RankNeighborKeys>& rank_keys() const { return rank_keys_; }
  void EnableRankNeighbors() { rank_neighbors_enabled_ = true; }
  [[nodiscard]] RankNeighborLayout* rank_layout();
  [[nodiscard]] bool RankLayoutReady() const;

  const std::shared_ptr<arrow::Schema>& schema() const override { return schema_; }
  std::optional<int64_t> exact_row_count() const override;
  int64_t num_parts() const override { return parallel_decimal_columns_ ? 16 : 1; }
  std::optional<int64_t> part_rows(int64_t part) const override {
    return num_parts() == 1 ? plan::Table::part_rows(part) : std::nullopt;
  }
  std::string Describe() const override {
    return shared_id_ == 0 ? std::string("shared") : "shared#" + std::to_string(shared_id_);
  }

 protected:
  arrow::Result<std::unique_ptr<arrow::RecordBatchReader>> DoScan(
      const std::vector<int>& fields, int64_t batch_size, arrow::MemoryPool* pool,
      const std::shared_ptr<plan::ScanContext>& context) const override;
  arrow::Result<std::unique_ptr<arrow::RecordBatchReader>> DoScanPart(
      int64_t part, const std::vector<int>& fields, int64_t batch_size, arrow::MemoryPool* pool,
      const std::shared_ptr<plan::ScanContext>& context) const override;

 private:
  friend class MaterializedGroupPartition;
  friend class MaterializedRankJoin;
  class BatchesReader;
  class RankNeighborReader;
  struct Batches;
  arrow::Result<std::unique_ptr<arrow::RecordBatchReader>> ProjectBatches(
      const std::vector<int>& fields, int64_t batch_size, int key = -1,
      std::shared_ptr<arrow::Scalar> value = nullptr,
      std::optional<int64_t> part = std::nullopt) const;
  arrow::Result<std::unique_ptr<arrow::RecordBatchReader>> ReadRankNeighbors(
      std::shared_ptr<arrow::Schema> schema, std::vector<RankNeighborField> fields,
      int first_distance, int64_t batch_size, arrow::MemoryPool* pool) const;

  std::shared_ptr<arrow::Schema> schema_;
  std::optional<std::vector<int>> parallel_decimal_columns_;
  ProfileNode* shared_profile_ = nullptr;
  std::size_t shared_id_ = 0;
  std::optional<RankNeighborKeys> rank_keys_;
  bool rank_neighbors_enabled_ = false;
  // Guards the batches against the consumer threads: filling happens before any of them starts,
  // but a scan is const and may run on any of them, so the handover needs the lock to be visible.
  mutable std::mutex mutex_;
  std::shared_ptr<Batches> batches_;
  int64_t rows_ = 0;
  bool filled_ = false;
};

// An inner join chain between readers of one shared ranked result.
class MaterializedRankJoin final : public plan::Table {
 public:
  MaterializedRankJoin(std::shared_ptr<MaterializedTable> table,
                       std::shared_ptr<arrow::Schema> schema, std::vector<RankNeighborField> fields)
      : table_(std::move(table)), schema_(std::move(schema)), fields_(std::move(fields)) {}

  const std::shared_ptr<arrow::Schema>& schema() const override { return schema_; }
  std::optional<int64_t> exact_row_count() const override { return std::nullopt; }
  std::string Describe() const override { return "rank-neighbors"; }
  [[nodiscard]] ProfileNode* shared_profile() const { return table_->shared_profile(); }

 protected:
  arrow::Result<std::unique_ptr<arrow::RecordBatchReader>> DoScan(
      const std::vector<int>& fields, int64_t batch_size, arrow::MemoryPool* pool,
      const std::shared_ptr<plan::ScanContext>& context) const override;

 private:
  std::shared_ptr<MaterializedTable> table_;
  std::shared_ptr<arrow::Schema> schema_;
  std::vector<RankNeighborField> fields_;
};

// Each emitted batch of a split aggregate belongs to one reader. Keep its boundaries and
// order, so callers see the same stream that their original grouped aggregate produced.
class MaterializedGroupPartition final : public plan::Table {
 public:
  MaterializedGroupPartition(std::shared_ptr<MaterializedTable> table, int key,
                             std::shared_ptr<arrow::Scalar> value)
      : table_(std::move(table)), key_(key), value_(std::move(value)) {}

  const std::shared_ptr<arrow::Schema>& schema() const override { return table_->schema(); }
  std::optional<int64_t> exact_row_count() const override { return std::nullopt; }
  std::string Describe() const override {
    const std::size_t id = table_->shared_id();
    return id == 0 ? std::string("shared-group-partition")
                   : "shared-group-partition#" + std::to_string(id);
  }
  [[nodiscard]] ProfileNode* shared_profile() const { return table_->shared_profile(); }

 protected:
  arrow::Result<std::unique_ptr<arrow::RecordBatchReader>> DoScan(
      const std::vector<int>& fields, int64_t batch_size, arrow::MemoryPool* /*pool*/,
      const std::shared_ptr<plan::ScanContext>& /*context*/) const override {
    return table_->ProjectBatches(fields, batch_size, key_, value_);
  }

 private:
  std::shared_ptr<MaterializedTable> table_;
  int key_;
  std::shared_ptr<arrow::Scalar> value_;
};

}  // namespace antb1::exec
