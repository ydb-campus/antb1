// std::bad_alloc in ForEach, the partition lanes, the part scheduler, the join hash table, the
// join build and a GROUP BY's key table
// (docs/adr/0022-joins-and-query-blocks.md): an allocation of the C++ heap that fails anywhere in a
// call gives OutOfMemory, never an exception (ForEach lets one out only when not even its
// OutOfMemory can be made, and only once its tasks ended); it stops the lanes as the serial order
// would, and fails a build for good, with no part counted twice and nothing left in the budget.
//
// The allocation hook. This executable replaces the global operator new and delete, so it is not
// part of the shared antb1_exec_tests binary. On a thread where a FailAllocations is armed,
// operator new lets `skip` allocations through and then throws std::bad_alloc for the next `count`,
// as an exhausted heap would; other threads, and this one when nothing is armed, allocate with
// malloc. A test arms it around one call on the test thread and sweeps `skip` from 0 until the call
// goes through untouched, so that every allocation the call makes fails once. Under
// ThreadSanitizer the executable links without the sanitizer's own operator new
// (src/exec/CMakeLists.txt); the sanitizer still sees every allocation, through malloc and free.

#include <algorithm>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/compute/exec.h>
#include <arrow/util/future.h>
#include <arrow/util/thread_pool.h>
#include <gtest/gtest.h>

#include "antb1/exec/group_aggregate.h"
#include "antb1/exec/join_table.h"
#include "antb1/exec/memory_budget.h"
#include "antb1/exec/operator.h"
#include "antb1/exec/profile.h"
#include "antb1/plan/logical_plan.h"

#include "../group_table.h"
#include "../hash_join.h"
#include "../key_table.h"
#include "../part_operators.h"
#include "../part_scheduler.h"
#include "../partition_lanes.h"
#include "../slice.h"
#include "../window.h"
#include "exec_test_util.h"

namespace antb1::exec {
namespace {

// What a FailAllocations armed: `skip` allocations go through, then `count` fail.
struct AllocationHook {
  std::int64_t skip = 0;
  std::int64_t count = 0;
  std::size_t only_size = 0;                      // zero matches every allocation
  std::int64_t seen = 0;                          // allocations made since it was armed
  std::int64_t failed = 0;                        // and those that failed
  const std::function<void()>* before = nullptr;  // runs, unarmed, before the first failure
};

// The hook armed on this thread, if any.
constinit thread_local AllocationHook* armed_hook = nullptr;

// Whether the allocation operator new is making fails.
bool FailAllocation(std::size_t size) {
  AllocationHook* const hook = armed_hook;
  if (hook == nullptr || (hook->only_size != 0 && hook->only_size != size)) {
    return false;
  }
  ++hook->seen;
  if (hook->skip > 0) {
    --hook->skip;
    return false;
  }
  if (hook->count == 0) {
    return false;
  }
  --hook->count;
  if (hook->failed++ == 0 && hook->before != nullptr) {
    armed_hook = nullptr;  // what it allocates goes through
    (*hook->before)();
    armed_hook = hook;
  }
  return true;
}

void* Allocate(std::size_t size) {
  if (FailAllocation(size)) {
    throw std::bad_alloc();
  }
  void* memory = std::malloc(size == 0 ? 1 : size);
  if (memory == nullptr) {
    throw std::bad_alloc();
  }
  return memory;
}

void* AllocateOrNull(std::size_t size) noexcept {
  try {
    return Allocate(size);
  } catch (...) {
    return nullptr;
  }
}

}  // namespace
}  // namespace antb1::exec

// The replaceable allocation and deallocation functions ([new.delete]) but the aligned ones, which
// keep the library's (or the sanitizer's) own pairs.
// libc++ names the parameters of its declarations of these with reserved identifiers (__sz, __p),
// which no definition outside it may use; libstdc++ leaves them unnamed.
// NOLINTBEGIN(readability-inconsistent-declaration-parameter-name)
void* operator new(std::size_t size) { return antb1::exec::Allocate(size); }
void* operator new[](std::size_t size) { return antb1::exec::Allocate(size); }
void* operator new(std::size_t size, const std::nothrow_t& /*tag*/) noexcept {
  return antb1::exec::AllocateOrNull(size);
}
void* operator new[](std::size_t size, const std::nothrow_t& /*tag*/) noexcept {
  return antb1::exec::AllocateOrNull(size);
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t /*size*/) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t /*size*/) noexcept { std::free(memory); }
void operator delete(void* memory, const std::nothrow_t& /*tag*/) noexcept { std::free(memory); }
void operator delete[](void* memory, const std::nothrow_t& /*tag*/) noexcept { std::free(memory); }
// NOLINTEND(readability-inconsistent-declaration-parameter-name)

namespace antb1::exec {
namespace {

using plan::LogicalType;
using testing::Int64s;
using testing::ThrowingExecutor;

constexpr int kThreads = 4;
constexpr std::size_t kParts = 4;
constexpr int64_t kRows = 6;  // per batch, two batches per part
constexpr int64_t kGiB = int64_t{1024} * 1024 * 1024;
// More than any call here allocates: a sweep that gets there never ends.
constexpr std::int64_t kMaxSkips = 100000;

// Arms the hook of this thread until it goes: `skip` allocations go through, then `count` fail
// with std::bad_alloc (0: none, it only counts), the first of them after `before` (if any) ran.
class FailAllocations {
 public:
  explicit FailAllocations(std::int64_t skip, std::int64_t count = 1,
                           std::function<void()> before = {}, std::size_t only_size = 0)
      : before_(std::move(before)),
        hook_{.skip = skip,
              .count = count,
              .only_size = only_size,
              .seen = 0,
              .failed = 0,
              .before = before_ ? &before_ : nullptr} {
    armed_hook = &hook_;
  }
  FailAllocations(const FailAllocations&) = delete;
  FailAllocations& operator=(const FailAllocations&) = delete;
  FailAllocations(FailAllocations&&) = delete;
  FailAllocations& operator=(FailAllocations&&) = delete;
  ~FailAllocations() { armed_hook = nullptr; }

  // The matching allocations made since it was armed, and those that failed.
  [[nodiscard]] std::int64_t seen() const { return hook_.seen; }
  [[nodiscard]] std::int64_t failed() const { return hook_.failed; }

 private:
  std::function<void()> before_;
  AllocationHook hook_;
};

// Runs every task on `pool`, whose Spawn sees the hook disarmed: Arrow's thread pool allocates
// there in a noexcept function of OpenTelemetry, where std::bad_alloc ends the process. Arrow's
// Submit around it (the task, the future) still meets the hook.
class UnhookedSpawns final : public arrow::internal::Executor {
 public:
  explicit UnhookedSpawns(arrow::internal::Executor* pool) : pool_(pool) {}

  int GetCapacity() override { return pool_->GetCapacity(); }

 protected:
  arrow::Status SpawnReal(arrow::internal::TaskHints hints, arrow::internal::FnOnce<void()> task,
                          arrow::StopToken stop_token, StopCallback&& stop_callback) override {
    AllocationHook* const hook = armed_hook;
    armed_hook = nullptr;
    arrow::Status spawned =
        pool_->Spawn(hints, std::move(task), std::move(stop_token), std::move(stop_callback));
    armed_hook = hook;
    return spawned;
  }

 private:
  arrow::internal::Executor* pool_;
};

// Calls attempt(skip) for skip = 0, 1, ... until an attempt reports that no allocation failed (its
// call made fewer than it let through): every allocation of the call fails once. A call that
// `allocates` fails one in the first attempt (else the hook is not in place); another, none.
template <class Attempt>
void Sweep(const Attempt& attempt, bool allocates = true) {
  for (std::int64_t skip = 0; skip < kMaxSkips; ++skip) {
    if (!attempt(skip)) {
      EXPECT_EQ(skip > 0, allocates) << "allocations failed in " << skip << " attempts";
      return;
    }
  }
  ADD_FAILURE() << "every attempt failed an allocation";
}

// A pool of kThreads threads that have all started: none starts during a test, as starting one
// allocates on the thread that submits.
std::shared_ptr<arrow::internal::ThreadPool> StartedPool() {
  auto made = arrow::internal::ThreadPool::Make(kThreads);
  EXPECT_TRUE(made.ok()) << made.status().ToString();
  std::shared_ptr<arrow::internal::ThreadPool> pool = made.ValueOrDie();
  std::mutex mu;
  std::condition_variable cv;
  int started = 0;
  std::vector<arrow::Future<>> tasks;
  tasks.reserve(kThreads);
  for (int i = 0; i < kThreads; ++i) {
    auto task = pool->Submit([&] {  // each waits for the others: each needs a thread of its own
      std::unique_lock lock(mu);
      ++started;
      cv.notify_all();
      cv.wait(lock, [&] { return started == kThreads; });
    });
    EXPECT_TRUE(task.ok()) << task.status().ToString();
    tasks.push_back(task.ValueOrDie());
  }
  for (const arrow::Future<>& task : tasks) {
    task.Wait();
  }
  return pool;
}

// ---- ForEach ----

// Runs every task on `pool`, except that spawn number `fail_at` (from 0) fails with `failure`:
// `before_fail` runs just before it returns.
class FailingExecutor final : public arrow::internal::Executor {
 public:
  FailingExecutor(arrow::internal::Executor* pool, int fail_at, arrow::Status failure,
                  std::function<void()> before_fail)
      : pool_(pool),
        fail_at_(fail_at),
        failure_(std::move(failure)),
        before_fail_(std::move(before_fail)) {}

