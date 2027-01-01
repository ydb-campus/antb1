#include "parallel_compute.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/record_batch.h>
#include <arrow/result.h>
#include <arrow/status.h>
#include <arrow/util/future.h>

#include "antb1/common/int128.h"
#include "antb1/exec/profile.h"

#include "submit_status.h"

namespace antb1::exec {

arrow::Result<ParallelComputeOperator::Output> ParallelComputeOperator::Shared::Compute(
    const Batch& batch, arrow::MemoryPool* pool, bool reduce) const {
  try {
    ARROW_ASSIGN_OR_RAISE(auto computed, ComputeBatch(batch, exprs, schema, pool));
    if (!reduce) {
      return computed;
    }
    ARROW_ASSIGN_OR_RAISE(auto partial, AggregateSet::Make(aggregates, schema->num_fields(), pool));
    ARROW_RETURN_NOT_OK(partial.Consume(computed));
    return partial;
  } catch (const std::bad_alloc&) {
    return arrow::Status::OutOfMemory("out of memory while computing expressions");
  }
}

void ParallelComputeOperator::Shared::ComputeIntoSlot(int64_t id, Batch batch,
                                                      arrow::MemoryPool* pool, bool reduce) {
  auto result = Compute(batch, pool, reduce);
  batch = Batch{};  // the input's reference goes here, not with the task
  const std::scoped_lock lock(mutex);
  slots.insert_or_assign(id, std::move(result));
}

arrow::Result<ParallelComputeOperator::Output> ParallelComputeOperator::Shared::TakeSlot(
    int64_t id) {
  const std::scoped_lock lock(mutex);
  auto it = slots.find(id);
  if (it == slots.end()) {
    return arrow::Status::Invalid("parallel compute: no result for batch ", id);
  }
  auto result = std::move(it->second);
  slots.erase(it);
  return result;
}

ParallelComputeOperator::ParallelComputeOperator(std::unique_ptr<Operator> input,
                                                 std::vector<plan::ExprPtr> exprs,
                                                 std::optional<plan::AggregateCall> average)
    : input_(std::move(input)), shared_(std::make_shared<Shared>()) {
  shared_->schema = ComputedSchema(*input_->output_schema(), exprs);
  shared_->exprs = std::move(exprs);
  if (average) {
    shared_->aggregates.push_back(std::move(*average));
    output_schema_ = AggregateSet::ResultSchema(shared_->aggregates);
  } else {
    output_schema_ = shared_->schema;
  }
}

ParallelComputeOperator::~ParallelComputeOperator() {
  Drop();
  entries_.clear();
}

arrow::Status ParallelComputeOperator::Open(ExecContext& ctx) {
  Drop();
  entries_.clear();
  pool_ = ctx.pool;
  executor_ = ctx.executor;
  budget_ = ctx.budget;
  max_window_ = static_cast<std::size_t>(std::max(ctx.threads, 1));
  window_ = max_window_;
  next_id_ = 0;
  finalized_ = false;
  if (!shared_->aggregates.empty()) {
    // Arithmetic checks each output against its precision p. Even with no
    // cancellation, 10^(38-p) such rows fit in every partial and prefix sum.
    const int width = shared_->exprs.front()->type.width();
    safe_rows_left_ = Int128ToInt64(PowerOfTen(plan::LogicalType::kMaxDecimalWidth - width))
                          .value_or(std::numeric_limits<int64_t>::max());
  }
  input_done_ = false;
  input_error_ = arrow::Status::OK();
  return input_->Open(ctx);
}

arrow::Result<arrow::Future<>> ParallelComputeOperator::Submit(Entry& entry) {
  // The task holds the shared state and a copy of the input's references only until it has run.
  arrow::Result<arrow::Future<>> submitted =
      executor_->Submit([shared = shared_, id = entry.id, batch = entry.input, pool = pool_,
                         reduce = entry.reduce, node = CpuScope::Current()] mutable {
        const CpuScope cpu(node);
        shared->ComputeIntoSlot(id, std::move(batch), pool, reduce);
        return arrow::Status::OK();
      });
  if (!submitted.ok()) {
    return SubmitStatus(std::move(submitted).status());
  }
  arrow::Future<> done = *std::move(submitted);
  entry.done = done;
  ++in_flight_;
  return done;
}

arrow::Status ParallelComputeOperator::Fill() {
  const auto room = [&] {
    if (in_flight_ >= window_) {
      return false;
    }
    return in_flight_ == 0 || budget_ == nullptr || !budget_->under_pressure();
  };
  for (Entry& entry : entries_) {  // batches dropped after an out-of-memory retry, in order
    if (!room()) {
      return arrow::Status::OK();
    }
    if (!entry.done.has_value()) {
      ARROW_RETURN_NOT_OK(Submit(entry).status());
    }
  }
  while (!input_done_ && room()) {
    arrow::Result<Batch> in = input_->Next();
    if (!in.ok()) {
      input_done_ = true;
      input_error_ = in.status();
      break;
    }
    if (in->end()) {
      input_done_ = true;
      break;
    }
    // Charge each input once, including rows a selection may discard. Past this
    // prefix every batch must be consumed in row order, including after retries.
    const bool reduce = safe_rows_left_ > 0 && in->data->num_rows() <= safe_rows_left_;
    safe_rows_left_ = reduce ? safe_rows_left_ - in->data->num_rows() : 0;
    entries_.push_back(
        Entry{.id = next_id_++, .input = *std::move(in), .reduce = reduce, .done = {}});
    ARROW_RETURN_NOT_OK(Submit(entries_.back()).status());
  }
  return arrow::Status::OK();
}

arrow::Result<Batch> ParallelComputeOperator::Next() {
  if (shared_->aggregates.empty()) {
    ARROW_ASSIGN_OR_RAISE(auto output, NextComputed());
    return std::get<Batch>(std::move(output));
  }
  if (finalized_) {
    return Batch{};
  }
  ARROW_ASSIGN_OR_RAISE(
      auto total, AggregateSet::Make(shared_->aggregates, shared_->schema->num_fields(), pool_));
  int64_t partial_batches = 0;
  for (;;) {
    ARROW_ASSIGN_OR_RAISE(auto output, NextComputed());
    if (const auto* partial = std::get_if<AggregateSet>(&output)) {
      ARROW_RETURN_NOT_OK(total.Merge(*partial));
      ++partial_batches;
    } else {
      const auto& batch = std::get<Batch>(output);
      if (batch.end()) {
        break;
      }
      ARROW_RETURN_NOT_OK(total.Consume(batch));
    }
  }
  if (profile() != nullptr) {
    profile()->Add("partial_batches", MetricUnit::kCount, partial_batches);
  }
  finalized_ = true;
  ARROW_ASSIGN_OR_RAISE(auto row, total.Finalize(output_schema_, pool_));
  return Batch{.data = std::move(row)};
}

arrow::Result<ParallelComputeOperator::Output> ParallelComputeOperator::NextComputed() {
  if (executor_ == nullptr) {
    ARROW_ASSIGN_OR_RAISE(Batch in, input_->Next());
    if (in.end()) {
      return in;
    }
    return shared_->Compute(in, pool_, false);
  }
  ARROW_RETURN_NOT_OK(Fill());
  if (entries_.empty()) {
    ARROW_RETURN_NOT_OK(input_error_);
    return Batch{};
  }
  Entry& front = entries_.front();
  arrow::Future<> done;
  if (front.done.has_value()) {
    done = *front.done;
  } else {
    ARROW_ASSIGN_OR_RAISE(done, Submit(front));
  }
  done.Wait();
  --in_flight_;
  front.done.reset();
  auto result = shared_->TakeSlot(front.id);
  const auto before = window_;
  if (!result.ok() && result.status().IsOutOfMemory()) {
    TraceChoice(
        profile(), "runtime", "compute_window", plan::TraceOutcome::kApplied, "retry_batch",
        {{"before", before}, {"window", 1}, {"discarded", in_flight_}, {"batch", front.id}});
    // Out of memory on a worker, maybe next to other batches (taken since, or still in flight):
    // drop those in flight (their memory with them; they are computed again when reached) and
    // compute this one alone here. Only a failure alone fails the query.
    Drop();
    window_ = 1;
    result = shared_->Compute(front.input, pool_, false);
  } else if (budget_ != nullptr && budget_->under_pressure()) {
    window_ = std::max<std::size_t>(1, window_ / 2);
    TraceChoice(profile(), "runtime", "compute_window", plan::TraceOutcome::kApplied, "pressure",
                {{"before", before}, {"window", window_}, {"maximum", max_window_}});
  } else {
    window_ = std::min(max_window_, window_ + 1);
    TraceChoice(profile(), "runtime", "compute_window", plan::TraceOutcome::kApplied,
                before == window_ ? "steady" : "recovery",
                {{"before", before}, {"window", window_}, {"maximum", max_window_}});
  }
  entries_.pop_front();
  return result;
}

arrow::Status ParallelComputeOperator::Close() {
  Drop();
  entries_.clear();
  return input_->Close();
}

void ParallelComputeOperator::Drop() {
  for (Entry& entry : entries_) {
    if (entry.done.has_value()) {
      entry.done->Wait();
      entry.done.reset();
    }
  }
  in_flight_ = 0;
  decltype(shared_->slots) dropped;
  {
    const std::scoped_lock lock(shared_->mutex);
    dropped.swap(shared_->slots);
  }
}

}  // namespace antb1::exec
