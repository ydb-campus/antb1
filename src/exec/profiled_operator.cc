#include "profiled_operator.h"

#include <atomic>
#include <chrono>

#include <arrow/result.h>
#include <arrow/status.h>

#include "antb1/exec/operator.h"
#include "antb1/exec/profile.h"

namespace antb1::exec {
namespace {

using Clock = std::chrono::steady_clock;

}  // namespace

arrow::Status ProfiledOperator::Open(ExecContext& ctx) {
  const CpuScope cpu(node_);
  const auto start = Clock::now();
  arrow::Status status = input_->Open(ctx);
  node_->AddTime(Clock::now() - start);
  node_->AddInstance();
  exhausted_ = false;
  if (!status.ok() && node_->choices() != nullptr) {
    TraceChoice(node_, "runtime", "operator_failure", plan::TraceOutcome::kFailed, "open",
                {{"status", static_cast<int>(status.code())}, {"oom", status.IsOutOfMemory()}});
    node_->choices()->failed.fetch_add(1, std::memory_order_relaxed);
  }
  return status;
}

arrow::Result<Batch> ProfiledOperator::Next() {
  const CpuScope cpu(node_);
  const auto start = Clock::now();
  arrow::Result<Batch> batch = input_->Next();
  node_->AddTime(Clock::now() - start);
  if (batch.ok() && !batch->end()) {
    node_->AddRows(batch->selected_rows());
  } else if (auto* choices = node_->choices()) {
    if (!batch.ok()) {
      TraceChoice(node_, "runtime", "operator_failure", plan::TraceOutcome::kFailed, "next",
                  {{"status", static_cast<int>(batch.status().code())},
                   {"oom", batch.status().IsOutOfMemory()}});
      choices->failed.fetch_add(1, std::memory_order_relaxed);
    } else if (!exhausted_) {
      exhausted_ = true;
      choices->exhausted.fetch_add(1, std::memory_order_relaxed);
    }
  }
  return batch;
}

arrow::Status ProfiledOperator::Close() {
  const CpuScope cpu(node_);
  const auto start = Clock::now();
  arrow::Status status = input_->Close();
  if (!status.ok() && node_->choices() != nullptr) {
    TraceChoice(node_, "runtime", "operator_failure", plan::TraceOutcome::kFailed, "close",
                {{"status", static_cast<int>(status.code())}, {"oom", status.IsOutOfMemory()}});
    node_->choices()->failed.fetch_add(1, std::memory_order_relaxed);
  }
  node_->AddTime(Clock::now() - start);
  return status;
}

}  // namespace antb1::exec