  int GetCapacity() override { return pool_->GetCapacity(); }

 protected:
  arrow::Status SpawnReal(arrow::internal::TaskHints hints, arrow::internal::FnOnce<void()> task,
                          arrow::StopToken stop_token, StopCallback&& stop_callback) override {
    if (spawns_++ == fail_at_) {
      arrow::Status failure = failure_;
      before_fail_();
      return failure;
    }
    return pool_->Spawn(hints, std::move(task), std::move(stop_token), std::move(stop_callback));
  }

 private:
  arrow::internal::Executor* pool_;
  int fail_at_;
  arrow::Status failure_;
  std::function<void()> before_fail_;
  int spawns_ = 0;  // Submit is called from one thread
};

// A profile never ends a query: a timer's destructor records its time with AddNoThrow, which drops
// a metric it cannot allocate and counts it, rather than throwing out of a destructor. Once the
// allocations succeed again the node records as before.
TEST(ProfileBadAllocTest, ATimerThatCannotRecordDropsItsMetric) {
  ProfileNode node;
  node.Add("kept", MetricUnit::kCount, 1);
  {
    const FailAllocations fail(/*skip=*/0, /*count=*/1000);
    node.AddNoThrow("added", MetricUnit::kCount, 5);  // a new metric: the vector grows, and fails
    {
      const ProfileTimer timer(&node, "timed");
    }  // its destructor records a new metric too
  }
  EXPECT_EQ(node.lost(), 2);
  std::vector<std::string> names;
  for (const ProfileMetric& metric : node.metrics()) {
    names.push_back(metric.name);
  }
  EXPECT_EQ(names, std::vector<std::string>{"kept"});
  node.AddNoThrow("added", MetricUnit::kCount, 5);
  EXPECT_EQ(node.lost(), 2);
  EXPECT_EQ(node.metrics().size(), 2U);
}

TEST(ProfileBadAllocTest, MetricAndDecisionFailuresHaveSeparateCounts) {
  ProfileNode node(true);
  {
    const FailAllocations fail(/*skip=*/0, /*count=*/1);
    node.AddNoThrow("retry", MetricUnit::kCount, 1);
  }
  EXPECT_EQ(node.lost(), 1);
  EXPECT_EQ(node.choices()->dropped.load(), 0U);
  const auto record = [&] {
    TraceChoice(&node, "runtime", "guard_retry", plan::TraceOutcome::kApplied, "original",
                {{"oom", true}});
  };
  {
    const FailAllocations fail(/*skip=*/0, /*count=*/1);
    record();
  }
  EXPECT_EQ(node.lost(), 1);
  EXPECT_TRUE(node.choices()->decisions.empty());
  EXPECT_EQ(node.choices()->dropped.load(), 1U);
  record();
  EXPECT_EQ(node.choices()->decisions.size(), 1U);
  EXPECT_EQ(node.choices()->dropped.load(), 1U);
}

// A task that cannot be submitted (Submit throws std::bad_alloc), and then no memory for its
// OutOfMemory either: the std::bad_alloc leaves ForEach only once every task submitted has ended,
// as they use its frame and `fn`; the later tasks never run. The tasks start their work only when
// the second std::bad_alloc is thrown, and it takes them a while.
TEST(ForEachBadAllocTest, AnExceptionLeavesOnlyOnceTheTasksHaveEnded) {
  const auto pool = StartedPool();
  constexpr std::size_t kTasks = 8;
  constexpr std::size_t kThrowAt = 6;  // more tasks before it than threads: some wait to start
  constexpr int kSteps = 1'000'000;    // the work of a task
  std::mutex mu;
  std::condition_variable cv;
  bool thrown = false;
  const std::function<void()> throw_again = [&] {
    {
      const std::scoped_lock lock(mu);
      thrown = true;
    }
    cv.notify_all();
  };
  std::optional<FailAllocations> fail;  // armed by the throwing Submit, on this thread
  ThrowingExecutor executor(pool.get(), static_cast<int>(kThrowAt), [&] {
    fail.emplace(/*skip=*/0, /*count=*/1, throw_again);  // the OutOfMemory of the throw fails
  });
  std::vector<std::uint64_t> work(kTasks, 0);  // each task writes only its own
  std::vector<int> ended(kTasks, 0);
  const std::function<arrow::Status(std::size_t)> task = [&](std::size_t i) {
    {
      std::unique_lock lock(mu);
      cv.wait(lock, [&] { return thrown; });
    }
    std::uint64_t value = i + 1;
    for (int step = 0; step < kSteps; ++step) {
      value = (value * 6364136223846793005U) + 1442695040888963407U;
    }
    work[i] = value;
    ended[i] = 1;
    return arrow::Status::OK();
  };
  std::optional<arrow::Status> returned;
  bool threw = false;
  try {
    returned = ForEach(&executor, kTasks, task);
  } catch (const std::bad_alloc&) {
    threw = true;
  }
  const std::int64_t failed = fail.has_value() ? fail->failed() : 0;
  fail.reset();
  EXPECT_TRUE(threw) << (returned.has_value() ? returned->ToString() : "");
  EXPECT_EQ(failed, 1);
  for (std::size_t i = 0; i < kTasks; ++i) {
    EXPECT_EQ(ended[i], i < kThrowAt ? 1 : 0) << i;
    EXPECT_EQ(work[i] != 0, i < kThrowAt) << i;
  }
  EXPECT_EQ(executor.spawns(), static_cast<int>(kThrowAt) + 1);
}

// A Submit that fails with a status, and no memory left: ForEach waits for the tasks before it and
// returns that status, which it moves, so it allocates nothing more and nothing fails.
TEST(ForEachBadAllocTest, AFailedSubmitAllocatesNothingMore) {
  const auto pool = StartedPool();
  constexpr std::size_t kTasks = 8;
  constexpr int kFailAt = 3;
  const arrow::Status refused = arrow::Status::IOError("no task");
  // The first Result<T> made sets up Arrow's constant status of an empty Result, which moving a
  // status out of a Result swaps in: once in a process, and here.
  EXPECT_FALSE(arrow::Result<int>().ok());
  // Arrow's Submit copies the failure into the Result it returns: those allocations go through.
  std::int64_t copy = 0;
  {
    const FailAllocations count(/*skip=*/0, /*count=*/0);
    const arrow::Result<arrow::Future<>> copied(refused);
    copy = count.seen();
  }
  std::optional<FailAllocations> fail;
  FailingExecutor executor(pool.get(), kFailAt, refused, [&] { fail.emplace(copy); });
  std::vector<int> ran(kTasks, 0);  // each task writes only its own
  const std::function<arrow::Status(std::size_t)> task = [&ran](std::size_t i) {
    ran[i] = 1;
    return arrow::Status::OK();
  };
  std::optional<arrow::Status> returned;
  bool threw = false;
  try {
    returned = ForEach(&executor, kTasks, task);
  } catch (const std::bad_alloc&) {
    threw = true;
  }
  const std::int64_t failed = fail.has_value() ? fail->failed() : -1;
  fail.reset();
  ASSERT_FALSE(threw);
  ASSERT_TRUE(returned.has_value());
  EXPECT_EQ(returned->ToString(), refused.ToString());
  EXPECT_EQ(failed, 0);
  for (std::size_t i = 0; i < kTasks; ++i) {
    EXPECT_EQ(ran[i], std::cmp_less(i, kFailAt) ? 1 : 0) << i;
  }
}

// ---- The partition lanes ----

// A lane that cannot queue a part (std::bad_alloc in its queue) while it holds earlier parts merges
// them first: the failure of an earlier part there wins, whatever the timing, and Add returns it.
// The lane holds its parts while part 0's merge waits; the allocation that fails is the first one
// a part's queuing makes after the part's own, when the lane's queue needs more memory, and it
// lets part 0's merge go on.
TEST(PartitionLanesBadAllocTest, ALaneThatCannotQueueAPartStillMergesThePartsBeforeIt) {
  const auto pool = StartedPool();
  UnhookedSpawns spawns(pool.get());
  constexpr int64_t kMaxParts = 100000;
  std::mutex mu;
  std::condition_variable cv;
  bool open = false;
  const auto open_lanes = [&] {
    {
      const std::scoped_lock lock(mu);
      open = true;
    }
    cv.notify_all();
  };
  const std::function<void()> open_gate = open_lanes;
  PartitionLanes lanes(1, &spawns, kMaxParts);
  // So that no lane waits when a check ends the test early. It calls the lambda itself, not the
  // std::function, whose call could throw (an empty one): nothing escapes the destructor.
  struct OpenAtExit {
    const decltype(open_lanes)& open;
    ~OpenAtExit() { open(); }
  };
  const OpenAtExit open_at_exit{open_lanes};
  ASSERT_TRUE(lanes
                  .Add(0,
                       [&](std::size_t) {
                         std::unique_lock lock(mu);
                         cv.wait(lock, [&] { return open; });
                         return arrow::Status::OK();
                       })
                  .ok());
  ASSERT_TRUE(lanes.Add(1, [](std::size_t) { return arrow::Status::Invalid("part 1"); }).ok());
  arrow::Status added;
  for (int64_t part = 2;; ++part) {
    ASSERT_LT(part, kMaxParts) << "queuing a part never allocated";
    PartitionLanes::Merge merge = [](std::size_t) { return arrow::Status::OK(); };
    bool fired = false;
    {
      const FailAllocations fail(/*skip=*/1, /*count=*/1, open_gate);
      added = lanes.Add(part, std::move(merge));
      fired = fail.failed() > 0;
    }
    if (fired) {
      break;
    }
    ASSERT_TRUE(added.ok()) << added.ToString();
  }
  EXPECT_EQ(added.ToString(), arrow::Status::Invalid("part 1").ToString());
  EXPECT_EQ(lanes.Finish().ToString(), added.ToString());
  EXPECT_EQ(lanes.pending(), 0);
}

// An allocation that fails in an Add, each in turn (the part, a lane's queue, Arrow's Submit of a
// lane's task; without an executor, a merge on this thread): Add returns OutOfMemory, and so do
// every later Add and Finish; every lane has merged the parts before, in order, and none after;
// every merge function is released. An Add that goes through has every lane merge the part.
TEST(PartitionLanesBadAllocTest, AnAddThatRunsOutOfMemoryStopsTheLanes) {
  const auto pool = StartedPool();
  UnhookedSpawns spawns(pool.get());
  constexpr std::size_t kLanes = 8;
  constexpr int64_t kAdded = 6;
  for (arrow::internal::Executor* executor :
       std::vector<arrow::internal::Executor*>{nullptr, &spawns}) {
    SCOPED_TRACE(executor == nullptr ? "here" : "pool");
    for (int64_t armed = 0; armed < kAdded; ++armed) {
      SCOPED_TRACE(armed);
      Sweep([&](std::int64_t skip) {
        // Each lane writes only its own; a merge allocates once, a part it keeps.
        std::vector<std::vector<std::unique_ptr<int64_t>>> seen(kLanes);
        for (std::vector<std::unique_ptr<int64_t>>& merged : seen) {
          merged.reserve(kAdded);
        }
        const auto held = std::make_shared<int>(0);
        bool fired = false;
        {
          PartitionLanes lanes(kLanes, executor, /*max_pending=*/2);
          std::optional<arrow::Status> failure;
          int64_t failed_part = kAdded;
          for (int64_t part = 0; part < kAdded; ++part) {
            PartitionLanes::Merge merge = [&seen, held, part](std::size_t lane) {
              seen[lane].push_back(std::make_unique<int64_t>(part));
              return arrow::Status::OK();
            };
            arrow::Status added;
            if (part == armed) {
              const FailAllocations fail(skip);
              added = lanes.Add(part, std::move(merge));
              fired = fail.failed() > 0;
            } else {
              added = lanes.Add(part, std::move(merge));
            }
            if (failure.has_value()) {
              EXPECT_EQ(added.ToString(), failure->ToString()) << part;
            } else if (!added.ok()) {
              EXPECT_TRUE(fired) << added.ToString();
              EXPECT_TRUE(added.IsOutOfMemory()) << added.ToString();
              failure = added;
              failed_part = part;
            }
          }
          EXPECT_EQ(lanes.Finish().ToString(), failure.has_value() ? failure->ToString() : "OK");
          EXPECT_EQ(lanes.pending(), 0);
          for (std::size_t lane = 0; lane < kLanes; ++lane) {
            const std::vector<std::unique_ptr<int64_t>>& merged = seen[lane];
            EXPECT_GE(std::ssize(merged), failed_part) << lane;
            EXPECT_LE(std::ssize(merged), std::min(failed_part + 1, kAdded)) << lane;
            for (std::size_t i = 0; i < merged.size(); ++i) {
              EXPECT_EQ(*merged[i], static_cast<int64_t>(i)) << lane;
            }
          }
        }
        EXPECT_EQ(held.use_count(), 1) << "every merge function released";
        return fired;
      });
    }
  }
}

// ---- The part scheduler ----

// An allocation that fails while Next() submits parts, each in turn (a part's place among the parts
// in flight, which grows as parts are taken; Arrow's Submit of its task): Next() returns
// OutOfMemory, never an exception, and the scheduler stops. The part that could not be submitted
// started nothing, and every part that started is waited for by the scheduler's destructor: no
// part starts untracked, or twice. Without a failure, every part comes, in order.
TEST(PartSchedulerBadAllocTest, APartThatCannotBeSubmittedStartsNothing) {
  const auto pool = StartedPool();
  UnhookedSpawns spawns(pool.get());
  constexpr int64_t kNumParts = 40;  // enough for the parts in flight to need more room once
  constexpr int kSteps = 2000;       // the work of a part
  Sweep([&](std::int64_t skip) {
    // Per part, its starts and its ends; each part's task writes only its own.
    auto starts = std::make_shared<std::vector<std::atomic<int>>>(kNumParts);
    auto ends = std::make_shared<std::vector<std::atomic<int>>>(kNumParts);
    std::optional<arrow::Status> failure;
    int64_t taken = 0;
    bool fired = false;
    {
      PartScheduler<int64_t> scheduler(
          kNumParts,
          [starts, ends](int64_t part,
                         const std::atomic<bool>& /*stop*/) -> arrow::Result<int64_t> {
            const auto at = static_cast<std::size_t>(part);
            ++(*starts)[at];
            std::uint64_t value = static_cast<std::uint64_t>(part) + 1;
            for (int step = 0; step < kSteps; ++step) {
              value = (value * 6364136223846793005U) + 1442695040888963407U;
            }
            ++(*ends)[at];
            return value == 0 ? -1 : part;
          },
          &spawns, kThreads);
      {
        const FailAllocations fail(skip);
        while (!scheduler.done()) {
          arrow::Result<int64_t> result = scheduler.Next();
          if (!result.ok()) {
            failure = result.status();
            break;
          }
          EXPECT_EQ(*result, taken);
          ++taken;
        }
        fired = fail.failed() > 0;
      }
      if (failure.has_value()) {
        EXPECT_TRUE(fired) << failure->ToString();
        EXPECT_TRUE(failure->IsOutOfMemory()) << failure->ToString();
        EXPECT_TRUE(scheduler.done());
      } else {
        EXPECT_EQ(taken, kNumParts);
      }
    }
    for (std::size_t part = 0; part < static_cast<std::size_t>(kNumParts); ++part) {
      EXPECT_EQ((*starts)[part].load(), (*ends)[part].load()) << "part " << part << " still runs";
    }
    pool->WaitForIdle();
    for (std::size_t part = 0; part < static_cast<std::size_t>(kNumParts); ++part) {
      EXPECT_LE((*starts)[part].load(), 1) << "part " << part;
    }
    return fired;
  });
}

// ---- The join build ----

class JoinTableBadAllocTest : public testing::ExecTest {};

// A key value of the build input: `value` itself (dense keys, the direct layout) or spread out
// (hashed).
int64_t KeyOf(int64_t value, bool hashed) { return hashed ? (value * 7919) + 3 : value; }

// A build input: kParts parts of two batches of a BIGINT key k (a quarter of the rows repeat a key,
// a seventh have none) and a BIGINT id that numbers the rows.
struct BuildInput {
  std::shared_ptr<arrow::Schema> schema;
  std::vector<plan::BoundColumn> keys;
  std::vector<std::vector<Batch>> parts;
};

BuildInput Input(bool hashed) {
  BuildInput input{.schema = arrow::schema(
                       {arrow::field("k", arrow::int64()), arrow::field("id", arrow::int64())}),
                   .keys = {testing::Column(0, "k", LogicalType::kBigInt)},
                   .parts = {}};
  int64_t id = 0;
  for (std::size_t part = 0; part < kParts; ++part) {
    std::vector<Batch>& batches = input.parts.emplace_back();
    for (int b = 0; b < 2; ++b) {
      std::vector<std::optional<int64_t>> keys;
      std::vector<std::optional<int64_t>> ids;
      for (int64_t row = 0; row < kRows; ++row) {
        const int64_t value = id % 4 == 0 ? id / 4 : id;
        keys.push_back(id % 7 == 3 ? std::nullopt : std::optional(KeyOf(value, hashed)));
        ids.emplace_back(id);
        ++id;
      }
      batches.push_back(
          Batch{.data = arrow::RecordBatch::Make(input.schema, kRows, {Int64s(keys), Int64s(ids)}),
                .selection = nullptr});
    }
  }
  return input;
}

// The parts of `input`, appended with `budget` (nullptr: none) as their budget and pool.
std::vector<std::shared_ptr<const JoinBuildPart>> MakeParts(
    const BuildInput& input, const std::shared_ptr<const JoinBuildSpec>& spec,
    MemoryBudget* budget) {
  std::vector<std::shared_ptr<const JoinBuildPart>> parts;
  parts.reserve(input.parts.size());
  for (const std::vector<Batch>& batches : input.parts) {
    auto part = std::make_shared<JoinBuildPart>(spec, budget);
    for (const Batch& batch : batches) {
      const arrow::Status appended =
          part->Append(batch, budget != nullptr ? budget : arrow::default_memory_pool());
      EXPECT_TRUE(appended.ok()) << appended.ToString();
    }
    parts.push_back(std::move(part));
  }
  return parts;
}

// What a finished table holds: its layout, counts and flags, its rows as (chunk, row), the ids of
// each chunk, and the ids each probe key matches (every key of the input's range, and a NULL).
struct Snapshot {
  JoinTable::Layout layout = JoinTable::Layout::kHashed;
  int64_t input_rows = 0;
  int64_t null_key_rows = 0;
  int64_t num_rows = 0;
  bool unique = false;
  std::vector<std::pair<std::uint32_t, std::uint32_t>> rows;
  std::vector<std::vector<int64_t>> chunk_ids;
  std::vector<std::vector<int64_t>> matches;

