// Parallel execution over table parts (docs/adr/0013-parallel-execution.md): the part scheduler
// and the part operators the physical planner builds, on one thread and on a 4-thread pool.

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <latch>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/compute/api.h>
#include <arrow/util/thread_pool.h>
#include <gtest/gtest.h>

#include "antb1/common/narrow.h"
#include "antb1/exec/filter.h"
#include "antb1/exec/group_aggregate.h"
#include "antb1/exec/limit.h"
#include "antb1/exec/memory_budget.h"
#include "antb1/exec/physical_planner.h"
#include "antb1/exec/profile.h"
#include "antb1/exec/scalar_aggregate.h"
#include "antb1/exec/sort.h"
#include "antb1/exec/table_scan.h"
#include "antb1/plan/logical_plan.h"

#include "../group_key_dictionary.h"
#include "../group_table.h"
#include "../part_operators.h"
#include "../part_pruning.h"
#include "../part_scheduler.h"
#include "../set_operation.h"
#include "../union_distinct.h"
#include "../variance.h"
#include "exec_test_util.h"
#include "runtime_choice.h"

namespace antb1::exec {
namespace {

using plan::LogicalType;
using testing::BigInt;
using testing::Column;
using testing::Int64Column;
using testing::Int64s;
using testing::MemoryTable;

constexpr int kThreads = 4;

std::shared_ptr<arrow::internal::ThreadPool> Pool() {
  auto pool = arrow::internal::ThreadPool::Make(kThreads);
  EXPECT_TRUE(pool.ok()) << pool.status().ToString();
  return *pool;
}

// A table whose final checks behave like independent file validations. The counters are inspected
// as soon as Drain returns, before destroying the table or waiting for the executor to go idle.
struct FinalValidationCalls {
  explicit FinalValidationCalls(std::size_t parts) : starts(parts), ends(parts) {}
  std::vector<std::atomic<int>> starts;
  std::vector<std::atomic<int>> ends;
};

class FinalValidationState final : public plan::TableScanState {
 public:
  using Check = std::function<arrow::Status(int64_t, arrow::MemoryPool*)>;

  FinalValidationState(int64_t parts, std::shared_ptr<FinalValidationCalls> calls, Check check)
      : parts_(parts), calls_(std::move(calls)), check_(std::move(check)) {}

  int64_t num_finish_parts() const override { return parts_; }
  arrow::Status FinishPart(int64_t part, arrow::MemoryPool* pool) override {
    const auto at = Narrow<std::size_t>(part);
    ++calls_->starts.at(at);
    const arrow::Status status = check_(part, pool);
    ++calls_->ends.at(at);
    return status;
  }

 private:
  int64_t parts_;
  std::shared_ptr<FinalValidationCalls> calls_;
  Check check_;
};

class FinalValidationTable final : public plan::Table {
 public:
  explicit FinalValidationTable(std::shared_ptr<plan::TableScanState> state)
      : state_(std::move(state)) {}

  const std::shared_ptr<arrow::Schema>& schema() const override { return rows_.schema(); }
  std::optional<int64_t> exact_row_count() const override { return rows_.exact_row_count(); }
  std::string Describe() const override { return "final validation probe"; }
  std::shared_ptr<plan::TableScanState> MakeScanState() const override { return state_; }

 protected:
  arrow::Result<std::unique_ptr<arrow::RecordBatchReader>> DoScan(
      const std::vector<int>& fields, int64_t batch_size, arrow::MemoryPool* pool,
      const std::shared_ptr<plan::ScanContext>& context) const override {
    ARROW_ASSIGN_OR_RAISE(const auto state, context->Get(*this));
    static_cast<void>(state);
    return rows_.Scan(fields, batch_size, pool);
  }

 private:
  std::shared_ptr<plan::TableScanState> state_;
  MemoryTable rows_{arrow::schema({arrow::field("x", arrow::int64())}), {}};
};

TEST(ScanFinishTest, UsesQueryWorkersAndCompletesBeforeDrainReturns) {
  const auto pool = Pool();
  for (arrow::internal::Executor* executor :
       {static_cast<arrow::internal::Executor*>(nullptr),
        static_cast<arrow::internal::Executor*>(pool.get())}) {
    for (const int64_t parts : {1, 11, 257}) {
      SCOPED_TRACE(parts);
      const auto calls = std::make_shared<FinalValidationCalls>(Narrow<std::size_t>(parts));
      std::atomic<int> on_worker = 0;
      std::atomic<int> on_caller = 0;
      const auto state = std::make_shared<FinalValidationState>(
          parts, calls, [&](int64_t /*part*/, arrow::MemoryPool* memory) {
            if (pool->OwnsThisThread()) {
              ++on_worker;
            } else {
              ++on_caller;
            }
            // A final validation allocates from the query's pool and releases the buffer before
            // publishing its result. None of these buffers may survive Drain.
            const auto buffer = arrow::AllocateBuffer(4096, memory);
            return buffer.status();
          });
      const auto table = std::make_shared<FinalValidationTable>(state);
      TableScanOperator scan(table, {0});
      MemoryBudget memory(std::nullopt);
      const ExecContext ctx{.pool = &memory,
                            .executor = executor,
                            .threads = executor == nullptr ? 1 : kThreads,
                            .budget = &memory};
      const auto result = Drain(scan, ctx);
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      for (std::size_t part = 0; part < calls->starts.size(); ++part) {
        EXPECT_EQ(calls->starts[part].load(), 1) << part;
        EXPECT_EQ(calls->ends[part].load(), 1) << part;
      }
      const bool parallel = executor != nullptr && parts > 1;
      EXPECT_EQ(on_worker.load(), parallel ? parts : 0);
      EXPECT_EQ(on_caller.load(), parallel ? 0 : parts);
      EXPECT_EQ(memory.bytes_allocated(), 0);
    }
  }
}

TEST(ScanFinishTest, FirstFailureInPartOrderWaitsForOtherStartedChecks) {
  const auto pool = Pool();
  for (arrow::internal::Executor* executor :
       {static_cast<arrow::internal::Executor*>(nullptr),
        static_cast<arrow::internal::Executor*>(pool.get())}) {
    const auto calls = std::make_shared<FinalValidationCalls>(11);
    const auto state = std::make_shared<FinalValidationState>(
        11, calls, [](int64_t part, arrow::MemoryPool* memory) -> arrow::Status {
          ARROW_ASSIGN_OR_RAISE(const auto buffer, arrow::AllocateBuffer(4096, memory));
          std::memset(buffer->mutable_data(), 1, Narrow<std::size_t>(buffer->size()));
          if (part == 1 || part == 3) {
            return arrow::Status::IOError("changed file ", part);
          }
          return arrow::Status::OK();
        });
    const auto table = std::make_shared<FinalValidationTable>(state);
    TableScanOperator scan(table, {0});
    MemoryBudget memory(std::nullopt);
    const ExecContext ctx{.pool = &memory,
                          .executor = executor,
                          .threads = executor == nullptr ? 1 : kThreads,
                          .budget = &memory};
    const auto failed = Drain(scan, ctx);
    EXPECT_TRUE(failed.status().IsIOError());
    EXPECT_EQ(failed.status().message(), "changed file 1");
    EXPECT_EQ(calls->starts[1].load(), 1);
    for (std::size_t part = 0; part < calls->starts.size(); ++part) {
      EXPECT_EQ(calls->starts[part].load(), calls->ends[part].load()) << part << " still runs";
    }
    EXPECT_EQ(memory.bytes_allocated(), 0);
  }
}

TEST(ScanFinishTest, WorkerOutOfMemoryRetriesAloneOnTheCaller) {
  const auto pool = Pool();
  for (const int64_t parts : {7, 37}) {
    SCOPED_TRACE(parts);
    const auto calls = std::make_shared<FinalValidationCalls>(Narrow<std::size_t>(parts));
    std::atomic<int> active_workers = 0;
    std::vector<int> caller_checks(Narrow<std::size_t>(parts));
    const auto state = std::make_shared<FinalValidationState>(
        parts, calls, [&](int64_t part, arrow::MemoryPool* memory) {
          const bool worker = pool->OwnsThisThread();
          if (worker) {
            ++active_workers;
          } else {
            EXPECT_EQ(active_workers.load(), 0) << "the retry must have the budget to itself";
          }
          const auto buffer = arrow::AllocateBuffer(4096, memory);
          if (worker) {
            --active_workers;
          } else if (buffer.ok()) {
            ++caller_checks[Narrow<std::size_t>(part)];
          }
          return buffer.status();
        });
    const auto table = std::make_shared<FinalValidationTable>(state);
    TableScanOperator scan(table, {0});
    MemoryBudget memory(std::nullopt);
    testing::WorkerFailingPool failing(&memory);
    const ExecContext ctx{
        .pool = &failing, .executor = pool.get(), .threads = kThreads, .budget = &memory};
    const auto result = Drain(scan, ctx);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_GT(failing.failures(), 0);
    EXPECT_EQ(active_workers.load(), 0);
    for (std::size_t part = 0; part < calls->starts.size(); ++part) {
      EXPECT_EQ(caller_checks[part], 1) << part;
      EXPECT_EQ(calls->starts[part].load(), calls->ends[part].load()) << part << " still runs";
    }
    EXPECT_EQ(memory.bytes_allocated(), 0);
  }
}

TEST(ScanFinishTest, WorkerOutOfMemoryAfterSuccessfulChecksReplaysTheBatch) {
  const auto pool = Pool();
  constexpr int64_t kParts = 257;
  const auto calls = std::make_shared<FinalValidationCalls>(Narrow<std::size_t>(kParts));
  std::vector<std::atomic<int>> successes(Narrow<std::size_t>(kParts));
  std::vector<int> caller_checks(Narrow<std::size_t>(kParts));
  std::atomic<int> active_workers = 0;
  std::atomic<int> worker_failures = 0;
  const auto state = std::make_shared<FinalValidationState>(
      kParts, calls, [&](int64_t part, arrow::MemoryPool* memory) {
        const bool worker = pool->OwnsThisThread();
        if (worker) {
          ++active_workers;
        } else {
          EXPECT_EQ(active_workers.load(), 0) << "no worker may retain the retry's budget";
        }
        arrow::Status status;
        {
          const auto buffer = arrow::AllocateBuffer(4096, memory);
          status = buffer.status();
          if (status.ok()) {
            std::memset((*buffer)->mutable_data(), 1, Narrow<std::size_t>((*buffer)->size()));
            // Part 0 has already succeeded in this batch. A failed later allocation must cause
            // the whole batch to run again safely, with no lost final checks.
            if (worker && part == 1) {
              ++worker_failures;
              status = arrow::Status::OutOfMemory("later footer allocation");
            } else {
              ++successes[Narrow<std::size_t>(part)];
              if (!worker) {
                ++caller_checks[Narrow<std::size_t>(part)];
              }
            }
          }
        }
        if (worker) {
          --active_workers;
        }
        return status;
      });
  const auto table = std::make_shared<FinalValidationTable>(state);
  TableScanOperator scan(table, {0});
  MemoryBudget memory(std::nullopt);
  const ExecContext ctx{
      .pool = &memory, .executor = pool.get(), .threads = kThreads, .budget = &memory};
  const auto result = Drain(scan, ctx);
  ASSERT_TRUE(result.ok()) << result.status().ToString();
  EXPECT_EQ(worker_failures.load(), 1);
  EXPECT_EQ(successes[0].load(), 2) << "the successful prefix must be safe to check again";
  EXPECT_EQ(caller_checks[0], 1);
  EXPECT_EQ(caller_checks[1], 1);
  EXPECT_EQ(active_workers.load(), 0);
  for (std::size_t part = 0; part < calls->starts.size(); ++part) {
    EXPECT_GE(successes[part].load(), 1) << part;
    EXPECT_EQ(calls->starts[part].load(), calls->ends[part].load()) << part << " still runs";
  }
  EXPECT_EQ(memory.bytes_allocated(), 0);
}

// ---- PartScheduler ----

TEST(PartSchedulerTest, JournalRetainsEachUnpublishedFlagOnce) {
  const auto flag = std::make_shared<std::atomic<bool>>(false);
  PartReads parent;
  PartReads reads;
  reads.Add(nullptr);
  reads.Add(flag);
  reads.Add(flag);
  EXPECT_EQ(flag.use_count(), 2);
  EXPECT_FALSE(flag->load());
  reads.Commit(&parent);
  EXPECT_FALSE(flag->load());
  reads.Add(flag);
  reads.Commit(&parent);
  EXPECT_EQ(flag.use_count(), 2);
  parent.Commit();
  EXPECT_TRUE(flag->load());
  reads.Add(flag);
  EXPECT_EQ(flag.use_count(), 1);
}

TEST(PartSchedulerTest, OnlyOpenedUnprunedScansEnterTheTaskJournal) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto batch = arrow::RecordBatch::Make(schema, 1, {Int64s({1})});
  const auto table =
      std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch, batch}, true);
  const auto flag = std::make_shared<std::atomic<bool>>(false);
  const PartPipeline pipeline = [&](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
    TableScanOperator::KeyScan key{
        .filter = nullptr, .part_has_no_key = part == 0, .probe_setting_read = flag};
    return std::make_unique<TableScanOperator>(table, std::vector<int>{0}, part, std::nullopt,
                                               std::vector<plan::Predicate>{}, std::move(key));
  };
  ASSERT_TRUE(pipeline(1).ok());  // schema sample
  EXPECT_FALSE(flag->load());
  const auto task = [&](int64_t part, const std::atomic<bool>& stop,
                        PartReads& reads) -> arrow::Result<int64_t> {
    ARROW_RETURN_NOT_OK(RunPart(pipeline, part, {}, stop, reads,
                                [](const Batch&) -> arrow::Result<bool> { return true; }));
    EXPECT_FALSE(flag->load());  // even a successful scan still waits for acceptance
    return part;
  };
  PartScheduler<int64_t> scheduler(2, task, nullptr, 1);
  ASSERT_TRUE(scheduler.Next().ok());
  EXPECT_FALSE(flag->load());
  ASSERT_TRUE(scheduler.Next().ok());
  EXPECT_TRUE(flag->load());
}

TEST(PartSchedulerTest, ResultsComeInPartOrder) {
  const auto pool = Pool();
  // Simulate a part consumer doing one unit of work on either side of a nested scan.
  static thread_local int64_t ticks = 0;
  for (arrow::internal::Executor* executor :
       {static_cast<arrow::internal::Executor*>(nullptr),
        static_cast<arrow::internal::Executor*>(pool.get())}) {
    ProfileNode consumer;
    consumer.set_cpu_clock([] noexcept -> std::optional<int64_t> { return ticks; });
    auto* scan = consumer.Child(0);
    PartScheduler<int64_t> scheduler(
        20,
        [scan](int64_t part, const std::atomic<bool>&) -> arrow::Result<int64_t> {
          ++ticks;
          {
            const CpuScope reading(scan);
            ticks += 5;
          }
          ++ticks;
          return part * 10;
        },
        executor, 3);
    for (int64_t part = 0; part < 20; ++part) {
      const CpuScope cpu(&consumer);
      ASSERT_FALSE(scheduler.done());
      auto result = scheduler.Next();
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      EXPECT_EQ(*result, part * 10);
    }
    EXPECT_TRUE(scheduler.done());
    EXPECT_TRUE(scheduler.Next().status().IsInvalid());
    EXPECT_EQ(consumer.self_cpu_time(), std::chrono::nanoseconds(40));
    EXPECT_EQ(scan->self_cpu_time(), std::chrono::nanoseconds(100));
  }
}

// Parts start only within the window ahead of the consumer: at most `window` parts are submitted
// beyond the ones taken. Without an executor, a part runs only when Next() reaches it.
TEST(PartSchedulerTest, PartsStartWithinTheWindow) {
  const auto pool = Pool();
  auto started = std::make_shared<std::atomic<int64_t>>(0);
  const auto task = [started](int64_t part, const std::atomic<bool>&) -> arrow::Result<int64_t> {
    ++*started;
    return part;
  };
  {
    PartScheduler<int64_t> scheduler(20, task, pool.get(), 3);
    ASSERT_TRUE(scheduler.Next().ok());
    EXPECT_LE(started->load(), 1 + 3);
    ASSERT_TRUE(scheduler.Next().ok());
    EXPECT_LE(started->load(), 2 + 3);
  }
  *started = 0;
  PartScheduler<int64_t> inline_scheduler(20, task, nullptr, 3);
  ASSERT_TRUE(inline_scheduler.Next().ok());
  ASSERT_TRUE(inline_scheduler.Next().ok());
  EXPECT_EQ(started->load(), 2);

  // Count submissions on the caller so the assertions are independent of worker timing. Each
  // successful call takes one part and refills only to its cap. A lower cap drains the submitted
  // parts in order without replaying them.
  testing::ThrowingExecutor counted(pool.get(), -1);
  PartScheduler<int64_t> capped(16, task, &counted, 6);
  int64_t part = 0;
  const auto take = [&](int64_t cap, int expected_submissions) {
    auto result = capped.Next(cap);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_EQ(*result, part++);
    EXPECT_EQ(counted.spawns(), expected_submissions);
  };
  take(2, 3);
  take(5, 7);
  for (int i = 0; i < 4; ++i) {
    take(1, 7);
  }
  take(1, 8);
  take(20, 14);  // the scheduler's own maximum is six
}

// The first failed part in part order decides the error, whatever finishes first; the scheduler
// then stops.
TEST(PartSchedulerTest, FirstErrorInPartOrder) {
  const auto pool = Pool();
  for (arrow::internal::Executor* executor :
       {static_cast<arrow::internal::Executor*>(nullptr),
        static_cast<arrow::internal::Executor*>(pool.get())}) {
    const auto accepted = std::make_shared<std::atomic<bool>>(false);
    const auto failed_read = std::make_shared<std::atomic<bool>>(false);
    const auto lookahead = std::make_shared<std::atomic<bool>>(false);
    PartScheduler<int64_t> scheduler(
        10,
        [&](int64_t part, const std::atomic<bool>&, PartReads& reads) -> arrow::Result<int64_t> {
          if (part == 3 || part == 5) {
            reads.Add(failed_read);
            return arrow::Status::IOError("part ", part);
          }
          reads.Add(part < 3 ? accepted : lookahead);
          return part;
        },
        executor, 8);
    for (int64_t part = 0; part < 3; ++part) {
      auto result = scheduler.Next();
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      EXPECT_EQ(*result, part);
    }
    const auto failed = scheduler.Next();
    EXPECT_TRUE(failed.status().IsIOError()) << failed.status().ToString();
    EXPECT_EQ(failed.status().message(), "part 3");
    EXPECT_TRUE(scheduler.done());
    EXPECT_TRUE(accepted->load());
    EXPECT_FALSE(failed_read->load());
    EXPECT_FALSE(lookahead->load());
  }
}

// Stopping (here: destroying) the scheduler makes the running parts see `stop` and waits for them.
TEST(PartSchedulerTest, StopWaitsForRunningParts) {
  const auto pool = Pool();
  auto started = std::make_shared<std::atomic<int64_t>>(0);
  auto stopped = std::make_shared<std::atomic<int64_t>>(0);
  const auto abandoned = std::make_shared<std::atomic<bool>>(false);
  {
    PartScheduler<int64_t> scheduler(
        10,
        [started, stopped, abandoned](int64_t part, const std::atomic<bool>& stop,
                                      PartReads& reads) -> arrow::Result<int64_t> {
          if (part == 0) {
            return part;
          }
          ++*started;
          reads.Add(abandoned);
          while (!stop) {
            std::this_thread::yield();
          }
          ++*stopped;
          return arrow::Status::Cancelled("stopped");
        },
        pool.get(), 4);
    auto first = scheduler.Next();
    ASSERT_TRUE(first.ok()) << first.status().ToString();
  }
  EXPECT_EQ(started->load(), stopped->load());
  EXPECT_LE(started->load(), 4);
  EXPECT_FALSE(abandoned->load());
}

// A part that runs out of memory on the pool is run again alone on the calling thread, the window
// drops to one part and widens again; the results are the same, in order. Without an executor,
// running out of memory is the query's error.
TEST(PartSchedulerTest, OutOfMemoryInParallelFallsBackToOnePartAtATime) {
  const auto pool = Pool();
  const std::thread::id caller = std::this_thread::get_id();
  auto on_caller = std::make_shared<std::vector<int64_t>>();
  const auto failed_read = std::make_shared<std::atomic<bool>>(false);
  const auto retry_read = std::make_shared<std::atomic<bool>>(false);
  const auto task = [caller, on_caller, failed_read, retry_read](
                        int64_t part, const std::atomic<bool>&,
                        PartReads& reads) -> arrow::Result<int64_t> {
    if (std::this_thread::get_id() == caller) {
      on_caller->push_back(part);
      reads.Add(retry_read);
      return part;
    }
    if (part == 3) {
      reads.Add(failed_read);
      return arrow::Status::OutOfMemory("too much at once");
    }
    return part;
  };
  PartScheduler<int64_t> scheduler(10, task, pool.get(), 4);
  for (int64_t part = 0; part < 10; ++part) {
    auto result = scheduler.Next();
    ASSERT_TRUE(result.ok()) << part << ": " << result.status().ToString();
    EXPECT_EQ(*result, part);
  }
  EXPECT_EQ(*on_caller, std::vector<int64_t>{3});
  EXPECT_FALSE(failed_read->load());
  EXPECT_TRUE(retry_read->load());
  EXPECT_EQ(scheduler.window(), 4);  // 1 after part 3, then widened by the 6 parts after it

  // The consumer frees what it holds before the part runs again alone, once.
  on_caller->clear();
  int retries = 0;
  MemoryBudget budget(std::nullopt);
  ProfileNode observed(true);
  static thread_local int64_t attempts = 0;
  observed.set_cpu_clock([] noexcept -> std::optional<int64_t> { return attempts; });
  PartScheduler<int64_t> hooked(
      10,
      [&task](int64_t part, const std::atomic<bool>& stop, PartReads& reads) {
        ++attempts;
        return task(part, stop, reads);
      },
      pool.get(), 4, &budget);
  hooked.set_profile(&observed);
  hooked.set_before_retry([&] {
    EXPECT_TRUE(on_caller->empty()) << "before the part runs again";
    ++retries;
  });
  for (int64_t part = 0; part < 10; ++part) {
    const CpuScope cpu(&observed);
    ASSERT_TRUE(hooked.Next(part < 4 ? 2 : 4).ok());
    if (part == 4) {
      EXPECT_EQ(hooked.window(), 3);  // widening the cap after retry still honors backoff
    }
  }
  // The ten accepted parts, the failed worker attempt and one discarded lookahead part.
  EXPECT_EQ(observed.self_cpu_time(), std::chrono::nanoseconds(12));
  EXPECT_EQ(retries, 1);
  EXPECT_EQ(budget.part_retries(), 1U);
  const auto& records = observed.choices()->decisions;
  const auto retry = std::ranges::find(records, "retry_task", &OperatorDecision::rule);
  ASSERT_NE(retry, records.end());
  EXPECT_EQ(retry->reason, "alone");
  const auto field = [&](std::string_view key) {
    const auto at = std::ranges::find(retry->evidence, key, &plan::TraceNumber::key);
    return at == retry->evidence.end() ? -1 : at->value;
  };
  EXPECT_EQ(field("task"), 3);
  EXPECT_EQ(field("window"), 1);
  EXPECT_EQ(field("discarded"), 1);
  EXPECT_EQ(field("scan_cap"), 2);
  EXPECT_NE(std::ranges::find(records, "recovery", &OperatorDecision::reason), records.end());

  PartScheduler<int64_t> inline_scheduler(
      10,
      [](int64_t part, const std::atomic<bool>&) -> arrow::Result<int64_t> {
        return part == 3 ? arrow::Result<int64_t>(arrow::Status::OutOfMemory("too much"))
                         : arrow::Result<int64_t>(part);
      },
      nullptr, 4);
  for (int64_t part = 0; part < 3; ++part) {
    ASSERT_TRUE(inline_scheduler.Next().ok());
  }
  EXPECT_TRUE(inline_scheduler.Next().status().IsOutOfMemory());
}

// Every part the consumer takes under memory pressure halves the window, down to one part; every
// part taken without pressure widens it again by one. The results are the same, in order.
TEST(PartSchedulerTest, PressureNarrowsTheWindow) {
  const auto pool = Pool();
  MemoryBudget budget(1000);
  PartScheduler<int64_t> scheduler(
      20, [](int64_t part, const std::atomic<bool>&) -> arrow::Result<int64_t> { return part; },
      pool.get(), 8, &budget);
  const auto next = [&](int64_t expected) {
    auto result = scheduler.Next();
    ASSERT_TRUE(result.ok()) << expected << ": " << result.status().ToString();
    EXPECT_EQ(*result, expected);
  };
  next(0);
  EXPECT_EQ(scheduler.window(), 8);
  ASSERT_TRUE(budget.Reserve(600).ok());  // past half the limit
  int64_t part = 1;
  for (const int64_t window : {4, 2, 1, 1}) {
    next(part++);
    EXPECT_EQ(scheduler.window(), window);
  }
  budget.Release(600);
  for (const int64_t window : {2, 3, 4}) {
    next(part++);
    EXPECT_EQ(scheduler.window(), window);
  }
  ASSERT_TRUE(budget.Reserve(600).ok());
  const auto capped = scheduler.Next(2);
  ASSERT_TRUE(capped.ok()) << capped.status().ToString();
  EXPECT_EQ(*capped, part++);
  EXPECT_EQ(scheduler.window(), 1);  // pressure halves the effective cap of 2
  budget.Release(600);
  next(part++);
  EXPECT_EQ(scheduler.window(), 2);
  while (part < 20) {
    next(part++);
  }
}

// Arrow 26's thread pool returns an UnknownError where it cannot start a worker (apache/arrow
// GH-48137): a limit of the machine, which exec reports as an ExecutionError (exit code 1, not a
// bug's 70). Any other status of a Submit is its own.
TEST(SubmitStatusTest, AWorkerThePoolCannotStartIsAnExecutionError) {
  const arrow::Status refused = SubmitStatus(arrow::Status::UnknownError(
      "Failed to launch worker thread: Resource temporarily unavailable"));
  EXPECT_TRUE(refused.IsExecutionError()) << refused.ToString();
  EXPECT_EQ(refused.message(),
            "could not start a worker thread: Failed to launch worker thread: Resource temporarily "
            "unavailable");
  EXPECT_TRUE(SubmitStatus(arrow::Status::IOError("no room for a task")).IsIOError());
  EXPECT_TRUE(SubmitStatus(arrow::Status::OutOfMemory("no memory")).IsOutOfMemory());
  EXPECT_TRUE(SubmitStatus(arrow::Status::OK()).ok());
}

// The part scheduler's Next() fails with it where the pool cannot start a worker for a part.
TEST(PartSchedulerTest, AWorkerThePoolCannotStartFailsNextAsAnExecutionError) {
  const auto pool = Pool();
  testing::RefusingExecutor executor(pool.get(), 2,
                                     arrow::Status::UnknownError("Failed to launch worker"));
  {
    PartScheduler<int64_t> scheduler(
        10, [](int64_t part, const std::atomic<bool>&) -> arrow::Result<int64_t> { return part; },
        &executor, 3);
    arrow::Status failure;
    while (!scheduler.done() && failure.ok()) {
      failure = scheduler.Next().status();
    }
    EXPECT_TRUE(failure.IsExecutionError()) << failure.ToString();
    EXPECT_NE(failure.message().find("could not start a worker thread"), std::string::npos)
        << failure.ToString();
  }
  pool->WaitForIdle();
}

// A part the executor cannot take (its Submit fails, or throws std::bad_alloc: OutOfMemory) fails
// Next(), whether the consumer waits for it or refills the window, and the scheduler stops. The
// part started nothing, no later part was submitted, and the results before it came in order.
TEST(PartSchedulerTest, APartTheExecutorCannotTakeFailsNext) {
  const auto pool = Pool();
  constexpr int64_t kNumParts = 10;
  for (const bool throws : {false, true}) {
    for (const int refuse_at : {0, 5}) {  // parts are submitted in order: spawn k runs part k
      SCOPED_TRACE(::testing::Message() << (throws ? "throws" : "fails") << " at " << refuse_at);
      auto starts = std::make_shared<std::vector<std::atomic<int>>>(kNumParts);
      // With a window of three, the failed submission of part 5 drops part 2 on refill.
      const auto dropped = std::make_shared<std::atomic<bool>>(false);
      std::unique_ptr<arrow::internal::Executor> executor;
      if (throws) {
        executor = std::make_unique<testing::ThrowingExecutor>(pool.get(), refuse_at);
      } else {
        executor = std::make_unique<testing::RefusingExecutor>(pool.get(), refuse_at);
      }
      {
        PartScheduler<int64_t> scheduler(
            kNumParts,
            [starts, dropped](int64_t part, const std::atomic<bool>&,
                              PartReads& reads) -> arrow::Result<int64_t> {
              ++(*starts)[static_cast<std::size_t>(part)];
              if (part == 2) {
                reads.Add(dropped);
              }
              return part;
            },
            executor.get(), 3);
        int64_t taken = 0;
        arrow::Status failure;
        while (!scheduler.done()) {
          auto result = scheduler.Next();
          if (!result.ok()) {
            failure = result.status();
            break;
          }
          EXPECT_EQ(*result, taken);
          ++taken;
        }
        EXPECT_TRUE(throws ? failure.IsOutOfMemory() : failure.IsIOError()) << failure.ToString();
        EXPECT_TRUE(scheduler.done());
        EXPECT_LT(taken, refuse_at + 1);
        EXPECT_FALSE(dropped->load());
      }
      pool->WaitForIdle();
      for (int64_t part = refuse_at; part < kNumParts; ++part) {
        EXPECT_EQ((*starts)[static_cast<std::size_t>(part)].load(), 0) << part;
      }
    }
  }
}

// Any other exception of the executor's Submit (the std::system_error of a thread pool that cannot
// start a worker) leaves Next(), whether the consumer waits for the part or refills the window. The
// part started nothing, the results before it came in order, and the scheduler's destructor waits
// for the parts that started, and only for them (none waits for the part that never started).
TEST(PartSchedulerTest, AnyOtherExceptionOfSubmitLeavesNext) {
  const auto pool = Pool();
  constexpr int64_t kNumParts = 10;
  const std::exception_ptr error = std::make_exception_ptr(
      std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again)));
  for (const int throw_at : {0, 5}) {  // parts are submitted in order: spawn k runs part k
    SCOPED_TRACE(throw_at);
    auto starts = std::make_shared<std::vector<std::atomic<int>>>(kNumParts);
    auto ends = std::make_shared<std::vector<std::atomic<int>>>(kNumParts);
    testing::ThrowingExecutor executor(pool.get(), throw_at, {}, error);
    {
      PartScheduler<int64_t> scheduler(
          kNumParts,
          [starts, ends](int64_t part, const std::atomic<bool>&) -> arrow::Result<int64_t> {
            ++(*starts)[static_cast<std::size_t>(part)];
            // Some work between the two counts, so that a part still running when the scheduler
            // goes would show as started but not ended.
            std::vector<int64_t> work(4096, part);
            const auto sum = std::accumulate(work.begin(), work.end(), int64_t{0});
            ++(*ends)[static_cast<std::size_t>(part)];
            return sum / 4096;
          },
          &executor, 3);
      int64_t taken = 0;
      bool thrown = false;
      while (!scheduler.done() && !thrown) {
        try {
          auto result = scheduler.Next();
          ASSERT_TRUE(result.ok()) << result.status().ToString();
          EXPECT_EQ(*result, taken);
          ++taken;
        } catch (const std::system_error& e) {
          EXPECT_EQ(e.code(), std::errc::resource_unavailable_try_again);
          thrown = true;
        }
      }
      EXPECT_TRUE(thrown);
      // Part 0's Submit throws in the first Next(); part 5's in the refill of the third one (a
      // window of 3), after parts 0 and 1 were taken.
      EXPECT_EQ(taken, throw_at == 0 ? 0 : 2);
    }
    for (int64_t part = 0; part < kNumParts; ++part) {
      const auto at = static_cast<std::size_t>(part);
      EXPECT_EQ((*starts)[at].load(), (*ends)[at].load()) << "part " << part << " still runs";
    }
    pool->WaitForIdle();
    for (int64_t part = throw_at; part < kNumParts; ++part) {
      EXPECT_EQ((*starts)[static_cast<std::size_t>(part)].load(), 0) << part;
    }
  }
}

// ---- part operators ----

class PartOperatorsTest : public testing::ExecTest {
 protected:
  // 20 parts of 7 rows: x = 0..139, d = x / 10 (DOUBLE), y = x, NULL where x is a multiple of 5.
  static std::shared_ptr<MemoryTable> Table(bool split = true) {
    const auto schema =
        arrow::schema({arrow::field("x", arrow::int64()), arrow::field("d", arrow::float64()),
                       arrow::field("y", arrow::int64())});
    arrow::RecordBatchVector batches;
    for (int64_t part = 0; part < kParts; ++part) {
      std::vector<std::optional<int64_t>> x;
      std::vector<std::optional<int64_t>> y;
      arrow::DoubleBuilder d;
      for (int64_t i = 0; i < kRows; ++i) {
        const int64_t v = (part * kRows) + i;
        x.emplace_back(v);
        y.emplace_back(v % 5 == 0 ? std::nullopt : std::optional(v));
        EXPECT_TRUE(d.Append(static_cast<double>(v) / 10).ok());
      }
      batches.push_back(
          arrow::RecordBatch::Make(schema, kRows, {Int64s(x), d.Finish().ValueOrDie(), Int64s(y)}));
    }
    return std::make_shared<MemoryTable>(schema, std::move(batches), split);
  }

  static plan::LogicalNodePtr Node(plan::LogicalNode node) {
    return std::make_shared<const plan::LogicalNode>(std::move(node));
  }

  static plan::LogicalNodePtr Scan(const std::shared_ptr<MemoryTable>& table) {
    return Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1, 2}});
  }

  static plan::LogicalPlan PlanOf(plan::LogicalNodePtr root, std::size_t width) {
    plan::LogicalPlan plan{.root = std::move(root), .output = {}};
    for (std::size_t i = 0; i < width; ++i) {
      plan.output.push_back({.name = "c" + std::to_string(i), .type = LogicalType::kBigInt});
    }
    return plan;
  }

  // Runs the plan on `executor` (nullptr: one thread) in batches of 3 rows.
  static arrow::Result<std::shared_ptr<arrow::Table>> Run(const plan::LogicalPlan& plan,
                                                          arrow::internal::Executor* executor,
                                                          int64_t batch_size = 3) {
    ARROW_ASSIGN_OR_RAISE(auto op, BuildPhysicalPlan(plan));
    ExecContext ctx{.pool = arrow::default_memory_pool(),
                    .batch_size = batch_size,
                    .executor = executor,
                    .threads = executor == nullptr ? 1 : kThreads};
    return Drain(*op, ctx);
  }

  static void CheckPartIntersections(arrow::internal::Executor* executor);
  static void CheckProjectedSetKeys(arrow::internal::Executor* executor);
  static void CheckDifferenceCounts(arrow::internal::Executor* executor);
  static void CheckEncodedSets(arrow::internal::Executor* executor);

  static constexpr int64_t kParts = 20;
  static constexpr int64_t kRows = 7;
};

