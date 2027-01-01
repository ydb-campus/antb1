#pragma once

#include <algorithm>
#include <atomic>
#include <concepts>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <string_view>
#include <unordered_map>
#include <utility>

#include <arrow/result.h>
#include <arrow/status.h>
#include <arrow/util/future.h>
#include <arrow/util/thread_pool.h>

#include "antb1/exec/memory_budget.h"
#include "antb1/exec/operator.h"
#include "antb1/exec/profile.h"

#include "submit_status.h"

namespace antb1::exec {

// Runs a task for every part 0 .. num_parts - 1 of a table and hands the results back strictly in
// part order (docs/adr/0013-parallel-execution.md). With an executor, parts run ahead of the
// consumer, at most `window` of them submitted or finished but not yet taken; without one, each
// part runs on the calling thread when Next() reaches it. Either way the results, and so anything
// combined from them in order, do not depend on the number of threads.
//
// Memory: the window adapts to a budget (MemoryBudget::under_pressure): every part the consumer
// takes under pressure halves it, every part taken without pressure widens it by one, up to
// `window`; under pressure no new part is submitted while another is in flight. A part that runs
// out of memory while parts run in parallel does not fail the query yet: the parts ahead of it are
// stopped and dropped (freeing their memory; they run again when reached), the window becomes 1,
// and the part runs again alone on the calling thread. Only the schedule changes, never the
// results: a part computes the same result whenever it runs.
//
// Errors: Next() returns the first failed part in part order, when it reaches it, and stops the
// parts after it. A part the consumer never reaches (it stopped early) never reports its error. A
// part that cannot be submitted to the executor (Submit fails, or std::bad_alloc: OutOfMemory)
// started nothing; the Next() call that tries to submit it (each call fills the window before it
// waits for its part, and refills it after) returns that failure instead of its part's result,
// whatever the parts in flight before it would have returned, and stops the scheduler. Any other
// exception of the executor's Submit propagates out of Next() unchanged: the scheduler is not
// stopped, and when it came from the refill, the result just taken is dropped, so only Stop() or
// destruction may follow; the parts started before it are still waited for.
//
// A task sees `stop` become true once the scheduler is stopped (the consumer is done or failed);
// it should check it between batches and may then return any status, which is dropped. Stop() and
// the destructor wait for every running task, so tasks may use what the scheduler's owner owns.
template <class T>
class PartScheduler {
 public:
  using Task = std::function<arrow::Result<T>(int64_t part, const std::atomic<bool>& stop,
                                              PartReads& reads)>;

  PartScheduler(int64_t num_parts, Task task, arrow::internal::Executor* executor, int64_t window,
                const MemoryBudget* budget = nullptr, PartReads* parent_reads = nullptr)
      : shared_(std::make_shared<Shared>(std::move(task))),
        num_parts_(num_parts),
        executor_(executor),
        max_window_(window < 1 ? 1 : window),
        window_(max_window_),
        budget_(budget),
        parent_reads_(parent_reads) {}

  // Tasks without a scan pipeline have no reads to record.
  template <class F>
    requires std::invocable<const F&, int64_t, const std::atomic<bool>&>
  PartScheduler(int64_t num_parts, F task, arrow::internal::Executor* executor, int64_t window,
                const MemoryBudget* budget = nullptr)
      : PartScheduler(
            num_parts,
            [run = std::move(task)](int64_t part, const std::atomic<bool>& stop,
                                    PartReads& /*reads*/) { return run(part, stop); },
            executor, window, budget) {}

  PartScheduler(const PartScheduler&) = delete;
  PartScheduler& operator=(const PartScheduler&) = delete;
  PartScheduler(PartScheduler&&) = delete;
  PartScheduler& operator=(PartScheduler&&) = delete;
  ~PartScheduler() { Stop(); }

  // Whether every part's result has been taken (or the scheduler was stopped).
  [[nodiscard]] bool done() const { return stopped_ || next_result_ >= num_parts_; }

  void set_profile(ProfileNode* profile) { profile_ = profile; }

  // The result of the next part in order. Invalid once done().
  arrow::Result<T> Next() { return Next(max_window_); }