  bool operator==(const Snapshot&) const = default;
};

Snapshot SnapshotOf(const JoinTable& table, bool hashed) {
  Snapshot snapshot{.layout = table.layout(),
                    .input_rows = table.input_rows(),
                    .null_key_rows = table.null_key_rows(),
                    .num_rows = table.num_rows(),
                    .unique = table.unique(),
                    .rows = {},
                    .chunk_ids = {},
                    .matches = {}};
  const auto ids_of = [&table](std::uint32_t chunk) -> const arrow::Int64Array& {
    return static_cast<const arrow::Int64Array&>(*table.chunks()[chunk]->column(1));
  };
  for (const JoinRowRef& ref : table.rows()) {
    snapshot.rows.emplace_back(ref.chunk, ref.row);
  }
  for (std::uint32_t chunk = 0; chunk < table.chunks().size(); ++chunk) {
    std::vector<int64_t>& ids = snapshot.chunk_ids.emplace_back();
    for (int64_t row = 0; row < ids_of(chunk).length(); ++row) {
      ids.push_back(ids_of(chunk).Value(row));
    }
  }
  std::vector<std::optional<int64_t>> keys;
  for (int64_t value = -1; value <= static_cast<int64_t>(kParts) * 2 * kRows; ++value) {
    keys.emplace_back(KeyOf(value, hashed));
  }
  keys.emplace_back(std::nullopt);
  const std::vector<std::shared_ptr<arrow::Array>> probe = {Int64s(keys)};
  std::vector<JoinMatches> found(keys.size());
  const arrow::Status status = table.Find(probe, nullptr, arrow::default_memory_pool(), found);
  EXPECT_TRUE(status.ok()) << status.ToString();
  for (const JoinMatches& matches : found) {
    std::vector<int64_t>& ids = snapshot.matches.emplace_back();
    for (std::uint32_t i = matches.begin; i < matches.end; ++i) {
      const JoinRowRef ref = table.rows()[i];
      ids.push_back(ids_of(ref.chunk).Value(ref.row));
    }
  }
  return snapshot;
}

// The table of `input` built without the hook, on this thread.
std::optional<Snapshot> Reference(const BuildInput& input, bool hashed) {
  auto spec = JoinBuildSpec::Make(input.schema, input.keys);
  EXPECT_TRUE(spec.ok()) << spec.status().ToString();
  const std::vector<std::shared_ptr<const JoinBuildPart>> parts = MakeParts(input, *spec, nullptr);
  auto builder = JoinTableBuilder::Make(*spec, kParts, nullptr, kThreads, nullptr);
  EXPECT_TRUE(builder.ok()) << builder.status().ToString();
  for (std::size_t p = 0; p < kParts; ++p) {
    EXPECT_TRUE((*builder)->Add(static_cast<int64_t>(p), parts[p]).ok());
  }
  auto table = (*builder)->Finish();
  EXPECT_TRUE(table.ok()) << table.status().ToString();
  if (!table.ok()) {
    return std::nullopt;
  }
  EXPECT_EQ((*table)->layout(), hashed ? JoinTable::Layout::kHashed : JoinTable::Layout::kDirect);
  return SnapshotOf(**table, hashed);
}

// The orders the tests add the parts in: in part order (each Add releases its part), and one where
// two Adds release nothing and another three parts.
std::vector<std::vector<std::size_t>> Orders() { return {{0, 1, 2, 3}, {2, 3, 0, 1}}; }

// Whether the Add at `position` of `order` releases a part: the part it adds is the next one in
// part order once the parts before it in `order` are added.
bool Releases(const std::vector<std::size_t>& order, std::size_t position) {
  std::vector<bool> added(order.size(), false);
  std::size_t next = 0;
  for (std::size_t i = 0; i <= position; ++i) {
    added[order[i]] = true;
    const std::size_t before = next;
    while (next < added.size() && added[next]) {
      ++next;
    }
    if (i == position) {
      return next > before;
    }
  }
  return false;
}

// JoinBuildSpec::Make, JoinBuildSpec::Keyless and JoinTableBuilder::Make without memory:
// OutOfMemory, never an exception; a builder made goes on to the table an untouched build makes.
// Nothing is left in the budget.
TEST_F(JoinTableBadAllocTest, MakingASpecOrABuilderRunsOutOfMemoryCleanly) {
  const BuildInput input = Input(/*hashed=*/false);
  const std::optional<Snapshot> reference = Reference(input, /*hashed=*/false);
  ASSERT_TRUE(reference.has_value());
  for (const bool keyless : {false, true}) {
    SCOPED_TRACE(keyless ? "keyless" : "keys");
    Sweep([&](std::int64_t skip) {
      std::shared_ptr<arrow::Schema> schema = input.schema;
      std::vector<plan::BoundColumn> keys = input.keys;
      std::optional<arrow::Result<std::shared_ptr<const JoinBuildSpec>>> spec;
      bool fired = false;
      {
        const FailAllocations fail(skip);
        if (keyless) {
          spec.emplace(JoinBuildSpec::Keyless(std::move(schema)));
        } else {
          spec.emplace(JoinBuildSpec::Make(std::move(schema), std::move(keys)));
        }
        fired = fail.failed() > 0;
      }
      if (!spec->ok()) {
        EXPECT_TRUE(fired) << spec->status().ToString();
        EXPECT_TRUE(spec->status().IsOutOfMemory()) << spec->status().ToString();
      } else {
        EXPECT_EQ((**spec)->direct_candidate(), !keyless);
        EXPECT_EQ((**spec)->keys().empty(), keyless);
      }
      return fired;
    });
  }
  auto spec = JoinBuildSpec::Make(input.schema, input.keys);
  ASSERT_TRUE(spec.ok()) << spec.status().ToString();
  const auto pool = StartedPool();
  UnhookedSpawns spawns(pool.get());
  for (arrow::internal::Executor* executor :
       std::vector<arrow::internal::Executor*>{nullptr, &spawns}) {
    SCOPED_TRACE(executor == nullptr ? "here" : "pool");
    Sweep([&](std::int64_t skip) {
      MemoryBudget budget(std::nullopt);
      bool fired = false;
      {
        std::shared_ptr<const JoinBuildSpec> shared = *spec;
        std::optional<arrow::Result<std::unique_ptr<JoinTableBuilder>>> builder;
        {
          const FailAllocations fail(skip);
          builder.emplace(
              JoinTableBuilder::Make(std::move(shared), kParts, executor, kThreads, &budget));
          fired = fail.failed() > 0;
        }
        if (!builder->ok()) {
          EXPECT_TRUE(fired) << builder->status().ToString();
          EXPECT_TRUE(builder->status().IsOutOfMemory()) << builder->status().ToString();
        } else {
          const std::vector<std::shared_ptr<const JoinBuildPart>> parts =
              MakeParts(input, *spec, &budget);
          for (std::size_t p = 0; p < kParts; ++p) {
            EXPECT_TRUE((**builder)->Add(static_cast<int64_t>(p), parts[p]).ok());
          }
          auto table = (**builder)->Finish();
          EXPECT_TRUE(table.ok()) << table.status().ToString();
          if (table.ok()) {
            EXPECT_EQ(SnapshotOf(**table, /*hashed=*/false), *reference);
          }
        }
      }
      EXPECT_EQ(budget.bytes_allocated(), 0);
      return fired;
    });
  }
}

// The parts of `input` added in `order` to a build on `executor`, the Add at `armed` with
// `failures` allocations failing in a row after `skip`: once an Add failed (OutOfMemory), every
// later call returns its failure (with more than one failing, an OutOfMemory); with none failed,
// the table is `reference`. Nothing is left in the budget. Whether an allocation failed.
bool AddParts(const BuildInput& input, const std::shared_ptr<const JoinBuildSpec>& spec,
              const Snapshot& reference, bool hashed, arrow::internal::Executor* executor,
              const std::vector<std::size_t>& order, std::size_t armed, std::int64_t failures,
              std::int64_t skip) {
  const auto expect_failure = [failures](const arrow::Status& status,
                                         const arrow::Status& failure) {
    if (failures == 1) {
      EXPECT_EQ(status.ToString(), failure.ToString());
    } else {
      EXPECT_TRUE(status.IsOutOfMemory()) << status.ToString();
    }
  };
  MemoryBudget budget(std::nullopt);
  bool fired = false;
  {
    const std::vector<std::shared_ptr<const JoinBuildPart>> parts = MakeParts(input, spec, &budget);
    auto builder = JoinTableBuilder::Make(spec, kParts, executor, kThreads, &budget);
    EXPECT_TRUE(builder.ok()) << builder.status().ToString();
    if (!builder.ok()) {
      return false;
    }
    std::optional<arrow::Status> failure;
    for (std::size_t i = 0; i < order.size(); ++i) {
      const auto part = static_cast<int64_t>(order[i]);
      arrow::Status added;
      if (i == armed) {
        const FailAllocations fail(skip, failures);
        added = (*builder)->Add(part, parts[order[i]]);
        fired = fail.failed() > 0;
      } else {
        added = (*builder)->Add(part, parts[order[i]]);
      }
      if (failure.has_value()) {
        expect_failure(added, *failure);
      } else if (!added.ok()) {
        EXPECT_TRUE(fired) << added.ToString();
        EXPECT_TRUE(added.IsOutOfMemory()) << added.ToString();
        failure = added;
      }
    }
    if (failure.has_value()) {
      expect_failure((*builder)->Merged(), *failure);
      expect_failure((*builder)->Finish().status(), *failure);
    } else {
      auto table = (*builder)->Finish();
      EXPECT_TRUE(table.ok()) << table.status().ToString();
      if (table.ok()) {
        EXPECT_EQ(SnapshotOf(**table, hashed), reference);
      }
    }
  }
  EXPECT_EQ(budget.bytes_allocated(), 0);
  return fired;
}

// An allocation that fails in an Add, each in turn (in Release, in the partition lanes, in a merge
// on this thread, in Arrow's Submit): that Add returns OutOfMemory, and every later Add, Merged()
// and Finish() returns the same failure, so that no part is released again and nothing is counted
// twice; an Add that goes through leaves the table an untouched build makes. With two failing in a
// row (the second while the first is handled, as when its OutOfMemory is made, so that Release
// throws once it has counted its part), the build fails for good too: every later call fails with
// OutOfMemory. Nothing is left in the budget.
TEST_F(JoinTableBadAllocTest, AnAddThatRunsOutOfMemoryFailsTheBuild) {
  const auto pool = StartedPool();
  UnhookedSpawns spawns(pool.get());
  for (const bool hashed : {false, true}) {
    SCOPED_TRACE(hashed);
    const BuildInput input = Input(hashed);
    const std::optional<Snapshot> reference = Reference(input, hashed);
    ASSERT_TRUE(reference.has_value());
    auto spec = JoinBuildSpec::Make(input.schema, input.keys);
    ASSERT_TRUE(spec.ok()) << spec.status().ToString();
    for (arrow::internal::Executor* executor :
         std::vector<arrow::internal::Executor*>{nullptr, &spawns}) {
      SCOPED_TRACE(executor == nullptr ? "here" : "pool");
      for (const std::vector<std::size_t>& order : Orders()) {
        for (std::size_t armed = 0; armed < order.size(); ++armed) {
          for (const std::int64_t failures : {1, 2}) {
            SCOPED_TRACE(::testing::Message() << "order " << order[0] << ", Add #" << armed << ", "
                                              << failures << " failing");
            Sweep(
                [&](std::int64_t skip) {
                  return AddParts(input, *spec, *reference, hashed, executor, order, armed,
                                  failures, skip);
                },
                Releases(order, armed));
          }
        }
      }
    }
  }
}

// An allocation that fails in Finish, each in turn (the table's containers, the partitions'
// directories on this thread, Arrow's Submit of a partition's task): OutOfMemory, and a second
// Finish is Invalid; a Finish that goes through gives the table an untouched build gives. Nothing
// is left in the budget.
TEST_F(JoinTableBadAllocTest, AFinishThatRunsOutOfMemoryFails) {
  const auto pool = StartedPool();
  UnhookedSpawns spawns(pool.get());
  for (const bool hashed : {false, true}) {
    SCOPED_TRACE(hashed);
    const BuildInput input = Input(hashed);
    const std::optional<Snapshot> reference = Reference(input, hashed);
    ASSERT_TRUE(reference.has_value());
    auto spec = JoinBuildSpec::Make(input.schema, input.keys);
    ASSERT_TRUE(spec.ok()) << spec.status().ToString();
    for (arrow::internal::Executor* executor :
         std::vector<arrow::internal::Executor*>{nullptr, &spawns}) {
      SCOPED_TRACE(executor == nullptr ? "here" : "pool");
      Sweep([&](std::int64_t skip) {
        MemoryBudget budget(std::nullopt);
        bool fired = false;
        {
          const std::vector<std::shared_ptr<const JoinBuildPart>> parts =
              MakeParts(input, *spec, &budget);
          auto builder = JoinTableBuilder::Make(*spec, kParts, executor, kThreads, &budget);
          EXPECT_TRUE(builder.ok()) << builder.status().ToString();
          if (!builder.ok()) {
            return false;
          }
          for (std::size_t p = 0; p < kParts; ++p) {
            EXPECT_TRUE((*builder)->Add(static_cast<int64_t>(p), parts[p]).ok());
          }
          EXPECT_TRUE((*builder)->Merged().ok());
          std::optional<arrow::Result<std::shared_ptr<const JoinTable>>> table;
          {
            const FailAllocations fail(skip);
            table.emplace((*builder)->Finish());
            fired = fail.failed() > 0;
          }
          if (table->ok()) {
            EXPECT_EQ(SnapshotOf(***table, hashed), *reference);
          } else {
            EXPECT_TRUE(fired) << table->status().ToString();
            EXPECT_TRUE(table->status().IsOutOfMemory()) << table->status().ToString();
          }
          EXPECT_TRUE((*builder)->Finish().status().IsInvalid());
        }
        EXPECT_EQ(budget.bytes_allocated(), 0);
        return fired;
      });
    }
  }
}

// A release that fails (std::bad_alloc while Release makes its merge function) while the merges of
// an earlier part fail on the executor, not known yet: the earlier part's failure is the build's,
// as in the serial order, from that Add on. The pool's only thread waits until the release fails,
// so part 0's merges run only then.
TEST_F(JoinTableBadAllocTest, AnEarlierMergeFailureWinsOverALaterFailedRelease) {
  const BuildInput input = Input(/*hashed=*/false);
  auto spec = JoinBuildSpec::Make(input.schema, input.keys);
  ASSERT_TRUE(spec.ok()) << spec.status().ToString();
  auto made = arrow::internal::ThreadPool::Make(1);
  ASSERT_TRUE(made.ok()) << made.status().ToString();
  const std::shared_ptr<arrow::internal::ThreadPool>& pool = *made;
  std::mutex mu;
  std::condition_variable cv;
  bool open = false;
  const std::function<void()> open_gate = [&] {
    {
      const std::scoped_lock lock(mu);
      open = true;
    }
    cv.notify_all();
  };
  auto blocker = pool->Submit([&] {
    std::unique_lock lock(mu);
    cv.wait(lock, [&] { return open; });
  });
  ASSERT_TRUE(blocker.ok()) << blocker.status().ToString();
  UnhookedSpawns spawns(pool.get());
  MemoryBudget budget(kGiB);
  {
    const std::vector<std::shared_ptr<const JoinBuildPart>> parts =
        MakeParts(input, *spec, &budget);
    auto builder = JoinTableBuilder::Make(*spec, kParts, &spawns, kThreads, &budget);
    ASSERT_TRUE(builder.ok()) << builder.status().ToString();
    const int64_t pinned = kGiB - budget.bytes_allocated();
    ASSERT_TRUE(budget.Reserve(pinned).ok());  // no room for the partitions' runs
    const arrow::Status queued = (*builder)->Add(0, parts[0]);
    arrow::Status added;
    std::int64_t failed = 0;
    {
      const FailAllocations fail(/*skip=*/0, /*count=*/1, open_gate);  // part 1's merge function
      added = (*builder)->Add(1, parts[1]);
      failed = fail.failed();
    }
    open_gate();  // in case nothing failed: the pool's thread goes on
    EXPECT_TRUE(queued.ok()) << queued.ToString();
    EXPECT_EQ(failed, 1);
    EXPECT_TRUE(added.IsOutOfMemory()) << added.ToString();
    EXPECT_NE(added.message(), "out of memory in a join build");  // not the release's
    EXPECT_EQ((*builder)->Merged().ToString(), added.ToString());
    EXPECT_EQ((*builder)->Add(2, parts[2]).ToString(), added.ToString());
    EXPECT_EQ((*builder)->Finish().status().ToString(), added.ToString());
    builder->reset();
    budget.Release(pinned);
  }
  blocker->Wait();
  EXPECT_EQ(budget.bytes_allocated(), 0);
}

// A merge that failed (the budget is full), then no memory to copy its failure: Merged() returns
// OutOfMemory, never an exception, and the build keeps its failure, which the next calls return.
// Nothing is left in the budget. Finish is not swept here: it returns an arrow::Result, whose
// constructor from a Status copies it in a noexcept function (Arrow's), where std::bad_alloc ends
// the process.
TEST_F(JoinTableBadAllocTest, NoMemoryToReportAMergeFailure) {
  const BuildInput input = Input(/*hashed=*/false);
  auto spec = JoinBuildSpec::Make(input.schema, input.keys);
  ASSERT_TRUE(spec.ok()) << spec.status().ToString();
  Sweep([&](std::int64_t skip) {
    MemoryBudget budget(kGiB);
    bool fired = false;
    {
      const std::vector<std::shared_ptr<const JoinBuildPart>> parts =
          MakeParts(input, *spec, &budget);
      auto builder = JoinTableBuilder::Make(*spec, kParts, nullptr, kThreads, &budget);
      EXPECT_TRUE(builder.ok()) << builder.status().ToString();
      if (!builder.ok()) {
        return false;
      }
      const int64_t pinned = kGiB - budget.bytes_allocated();
      EXPECT_TRUE(budget.Reserve(pinned).ok());  // no room for the partitions' runs
      const arrow::Status failure = (*builder)->Add(0, parts[0]);
      EXPECT_TRUE(failure.IsOutOfMemory()) << failure.ToString();
      arrow::Status reported;
      {
        const FailAllocations fail(skip);
        reported = (*builder)->Merged();
        fired = fail.failed() > 0;
      }
      EXPECT_TRUE(reported.IsOutOfMemory()) << reported.ToString();
      if (!fired) {
        EXPECT_EQ(reported.ToString(), failure.ToString());
      }
      EXPECT_EQ((*builder)->Merged().ToString(), failure.ToString());
      EXPECT_EQ((*builder)->Add(1, parts[1]).ToString(), failure.ToString());
      EXPECT_EQ((*builder)->Finish().status().ToString(), failure.ToString());
      budget.Release(pinned);
    }
    EXPECT_EQ(budget.bytes_allocated(), 0);
    return fired;
  });
}

// ---- The join build's Prepare ----

// An allocation that fails in a join build's Prepare on the calling thread, each in turn (draining
// its input, the builder, the part scheduler and Arrow's Submit of each part, adding the parts, the
// table): OK or OutOfMemory, never an exception. A Prepare that goes through holds the table an
// untouched build makes; one that fails holds nothing while its build still exists, and neither
// holds anything once released. The parts run on the pool: a part on the calling thread would meet
// Arrow's compute kernels (JoinBuildPart::Append's Take), which allocate a tracing span in a
// noexcept function, where std::bad_alloc ends the process (the parts' own failures are E1's).
TEST_F(JoinTableBadAllocTest, APrepareThatRunsOutOfMemoryHoldsNothing) {
  const auto pool = StartedPool();
  UnhookedSpawns spawns(pool.get());
  for (const bool hashed : {false, true}) {
    SCOPED_TRACE(hashed);
    const BuildInput input = Input(hashed);
    const std::optional<Snapshot> reference = Reference(input, hashed);
    ASSERT_TRUE(reference.has_value());
    auto spec = JoinBuildSpec::Make(input.schema, input.keys);
    ASSERT_TRUE(spec.ok()) << spec.status().ToString();
    // The drained input: every part's batches, in order (each is a part of the build).
    std::vector<Batch> batches;
    for (const std::vector<Batch>& part : input.parts) {
      batches.insert(batches.end(), part.begin(), part.end());
    }
    Sweep([&](std::int64_t skip) {
      MemoryBudget budget(std::nullopt);
      bool fired = false;
      {
        JoinBuild build(*spec, std::make_unique<testing::ScriptedSource>(input.schema, batches),
                        nullptr, plan::JoinKind::kInner);
        ExecContext ctx{.pool = &budget,
                        .batch_size = kRows,
                        .executor = &spawns,
                        .threads = kThreads,
                        .budget = &budget};
        arrow::Status status;
        {
          const FailAllocations fail(skip);
          status = build.Prepare(ctx);
          fired = fail.failed() > 0;
        }
        if (status.ok()) {
          EXPECT_NE(build.table(), nullptr);
          if (build.table() != nullptr) {
            EXPECT_EQ(SnapshotOf(*build.table(), hashed), *reference);
          }
        } else {
          EXPECT_TRUE(fired) << status.ToString();
          EXPECT_TRUE(status.IsOutOfMemory()) << status.ToString();
          EXPECT_EQ(build.table(), nullptr);
          EXPECT_EQ(budget.bytes_allocated(), 0);
        }
        build.Release();
        EXPECT_EQ(budget.bytes_allocated(), 0);
      }
      return fired;
    });
  }
}

// The same for a one-row join's build (a keyless spec over one row of a BIGINT and a VARCHAR),
// whose Prepare then makes its values on the calling thread (OneRowValues: the row's scalars and
// their columns, from the budget's pool): a Prepare that goes through holds its table and the
// values, one of batch_size rows each; one that fails holds neither, and nothing is left in the
// budget once it fails or is released.
TEST_F(JoinTableBadAllocTest, AOneRowPrepareThatRunsOutOfMemoryHoldsNothing) {
  const auto pool = StartedPool();
  UnhookedSpawns spawns(pool.get());
  const auto schema =
      arrow::schema({arrow::field("n", arrow::int64()), arrow::field("s", arrow::binary())});
  auto spec = JoinBuildSpec::Keyless(schema);
  ASSERT_TRUE(spec.ok()) << spec.status().ToString();
  const std::vector<Batch> batches = {
      Batch{.data = arrow::RecordBatch::Make(schema, 1, {Int64s({7}), testing::Strings({"seven"})}),
            .selection = nullptr}};
  Sweep([&](std::int64_t skip) {
    MemoryBudget budget(std::nullopt);
    bool fired = false;
    {
      JoinBuild build(*spec, std::make_unique<testing::ScriptedSource>(schema, batches), nullptr,
                      plan::JoinKind::kOneRow);
      ExecContext ctx{.pool = &budget,
                      .batch_size = kRows,
                      .executor = &spawns,
                      .threads = kThreads,
                      .budget = &budget};
      arrow::Status status;
      {
        const FailAllocations fail(skip);
        status = build.Prepare(ctx);
        fired = fail.failed() > 0;
      }
      if (status.ok()) {
        EXPECT_NE(build.table(), nullptr);
        EXPECT_NE(build.values(), nullptr);
        if (build.values() != nullptr) {
          const OneRowValues& values = *build.values();
          EXPECT_EQ(values.rows, kRows);
          EXPECT_EQ(values.columns.size(), 2U);
          if (values.columns.size() == 2) {
            const auto& n = static_cast<const arrow::Int64Array&>(*values.columns[0]);
            const auto& s = static_cast<const arrow::BinaryArray&>(*values.columns[1]);
            EXPECT_EQ(n.length(), kRows);
            EXPECT_EQ(s.length(), kRows);
            EXPECT_EQ(n.Value(kRows - 1), 7);
            EXPECT_EQ(s.GetView(kRows - 1), "seven");
          }
        }
      } else {
        EXPECT_TRUE(fired) << status.ToString();
        EXPECT_TRUE(status.IsOutOfMemory()) << status.ToString();
        EXPECT_EQ(build.table(), nullptr);
        EXPECT_EQ(build.values(), nullptr);
        EXPECT_EQ(budget.bytes_allocated(), 0);
      }
      build.Release();
      EXPECT_EQ(build.values(), nullptr);
      EXPECT_EQ(budget.bytes_allocated(), 0);
    }
    return fired;
  });
}

// The first window prepares the lookup and its placeholders. The second slices both the
// BIGINT lookup key and the original probe batch at a nonzero offset, keeping one miss.
TEST_F(JoinTableBadAllocTest, GroupedLookupSlicesSurviveEveryHeapFailure) {
  const auto lookup =
      arrow::schema({arrow::field("k", arrow::int64()), arrow::field("band", arrow::int64())});
  const auto spec = JoinBuildSpec::Make(lookup, {testing::Column(0, "k", LogicalType::kBigInt)});
  ASSERT_TRUE(spec.ok()) << spec.status();
  const auto bands = arrow::RecordBatch::Make(lookup, 2, {Int64s({0, 2}), Int64s({7, 9})});
  auto build =
      std::make_shared<JoinBuild>(*spec,
                                  std::make_unique<testing::ScriptedSource>(
                                      lookup, std::vector<Batch>{{.data = bands, .selection = {}}}),
                                  nullptr, plan::JoinKind::kInner);
  const auto probe = arrow::schema({arrow::field("k", arrow::int64())});
  const auto keys = arrow::RecordBatch::Make(probe, 4, {Int64s({0, 0, 1, 2})});
  auto source = std::make_unique<testing::ScriptedSource>(
      probe, std::vector<Batch>{{.data = keys, .selection = {}}});
  MemoryBudget budget(std::nullopt);
  ExecContext ctx{.pool = &budget, .batch_size = 2, .budget = &budget};
  auto join = HashJoinOperator::Make(std::move(source), std::move(build), {0},
                                     plan::BuildSide::kRight, {}, /*prepares=*/true);
  ASSERT_TRUE(join.ok()) << join.status();
  (*join)->UseGroupedLookup(1);
  Sweep([&](std::int64_t skip) {
    EXPECT_TRUE((*join)->Open(ctx).ok());
    EXPECT_TRUE((*join)->Next().ok());
    bool fired = false;
    {
      const auto window = [&] {
        const FailAllocations fail(skip);
        auto result = KeyTableNoBadAlloc([&] { return (*join)->Next(); });
        fired = fail.failed() > 0;
        return result;
      }();
      if (fired) {
        EXPECT_TRUE(window.status().IsOutOfMemory()) << window.status();
      } else if (window.ok() && !window->end()) {
        EXPECT_TRUE(window->selection && window->selection->Equals(*testing::Bools({false, true})));
        EXPECT_TRUE(window->data->column(0)->Equals(*Int64s({1, 2})));
        EXPECT_TRUE(window->data->column(2)->RangeEquals(1, 2, 0, *Int64s({9})));
      } else {
        ADD_FAILURE() << "missing second lookup window: " << window.status();
      }
    }
    EXPECT_TRUE((*join)->Close().ok());
    EXPECT_EQ(budget.bytes_allocated(), 0);
    return fired;
  });
}

// ---- a GROUP BY's key table ----

class KeyTableBadAllocTest : public testing::ExecTest {};

TEST_F(KeyTableBadAllocTest, OrderedSumCountsGroupsOnlyAfterPublishingItsBatches) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto batch = arrow::RecordBatch::Make(schema, 2, {Int64s({7, 7})});
  const PartPipeline pipeline = [&](int64_t) -> arrow::Result<std::unique_ptr<Operator>> {
    return std::make_unique<testing::ScriptedSource>(
        schema, std::vector<Batch>{{.data = batch, .selection = {}}});
  };
  const auto key = testing::Column(0, "k", LogicalType::kBigInt);
  const plan::AggregateCall sum{
      .kind = plan::AggKind::kSum, .arg = key, .type = LogicalType::kHugeInt};
  const GroupAggregateOperator serial(pipeline(0).ValueOrDie(), {key}, {sum});