int64_t MetricValue(const ProfileNode& profile, std::string_view name) {
  for (const auto& metric : profile.metrics()) {
    if (metric.name == name) {
      return metric.value;
    }
  }
  return 0;
}

TEST_F(PartOperatorsTest, AggregatesAreTheSameOnAnyNumberOfThreads) {
  const auto pool = Pool();
  const auto aggregate = [](const plan::LogicalNodePtr& input) {
    const auto y = Column(2, "y", LogicalType::kBigInt);
    return Node(plan::AggregateNode{
        .input = input,
        .aggregates = {
            {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt},
            {.kind = plan::AggKind::kCount, .arg = y, .type = LogicalType::kBigInt},
            {.kind = plan::AggKind::kMin, .arg = y, .type = LogicalType::kBigInt},
            {.kind = plan::AggKind::kMax, .arg = y, .type = LogicalType::kBigInt},
            {.kind = plan::AggKind::kCountDistinct, .arg = y, .type = LogicalType::kBigInt}}});
  };
  const auto serial = Run(PlanOf(aggregate(Scan(Table(/*split=*/false))), 5), nullptr);
  ASSERT_TRUE(serial.ok()) << serial.status().ToString();
  for (arrow::internal::Executor* executor :
       {static_cast<arrow::internal::Executor*>(nullptr),
        static_cast<arrow::internal::Executor*>(pool.get())}) {
    const auto table = Table();
    const auto result = Run(PlanOf(aggregate(Scan(table)), 5), executor);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_TRUE((*result)->Equals(**serial)) << (*result)->ToString();
    EXPECT_EQ(Int64Column(**result, 0), (std::vector<std::optional<int64_t>>{140}));
    EXPECT_EQ(Int64Column(**result, 1), (std::vector<std::optional<int64_t>>{112}));
    EXPECT_EQ(Int64Column(**result, 3), (std::vector<std::optional<int64_t>>{139}));
    EXPECT_EQ(table->scanned_parts().size(), static_cast<std::size_t>(kParts));
  }
}

// SINGLE_VALUE (ADR 0041's decision 4) counts the selected rows of every part and keeps the first
// part's value: the same on any number of threads. Its error over two rows is raised once every
// part is merged, so a failing part comes first, in part order, as any part's error does.
TEST_F(PartOperatorsTest, SingleValueIsTheSameOnAnyNumberOfThreads) {
  const auto pool = Pool();
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto single_value = [&x](const std::shared_ptr<MemoryTable>& table,
                                 const std::vector<std::pair<plan::CompareOp, int64_t>>& bounds) {
    std::vector<plan::Predicate> filter;
    filter.reserve(bounds.size());
    for (const auto& [op, k] : bounds) {
      filter.push_back(testing::Compare(x, op, BigInt(k)));
    }
    return PlanOf(
        Node(plan::AggregateNode{
            .input = Node(plan::FilterNode{.input = Scan(table), .predicates = std::move(filter)}),
            .aggregates = {{.kind = plan::AggKind::kSingleValue,
                            .arg = Column(2, "y", LogicalType::kBigInt),
                            .type = LogicalType::kBigInt}}}),
        1);
  };
  using enum plan::CompareOp;
  for (arrow::internal::Executor* executor :
       {static_cast<arrow::internal::Executor*>(nullptr),
        static_cast<arrow::internal::Executor*>(pool.get())}) {
    // One row, in part 11: its value.
    const auto one = Run(single_value(Table(), {{kEq, 78}}), executor);
    ASSERT_TRUE(one.ok()) << one.status().ToString();
    EXPECT_EQ(Int64Column(**one), (std::vector<std::optional<int64_t>>{78}));
    // One row whose value is NULL (y is NULL where x is a multiple of 5), and no row: NULL.
    for (const auto& bounds : {std::vector<std::pair<plan::CompareOp, int64_t>>{{kEq, 75}},
                               std::vector<std::pair<plan::CompareOp, int64_t>>{{kGt, 1000}}}) {
      const auto null = Run(single_value(Table(), bounds), executor);
      ASSERT_TRUE(null.ok()) << null.status().ToString();
      EXPECT_EQ(Int64Column(**null), (std::vector<std::optional<int64_t>>{std::nullopt}));
    }
    // Two rows, one in part 0 and one in part 1, and every row: DuckDB's error.
    for (const auto& bounds : {std::vector<std::pair<plan::CompareOp, int64_t>>{{kGe, 6}, {kLe, 7}},
                               std::vector<std::pair<plan::CompareOp, int64_t>>{{kGe, 0}}}) {
      const auto two = Run(single_value(Table(), bounds), executor);
      EXPECT_TRUE(two.status().IsExecutionError()) << two.status().ToString();
      EXPECT_TRUE(two.status().message().starts_with(
          "More than one row returned by a subquery used as an expression"))
          << two.status().ToString();
    }
    // Parts 0 to 2 hold 21 rows, but part 3's error comes first.
    const auto table = Table();
    table->FailPart(3);
    const auto failed = Run(single_value(table, {{kGe, 0}}), executor);
    EXPECT_TRUE(failed.status().IsIOError()) << failed.status().ToString();
    EXPECT_EQ(failed.status().message(), "part 3 is broken");
  }
}

// DOUBLE SUM and AVG add per part, then the part sums in part order: the same on any number of
// threads, and possibly other than one running sum by rounding.
TEST_F(PartOperatorsTest, DoubleSumsAddPerPartThenInOrder) {
  const auto pool = Pool();
  const auto d = Column(1, "d", LogicalType::kDouble);
  const auto aggregate = Node(plan::AggregateNode{
      .input = Scan(Table()),
      .aggregates = {{.kind = plan::AggKind::kSum, .arg = d, .type = LogicalType::kDouble},
                     {.kind = plan::AggKind::kAvg, .arg = d, .type = LogicalType::kDouble}}});
  double expected = 0;
  for (int64_t part = 0; part < kParts; ++part) {
    double sum = 0;
    for (int64_t i = 0; i < kRows; ++i) {
      sum += static_cast<double>((part * kRows) + i) / 10;
    }
    expected += sum;
  }
  for (arrow::internal::Executor* executor :
       {static_cast<arrow::internal::Executor*>(nullptr),
        static_cast<arrow::internal::Executor*>(pool.get())}) {
    const auto result = Run(PlanOf(aggregate, 2), executor);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    const auto& sum = static_cast<const arrow::DoubleArray&>(*(*result)->column(0)->chunk(0));
    const auto& avg = static_cast<const arrow::DoubleArray&>(*(*result)->column(1)->chunk(0));
    EXPECT_EQ(sum.Value(0), expected);
    EXPECT_EQ(avg.Value(0), expected / static_cast<double>(kParts * kRows));
  }
}

TEST_F(PartOperatorsTest, ProjectionsKeepPartOrder) {
  const auto pool = Pool();
  const auto table = Table();
  const auto filter =
      Node(plan::FilterNode{.input = Scan(table),
                            .predicates = {testing::Compare(Column(2, "y", LogicalType::kBigInt),
                                                            plan::CompareOp::kGe, BigInt(0))}});
  const auto project =
      Node(plan::ProjectNode{.input = filter, .columns = {Column(0, "x", LogicalType::kBigInt)}});
  std::vector<std::optional<int64_t>> expected;
  for (int64_t v = 0; v < kParts * kRows; ++v) {
    if (v % 5 != 0) {
      expected.emplace_back(v);
    }
  }
  for (arrow::internal::Executor* executor :
       {static_cast<arrow::internal::Executor*>(nullptr),
        static_cast<arrow::internal::Executor*>(pool.get())}) {
    const auto result = Run(PlanOf(project, 1), executor);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_EQ(Int64Column(**result), expected);
  }
}

// A LIMIT met by the first parts stops scheduling: on one thread no later part is scanned, on the
// pool only the parts within the window (2 * threads beyond the taken ones: a projection hands on
// rows, so it keeps PartWindow, not MergeWindow).
TEST_F(PartOperatorsTest, LimitStopsSchedulingParts) {
  const auto pool = Pool();
  for (arrow::internal::Executor* executor :
       {static_cast<arrow::internal::Executor*>(nullptr),
        static_cast<arrow::internal::Executor*>(pool.get())}) {
    const auto table = Table();
    const auto limit = Node(plan::LimitNode{.input = Scan(table), .limit = 4, .offset = 1});
    const auto project =
        Node(plan::ProjectNode{.input = limit, .columns = {Column(0, "x", LogicalType::kBigInt)}});
    const auto result = Run(PlanOf(project, 1), executor);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_EQ(Int64Column(**result), (std::vector<std::optional<int64_t>>{1, 2, 3, 4}));
    const std::vector<int64_t> scanned = table->scanned_parts();
    ASSERT_FALSE(scanned.empty());
    if (executor == nullptr) {
      EXPECT_EQ(scanned, std::vector<int64_t>{0});
    } else {
      EXPECT_LE(scanned.back(), 2 * kThreads);
    }
  }
}

// Exercise the DISTINCT form with the same executor as UNION ALL. A short input supplies
// the first spelling, then a larger input crosses the parallel threshold and repeats keys
// within batches, across windows and across inputs.
void CheckDistinctUnion(arrow::internal::Executor* executor) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::float64())});
  constexpr int64_t kGroups = 40'000;
  constexpr std::uint64_t kFirstNaN = 0x7ff800000000002aULL;
  const auto batch = [&](int64_t start, int64_t length, bool first) {
    std::vector<std::optional<int64_t>> keys;
    std::vector<std::optional<double>> values;
    const double zero = first ? -0.0 : 0.0;
    const double nan =
        first ? std::bit_cast<double>(kFirstNaN) : std::numeric_limits<double>::quiet_NaN();
    for (int64_t i = start; i < start + length; ++i) {
      const auto key = i % kGroups;
      keys.push_back(key == 0 ? std::nullopt : std::optional(key));
      values.emplace_back(key % 2 == 0 ? zero : nan);
    }
    return arrow::RecordBatch::Make(
        schema, length,
        {Int64s(keys), testing::ArrayOf<arrow::DoubleBuilder>(arrow::float64(), values)});
  };
  const auto prefix = batch(0, 4, true);
  const auto rest = batch(0, 2 * kGroups, false);
  const auto tail = batch(0, kGroups, true);
  std::vector<std::unique_ptr<Operator>> sources;
  sources.push_back(
      std::make_unique<testing::ScriptedSource>(schema, std::vector<Batch>{{.data = prefix}}));
  sources.push_back(std::make_unique<testing::ScriptedSource>(
      schema, std::vector<Batch>{{.data = rest}, {.data = rest}}));
  sources.push_back(
      std::make_unique<testing::ScriptedSource>(schema, std::vector<Batch>{{.data = tail}}));
  auto op = SetOperationOperator::Make(std::move(sources), {{0, 1}, {0, 1}, {0, 1}},
                                       {LogicalType::kBigInt, LogicalType::kDouble},
                                       {{.kind = plan::SetTermKind::kInput, .input = 0},
                                        {.kind = plan::SetTermKind::kInput, .input = 1},
                                        {.kind = plan::SetTermKind::kInput, .input = 2},
                                        {.kind = plan::SetTermKind::kUnion, .operands = 3}});
  ASSERT_TRUE(op.ok()) << op.status();
  ProfileNode profile(true);
  (*op)->set_profile(&profile);
  MemoryBudget budget(std::nullopt);
  ExecContext ctx{.pool = &budget,
                  .executor = executor,
                  .threads = executor == nullptr ? 1 : kThreads,
                  .budget = &budget};
  {
    auto result = Drain(**op, ctx);
    ASSERT_TRUE(result.ok()) << result.status();
    ASSERT_EQ((*result)->num_rows(), kGroups);
    int64_t row = 0;
    for (int b = 0; b < (*result)->column(0)->num_chunks(); ++b) {
      const auto& keys = static_cast<const arrow::Int64Array&>(*(*result)->column(0)->chunk(b));
      const auto& values = static_cast<const arrow::DoubleArray&>(*(*result)->column(1)->chunk(b));
      for (int64_t i = 0; i < keys.length(); ++i, ++row) {
        ASSERT_EQ(keys.IsNull(i), row == 0);
        if (row != 0) {
          ASSERT_EQ(keys.Value(i), row);
        }
        const double zero = row < 4 ? -0.0 : 0.0;
        const double nan =
            row < 4 ? std::bit_cast<double>(kFirstNaN) : std::numeric_limits<double>::quiet_NaN();
        const double expected = row % 2 == 0 ? zero : nan;
        ASSERT_EQ(std::bit_cast<std::uint64_t>(values.Value(i)),
                  std::bit_cast<std::uint64_t>(expected));
      }
    }
  }
  EXPECT_EQ(budget.bytes_allocated(), 0);
  const auto metrics = profile.metrics();
  const auto lanes = std::ranges::find(metrics, "distinct_lanes", &ProfileMetric::name);
  ASSERT_NE(lanes, metrics.end());
  EXPECT_EQ(lanes->value, executor == nullptr ? 1 : kThreads);
  testing::ExpectRuntimeChoice(profile, "key_table", "arrow_grouper", plan::TraceOutcome::kApplied,
                               {{"keys", 2}});
  testing::ExpectRuntimeChoice(
      profile, "distinct_lanes", executor == nullptr ? "single_thread" : "promote_union",
      executor == nullptr ? plan::TraceOutcome::kRejected : plan::TraceOutcome::kApplied,
      {{"min_groups", 16'384}, {"lanes", lanes->value}});
  MemoryBudget tiny(64 * 1024);
  ctx.pool = &tiny;
  ctx.budget = &tiny;
  ASSERT_TRUE((*op)->Open(ctx).ok());
  const auto failed = (*op)->Next();
  ASSERT_TRUE(failed.status().IsOutOfMemory()) << failed.status();
  EXPECT_EQ((*op)->Next().status(), failed.status());
  EXPECT_TRUE((*op)->Close().ok());
  EXPECT_EQ(tiny.bytes_allocated(), 0);
}

// A duplicate-only input still needs routing scratch for every buffered candidate.
void CheckDistinctSetWindow(arrow::internal::Executor* executor) {
  constexpr int64_t kDistinct = 32'768;
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  std::vector<std::optional<int64_t>> keys(kDistinct);
  std::ranges::iota(keys, int64_t{0});
  const auto prefix = arrow::RecordBatch::Make(schema, kDistinct, {Int64s(keys)});
  // Promotion is only useful for a subsequent tile, even when the last one qualifies.
  for (const int64_t rows : {int64_t{1}, kDistinct}) {
    ProfileNode profile(true);
    DistinctSet distinct({.executor = executor, .threads = kThreads}, DistinctSet::Kind::kUnion,
                         &profile);
    ASSERT_TRUE(distinct.Append(prefix->Slice(0, rows)).ok());
    ASSERT_TRUE(distinct.EndInput().ok());
    ASSERT_TRUE(distinct.Finish().ok());
    testing::ExpectRuntimeChoice(profile, "distinct_lanes",
                                 rows == 1 ? "few_groups" : "no_more_rows",
                                 plan::TraceOutcome::kSkipped, {{"groups", rows}, {"lanes", 1}});
  }
  const auto repeated = arrow::RecordBatch::Make(
      schema, kDistinct, {Int64s(std::vector<std::optional<int64_t>>(kDistinct, 1))});
  // Seventeen narrow tiles fit in one membership window. A wider key still flushes
  // after sixteen. The last tile repeats keys already seen in the first window.
  const auto wide = arrow::RecordBatch::Make(arrow::schema({schema->field(0), schema->field(0)}),
                                             kDistinct, {prefix->column(0), repeated->column(0)});
  for (const auto& batch : {prefix, wide}) {
    ProfileNode profile;
    DistinctSet distinct({.executor = executor, .threads = kThreads}, DistinctSet::Kind::kExcept,
                         &profile);
    for (int tile = 0; tile < 17; ++tile) {
      ASSERT_TRUE(distinct.Append(batch).ok());
    }
    ASSERT_TRUE(distinct.EndInput().ok());
    ASSERT_TRUE(distinct.Append(batch->Slice(0, 1)).ok());
    ASSERT_TRUE(distinct.EndInput().ok());
    int64_t count = 0;
    ASSERT_TRUE(distinct.Finish(&count).ok());
    EXPECT_EQ(count, kDistinct - 1);
    EXPECT_EQ(MetricValue(profile, "except_parallel_windows"), batch == prefix ? 1 : 2);
  }
  auto excluded = keys;
  excluded.erase(excluded.begin() + 1);
  excluded.pop_back();
  const auto last = arrow::RecordBatch::Make(schema, 1, {Int64s({kDistinct - 1})});
  for (const int64_t mib : {5, 8}) {
    SCOPED_TRACE(mib);
    for (const auto kind :
         {plan::SetTermKind::kUnion, plan::SetTermKind::kIntersect, plan::SetTermKind::kExcept}) {
      MemoryBudget budget(mib * 1024 * 1024);
      std::vector<std::unique_ptr<Operator>> sources;
      sources.push_back(
          std::make_unique<testing::ScriptedSource>(schema, std::vector<Batch>{{.data = prefix}}));
      sources.push_back(std::make_unique<testing::ScriptedSource>(
          schema, std::vector<Batch>(8, Batch{.data = repeated})));
      using Kind = plan::SetTermKind;
      const bool difference = kind == Kind::kExcept;
      std::vector<std::vector<int>> columns{{0}, {0}};
      std::vector<plan::SetTerm> formula{{.kind = Kind::kInput, .input = 0},
                                         {.kind = Kind::kInput, .input = 1},
                                         {.kind = kind, .operands = 2}};
      if (difference) {
        sources.push_back(
            std::make_unique<testing::ScriptedSource>(schema, std::vector<Batch>{{.data = last}}));
        columns.push_back({0});
        formula.push_back({.kind = Kind::kInput, .input = 2});
        formula.push_back({.kind = Kind::kExcept, .operands = 2});
      }
      auto op = SetOperationOperator::Make(std::move(sources), std::move(columns),
                                           {LogicalType::kBigInt}, std::move(formula));
      ASSERT_TRUE(op.ok()) << op.status();
      ProfileNode profile(true);
      (*op)->set_profile(&profile);
      std::atomic<bool> used{false};
      const auto expected = difference ? excluded : std::vector<std::optional<int64_t>>{1};
      {
        auto result = Drain(**op, {.pool = &budget,
                                   .executor = executor,
                                   .threads = kThreads,
                                   .budget = &budget,
                                   .partitioned_set_used = &used});
        ASSERT_TRUE(result.ok()) << result.status();
        if (kind == plan::SetTermKind::kUnion) {
          testing::ExpectRuntimeChoice(profile, "set_strategy", "union_distinct",
                                       plan::TraceOutcome::kApplied, {{"counted", 0}});
          ASSERT_TRUE((*result)->column(0)->Equals(arrow::ChunkedArray(prefix->column(0))));
        } else {
          EXPECT_EQ(Int64Column(**result, 0), expected);
          EXPECT_EQ(used.load(), executor != nullptr);
          const std::string_view reason = difference ? "parallel_except" : "parallel_intersect";
          testing::ExpectRuntimeChoice(
              profile, "set_strategy", executor != nullptr ? reason : "serial",
              plan::TraceOutcome::kApplied, {{"counted", executor == nullptr}});
          if (executor != nullptr) {
            testing::ExpectRuntimeChoice(profile, "distinct_lanes", "membership_index",
                                         plan::TraceOutcome::kApplied,
                                         {{"min_groups", 0}, {"lanes", kThreads}});
            EXPECT_GE(MetricValue(profile, difference ? "except_parallel_windows"
                                                      : "intersect_parallel_windows"),
                      2);
          }
        }
      }
      EXPECT_EQ(budget.bytes_allocated(), 0);
      if (kind != Kind::kUnion && executor != nullptr && mib == 5) {
        MemoryBudget tiny(1024);
        used.store(false);
        const auto failed = Drain(**op, {.pool = &tiny,
                                         .executor = executor,
                                         .threads = kThreads,
                                         .budget = &tiny,
                                         .partitioned_set_used = &used});
        ASSERT_TRUE(failed.status().IsOutOfMemory()) << failed.status();
        EXPECT_TRUE(used.load());
        EXPECT_EQ(tiny.bytes_allocated(), 0);
        const auto retried = Drain(
            **op, {.pool = &budget, .executor = executor, .threads = kThreads, .budget = &budget});
        ASSERT_TRUE(retried.ok()) << retried.status();
        EXPECT_EQ(Int64Column(**retried, 0), expected);
      }
    }
  }
}

// Each operand has two parts with duplicates across batches, and one mostly unique part.
// The latter repeats just one key and should pass through untouched. Only the set columns
// define a duplicate: the filter column differs on otherwise identical selected rows.
void PartOperatorsTest::CheckPartIntersections(arrow::internal::Executor* executor) {
  using Kind = plan::SetTermKind;
  constexpr int64_t kPatternCopies = 2048;
  constexpr int64_t kSelectedPerPart = 7 * kPatternCopies;
  const auto schema =
      arrow::schema({arrow::field("payload", arrow::int64()), arrow::field("k", arrow::int64()),
                     arrow::field("v", arrow::float64())});
  const auto input = [&](bool starter) {
    arrow::RecordBatchVector batches;
    for (int part = 0; part < 2; ++part) {
      const double first = starter && part == 0 ? -0.0 : 0.0;
      const auto pattern = arrow::RecordBatch::Make(
          schema, 8,
          {Int64s({0, 1, 2, 3, 4, 5, 6, 7}),
           Int64s({std::nullopt, std::nullopt, std::nullopt, 7, 7, std::nullopt, 7, 7}),
           testing::ArrayOf<arrow::DoubleBuilder, double>(
               arrow::float64(), {0.0, first, 0.0, 2.0, 1.0, 0.0, 2.0, 1.0})});
      batches.push_back(
          arrow::ConcatenateRecordBatches(arrow::RecordBatchVector(kPatternCopies, pattern))
              .ValueOrDie());
    }
    std::vector<std::optional<int64_t>> unique;
    unique.reserve(16);
    const int64_t first_key = starter ? 10 : 11;
    for (int64_t i = 0; i < 15; ++i) {
      unique.emplace_back(first_key + i);
    }
    unique.emplace_back(first_key + 14);
    const auto zeros = testing::ArrayOf<arrow::DoubleBuilder>(
        arrow::float64(), std::vector<std::optional<double>>(16, 0.0));
    batches.push_back(
        arrow::RecordBatch::Make(schema, 16, {Int64s(unique), Int64s(unique), zeros}));
    const auto table = std::make_shared<MemoryTable>(schema, std::move(batches), /*split=*/true);
    table->set_scan_filter(false);
    const auto scan = Node(
        plan::ScanNode{.table = table,
                       .table_name = "t",
                       .fields = starter ? std::vector<int>{0, 1, 2} : std::vector<int>{2, 1, 0}});
    return Node(plan::FilterNode{
        .input = scan,
        .predicates = {testing::Compare(Column(starter ? 0 : 2, "payload", LogicalType::kBigInt),
                                        plan::CompareOp::kGt, BigInt(0))}});
  };
  const auto k = Column(1, "k", LogicalType::kBigInt);
  const auto v = Column(2, "v", LogicalType::kDouble);
  const auto probe_v = Column(0, "v", LogicalType::kDouble);
  for (const auto kind : {Kind::kIntersect, Kind::kIntersectAll, Kind::kExcept, Kind::kExceptAll}) {
    SCOPED_TRACE(static_cast<int>(kind));
    plan::SetOperationNode set{
        .inputs = {input(true), input(false)},
        .columns = {{v, k}, {probe_v, k}},
        .formula = {{.kind = Kind::kInput, .input = 0}, {.kind = Kind::kInput, .input = 1}}};
    if (kind == Kind::kExceptAll) {
      // A EXCEPT ALL (B INTERSECT C) subtracts one copy of each key from A.
      set.inputs.push_back(input(false));
      set.columns.push_back({probe_v, k});
      set.formula.push_back({.kind = Kind::kInput, .input = 2});
      set.formula.push_back({.kind = Kind::kIntersect, .operands = 2});
    }
    set.formula.push_back({.kind = kind, .operands = 2});
    plan::LogicalPlan plan{.root = Node(std::move(set)),
                           .output = {{.name = "v", .type = LogicalType::kDouble},
                                      {.name = "k", .type = LogicalType::kBigInt}}};
    MemoryBudget memory(std::nullopt);
    ProfileNode profile;
    auto op = BuildPhysicalPlan(plan, &profile);
    ASSERT_TRUE(op.ok()) << op.status();
    std::atomic<bool> used{false};
    ExecContext ctx{.pool = &memory,
                    .batch_size = 4096,
                    .executor = executor,
                    .threads = executor == nullptr ? 1 : kThreads,
                    .budget = &memory,
                    .partitioned_set_used = &used};
    auto result = Drain(**op, ctx);
    ASSERT_TRUE(result.ok()) << result.status();
    if (kind == Kind::kExcept) {
      EXPECT_EQ(Int64Column(**result, 1), (std::vector<std::optional<int64_t>>{10}));
      EXPECT_EQ(used.load(), executor != nullptr);
      continue;
    }
    if (kind != Kind::kIntersect) {
      constexpr int64_t kInputRows = (2 * kSelectedPerPart) + 16;
      EXPECT_EQ((*result)->num_rows(),
                kind == Kind::kIntersectAll ? kInputRows - 2 : kInputRows - 17);
      EXPECT_EQ(MetricValue(profile, "starter_rows"), kInputRows);
      continue;
    }
    std::vector<std::optional<int64_t>> expected{std::nullopt, 7, 7};
    for (int64_t i = 11; i <= 24; ++i) {
      expected.emplace_back(i);
    }
    EXPECT_EQ(Int64Column(**result, 1), expected);
    const auto values = (*result)->column(0);
    ASSERT_GE(values->length(), 3);
    const auto value = [&](int64_t row) {
      return static_cast<const arrow::DoubleScalar&>(*values->GetScalar(row).ValueOrDie()).value;
    };
    EXPECT_EQ(value(0), 0.0);
    EXPECT_TRUE(std::signbit(value(0)));
    EXPECT_EQ(value(1), 2.0);
    EXPECT_EQ(value(2), 1.0);
    EXPECT_EQ(MetricValue(profile, "starter_rows"), 22);
    EXPECT_EQ(MetricValue(profile, "lookup_rows"), 22);
    EXPECT_EQ(used.load(), executor != nullptr);
    EXPECT_EQ(MetricValue(profile, "intersect_parallel_windows"), 0);
    const auto children = profile.children();
    ASSERT_EQ(children.size(), 2U);
    for (const ProfileNode* child : children) {
      EXPECT_EQ(MetricValue(*child, "local_distinct_rows_removed"), 2 * (kSelectedPerPart - 3));
      EXPECT_EQ(MetricValue(*child, "local_distinct_parts_bypassed"), 1);
    }
  }
}

void PartOperatorsTest::CheckProjectedSetKeys(arrow::internal::Executor* executor) {
  using Kind = plan::SetTermKind;
  const auto schema =
      arrow::schema({arrow::field("lhs", arrow::int64()), arrow::field("rhs", arrow::int64()),
                     arrow::field("k", arrow::int64())});
  const auto rows =
      arrow::RecordBatch::Make(schema, 8,
                               {Int64s({1, 1, 1, 0, 1, 1, 1, 1}), Int64s({0, 0, 1, 1, 0, 1, 1, 0}),
                                Int64s({5, std::nullopt, 0, 9, 7, 5, 3, 4})});
  const auto table = std::make_shared<MemoryTable>(
      schema, arrow::RecordBatchVector{rows->Slice(0, 4), rows->Slice(4)}, /*split=*/true);
  table->set_scan_filter(false);
  const auto operand = [&](const plan::BoundColumn& keep) {
    return Node(
        plan::FilterNode{.input = Scan(table),
                         .predicates = {testing::Compare(keep, plan::CompareOp::kGt, BigInt(0))}});
  };
  const auto lhs = operand(Column(0, "lhs", LogicalType::kBigInt));
  const auto rhs = operand(Column(1, "rhs", LogicalType::kBigInt));
  // Both outputs read the same key. Its original index is outside the projected schema.
  const auto k = Column(2, "k", LogicalType::kBigInt);
  for (const auto kind : {Kind::kExcept, Kind::kIntersect}) {
    SCOPED_TRACE(static_cast<int>(kind));
    const auto set = Node(plan::SetOperationNode{.inputs = {lhs, rhs},
                                                 .columns = {{k, k}, {k, k}},
                                                 .formula = {{.kind = Kind::kInput, .input = 0},
                                                             {.kind = Kind::kInput, .input = 1},
                                                             {.kind = kind, .operands = 2}}});
    const auto plan = PlanOf(set, 2);
    ProfileNode profile;
    const auto op = BuildPhysicalPlan(plan, &profile);
    ASSERT_TRUE(op.ok()) << op.status();
    const auto result = Drain(
        **op,
        {.batch_size = 3, .executor = executor, .threads = executor == nullptr ? 1 : kThreads});
    ASSERT_TRUE(result.ok()) << result.status();
    using Values = std::vector<std::optional<int64_t>>;
    const auto expected = kind == Kind::kExcept ? Values{std::nullopt, 7, 4} : Values{5, 0, 3};
    EXPECT_EQ(Int64Column(**result, 0), expected);
    EXPECT_EQ(Int64Column(**result, 1), expected);
    ASSERT_EQ(profile.children().size(), 2U);
    for (const auto* child : profile.children()) {
      EXPECT_EQ(MetricValue(*child, "project_set_keys"), 1);
    }
  }

  // The all-NULL column has no values buffer. It can be dropped as payload, but when
  // selected as a key it must keep its mask instead of going through Arrow's filter.
  const auto bitmap = arrow::AllocateEmptyBitmap(8).ValueOrDie();
  const auto absent =
      arrow::MakeArray(arrow::ArrayData::Make(arrow::int64(), 8, {bitmap, nullptr}, 8));
  const Batch selected{
      .data = arrow::RecordBatch::Make(schema, 8, {absent, rows->column(1), rows->column(2)}),
      .selection = testing::Bools({true, true, true, false, false, false, false, true})};
  const PartPipeline pipeline = [=](int64_t /*part*/) -> arrow::Result<std::unique_ptr<Operator>> {
    return std::make_unique<testing::ScriptedSource>(schema, std::vector{selected});
  };
  for (const int key : {0, 2}) {
    for (const auto& [limit, retry] :
         {std::pair{1024, false}, std::pair{1024 * 1024, false}, std::pair{1024 * 1024, true}}) {
      SCOPED_TRACE(key);
      SCOPED_TRACE(limit);
      SCOPED_TRACE(retry);
      MemoryBudget budget(limit);
      std::atomic<bool> used{true};
      PartUnionOperator parts(pipeline, 1, schema, std::nullopt, {key});
      ASSERT_TRUE(parts.ProjectSetKeys());
      ExecContext ctx{.pool = &budget,
                      .executor = executor,
                      .threads = executor == nullptr ? 1 : kThreads,
                      .budget = &budget,
                      .partitioned_set_used = retry ? nullptr : &used};
      ASSERT_TRUE(parts.Open(ctx).ok());
      const auto out = parts.Next();
      ASSERT_TRUE(out.ok()) << out.status();
      ASSERT_FALSE(out->end());
      ASSERT_EQ(out->data->num_columns(), 1);
      if (executor != nullptr && !retry && limit > 1024 && key == 2) {
        EXPECT_EQ(out->selection, nullptr);
        EXPECT_TRUE(Int64s({5, std::nullopt, 0, 4})->Equals(out->data->column(0)));
      } else {
        EXPECT_EQ(out->selection, selected.selection);
        EXPECT_EQ(out->data->column(0), selected.data->column(key));
      }
      EXPECT_TRUE(parts.Close().ok());
    }
  }
}

void PartOperatorsTest::CheckDifferenceCounts(arrow::internal::Executor* executor) {
  using Kind = plan::SetTermKind;
  const auto k = Column(0, "k", LogicalType::kBigInt);
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto input = [&](const std::vector<std::optional<int64_t>>& values) {
    const auto batch =
        arrow::RecordBatch::Make(schema, Narrow<int64_t>(values.size()), {Int64s(values)});
    return Node(plan::ScanNode{
        .table = std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{batch}, true),
        .table_name = "t",
        .fields = {0}});
  };
  const auto check = [&](const plan::LogicalNodePtr& first, Kind kind,
                         const plan::AggregateCall& count, int64_t expected) {
    const auto set =
        Node(plan::SetOperationNode{.inputs = {first, input({1, 1, 2, 9}), input({2, 2, 3})},
                                    .columns = {{k}, {k}, {k}},
                                    .formula = {{.kind = Kind::kInput, .input = 0},
                                                {.kind = Kind::kInput, .input = 1},
                                                {.kind = kind, .operands = 2},
                                                {.kind = Kind::kInput, .input = 2},
                                                {.kind = kind, .operands = 2}}});
    const auto plan = PlanOf(Node(plan::AggregateNode{.input = set, .aggregates = {count}}), 1);
    ProfileNode profile;
    const auto op = BuildPhysicalPlan(plan, &profile);
    ASSERT_TRUE(op.ok()) << op.status();
    const ExecContext ctx{
        .batch_size = 2, .executor = executor, .threads = executor == nullptr ? 1 : kThreads};
    const auto result = Drain(**op, ctx);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(testing::SingleInt64(**result), expected);
    ASSERT_EQ(profile.children().size(), 1U);
    const auto& child = *profile.children().front();
    const bool count_only = kind == Kind::kExcept && count.kind == plan::AggKind::kCountStar;
    EXPECT_EQ(MetricValue(child, "count_only_difference"), count_only ? 1 : 0);
    // Reopening the same plan must discard prior marks and the saved count.
    const auto again = Drain(**op, ctx);
    ASSERT_TRUE(again.ok()) << again.status();
    EXPECT_EQ(testing::SingleInt64(**again), expected);
  };
  const plan::AggregateCall star{.kind = plan::AggKind::kCountStar, .type = LogicalType::kBigInt};
  // Both later inputs exclude 2. Only NULL and 4 survive, each twice under ALL.
  const auto first = input({std::nullopt, 1, 2, 4, std::nullopt, 1, 3, 4});
  check(first, Kind::kExcept, star, 2);
  check(input({1, 1, 2, 3}), Kind::kExcept, star, 0);
  check(input({}), Kind::kExcept, star, 0);
  check(input({4, 4, 5}), Kind::kExcept, star, 2);
  // The repeated hit on 2 falls in the final partial word of the serial exclusion bitmap.
  std::vector<std::optional<int64_t>> descending;
  for (int64_t i = 131; i > 0; --i) {
    descending.emplace_back(i);
  }
  check(input(descending), Kind::kExcept, star, 127);
  check(first, Kind::kExceptAll, star, 4);
  check(first, Kind::kExcept,
        {.kind = plan::AggKind::kCount, .arg = k, .type = LogicalType::kBigInt}, 1);
}

TEST_F(PartOperatorsTest, IntersectDedupReturnsSelectionsWhenItsBudgetRunsOut) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  constexpr int64_t kBatchRows = 8192;
  const auto batch = arrow::RecordBatch::Make(
      schema, kBatchRows, {Int64s(std::vector<std::optional<int64_t>>(kBatchRows, 1))});
  std::vector<std::optional<bool>> keep(kBatchRows, true);
  keep.front() = false;
  const Batch selected{.data = batch, .selection = testing::Bools(keep)};
  const PartPipeline pipeline = [=](int64_t /*part*/) -> arrow::Result<std::unique_ptr<Operator>> {
    return std::make_unique<testing::ScriptedSource>(schema, std::vector{selected, selected});
  };
  // An unused budget allows an attempt which cannot allocate its table. A half-full budget
  // with one more byte already in use bypasses the attempt immediately.
  for (const int64_t held : {0, 513}) {
    MemoryBudget budget(1024);
    MemoryReservation existing;
    existing.Reset(&budget);
    ASSERT_TRUE(existing.Resize(held).ok());
    ProfileNode profile;
    PartUnionOperator op(pipeline, 1, schema, std::nullopt, {0});
    op.set_profile(&profile);
    ExecContext ctx{.pool = &budget, .budget = &budget};
    ASSERT_TRUE(op.Open(ctx).ok());
    for (int i = 0; i < 2; ++i) {
      const auto out = op.Next();
      ASSERT_TRUE(out.ok()) << out.status();
      ASSERT_FALSE(out->end());
      EXPECT_TRUE(batch->Equals(*out->data));
      ASSERT_NE(out->selection, nullptr);
      EXPECT_TRUE(selected.selection->Equals(out->selection));
    }
    const auto end = op.Next();
    ASSERT_TRUE(end.ok()) << end.status();
    EXPECT_TRUE(end->end());
    EXPECT_TRUE(op.Close().ok());
    EXPECT_EQ(MetricValue(profile, "local_distinct_parts_bypassed"), 1);
    EXPECT_EQ(budget.bytes_allocated(), held);
  }
}