  // The consumer may cap both submissions for this call. A smaller cap lets previously submitted
  // parts drain in order; a larger one is still subject to the scheduler's memory window.
  // A consumer that may reject even a successful task can stage its reads separately.
  arrow::Result<T> Next(int64_t scan_cap, PartReads* staged = nullptr) {
    if (done()) {
      return arrow::Status::Invalid("part scheduler: no parts left");
    }
    scan_cap = std::max<int64_t>(1, scan_cap);
    auto result = Take(scan_cap);
    ++next_result_;
    if (!result.ok()) {
      Stop();
      return std::move(result).status();
    }
    if (executor_ != nullptr) {
      const auto before = window_;
      const bool pressure = budget_ != nullptr && budget_->under_pressure();
      if (pressure) {
        window_ = std::max<int64_t>(1, std::min(window_, scan_cap) / 2);
      } else if (window_ < max_window_) {
        ++window_;
      }
      if (profile_ != nullptr && profile_->choices() != nullptr) {
        const std::string_view change = before < window_ ? "recovery" : "steady";
        TraceChoice(profile_, "runtime", "task_window", plan::TraceOutcome::kApplied,
                    pressure ? "pressure" : change,
                    {{"before", before},
                     {"window", window_},
                     {"maximum", max_window_},
                     {"scan_cap", scan_cap},
                     {"effective", std::min(window_, scan_cap)},
                     {"pending", in_flight_.size()}});
      }
      if (arrow::Status submitted = Submit(scan_cap); !submitted.ok()) {  // keep the window full
        Stop();
        return submitted;
      }
    }
    // A failed refill also drops the result we just took.
    result->reads.Commit(staged != nullptr ? staged : parent_reads_);
    return std::move(result->value);
  }

  // Drain only the tasks already submitted. After the last one the consumer can use a
  // different task size for the unsubmitted suffix.
  void StopSubmitting() { num_parts_ = std::max(next_submit_, next_result_); }

  // Let the consumer retry with smaller tasks instead of retrying the same task alone.
  void set_retry_alone(bool retry_alone) { retry_alone_ = retry_alone; }

  // The memory-adaptive window, before the consumer's cap for its next call.
  [[nodiscard]] int64_t window() const { return window_; }

  // Called before a part that ran out of memory runs again alone, once the parts ahead are
  // dropped: the consumer frees what it can (e.g. waits for its merges), so that the part gets the
  // memory it would have had.
  void set_before_retry(std::function<void()> before_retry) {
    before_retry_ = std::move(before_retry);
  }

  // No more parts: running tasks see `stop`, and are waited for; their results are released here.
  void Stop() {
    stopped_ = true;
    shared_->stop = true;
    Drop();
  }

 private:
  struct Slot {
    T value;
    PartReads reads;
  };

  struct Shared {
    explicit Shared(Task t) : task(std::move(t)) {}
    // The task of `part`; running out of memory outside the budget (std::bad_alloc) is an
    // OutOfMemory status, never an exception on an executor thread.
    arrow::Result<Slot> Run(int64_t part) {
      try {
        PartReads reads;
        ARROW_ASSIGN_OR_RAISE(auto result, task(part, stop, reads));
        return Slot{.value = std::move(result), .reads = std::move(reads)};
      } catch (const std::bad_alloc&) {
        return arrow::Status::OutOfMemory("out of memory while reading part ", part);
      }
    }
    // Runs part `part` on an executor thread and leaves its result in a slot, so that the
    // executor's copy of the task's future holds no result: the scheduler's thread takes the
    // result (Take) or releases it (Drop), never an executor thread after the future completes.
    void RunIntoSlot(int64_t part) {
      auto result = Run(part);
      const std::scoped_lock lock(mutex);
      slots.insert_or_assign(part, std::move(result));
    }
    arrow::Result<Slot> TakeSlot(int64_t part) {
      const std::scoped_lock lock(mutex);
      auto it = slots.find(part);
      if (it == slots.end()) {
        return arrow::Status::Invalid("part scheduler: no result for part ", part);
      }
      auto result = std::move(it->second);
      slots.erase(it);
      return result;
    }
    void ClearSlots() {
      decltype(slots) dropped;
      {
        const std::scoped_lock lock(mutex);
        dropped.swap(slots);
      }
    }

    Task task;
    std::atomic<bool> stop = false;
    std::mutex mutex;
    std::unordered_map<int64_t, arrow::Result<Slot>> slots;  // finished parts not yet taken
  };