  // Preseed the metrics so the last allocation of this size in Next() is the fresh
  // operator's rows_.push_back. Calibrate on this platform to avoid failing allocations
  // inside Arrow calls that cannot unwind.
  enum class Phase { kWarmup, kCount, kVerify, kFail };
  int64_t matching = 0;
  for (const auto phase : {Phase::kWarmup, Phase::kCount, Phase::kVerify, Phase::kFail}) {
    const bool fail = phase == Phase::kFail;
    ProfileNode profile;
    profile.Add("part_time", MetricUnit::kNanos, 0);
    profile.Add("groups", MetricUnit::kCount, 0);
    profile.Add("ordered_sum", MetricUnit::kCount, 0);
    profile.Add("ordered_sum_fallback", MetricUnit::kCount, 0);
    PartGroupAggregateOperator op(pipeline, 1, 1, {key}, {sum}, serial.output_schema());
    op.AllowOrderedSum();
    op.set_profile(&profile);
    std::atomic<bool> used = false;
    ExecContext ctx{.multi_part_grouping_used = &used};
    ASSERT_TRUE(op.Open(ctx).ok());
    int64_t seen = 0;
    const auto first = [&] {
      const FailAllocations hook(fail ? matching - 1 : 0, fail ? 1 : 0, {},
                                 sizeof(arrow::RecordBatchVector));
      auto result = op.Next();
      seen = hook.seen();
      return result;
    }();
    ASSERT_TRUE(first.ok()) << first.status();
    ASSERT_EQ(first->selected_rows(), 1);
    EXPECT_EQ(first->data->column(1)->GetScalar(0).ValueOrDie()->ToString(), "14");
    const auto end = op.Next();
    ASSERT_TRUE(end.ok()) << end.status();
    EXPECT_TRUE(end->end());
    ASSERT_TRUE(op.Close().ok());
    EXPECT_EQ(used.load(), !fail);
    for (const auto& metric : profile.metrics()) {
      if (metric.name == "ordered_sum_fallback") {
        EXPECT_EQ(metric.value, fail ? 1 : 0);
      } else if (metric.name == "groups") {
        EXPECT_EQ(metric.value, 1);
      }
    }
    if (phase == Phase::kCount) {
      ASSERT_GT(seen, 0);
      matching = seen;
    } else if (phase == Phase::kVerify) {
      ASSERT_EQ(seen, matching);
    }
  }
}

// A part slices its key batch and selection mask before building the local hash table. Every
// allocation for these slices can fail: the worker can then pass on the original input.
TEST_F(KeyTableBadAllocTest, SlicingAKeyOrSelectionSurvivesEveryHeapFailure) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto keys = arrow::RecordBatch::Make(schema, 4, {Int64s({0, 1, std::nullopt, 3})});
  const auto selection = testing::Bools({true, false, true, true});
  const auto expected = keys->Slice(1, 2);
  const auto expected_selection = selection->Slice(1, 2);
  Sweep([&](std::int64_t skip) {
    std::optional<arrow::Result<Batch>> slice;
    bool fired = false;
    {
      const FailAllocations fail(skip);
      slice.emplace(KeyTableNoBadAlloc([&] -> arrow::Result<Batch> {
        ARROW_ASSIGN_OR_RAISE(auto batch, SliceBatch(keys, 1, 2));
        ARROW_ASSIGN_OR_RAISE(auto mask, SliceColumn(*selection, 1, 2));
        return Batch{.data = std::move(batch),
                     .selection = std::static_pointer_cast<arrow::BooleanArray>(std::move(mask))};
      }));
      fired = fail.failed() > 0;
    }
    if (fired) {
      EXPECT_TRUE(slice->status().IsOutOfMemory()) << slice->status();
    } else if (slice->ok()) {
      EXPECT_TRUE((**slice).data->Equals(*expected));
      EXPECT_TRUE((**slice).selection->Equals(*expected_selection));
    } else {
      ADD_FAILURE() << slice->status();
    }
    return fired;
  });
}