TEST_F(PartOperatorsTest, IntersectDedupBypassesTheRestOfAPartAfterAUniqueSample) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  constexpr int64_t kSampleRows = 8192;
  std::vector<std::optional<int64_t>> keys;
  keys.reserve(kSampleRows);
  for (int64_t i = 0; i < kSampleRows; ++i) {
    keys.emplace_back(i);
  }
  const auto unique = arrow::RecordBatch::Make(schema, kSampleRows, {Int64s(keys)});
  std::ranges::fill(keys, 0);
  const auto repeated = arrow::RecordBatch::Make(schema, kSampleRows, {Int64s(keys)});
  const PartPipeline pipeline = [=](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
    std::vector<Batch> batches{{.data = unique}};
    if (part == 1) {
      batches.push_back({.data = repeated});
    }
    return std::make_unique<testing::ScriptedSource>(schema, std::move(batches));
  };
  ProfileNode profile(true);
  PartUnionOperator op(pipeline, 2, schema, std::nullopt, {0});
  op.set_profile(&profile);
  MemoryBudget memory(std::nullopt);
  ExecContext ctx{.pool = &memory, .budget = &memory};
  ASSERT_TRUE(op.Open(ctx).ok());
  const auto small_part = op.Next();
  ASSERT_TRUE(small_part.ok()) << small_part.status();
  EXPECT_EQ(small_part->data, unique);
  EXPECT_EQ(memory.max_memory(), 0)
      << "a small unique part should pass through without an allocation";
  for (const auto& expected : {unique, repeated}) {
    const auto batch = op.Next();
    ASSERT_TRUE(batch.ok()) << batch.status();
    EXPECT_EQ(batch->data, expected);
    EXPECT_EQ(batch->selection, nullptr);
  }
  const auto end = op.Next();
  ASSERT_TRUE(end.ok()) << end.status();
  EXPECT_TRUE(end->end());
  EXPECT_TRUE(op.Close().ok());
  EXPECT_EQ(MetricValue(profile, "local_distinct_parts_bypassed"), 2);
  EXPECT_EQ(MetricValue(profile, "local_distinct_rows_removed"), 0);
  testing::ExpectRuntimeChoice(profile, "local_distinct", "short_part",
                               plan::TraceOutcome::kRejected, {{"rows", kSampleRows}});
  testing::ExpectRuntimeChoice(profile, "local_distinct", "unique_probe",
                               plan::TraceOutcome::kRejected,
                               {{"examined", 256}, {"min_removed", 1}, {"removed", 0}});
}

TEST_F(PartOperatorsTest, IntersectDedupRestoresTheCompactedPrefixOnLateBypass) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  constexpr int64_t kPrefix = 8194;
  const auto repeated = arrow::RecordBatch::Make(
      schema, kPrefix, {Int64s(std::vector<std::optional<int64_t>>(kPrefix, 7))});
  std::vector<std::optional<bool>> keep(kPrefix, true);
  keep.front() = false;
  const Batch prefix{.data = repeated, .selection = testing::Bools(keep)};
  constexpr int64_t kUniqueRows = int64_t{64} * 1024;
  std::vector<std::optional<int64_t>> keys;
  keys.reserve(kUniqueRows);
  for (int64_t i = 0; i < kUniqueRows; ++i) {
    keys.emplace_back(i + 10);
  }
  const auto unique =
      arrow::RecordBatch::Make(schema, Narrow<int64_t>(keys.size()), {Int64s(keys)});
  const PartPipeline pipeline = [=](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
    std::vector<Batch> batches{prefix};
    if (part == 1) {
      batches.push_back({.data = unique});
    }
    return std::make_unique<testing::ScriptedSource>(schema, std::move(batches));
  };
  MemoryBudget budget(std::nullopt);
  ProfileNode profile;
  PartUnionOperator op(pipeline, 2, schema, std::nullopt, {0});
  op.set_profile(&profile);
  ExecContext ctx{.pool = &budget, .budget = &budget};
  ASSERT_TRUE(op.Open(ctx).ok());
  {
    // The first part establishes that this exact prefix qualifies for compaction.
    const auto compact = op.Next();
    ASSERT_TRUE(compact.ok()) << compact.status();
    EXPECT_EQ(compact->selected_rows(), 1);
  }
  const auto original = op.Next();
  ASSERT_TRUE(original.ok()) << original.status();
  ASSERT_FALSE(original->end());
  EXPECT_TRUE(repeated->Equals(*original->data));
  ASSERT_NE(original->selection, nullptr);
  EXPECT_TRUE(prefix.selection->Equals(original->selection));
  const auto tail = op.Next();
  ASSERT_TRUE(tail.ok()) << tail.status();
  ASSERT_FALSE(tail->end());
  EXPECT_TRUE(unique->Equals(*tail->data));
  EXPECT_EQ(tail->selection, nullptr);
  const auto end = op.Next();
  ASSERT_TRUE(end.ok()) << end.status();
  EXPECT_TRUE(end->end());
  EXPECT_TRUE(op.Close().ok());
  EXPECT_EQ(MetricValue(profile, "local_distinct_rows_removed"), kPrefix - 2);
  EXPECT_EQ(MetricValue(profile, "local_distinct_parts_bypassed"), 1);
  EXPECT_EQ(budget.bytes_allocated(), 0);
}

TEST_F(PartOperatorsTest, IntersectDedupKeepsOneBatchAcrossSamplingBoundaries) {
  constexpr int64_t kRun = 8192;
  constexpr int64_t kSize = 4 * kRun;
  std::vector<std::optional<int64_t>> values;
  values.reserve(kSize);
  for (int64_t i = 0; i < kSize; ++i) {
    values.emplace_back(i / kRun);
  }
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("v", arrow::int64())});
  const auto input = arrow::RecordBatch::Make(
      schema, kSize, {Int64s(values), Int64s(std::vector<std::optional<int64_t>>(kSize, 9))});
  const PartPipeline pipeline = [=](int64_t /*part*/) -> arrow::Result<std::unique_ptr<Operator>> {
    return std::make_unique<testing::ScriptedSource>(schema, std::vector<Batch>{{.data = input}});
  };
  PartUnionOperator op(pipeline, 1, schema, std::nullopt, {1, 0});
  ExecContext ctx{.pool = arrow::default_memory_pool()};
  ASSERT_TRUE(op.Open(ctx).ok());
  const auto batch = op.Next();
  ASSERT_TRUE(batch.ok()) << batch.status();
  ASSERT_EQ(batch->selected_rows(), 4);
  EXPECT_EQ(batch->selection, nullptr);
  ASSERT_EQ(batch->data->num_rows(), 4);
  EXPECT_TRUE(Int64s({0, 1, 2, 3})->Equals(batch->data->column(0)));
  EXPECT_TRUE(Int64s({9, 9, 9, 9})->Equals(batch->data->column(1)));
  const auto end = op.Next();
  ASSERT_TRUE(end.ok()) << end.status();
  EXPECT_TRUE(end->end());
  EXPECT_TRUE(op.Close().ok());
}

TEST_F(PartOperatorsTest, IntersectDedupAcceptsLookupKeysAndPayloadWithNoValuesBuffer) {
  constexpr int64_t kBatchRows = 16384;
  const auto bitmap = arrow::AllocateEmptyBitmap(kBatchRows).ValueOrDie();
  const auto absent = arrow::MakeArray(
      arrow::ArrayData::Make(arrow::int64(), kBatchRows, {bitmap, nullptr}, kBatchRows));
  ASSERT_EQ(absent->data()->buffers[1], nullptr);
  const auto schema =
      arrow::schema({arrow::field("n", arrow::int64()), arrow::field("k", arrow::int64())});
  const auto starter =
      arrow::RecordBatch::Make(schema, 2, {Int64s({std::nullopt, 7}), Int64s({0, 0})});
  const auto lookup = arrow::RecordBatch::Make(
      schema, kBatchRows, {absent, Int64s(std::vector<std::optional<int64_t>>(kBatchRows, 7))});
  const PartPipeline pipeline = [=](int64_t /*part*/) -> arrow::Result<std::unique_ptr<Operator>> {
    return std::make_unique<testing::ScriptedSource>(schema, std::vector<Batch>{{.data = lookup}});
  };
  {
    // Repeating the key gives as many key slots as fields but still leaves the payload unread.
    PartUnionOperator parts(pipeline, 1, schema, std::nullopt, {1, 1});
    ExecContext ctx{.pool = arrow::default_memory_pool()};
    ASSERT_TRUE(parts.Open(ctx).ok());
    const auto out = parts.Next();
    ASSERT_TRUE(out.ok()) << out.status();
    EXPECT_EQ(out->data, lookup);
    ASSERT_NE(out->selection, nullptr);
    EXPECT_TRUE(out->selection->Value(0));
    EXPECT_EQ(out->selected_rows(), 1);
    ASSERT_TRUE(parts.Close().ok());
  }
  for (const int key : {0, 1}) {
    SCOPED_TRACE(key);
    std::vector<std::unique_ptr<Operator>> inputs;
    inputs.push_back(
        std::make_unique<testing::ScriptedSource>(schema, std::vector<Batch>{{.data = starter}}));
    inputs.push_back(std::make_unique<PartUnionOperator>(pipeline, 1, schema, std::nullopt,
                                                         std::vector<int>{key}));
    using Kind = plan::SetTermKind;
    auto op = SetOperationOperator::Make(std::move(inputs), {{0}, {key}}, {LogicalType::kBigInt},
                                         {{.kind = Kind::kInput, .input = 0},
                                          {.kind = Kind::kInput, .input = 1},
                                          {.kind = Kind::kIntersect, .operands = 2}});
    ASSERT_TRUE(op.ok()) << op.status();
    const auto result = Drain(**op, {.pool = arrow::default_memory_pool()});
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(
        Int64Column(**result, 0),
        (std::vector<std::optional<int64_t>>{key == 0 ? std::nullopt : std::optional<int64_t>{7}}));
  }
}

// Each pair occurs again in a later batch at a different offset. IDs can depend on the
// partitioning, but equal pairs must agree across the whole lookup, including NULLs.
void CheckParallelLookupTuples(arrow::internal::Executor* pool) {
  constexpr int64_t kWidth = 257;
  constexpr int64_t kPairs = kWidth * kWidth;
  constexpr int64_t kRows = (2 * kPairs) + 17;
  constexpr int64_t kBatch = 32'768;
  const auto label = [](int64_t value) -> std::optional<std::string> {
    if (value == 0) {
      return std::nullopt;
    }
    if (value == 1) {
      return "";
    }
    return std::string(1, '\0') + std::to_string(value);
  };
  std::vector<std::optional<std::string>> left;
  std::vector<std::optional<std::string>> right;
  std::vector<std::optional<int64_t>> keys;
  for (int64_t row = 0; row <= kRows; ++row) {
    left.push_back(label(row % kWidth));
    right.push_back(label((row / kWidth) % kWidth));
    keys.emplace_back(row);
  }
  const auto schema =
      arrow::schema({arrow::field("a", arrow::binary()), arrow::field("k", arrow::int64()),
                     arrow::field("b", arrow::binary())});
  const auto rows = arrow::RecordBatch::Make(
      schema, kRows + 1, {testing::Strings(left), Int64s(keys), testing::Strings(right)});
  // An empty batch must not decide whether the first nonempty batch uses partitions.
  std::vector<Batch> batches{{.data = rows->Slice(0, 0)}};
  for (int64_t start = 1; start <= kRows; start += kBatch) {
    batches.push_back({.data = rows->Slice(start, kBatch)});
  }
  MemoryBudget budget(std::nullopt);
  // One task per worker for hashing, then one per dictionary. Fail during the
  // second nonempty batch's dictionary updates, with the first already interned.
  testing::ThrowingExecutor executor(pool, (3 * kThreads) + 1);
  const ExecContext ctx{
      .pool = &budget, .executor = &executor, .threads = kThreads, .budget = &budget};
  auto input = std::make_unique<testing::ScriptedSource>(schema, batches);
  EncodeLookupTuple encoder(std::move(input), {2, 0}, nullptr, kRows);
  ASSERT_TRUE(Drain(encoder, ctx).status().IsOutOfMemory());
  EXPECT_EQ(budget.bytes_allocated(), 0);
  const int submitted = executor.spawns();
  {
    const auto result = Drain(encoder, ctx);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_GT(executor.spawns(), submitted);
    ASSERT_EQ((*result)->num_rows(), kRows);
    EXPECT_EQ((*result)->column(0)->type()->id(), arrow::Type::NA);
    EXPECT_TRUE((*result)->column(1)->Equals(arrow::ChunkedArray(rows->column(1)->Slice(1))));
    const auto& ids = (*result)->column(2);
    ASSERT_EQ(ids->type()->id(), arrow::Type::INT32);
    ASSERT_EQ(ids->null_count(), 0);
    EXPECT_TRUE(ids->Slice(kPairs)->Equals(ids->Slice(0, kRows - kPairs)));
    const auto unique = arrow::compute::Unique(ids);
    ASSERT_TRUE(unique.ok()) << unique.status();
    EXPECT_EQ((*unique)->length(), kPairs);
  }
  EXPECT_EQ(budget.bytes_allocated(), 0);

  // Reopen a partially consumed parallel run on its own executor. The worker must
  // discard the old partitions and assign the same dense IDs as a serial run.
  const auto serial = Drain(encoder, ExecContext{});
  ASSERT_TRUE(serial.ok()) << serial.status();
  ExecContext parallel{.pool = &budget, .executor = pool, .threads = kThreads, .budget = &budget};
  ASSERT_TRUE(encoder.Open(parallel).ok());
  ASSERT_TRUE(encoder.Next().ok());  // leading empty batch
  ASSERT_TRUE(encoder.Next().ok());  // populate the partitions
  EXPECT_GT(budget.bytes_allocated(), 0);
  const auto worker = pool->Submit([&] -> arrow::Status {
    ARROW_ASSIGN_OR_RAISE(const auto result, Drain(encoder, parallel));
    if (!result->Equals(**serial)) {
      return arrow::Status::Invalid("worker and serial tuple IDs differ");
    }
    return arrow::Status::OK();
  });
  ASSERT_TRUE(worker.ok()) << worker.status();
  ASSERT_TRUE(worker->status().ok()) << worker->status();
  EXPECT_EQ(budget.bytes_allocated(), 0);

  // A decoder still needs one dense dictionary, even for the same large input.
  const int before = executor.spawns();
  auto dictionary = std::make_shared<GroupKeyDictionary>();
  EncodeLookupTuple decoded(std::make_unique<testing::ScriptedSource>(schema, std::move(batches)),
                            {2, 0}, dictionary, kRows);
  ASSERT_TRUE(Drain(decoded, ctx).ok());
  EXPECT_EQ(executor.spawns(), before);
  ASSERT_EQ(dictionary->tuple_values.size(), 2);
  EXPECT_EQ(dictionary->tuple_values.front().length(), kPairs);
}

int64_t SetIdRows(const ProfileNode& node) {
  int64_t rows = node.name() == "HashJoin" ? MetricValue(node, "set_id_rows") : 0;
  for (const auto* child : node.children()) {
    rows += SetIdRows(*child);
  }
  return rows;
}

void PartOperatorsTest::CheckEncodedSets(arrow::internal::Executor* executor) {
  using Kind = plan::SetTermKind;
  const auto lookup_schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("other_k", arrow::int64()),
                     arrow::field("a", arrow::binary()), arrow::field("b", arrow::binary())});
  const auto lookup = std::make_shared<MemoryTable>(
      lookup_schema, arrow::RecordBatchVector{arrow::RecordBatch::Make(
                         lookup_schema, 5,
                         {Int64s({1, 2, 3, 4, 5}), Int64s({11, 12, 13, 14, 15}),
                          testing::Strings({"red", "red", std::nullopt, std::nullopt, "red"}),
                          testing::Strings({"warm", "warm", "cool", "cool", std::nullopt})})});
  const auto fact_schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto facts = [&](const std::vector<std::optional<int64_t>>& values) {
    std::vector<std::optional<int64_t>> many;
    for (int i = 0; i < 8192; ++i) {
      many.insert(many.end(), values.begin(), values.end());
    }
    const auto batch =
        arrow::RecordBatch::Make(fact_schema, Narrow<int64_t>(many.size()), {Int64s(many)});
    return std::make_shared<MemoryTable>(fact_schema, arrow::RecordBatchVector{batch, batch}, true);
  };
  const auto first = facts({3, 1, 5});
  const auto second = facts({12, 14});
  const auto third = facts({2, 4});
  // All three lookups match every fact, including repeated labels and tuples containing NULL.
  const auto first_rows = first->exact_row_count();
  const auto second_rows = second->exact_row_count();
  const auto third_rows = third->exact_row_count();
  if (!first_rows || !second_rows || !third_rows) {
    FAIL() << "expected exact row counts for the three in-memory inputs";
  }
  const auto matched = *first_rows + *second_rows + *third_rows;
  const auto a = Column(0, "a", LogicalType::kVarchar);
  const auto b = Column(1, "b", LogicalType::kVarchar);
  for (const bool different_fields : {false, true}) {
    const auto operand = [&](const auto& events, bool alternate, std::uint32_t id) {
      const auto scan = Node(plan::ScanNode{
          .table = events, .table_name = "events", .fields = {0}, .ids = {plan::ColumnId{id}}});
      const auto fields = different_fields && alternate ? std::vector<int>{1, 0, 2, 3}
                                                        : std::vector<int>{0, 1, 2, 3};
      const int key = alternate && !different_fields ? 1 : 0;
      const auto joined = Node(plan::JoinNode{
          .left = scan,
          .right = Node(plan::ScanNode{.table = lookup,
                                       .table_name = "lookup",
                                       .fields = fields,
                                       .ids = {plan::ColumnId{id + 1}, plan::ColumnId{id + 2},
                                               plan::ColumnId{id + 3}, plan::ColumnId{id + 4}}}),
          .keys = {{.left = Column(0, "k", LogicalType::kBigInt),
                    .right = Column(key, "k", LogicalType::kBigInt)}},
          .build = plan::BuildSide::kRight});
      return Node(plan::ProjectNode{
          .input = joined,
          .columns = {Column(3, "a", LogicalType::kVarchar), Column(4, "b", LogicalType::kVarchar)},
          .ids = {plan::ColumnId{id + 5}, plan::ColumnId{id + 6}}});
    };
    const auto set =
        Node(plan::SetOperationNode{.inputs = {operand(first, false, 1), operand(second, true, 10)},
                                    .columns = {{a, b}, {a, b}},
                                    .formula = {{.kind = Kind::kInput, .input = 0},
                                                {.kind = Kind::kInput, .input = 1},
                                                {.kind = Kind::kExcept, .operands = 2}}});
    const auto plan = PlanOf(
        Node(plan::AggregateNode{
            .input = set,
            .aggregates = {{.kind = plan::AggKind::kCountStar, .type = LogicalType::kBigInt}}}),
        1);
    ProfileNode profile;
    const auto op = BuildPhysicalPlan(plan, &profile);
    ASSERT_TRUE(op.ok()) << op.status();
    std::atomic<bool> used{false};
    const auto before_difference = lookup->scans();
    const auto result =
        Drain(**op, {.executor = executor, .threads = kThreads, .partitioned_set_used = &used});
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(testing::SingleInt64(**result), 1);
    EXPECT_EQ(lookup->scans() - before_difference, different_fields ? 2 : 1);
    EXPECT_TRUE(used.load());
    const auto* set_profile = profile.children().front();
    EXPECT_EQ(MetricValue(*set_profile, "shared_lookup_tuple_columns"), different_fields ? 0 : 2);
    EXPECT_EQ(MetricValue(*set_profile, "count_only_difference"), 1);
    EXPECT_EQ(SetIdRows(*set_profile), 0);
    EXPECT_EQ(MetricValue(*set_profile, "distinct_lanes"), kThreads);
    EXPECT_GT(MetricValue(*set_profile->children().back(), "local_distinct_rows_removed"), 0);

    const auto intersection = PlanOf(
        Node(plan::SetOperationNode{.inputs = {operand(first, false, 1), operand(second, true, 10),
                                               operand(third, false, 20)},
                                    .columns = {{a, b}, {a, b}, {a, b}},
                                    .formula = {{.kind = Kind::kInput, .input = 0},
                                                {.kind = Kind::kInput, .input = 1},
                                                {.kind = Kind::kInput, .input = 2},
                                                {.kind = Kind::kIntersect, .operands = 3}}}),
        2);
    for (auto* pool : {static_cast<arrow::internal::Executor*>(nullptr), executor}) {
      ProfileNode intersection_profile;
      const auto intersection_op = BuildPhysicalPlan(intersection, &intersection_profile);
      ASSERT_TRUE(intersection_op.ok()) << intersection_op.status();
      const auto before_intersection = lookup->scans();
      const auto rows = Drain(**intersection_op, {.executor = pool,
                                                  .threads = pool == nullptr ? 1 : kThreads,
                                                  .partitioned_set_used = &used});
      ASSERT_TRUE(rows.ok()) << rows.status();
      ASSERT_EQ((*rows)->num_rows(), 2);
      EXPECT_TRUE(
          (*rows)->column(0)->Equals(arrow::ChunkedArray(testing::Strings({std::nullopt, "red"}))));
      EXPECT_TRUE(
          (*rows)->column(1)->Equals(arrow::ChunkedArray(testing::Strings({"cool", "warm"}))));
      EXPECT_EQ(lookup->scans() - before_intersection, different_fields ? 3 : 1);
      EXPECT_EQ(MetricValue(intersection_profile, "shared_lookup_tuple_columns"),
                different_fields ? 0 : 2);
      EXPECT_EQ(MetricValue(intersection_profile, "tuple_id_bitmap"), different_fields ? 0 : 1);
      // Neither variable-width keys nor a tuple-ID bitmap need a fixed-width projection.
      for (const auto* child : intersection_profile.children()) {
        EXPECT_EQ(MetricValue(*child, "project_set_keys"), 0);
      }
      EXPECT_EQ(SetIdRows(intersection_profile), different_fields ? 0 : matched);
    }
  }
}

void CheckDedupProfileAfterRetry(arrow::internal::Executor* pool);

// A union runs its inputs one after another, each over its own parts (ADR 0036): every row of input
// 0 in part order, then input 1's, on any number of threads. A LIMIT met in input 0 never scans a
// part of input 1, and the first failing input decides the error.
TEST_F(PartOperatorsTest, UnionsKeepInputThenPartOrder) {
  const auto pool = Pool();
  CheckDistinctSetWindow(pool.get());
  CheckParallelLookupTuples(pool.get());
  CheckEncodedSets(pool.get());
  CheckDedupProfileAfterRetry(pool.get());
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto branch = [&x](const std::shared_ptr<MemoryTable>& table) {
    return Node(
        plan::ProjectNode{.input = Node(plan::FilterNode{
                              .input = Scan(table),
                              .predicates = {testing::Compare(Column(2, "y", LogicalType::kBigInt),
                                                              plan::CompareOp::kGe, BigInt(0))}}),
                          .columns = {x}});
  };
  const auto union_of = [&](const std::shared_ptr<MemoryTable>& first,
                            const std::shared_ptr<MemoryTable>& second) {
    return Node(plan::UnionAllNode{
        .inputs = {branch(first), branch(second)}, .columns = {{x}, {x}}, .ids = {}, .span = {}});
  };
  std::vector<std::optional<int64_t>> expected;
  for (int pass = 0; pass < 2; ++pass) {
    for (int64_t v = 0; v < kParts * kRows; ++v) {
      if (v % 5 != 0) {
        expected.emplace_back(v);
      }
    }
  }
  for (arrow::internal::Executor* executor :
       {static_cast<arrow::internal::Executor*>(nullptr),
        static_cast<arrow::internal::Executor*>(pool.get())}) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "the pool");
    CheckDistinctUnion(executor);
    CheckPartIntersections(executor);
    CheckProjectedSetKeys(executor);
    CheckDifferenceCounts(executor);
    const auto result = Run(PlanOf(union_of(Table(), Table()), 1), executor);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_EQ(Int64Column(**result), expected);

    const auto later = Table();
    const auto limited = Run(
        PlanOf(Node(plan::LimitNode{.input = union_of(Table(), later), .limit = 4}), 1), executor);
    ASSERT_TRUE(limited.ok()) << limited.status().ToString();
    EXPECT_EQ(Int64Column(**limited), (std::vector<std::optional<int64_t>>{1, 2, 3, 4}));
    EXPECT_TRUE(later->scanned_parts().empty()) << "input 1 is never opened";

    const auto first = Table();
    const auto second = Table();
    first->FailPart(15);
    second->FailPart(2);
    const auto failed = Run(PlanOf(union_of(first, second), 1), executor);
    ASSERT_FALSE(failed.ok());
    EXPECT_EQ(failed.status().message(), "part 15 is broken") << "input 0's error, not input 1's";
  }
}

// The first failing part in part order decides the error; a part after the rows a LIMIT needs is
// never reported.
TEST_F(PartOperatorsTest, ErrorsFollowPartOrder) {
  const auto pool = Pool();
  for (arrow::internal::Executor* executor :
       {static_cast<arrow::internal::Executor*>(nullptr),
        static_cast<arrow::internal::Executor*>(pool.get())}) {
    const auto table = Table();
    table->FailPart(3);
    const auto aggregate = Node(plan::AggregateNode{
        .input = Scan(table),
        .aggregates = {
            {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt}}});
    const auto failed = Run(PlanOf(aggregate, 1), executor);
    EXPECT_TRUE(failed.status().IsIOError()) << failed.status().ToString();
    EXPECT_EQ(failed.status().message(), "part 3 is broken");

    const auto limit = Node(plan::LimitNode{.input = Scan(table), .limit = 2});
    const auto project =
        Node(plan::ProjectNode{.input = limit, .columns = {Column(0, "x", LogicalType::kBigInt)}});
    const auto limited = Run(PlanOf(project, 1), executor);
    ASSERT_TRUE(limited.ok()) << limited.status().ToString();
    EXPECT_EQ(Int64Column(**limited), (std::vector<std::optional<int64_t>>{0, 1}));
  }
}

// The upper bound for a sink that merges partial states is 4 * threads; for one that hands on
// each part's rows it is 2 * threads (docs/adr/0013-parallel-execution.md, amended
// 2026-10-22). Without an executor each part runs when it is reached.
TEST_F(PartOperatorsTest, MergingSinksKeepAWiderWindow) {
  const auto pool = Pool();
  const ExecContext pooled{.executor = pool.get(), .threads = kThreads};
  EXPECT_EQ(PartWindow(pooled), 2 * kThreads);
  EXPECT_EQ(MergeWindow(pooled), 4 * kThreads);
  const ExecContext serial{};
  EXPECT_EQ(PartWindow(serial), 1);
  EXPECT_EQ(MergeWindow(serial), 1);
}

// Which window each sink keeps, seen from the parts it opens: the consumer fills the window before
// it waits for the first part, and when that part fails, every part submitted with it still opens
// its scan before it sees the stop -- so the parts scanned are exactly the window's, whatever the
// timing.
TEST_F(PartOperatorsTest, EachSinkOpensItsWindowAheadOfAFailedFirstPart) {
  const auto pool = Pool();
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto y = Column(2, "y", LogicalType::kBigInt);
  const plan::AggregateCall count{
      .kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt};
  struct Shape {
    const char* name;
    std::function<plan::LogicalNodePtr(plan::LogicalNodePtr)> make;
    std::size_t width;
    int64_t window;
  };
  // Grouping that can route raw rows starts with one part per worker.
  constexpr int64_t kMergeWindow = int64_t{4} * kThreads;
  constexpr int64_t kPartWindow = int64_t{2} * kThreads;
  const std::vector<Shape> shapes = {
      {.name = "global aggregate",
       .make =
           [&](plan::LogicalNodePtr input) {
             return Node(plan::AggregateNode{.input = std::move(input), .aggregates = {count}});
           },
       .width = 1,
       .window = kMergeWindow},
      {.name = "grouped aggregate",
       .make =
           [&](plan::LogicalNodePtr input) {
             return Node(plan::GroupAggregateNode{
                 .input = std::move(input), .keys = {y}, .aggregates = {count}});
           },
       .width = 2,
       .window = kThreads},
      {.name = "grouped DOUBLE sum",
       .make =
           [&](plan::LogicalNodePtr input) {
             const plan::AggregateCall sum{.kind = plan::AggKind::kSum,
                                           .arg = Column(1, "d", LogicalType::kDouble),
                                           .type = LogicalType::kDouble};
             return Node(plan::GroupAggregateNode{
                 .input = std::move(input), .keys = {y}, .aggregates = {sum}});
           },
       .width = 2,
       .window = kMergeWindow},
      // COUNT(DISTINCT) of a column that is not the key: the two-level aggregation, whose sample
      // (here every part: they hold far fewer rows than a sample) runs in the same window.
      {.name = "two-level aggregate",
       .make =
           [&](plan::LogicalNodePtr input) {
             return Node(
                 plan::GroupAggregateNode{.input = std::move(input),
                                          .keys = {y},
                                          .aggregates = {{.kind = plan::AggKind::kCountDistinct,
                                                          .arg = x,
                                                          .type = LogicalType::kBigInt}}});
           },
       .width = 2,
       .window = kMergeWindow},
      {.name = "grouping sets",
       .make =
           [&](plan::LogicalNodePtr input) {
             return Node(plan::GroupingSetsNode{.input = std::move(input),
                                                .keys = {x, y},
                                                .sets = {{0, 1}, {1}, {}},
                                                .aggregates = {count}});
           },
       .width = 3,
       .window = kMergeWindow},
      {.name = "top-N",
       .make =
           [&](plan::LogicalNodePtr input) {
             const auto sort = Node(plan::SortNode{.input = std::move(input),
                                                   .keys = {{.column = y, .descending = true}}});
             return Node(plan::ProjectNode{
                 .input = Node(plan::LimitNode{.input = sort, .limit = 5}), .columns = {x}});
           },
       .width = 1,
       .window = kMergeWindow},
      {.name = "projection",
       .make =
           [&](plan::LogicalNodePtr input) {
             return Node(plan::ProjectNode{.input = std::move(input), .columns = {x}});
           },
       .width = 1,
       .window = kPartWindow},
  };
  for (const Shape& shape : shapes) {
    const auto table = Table();
    table->FailPart(0);
    const auto failed = Run(PlanOf(shape.make(Scan(table)), shape.width), pool.get());
    EXPECT_TRUE(failed.status().IsIOError()) << shape.name << ": " << failed.status().ToString();
    EXPECT_EQ(failed.status().message(), "part 0 is broken") << shape.name;
    std::vector<int64_t> window(static_cast<std::size_t>(std::min(shape.window, kParts)));
    std::ranges::iota(window, int64_t{0});
    EXPECT_EQ(table->scanned_parts(), window) << shape.name;
  }

  // Fail as Next() first uses the feedback from the first accepted part. With three-row batches
  // a seven-row part routes four rows and keeps its narrow target. A seven-row batch leaves no
  // rows to route, so sixteen parts may already have been submitted beyond part zero.
  for (const int batch_size : {3, 7}) {
    SCOPED_TRACE(batch_size);
    const auto table = Table();
    table->FailPart(1);
    const auto grouped =
        Node(plan::GroupAggregateNode{.input = Scan(table), .keys = {y}, .aggregates = {count}});
    const auto failed = Run(PlanOf(grouped, 2), pool.get(), batch_size);
    ASSERT_TRUE(failed.status().IsIOError()) << failed.status().ToString();
    EXPECT_EQ(failed.status().message(), "part 1 is broken");
    const int64_t scanned = 1 + (batch_size == 3 ? kThreads : kMergeWindow);
    std::vector<int64_t> expected(Narrow<std::size_t>(scanned));
    std::ranges::iota(expected, int64_t{0});
    EXPECT_EQ(table->scanned_parts(), expected);
  }
}

// Whether two tables hold the same values in the same order, NaN equal to NaN.
bool SameRows(const arrow::Table& a, const arrow::Table& b) {
  if (!a.schema()->Equals(*b.schema()) || a.num_rows() != b.num_rows()) {
    return false;
  }
  const auto options = arrow::EqualOptions::Defaults().nans_equal(true);
  for (int c = 0; c < a.num_columns(); ++c) {
    if (!a.column(c)->Equals(*b.column(c), options)) {
      return false;
    }
  }
  return true;
}

// The rows of a table sorted by all its columns, for comparing results whose row order SQL
// leaves open.
std::shared_ptr<arrow::Table> SortedRows(const std::shared_ptr<arrow::Table>& table) {
  std::vector<arrow::compute::SortKey> keys;
  for (const auto& field : table->schema()->fields()) {
    keys.emplace_back(field->name());
  }
  const auto indices = arrow::compute::SortIndices(arrow::Datum(table),
                                                   arrow::compute::SortOptions(std::move(keys)));
  EXPECT_TRUE(indices.ok()) << indices.status().ToString();
  const auto sorted = arrow::compute::Take(table, *indices);
  EXPECT_TRUE(sorted.ok()) << sorted.status().ToString();
  return sorted->table();
}

