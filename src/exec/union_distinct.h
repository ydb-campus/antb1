#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include <arrow/compute/exec.h>
#include <arrow/stl_allocator.h>

#include "antb1/exec/operator.h"

#include "key_table.h"

namespace antb1::exec {

// Serial set operators share a table of normalized keys. The original rows stay with the
// caller: the positions of newly encountered keys refer to the original input order.
arrow::Result<KeyIds> ConsumeDistinctKeys(const arrow::RecordBatch& rows,
                                          std::unique_ptr<KeyTable>& table,
                                          arrow::compute::ExecContext& kernels,
                                          MemoryBudget* budget, ProfileNode* profile = nullptr);
arrow::Result<std::shared_ptr<arrow::UInt32Array>> FirstDistinctRows(const KeyIds& ids,
                                                                     arrow::MemoryPool* pool);

// A blocking pure UNION, INTERSECT or EXCEPT DISTINCT. Hash partitions have a single writer. The
// output batches retain first occurrences and also hold the rows used for exact comparisons.
class DistinctSet {
 public:
  enum class Kind : std::uint8_t { kUnion, kIntersect, kExcept };
  explicit DistinctSet(const ExecContext& ctx, Kind kind, ProfileNode* profile);
  ~DistinctSet();
  DistinctSet(const DistinctSet&) = delete;
  DistinctSet& operator=(const DistinctSet&) = delete;

  arrow::Status Append(const std::shared_ptr<arrow::RecordBatch>& rows);
  // Complete earlier input work before the next input opens.
  arrow::Status EndInput();
  // For EXCEPT, a caller that only needs the count can skip gathering the retained rows.
  arrow::Status Finish(int64_t* difference_count = nullptr);
  Batch Next();

 private:
  class Index;
  struct Piece;
  arrow::internal::Executor* ExecutorFor(int64_t rows) const;
  std::size_t Lane(std::uint64_t hash) const;
  arrow::Status Flush();
  arrow::Status SeedLanes();
  arrow::Status ConsumeSerial(const std::shared_ptr<arrow::RecordBatch>& rows);
  arrow::Status Route(Piece& piece);
  arrow::Status ProcessLane(std::size_t lane);
  arrow::Status Compact(Piece& piece) const;
  arrow::Status FinishMembership();

  ExecContext ctx_;
  Kind kind_;
  ProfileNode* profile_;
  arrow::compute::ExecContext kernels_;
  std::unique_ptr<KeyTable> serial_;
  std::vector<Index> lanes_;
  std::vector<Piece> pending_;
  std::vector<std::shared_ptr<arrow::RecordBatch>,
              arrow::stl::allocator<std::shared_ptr<arrow::RecordBatch>>>
      output_;
  std::size_t next_ = 0;
  std::uint32_t input_ = 0;
  bool no_matches_ = false;
  bool reported_lane_refusal_ = false;
  int64_t parallel_windows_ = 0;
  int64_t pending_rows_ = 0;
  int64_t groups_ = 0;
};

}  // namespace antb1::exec