TEST_F(KeyTableBadAllocTest, StoredOutputCanRetryEveryFailedHeapAllocation) {
  // The integer backend emits its stored keys; DOUBLE must emit the original negative zero.
  const auto negative_zero = std::bit_cast<std::int64_t>(-0.0);
  const auto three = std::bit_cast<std::int64_t>(3.0);
  const auto input = Int64s({negative_zero, three, negative_zero, std::nullopt});
  const auto expected = Int64s({negative_zero, three, std::nullopt});
  for (const auto type : {LogicalType::kBigInt, LogicalType::kDouble}) {
    SCOPED_TRACE(plan::ToArrow(type)->ToString());
    const auto schema = arrow::schema({arrow::field("k", plan::ToArrow(type))});
    const auto keys = input->View(schema->field(0)->type()).ValueOrDie();
    const auto rows = arrow::RecordBatch::Make(schema, 4, {keys});
    Sweep([&](std::int64_t skip) {
      MemoryBudget budget(std::nullopt);
      bool fired = false;
      {
        auto table = GroupTable::Make({testing::Column(0, "k", type)}, {}, 1, &budget, &budget,
                                      true, GroupTable::kPartitions, {.kind = KeyTableKind::kFixed},
                                      GroupTableMode::kBatch);
        EXPECT_TRUE(table.ok()) << table.status();
        if (!table.ok()) {
          return false;
        }
        EXPECT_TRUE((*table)->uses_batch_program());
        EXPECT_TRUE((*table)->Consume(*rows).ok());
        const auto baseline = budget.bytes_allocated();
        std::optional<arrow::Result<std::shared_ptr<arrow::RecordBatch>>> chunk;
        {
          const FailAllocations fail(skip);
          chunk.emplace((*table)->NextChunk(schema));
          fired = fail.failed() > 0;
        }
        if (fired) {
          EXPECT_TRUE(chunk->status().IsOutOfMemory()) << chunk->status();
          EXPECT_EQ(budget.bytes_allocated(), baseline);
          chunk.emplace((*table)->NextChunk(schema));
        }
        EXPECT_TRUE(chunk->ok()) << chunk->status();
        if (chunk->ok()) {
          EXPECT_NE(**chunk, nullptr) << "the failed output advanced past its groups";
          if (**chunk != nullptr) {
            const auto bits = (**chunk)->column(0)->View(arrow::int64());
            EXPECT_TRUE(bits.ok() && (*bits)->Equals(*expected));
          }
        }
        const auto end = (*table)->NextChunk(schema);
        EXPECT_TRUE(end.ok() && *end == nullptr);
      }
      EXPECT_EQ(budget.bytes_allocated(), 0);
      return fired;
    });
  }
}