// Grouping runs per part and merges the parts' groups in part order; sorting reads the part union.
// Both give the same result on any number of threads, byte for byte, and the serial operators'
// rows (the group order follows the parts' batches, which SQL leaves open).
TEST_F(PartOperatorsTest, GroupingAndSortingReadThePartsInOrder) {
  const auto pool = Pool();
  const auto y = Column(2, "y", LogicalType::kBigInt);
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto grouped = [&](const plan::LogicalNodePtr& input) {
    return Node(plan::GroupAggregateNode{
        .input = input,
        .keys = {y},
        .aggregates = {
            {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt}}});
  };
  const auto sorted = [&](const plan::LogicalNodePtr& input) {
    const auto sort =
        Node(plan::SortNode{.input = input, .keys = {{.column = y, .descending = true}}});
    const auto top = Node(plan::LimitNode{.input = sort, .limit = 30});
    return Node(plan::ProjectNode{.input = top, .columns = {x}});
  };
  const auto same_as_serial = [&](const auto& shape, std::size_t width, bool ordered) {
    const auto serial = Run(PlanOf(shape(Scan(Table(/*split=*/false))), width), nullptr);
    ASSERT_TRUE(serial.ok()) << serial.status().ToString();
    const auto one_thread = Run(PlanOf(shape(Scan(Table())), width), nullptr);
    ASSERT_TRUE(one_thread.ok()) << one_thread.status().ToString();
    const auto four_threads = Run(PlanOf(shape(Scan(Table())), width), pool.get());
    ASSERT_TRUE(four_threads.ok()) << four_threads.status().ToString();
    EXPECT_TRUE((*four_threads)->Equals(**one_thread)) << (*four_threads)->ToString();
    if (ordered) {
      EXPECT_TRUE((*one_thread)->Equals(**serial)) << (*one_thread)->ToString();
    } else {
      EXPECT_TRUE(SortedRows(*one_thread)->Equals(*SortedRows(*serial)));
    }
  };
  same_as_serial(grouped, 2, /*ordered=*/false);
  same_as_serial(sorted, 1, /*ordered=*/true);
}

// ---- GROUP BY per part ----

// A table of `parts` parts: key k (DOUBLE, with -0.0, 0.0 and NaNs of both signs, and NULL),
// group g (BIGINT, NULL every seventh row), s (VARCHAR) and v (BIGINT).
std::shared_ptr<MemoryTable> GroupingTable(bool split) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::float64()), arrow::field("g", arrow::int64()),
                     arrow::field("s", arrow::binary()), arrow::field("v", arrow::int64()),
                     arrow::field("d", arrow::float64())});
  const std::vector<double> doubles = {-0.0, 1.5, 0.0, std::nan(""), -std::nan(""), 2.5, 1.5};
  arrow::RecordBatchVector batches;
  for (int64_t part = 0; part < 12; ++part) {
    arrow::DoubleBuilder k;
    std::vector<std::optional<int64_t>> g;
    std::vector<std::optional<std::string>> str;
    std::vector<std::optional<int64_t>> v;
    arrow::DoubleBuilder d;
    const int64_t rows = part % 4 == 3 ? 0 : 9;  // some parts are empty
    for (int64_t i = 0; i < rows; ++i) {
      const int64_t row = (part * 9) + i;
      EXPECT_TRUE(
          (row % 11 == 0 ? k.AppendNull() : k.Append(doubles[static_cast<std::size_t>(row % 7)]))
              .ok());
      g.push_back(row % 7 == 0 ? std::nullopt : std::optional<int64_t>((row * 5) % 13));
      str.emplace_back(std::string(1, static_cast<char>('a' + (row % 5))));
      v.emplace_back(row);
      EXPECT_TRUE(d.Append(static_cast<double>(row) * 0.1).ok());  // sums round by order
    }
    batches.push_back(
        arrow::RecordBatch::Make(schema, rows,
                                 {k.Finish().ValueOrDie(), Int64s(g), testing::Strings(str),
                                  Int64s(v), d.Finish().ValueOrDie()}));
  }
  if (!split) {
    auto combined = arrow::Table::FromRecordBatches(schema, batches).ValueOrDie();
    auto one = combined->CombineChunksToBatch().ValueOrDie();
    return std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{one}, false);
  }
  return std::make_shared<MemoryTable>(schema, std::move(batches), true);
}

// Exercise all grouping policies with the same workers already used for the part-order test.
void CheckLocalGroupLayouts(arrow::internal::Executor* pool) {
  const auto table = GroupingTable(true);
  const auto k = Column(0, "k", LogicalType::kDouble);
  const auto g = Column(1, "g", LogicalType::kBigInt);
  const auto str = Column(2, "s", LogicalType::kVarchar);
  const auto v = Column(3, "v", LogicalType::kBigInt);
  const std::vector<plan::AggregateCall> calls = {
      {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt},
      {.kind = plan::AggKind::kSum, .arg = v, .type = LogicalType::kHugeInt}};
  const PartPipeline pipeline =
      [table, group = g](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
    auto scan = std::make_unique<TableScanOperator>(table, std::vector<int>{0, 1, 2, 3}, part);
    return std::make_unique<FilterOperator>(
        std::move(scan),
        std::vector<plan::Predicate>{testing::Compare(group, plan::CompareOp::kGe, BigInt(4))});
  };
  struct Case {
    std::vector<plan::BoundColumn> keys;
    std::vector<plan::AggregateCall> calls;
    std::optional<PartitionTopN> top_n;
    bool eligible;
  };
  const std::vector<Case> cases = {
      {.keys = {g, k, v}, .calls = calls, .top_n = std::nullopt, .eligible = true},
      {.keys = {g}, .calls = calls, .top_n = std::nullopt, .eligible = true},
      {.keys = {str}, .calls = calls, .top_n = std::nullopt, .eligible = false},
      {.keys = {g},
       .calls = {{.kind = plan::AggKind::kMin, .arg = str, .type = LogicalType::kVarchar}},
       .top_n = std::nullopt,
       .eligible = false},
      {.keys = {g},
       .calls = calls,
       .top_n =
           PartitionTopN{.keys = {{.column = Column(0, "g", LogicalType::kBigInt)}}, .keep = 1},
       .eligible = false}};
  for (const auto& c : cases) {
    SCOPED_TRACE(c.keys.front().name);
    const GroupAggregateOperator schema_source(pipeline(0).ValueOrDie(), c.keys, c.calls);
    const auto run = [&](LocalGroupLayout layout, arrow::internal::Executor* executor,
                         MemoryBudget& memory, ProfileNode& profile) {
      PartGroupAggregateOperator op(pipeline, table->num_parts(), 4, c.keys, c.calls,
                                    schema_source.output_schema(), c.top_n, layout);
      op.set_profile(&profile);
      return Drain(op, {.pool = &memory,
                        .batch_size = 4,
                        .executor = executor,
                        .threads = executor == nullptr ? 1 : kThreads,
                        .budget = &memory});
    };
    MemoryBudget reference_memory(std::nullopt);
    ProfileNode reference_profile;
    const auto expected =
        run(LocalGroupLayout::kAdaptive, nullptr, reference_memory, reference_profile);
    ASSERT_TRUE(expected.ok()) << expected.status();
    ASSERT_GT((*expected)->num_rows(), 0);
    for (auto* executor : {static_cast<arrow::internal::Executor*>(nullptr), pool}) {
      for (auto layout : {LocalGroupLayout::kSingle, LocalGroupLayout::kPartitioned,
                          LocalGroupLayout::kCardinality}) {
        MemoryBudget memory(std::nullopt);
        ProfileNode profile;
        {
          const auto result = run(layout, executor, memory, profile);
          // Both tables have survived Close and destruction of their producing operator.
          ASSERT_TRUE(result.ok()) << result.status();
          ASSERT_TRUE(SameRows(**result, **expected));
          if (c.keys.size() == 3) {
            const auto got = (*result)->CombineChunksToBatch().ValueOrDie()->column(1);
            const auto wanted = (*expected)->CombineChunksToBatch().ValueOrDie()->column(1);
            for (int64_t i = 0; i < got->length(); ++i) {
              if (got->IsValid(i)) {
                EXPECT_EQ(std::bit_cast<std::uint64_t>(
                              static_cast<const arrow::DoubleArray&>(*got).Value(i)),
                          std::bit_cast<std::uint64_t>(
                              static_cast<const arrow::DoubleArray&>(*wanted).Value(i)));
              }
            }
          }
        }
        EXPECT_EQ(MetricValue(profile, "single_local_parts"),
                  c.eligible && layout != LocalGroupLayout::kPartitioned ? table->num_parts() : 0);
        EXPECT_EQ(MetricValue(profile, "partitioned_local_parts"),
                  c.eligible && layout == LocalGroupLayout::kPartitioned ? table->num_parts() : 0);
        EXPECT_EQ(MetricValue(profile, "hybrid_local_parts"),
                  c.eligible && layout == LocalGroupLayout::kCardinality ? table->num_parts() : 0);
        EXPECT_EQ(MetricValue(profile, "promoted_local_parts"), 0);
        EXPECT_EQ(memory.bytes_allocated(), 0);
      }
    }
  }
}

// Finish the first scheduling window before the caller examines part 0's injected OOM.
// Later submissions use the existing pool so the merge lanes run normally.
class CompleteFirstWindow final : public arrow::internal::Executor {
 public:
  CompleteFirstWindow(arrow::internal::Executor* pool, int64_t parts)
      : pool_(pool), parts_(parts) {}
  int GetCapacity() override { return pool_->GetCapacity(); }

 protected:
  arrow::Status SpawnReal(arrow::internal::TaskHints hints, arrow::internal::FnOnce<void()> task,
                          arrow::StopToken stop, StopCallback&& callback) override {
    if (spawns_++ < parts_) {
      std::move(task)();
      return arrow::Status::OK();
    }
    return pool_->Spawn(hints, std::move(task), std::move(stop), std::move(callback));
  }

 private:
  arrow::internal::Executor* pool_;
  int64_t parts_;
  std::atomic<int64_t> spawns_ = 0;
};

// After part 0 fails, the scheduler discards both a bypass and a successful reduction.
// Each later part contributes to the profile only once, when its replay is accepted.
void CheckDedupProfileAfterRetry(arrow::internal::Executor* pool) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto unique = arrow::RecordBatch::Make(schema, 2, {Int64s({1, 2})});
  constexpr int64_t kRepeated = 16384;
  const auto repeated = arrow::RecordBatch::Make(
      schema, kRepeated, {Int64s(std::vector<std::optional<int64_t>>(kRepeated, 3))});
  std::array<std::atomic<int>, 3> attempts{};
  const PartPipeline pipeline = [&](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
    const auto attempt = ++attempts.at(Narrow<std::size_t>(part));
    if (part == 0 && attempt == 1) {
      return arrow::Status::OutOfMemory("retry with a narrower window");
    }
    std::vector<Batch> batches;
    if (part != 0) {
      batches.push_back({.data = part == 1 ? unique : repeated});
    }
    return std::make_unique<testing::ScriptedSource>(schema, std::move(batches));
  };
  CompleteFirstWindow executor(pool, 3);
  ProfileNode profile;
  PartUnionOperator op(pipeline, 3, schema, std::nullopt, {0});
  op.set_profile(&profile);
  const auto result =
      Drain(op, {.pool = arrow::default_memory_pool(), .executor = &executor, .threads = kThreads});
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(Int64Column(**result, 0), (std::vector<std::optional<int64_t>>{1, 2, 3}));
  for (const auto& count : attempts) {
    EXPECT_EQ(count.load(), 2);
  }
  EXPECT_EQ(MetricValue(profile, "local_distinct_parts_bypassed"), 1);
  EXPECT_EQ(MetricValue(profile, "local_distinct_rows_removed"), kRepeated - 1);
}

// A low-cardinality part and the prefix of a promoted part share keys. Both handoffs must
// reach the same destination partitions and retain the ordinary part order.
void CheckMixedCardinalityParts(arrow::internal::Executor* pool) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto output = arrow::schema({schema->field(0), arrow::field("n", arrow::int64())});
  const auto k = Column(0, "k", LogicalType::kBigInt);
  const plan::AggregateCall count{.kind = plan::AggKind::kCountStar, .type = LogicalType::kBigInt};
  constexpr int64_t kFirstBatch = int64_t{kLocalPromotionGroups} + 1;
  std::vector<std::optional<int64_t>> keys;
  keys.reserve(Narrow<std::size_t>(kFirstBatch + 2));
  for (int64_t i = 0; i < kFirstBatch; ++i) {
    keys.emplace_back(i);
  }
  keys.emplace_back(0);
  keys.emplace_back(kFirstBatch - 1);
  const auto table = std::make_shared<MemoryTable>(
      schema,
      arrow::RecordBatchVector{
          arrow::RecordBatch::Make(schema, 3, {Int64s({0, 1, kFirstBatch - 1})}),
          arrow::RecordBatch::Make(schema, kFirstBatch + 2, {Int64s(keys)})},
      true);
  CompleteFirstWindow replay(pool, table->num_parts());
  const auto run = [&](LocalGroupLayout layout, arrow::internal::Executor* executor,
                       MemoryBudget& memory, ProfileNode& profile) {
    bool fail_first = executor == &replay;
    const PartPipeline pipeline = [&](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
      if (part == 0 && std::exchange(fail_first, false)) {
        return arrow::Status::OutOfMemory("retry the first local table");
      }
      return std::make_unique<TableScanOperator>(table, std::vector<int>{0}, part);
    };
    PartGroupAggregateOperator op(pipeline, table->num_parts(), 1, {k}, {count}, output,
                                  std::nullopt, layout);
    op.set_profile(&profile);
    return Drain(op, {.pool = &memory,
                      .batch_size = kFirstBatch,
                      .executor = executor,
                      .threads = executor == nullptr ? 1 : kThreads,
                      .budget = &memory});
  };
  MemoryBudget reference_memory(std::nullopt);
  ProfileNode reference_profile;
  const auto expected =
      run(LocalGroupLayout::kSingle, nullptr, reference_memory, reference_profile);
  ASSERT_TRUE(expected.ok()) << expected.status();
  ASSERT_EQ((*expected)->num_rows(), kFirstBatch);
  for (arrow::internal::Executor* executor :
       std::array<arrow::internal::Executor*, 3>{nullptr, pool, &replay}) {
    const auto previous_scans = std::ranges::count(table->scanned_parts(), 1);
    MemoryBudget memory(std::nullopt);
    ProfileNode profile;
    {
      const auto result = run(LocalGroupLayout::kCardinality, executor, memory, profile);
      ASSERT_TRUE(result.ok()) << result.status();
      EXPECT_TRUE(SameRows(**result, **expected));
    }
    // On replay the promoted part completed two scans. Only its accepted result contributes.
    EXPECT_EQ(std::ranges::count(table->scanned_parts(), 1) - previous_scans,
              executor == &replay ? 2 : 1);
    EXPECT_EQ(MetricValue(profile, "local_rows"), kFirstBatch + 5);
    EXPECT_EQ(MetricValue(profile, "local_groups"), kFirstBatch + 3);
    EXPECT_EQ(MetricValue(profile, "hybrid_local_parts"), 2);
    EXPECT_EQ(MetricValue(profile, "single_local_parts"), 1);
    EXPECT_EQ(MetricValue(profile, "partitioned_local_parts"), 1);
    EXPECT_EQ(MetricValue(profile, "promoted_local_parts"), 1);
    EXPECT_EQ(MetricValue(profile, "promoted_groups"), kFirstBatch);
    EXPECT_EQ(memory.bytes_allocated(), 0);
  }
}

TEST_F(PartOperatorsTest, OrderedSumReplaysDisorderAndMemoryRefusalButPropagatesScanErrors) {
  const auto table = Table();
  const auto key = Column(0, "x", LogicalType::kBigInt);
  const plan::AggregateCall sum{
      .kind = plan::AggKind::kSum, .arg = key, .type = LogicalType::kHugeInt};
  enum class Fault { kBoundary, kMemory, kRead };
  for (const auto fault : {Fault::kBoundary, Fault::kMemory, Fault::kRead}) {
    // Run serially so the one-shot failure is deterministic. At part two the first two
    // parts have already contributed interior groups and a pending boundary.
    bool failed = false;
    const PartPipeline pipeline = [&](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
      if (fault == Fault::kBoundary && (part == 2 || part == 3)) {
        part = 5 - part;  // ordered parts in the wrong order, even on replay
      } else if (part == 2 && !failed) {
        failed = true;
        if (fault == Fault::kRead) {
          return arrow::Status::IOError("read failed");
        }
        return arrow::Status::OutOfMemory("part refused");
      }
      return std::make_unique<TableScanOperator>(table, std::vector<int>{0}, part);
    };
    const GroupAggregateOperator serial(pipeline(0).ValueOrDie(), {key}, {sum});
    PartGroupAggregateOperator op(pipeline, table->num_parts(), 1, {key}, {sum},
                                  serial.output_schema());
    op.AllowOrderedSum();
    ProfileNode profile;
    op.set_profile(&profile);
    std::atomic<bool> used = false;
    const auto actual = Drain(op, {.multi_part_grouping_used = &used});
    EXPECT_FALSE(used.load());
    if (fault == Fault::kRead) {
      EXPECT_TRUE(actual.status().IsIOError());
      EXPECT_EQ(MetricValue(profile, "ordered_sum_fallback"), 0);
      continue;
    }
    ASSERT_TRUE(actual.ok()) << actual.status();
    EXPECT_EQ(MetricValue(profile, "ordered_sum_fallback"), 1);
    PartGroupAggregateOperator ordinary(pipeline, table->num_parts(), 1, {key}, {sum},
                                        serial.output_schema());
    const auto expected = Drain(ordinary, {});
    ASSERT_TRUE(expected.ok()) << expected.status();
    EXPECT_TRUE((*actual)->Equals(**expected));
  }
}

TEST_F(PartOperatorsTest, MultiPartGroupingCapacityRefusalCanBeRetried) {
  constexpr int64_t kRowsPerPart = 1024;
  constexpr int64_t kScenarioParts = 133;
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto key = Column(0, "k", LogicalType::kBigInt);
  const plan::AggregateCall sum{
      .kind = plan::AggKind::kSum, .arg = key, .type = LogicalType::kHugeInt};
  const auto keys = Int64s(std::vector<std::optional<int64_t>>(kRowsPerPart, 1));
  const auto batch = arrow::RecordBatch::Make(schema, kRowsPerPart, {keys});
  const auto table =
      std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector(kScenarioParts, batch), true);
  const auto capacity = arrow::Status::CapacityError("test capacity refusal");
  const PartPipeline pipeline = [&](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
    if (part == 4) {
      return capacity;
    }
    return std::make_unique<TableScanOperator>(table, std::vector<int>{0}, part);
  };
  const GroupAggregateOperator serial(pipeline(0).ValueOrDie(), {key}, {sum});
  ProfileNode profile;
  PartGroupAggregateOperator op(pipeline, kScenarioParts, 1, {key}, {sum}, serial.output_schema());
  op.set_profile(&profile);
  std::atomic<bool> used = false;
  EXPECT_EQ(Drain(op, {.multi_part_grouping_used = &used}).status(), capacity);
  EXPECT_TRUE(used.load());
  EXPECT_EQ(MetricValue(profile, "group_task_retries"), 1);
}

void CheckMultiPartGrouping(arrow::internal::Executor* executor) {
  constexpr int64_t kPartRows = 1024;
  constexpr int64_t kSample = 4;
  constexpr int64_t kStride = 32;
  constexpr int64_t kScenarioParts = kSample + (int64_t{4} * kThreads * kStride) + 5;
  constexpr int64_t kLimit = int64_t{32} * 1024 * 1024;
  constexpr int64_t kFailedPart = kSample + kStride + 1;
  constexpr int64_t kAheadPart = kSample + (2 * kStride);
  const auto decimal = LogicalType::Decimal(12, 2);
  const auto schema = arrow::schema(
      {arrow::field("k", arrow::int64()), arrow::field("a", arrow::int64()),
       arrow::field("b", arrow::int32()), arrow::field("c", arrow::int16()),
       arrow::field("d", arrow::uint16()), arrow::field("e", plan::ToArrow(decimal))});
  const auto key = Column(0, "k", LogicalType::kBigInt);
  const std::vector<plan::AggregateCall> sums = {{.kind = plan::AggKind::kSum,
                                                  .arg = Column(1, "a", LogicalType::kBigInt),
                                                  .type = LogicalType::kHugeInt},
                                                 {.kind = plan::AggKind::kSum,
                                                  .arg = Column(2, "b", LogicalType::kInteger),
                                                  .type = LogicalType::kHugeInt},
                                                 {.kind = plan::AggKind::kSum,
                                                  .arg = Column(3, "c", LogicalType::kSmallInt),
                                                  .type = LogicalType::kHugeInt},
                                                 {.kind = plan::AggKind::kSum,
                                                  .arg = Column(4, "d", LogicalType::kUSmallInt),
                                                  .type = LogicalType::kHugeInt},
                                                 {.kind = plan::AggKind::kSum,
                                                  .arg = Column(5, "e", decimal),
                                                  .type = LogicalType::Decimal(38, 2)}};
  std::vector<std::optional<int64_t>> keys;
  arrow::Int64Builder a;
  arrow::Int32Builder b;
  arrow::Int16Builder c;
  arrow::UInt16Builder d;
  arrow::Decimal64Builder e(plan::ToArrow(decimal));
  for (int16_t i = 0; i < kPartRows; ++i) {
    keys.emplace_back(i % 11 == 0 ? std::nullopt : std::optional<int64_t>(i % 7));
    const bool null = i % 7 == 0 || i % 5 == 0;
    ASSERT_TRUE((null ? a.AppendNull() : a.Append(i - 700)).ok());
    ASSERT_TRUE((null ? b.AppendNull() : b.Append(i - 600)).ok());
    ASSERT_TRUE((null ? c.AppendNull() : c.Append(i)).ok());
    ASSERT_TRUE((null ? d.AppendNull() : d.Append(Narrow<std::uint16_t>(i))).ok());
    ASSERT_TRUE((null ? e.AppendNull() : e.Append(arrow::Decimal64(i - 500))).ok());
  }
  const auto dense = arrow::RecordBatch::Make(
      schema, kPartRows,
      {Int64s(keys), a.Finish().ValueOrDie(), b.Finish().ValueOrDie(), c.Finish().ValueOrDie(),
       d.Finish().ValueOrDie(), e.Finish().ValueOrDie()});
  enum class Scenario {
    kReuse,
    kSampleDisjoint,
    kSampleShort,
    kSamplePressure,
    kTailDistinct,
    kTaskPressure,
    kTaskRefusal
  };
  for (auto scenario : {Scenario::kReuse, Scenario::kSampleDisjoint, Scenario::kSampleShort,
                        Scenario::kSamplePressure, Scenario::kTailDistinct, Scenario::kTaskPressure,
                        Scenario::kTaskRefusal}) {
    SCOPED_TRACE(static_cast<int>(scenario));
    arrow::RecordBatchVector parts(kScenarioParts, dense);
    if (scenario == Scenario::kReuse) {
      std::fill_n(parts.begin() + kSample, kStride, dense->Slice(0, 0));
    }
    if (scenario == Scenario::kSampleDisjoint || scenario == Scenario::kSampleShort) {
      for (int64_t part = 0; part < kSample; ++part) {
        auto& batch = parts[Narrow<std::size_t>(part)];
        batch = scenario == Scenario::kSampleShort
                    ? dense->Slice(0, 256)
                    : dense
                          ->SetColumn(0, schema->field(0),
                                      Int64s(std::vector<std::optional<int64_t>>(kPartRows, part)))
                          .ValueOrDie();
      }
    }
    if (scenario == Scenario::kTailDistinct) {
      for (int64_t part = kSample; part < kSample + kStride; ++part) {
        std::vector<std::optional<int64_t>> unique;
        unique.reserve(kPartRows);
        for (int64_t row = 0; row < kPartRows; ++row) {
          unique.emplace_back((part * kPartRows) + row);
        }
        parts[Narrow<std::size_t>(part)] =
            dense->SetColumn(0, schema->field(0), Int64s(unique)).ValueOrDie();
      }
    }
    const auto table = std::make_shared<MemoryTable>(schema, std::move(parts), true);
    std::array<std::atomic<int>, kScenarioParts> visits{};
    const auto rejected_read = std::make_shared<std::atomic<bool>>(false);
    const auto replay_read = std::make_shared<std::atomic<bool>>(false);
    std::latch ahead(1);
    MemoryBudget memory(kLimit);
    MemoryReservation pressure;
    pressure.Reset(&memory);
    std::atomic<bool> used = false;
    const auto run = [&](ProfileNode& profile, std::atomic<bool>* enabled) {
      const PartPipeline pipeline = [&](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
        if (enabled != nullptr) {
          const auto visit = ++visits.at(Narrow<std::size_t>(part));
          if (scenario == Scenario::kTailDistinct && part == kSample) {
            TableScanOperator::KeyScan key_scan{
                .filter = nullptr, .probe_setting_read = visit == 1 ? rejected_read : replay_read};
            return std::make_unique<TableScanOperator>(
                table, std::vector<int>{0, 1, 2, 3, 4, 5}, part, std::nullopt,
                std::vector<plan::Predicate>{}, std::move(key_scan));
          }
          if (scenario == Scenario::kTaskRefusal && visit == 1) {
            if (part == kAheadPart) {
              ahead.count_down();
            }
            if (part == kFailedPart) {
              ahead.wait();  // A later task is already running when the budget refuses this one.
              auto allocation = arrow::AllocateBuffer(kLimit, &memory);
              return allocation.ok() ? arrow::Status::Invalid("expected a budget refusal")
                                     : allocation.status();
            }
          }
          if ((scenario == Scenario::kSamplePressure && part == kSample - 1) ||
              (scenario == Scenario::kTaskPressure && part == kSample)) {
            ARROW_RETURN_NOT_OK(pressure.Resize((kLimit / 2) + 1));
          }
        }
        return std::make_unique<TableScanOperator>(table, std::vector<int>{0, 1, 2, 3, 4, 5}, part);
      };
      const GroupAggregateOperator serial(
          std::make_unique<TableScanOperator>(table, std::vector<int>{0, 1, 2, 3, 4, 5}, 0), {key},
          sums);
      PartGroupAggregateOperator op(pipeline, kScenarioParts, schema->num_fields(), {key}, sums,
                                    serial.output_schema());
      op.set_profile(&profile);
      return Drain(op, {.pool = &memory,
                        .executor = executor,
                        .threads = kThreads,
                        .budget = &memory,
                        .multi_part_grouping_used = enabled});
    };
    ProfileNode baseline(true);
    ProfileNode profile(true);
    {
      const auto expected = run(baseline, nullptr);
      ASSERT_TRUE(expected.ok()) << expected.status();
      const auto result = run(profile, &used);
      ASSERT_TRUE(result.ok()) << result.status();
      EXPECT_TRUE((*result)->Equals(**expected));
      if (scenario == Scenario::kTaskRefusal) {
        EXPECT_EQ(visits[kSample].load(), 1);
        EXPECT_EQ(visits[kFailedPart - 1].load(), 2);
        EXPECT_EQ(visits[kAheadPart].load(), 2);
      } else if (scenario == Scenario::kTailDistinct) {
        EXPECT_EQ(visits[kSample].load(), 2);
        EXPECT_FALSE(rejected_read->load());
        EXPECT_TRUE(replay_read->load());
        EXPECT_TRUE(
            std::ranges::all_of(visits, [](const auto& count) { return count.load() >= 1; }));
      } else {
        EXPECT_TRUE(
            std::ranges::all_of(visits, [](const auto& count) { return count.load() == 1; }));
      }
    }
    pressure.Release();
    EXPECT_EQ(memory.bytes_allocated(), 0);
    const bool reuse = scenario == Scenario::kReuse || scenario == Scenario::kTailDistinct ||
                       scenario == Scenario::kTaskPressure || scenario == Scenario::kTaskRefusal;
    EXPECT_EQ(used.load(), reuse);
    testing::ExpectRuntimeChoice(baseline, "group_tasks", "speculation_disabled",
                                 plan::TraceOutcome::kRejected);
    testing::ExpectRuntimeChoice(profile, "group_tasks", "sample", plan::TraceOutcome::kApplied,
                                 {{"sample_parts", kSample}});
    if (reuse) {
      testing::ExpectRuntimeChoice(profile, "group_tasks", "combine", plan::TraceOutcome::kApplied,
                                   {{"task_parts", kStride}});
    }
    EXPECT_EQ(MetricValue(profile, "group_parts_per_task"), reuse ? kStride : 0);
    EXPECT_EQ(MetricValue(profile, "group_task_retries"),
              scenario == Scenario::kTaskRefusal ? 1 : 0);
    const bool downgraded =
        scenario == Scenario::kTailDistinct || scenario == Scenario::kTaskPressure;
    EXPECT_EQ(MetricValue(profile, "group_task_downgrades"), downgraded ? 1 : 0);
    if (scenario == Scenario::kSampleDisjoint) {
      EXPECT_EQ(MetricValue(profile, "group_sample_local_groups"), kSample);
      EXPECT_EQ(MetricValue(profile, "group_sample_groups"), kSample);
    }
    if (scenario == Scenario::kSampleShort || scenario == Scenario::kSamplePressure) {
      EXPECT_EQ(MetricValue(profile, "group_sample_rows"),
                kSample * (scenario == Scenario::kSampleShort ? 256 : kPartRows));
      EXPECT_EQ(MetricValue(profile, "group_sample_groups"), 0);
      EXPECT_EQ(MetricValue(profile, "wide_scan_parts"), kScenarioParts - 1);
    }
  }
}

// PartsOf can prune every part before Open. None of the grouping policies needs an index.
TEST_F(PartOperatorsTest, FullyPrunedGroupingNeedsNoQueryMemory) {
  const PartPipeline pipeline = [](int64_t) -> arrow::Result<std::unique_ptr<Operator>> {
    return arrow::Status::Invalid("unexpected scan of a pruned part");
  };
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("n", arrow::int64())});
  const auto key = Column(0, "k", LogicalType::kBigInt);
  const plan::AggregateCall count{
      .kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt};
  for (auto layout : {LocalGroupLayout::kAdaptive, LocalGroupLayout::kSingle,
                      LocalGroupLayout::kPartitioned, LocalGroupLayout::kCardinality}) {
    MemoryBudget memory(0);
    PartGroupAggregateOperator op(pipeline, 0, 1, {key}, {count}, schema, std::nullopt, layout);
    const auto empty = Drain(op, {.pool = &memory, .budget = &memory});
    ASSERT_TRUE(empty.ok()) << empty.status();
    EXPECT_EQ((*empty)->num_rows(), 0);
    EXPECT_EQ(memory.max_memory(), 0);
    if (layout != LocalGroupLayout::kAdaptive) {
      const auto part =
          PartGrouper::Make({key}, {count}, 1, {.pool = &memory, .budget = &memory}, layout);
      EXPECT_TRUE(part.status().IsOutOfMemory()) << part.status();
      EXPECT_EQ(memory.bytes_allocated(), 0);
    }
  }
}

// Flush a full chunk on a worker and fill another from small parts on the consumer.
// The final key spans an empty part.
void CheckOrderedSumChunks(arrow::internal::Executor* pool) {
  constexpr int64_t kChunk = GroupTable::kMaxMergeChunk;
  constexpr int64_t kLast = (2 * kChunk) + 3;
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  std::vector<std::optional<int64_t>> keys(kLast + 1);
  std::ranges::iota(keys, int64_t{0});
  const auto rows = arrow::RecordBatch::Make(schema, kLast + 1, {Int64s(keys)});
  constexpr int64_t kLarge = kChunk + 4;
  constexpr int64_t kSmall = 1000;
  arrow::RecordBatchVector parts{rows->Slice(0, kLarge)};
  for (int64_t start = kLarge; start <= kLast; start += kSmall) {
    parts.push_back(rows->Slice(start, kSmall));
  }
  parts.push_back(rows->Slice(0, 0));
  parts.push_back(arrow::RecordBatch::Make(schema, 2, {Int64s({kLast, kLast})}));
  const auto table = std::make_shared<MemoryTable>(schema, std::move(parts), true);
  const PartPipeline pipeline = [table](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
    return std::make_unique<TableScanOperator>(table, std::vector<int>{0}, part);
  };
  const auto key = Column(0, "k", LogicalType::kBigInt);
  const plan::AggregateCall sum{
      .kind = plan::AggKind::kSum, .arg = key, .type = LogicalType::kHugeInt};
  const GroupAggregateOperator serial(pipeline(0).ValueOrDie(), {key}, {sum});
  arrow::ProxyMemoryPool backend(arrow::default_memory_pool());
  MemoryBudget memory(16 * 1024 * 1024, &backend);
  PartGroupAggregateOperator op(pipeline, table->num_parts(), 1, {key}, {sum},
                                serial.output_schema());
  op.AllowOrderedSum();
  std::atomic<bool> used = false;
  const auto result =
      Drain(op, {.executor = pool, .threads = kThreads, .multi_part_grouping_used = &used});
  ASSERT_TRUE(result.ok()) << result.status();
  ASSERT_TRUE(used.load());
  auto actual = Int64Column(**result);
  const auto last = std::ranges::find(actual, kLast);
  ASSERT_NE(last, actual.end());
  const auto total = (*result)->column(1)->GetScalar(last - actual.begin()).ValueOrDie();
  EXPECT_EQ(total->ToString(), std::to_string(3 * kLast));
  std::ranges::sort(actual);
  EXPECT_EQ(actual, keys);

  // The proxy counts only Arrow buffers. The budget must also cover the output vector,
  // including the slot whose batch has just moved to the caller.
  used = false;
  ExecContext ctx{.pool = &memory, .budget = &memory, .multi_part_grouping_used = &used};
  ASSERT_TRUE(op.Open(ctx).ok());
  {
    const auto first = op.Next();
    ASSERT_TRUE(first.ok()) << first.status();
    ASSERT_FALSE(first->end());
    ASSERT_TRUE(used.load());
    EXPECT_EQ(first->selected_rows(), kChunk);
    const auto remaining = op.ReadyBatches(kLast + 1, 1, kChunk);
    ASSERT_EQ(remaining, 2U);
    EXPECT_GE(memory.bytes_allocated() - backend.bytes_allocated(),
              Narrow<int64_t>((remaining + 1) * sizeof(arrow::RecordBatchVector::value_type)));
  }
  ASSERT_TRUE(op.Close().ok());
  EXPECT_EQ(memory.bytes_allocated(), 0);

  // Reopen the same operator and force the worker's first chunk to retry on the consumer.
  testing::WorkerFailingPool fail(&memory);
  used = false;
  {
    const auto retried = Drain(op, {.pool = &fail,
                                    .executor = pool,
                                    .threads = kThreads,
                                    .budget = &memory,
                                    .multi_part_grouping_used = &used});
    ASSERT_TRUE(retried.ok()) << retried.status();
    EXPECT_TRUE(used.load());
    EXPECT_GT(memory.part_retries(), 0);
    EXPECT_TRUE((*retried)->Equals(**result));
  }
  EXPECT_EQ(memory.bytes_allocated(), 0);
}