  // The result of part next_result_.
  arrow::Result<Slot> Take(int64_t scan_cap) {
    if (executor_ == nullptr) {
      return shared_->Run(next_result_);
    }
    ARROW_RETURN_NOT_OK(Submit(scan_cap));  // at least this part
    const arrow::Future<> future = std::move(in_flight_.front());
    in_flight_.pop_front();
    ARROW_RETURN_NOT_OK(future.status());
    auto result = shared_->TakeSlot(next_result_);
    if (result.ok() || !retry_alone_ || !result.status().IsOutOfMemory()) {
      return result;
    }
    TraceChoice(profile_, "runtime", "retry_task", plan::TraceOutcome::kApplied, "alone",
                {{"task", next_result_},
                 {"discarded", in_flight_.size()},
                 {"before", window_},
                 {"window", 1},
                 {"scan_cap", scan_cap}});
    // Out of memory in parallel: drop the parts ahead (their memory with them; they run again
    // when reached) and run this part alone.
    shared_->stop = true;
    Drop();
    shared_->stop = false;  // no task runs any more
    next_submit_ = next_result_ + 1;
    window_ = 1;
    if (budget_ != nullptr) {
      budget_->RecordPartRetry();
    }
    if (before_retry_) {
      before_retry_();
    }
    return shared_->Run(next_result_);
  }

  // Waits for the parts in flight and releases their results on this thread.
  void Drop() {
    for (const arrow::Future<>& future : in_flight_) {
      future.Wait();
    }
    in_flight_.clear();
    shared_->ClearSlots();
  }

  // Submits parts until the window is full. A part's slot in in_flight_ is made before its task is
  // submitted, so that a task never runs without being tracked, and is given back if the task
  // could not be submitted (it started nothing): in_flight_ holds only the futures of submitted
  // tasks, which Drop() waits for. A failed Submit's status is returned, std::bad_alloc is
  // OutOfMemory, and any other exception goes on.
  arrow::Status Submit(int64_t scan_cap) {
    const int64_t limit = std::min(window_, scan_cap);
    while (!stopped_ && next_submit_ < num_parts_ && std::cmp_less(in_flight_.size(), limit)) {
      if (!in_flight_.empty() && budget_ != nullptr && budget_->under_pressure()) {
        break;
      }
      const int64_t part = next_submit_;
      bool reserved = false;
      try {
        in_flight_.emplace_back();  // an invalid future until the task is submitted
        reserved = true;
        // The task holds the shared state, so it outlives the scheduler if it has to.
        arrow::Result<arrow::Future<>> future =
            executor_->Submit([shared = shared_, part, node = CpuScope::Current()] {
              const CpuScope cpu(node);
              shared->RunIntoSlot(part);
              return arrow::Status::OK();
            });
        if (!future.ok()) {
          in_flight_.pop_back();
          return SubmitStatus(std::move(future).status());
        }
        in_flight_.back() = *std::move(future);  // a move: nothing allocated, nothing thrown
      } catch (const std::bad_alloc&) {
        if (reserved) {
          in_flight_.pop_back();
        }
        return arrow::Status::OutOfMemory("out of memory while submitting part ", part);
      } catch (...) {
        if (reserved) {
          in_flight_.pop_back();  // no task completes its future: Drop() must not wait for it
        }
        throw;
      }
      ++next_submit_;
    }
    return arrow::Status::OK();
  }

  std::shared_ptr<Shared> shared_;
  int64_t num_parts_;
  arrow::internal::Executor* executor_;
  ProfileNode* profile_ = nullptr;
  int64_t max_window_;
  int64_t window_;  // max_window_ halved under pressure, widened again without
  const MemoryBudget* budget_;
  PartReads* parent_reads_;  // consumer thread only, never captured in Shared
  int64_t next_submit_ = 0;  // with an executor: the next part to submit
  int64_t next_result_ = 0;  // the next part whose result Next() returns
  bool stopped_ = false;
  bool retry_alone_ = true;
  std::function<void()> before_retry_;
  // With an executor: parts next_result_ .. next_submit_ - 1, submitted and not yet taken.
  std::deque<arrow::Future<>> in_flight_;
};

}  // namespace antb1::exec