TEST_F(KeyTableBadAllocTest, ColumnKeysReleaseStorageAfterHeapFailure) {
  const std::vector<arrow::TypeHolder> types = {arrow::int64(), arrow::boolean(), arrow::int64()};
  const auto numbers = Int64s({1, 1, std::nullopt});
  const arrow::compute::ExecBatch keys({numbers, testing::Bools({false, true, true}), numbers}, 3);
  const arrow::compute::ExecBatch probes(
      {numbers, testing::Bools({true, std::nullopt, false}), numbers}, 3);
  Sweep([&](std::int64_t skip) {
    MemoryBudget budget(std::nullopt);
    arrow::compute::ExecContext ctx(&budget);
    const auto exercise = [&] -> arrow::Status {
      ARROW_ASSIGN_OR_RAISE(auto table, MakeKeyTable(types, &ctx, {.kind = KeyTableKind::kFixed}));
      ARROW_RETURN_NOT_OK(table->Lookup(probes).status());
      ARROW_RETURN_NOT_OK(table->Consume(keys).status());
      ARROW_RETURN_NOT_OK(table->Lookup(probes).status());
      return table->Uniques().status();
    };
    arrow::Status status;
    bool fired = false;
    {
      const FailAllocations fail(skip);
      status = exercise();
      fired = fail.failed() > 0;
    }
    EXPECT_TRUE(fired ? status.IsOutOfMemory() : status.ok()) << status;
    EXPECT_EQ(budget.bytes_allocated(), 0);
    return fired;
  });
}