// Grouping per part and merging the parts in order gives the groups of one pass (as a set of
// rows) for every aggregate and key type, NULL keys, no keys and empty parts; the same rows in the
// same order on any number of threads; and a DOUBLE key keeps its spelling from the earliest part.
TEST_F(PartOperatorsTest, GroupingPerPartMergesInPartOrder) {
  const auto pool = Pool();
  CheckLocalGroupLayouts(pool.get());
  CheckOrderedSumChunks(pool.get());
  CheckMixedCardinalityParts(pool.get());
  CheckMultiPartGrouping(pool.get());
  const auto k = Column(0, "k", LogicalType::kDouble);
  const auto g = Column(1, "g", LogicalType::kBigInt);
  const auto str = Column(2, "s", LogicalType::kVarchar);
  const auto v = Column(3, "v", LogicalType::kBigInt);
  const std::vector<plan::AggregateCall> calls = {
      {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt},
      {.kind = plan::AggKind::kCount, .arg = g, .type = LogicalType::kBigInt},
      {.kind = plan::AggKind::kSum, .arg = v, .type = LogicalType::kHugeInt},
      {.kind = plan::AggKind::kMin, .arg = str, .type = LogicalType::kVarchar},
      {.kind = plan::AggKind::kMax, .arg = k, .type = LogicalType::kDouble},
      {.kind = plan::AggKind::kCountDistinct, .arg = str, .type = LogicalType::kBigInt}};
  for (const std::vector<plan::BoundColumn>& keys :
       {std::vector<plan::BoundColumn>{k}, std::vector<plan::BoundColumn>{g, str},
        std::vector<plan::BoundColumn>{}}) {
    const auto grouped = [&](const std::shared_ptr<MemoryTable>& table) {
      const auto scan =
          Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1, 2, 3}});
      return PlanOf(
          Node(plan::GroupAggregateNode{.input = scan, .keys = keys, .aggregates = calls}),
          keys.size() + calls.size());
    };
    const auto serial = Run(grouped(GroupingTable(false)), nullptr);
    ASSERT_TRUE(serial.ok()) << serial.status().ToString();
    const auto one_thread = Run(grouped(GroupingTable(true)), nullptr);
    ASSERT_TRUE(one_thread.ok()) << one_thread.status().ToString();
    const auto four_threads = Run(grouped(GroupingTable(true)), pool.get());
    ASSERT_TRUE(four_threads.ok()) << four_threads.status().ToString();
    EXPECT_TRUE(SameRows(**four_threads, **one_thread)) << keys.size();
    EXPECT_TRUE(SameRows(*SortedRows(*one_thread), *SortedRows(*serial)))
        << keys.size() << "\n"
        << (*one_thread)->ToString() << "\n"
        << (*serial)->ToString();
  }
  // Row 2 (0.0) comes before row 7 (-0.0), row 3 (NaN) before row 4 (-NaN): the groups keep the
  // first spelling.
  const auto scan =
      Node(plan::ScanNode{.table = GroupingTable(true), .table_name = "t", .fields = {0}});
  const auto result =
      Run(PlanOf(Node(plan::GroupAggregateNode{.input = scan,
                                               .keys = {Column(0, "k", LogicalType::kDouble)},
                                               .aggregates = {{.kind = plan::AggKind::kCountStar,
                                                               .arg = {},
                                                               .type = LogicalType::kBigInt}}}),
                 2),
          pool.get());
  ASSERT_TRUE(result.ok()) << result.status().ToString();
  const auto keys = (*result)->column(0);
  int zeros = 0;
  int nans = 0;
  for (const auto& chunk : keys->chunks()) {
    const auto& values = static_cast<const arrow::DoubleArray&>(*chunk);
    for (int64_t i = 0; i < values.length(); ++i) {
      if (values.IsNull(i)) {
        continue;
      }
      if (values.Value(i) == 0) {
        ++zeros;
        EXPECT_FALSE(std::signbit(values.Value(i))) << "0.0 comes first";
      }
      if (std::isnan(values.Value(i))) {
        ++nans;
        EXPECT_FALSE(std::signbit(values.Value(i))) << "NaN comes before -NaN";
      }
    }
  }
  EXPECT_EQ(zeros, 1);
  EXPECT_EQ(nans, 1);
}

TEST_F(PartOperatorsTest, GroupingErrorsFollowPartOrder) {
  const auto pool = Pool();
  for (arrow::internal::Executor* executor :
       {static_cast<arrow::internal::Executor*>(nullptr),
        static_cast<arrow::internal::Executor*>(pool.get())}) {
    const auto table = Table();
    table->FailPart(5);
    const auto grouped = Node(plan::GroupAggregateNode{
        .input = Scan(table),
        .keys = {Column(2, "y", LogicalType::kBigInt)},
        .aggregates = {
            {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt}}});
    const auto failed = Run(PlanOf(grouped, 2), executor);
    EXPECT_TRUE(failed.status().IsIOError()) << failed.status().ToString();
    EXPECT_EQ(failed.status().message(), "part 5 is broken");
  }
}

// A grouped DOUBLE SUM or AVG adds per part, then the parts in order: the same bytes on any number
// of threads, and one running sum up to rounding.
TEST_F(PartOperatorsTest, GroupedDoubleSumsAddPerPart) {
  const auto pool = Pool();
  const auto d = Column(4, "d", LogicalType::kDouble);
  const auto grouped = [&](const std::shared_ptr<MemoryTable>& table) {
    const auto scan =
        Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1, 2, 3, 4}});
    return PlanOf(
        Node(plan::GroupAggregateNode{
            .input = scan,
            .keys = {Column(1, "g", LogicalType::kBigInt)},
            .aggregates = {{.kind = plan::AggKind::kSum, .arg = d, .type = LogicalType::kDouble},
                           {.kind = plan::AggKind::kAvg, .arg = d, .type = LogicalType::kDouble}}}),
        3);
  };
  const auto serial = Run(grouped(GroupingTable(false)), nullptr);
  const auto one_thread = Run(grouped(GroupingTable(true)), nullptr);
  const auto four_threads = Run(grouped(GroupingTable(true)), pool.get());
  ASSERT_TRUE(serial.ok() && one_thread.ok() && four_threads.ok());
  EXPECT_TRUE(SameRows(**four_threads, **one_thread));
  // Per key, the sums agree with the running sums up to rounding.
  const auto sums_by_key = [](const arrow::Table& table) {
    std::map<std::optional<int64_t>, std::pair<double, double>> out;
    const auto combined = table.CombineChunksToBatch().ValueOrDie();
    const auto& keys = static_cast<const arrow::Int64Array&>(*combined->column(0));
    const auto& sums = static_cast<const arrow::DoubleArray&>(*combined->column(1));
    const auto& avgs = static_cast<const arrow::DoubleArray&>(*combined->column(2));
    for (int64_t i = 0; i < combined->num_rows(); ++i) {
      out[keys.IsNull(i) ? std::nullopt : std::optional(keys.Value(i))] = {sums.Value(i),
                                                                           avgs.Value(i)};
    }
    return out;
  };
  const auto parts = sums_by_key(**one_thread);
  const auto running = sums_by_key(**serial);
  ASSERT_EQ(parts.size(), running.size());
  for (const auto& [key, values] : parts) {
    const auto& expected = running.at(key);
    EXPECT_NEAR(values.first, expected.first, 1e-9 * std::abs(expected.first));
    EXPECT_NEAR(values.second, expected.second, 1e-9 * std::abs(expected.second));
  }
}

// The variance family (ADR 0037's AG2) as DOUBLE SUM is above: each part's moments by DuckDB's
// running update, then the parts combined in part order, so the bits are the same serially and on
// a pool; grouped, the same rows on one thread and four, and the serial operator's values within
// rounding.
TEST_F(PartOperatorsTest, VarianceMergesPartsInOrder) {
  const auto pool = Pool();
  const auto d = Column(1, "d", LogicalType::kDouble);
  const auto aggregate = Node(plan::AggregateNode{
      .input = Scan(Table()),
      .aggregates = {{.kind = plan::AggKind::kStddevSamp, .arg = d, .type = LogicalType::kDouble},
                     {.kind = plan::AggKind::kVarPop, .arg = d, .type = LogicalType::kDouble}}});
  Moments total;
  for (int64_t part = 0; part < kParts; ++part) {
    Moments moments;
    for (int64_t i = 0; i < kRows; ++i) {
      AddValue(moments, static_cast<double>((part * kRows) + i) / 10);
    }
    Combine(moments, total);
  }
  const auto stddev = FinalizeVariance(plan::AggKind::kStddevSamp, total);
  const auto var_pop = FinalizeVariance(plan::AggKind::kVarPop, total);
  ASSERT_TRUE(stddev.ok() && var_pop.ok());
  for (arrow::internal::Executor* executor :
       {static_cast<arrow::internal::Executor*>(nullptr),
        static_cast<arrow::internal::Executor*>(pool.get())}) {
    const auto result = Run(PlanOf(aggregate, 2), executor);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    const auto& first = static_cast<const arrow::DoubleArray&>(*(*result)->column(0)->chunk(0));
    const auto& second = static_cast<const arrow::DoubleArray&>(*(*result)->column(1)->chunk(0));
    EXPECT_EQ(first.Value(0), stddev->value_or(std::nan("")));
    EXPECT_EQ(second.Value(0), var_pop->value_or(std::nan("")));
  }
}

TEST_F(PartOperatorsTest, GroupedVarianceIsTheSameOnAnyThreads) {
  const auto pool = Pool();
  const auto d = Column(4, "d", LogicalType::kDouble);
  const auto grouped = [&](const std::shared_ptr<MemoryTable>& table) {
    const auto scan =
        Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1, 2, 3, 4}});
    return PlanOf(
        Node(plan::GroupAggregateNode{
            .input = scan,
            .keys = {Column(1, "g", LogicalType::kBigInt)},
            .aggregates =
                {{.kind = plan::AggKind::kVarSamp, .arg = d, .type = LogicalType::kDouble},
                 {.kind = plan::AggKind::kStddevPop, .arg = d, .type = LogicalType::kDouble}}}),
        3);
  };
  const auto serial = Run(grouped(GroupingTable(false)), nullptr);
  const auto one_thread = Run(grouped(GroupingTable(true)), nullptr);
  const auto four_threads = Run(grouped(GroupingTable(true)), pool.get());
  ASSERT_TRUE(serial.ok() && one_thread.ok() && four_threads.ok());
  EXPECT_TRUE(SameRows(**four_threads, **one_thread));
  const auto by_key = [](const arrow::Table& table) {
    std::map<std::optional<int64_t>, std::pair<std::optional<double>, std::optional<double>>> out;
    const auto combined = table.CombineChunksToBatch().ValueOrDie();
    const auto& keys = static_cast<const arrow::Int64Array&>(*combined->column(0));
    const auto value = [&](int column, int64_t row) -> std::optional<double> {
      const auto& doubles = static_cast<const arrow::DoubleArray&>(*combined->column(column));
      return doubles.IsNull(row) ? std::nullopt : std::optional(doubles.Value(row));
    };
    for (int64_t i = 0; i < combined->num_rows(); ++i) {
      out[keys.IsNull(i) ? std::nullopt : std::optional(keys.Value(i))] = {value(1, i),
                                                                           value(2, i)};
    }
    return out;
  };
  const auto parts = by_key(**one_thread);
  const auto running = by_key(**serial);
  ASSERT_EQ(parts.size(), running.size());
  for (const auto& [key, values] : parts) {
    const auto& expected = running.at(key);
    ASSERT_EQ(values.first.has_value(), expected.first.has_value());
    ASSERT_EQ(values.second.has_value(), expected.second.has_value());
    const double nan = std::nan("");
    const double first = expected.first.value_or(nan);
    const double second = expected.second.value_or(nan);
    if (values.first.has_value()) {
      EXPECT_NEAR(values.first.value_or(nan), first, 1e-9 * std::abs(first));
    }
    if (values.second.has_value()) {
      EXPECT_NEAR(values.second.value_or(nan), second, 1e-9 * std::abs(second));
    }
  }
}

// A merge adds a part's new groups in chunks of at most GroupTable::kMaxMergeChunk, taking each
// group's keys from the part's chunk that holds them: no array grows with the part.
TEST_F(PartOperatorsTest, MergedGroupsComeInBoundedChunks) {
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto s = Column(1, "s", LogicalType::kVarchar);
  const std::vector<plan::AggregateCall> calls = {
      {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt}};
  const auto schema =
      arrow::schema({arrow::field("key0", arrow::int64()), arrow::field("key1", arrow::binary()),
                     arrow::field("agg0", arrow::int64())});
  auto part = GroupTable::Make({x, s}, calls, 2, arrow::default_memory_pool(), nullptr);
  ASSERT_TRUE(part.ok()) << part.status().ToString();
  constexpr int64_t kGroups = 150'000;
  constexpr int64_t kBatch = 50'000;
  for (int64_t start = 0; start < kGroups; start += kBatch) {  // three chunks of new groups
    std::vector<std::optional<int64_t>> xs;
    std::vector<std::optional<std::string>> ss;
    xs.reserve(kBatch);
    ss.reserve(kBatch);
    for (int64_t i = start; i < start + kBatch; ++i) {
      xs.emplace_back(kGroups - i);
      ss.emplace_back(std::to_string(i % 97));
    }
    const auto batch = arrow::RecordBatch::Make(
        arrow::schema({arrow::field("x", arrow::int64()), arrow::field("s", arrow::binary())}),
        kBatch, {Int64s(xs), testing::Strings(ss)});
    ASSERT_TRUE((*part)->Consume(*batch).ok());
  }
  auto merged = GroupTable::Make({x, s}, calls, 2, arrow::default_memory_pool(), nullptr);
  ASSERT_TRUE(merged.ok());
  ASSERT_TRUE((*merged)->Merge(**part).ok());
  EXPECT_EQ((*merged)->num_groups(), kGroups);
  const auto drain = [&](GroupTable& table) {
    arrow::RecordBatchVector out;
    while (true) {
      auto chunk = table.NextChunk(schema);
      EXPECT_TRUE(chunk.ok()) << chunk.status().ToString();
      if (!chunk.ok() || *chunk == nullptr) {
        return out;
      }
      EXPECT_TRUE((*chunk)->ValidateFull().ok());
      out.push_back(*chunk);
    }
  };
  const arrow::RecordBatchVector chunks = drain(**merged);
  std::vector<int64_t> sizes;
  sizes.reserve(chunks.size());
  for (const auto& chunk : chunks) {
    sizes.push_back(chunk->num_rows());
  }
  EXPECT_EQ(sizes, (std::vector<int64_t>{65536, 65536, 18928}));
  // The same groups, keys and counts as the part itself.
  const auto a = arrow::Table::FromRecordBatches(schema, chunks).ValueOrDie();
  const auto b = arrow::Table::FromRecordBatches(schema, drain(**part)).ValueOrDie();
  EXPECT_TRUE(SameRows(*SortedRows(a), *SortedRows(b)));
}

// A part keeps its groups' first-seen key values only for a DOUBLE key, the one type whose
// normalized value is not the value to output. Otherwise the merge takes the new groups' keys from
// the uniques the part hands it anyway, which is the same gather from another source: the same
// groups, the same keys and counts, in the same bounded chunks.
TEST_F(PartOperatorsTest, MergingAPartWithoutFirstKeysGathersTheSameGroups) {
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto s = Column(1, "s", LogicalType::kVarchar);
  const std::vector<plan::AggregateCall> calls = {
      {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt}};
  const auto schema =
      arrow::schema({arrow::field("key0", arrow::int64()), arrow::field("key1", arrow::binary()),
                     arrow::field("agg0", arrow::int64())});
  constexpr int64_t kGroups = 150'000;
  constexpr int64_t kBatch = 50'000;
  // A part over kGroups groups, consumed in batches, keeping first-seen keys or not.
  const auto part_over = [&](bool first_keys) {
    auto part =
        GroupTable::Make({x, s}, calls, 2, arrow::default_memory_pool(), nullptr, first_keys);
    EXPECT_TRUE(part.ok()) << part.status().ToString();
    for (int64_t start = 0; start < kGroups; start += kBatch) {
      std::vector<std::optional<int64_t>> xs;
      std::vector<std::optional<std::string>> ss;
      xs.reserve(kBatch);
      ss.reserve(kBatch);
      for (int64_t i = start; i < start + kBatch; ++i) {
        xs.emplace_back(kGroups - i);
        ss.emplace_back(std::to_string(i % 97));
      }
      const auto batch = arrow::RecordBatch::Make(
          arrow::schema({arrow::field("x", arrow::int64()), arrow::field("s", arrow::binary())}),
          kBatch, {Int64s(xs), testing::Strings(ss)});
      EXPECT_TRUE((*part)->Consume(*batch).ok());
    }
    return std::move(*part);
  };
  // Both parts merged into a table that does keep them, as a lane table does.
  const auto merged_from = [&](const GroupTable& part) {
    auto merged = GroupTable::Make({x, s}, calls, 2, arrow::default_memory_pool(), nullptr);
    EXPECT_TRUE(merged.ok()) << merged.status().ToString();
    EXPECT_TRUE((*merged)->Merge(part).ok());
    EXPECT_EQ((*merged)->num_groups(), kGroups);
    arrow::RecordBatchVector out;
    while (true) {
      auto chunk = (*merged)->NextChunk(schema);
      EXPECT_TRUE(chunk.ok()) << chunk.status().ToString();
      if (!chunk.ok() || *chunk == nullptr) {
        return out;
      }
      EXPECT_TRUE((*chunk)->ValidateFull().ok());
      out.push_back(*chunk);
    }
  };
  const arrow::RecordBatchVector without = merged_from(*part_over(false));
  const arrow::RecordBatchVector with = merged_from(*part_over(true));
  std::vector<int64_t> sizes;
  sizes.reserve(without.size());
  for (const auto& chunk : without) {
    sizes.push_back(chunk->num_rows());
  }
  EXPECT_EQ(sizes, (std::vector<int64_t>{65536, 65536, 18928}));  // more than one chunk, as above
  const auto a = arrow::Table::FromRecordBatches(schema, without).ValueOrDie();
  const auto b = arrow::Table::FromRecordBatches(schema, with).ValueOrDie();
  EXPECT_TRUE(SameRows(*SortedRows(a), *SortedRows(b)));
}

// The partition of a group depends only on its key: the same on every run and build (with this
// Arrow version), whatever the order of the groups or the number of threads. A change here changes
// the order of GROUP BY results; update the golden only on purpose.
TEST_F(PartOperatorsTest, PartitionsFollowTheKeyHash) {
  const auto partitions_of = [](const plan::BoundColumn& key,
                                const std::shared_ptr<arrow::Array>& column) {
    auto table = GroupTable::Make({key}, {}, 1, arrow::default_memory_pool(), nullptr);
    EXPECT_TRUE(table.ok());
    const auto batch = arrow::RecordBatch::Make(arrow::schema({arrow::field("k", column->type())}),
                                                column->length(), {column});
    EXPECT_TRUE((*table)->Consume(*batch).ok());
    EXPECT_TRUE((*table)->Partition().ok());
    EXPECT_EQ((*table)->num_partitions(), GroupTable::kPartitions);
    std::vector<std::size_t> out(static_cast<std::size_t>(column->length()));
    for (std::size_t p = 0; p < GroupTable::kPartitions; ++p) {
      for (const std::uint32_t group : (*table)->partition_groups(p)) {
        out.at(group) = p;
      }
    }
    return out;
  };
  const auto ints = partitions_of(Column(0, "k", LogicalType::kBigInt),
                                  Int64s({1, 2, 3, 1000000, -5, std::nullopt}));
  const auto strings =
      partitions_of(Column(0, "k", LogicalType::kVarchar),
                    testing::Strings({"a", "b", "", "https://example.org", std::nullopt}));
  std::string golden;
  for (const std::size_t p : ints) {
    golden += std::to_string(p) + " ";
  }
  golden += "| ";
  for (const std::size_t p : strings) {
    golden += std::to_string(p) + " ";
  }
  // Updated on purpose with GroupTable::kPartitions, 64 to 32: every partition below 32 is
  // unchanged and the three above it moved down by exactly 32 (60, 37, 35), which is the modulus
  // changing and the hash of a key not.
  EXPECT_EQ(golden, "24 13 0 22 28 12 | 26 30 5 3 12 ");
}

// A partition merge that fails on the executor (here: a HUGEINT sum past its range, reached only
// when two parts' sums are added) fails the query with the same error on any number of threads;
// a bad partition is Invalid; the operator is Invalid after Close.
TEST_F(PartOperatorsTest, PartitionMergeErrors) {
  const auto pool = Pool();
  const auto schema = arrow::schema(
      {arrow::field("k", arrow::int64()), arrow::field("h", arrow::decimal128(38, 0))});
  arrow::RecordBatchVector batches;
  for (int part = 0; part < 2; ++part) {
    arrow::Decimal128Builder h(arrow::decimal128(38, 0));
    ASSERT_TRUE(h.Append(arrow::Decimal128("60000000000000000000000000000000000000")).ok());
    batches.push_back(arrow::RecordBatch::Make(schema, 1, {Int64s({1}), h.Finish().ValueOrDie()}));
  }
  const auto table = std::make_shared<MemoryTable>(schema, batches, /*split=*/true);
  const auto plan =
      PlanOf(Node(plan::GroupAggregateNode{
                 .input = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1}}),
                 .keys = {Column(0, "k", LogicalType::kBigInt)},
                 .aggregates = {{.kind = plan::AggKind::kSum,
                                 .arg = Column(1, "h", LogicalType::kHugeInt),
                                 .type = LogicalType::kHugeInt}}}),
             2);
  const auto serial = Run(plan, nullptr);
  const auto parallel = Run(plan, pool.get());
  EXPECT_TRUE(serial.status().IsExecutionError()) << serial.status().ToString();
  EXPECT_EQ(parallel.status().ToString(), serial.status().ToString());

  auto part = GroupTable::Make({Column(0, "k", LogicalType::kBigInt)}, {}, 2,
                               arrow::default_memory_pool(), nullptr);
  ASSERT_TRUE(part.ok());
  ASSERT_TRUE((*part)->Consume(*batches[0]).ok());
  ASSERT_TRUE((*part)->Partition().ok());
  auto merged = GroupTable::Make({Column(0, "k", LogicalType::kBigInt)}, {}, 2,
                                 arrow::default_memory_pool(), nullptr);
  ASSERT_TRUE(merged.ok());
  EXPECT_TRUE((*merged)->MergePartition(**part, GroupTable::kPartitions).IsInvalid());

  auto op = BuildPhysicalPlan(plan);
  ASSERT_TRUE(op.ok());
  ExecContext ctx;
  ASSERT_TRUE((*op)->Open(ctx).ok());
  ASSERT_TRUE((*op)->Close().ok());
  EXPECT_TRUE((*op)->Next().status().IsInvalid());
}

// A group sum outside the 38-digit range fails the query even when a LIMIT reads only the first
// partition's rows: the failing group is in partition 1 to 3, built at once on 4 threads but never
// on one thread if the partitions were built only as the consumer reaches them.
TEST_F(PartOperatorsTest, GroupRangeErrorsDoNotDependOnALimit) {
  const auto pool = Pool();
  const auto partition_of = [](int64_t key) {
    const arrow::compute::ExecBatch batch({arrow::Datum(Int64s({key}))}, 1);
    const auto hashes = KeyHashes(batch);
    EXPECT_TRUE(hashes.ok()) << hashes.status().ToString();
    return (*hashes)[0] & (GroupTable::kPartitions - 1);
  };
  int64_t failing = 0;
  while (partition_of(failing) == 0 || partition_of(failing) >= kThreads) {
    ++failing;
  }
  ASSERT_EQ(partition_of(3), 0U);  // the golden of PartitionsFollowTheKeyHash
  const auto schema = arrow::schema(
      {arrow::field("k", arrow::int64()), arrow::field("h", arrow::decimal128(38, 0))});
  arrow::RecordBatchVector batches;
  for (int part = 0; part < 2; ++part) {
    arrow::Decimal128Builder h(arrow::decimal128(38, 0));
    ASSERT_TRUE(h.Append(arrow::Decimal128("60000000000000000000000000000000000000")).ok());
    ASSERT_TRUE(h.Append(arrow::Decimal128(1)).ok());
    batches.push_back(
        arrow::RecordBatch::Make(schema, 2, {Int64s({failing, 3}), h.Finish().ValueOrDie()}));
  }
  const auto table = std::make_shared<MemoryTable>(schema, batches, /*split=*/true);
  const std::vector<plan::BoundColumn> keys = {Column(0, "k", LogicalType::kBigInt)};
  const std::vector<plan::AggregateCall> calls = {{.kind = plan::AggKind::kSum,
                                                   .arg = Column(1, "h", LogicalType::kHugeInt),
                                                   .type = LogicalType::kHugeInt}};
  const auto aggregate = Node(plan::GroupAggregateNode{
      .input = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1}}),
      .keys = keys,
      .aggregates = calls});
  const PartPipeline pipeline = [table](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
    return std::make_unique<TableScanOperator>(table, std::vector<int>{0, 1}, part);
  };
  const GroupAggregateOperator schema_source(pipeline(0).ValueOrDie(), keys, calls);
  const auto plan = PlanOf(Node(plan::LimitNode{.input = aggregate, .limit = 1}), 2);
  for (arrow::internal::Executor* executor :
       {static_cast<arrow::internal::Executor*>(nullptr),
        static_cast<arrow::internal::Executor*>(pool.get())}) {
    const auto result = Run(plan, executor);
    EXPECT_TRUE(result.status().IsExecutionError())
        << (executor == nullptr ? "1 thread: " : "4 threads: ") << result.status().ToString();
    for (auto layout : {LocalGroupLayout::kSingle, LocalGroupLayout::kPartitioned}) {
      MemoryBudget memory(std::nullopt);
      ProfileNode profile;
      auto grouped = std::make_unique<PartGroupAggregateOperator>(
          pipeline, table->num_parts(), 2, keys, calls, schema_source.output_schema(), std::nullopt,
          layout);
      grouped->set_profile(&profile);
      LimitOperator limit(std::move(grouped), 1);
      const auto failed = Drain(limit, {.pool = &memory,
                                        .executor = executor,
                                        .threads = executor == nullptr ? 1 : kThreads,
                                        .budget = &memory});
      EXPECT_EQ(failed.status().ToString(), result.status().ToString());
      // Fallible wide SUM keeps its input-order diagnostics on the adaptive path.
      EXPECT_EQ(MetricValue(profile, "single_local_parts"), 0);
      EXPECT_EQ(MetricValue(profile, "partitioned_local_parts"), 0);
      EXPECT_EQ(memory.bytes_allocated(), 0);
    }
  }
}

// A merge failure (a HUGEINT sum overflowing when part 1 merges into part 0) and a failed read of
// part i: the query reports the earlier part's failure, the same on any number of threads.
TEST_F(PartOperatorsTest, MergeAndReadFailuresFollowPartOrder) {
  const auto pool = Pool();
  const auto schema = arrow::schema(
      {arrow::field("k", arrow::int64()), arrow::field("h", arrow::decimal128(38, 0))});
  arrow::RecordBatchVector batches;
  for (int part = 0; part < 6; ++part) {
    arrow::Decimal128Builder h(arrow::decimal128(38, 0));
    ASSERT_TRUE(h.Append(arrow::Decimal128("60000000000000000000000000000000000000")).ok());
    batches.push_back(arrow::RecordBatch::Make(schema, 1, {Int64s({1}), h.Finish().ValueOrDie()}));
  }
  for (const int64_t failing : {0, 1, 3, 5}) {
    const auto table = std::make_shared<MemoryTable>(schema, batches, /*split=*/true);
    table->FailPart(failing);
    const auto plan = PlanOf(
        Node(plan::GroupAggregateNode{
            .input = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1}}),
            .keys = {Column(0, "k", LogicalType::kBigInt)},
            .aggregates = {{.kind = plan::AggKind::kSum,
                            .arg = Column(1, "h", LogicalType::kHugeInt),
                            .type = LogicalType::kHugeInt}}}),
        2);
    const auto serial = Run(plan, nullptr);
    const auto parallel = Run(plan, pool.get());
    // Parts 0 and 1 fail to read before part 1 would merge; later reads come after the overflow.
    if (failing <= 1) {
      EXPECT_FALSE(serial.status().IsExecutionError()) << serial.status().ToString();
    } else {
      EXPECT_TRUE(serial.status().IsExecutionError())
          << failing << ": " << serial.status().ToString();
    }
    EXPECT_EQ(parallel.status().ToString(), serial.status().ToString()) << failing;
  }
}

// ORDER BY ... LIMIT over parts keeps each part's first rows and merges them in part order: the
// window and its tie order are the serial top-N's, byte for byte, on any number of threads, for
// windows inside, across and past the rows; errors come in part order; memory is budgeted.
TEST_F(PartOperatorsTest, TopNKeepsEachPartsFirstRows) {
  const auto pool = Pool();
  const auto y = Column(2, "y", LogicalType::kBigInt);  // NULL every fifth row: ties at NULL
  const auto keys = [&](bool descending, bool nulls_first) {
    return std::vector<plan::SortKey>{
        {.column = y, .descending = descending, .nulls_first = nulls_first}};
  };
  const auto top = [&](const std::shared_ptr<MemoryTable>& table, int64_t limit, int64_t offset,
                       bool descending, bool nulls_first) {
    const auto sort =
        Node(plan::SortNode{.input = Scan(table), .keys = keys(descending, nulls_first)});
    return PlanOf(Node(plan::LimitNode{.input = sort, .limit = limit, .offset = offset}), 3);
  };
  // The reference: the serial top-N SortOperator over one scan of the whole table.
  const auto serial_top = [&](int64_t limit, int64_t offset, bool descending, bool nulls_first) {
    SortOperator op(std::make_unique<TableScanOperator>(Table(false), std::vector<int>{0, 1, 2}),
                    keys(descending, nulls_first), limit, offset);
    ExecContext ctx{.pool = arrow::default_memory_pool(), .batch_size = 3};
    return Drain(op, ctx);
  };
  // And the reference's own reference, so that a fault of the sort buffer both share shows: x of
  // the window [offset, offset + limit) of the table's rows stably sorted by y (x, NULL where x is
  // a multiple of 5).
  const auto model = [](int64_t limit, int64_t offset, bool descending, bool nulls_first) {
    std::vector<int64_t> xs(static_cast<std::size_t>(kParts * kRows));
    std::ranges::iota(xs, int64_t{0});
    const auto null = [](int64_t x) { return x % 5 == 0; };
    std::ranges::stable_sort(xs, [&](int64_t a, int64_t b) {
      if (null(a) || null(b)) {
        return null(a) != null(b) && null(a) == nulls_first;
      }
      return descending ? a > b : a < b;
    });
    std::vector<std::optional<int64_t>> window;
    for (auto i = static_cast<std::size_t>(std::min<int64_t>(offset, kParts * kRows));
         i < xs.size() && std::cmp_less(i - static_cast<std::size_t>(offset), limit); ++i) {
      window.emplace_back(xs[i]);
    }
    return window;
  };
  for (const auto& [limit, offset] :
       std::vector<std::pair<int64_t, int64_t>>{{1, 0},
                                                {5, 3},
                                                {40, 20},
                                                {30, 125},
                                                {10, 200},
                                                {std::numeric_limits<int64_t>::max(), 110}}) {
    for (const bool descending : {false, true}) {
      for (const bool nulls_first : {false, true}) {
        const auto serial = serial_top(limit, offset, descending, nulls_first);
        const auto one_thread = Run(top(Table(), limit, offset, descending, nulls_first), nullptr);
        const auto four_threads =
            Run(top(Table(), limit, offset, descending, nulls_first), pool.get());
        ASSERT_TRUE(serial.ok() && one_thread.ok() && four_threads.ok())
            << serial.status().ToString() << one_thread.status().ToString()
            << four_threads.status().ToString();
        EXPECT_EQ(Int64Column(**serial), model(limit, offset, descending, nulls_first))
            << limit << " " << offset << " " << descending << " " << nulls_first;
        EXPECT_TRUE(SameRows(**one_thread, **serial)) << limit << " " << offset;
        EXPECT_TRUE(SameRows(**four_threads, **one_thread)) << limit << " " << offset;
      }
    }
  }
  for (arrow::internal::Executor* executor :
       {static_cast<arrow::internal::Executor*>(nullptr),
        static_cast<arrow::internal::Executor*>(pool.get())}) {
    const auto table = Table();
    table->FailPart(4);
    // Without statistics no part is skipped, so part 4 is read and its error is the query's. With
    // them this very top-N skips it (TopNSkipsPartsItsBoundRulesOut below), and then there is no
    // read to fail -- which is what is being separated here, not weakened.
    table->set_stats(false);
    const auto failed = Run(top(table, 5, 0, false, false), executor);
    EXPECT_TRUE(failed.status().IsIOError()) << failed.status().ToString();
    EXPECT_EQ(failed.status().message(), "part 4 is broken");

    MemoryBudget tiny(512);
    auto op = BuildPhysicalPlan(top(Table(), 50, 0, false, false));
    ASSERT_TRUE(op.ok());
    ExecContext ctx{.pool = &tiny,
                    .batch_size = 3,
                    .executor = executor,
                    .threads = executor == nullptr ? 1 : kThreads,
                    .budget = &tiny};
    const auto oom = Drain(**op, ctx);
    EXPECT_TRUE(oom.status().IsOutOfMemory()) << oom.status().ToString();
    op->reset();
    EXPECT_EQ(tiny.bytes_allocated(), 0);
  }
}

// A part whose statistics of the first sort key put every one of its rows behind the worst row the
// top-N already keeps holds nothing it can use, so it is never read (exec::PartMayBeat). The rows
// are the serial top-N's either way -- TopNKeepsEachPartsFirstRows compares them for every window
// with statistics on -- so what is left to pin here is that parts really are skipped, that the
// skipping does not depend on how many are read first, and that a key whose statistics cannot rule
// anything out skips nothing.
//
// The fixture makes this exact: y = x, NULL where x is a multiple of 5, 20 parts of 7 rows, so part
// 0 holds the five smallest values (1, 2, 3, 4, 6) and `LIMIT 5` is satisfied by it alone. Every
// later part starts at 7 or more, above that bound, and the statistics say so.
TEST_F(PartOperatorsTest, TopNSkipsPartsItsBoundRulesOut) {
  const auto pool = Pool();
  // Sorted by y (BIGINT, statistics) or by d (DOUBLE, which plan::Table::part_stats has none for).
  const auto plan = [&](const std::shared_ptr<MemoryTable>& table, int64_t limit, bool by_double) {
    const auto key =
        by_double ? Column(1, "d", LogicalType::kDouble) : Column(2, "y", LogicalType::kBigInt);
    const auto sort =
        Node(plan::SortNode{.input = Scan(table),
                            .keys = {{.column = key, .descending = false, .nulls_first = false}}});
    return PlanOf(Node(plan::LimitNode{.input = sort, .limit = limit, .offset = 0}), 3);
  };
  const auto pruned = [](const ProfileNode& root) -> int64_t {
    for (const ProfileMetric& metric : root.metrics()) {
      if (metric.name == "pruned") {
        return metric.value;
      }
    }
    return 0;
  };
  // The planner builds part 0's pipeline once more to read the output schema, so a part can be
  // scanned more than once; what matters is which parts were read at all.
  const auto read = [](const std::shared_ptr<MemoryTable>& table) {
    std::vector<int64_t> parts = table->scanned_parts();  // sorted
    const auto repeated = std::ranges::unique(parts);
    parts.erase(repeated.begin(), repeated.end());
    return parts;
  };
  // One thread, so which parts have merged when a part is considered is fixed: part 0 fills the
  // window, and the 19 parts after it are all ruled out.
  {
    const auto table = Table();
    ProfileNode profile(true);
    auto op = BuildPhysicalPlan(plan(table, 5, /*by_double=*/false), &profile);
    ASSERT_TRUE(op.ok()) << op.status().ToString();
    ExecContext ctx{.pool = arrow::default_memory_pool(), .batch_size = 3, .threads = 1};
    const auto rows = Drain(**op, ctx);
    ASSERT_TRUE(rows.ok()) << rows.status().ToString();
    EXPECT_EQ((*rows)->num_rows(), 5);
    EXPECT_EQ(pruned(profile), kParts - 1);
    testing::ExpectRuntimeChoice(profile, "top_n_pruning", "worse",
                                 antb1::plan::TraceOutcome::kApplied,
                                 {{"descending", 0}, {"keep", 0}});
    EXPECT_EQ(read(table), std::vector<int64_t>{0});
  }
  // A broken part the bound rules out is never read, so it cannot fail the query. The deliberate
  // consequence of not reading what cannot contribute, and the reason
  // TopNKeepsEachPartsFirstRows turns statistics off for its error case.
  {
    const auto table = Table();
    table->FailPart(4);
    const auto rows = Run(plan(table, 5, /*by_double=*/false), nullptr);
    ASSERT_TRUE(rows.ok()) << rows.status().ToString();
    EXPECT_EQ((*rows)->num_rows(), 5);
  }
  // A key with no statistics to compare rules nothing out: every part is read, and the rows are
  // the same. DOUBLE is deliberately not an integer-valued type (ParquetTable::part_stats).
  {
    const auto table = Table();
    ProfileNode profile;
    auto op = BuildPhysicalPlan(plan(table, 5, /*by_double=*/true), &profile);
    ASSERT_TRUE(op.ok()) << op.status().ToString();
    ExecContext ctx{.pool = arrow::default_memory_pool(), .batch_size = 3, .threads = 1};
    const auto rows = Drain(**op, ctx);
    ASSERT_TRUE(rows.ok()) << rows.status().ToString();
    EXPECT_EQ((*rows)->num_rows(), 5);
    EXPECT_EQ(pruned(profile), 0);
    EXPECT_EQ(read(table).size(), static_cast<std::size_t>(kParts));
  }
  // Nor does a table that keeps no statistics at all.
  {
    const auto table = Table();
    table->set_stats(false);
    ProfileNode profile;
    auto op = BuildPhysicalPlan(plan(table, 5, /*by_double=*/false), &profile);
    ASSERT_TRUE(op.ok()) << op.status().ToString();
    ExecContext ctx{.pool = arrow::default_memory_pool(), .batch_size = 3, .threads = 1};
    const auto rows = Drain(**op, ctx);
    ASSERT_TRUE(rows.ok()) << rows.status().ToString();
    EXPECT_EQ((*rows)->num_rows(), 5);
    EXPECT_EQ(pruned(profile), 0);
    EXPECT_EQ(read(table).size(), static_cast<std::size_t>(kParts));
  }
  // A node that is not a Filter between the top-N and the scan moves the columns, so the key's
  // index is no longer the scan's and its statistics belong to another column. Pruning by those
  // would skip the parts that hold the answer: a Project that swaps x and y here would have the key
  // (y, index 0 of the Project) read x's statistics. Nothing may be skipped, and the rows must be
  // the five smallest y, which live in part 0 while x's smallest live there too -- so a wrong field
  // is not enough to notice, and the answer is checked against the serial top-N instead.
  {
    const auto table = Table();
    const auto x = Column(0, "x", LogicalType::kBigInt);
    const auto y = Column(2, "y", LogicalType::kBigInt);
    // Project(y, x) over the scan, so the key below is the Project's column 0, which is y.
    const auto project = Node(plan::ProjectNode{.input = Scan(table), .columns = {y, x}});
    const auto sort = Node(plan::SortNode{
        .input = project,
        .keys = {{.column = Column(0, "y", LogicalType::kBigInt), .descending = true}}});
    ProfileNode profile;
    auto op = BuildPhysicalPlan(
        PlanOf(Node(plan::LimitNode{.input = sort, .limit = 5, .offset = 0}), 2), &profile);
    ASSERT_TRUE(op.ok()) << op.status().ToString();
    ExecContext ctx{.pool = arrow::default_memory_pool(), .batch_size = 3, .threads = 1};
    const auto rows = Drain(**op, ctx);
    ASSERT_TRUE(rows.ok()) << rows.status().ToString();
    EXPECT_EQ(pruned(profile), 0);
    EXPECT_EQ(read(table).size(), static_cast<std::size_t>(kParts));
    // DESC on y: the largest five of 1..139 that are not multiples of 5, in the last parts -- the
    // ones a wrong field's statistics would have skipped. The rows come in batches of 3.
    std::vector<int64_t> got;
    for (const auto& chunk : (*rows)->column(0)->chunks()) {
      const auto& values = static_cast<const arrow::Int64Array&>(*chunk);
      for (int64_t i = 0; i < values.length(); ++i) {
        got.push_back(values.Value(i));
      }
    }
    EXPECT_EQ(got, std::vector<int64_t>({139, 138, 137, 136, 134}));
  }
  // Four threads: the window the scheduler keeps full means the first parts are read before any
  // bound exists, so fewer are skipped -- but never none, and never a row of the answer.
  {
    const auto table = Table();
    ProfileNode profile;
    auto op = BuildPhysicalPlan(plan(table, 5, /*by_double=*/false), &profile);
    ASSERT_TRUE(op.ok()) << op.status().ToString();
    ExecContext ctx{.pool = arrow::default_memory_pool(),
                    .batch_size = 3,
                    .executor = pool.get(),
                    .threads = kThreads};
    const auto rows = Drain(**op, ctx);
    ASSERT_TRUE(rows.ok()) << rows.status().ToString();
    EXPECT_EQ((*rows)->num_rows(), 5);
    EXPECT_GT(pruned(profile), 0);
    EXPECT_LE(pruned(profile), kParts - 1);
  }
}

// ORDER BY ... LIMIT over a partitioned GROUP BY: each partition keeps only its first rows in the
// top-N's order (PartitionTopN), and the result, ties in their order included, is the top-N of
// every group: rows [offset, offset + limit) of the stably sorted groups, on any number of threads.
TEST_F(PartOperatorsTest, GroupedTopNIsTheTopNOfAllGroups) {
  const auto pool = Pool();
  // Batches of 50 rows, not 3: about 120 plans run over 3000 rows, which under ASan must stay well
  // inside the test timeout. The partitions' groups, not the batches, decide what a partition
  // drops.
  constexpr int64_t kBatch = 50;
  // Many groups per partition (so that a partition drops rows): 12 parts of 250 rows, x = 0..2999,
  // y = x % 1500 (NULL where it is a multiple of 7), so 1 to 3 rows per group and many ties.
  const auto table = [] {
    const auto schema =
        arrow::schema({arrow::field("x", arrow::int64()), arrow::field("d", arrow::float64()),
                       arrow::field("y", arrow::int64())});
    arrow::RecordBatchVector batches;
    for (int64_t part = 0; part < 12; ++part) {
      std::vector<std::optional<int64_t>> xs;
      std::vector<std::optional<int64_t>> ys;
      arrow::DoubleBuilder d;
      for (int64_t i = 0; i < 250; ++i) {
        const int64_t v = (part * 250) + i;
        xs.emplace_back(v);
        ys.emplace_back((v % 1500) % 7 == 0 ? std::nullopt : std::optional((v * 7) % 1500));
        EXPECT_TRUE(d.Append(0.5).ok());
      }
      batches.push_back(
          arrow::RecordBatch::Make(schema, 250, {Int64s(xs), d.Finish().ValueOrDie(), Int64s(ys)}));
    }
    return std::make_shared<MemoryTable>(schema, std::move(batches), /*split=*/true);
  };
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto y = Column(2, "y", LogicalType::kBigInt);
  const auto grouped = [&](const std::shared_ptr<MemoryTable>& t) {
    return Node(plan::GroupAggregateNode{
        .input = Scan(t),
        .keys = {y},
        .aggregates = {{.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt},
                       {.kind = plan::AggKind::kMin, .arg = x, .type = LogicalType::kBigInt}}});
  };
  // Over the aggregation's output: y 0, COUNT(*) 1, MIN(x) 2. COUNT(*) is 1 to 3 (the NULL group
  // more): most groups tie on it.
  const auto key = Column(0, "y", LogicalType::kBigInt);
  const auto count = Column(1, "c", LogicalType::kBigInt);
  const auto low = Column(2, "m", LogicalType::kBigInt);
  // COUNT(*) ascending: every group but the NULL one ties, so the first rows all come from the
  // first partition, which must keep all of them.
  const std::vector<std::vector<plan::SortKey>> orders = {
      {{.column = count}},
      {{.column = count, .descending = true}},
      {{.column = count}, {.column = low, .descending = true}},
      {{.column = key, .nulls_first = true}},
      {{.column = key, .descending = true}}};
  for (const auto& order : orders) {
    const auto sorted =
        Run(PlanOf(Node(plan::SortNode{.input = grouped(table()), .keys = order}), 3), pool.get(),
            kBatch);
    ASSERT_TRUE(sorted.ok()) << sorted.status().ToString();
    for (const auto& [limit, offset] : std::vector<std::pair<int64_t, int64_t>>{
             {1, 0}, {3, 2}, {10, 0}, {40, 30}, {50, 1300}, {10, 2000}}) {
      const auto plan =
          PlanOf(Node(plan::LimitNode{
                     .input = Node(plan::SortNode{.input = grouped(table()), .keys = order}),
                     .limit = limit,
                     .offset = offset}),
                 3);
      const int64_t begin = std::min(offset, (*sorted)->num_rows());
      const auto expected = (*sorted)->Slice(begin, limit);
      for (arrow::internal::Executor* executor :
           {static_cast<arrow::internal::Executor*>(nullptr),
            static_cast<arrow::internal::Executor*>(pool.get())}) {
        const auto result = Run(plan, executor, kBatch);
        ASSERT_TRUE(result.ok()) << result.status().ToString();
        EXPECT_TRUE(SameRows(**result, *expected))
            << order.size() << " keys, limit " << limit << " offset " << offset << "\n"
            << (*result)->ToString() << "\nexpected\n"
            << expected->ToString();
      }
    }
  }
  // Out of memory: the query fails and every byte comes back.
  for (arrow::internal::Executor* executor :
       {static_cast<arrow::internal::Executor*>(nullptr),
        static_cast<arrow::internal::Executor*>(pool.get())}) {
    MemoryBudget tiny(512);
    auto op = BuildPhysicalPlan(
        PlanOf(Node(plan::LimitNode{
                   .input = Node(plan::SortNode{.input = grouped(table()), .keys = orders.front()}),
                   .limit = 5}),
               3));
    ASSERT_TRUE(op.ok());
    ExecContext ctx{.pool = &tiny,
                    .batch_size = 3,
                    .executor = executor,
                    .threads = executor == nullptr ? 1 : kThreads,
                    .budget = &tiny};
    const auto oom = Drain(**op, ctx);
    EXPECT_TRUE(oom.status().IsOutOfMemory()) << oom.status().ToString();
    op->reset();
    EXPECT_EQ(tiny.bytes_allocated(), 0);
  }
}

// A partition's first rows: the stable top of its rows, or its rows unchanged when they are
// few; out of memory it fails and leaves nothing behind.
TEST_F(PartOperatorsTest, KeepFirstRowsIsAStableTopOfThePartition) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("i", arrow::int64())});
  // k = i % 4 over i = 0..999 in chunks of 100: many ties on k.
  const auto chunks = [&] {
    std::vector<std::shared_ptr<arrow::RecordBatch>> out;
    for (int64_t c = 0; c < 10; ++c) {
      std::vector<std::optional<int64_t>> k;
      std::vector<std::optional<int64_t>> i;
      for (int64_t r = 0; r < 100; ++r) {
        k.emplace_back(((c * 100) + r) % 4);
        i.emplace_back((c * 100) + r);
      }
      out.push_back(arrow::RecordBatch::Make(schema, 100, {Int64s(k), Int64s(i)}));
    }
    return out;
  };
  auto comparator = RowComparator::Make(
      schema, {plan::SortKey{.column = Column(0, "k", LogicalType::kBigInt), .descending = true}});
  ASSERT_TRUE(comparator.ok());
  // The first 30 rows: k = 3, in their order (i = 3, 7, 11, ...).
  auto top = KeepFirstRows(chunks(), *comparator, 30, arrow::default_memory_pool(), nullptr);
  ASSERT_TRUE(top.ok()) << top.status().ToString();
  ASSERT_EQ(top->size(), 1U);
  ASSERT_EQ(top->front()->num_rows(), 30);
  const auto& ids = static_cast<const arrow::Int64Array&>(*top->front()->column(1));
  for (int64_t r = 0; r < 30; ++r) {
    EXPECT_EQ(ids.Value(r), 3 + (4 * r));
  }
  // At most `keep` rows: unchanged.
  const auto all = chunks();
  auto unchanged = KeepFirstRows(all, *comparator, 1000, arrow::default_memory_pool(), nullptr);
  ASSERT_TRUE(unchanged.ok());
  ASSERT_EQ(unchanged->size(), all.size());
  EXPECT_EQ(unchanged->front().get(), all.front().get());
  // Out of memory (the sort buffer's containers on the budget, or the kept rows on the pool).
  for (const int64_t limit : {int64_t{64}, int64_t{4096}, int64_t{20000}}) {
    MemoryBudget budget(limit);
    auto failed = KeepFirstRows(chunks(), *comparator, 30, &budget, &budget);
    EXPECT_TRUE(failed.status().IsOutOfMemory()) << limit << ": " << failed.status().ToString();
    EXPECT_EQ(budget.bytes_allocated(), 0) << limit;
  }
}

// A global aggregation of only COUNT(DISTINCT x) is planned as a GROUP BY of x (merged in parallel,
// partitioned) and COUNT(x) over the groups: the counts of the serial COUNT(DISTINCT) state, for
// DOUBLE (-0.0 with 0.0, one NaN), BIGINT with NULLs, VARCHAR, repeated calls and no rows, on any
// number of threads.
TEST_F(PartOperatorsTest, CountDistinctAloneIsAParallelGroupBy) {
  const auto pool = Pool();
  const std::vector<plan::BoundColumn> columns = {Column(0, "k", LogicalType::kDouble),
                                                  Column(1, "g", LogicalType::kBigInt),
                                                  Column(2, "s", LogicalType::kVarchar)};
  for (const plan::BoundColumn& column : columns) {
    const std::vector<plan::AggregateCall> calls = {
        {.kind = plan::AggKind::kCountDistinct, .arg = column, .type = LogicalType::kBigInt},
        {.kind = plan::AggKind::kCountDistinct, .arg = column, .type = LogicalType::kBigInt}};
    for (const bool empty : {false, true}) {
      const auto table = [&](bool split) {
        if (!empty) {
          return GroupingTable(split);
        }
        const auto full = GroupingTable(false);
        return std::make_shared<MemoryTable>(full->schema(), arrow::RecordBatchVector{}, split);
      };
      ScalarAggregateOperator serial(
          std::make_unique<TableScanOperator>(table(false), std::vector<int>{0, 1, 2, 3, 4}),
          calls);
      ExecContext ctx{.pool = arrow::default_memory_pool(), .batch_size = 3};
      const auto expected = Drain(serial, ctx);
      ASSERT_TRUE(expected.ok()) << expected.status().ToString();
      const auto plan =
          PlanOf(Node(plan::AggregateNode{
                     .input = Node(plan::ScanNode{
                         .table = table(true), .table_name = "t", .fields = {0, 1, 2, 3, 4}}),
                     .aggregates = calls}),
                 2);
      for (arrow::internal::Executor* executor :
           {static_cast<arrow::internal::Executor*>(nullptr),
            static_cast<arrow::internal::Executor*>(pool.get())}) {
        const auto result = Run(plan, executor);
        ASSERT_TRUE(result.ok()) << result.status().ToString();
        EXPECT_TRUE(SameRows(**result, **expected)) << column.name << " empty=" << empty << "\n"
                                                    << (*result)->ToString() << "\n"
                                                    << (*expected)->ToString();
      }
    }
  }
}

// ---- two-level aggregation (docs/adr/0014-two-level-aggregation.md) ----

// 16 parts of 40 rows (every fifth part empty): k (BIGINT, 1 in a third of the rows: a heavy key;
// NULL every ninth), s (VARCHAR, 4 values), day (DATE), x (BIGINT, NULL every 13th), y (VARCHAR,
// NULL every 17th), v (BIGINT, negative and positive).
std::shared_ptr<MemoryTable> TwoLevelTable(bool split, bool empty = false) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("s", arrow::binary()),
                     arrow::field("day", arrow::date32()), arrow::field("x", arrow::int64()),
                     arrow::field("y", arrow::binary()), arrow::field("v", arrow::int64())});
  arrow::RecordBatchVector batches;
  for (int64_t part = 0; part < (empty ? 0 : 16); ++part) {
    std::vector<std::optional<int64_t>> k;
    std::vector<std::optional<std::string>> str;
    arrow::Date32Builder day;
    std::vector<std::optional<int64_t>> x;
    std::vector<std::optional<std::string>> y;
    std::vector<std::optional<int64_t>> v;
    const int64_t rows = part % 5 == 4 ? 0 : 40;
    for (int64_t i = 0; i < rows; ++i) {
      const int64_t r = (part * 40) + i;
      std::optional<int64_t> key = r % 3 == 0 ? 1 : (r * 7) % 23;
      if (r % 9 == 0) {
        key.reset();
      }
      k.push_back(key);
      str.emplace_back(std::string(1, static_cast<char>('a' + (r % 4))));
      EXPECT_TRUE(day.Append(static_cast<int32_t>(r % 5)).ok());
      x.push_back(r % 13 == 0 ? std::nullopt : std::optional<int64_t>((r * 31) % 97));
      y.push_back(r % 17 == 0 ? std::nullopt : std::optional<std::string>(std::to_string(r % 29)));
      v.emplace_back(r - 200);
    }
    batches.push_back(
        arrow::RecordBatch::Make(schema, rows,
                                 {Int64s(k), testing::Strings(str), day.Finish().ValueOrDie(),
                                  Int64s(x), testing::Strings(y), Int64s(v)}));
  }
  if (!split) {
    auto combined = arrow::Table::FromRecordBatches(schema, batches).ValueOrDie();
    auto one = combined->CombineChunksToBatch().ValueOrDie();
    return std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{one}, false);
  }
  return std::make_shared<MemoryTable>(schema, std::move(batches), true);
}

// The two-level operator over every part of `table`, sampling its first `sample_parts` parts.
arrow::Result<std::shared_ptr<arrow::Table>> RunTwoLevel(
    const std::shared_ptr<MemoryTable>& table, int64_t sample_parts,
    const std::vector<plan::BoundColumn>& keys, const std::vector<plan::AggregateCall>& calls,
    arrow::internal::Executor* executor) {
  const std::vector<int> fields = {0, 1, 2, 3, 4, 5};
  // `columns = fields`: a non-const copy, so that moving the closure moves it rather than copying.
  PartPipeline pipeline =
      [table, columns = fields](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
    return std::make_unique<TableScanOperator>(table, columns, part);
  };
  std::shared_ptr<arrow::Schema> schema;
  if (keys.empty()) {
    schema = ScalarAggregateOperator(std::make_unique<TableScanOperator>(table, fields), calls)
                 .output_schema();
  } else {
    schema = GroupAggregateOperator(std::make_unique<TableScanOperator>(table, fields), keys, calls)
                 .output_schema();
  }
  PartTwoLevelAggregateOperator op(std::move(pipeline), table->num_parts(), sample_parts, 6, keys,
                                   calls, schema, keys.empty());
  ExecContext ctx{.pool = arrow::default_memory_pool(),
                  .batch_size = 3,
                  .executor = executor,
                  .threads = executor == nullptr ? 1 : kThreads};
  return Drain(op, ctx);
}

// The two levels give the rows of the serial GroupAggregateOperator (as a set) and, without keys,
// of ScalarAggregateOperator: COUNT(DISTINCT) of two columns (one of them twice, NULLs skipped)
// with COUNT(*), COUNT, integer SUM and AVG, VARCHAR MIN and BIGINT MAX, by a skewed BIGINT key
// (heavy, with NULL), two keys, a VARCHAR key, a DATE key and none; for a sample of no part, some
// parts and every part; with no rows. The same rows in the same order on any number of threads.
TEST_F(PartOperatorsTest, TwoLevelAggregationIsTheSerialOne) {
  const auto pool = Pool();
  const auto k = Column(0, "k", LogicalType::kBigInt);
  const auto str = Column(1, "s", LogicalType::kVarchar);
  const auto day = Column(2, "day", LogicalType::kDate);
  const auto x = Column(3, "x", LogicalType::kBigInt);
  const auto y = Column(4, "y", LogicalType::kVarchar);
  const auto v = Column(5, "v", LogicalType::kBigInt);
  const std::vector<plan::AggregateCall> calls = {
      {.kind = plan::AggKind::kCountDistinct, .arg = x, .type = LogicalType::kBigInt},
      {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt},
      {.kind = plan::AggKind::kCountDistinct, .arg = y, .type = LogicalType::kBigInt},
      {.kind = plan::AggKind::kSum, .arg = v, .type = LogicalType::kHugeInt},
      {.kind = plan::AggKind::kCountDistinct, .arg = x, .type = LogicalType::kBigInt},
      {.kind = plan::AggKind::kCount, .arg = y, .type = LogicalType::kBigInt},
      {.kind = plan::AggKind::kAvg, .arg = v, .type = LogicalType::kDouble},
      {.kind = plan::AggKind::kMin, .arg = str, .type = LogicalType::kVarchar},
      {.kind = plan::AggKind::kMax, .arg = v, .type = LogicalType::kBigInt}};
  const std::vector<int> fields = {0, 1, 2, 3, 4, 5};
  for (const std::vector<plan::BoundColumn>& keys :
       {std::vector<plan::BoundColumn>{k}, std::vector<plan::BoundColumn>{k, str},
        std::vector<plan::BoundColumn>{str}, std::vector<plan::BoundColumn>{day},
        std::vector<plan::BoundColumn>{}}) {
    ASSERT_TRUE(TwoLevelAggregation(keys, calls));
    for (const bool empty : {false, true}) {
      ExecContext ctx{.pool = arrow::default_memory_pool(), .batch_size = 3};
      std::unique_ptr<Operator> serial;
      auto scan = std::make_unique<TableScanOperator>(TwoLevelTable(false, empty), fields);
      if (keys.empty()) {
        serial = std::make_unique<ScalarAggregateOperator>(std::move(scan), calls);
      } else {
        serial = std::make_unique<GroupAggregateOperator>(std::move(scan), keys, calls);
      }
      const auto expected = Drain(*serial, ctx);
      ASSERT_TRUE(expected.ok()) << expected.status().ToString();
      for (const int64_t sample : {0, 3, 16}) {
        const auto one_thread =
            RunTwoLevel(TwoLevelTable(true, empty), sample, keys, calls, nullptr);
        ASSERT_TRUE(one_thread.ok()) << one_thread.status().ToString();
        const auto four_threads =
            RunTwoLevel(TwoLevelTable(true, empty), sample, keys, calls, pool.get());
        ASSERT_TRUE(four_threads.ok()) << four_threads.status().ToString();
        EXPECT_TRUE(SameRows(**four_threads, **one_thread)) << keys.size() << " " << sample;
        EXPECT_TRUE(SameRows(*SortedRows(*one_thread), *SortedRows(*expected)))
            << keys.size() << " sample " << sample << " empty " << empty << "\n"
            << (*one_thread)->ToString() << "\n"
            << (*expected)->ToString();
      }
    }
  }
}

// Which aggregations run in two levels: some COUNT(DISTINCT) of a column that is not a key, no
// DOUBLE key, and only calls whose merge order cannot change their result.
TEST_F(PartOperatorsTest, TwoLevelAggregationNeedsOrderIndependentCalls) {
  const auto k = Column(0, "k", LogicalType::kBigInt);
  const auto d = Column(1, "d", LogicalType::kDouble);
  const auto x = Column(2, "x", LogicalType::kBigInt);
  const auto h = Column(3, "h", LogicalType::kHugeInt);
  const auto ts = Column(4, "ts", LogicalType::kTimestamp);
  const auto call = [](plan::AggKind kind, std::optional<plan::BoundColumn> arg, LogicalType type) {
    return plan::AggregateCall{.kind = kind, .arg = std::move(arg), .type = type};
  };
  const auto distinct = call(plan::AggKind::kCountDistinct, x, LogicalType::kBigInt);
  EXPECT_TRUE(TwoLevelAggregation({k}, {distinct}));
  EXPECT_TRUE(TwoLevelAggregation({}, {distinct}));
  EXPECT_TRUE(
      TwoLevelAggregation({k}, {distinct, call(plan::AggKind::kAvg, ts, LogicalType::kTimestamp),
                                call(plan::AggKind::kCount, d, LogicalType::kBigInt),
                                call(plan::AggKind::kCountDistinct, d, LogicalType::kBigInt)}));
  EXPECT_FALSE(
      TwoLevelAggregation({k}, {call(plan::AggKind::kCountStar, {}, LogicalType::kBigInt)}))
      << "no COUNT(DISTINCT)";
  EXPECT_FALSE(TwoLevelAggregation({x}, {distinct})) << "the distinct column is a key";
  EXPECT_FALSE(TwoLevelAggregation({d}, {distinct})) << "a DOUBLE key";
  EXPECT_FALSE(
      TwoLevelAggregation({k}, {distinct, call(plan::AggKind::kSum, d, LogicalType::kDouble)}));
  EXPECT_FALSE(
      TwoLevelAggregation({k}, {distinct, call(plan::AggKind::kAvg, d, LogicalType::kDouble)}));
  EXPECT_FALSE(
      TwoLevelAggregation({k}, {distinct, call(plan::AggKind::kMin, d, LogicalType::kDouble)}));
  EXPECT_FALSE(
      TwoLevelAggregation({k}, {distinct, call(plan::AggKind::kSum, h, LogicalType::kHugeInt)}));
}

// A two-level partition sends a group by the hash of its first keys, or by the hash of all its
// keys when the first keys' hash is heavy: a pure function of the keys, so the same group goes to
// the same partition from every part.
TEST_F(PartOperatorsTest, HeavyKeysSpreadOverThePartitions) {
  const auto k = Column(0, "k", LogicalType::kBigInt);
  const auto x = Column(1, "x", LogicalType::kBigInt);
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("x", arrow::int64())});
  std::vector<std::optional<int64_t>> ks;
  std::vector<std::optional<int64_t>> xs;
  for (int64_t i = 0; i < 400; ++i) {
    ks.emplace_back(i % 4 == 0 ? 7 : i % 5);  // 7 in a quarter of the rows
    xs.emplace_back(i);
  }
  const auto batch = arrow::RecordBatch::Make(schema, 400, {Int64s(ks), Int64s(xs)});
  const auto partitions_of = [&](std::span<const std::uint64_t> heavy) {
    auto table = GroupTable::Make({k, x}, {}, 2, arrow::default_memory_pool(), nullptr,
                                  /*first_keys=*/false);
    EXPECT_TRUE(table.ok());
    EXPECT_TRUE((*table)->Consume(*batch).ok());
    EXPECT_TRUE((*table)->Partition(1, heavy).ok());
    // Per partition, the distinct values of k in it.
    std::vector<std::set<int64_t>> keys((*table)->num_partitions());
    const auto uniques = (*table)->uniques();
    EXPECT_TRUE(uniques.ok());
    const auto values =
        std::static_pointer_cast<arrow::Int64Array>(uniques->batch.values[0].make_array());
    for (std::size_t p = 0; p < keys.size(); ++p) {
      for (const std::uint32_t g : (*table)->partition_groups(p)) {
        keys[p].insert(values->Value(g));
      }
    }
    return keys;
  };
  const auto count = [](const std::vector<std::set<int64_t>>& keys, int64_t key) {
    return std::ranges::count_if(keys, [&](const auto& in) { return in.contains(key); });
  };
  const auto light = partitions_of({});
  for (int64_t key : {0, 1, 2, 3, 4, 7}) {
    EXPECT_EQ(count(light, key), 1) << key;  // every key in one partition
  }
  // The hash of k = 7 alone, as the table computes it.
  auto single = GroupTable::Make({k}, {}, 2, arrow::default_memory_pool(), nullptr, false);
  ASSERT_TRUE(single.ok());
  const auto seven = arrow::RecordBatch::Make(schema, 1, {Int64s({7}), Int64s({0})});
  ASSERT_TRUE((*single)->Consume(*seven).ok());
  const auto hash = (*single)->PrefixHashes(1);
  ASSERT_TRUE(hash.ok());
  const auto spread = partitions_of(*hash);
  // Over half the partitions, whatever GroupTable::kPartitions is: 100 groups spread by the hash of
  // all their keys reach about 96% of 32 partitions and about 79% of 64.
  EXPECT_GT(count(spread, 7), std::ssize(spread) / 2) << "100 (7, x) groups over the partitions";
  for (int64_t key : {0, 1, 2, 3, 4}) {
    EXPECT_EQ(count(spread, key), 1) << key;
  }
  EXPECT_EQ(partitions_of(*hash), spread) << "the same partitions every time";
  // Without outer keys (a global aggregation) the empty prefix is heavy: groups spread by x.
  auto by_x = GroupTable::Make({x}, {}, 2, arrow::default_memory_pool(), nullptr, false);
  ASSERT_TRUE(by_x.ok());
  ASSERT_TRUE((*by_x)->Consume(*batch).ok());
  const auto empty_prefix = KeyHashes(arrow::compute::ExecBatch({}, 1));
  ASSERT_TRUE(empty_prefix.ok());
  ASSERT_TRUE((*by_x)->Partition(0, *empty_prefix).ok());
  // Three quarters of the partitions, whatever GroupTable::kPartitions is: 400 values reach nearly
  // all of them at 32 and at 64 alike.
  constexpr auto kMostPartitions = static_cast<std::ptrdiff_t>(3 * GroupTable::kPartitions / 4);
  EXPECT_GT(
      std::ranges::count_if(std::views::iota(std::size_t{0}, (*by_x)->num_partitions()),
                            [&](std::size_t p) { return !(*by_x)->partition_groups(p).empty(); }),
      kMostPartitions)
      << "400 values of x over the partitions";
}

// A key column reaches KeyHashes sliced (the routed rows of a materialized batch, a partition's
// keys), and the hash of a row is its own bytes wherever the slice starts: the type of a column and
// the base of its values are read once per column, not per row, so the offset has to be applied
// once rather than forgotten.
TEST_F(PartOperatorsTest, KeyHashesOfASliceAreTheHashesOfThoseRows) {
  const auto numbers = Int64s({10, 20, 30, 40, 50, 60, 70, 80});
  const auto strings = testing::Strings(
      {"a", "bb", std::nullopt, "dddd", "eeeee", "ffffff", std::nullopt, "hhhhhhhh"});
  arrow::BooleanBuilder flags;
  const std::vector<bool> bits = {true, false, true, true, false, false, true, false};
  ASSERT_TRUE(flags.AppendValues(bits).ok());
  const auto booleans = flags.Finish().ValueOrDie();
  for (const auto& column : arrow::ArrayVector{numbers, strings, booleans}) {
    for (const int64_t offset : {int64_t{1}, int64_t{3}, int64_t{5}}) {
      const int64_t length = column->length() - offset;
      const auto sliced = KeyHashes(arrow::compute::ExecBatch({column->Slice(offset)}, length));
      ASSERT_TRUE(sliced.ok()) << sliced.status().ToString();
      const auto whole = KeyHashes(arrow::compute::ExecBatch({column}, column->length()));
      ASSERT_TRUE(whole.ok()) << whole.status().ToString();
      const std::vector<std::uint64_t> expected(whole->begin() + offset, whole->end());
      EXPECT_EQ(*sliced, expected) << column->type()->ToString() << " from " << offset;
    }
  }
}

// A fixed-width column is allowed to carry no values buffer when it has no rows, or when every row
// of it is NULL, and the base of its values is taken once per column rather than per row: the
// column has to be reached through GetValues, which gives nullptr for those, and not through
// buffers[1]->data(), which dereferences one.
TEST_F(PartOperatorsTest, KeyHashesOfAColumnWithNoValuesBuffer) {
  const auto no_rows =
      arrow::MakeArray(arrow::ArrayData::Make(arrow::int64(), 0, {nullptr, nullptr}, 0));
  ASSERT_EQ(no_rows->data()->buffers[1], nullptr);
  const auto empty = KeyHashes(arrow::compute::ExecBatch({no_rows}, 0));
  ASSERT_TRUE(empty.ok()) << empty.status().ToString();
  EXPECT_TRUE(empty->empty());

  constexpr int64_t kNullRows = 8;
  auto bitmap = arrow::AllocateBitmap(kNullRows).ValueOrDie();
  std::memset(bitmap->mutable_data(), 0, static_cast<std::size_t>(bitmap->size()));
  const auto all_null = arrow::MakeArray(
      arrow::ArrayData::Make(arrow::int64(), kNullRows, {bitmap, nullptr}, kNullRows));
  ASSERT_EQ(all_null->data()->buffers[1], nullptr);
  ASSERT_EQ(all_null->null_count(), kNullRows);
  const auto nulls = KeyHashes(arrow::compute::ExecBatch({all_null}, kNullRows));
  ASSERT_TRUE(nulls.ok()) << nulls.status().ToString();
  // Every row is the one NULL hash, which is what a column of NULLs hashed to before.
  const auto expected = KeyHashes(
      arrow::compute::ExecBatch({Int64s({std::nullopt, std::nullopt, std::nullopt, std::nullopt,
                                         std::nullopt, std::nullopt, std::nullopt, std::nullopt})},
                                kNullRows));
  ASSERT_TRUE(expected.ok()) << expected.status().ToString();
  EXPECT_EQ(*nulls, *expected);
}

// ---- rows routed past the parts' own tables ----