// The second batch has 64 hits among its 128 rows. Count its required heap allocations on the
// same fixed table with sizing disabled, then fail the first allocation made by the estimate.
TEST_F(KeyTableBadAllocTest, NoHeapForTheFixedTableEstimateStillReturnsTheIds) {
  std::vector<std::optional<std::int64_t>> values;
  values.reserve(320);
  for (std::int64_t i = 0; i < 320; ++i) {
    values.emplace_back(i);
  }
  const auto keys = Int64s(values);
  const arrow::compute::ExecBatch first({keys->Slice(0, 256)}, 256);
  const arrow::compute::ExecBatch second({keys->Slice(192, 128)}, 128);
  std::int64_t required = 0;
  for (const bool estimate : {false, true}) {
    MemoryBudget budget(std::nullopt);
    arrow::compute::ExecContext ctx(&budget);
    auto table =
        MakeKeyTable({arrow::int64()}, &ctx, {.kind = KeyTableKind::kFixed, .estimate = estimate});
    ASSERT_TRUE(table.ok()) << table.status();
    ASSERT_TRUE((*table)->Consume(first).ok());
    std::optional<arrow::Result<KeyIds>> ids;
    std::int64_t failed = 0;
    {
      const FailAllocations fail(required, estimate ? 1 : 0);
      ids.emplace((*table)->Consume(second));
      required = fail.seen();
      failed = fail.failed();
    }
    EXPECT_EQ(failed, estimate ? 1 : 0);
    ASSERT_TRUE(ids->ok()) << ids->status();
    EXPECT_EQ((*ids)->before, 256U);
    EXPECT_EQ((*ids)->after, 320U);
    ASSERT_EQ((*ids)->ids.size(), 128U);
    for (std::size_t row = 0; row < (*ids)->ids.size(); ++row) {
      EXPECT_EQ((*ids)->ids[row], 192U + row);
    }
  }
}