// 12 parts of 40 rows (every fourth empty): u (BIGINT, unique per row: parts that do not reduce),
// k (BIGINT, 5 values), d (DOUBLE key with -0.0, 0.0, NaN, NULL), s (VARCHAR), v (BIGINT), and v as
// m (DECIMAL(38,2)) and n (DECIMAL(15,2)).
std::shared_ptr<MemoryTable> RoutedTable(bool split) {
  const auto schema =
      arrow::schema({arrow::field("u", arrow::int64()), arrow::field("k", arrow::int64()),
                     arrow::field("d", arrow::float64()), arrow::field("s", arrow::binary()),
                     arrow::field("v", arrow::int64()), arrow::field("m", arrow::decimal128(38, 2)),
                     // Through plan::ToArrow, like the column built below: the aggregate checks the
                     // physical type of its input against the plan's, so a hand-named width here
                     // tests nothing but the mismatch (ADR 0021's decimal64 item).
                     arrow::field("n", plan::ToArrow(plan::LogicalType::Decimal(15, 2)))});
  const std::vector<double> doubles = {-0.0, 0.0, std::nan(""), 1.5, -std::nan("")};
  arrow::RecordBatchVector batches;
  for (int64_t part = 0; part < 12; ++part) {
    std::vector<std::optional<int64_t>> u;
    std::vector<std::optional<int64_t>> k;
    arrow::DoubleBuilder d;
    std::vector<std::optional<std::string>> str;
    std::vector<std::optional<int64_t>> v;
    arrow::Decimal128Builder m(arrow::decimal128(38, 2));
    std::vector<std::optional<std::string>> n;
    const int64_t rows = part % 4 == 3 ? 0 : 40;
    for (int64_t i = 0; i < rows; ++i) {
      const int64_t r = (part * 40) + i;
      u.push_back(r % 17 == 0 ? std::nullopt : std::optional<int64_t>(r));
      k.emplace_back(r % 5);
      EXPECT_TRUE(
          (r % 13 == 0 ? d.AppendNull() : d.Append(doubles[static_cast<std::size_t>(r % 5)])).ok());
      str.emplace_back("s" + std::to_string(r % 7));
      v.emplace_back(r % 11);
      EXPECT_TRUE(m.Append(arrow::Decimal128(r % 11)).ok());
      n.emplace_back(std::to_string(r % 11));
    }
    batches.push_back(arrow::RecordBatch::Make(
        schema, rows,
        {Int64s(u), Int64s(k), d.Finish().ValueOrDie(), testing::Strings(str), Int64s(v),
         m.Finish().ValueOrDie(), testing::Decimals(plan::LogicalType::Decimal(15, 2), n)}));
  }
  if (!split) {
    auto combined = arrow::Table::FromRecordBatches(schema, batches).ValueOrDie();
    auto one = combined->CombineChunksToBatch().ValueOrDie();
    return std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{one}, false);
  }
  return std::make_shared<MemoryTable>(schema, std::move(batches), true);
}

// Inspect the target at selected part boundaries and compare finalized rows with serial execution.
void CheckGroupScanLookahead(arrow::internal::Executor* executor) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  arrow::RecordBatchVector batches;
  const auto add_parts = [&](std::size_t parts, int rows, int distinct = 4) {
    std::vector<std::optional<int64_t>> values;
    values.reserve(Narrow<std::size_t>(rows));
    for (int i = 0; i < rows; ++i) {
      values.emplace_back(i % distinct);
    }
    batches.insert(batches.end(), parts, arrow::RecordBatch::Make(schema, rows, {Int64s(values)}));
  };
  // The first part widens immediately. It also takes the complete first sample below the local
  // group threshold; the seven remaining parts alone would meet the threshold exactly.
  add_parts(1, 8, 1);
  add_parts(7, 12, 3);
  // A single heavy part gives the second sample exactly half routed rows. The third sample
  // has exactly three local groups per four local rows. Together they narrow the window.
  add_parts(1, 36);
  add_parts(7, 4);
  add_parts(8, 12, 3);
  add_parts(8, 0);  // empty parts widen
  // Each isolated qualifying sample is interrupted: once by one fewer local group, then by
  // eight parts each routing only their final row. Neither pair can narrow the window.
  add_parts(8, 12, 3);
  add_parts(7, 12, 3);
  add_parts(1, 12, 2);
  add_parts(8, 12, 3);
  add_parts(8, 5);
  add_parts(8, 12, 3);
  add_parts(8, 12, 3);  // two consecutive qualifying samples narrow again
  add_parts(1, 1);
  const auto k = Column(0, "k", LogicalType::kBigInt);
  const plan::AggregateCall count{
      .kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt};
  const auto run = [&](const std::shared_ptr<MemoryTable>& table, int64_t parts,
                       arrow::internal::Executor* pool, ProfileNode* profile) {
    const PartPipeline pipeline =
        [table](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
      return std::make_unique<TableScanOperator>(table, std::vector<int>{0}, part);
    };
    const GroupAggregateOperator schema_source(pipeline(0).ValueOrDie(), {k}, {count});
    PartGroupAggregateOperator op(pipeline, parts, 1, {k}, {count}, schema_source.output_schema());
    op.set_profile(profile);
    return Drain(op,
                 {.batch_size = 4, .executor = pool, .threads = pool == nullptr ? 1 : kThreads});
  };
  const auto table = std::make_shared<MemoryTable>(schema, batches, true);
  struct Prefix {
    int64_t parts;
    int64_t narrow;
    int64_t wide;
  };
  for (const auto [parts, narrow, wide] :
       {Prefix{.parts = 2, .narrow = 1, .wide = 1}, Prefix{.parts = 17, .narrow = 1, .wide = 16},
        Prefix{.parts = 25, .narrow = 2, .wide = 23}, Prefix{.parts = 33, .narrow = 9, .wide = 24},
        Prefix{.parts = 57, .narrow = 9, .wide = 48}, Prefix{.parts = 73, .narrow = 9, .wide = 64},
        Prefix{.parts = 81, .narrow = 10, .wide = 71}}) {
    SCOPED_TRACE(parts);
    ProfileNode parallel;
    const auto result = run(table, parts, executor, &parallel);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(MetricValue(parallel, "narrow_scan_parts"), narrow);
    EXPECT_EQ(MetricValue(parallel, "wide_scan_parts"), wide);
    if (parts == table->num_parts()) {
      ProfileNode serial;
      const auto expected = run(table, parts, nullptr, &serial);
      ASSERT_TRUE(expected.ok()) << expected.status();
      EXPECT_TRUE(SameRows(**result, **expected));
      EXPECT_EQ(MetricValue(serial, "narrow_scan_parts"), 0);
      EXPECT_EQ(MetricValue(serial, "wide_scan_parts"), 0);
    }
  }
  // The wide call that accepted part 23 submitted up to part 39. Narrow admissions on parts
  // 24-26 let those outstanding scans drain, even with profiling disabled.
  const auto failing = std::make_shared<MemoryTable>(schema, std::move(batches), true);
  failing->FailPart(26);
  const auto failed = run(failing, failing->num_parts(), executor, nullptr);
  ASSERT_TRUE(failed.status().IsIOError()) << failed.status();
  EXPECT_EQ(failed.status().message(), "part 26 is broken");
  std::vector<int64_t> opened(40);
  std::ranges::iota(opened, int64_t{0});
  EXPECT_EQ(failing->scanned_parts(), opened);

  // A narrow start needs only its first qualifying full sample to stay narrow on part nine.
  batches.clear();
  add_parts(9, 8, 3);
  const auto qualifying = std::make_shared<MemoryTable>(schema, std::move(batches), true);
  ProfileNode profile;
  const auto result = run(qualifying, qualifying->num_parts(), executor, &profile);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(MetricValue(profile, "narrow_scan_parts"), 9);
  EXPECT_EQ(MetricValue(profile, "wide_scan_parts"), 0);
}

void CheckDenseTupleRollup(arrow::internal::Executor* executor) {
  // In the small dictionary IDs 0 and 32 share a subtotal. ID 64
  // occupies a second bitmap word and occurs only with NULL values. The real
  // (NULL, NULL) tuple and its subtotal need distinct GROUPING bits.
  std::vector<std::optional<std::string>> topics(65537, "a");
  std::vector<std::optional<std::string>> shades;
  shades.reserve(topics.size());
  for (std::size_t id = 0; id < topics.size(); ++id) {
    shades.emplace_back(std::to_string(id));
  }
  topics[31] = std::nullopt;
  shades[31] = std::nullopt;
  topics[64] = "b";
  const auto topic = testing::Strings(topics);
  const auto shade = testing::Strings(shades);
  const auto ids = testing::Int32s({0, 32, 31, 64, 0, 0, 31, 32, 64, 0});
  const auto decoded_topic = arrow::compute::Take(topic, ids).ValueOrDie().make_array();
  const auto decoded_shade = arrow::compute::Take(shade, ids).ValueOrDie().make_array();
  for (const bool average : {true, false}) {
    SCOPED_TRACE(average);
    // The two groups in topic a have three and one non-NULL inputs respectively.
    // The SUM crosses INT64_MAX within one detail group and again in its subtotal.
    const auto values = average ? testing::Int32s({10, 90, 50, std::nullopt, 20, 30, 70,
                                                   std::nullopt, std::nullopt, std::nullopt})
                                : Int64s({std::numeric_limits<int64_t>::max(), 90, 50, std::nullopt,
                                          20, 30, 70, std::nullopt, std::nullopt, std::nullopt});
    const plan::AggregateCall call{
        .kind = average ? plan::AggKind::kAvg : plan::AggKind::kSum,
        .arg = Column(2, "v", average ? LogicalType::kInteger : LogicalType::kBigInt),
        .type = average ? LogicalType::kDouble : LogicalType::kHugeInt};
    // The larger SUM dictionary has very few matches per batch. Even with several
    // workers it should need only one accumulator.
    const int32_t domain = average ? 65 : 65537;
    MemoryBudget budget(std::nullopt);
    const auto run = [&](MemoryBudget& memory, const std::shared_ptr<arrow::Array>& encoded,
                         int threads, ProfileNode& profile, bool fail_part = false) {
      const auto a = encoded ? encoded : decoded_topic;
      const auto b = encoded ? std::make_shared<arrow::NullArray>(ids->length()) : decoded_shade;
      const auto schema =
          arrow::schema({arrow::field("topic", a->type()), arrow::field("shade", b->type()),
                         arrow::field("v", values->type())});
      const auto rows = arrow::RecordBatch::Make(schema, ids->length(), {a, b, values});
      const auto table = std::make_shared<MemoryTable>(
          schema, arrow::RecordBatchVector{rows->Slice(0, 5), rows->Slice(5, 0), rows->Slice(5)},
          true);
      const PartPipeline pipeline =
          [table, rows, fail_part](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
        if (fail_part && part == 2) {
          auto source = std::make_unique<testing::ScriptedSource>(
              rows->schema(), std::vector<Batch>{{.data = rows->Slice(5, 2)}});
          source->FailAt(1, arrow::Status::OutOfMemory("dense part after first batch"));
          return source;
        }
        return std::make_unique<TableScanOperator>(table, std::vector<int>{0, 1, 2}, part);
      };
      PartGroupingSetsOperator op(
          pipeline, table->num_parts(), 3,
          {Column(0, "topic", LogicalType::kVarchar), Column(1, "shade", LogicalType::kVarchar)},
          {{0, 1}, {0}, {}}, {call}, {{.args = {0, 1}}});
      if (encoded) {
        auto dictionary = std::make_shared<GroupKeyDictionary>();
        dictionary->tuple_values = {topic->Slice(0, domain), shade->Slice(0, domain)};
        op.SetRootDictionary(std::move(dictionary));
      }
      op.set_profile(&profile);
      return Drain(op, {.pool = &memory,
                        .batch_size = 2,
                        .executor = threads == 1 ? nullptr : executor,
                        .threads = threads,
                        .budget = &memory});
    };
    ProfileNode plain;
    const auto expected = run(budget, nullptr, 1, plain);
    ASSERT_TRUE(expected.ok()) << expected.status();
    ASSERT_EQ((*expected)->num_rows(), 8);
    EXPECT_EQ(MetricValue(plain, "dense_tuple_slots"), 0);
    const auto held = budget.bytes_allocated();
    for (const int threads : {1, kThreads}) {
      SCOPED_TRACE(threads);
      ProfileNode profile;
      {
        const auto result = run(budget, ids, threads, profile);
        ASSERT_TRUE(result.ok()) << result.status();
        EXPECT_GT(MetricValue(profile, "dense_tuple_slots"), 0);
        if (!average) {
          EXPECT_EQ(MetricValue(profile, "dense_tuple_slots"), 1);
        }
        EXPECT_TRUE(SameRows(*SortedRows(*result), *SortedRows(*expected)));
      }
      EXPECT_EQ(budget.bytes_allocated(), held);
    }
    if (!average) {
      // The dense scan window exceeds one quarter of this budget. Use the original
      // encoded plan, which has room for the four matched groups.
      MemoryBudget limited(16 * 1024 * 1024);
      ProfileNode profile;
      const auto result = run(limited, ids, kThreads, profile);
      ASSERT_TRUE(result.ok()) << result.status();
      EXPECT_EQ(MetricValue(profile, "dense_tuple_slots"), 0);
      EXPECT_TRUE(SameRows(*SortedRows(*result), *SortedRows(*expected)));
    }
    // Fail on a later slice, after earlier rows have already updated the accumulator.
    for (const auto bad : std::array<std::optional<int32_t>, 3>{-1, domain, std::nullopt}) {
      ProfileNode profile;
      const auto invalid = testing::Int32s({0, 32, 31, 64, 0, 0, 31, 32, 64, bad});
      const auto result = run(budget, invalid, kThreads, profile);
      EXPECT_TRUE(result.status().IsInvalid()) << result.status();
      EXPECT_EQ(budget.bytes_allocated(), held);
    }
    // A dense slot can hold earlier parts. Only the whole operator may retry after an update.
    ProfileNode failed;
    const auto result = run(budget, ids, kThreads, failed, /*fail_part=*/true);
    ASSERT_TRUE(result.status().IsOutOfMemory()) << result.status();
    EXPECT_EQ(result.status().message(), "dense part after first batch");
    EXPECT_EQ(budget.part_retries(), 0U);
    EXPECT_EQ(budget.bytes_allocated(), held);
  }
}

// Each part ends before the ordinary per-part routing decision. In the nearly unique
// case, later parts both add to existing sums and introduce new groups.
void CheckSmallPartRouting(arrow::internal::Executor* executor) {
  constexpr int64_t kRows = 4096;
  const auto schema =
      arrow::schema({arrow::field("a", arrow::int64()), arrow::field("b", arrow::int64()),
                     arrow::field("v", arrow::int64())});
  const std::vector<plan::BoundColumn> keys{Column(0, "a", LogicalType::kBigInt),
                                            Column(1, "b", LogicalType::kBigInt)};
  const std::vector<plan::AggregateCall> sums{{.kind = plan::AggKind::kSum,
                                               .arg = Column(2, "v", LogicalType::kBigInt),
                                               .type = LogicalType::kHugeInt}};
  const auto output = GroupAggregateSchema(keys, sums);
  const auto batch = [&](int64_t offset, bool distinct) {
    std::vector<std::optional<int64_t>> a;
    std::vector<std::optional<int64_t>> b;
    std::vector<std::optional<int64_t>> v;
    for (int64_t row = 0; row < kRows; ++row) {
      a.emplace_back(row % 16);
      b.emplace_back(distinct ? offset + (row / 16) : 0);
      v.emplace_back(row - 1000);
    }
    a.back() = 0;  // duplicate a key within each part
    b.front() = std::nullopt;
    v.front() = std::nullopt;
    return arrow::RecordBatch::Make(schema, kRows, {Int64s(a), Int64s(b), Int64s(v)});
  };
  arrow::RecordBatchVector sample;
  for (int64_t part = 0; part < 16; ++part) {
    sample.push_back(batch(part * (kRows / 16), true));
  }
  const auto first = sample.front();
  const auto second = batch(kRows + (kRows / 32), true);
  const auto dense = batch(0, false);
  auto bitmap = arrow::AllocateBitmap(kRows).ValueOrDie();
  std::memset(bitmap->mutable_data(), 0, Narrow<std::size_t>(bitmap->size()));
  const auto nulls =
      arrow::MakeArray(arrow::ArrayData::Make(arrow::int64(), kRows, {bitmap, nullptr}, kRows));
  const auto missing = first->SetColumn(0, schema->field(0), nulls).ValueOrDie();
  enum class Case { kDense, kRepeated, kRoute, kChange, kRetry, kNoValues };
  struct Scenario {
    Case kind;
    int64_t parts;
    int64_t routed;
  };
  // First 16 sampled normally, one empty part, then an odd tail, a return to
  // ordinary grouping on the 32nd pair or replay from the failed pair.
  constexpr std::array kCases{Scenario{.kind = Case::kDense, .parts = 49, .routed = 0},
                              Scenario{.kind = Case::kRepeated, .parts = 49, .routed = 0},
                              Scenario{.kind = Case::kRoute, .parts = 49, .routed = 32},
                              Scenario{.kind = Case::kChange, .parts = 83, .routed = 61},
                              Scenario{.kind = Case::kRetry, .parts = 49, .routed = 9},
                              Scenario{.kind = Case::kNoValues, .parts = 49, .routed = 9}};
  for (const auto& [scenario, parts, expected_routed] : kCases) {
    SCOPED_TRACE(static_cast<int>(scenario));
    const auto run = [&](ProfileNode& profile, std::atomic<bool>* flag,
                         arrow::internal::Executor* pool) {
      std::atomic<bool> refuse = flag != nullptr && scenario == Case::kRetry;
      const PartPipeline pipeline = [&](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
        // Fail the second part of a pair after the first has already routed rows.
        if (part == 27 && refuse.exchange(false)) {
          return arrow::Status::OutOfMemory("routing test");
        }
        auto data = part < 20 ? first : second;
        if (part < 16 && scenario != Case::kRepeated) {
          data = sample[Narrow<std::size_t>(part)];
        }
        if (scenario == Case::kDense || (scenario == Case::kChange && part >= 64)) {
          data = dense;
        }
        if (scenario == Case::kNoValues && part == 26) {
          data = missing;
        }
        if (part == 17) {
          data = data->Slice(0, 0);  // only the other part of this pair contributes rows
        }
        if (part == 18 || (part == 26 && scenario == Case::kRetry)) {
          // Force a flush within one part, then combine its tail with the next part.
          std::vector<Batch> batches;
          constexpr int64_t kChunk = 480;
          for (int64_t offset = 0; offset < kRows; offset += kChunk) {
            const auto length = std::min(kChunk, kRows - offset);
            batches.push_back({.data = data->Slice(offset, length)});
          }
          return std::make_unique<testing::ScriptedSource>(schema, std::move(batches));
        }
        return std::make_unique<testing::ScriptedSource>(
            schema, std::vector<Batch>{{.data = std::move(data)}});
      };
      PartGroupAggregateOperator op(pipeline, parts, 3, keys, sums, output);
      op.set_profile(&profile);
      return Drain(op, {.executor = pool,
                        .threads = pool == nullptr ? 1 : kThreads,
                        .multi_part_grouping_used = flag});
    };
    ProfileNode baseline;
    const auto expected = run(baseline, nullptr, nullptr);
    ASSERT_TRUE(expected.ok()) << expected.status();
    EXPECT_EQ(MetricValue(baseline, "raw_parts"), 0);
    std::atomic<bool> used = false;
    ProfileNode profile(true);
    const auto actual = run(profile, &used, executor);
    ASSERT_TRUE(actual.ok()) << actual.status();
    // The local path, direct routing and replay must agree even on group order.
    EXPECT_TRUE((*actual)->Equals(**expected));
    ProfileNode serial;
    std::atomic<bool> used_serial = false;
    const auto one = run(serial, &used_serial, nullptr);
    ASSERT_TRUE(one.ok()) << one.status();
    EXPECT_TRUE((*actual)->Equals(**one));
    EXPECT_EQ(used_serial.load(), expected_routed != 0);
    EXPECT_EQ(used.load(), expected_routed != 0);
    const auto routed = MetricValue(profile, "raw_parts");
    EXPECT_EQ(routed, expected_routed);
    EXPECT_EQ(MetricValue(serial, "raw_parts"), routed);
    EXPECT_EQ(MetricValue(profile, "raw_rows"), routed * kRows);
    EXPECT_EQ(MetricValue(profile, "local_rows"), (parts - 1 - routed) * kRows);
    EXPECT_EQ(MetricValue(profile, "group_task_retries"),
              scenario == Case::kRetry || scenario == Case::kNoValues ? 1 : 0);
    EXPECT_EQ(MetricValue(profile, "group_task_downgrades"), scenario == Case::kChange ? 1 : 0);
    if (expected_routed != 0) {
      testing::ExpectRuntimeChoice(profile, "group_tasks", "route_pairs",
                                   plan::TraceOutcome::kApplied, {{"task_parts", 2}});
    }
  }
}

void CheckSharedLocalGroupTables(arrow::internal::Executor* executor) {
  constexpr int64_t kParts = (4 * int64_t{kThreads} * 16) + 5;
  constexpr int64_t kRowsPerPart = 1024;
  constexpr int64_t kUniqueParts = 4;
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("s", arrow::utf8())});
  const std::vector<plan::BoundColumn> keys{Column(0, "k", LogicalType::kBigInt),
                                            Column(1, "s", LogicalType::kVarchar)};
  const plan::AggregateCall sum{
      .kind = plan::AggKind::kSum, .arg = keys.front(), .type = LogicalType::kHugeInt};
  const std::vector<plan::AggregateCall> aggregates{
      sum, {.kind = plan::AggKind::kCountStar, .type = LogicalType::kBigInt}};
  const auto strings = arrow::MakeArrayOfNull(arrow::utf8(), kRowsPerPart).ValueOrDie();
  const auto batch = [&](const std::vector<std::optional<int64_t>>& values) {
    return arrow::RecordBatch::Make(schema, kRowsPerPart, {Int64s(values), strings});
  };
  std::array<std::shared_ptr<arrow::RecordBatch>, 2> alternating{
      batch(std::vector<std::optional<int64_t>>(kRowsPerPart, 1)),
      batch(std::vector<std::optional<int64_t>>(kRowsPerPart, 2))};
  std::array<std::shared_ptr<arrow::RecordBatch>, kUniqueParts> unique;
  for (std::size_t part = 0; part < unique.size(); ++part) {
    std::vector<std::optional<int64_t>> values;
    values.reserve(kRowsPerPart);
    for (int64_t row = 0; row < kRowsPerPart; ++row) {
      values.emplace_back(3 + (Narrow<int64_t>(part) * kRowsPerPart) + row);
    }
    unique[part] = batch(values);
  }
  const auto output = GroupAggregateSchema(keys, aggregates);
  const auto run = [&](arrow::internal::Executor* pool, const arrow::Status& refusal,
                       bool unique_sample, ProfileNode& profile) {
    std::atomic<int> attempts = 0;
    const PartPipeline pipeline = [&](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
      if (!refusal.ok() && part == 33 && attempts.fetch_add(1, std::memory_order_relaxed) == 0) {
        return refusal;
      }
      const auto i = Narrow<std::size_t>(part);
      auto rows = unique_sample && i < unique.size() ? unique[i] : alternating[i % 2];
      return std::make_unique<testing::ScriptedSource>(
          schema, std::vector<Batch>{{.data = std::move(rows)}});
    };
    PartGroupAggregateOperator op(pipeline, kParts, 2, keys, aggregates, output);
    op.set_profile(&profile);
    std::atomic<bool> used = false;
    return Drain(op, {.executor = pool,
                      .threads = pool == nullptr ? 1 : kThreads,
                      .multi_part_grouping_used = pool == nullptr ? nullptr : &used});
  };
  ProfileNode single;
  const auto expected = run(nullptr, arrow::Status::OK(), false, single);
  ASSERT_TRUE(expected.ok()) << expected.status();
  for (const auto& status : {arrow::Status::OK(), arrow::Status::OutOfMemory("group task budget"),
                             arrow::Status::CapacityError("group task capacity")}) {
    SCOPED_TRACE(status);
    ProfileNode profile;
    const auto actual = run(executor, status, false, profile);
    ASSERT_TRUE(actual.ok()) << actual.status();
    EXPECT_TRUE((*actual)->Equals(**expected));
    EXPECT_EQ(MetricValue(profile, "group_parts_per_task"), 16);
    EXPECT_EQ(MetricValue(profile, "group_task_backlog"), kThreads);
    EXPECT_EQ(MetricValue(profile, "group_task_retries"), status.ok() ? 0 : 1);
    EXPECT_EQ(MetricValue(profile, "local_groups"), status.ok() ? 37 : kParts - 14);
    EXPECT_EQ(MetricValue(profile, "local_rows"), kRowsPerPart * kParts);
  }
  ProfileNode unique_serial;
  const auto plain = run(nullptr, arrow::Status::OK(), true, unique_serial);
  ASSERT_TRUE(plain.ok()) << plain.status();
  ProfileNode unique_parallel;
  const auto declined = run(executor, arrow::Status::OK(), true, unique_parallel);
  ASSERT_TRUE(declined.ok()) << declined.status();
  EXPECT_TRUE(SameRows(*SortedRows(*declined), *SortedRows(*plain)));
  EXPECT_EQ(MetricValue(unique_parallel, "group_parts_per_task"), 0);
  EXPECT_EQ(MetricValue(unique_parallel, "group_sample_groups"), kUniqueParts * kRowsPerPart);
}

// A part whose first batch hardly reduces sends its other rows straight to the partitions: the
// groups are those of the serial GROUP BY (as a set) and the same on any number of threads, byte
// for byte, for unique and repeated keys, DOUBLE keys (-0.0 with 0.0, one NaN), NULL keys and every
// order-independent call; a DOUBLE SUM keeps the parts' own tables. The parts that routed rows are
// counted exactly.
TEST_F(PartOperatorsTest, RoutedRowsGiveTheSameGroups) {
  const auto pool = Pool();
  CheckGroupScanLookahead(pool.get());
  CheckDenseTupleRollup(pool.get());
  CheckSmallPartRouting(pool.get());
  CheckSharedLocalGroupTables(pool.get());
  const auto u = Column(0, "u", LogicalType::kBigInt);
  const auto k = Column(1, "k", LogicalType::kBigInt);
  const auto d = Column(2, "d", LogicalType::kDouble);
  const auto str = Column(3, "s", LogicalType::kVarchar);
  const auto v = Column(4, "v", LogicalType::kBigInt);
  const auto m = Column(5, "m", LogicalType::Decimal(38, 2));
  const auto n = Column(6, "n", LogicalType::Decimal(15, 2));
  const std::vector<plan::AggregateCall> calls = {
      {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt},
      {.kind = plan::AggKind::kCount, .arg = u, .type = LogicalType::kBigInt},
      {.kind = plan::AggKind::kSum, .arg = v, .type = LogicalType::kHugeInt},
      {.kind = plan::AggKind::kMin, .arg = str, .type = LogicalType::kVarchar},
      {.kind = plan::AggKind::kMax, .arg = d, .type = LogicalType::kDouble},
      {.kind = plan::AggKind::kCountDistinct, .arg = v, .type = LogicalType::kBigInt}};
  const plan::AggregateCall double_sum{
      .kind = plan::AggKind::kSum, .arg = d, .type = LogicalType::kDouble};
  const auto run = [&](const std::shared_ptr<MemoryTable>& table,
                       const std::vector<plan::BoundColumn>& keys,
                       const std::vector<plan::AggregateCall>& aggregates,
                       arrow::internal::Executor* executor, ProfileNode* profile,
                       const std::vector<plan::Predicate>& filter) {
    plan::LogicalNodePtr input =
        Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1, 2, 3, 4, 5, 6}});
    if (!filter.empty()) {
      input = Node(plan::FilterNode{.input = input, .predicates = filter});
    }
    const auto plan = PlanOf(
        Node(plan::GroupAggregateNode{.input = input, .keys = keys, .aggregates = aggregates}),
        keys.size() + aggregates.size());
    auto op = BuildPhysicalPlan(plan, profile);
    EXPECT_TRUE(op.ok()) << op.status().ToString();
    ExecContext ctx{.pool = arrow::default_memory_pool(),
                    .batch_size = 32,
                    .executor = executor,
                    .threads = executor == nullptr ? 1 : kThreads};
    return Drain(**op, ctx);
  };
  const auto raw_parts = [](const ProfileNode& root) -> int64_t {
    for (const ProfileMetric& metric : root.metrics()) {
      if (metric.name == "raw_parts") {
        return metric.value;
      }
    }
    return 0;
  };
  struct Case {
    std::vector<plan::BoundColumn> keys;
    std::vector<plan::AggregateCall> calls;
    int64_t routed;  // parts that route rows: 40 rows in batches of 32, 9 parts with rows
    std::vector<plan::Predicate> filter;
  };
  // A part routes when its first batch (32 rows) makes more groups than 1/4 of its rows: u (nearly
  // distinct) does, k (5 values) and d (4 groups) do not. A selective filter leaves batches of a
  // row or two: the decision waits for 32 rows, so no part routes, whatever the first batch looks
  // like.
  const std::vector<plan::Predicate> selective = {
      testing::Compare(v, plan::CompareOp::kEq, BigInt(3))};
  std::vector<plan::AggregateCall> with_double_sum = calls;
  with_double_sum.push_back(double_sum);
  // A SUM of a DECIMAL beyond 18 digits checks 128 bits at every addition, like HUGEINT: no part
  // routes. One of at most 18 digits cannot reach that check, so it routes like the integer calls.
  std::vector<plan::AggregateCall> with_wide_decimal = calls;
  with_wide_decimal.push_back(
      {.kind = plan::AggKind::kSum, .arg = m, .type = LogicalType::Decimal(38, 2)});
  std::vector<plan::AggregateCall> with_narrow_decimal = calls;
  with_narrow_decimal.push_back(
      {.kind = plan::AggKind::kSum, .arg = n, .type = LogicalType::Decimal(38, 2)});
  with_narrow_decimal.push_back(
      {.kind = plan::AggKind::kAvg, .arg = n, .type = LogicalType::kDouble});
  // v (11 values in 32 rows) routes: 11 groups are more than 1/4 of 32 (they were not more than
  // 3/4). s (7 values) does not.
  const std::vector<Case> cases = {{.keys = {u}, .calls = calls, .routed = 9},
                                   {.keys = {v}, .calls = calls, .routed = 9},
                                   {.keys = {str}, .calls = calls, .routed = 0},
                                   {.keys = {u, k}, .calls = calls, .routed = 9},
                                   {.keys = {k}, .calls = calls, .routed = 0},
                                   {.keys = {d}, .calls = calls, .routed = 0},
                                   {.keys = {d, u}, .calls = calls, .routed = 9},
                                   {.keys = {str, u}, .calls = calls, .routed = 9},
                                   {.keys = {u}, .calls = with_double_sum, .routed = 0},
                                   {.keys = {u}, .calls = with_wide_decimal, .routed = 0},
                                   {.keys = {u}, .calls = with_narrow_decimal, .routed = 9},
                                   {.keys = {k}, .calls = calls, .routed = 0, .filter = selective},
                                   {.keys = {u}, .calls = calls, .routed = 0, .filter = selective}};
  for (const Case& c : cases) {
    ExecContext ctx{.pool = arrow::default_memory_pool(), .batch_size = 32};
    std::unique_ptr<Operator> source = std::make_unique<TableScanOperator>(
        RoutedTable(false), std::vector<int>{0, 1, 2, 3, 4, 5, 6});
    if (!c.filter.empty()) {
      source = std::make_unique<FilterOperator>(std::move(source), c.filter);
    }
    GroupAggregateOperator serial(std::move(source), c.keys, c.calls);
    const auto expected = Drain(serial, ctx);
    ASSERT_TRUE(expected.ok()) << expected.status().ToString();
    ProfileNode one_profile;
    const auto one = run(RoutedTable(true), c.keys, c.calls, nullptr, &one_profile, c.filter);
    ProfileNode four_profile;
    const auto four = run(RoutedTable(true), c.keys, c.calls, pool.get(), &four_profile, c.filter);
    ASSERT_TRUE(one.ok()) << one.status().ToString();
    ASSERT_TRUE(four.ok()) << four.status().ToString();
    EXPECT_TRUE(SameRows(**four, **one)) << c.keys.size() << " keys";
    EXPECT_TRUE(SameRows(*SortedRows(*one), *SortedRows(*expected)))
        << c.keys.size() << " keys, " << c.calls.size() << " calls\n"
        << (*one)->ToString() << "\n"
        << (*expected)->ToString();
    EXPECT_EQ(raw_parts(one_profile), c.routed) << c.keys.size() << " keys";
    EXPECT_EQ(raw_parts(four_profile), c.routed) << c.keys.size() << " keys";
  }
}

// Routed rows go to the partition that Partition() gives their keys' group, DOUBLE keys
// normalized (-0.0 with 0.0, every NaN together).
// A part decides after 64Ki rows have reached its table (kRouteDecisionRows), not after a first
// batch that a filter left small: in batches of 128Ki rows of which a filter keeps 1 in 16 (8192
// per batch), a key distinct within each batch's kept rows but repeating every 8192 of them (1/8
// of 64Ki) does not route, though the first batch alone would have; a key with 40000 values does.
// One part of 1120000 rows.
TEST_F(PartOperatorsTest, RoutingDecidesAfterSixtyFourKiRowsReachTheTable) {
  constexpr int64_t kTableRows = int64_t{16} * 70000;
  const auto raw_parts_of = [&](int64_t values) {
    const auto schema =
        arrow::schema({arrow::field("k", arrow::int64()), arrow::field("m", arrow::int64())});
    std::vector<std::optional<int64_t>> k;
    std::vector<std::optional<int64_t>> m;
    for (int64_t r = 0; r < kTableRows; ++r) {
      k.emplace_back((r / 16) % values);
      m.emplace_back(r % 16);
    }
    const auto table =
        std::make_shared<MemoryTable>(schema,
                                      arrow::RecordBatchVector{arrow::RecordBatch::Make(
                                          schema, kTableRows, {Int64s(k), Int64s(m)})},
                                      /*split=*/true);
    const auto scan = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1}});
    const auto kept =
        Node(plan::FilterNode{.input = scan,
                              .predicates = {testing::Compare(Column(1, "m", LogicalType::kBigInt),
                                                              plan::CompareOp::kEq, BigInt(0))}});
    const auto plan =
        PlanOf(Node(plan::GroupAggregateNode{.input = kept,
                                             .keys = {Column(0, "k", LogicalType::kBigInt)},
                                             .aggregates = {{.kind = plan::AggKind::kCountStar,
                                                             .arg = {},
                                                             .type = LogicalType::kBigInt}}}),
               2);
    ProfileNode profile;
    auto op = BuildPhysicalPlan(plan, &profile);
    EXPECT_TRUE(op.ok()) << op.status().ToString();
    ExecContext ctx{.pool = arrow::default_memory_pool(), .batch_size = int64_t{128} * 1024};
    const auto result = Drain(**op, ctx);
    EXPECT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_EQ((*result)->num_rows(), values);
    for (const ProfileMetric& metric : profile.metrics()) {
      if (metric.name == "raw_parts") {
        return metric.value;
      }
    }
    return int64_t{0};
  };
  EXPECT_EQ(raw_parts_of(8192), 0);   // 8192 groups in 65536 kept rows: 1/8
  EXPECT_EQ(raw_parts_of(40000), 1);  // 40000 groups in 65536 kept rows: more than 1/4
}

TEST_F(PartOperatorsTest, RoutedRowsFollowTheirGroupsPartition) {
  const auto table = RoutedTable(true);
  const std::vector<plan::BoundColumn> keys = {Column(2, "d", LogicalType::kDouble),
                                               Column(1, "k", LogicalType::kBigInt)};
  auto reader = table->ScanPart(0, {0, 1, 2, 3, 4}, 1024);
  ASSERT_TRUE(reader.ok());
  std::shared_ptr<arrow::RecordBatch> rows;
  ASSERT_TRUE((*reader)->ReadNext(&rows).ok());
  auto grouped = GroupTable::Make(keys, {}, 5, arrow::default_memory_pool(), nullptr);
  ASSERT_TRUE(grouped.ok());
  ASSERT_TRUE((*grouped)->Consume(*rows).ok());
  ASSERT_TRUE((*grouped)->Partition().ok());
  const auto routed = (*grouped)->RouteRows(*rows);
  ASSERT_TRUE(routed.ok()) << routed.status().ToString();
  ASSERT_EQ(routed->size(), GroupTable::kPartitions);
  int64_t total = 0;
  std::shared_ptr<arrow::RecordBatch> empty;
  std::size_t empty_count = 0;
  for (std::size_t p = 0; p < GroupTable::kPartitions; ++p) {
    const auto& part_rows = (*routed)[p];
    ASSERT_NE(part_rows, nullptr);
    total += part_rows->num_rows();
    // Every routed row's group is one of the groups Partition() put in partition p.
    auto check = GroupTable::Make(keys, {}, 5, arrow::default_memory_pool(), nullptr);
    ASSERT_TRUE(check.ok());
    if (part_rows->num_rows() == 0) {
      if (!empty) {
        empty = part_rows;
      }
      EXPECT_EQ(part_rows, empty) << p;
      ++empty_count;
      continue;
    }
    ASSERT_TRUE((*check)->Consume(*part_rows).ok());
    EXPECT_EQ((*check)->num_groups(), (*grouped)->partition_groups(p).size()) << p;
  }
  EXPECT_GT(empty_count, 1U);
  EXPECT_EQ(total, rows->num_rows());
}

// ---- late materialization of top-N (docs/adr/0016-late-materialization.md) ----

// 16 parts of 25 rows (every sixth part empty): k (BIGINT, ties: r % 13, NULL every 11th), s
// (VARCHAR, NULL every 7th), d (DOUBLE), day (DATE), v (BIGINT, r).
std::shared_ptr<MemoryTable> WideTable(bool split) {
  const auto schema =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("s", arrow::binary()),
                     arrow::field("d", arrow::float64()), arrow::field("day", arrow::date32()),
                     arrow::field("v", arrow::int64())});
  arrow::RecordBatchVector batches;
  for (int64_t part = 0; part < 16; ++part) {
    std::vector<std::optional<int64_t>> k;
    std::vector<std::optional<std::string>> str;
    arrow::DoubleBuilder d;
    arrow::Date32Builder day;
    std::vector<std::optional<int64_t>> v;
    const int64_t rows = part % 6 == 5 ? 0 : 25;
    for (int64_t i = 0; i < rows; ++i) {
      const int64_t r = (part * 25) + i;
      k.push_back(r % 11 == 0 ? std::nullopt : std::optional<int64_t>(r % 13));
      str.push_back(r % 7 == 0 ? std::nullopt
                               : std::optional<std::string>("s" + std::to_string(r)));
      EXPECT_TRUE(d.Append(static_cast<double>(r) / 4).ok());
      EXPECT_TRUE(day.Append(static_cast<int32_t>(r % 100)).ok());
      v.emplace_back(r);
    }
    batches.push_back(
        arrow::RecordBatch::Make(schema, rows,
                                 {Int64s(k), testing::Strings(str), d.Finish().ValueOrDie(),
                                  day.Finish().ValueOrDie(), Int64s(v)}));
  }
  if (!split) {
    auto combined = arrow::Table::FromRecordBatches(schema, batches).ValueOrDie();
    auto one = combined->CombineChunksToBatch().ValueOrDie();
    return std::make_shared<MemoryTable>(schema, arrow::RecordBatchVector{one}, false);
  }
  return std::make_shared<MemoryTable>(schema, std::move(batches), true);
}

TEST_F(PartOperatorsTest, TraceExplainsTheLateScanBoundaryAndLocalLimit) {
  const auto scan =
      Node(plan::ScanNode{.table = WideTable(true), .table_name = "t", .fields = {0, 1, 2, 3, 4}});
  const auto sort = Node(
      plan::SortNode{.input = scan, .keys = {{.column = Column(0, "k", LogicalType::kBigInt)}}});
  const auto inspect = [&](bool ordered, int64_t limit, int64_t offset, std::string_view expected) {
    ProfileNode trace(true);
    const auto plan = PlanOf(
        Node(plan::LimitNode{.input = ordered ? sort : scan, .limit = limit, .offset = offset}), 5);
    const auto op = BuildPhysicalPlan(plan, &trace);
    ASSERT_TRUE(op.ok()) << op.status();
    const auto& events = trace.choices()->decisions;
    const auto gate = std::ranges::find(events, expected, &OperatorDecision::reason);
    ASSERT_NE(gate, events.end()) << expected;
    if (!ordered) {
      EXPECT_EQ(gate->rule, "partition_limit");
      return;
    }
    EXPECT_EQ(gate->rule, "late_gate");
    EXPECT_EQ(gate->outcome == plan::TraceOutcome::kApplied, expected == "narrow_scan");
    const auto fact = [&](std::string_view name, int64_t value) {
      EXPECT_TRUE(std::ranges::any_of(gate->evidence, [&](const auto& entry) {
        return entry.key == name && entry.value == value;
      })) << name;
    };
    fact("parts", 16);
    fact("max_parts", 8);
    fact("row_cap", 65536);
    fact("over_cap", limit + offset > 65536);
    fact("over_share", limit + offset > 8);
    EXPECT_TRUE(std::ranges::none_of(
        gate->evidence, [](const auto& entry) { return entry.key == "bounded_keep"; }));
    fact("late_columns", 4);
  };
  inspect(true, 7, 0, "narrow_scan");
  inspect(true, 7, 1, "narrow_scan");
  inspect(true, 7, 2, "part_share");
  inspect(true, 100000, 1, "row_cap");
  inspect(false, 7, 2, "local_cap");
}

// A narrow scan of a part reads only the early columns: a late column is a NullArray of the
// batch's length, the row-id column carries RowId(ordinal, position in the part), across batches;
// a row-id column that is not late, or no part, is invalid.
TEST_F(PartOperatorsTest, NarrowScanCarriesRowIds) {
  const auto table = WideTable(true);
  const std::vector<int> fields = {0, 1, 2, 3, 4};
  TableScanOperator narrow(
      table, fields, 2,
      LateScan{.late = {false, true, true, false, true}, .row_id = 1, .ordinal = 7});
  TableScanOperator plain(table, fields, 2);
  ExecContext ctx{.pool = arrow::default_memory_pool(), .batch_size = 3};
  const auto narrowed = Drain(narrow, ctx);
  const auto full = Drain(plain, ctx);
  ASSERT_TRUE(narrowed.ok()) << narrowed.status().ToString();
  ASSERT_TRUE(full.ok());
  ASSERT_EQ((*narrowed)->num_rows(), 25);
  EXPECT_EQ((*narrowed)->schema()->field(1)->type()->id(), arrow::Type::INT64);
  EXPECT_EQ((*narrowed)->schema()->field(2)->type()->id(), arrow::Type::NA);
  EXPECT_EQ((*narrowed)->schema()->field(4)->type()->id(), arrow::Type::NA);
  EXPECT_TRUE((*narrowed)->column(0)->Equals(*(*full)->column(0)));
  EXPECT_TRUE((*narrowed)->column(3)->Equals(*(*full)->column(3)));
  std::vector<std::optional<int64_t>> ids;
  ids.reserve(25);
  for (int64_t r = 0; r < 25; ++r) {
    ids.emplace_back(RowId(7, r));
  }
  EXPECT_EQ(Int64Column(**narrowed, 1), ids);
  EXPECT_EQ((*narrowed)->column(2)->null_count(), 25);

  TableScanOperator early_id(table, fields, 2,
                             LateScan{.late = {false, true, true, false, true}, .row_id = 0});
  EXPECT_TRUE(early_id.Open(ctx).IsInvalid());
  TableScanOperator whole(table, fields, std::nullopt,
                          LateScan{.late = {false, true, true, false, true}, .row_id = 1});
  EXPECT_TRUE(whole.Open(ctx).IsInvalid());
}

// A late top-N needs its late columns: without them, with a row-id slot out of range or not
// BIGINT, Open is invalid.
TEST_F(PartOperatorsTest, LateTopNChecksItsColumns) {
  const auto table = WideTable(true);
  const std::vector<int> fields = {0, 1, 2, 3, 4};
  const auto schema = TableScanOperator(table, fields).output_schema();
  const auto narrow_schema =
      TableScanOperator(table, fields, 0,
                        LateScan{.late = {false, true, true, true, true}, .row_id = 1})
          .output_schema();
  const PartPipeline pipeline =
      [table, columns = fields](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
    return std::make_unique<TableScanOperator>(table, columns, part);
  };
  const LateColumns good{
      .table = table,
      .slots = {1, 2, 3, 4},
      .fields = {1, 2, 3, 4},
      .row_id = 1,
      .parts = std::make_shared<const std::vector<int64_t>>(std::vector<int64_t>{0, 1, 2}),
      .narrow_schema = narrow_schema};
  std::vector<LateColumns> bad(4, good);
  bad[0].slots.clear();
  bad[0].fields.clear();
  bad[1].row_id = 9;
  bad[2].row_id = 2;  // DOUBLE in the table's schema: not a row-id column
  bad[2].narrow_schema = schema;
  bad[3].parts = nullptr;
  ExecContext ctx{.pool = arrow::default_memory_pool(), .batch_size = 3};
  for (std::size_t i = 0; i < bad.size(); ++i) {
    PartTopNOperator op(pipeline, 3, schema, {{.column = Column(0, "k", LogicalType::kBigInt)}}, 2,
                        0, bad[i]);
    EXPECT_TRUE(op.Open(ctx).IsInvalid()) << i;
  }
  PartTopNOperator ok(pipeline, 3, schema, {{.column = Column(0, "k", LogicalType::kBigInt)}}, 2, 0,
                      good);
  EXPECT_TRUE(ok.Open(ctx).ok());
  EXPECT_TRUE(ok.Close().ok());
}

// A top-N whose other columns are fetched late gives the rows of the plain top-N (one part, so no
// late materialization), byte for byte, on any number of threads: every column type with NULLs,
// ties on the key, a filter, a computed key, windows inside, across and past the rows, and no
// row at all. Failures of a part or of the late fetch pass through.
TEST_F(PartOperatorsTest, TopNFetchesLateColumns) {
  const auto pool = Pool();
  const auto k = Column(0, "k", LogicalType::kBigInt);
  const auto v = Column(4, "v", LogicalType::kBigInt);
  const auto shapes = [&](const std::shared_ptr<MemoryTable>& table) {
    const auto scan =
        Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0, 1, 2, 3, 4}});
    const auto filter = Node(plan::FilterNode{
        .input = scan, .predicates = {testing::Compare(v, plan::CompareOp::kGe, BigInt(120))}});
    const auto none = Node(plan::FilterNode{
        .input = scan, .predicates = {testing::Compare(v, plan::CompareOp::kLt, BigInt(0))}});
    const auto compute = Node(plan::ComputeNode{
        .input = scan,
        .exprs = {std::make_shared<const plan::Expr>(plan::Expr{
            .node = plan::ColumnExpr{.index = 4}, .type = LogicalType::kBigInt, .name = "v2"})}});
    return std::vector<std::pair<plan::LogicalNodePtr, std::vector<plan::SortKey>>>{
        {scan, {{.column = k, .descending = false, .nulls_first = false}}},
        {scan, {{.column = k, .descending = true, .nulls_first = true}}},
        {filter, {{.column = k, .descending = true, .nulls_first = false}}},
        {none, {{.column = k}}},
        {compute, {{.column = Column(5, "v2", LogicalType::kBigInt), .descending = true}}}};
  };
  const auto wide = shapes(WideTable(true));
  const auto one = shapes(WideTable(false));
  int late_plans = 0;  // the rule applies when limit + offset <= half of the parts read
  for (std::size_t shape = 0; shape < wide.size(); ++shape) {
    for (const auto& [limit, offset] :
         std::vector<std::pair<int64_t, int64_t>>{{1, 0}, {3, 0}, {4, 2}, {6, 2}, {2, 7}}) {
      const auto top = [&](const auto& input) {
        const std::size_t width =
            input.first == wide[4].first || input.first == one[4].first ? 6 : 5;
        return PlanOf(Node(plan::LimitNode{
                          .input = Node(plan::SortNode{.input = input.first, .keys = input.second}),
                          .limit = limit,
                          .offset = offset}),
                      width);
      };
      const auto expected = Run(top(one[shape]), nullptr);
      ASSERT_TRUE(expected.ok()) << expected.status().ToString();
      ProfileNode root;
      auto late = BuildPhysicalPlan(top(wide[shape]), &root);
      ASSERT_TRUE(late.ok()) << late.status().ToString();
      late_plans += root.detail().contains(" late=") ? 1 : 0;
      for (arrow::internal::Executor* executor :
           {static_cast<arrow::internal::Executor*>(nullptr),
            static_cast<arrow::internal::Executor*>(pool.get())}) {
        const auto result = Run(top(wide[shape]), executor);
        ASSERT_TRUE(result.ok()) << result.status().ToString();
        EXPECT_TRUE(SameRows(**result, **expected))
            << "shape " << shape << " limit " << limit << " offset " << offset << "\n"
            << (*result)->ToString() << "\n"
            << (*expected)->ToString();
      }
    }
  }
  EXPECT_GE(late_plans, 15) << "of 25 plans";
  const auto top_of = [&](const std::shared_ptr<MemoryTable>& table) {
    return PlanOf(
        Node(plan::LimitNode{.input = Node(plan::SortNode{.input = shapes(table)[0].first,
                                                          .keys = shapes(table)[0].second}),
                             .limit = 2,
                             .offset = 0}),
        5);
  };
  // Both the narrow part scans and their late column fetches share this run's context. A second
  // run of the same table must get another context, including on the existing parallel executor.
  const auto observed = WideTable(true);
  observed->set_track_scan_contexts(true);
  std::shared_ptr<plan::ScanContext> previous;
  for (arrow::internal::Executor* executor :
       {static_cast<arrow::internal::Executor*>(nullptr),
        static_cast<arrow::internal::Executor*>(pool.get())}) {
    for (int repeat = 0; repeat < 2; ++repeat) {
      observed->ClearScanCalls();
      ASSERT_TRUE(Run(top_of(observed), executor).ok());
      const auto calls = observed->scan_calls();
      ASSERT_FALSE(calls.empty());
      const auto current = calls.front().context;
      ASSERT_NE(current, nullptr);
      EXPECT_NE(current, previous);
      bool saw_early = false;
      bool saw_late = false;
      for (const auto& call : calls) {
        EXPECT_EQ(call.context, current);
        saw_early = saw_early || call.fields == std::vector<int>{0};
        saw_late = saw_late || call.fields == std::vector<int>{1};
      }
      EXPECT_TRUE(saw_early);
      EXPECT_TRUE(saw_late);
      previous = current;
    }
  }
  for (arrow::internal::Executor* executor :
       {static_cast<arrow::internal::Executor*>(nullptr),
        static_cast<arrow::internal::Executor*>(pool.get())}) {
    const auto broken_part = WideTable(true);
    broken_part->FailPart(3);
    EXPECT_TRUE(Run(top_of(broken_part), executor).status().IsIOError());
    const auto broken_fetch = WideTable(true);
    broken_fetch->FailField(1);  // a late column: read by the fetch only
    const auto fetched = Run(top_of(broken_fetch), executor);
    EXPECT_TRUE(fetched.status().IsIOError()) << fetched.status().ToString();
    EXPECT_NE(fetched.status().message().find("field 1"), std::string::npos);
  }
}

// ---- skipping parts by their statistics ----

// A Filter on the scan skips the parts whose statistics rule every row out: with exact statistics
// of a sorted, contiguous column (x = 0..139 in parts of 7), exactly the parts holding a matching
// row are read. The results equal a read of every part (statistics off), on any number of
// threads.
TEST_F(PartOperatorsTest, FiltersSkipPartsByTheirStatistics) {
  const auto pool = Pool();
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto matches = [](const plan::Predicate& predicate, int64_t v) {
    const auto c = static_cast<int64_t>(std::get<Int128>(predicate.constant.value));
    if (predicate.kind == plan::Predicate::Kind::kIn) {
      return std::ranges::any_of(predicate.values, [&](const plan::Constant& value) {
        return static_cast<int64_t>(std::get<Int128>(value.value)) == v;
      });
    }
    switch (predicate.op) {
      case plan::CompareOp::kEq:
        return v == c;
      case plan::CompareOp::kNe:
        return v != c;
      case plan::CompareOp::kLt:
        return v < c;
      case plan::CompareOp::kLe:
        return v <= c;
      case plan::CompareOp::kGt:
        return v > c;
      case plan::CompareOp::kGe:
        return v >= c;
    }
    return false;
  };
  std::vector<plan::Predicate> predicates;
  for (const plan::CompareOp op :
       {plan::CompareOp::kEq, plan::CompareOp::kNe, plan::CompareOp::kLt, plan::CompareOp::kLe,
        plan::CompareOp::kGt, plan::CompareOp::kGe}) {
    for (const int64_t c : {-1, 0, 6, 7, 69, 139, 140}) {
      predicates.push_back(testing::Compare(x, op, BigInt(c)));
    }
  }
  plan::Predicate in{.kind = plan::Predicate::Kind::kIn, .column = x};
  in.values = {BigInt(3), BigInt(50), BigInt(500)};
  predicates.push_back(in);
  plan::Predicate outside{.kind = plan::Predicate::Kind::kIn, .column = x};
  outside.values = {BigInt(-5), BigInt(1000)};
  predicates.push_back(outside);
  for (const plan::Predicate& predicate : predicates) {
    const auto plan_over = [&](const std::shared_ptr<MemoryTable>& table) {
      const auto filter = Node(plan::FilterNode{.input = Scan(table), .predicates = {predicate}});
      return PlanOf(Node(plan::ProjectNode{.input = filter, .columns = {x}}), 1);
    };
    std::vector<int64_t> expected;
    for (int64_t part = 0; part < kParts; ++part) {
      for (int64_t v = part * kRows; v < (part + 1) * kRows; ++v) {
        if (matches(predicate, v)) {
          expected.push_back(part);
          break;
        }
      }
    }
    const auto unpruned_table = Table();
    unpruned_table->set_stats(false);
    const auto unpruned = Run(plan_over(unpruned_table), nullptr);
    ASSERT_TRUE(unpruned.ok());
    EXPECT_EQ(unpruned_table->scanned_parts().size(), static_cast<std::size_t>(kParts));
    for (arrow::internal::Executor* executor :
         {static_cast<arrow::internal::Executor*>(nullptr),
          static_cast<arrow::internal::Executor*>(pool.get())}) {
      const auto table = Table();
      const auto result = Run(plan_over(table), executor);
      ASSERT_TRUE(result.ok()) << result.status().ToString();
      EXPECT_TRUE(SameRows(**result, **unpruned));
      EXPECT_EQ(table->scanned_parts(), expected) << "op " << static_cast<int>(predicate.op)
                                                  << " kind " << static_cast<int>(predicate.kind);
    }
  }
}

// Parts where the column is NULL on every row match no comparison, IN or IS NOT NULL; a folded
// FALSE matches no part (a global aggregate over no part still gives its one row).
// A DECIMAL column's statistics skip parts the same way an integer column's do, and the comparison
// is on the UNSCALED values both sides carry (ADR 0021's part-statistics item). KeptParts is called
// directly: what is in question is which parts survive a predicate, and a pipeline would only add
// noise to that.
//
// The fixture is one part per decade of the value: part k holds 10.00*k .. 10.00*k + 9.00, so a
// predicate's window maps onto whole parts and the expected set is arithmetic rather than a guess.
TEST_F(PartOperatorsTest, KeptPartsSkipsByADecimalsStatistics) {
  const LogicalType money = LogicalType::Decimal(15, 2);
  const auto schema = arrow::schema({arrow::field("p", plan::ToArrow(money))});
  arrow::RecordBatchVector batches;
  for (int part = 0; part < 4; ++part) {
    std::vector<std::optional<std::string>> unscaled;
    unscaled.reserve(10);
    for (int i = 0; i < 10; ++i) {
      unscaled.emplace_back(std::to_string(((part * 10) + i) * 100));  // (10k + i).00
    }
    batches.push_back(arrow::RecordBatch::Make(schema, 10, {testing::Decimals(money, unscaled)}));
  }
  const auto table = std::make_shared<MemoryTable>(schema, std::move(batches), /*split=*/true);
  ASSERT_EQ(table->num_parts(), 4);
  const auto p = Column(0, "p", money);
  const std::vector<int> fields = {0};
  const auto decimal = [&](std::int64_t value) {
    return plan::Constant{.type = money, .value = Int128{value}};
  };
  const auto kept = [&](const plan::Predicate& predicate) {
    return KeptParts(*table, fields, {predicate});
  };

  // 25.00 lies in part 2 (20.00..29.00), so = keeps only it and the inequalities split there.
  EXPECT_EQ(kept(testing::Compare(p, plan::CompareOp::kEq, decimal(2500))),
            (std::vector<int64_t>{2}));
  EXPECT_EQ(kept(testing::Compare(p, plan::CompareOp::kLt, decimal(2500))),
            (std::vector<int64_t>{0, 1, 2}));
  EXPECT_EQ(kept(testing::Compare(p, plan::CompareOp::kGt, decimal(2500))),
            (std::vector<int64_t>{2, 3}));
  // Outside every part's window, in both directions.
  EXPECT_EQ(kept(testing::Compare(p, plan::CompareOp::kGt, decimal(100000))),
            (std::vector<int64_t>{}));
  EXPECT_EQ(kept(testing::Compare(p, plan::CompareOp::kLt, decimal(-1))), (std::vector<int64_t>{}));
  plan::Predicate in{.kind = plan::Predicate::Kind::kIn, .column = p};
  in.values = {decimal(500), decimal(3100)};  // 5.00 in part 0 and 31.00 in part 3
  EXPECT_EQ(kept(in), (std::vector<int64_t>{0, 3}));

  // A constant of another scale skips NOTHING, because an unscaled value means nothing without
  // one: 2500 is 25.00 here and 2.500 at scale 3, and the statistics are this column's. The binder
  // folds a constant to the column's type, so this is a guard rather than a shape a plan produces
  // -- and the one thing that would be silently wrong if the scale were not checked.
  EXPECT_EQ(kept(testing::Compare(
                p, plan::CompareOp::kEq,
                plan::Constant{.type = LogicalType::Decimal(15, 3), .value = Int128{2500}})),
            (std::vector<int64_t>{0, 1, 2, 3}));
}

// And a top-N over a DECIMAL key prunes by its bound, which needs SortBuffer::ThresholdKey to have
// a value for a decimal key at all -- it had none before this item, so PartMayBeat was never asked
// (ADR 0021's part-statistics item). Part 0 holds the four smallest values, so `LIMIT 4` is
// satisfied by it and the three parts after it are each ruled out.
TEST_F(PartOperatorsTest, ATopNOnADecimalKeySkipsPartsItsBoundRulesOut) {
  const LogicalType money = LogicalType::Decimal(15, 2);
  const auto schema = arrow::schema({arrow::field("p", plan::ToArrow(money))});
  arrow::RecordBatchVector batches;
  for (int part = 0; part < 4; ++part) {
    std::vector<std::optional<std::string>> unscaled;
    unscaled.reserve(10);
    for (int i = 0; i < 10; ++i) {
      unscaled.emplace_back(std::to_string(((part * 10) + i) * 100));
    }
    batches.push_back(arrow::RecordBatch::Make(schema, 10, {testing::Decimals(money, unscaled)}));
  }
  const auto table = std::make_shared<MemoryTable>(schema, std::move(batches), /*split=*/true);
  const auto p = Column(0, "p", money);
  const auto sort = Node(plan::SortNode{
      .input = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0}}),
      .keys = {{.column = p, .descending = false, .nulls_first = false}}});
  plan::LogicalPlan plan{.root = Node(plan::LimitNode{.input = sort, .limit = 4, .offset = 0}),
                         .output = {}};
  plan.output.push_back({.name = "p", .type = money});

  ProfileNode profile;
  auto op = BuildPhysicalPlan(plan, &profile);
  ASSERT_TRUE(op.ok()) << op.status().ToString();
  ExecContext ctx{.pool = arrow::default_memory_pool(), .batch_size = 3, .threads = 1};
  const auto rows = Drain(**op, ctx);
  ASSERT_TRUE(rows.ok()) << rows.status().ToString();
  EXPECT_EQ((*rows)->num_rows(), 4);
  // Only part 0 is read: the three after it are never scanned, let alone decoded.
  std::vector<int64_t> seen = table->scanned_parts();
  const auto repeated = std::ranges::unique(seen);
  seen.erase(repeated.begin(), repeated.end());
  EXPECT_EQ(seen, (std::vector<int64_t>{0}));
  std::int64_t pruned = 0;
  for (const ProfileMetric& metric : profile.metrics()) {
    if (metric.name == "pruned") {
      pruned = metric.value;
    }
  }
  EXPECT_EQ(pruned, 3) << "a decimal key's bound ruled out no part";
}

TEST_F(PartOperatorsTest, NullPartsAndFalseSkipEverything) {
  const auto schema = arrow::schema({arrow::field("z", arrow::int64())});
  arrow::RecordBatchVector batches = {
      arrow::RecordBatch::Make(schema, 3, {Int64s({1, 2, 3})}),
      arrow::RecordBatch::Make(schema, 3, {Int64s({std::nullopt, std::nullopt, std::nullopt})}),
      arrow::RecordBatch::Make(schema, 2, {Int64s({5, std::nullopt})})};
  const auto z = Column(0, "z", LogicalType::kBigInt);
  const auto count = [&](const std::shared_ptr<MemoryTable>& table,
                         std::vector<plan::Predicate> predicates) {
    const auto scan = Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {0}});
    const auto filter = Node(plan::FilterNode{.input = scan, .predicates = std::move(predicates)});
    return Run(PlanOf(Node(plan::AggregateNode{.input = filter,
                                               .aggregates = {{.kind = plan::AggKind::kCountStar,
                                                               .arg = {},
                                                               .type = LogicalType::kBigInt}}}),
                      1),
               nullptr);
  };
  plan::Predicate not_null{.kind = plan::Predicate::Kind::kIsNotNull, .column = z};
  for (const auto& [predicates, rows, parts] :
       std::vector<std::tuple<std::vector<plan::Predicate>, int64_t, std::vector<int64_t>>>{
           {{testing::Compare(z, plan::CompareOp::kGe, BigInt(0))}, 4, {0, 2}},
           {{not_null}, 4, {0, 2}},
           {{testing::Compare(z, plan::CompareOp::kEq, BigInt(5))}, 1, {2}},
           {{plan::Predicate{.kind = plan::Predicate::Kind::kFalse}}, 0, {}}}) {
    const auto table = std::make_shared<MemoryTable>(schema, batches, /*split=*/true);
    const auto result = count(table, predicates);
    ASSERT_TRUE(result.ok()) << result.status().ToString();
    EXPECT_EQ(Int64Column(**result), (std::vector<std::optional<int64_t>>{rows}));
    EXPECT_EQ(table->scanned_parts(), parts);
  }
}

// A predicate's column is a column of the scan's output, mapped to its table field through the
// scan's fields: with the scan reading fields {2, 0} (y, x), a filter on column 1 (x) skips by x's
// statistics, and a filter on column 0 (y) by y's. A Filter above a Compute is not used.
TEST_F(PartOperatorsTest, SkippingMapsScanColumnsToTableFields) {
  const auto count = [&](const std::shared_ptr<MemoryTable>& table,
                         const plan::LogicalNodePtr& filtered) {
    auto result =
        Run(PlanOf(Node(plan::AggregateNode{.input = filtered,
                                            .aggregates = {{.kind = plan::AggKind::kCountStar,
                                                            .arg = {},
                                                            .type = LogicalType::kBigInt}}}),
                   1),
            nullptr);
    EXPECT_TRUE(result.ok()) << result.status().ToString();
    return std::pair(Int64Column(**result).at(0).value_or(-1), table->scanned_parts());
  };
  const auto scan_of = [&](const std::shared_ptr<MemoryTable>& table) {
    return Node(plan::ScanNode{.table = table, .table_name = "t", .fields = {2, 0}});
  };
  {
    const auto table = Table();  // x in part p is 7p .. 7p + 6
    const auto filter =
        Node(plan::FilterNode{.input = scan_of(table),
                              .predicates = {testing::Compare(Column(1, "x", LogicalType::kBigInt),
                                                              plan::CompareOp::kLt, BigInt(14))}});
    const auto [rows, parts] = count(table, filter);
    EXPECT_EQ(rows, 14);
    EXPECT_EQ(parts, (std::vector<int64_t>{0, 1}));
  }
  {
    const auto table = Table();  // y = x, NULL every fifth row
    const auto filter =
        Node(plan::FilterNode{.input = scan_of(table),
                              .predicates = {testing::Compare(Column(0, "y", LogicalType::kBigInt),
                                                              plan::CompareOp::kGe, BigInt(133))}});
    const auto [rows, parts] = count(table, filter);
    EXPECT_EQ(rows, 6);  // 133 .. 139 without 135
    EXPECT_EQ(parts, (std::vector<int64_t>{19}));
  }
  {
    const auto table = Table();
    const auto compute = Node(plan::ComputeNode{
        .input = scan_of(table),
        .exprs = {std::make_shared<const plan::Expr>(
            plan::Expr{.node = plan::ColumnExpr{.index = 1}, .type = LogicalType::kBigInt})}});
    const auto filter =
        Node(plan::FilterNode{.input = compute,
                              .predicates = {testing::Compare(Column(2, "x2", LogicalType::kBigInt),
                                                              plan::CompareOp::kLt, BigInt(14))}});
    const auto [rows, parts] = count(table, filter);
    EXPECT_EQ(rows, 14);
    EXPECT_EQ(parts.size(), static_cast<std::size_t>(kParts)) << "a Filter above a Compute";
  }
}

// Every part sink calls its parts-done callback once per run, on the calling thread, once it has
// every part's result (every part was read): before it emits anything but a part union's
// batches, which come first, and never for a run that fails.
TEST_F(PartOperatorsTest, PartSinksCallPartsDoneOnceTheirPartsAreIn) {
  const auto pool = Pool();
  const auto x = Column(0, "x", LogicalType::kBigInt);
  const auto y = Column(2, "y", LogicalType::kBigInt);
  const std::vector<plan::AggregateCall> count_star = {
      {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt}};
  const std::vector<plan::AggregateCall> two_level = {
      {.kind = plan::AggKind::kCountDistinct, .arg = y, .type = LogicalType::kBigInt},
      {.kind = plan::AggKind::kCountStar, .arg = {}, .type = LogicalType::kBigInt}};
  const auto pipeline_of = [](const std::shared_ptr<MemoryTable>& table) -> PartPipeline {
    return [table](int64_t part) -> arrow::Result<std::unique_ptr<Operator>> {
      return std::make_unique<TableScanOperator>(table, std::vector<int>{0, 1, 2}, part);
    };
  };
  // The sinks over a table's parts, and how many rows each emits.
  const auto sinks = [&](const std::shared_ptr<MemoryTable>& table) {
    const PartPipeline pipeline = pipeline_of(table);
    const auto schema = pipeline(0).ValueOrDie()->output_schema();
    std::vector<std::pair<std::unique_ptr<PartSink>, int64_t>> made;
    made.emplace_back(std::make_unique<PartUnionOperator>(pipeline, kParts, schema, std::nullopt),
                      kParts * kRows);
    made.emplace_back(std::make_unique<PartAggregateOperator>(pipeline, kParts, 3, count_star), 1);
    const GroupAggregateOperator grouped(pipeline(0).ValueOrDie(), {x}, count_star);
    made.emplace_back(std::make_unique<PartGroupAggregateOperator>(
                          pipeline, kParts, 3, std::vector<plan::BoundColumn>{x}, count_star,
                          grouped.output_schema()),
                      kParts * kRows);
    const ScalarAggregateOperator global(pipeline(0).ValueOrDie(), two_level);
    made.emplace_back(std::make_unique<PartTwoLevelAggregateOperator>(
                          pipeline, kParts, 2, 3, std::vector<plan::BoundColumn>{}, two_level,
                          global.output_schema(), /*global=*/true),
                      1);
    made.emplace_back(std::make_unique<PartTopNOperator>(
                          pipeline, kParts, schema,
                          std::vector<plan::SortKey>{{.column = x, .descending = true}}, 5, 0),
                      5);
    return made;
  };
  for (arrow::internal::Executor* executor :
       {static_cast<arrow::internal::Executor*>(nullptr),
        static_cast<arrow::internal::Executor*>(pool.get())}) {
    SCOPED_TRACE(executor == nullptr ? "one thread" : "pool");
    ExecContext ctx{.pool = arrow::default_memory_pool(),
                    .batch_size = 3,
                    .executor = executor,
                    .threads = executor == nullptr ? 1 : kThreads};
    const auto table = Table();
    auto made = sinks(table);
    for (std::size_t i = 0; i < made.size(); ++i) {
      SCOPED_TRACE(i);
      PartSink& sink = *made[i].first;
      int calls = 0;
      std::size_t scanned = 0;  // the parts read when the callback came
      int64_t emitted = -1;     // the rows emitted when it came
      int64_t rows = 0;
      const std::thread::id consumer = std::this_thread::get_id();
      sink.set_parts_done([&] {
        ++calls;
        scanned = table->scanned_parts().size();
        emitted = rows;
        EXPECT_EQ(std::this_thread::get_id(), consumer);
      });
      for (int run = 1; run <= 2; ++run) {
        rows = 0;
        const std::size_t before = table->scanned_parts().size();
        ASSERT_TRUE(sink.Open(ctx).ok());
        while (true) {
          auto batch = sink.Next();
          ASSERT_TRUE(batch.ok()) << batch.status().ToString();
          if (batch->end()) {
            break;
          }
          rows += batch->selected_rows();
        }
        EXPECT_TRUE(sink.Close().ok());
        EXPECT_EQ(rows, made[i].second);
        EXPECT_EQ(calls, run);
        EXPECT_EQ(scanned - before, static_cast<std::size_t>(kParts));
        EXPECT_EQ(emitted, i == 0 ? made[i].second : 0);  // a union has emitted every batch
      }
    }
    // A run that fails: no callback.
    const auto failing = Table();
    failing->FailPart(7);
    for (auto& [sink, expected] : sinks(failing)) {
      int calls = 0;
      sink->set_parts_done([&calls] { ++calls; });
      const auto result = Drain(*sink, ctx);
      EXPECT_TRUE(result.status().IsIOError()) << result.status().ToString();
      EXPECT_EQ(calls, 0);
    }
  }
}

}  // namespace
}  // namespace antb1::exec