class WindowBadAllocTest : public testing::ExecTest {};

TEST_F(WindowBadAllocTest, OpenAndNextReleaseEveryFailedAllocation) {
  const auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  const auto batch = arrow::RecordBatch::Make(schema, 4, {Int64s({1, 2, 1, std::nullopt})});
  plan::WindowCall call;
  call.aggregate = plan::AggKind::kCountStar;
  call.partition_by = {testing::Column(0, "k", plan::LogicalType::kBigInt)};
  call.frame = plan::WindowCall::Frame::kWholePartition;
  plan::WindowCall rank;
  rank.kind = plan::WindowCall::Kind::kRank;
  rank.partition_by = call.partition_by;
  rank.order_by = {{.column = testing::Column(0, "k", plan::LogicalType::kBigInt)}};
  auto prefix = call;
  prefix.frame = plan::WindowCall::Frame::kRowsPrefix;
  prefix.frame_omitted = false;
  prefix.order_by = rank.order_by;
  for (const bool opening : {true, false}) {
    Sweep([&](std::int64_t skip) {
      MemoryBudget budget(std::nullopt);
      ExecContext ctx{.pool = &budget, .batch_size = 2, .budget = &budget};
      bool fired = false;
      {
        auto source = std::make_unique<testing::ScriptedSource>(
            schema, std::vector<Batch>{{.data = batch, .selection = {}}});
        WindowOperator op(std::move(source), {call, rank, prefix});
        if (!opening) {
          EXPECT_TRUE(op.Open(ctx).ok());
        }
        arrow::Status status;
        {
          const FailAllocations fail(skip);
          status = opening ? op.Open(ctx) : op.Next().status();
          fired = fail.failed() > 0;
        }
        if (!status.ok()) {
          EXPECT_TRUE(status.IsOutOfMemory()) << status;
          EXPECT_EQ(budget.bytes_allocated(), 0);
        }
        EXPECT_TRUE(op.Close().ok());
      }
      EXPECT_EQ(budget.bytes_allocated(), 0);
      return fired;
    });
  }
}

// Making a key table and consuming keys (also a column of NULLs with no values buffer, which the
// table mends first) give OutOfMemory for any heap allocation that fails in them, never an
// exception, and leave nothing in the budget once the table is gone. Not Uniques: a heap failure
// inside arrow's Grouper::GetUniques unwinds into a noexcept frame of Arrow's own and ends the
// process before any caller can catch it, with or without the key table.
TEST_F(KeyTableBadAllocTest, MakingAndConsumingRunOutOfMemoryCleanly) {
  const std::vector<arrow::TypeHolder> types = {arrow::int64()};
  const arrow::compute::ExecBatch keys({Int64s({1, 2, std::nullopt, 1})}, 4);
  auto bitmap = arrow::AllocateBitmap(4).ValueOrDie();
  std::fill_n(bitmap->mutable_data(), bitmap->size(), 0);
  const arrow::compute::ExecBatch nulls(
      {arrow::MakeArray(arrow::ArrayData::Make(arrow::int64(), 4, {bitmap, nullptr}, 4))}, 4);

  Sweep([&](std::int64_t skip) {
    MemoryBudget budget(std::nullopt);
    bool fired = false;
    {
      arrow::compute::ExecContext ctx(&budget);
      std::optional<arrow::Result<std::unique_ptr<KeyTable>>> table;
      {
        const FailAllocations fail(skip);
        table.emplace(MakeKeyTable(types, &ctx));
        fired = fail.failed() > 0;
      }
      if (!table->ok()) {
        EXPECT_TRUE(fired) << table->status().ToString();
        EXPECT_TRUE(table->status().IsOutOfMemory()) << table->status().ToString();
      }
    }
    EXPECT_EQ(budget.bytes_allocated(), 0);
    return fired;
  });

  for (const arrow::compute::ExecBatch* batch : {&keys, &nulls}) {
    SCOPED_TRACE(batch == &keys ? "keys" : "NULLs without values");
    Sweep([&](std::int64_t skip) {
      MemoryBudget budget(std::nullopt);
      bool fired = false;
      {
        arrow::compute::ExecContext ctx(&budget);
        auto table = MakeKeyTable(types, &ctx);
        EXPECT_TRUE(table.ok()) << table.status().ToString();
        if (!table.ok()) {
          return false;
        }
        std::optional<arrow::Result<KeyIds>> ids;
        {
          const FailAllocations fail(skip);
          ids.emplace((*table)->Consume(*batch));
          fired = fail.failed() > 0;
        }
        if (!ids->ok()) {
          EXPECT_TRUE(fired) << ids->status().ToString();
          EXPECT_TRUE(ids->status().IsOutOfMemory()) << ids->status().ToString();
        } else {
          EXPECT_EQ((*ids)->ids.size(), 4U);
        }
      }
      EXPECT_EQ(budget.bytes_allocated(), 0);
      return fired;
    });
  }
}

}  // namespace
}  // namespace antb1::exec
