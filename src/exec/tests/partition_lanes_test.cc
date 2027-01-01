#include "../partition_lanes.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <arrow/status.h>
#include <arrow/util/thread_pool.h>
#include <gtest/gtest.h>

#include "antb1/exec/memory_budget.h"
#include "antb1/exec/profile.h"

#include "../work_splits.h"
#include "exec_test_util.h"
#include "runtime_choice.h"

namespace antb1::exec {
namespace {

constexpr int kThreads = 4;

TEST(WorkSplitsTest, UsesOnlySpareSlotsThatShortenTheLongestTask) {
  const auto check = [](const std::vector<std::size_t>& weights, std::size_t workers,
                        const std::vector<std::size_t>& expected, bool pressure = false) {
    std::vector<std::size_t> counts(weights.size(), 99);
    const auto work = PlanWorkSplits(weights, counts, workers, pressure, nullptr);
    EXPECT_EQ(counts, expected);
    std::size_t total = 0;
    for (const auto count : expected) {
      total += count;
    }
    EXPECT_EQ(work.active + work.extra, total);
  };
  constexpr std::size_t kChunk = 65'536;
  check({}, 4, {});
  check({0, 0}, 4, {0, 0});
  check({(2 * kChunk) - 1}, 4, {1});
  check({2 * kChunk}, 4, {2});
  check({2 * kChunk, 2 * kChunk}, 3, {1, 1});
  check({(2 * kChunk) + 1, 2 * kChunk}, 3, {1, 1});
  check({5 * kChunk, 4 * kChunk}, 3, {2, 1});
  check({5 * kChunk, (4 * kChunk) + 1}, 3, {1, 1});
  check({2 * kChunk, 2 * kChunk}, 4, {2, 2});
  check({2 * kChunk, 0, 6 * kChunk}, 4, {1, 0, 3});
  check({2 * kChunk, 0, 6 * kChunk}, 16, {2, 0, 4});
  check({2 * kChunk, 0, 6 * kChunk}, 16, {1, 0, 1}, true);
  check({2 * kChunk, 0, 6 * kChunk}, 1, {1, 0, 1});
  check({std::numeric_limits<std::size_t>::max()}, 16, {4});
}

TEST(WorkSplitsTest, ChargesTheSharedSampleBeforeSplittingTheRemainingWork) {
  constexpr std::size_t kSample = 65'536;
  const auto check = [](const std::vector<std::size_t>& weights,
                        const std::vector<std::size_t>& expected, std::size_t target) {
    ProfileNode profile(true);
    std::vector<std::size_t> counts(weights.size());
    const auto work = PlanWorkSplits(weights, counts, 3, false, &profile, kSample, 4, kSample);
    EXPECT_EQ(counts, expected);
    testing::ExpectRuntimeChoice(
        profile, "work_split", work.extra == 0 ? "no_reduction" : "spare_workers",
        work.extra == 0 ? plan::TraceOutcome::kRejected : plan::TraceOutcome::kApplied,
        {{"target", target}});
  };
  // Two chunks leave only one chunk to schedule after the sample.
  check({2 * kSample}, {1}, 2 * kSample);
  check({2 * kSample, 100'000}, {1, 1}, 2 * kSample);
  check({(3 * kSample) - 1}, {1}, (3 * kSample) - 1);
  check({(3 * kSample) + 1, 0, 1}, {2, 0, 1}, (2 * kSample) + 1);
  // Both buckets start together. The unsplit second bucket limits the gain.
  check({5 * kSample, 4 * kSample}, {2, 1}, 4 * kSample);
  check({5 * kSample, (4 * kSample) + 1}, {1, 1}, 5 * kSample);
}

TEST(WorkSplitsTest, MeasuresSkewEvenWhenEveryWorkerIsBusy) {
  ProfileNode profile(true);
  const std::vector<std::size_t> weights{0, 1, 2, 600000};
  std::vector<std::size_t> counts(weights.size());
  const auto work = PlanWorkSplits(weights, counts, 3, false, &profile);
  EXPECT_EQ(work.active, 3U);
  EXPECT_EQ(work.extra, 0U);
  EXPECT_EQ(work.largest, 600000U);
  EXPECT_EQ(work.mean, 200001U);
  testing::ExpectRuntimeChoice(profile, "work_split", "no_spare_workers",
                               plan::TraceOutcome::kRejected,
                               {{"largest", 600000}, {"mean", 200001}, {"extra", 0}});
}

std::shared_ptr<arrow::internal::ThreadPool> Pool() {
  auto pool = arrow::internal::ThreadPool::Make(kThreads);
  EXPECT_TRUE(pool.ok()) << pool.status().ToString();
  return *pool;
}

std::vector<arrow::internal::Executor*> Executors(arrow::internal::ThreadPool* pool) {
  return {nullptr, pool};
}

// Every lane merges every part, in the order the parts were added, on one thread and on a pool.
TEST(PartitionLanesTest, EveryLaneMergesThePartsInOrder) {
  const auto pool = Pool();
  static thread_local int64_t ticks = 0;
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    constexpr std::size_t kLanes = 8;
    std::vector<std::vector<int64_t>> seen(kLanes);  // each lane writes only its own
    ProfileNode profile(true);
    profile.set_cpu_clock([] noexcept -> std::optional<int64_t> { return ticks; });
    {
      const CpuScope cpu(&profile);
      PartitionLanes lanes(kLanes, executor, 3);
      lanes.set_profile(&profile);
      for (int64_t part = 0; part < 50; ++part) {
        ASSERT_TRUE(lanes
                        .Add(part,
                             [&seen, part](std::size_t lane) {
                               ++ticks;
                               seen[lane].push_back(part);
                               return arrow::Status::OK();
                             })
                        .ok());
      }
      ASSERT_TRUE(lanes.Finish().ok());
      EXPECT_EQ(lanes.pending(), 0);
      const auto& records = profile.choices()->decisions;
      ASSERT_FALSE(records.empty());
      EXPECT_EQ(records.front().rule, "merge_backlog");
      EXPECT_EQ(records.front().reason, executor == nullptr ? "inline" : "queued");
      if (executor == nullptr) {
        EXPECT_EQ(records.front().occurrences, 50U);
      }
    }
    EXPECT_EQ(profile.self_cpu_time(), std::chrono::nanoseconds(kLanes * 50));
    for (std::size_t lane = 0; lane < kLanes; ++lane) {
      ASSERT_EQ(seen[lane].size(), 50U) << lane;
      for (int64_t part = 0; part < 50; ++part) {
        EXPECT_EQ(seen[lane][static_cast<std::size_t>(part)], part) << lane;
      }
    }
    // With only one pending slot, even a part with no active lanes must retire.
    // The mask can be reused as soon as Add returns.
    PartitionLanes sparse(kLanes, executor, 1);
    std::array<bool, kLanes> active{};
    std::array<int, kLanes> visits{};
    const auto visit = [&](std::size_t lane) {
      ++visits[lane];
      return arrow::Status::OK();
    };
    ASSERT_TRUE(sparse.Add(0, visit, active).ok());
    active[1] = true;
    ASSERT_TRUE(sparse.Add(1, visit, active).ok());
    active.back() = true;
    ASSERT_TRUE(sparse.Add(2, visit, active).ok());
    ASSERT_TRUE(sparse.Finish().ok());
    EXPECT_EQ(sparse.pending(), 0);
    EXPECT_EQ(visits, (std::array<int, kLanes>{0, 2, 0, 0, 0, 0, 0, 1}));
  }
}

// A worker that Arrow's pool cannot start (an UnknownError from Submit since Arrow 26) fails a
// lane's Add and ForEach as an ExecutionError, exit code 1, not as a bug (SubmitStatus).
TEST(PartitionLanesTest, AWorkerThePoolCannotStartIsAnExecutionError) {
  const auto pool = Pool();
  const auto refusal = arrow::Status::UnknownError("Failed to launch worker thread");
  {
    testing::RefusingExecutor executor(pool.get(), 0, refusal);
    PartitionLanes lanes(4, &executor, 3);
    const arrow::Status added = lanes.Add(0, [](std::size_t) { return arrow::Status::OK(); });
    const arrow::Status failure = added.ok() ? lanes.Finish() : added;
    EXPECT_TRUE(failure.IsExecutionError()) << failure.ToString();
    EXPECT_NE(failure.message().find("could not start a worker thread"), std::string::npos);
  }
  {
    testing::RefusingExecutor executor(pool.get(), 1, refusal);
    const arrow::Status done =
        ForEach(&executor, 4, [](std::size_t) { return arrow::Status::OK(); });
    EXPECT_TRUE(done.IsExecutionError()) << done.ToString();
  }
  pool->WaitForIdle();
}

// Without an executor a part merges into lane 0, 1, ... before Add returns.
TEST(PartitionLanesTest, WithoutAnExecutorLanesMergeInOrderOnTheCaller) {
  std::vector<std::pair<int64_t, std::size_t>> order;
  PartitionLanes lanes(3, nullptr, 2);
  for (int64_t part = 0; part < 4; ++part) {
    ASSERT_TRUE(lanes
                    .Add(part,
                         [&order, part](std::size_t lane) {
                           order.emplace_back(part, lane);
                           return arrow::Status::OK();
                         })
                    .ok());
    EXPECT_EQ(order.size(), static_cast<std::size_t>((part + 1) * 3));
  }
  ASSERT_TRUE(lanes.Finish().ok());
  std::vector<std::pair<int64_t, std::size_t>> expected;
  for (int64_t part = 0; part < 4; ++part) {
    for (std::size_t lane = 0; lane < 3; ++lane) {
      expected.emplace_back(part, lane);
    }
  }
  EXPECT_EQ(order, expected);
}

// A lane that waits holds back no other lane: lane 1 merges parts 0..3 while lane 0 is still in
// part 0.
TEST(PartitionLanesTest, ASlowLaneHoldsBackNoOther) {
  const auto pool = Pool();
  std::mutex mu;
  std::condition_variable cv;
  int64_t lane1_done = -1;
  PartitionLanes lanes(2, pool.get(), 8);
  for (int64_t part = 0; part < 4; ++part) {
    ASSERT_TRUE(lanes
                    .Add(part,
                         [&, part](std::size_t lane) {
                           std::unique_lock lock(mu);
                           if (lane == 1) {
                             lane1_done = part;
                             cv.notify_all();
                           } else if (part == 0) {
                             cv.wait(lock, [&] { return lane1_done == 3; });
                           }
                           return arrow::Status::OK();
                         })
                    .ok());
  }
  ASSERT_TRUE(lanes.Finish().ok());
  EXPECT_EQ(lane1_done, 3);
}

// At most `max_pending` parts wait to be merged, and one under memory pressure; a part's merge
// function (and what it holds) is released once every lane has merged it.
TEST(PartitionLanesTest, PendingPartsAreBounded) {
  const auto pool = Pool();
  MemoryBudget calm(std::nullopt);
  MemoryBudget pressed(1000);
  ASSERT_TRUE(pressed.Reserve(600).ok());
  for (const auto& [budget, bound] :
       std::vector<std::pair<const MemoryBudget*, int64_t>>{{&calm, 3}, {&pressed, 1}}) {
    std::atomic<int64_t> most = 0;
    auto held = std::make_shared<int>(0);
    {
      PartitionLanes lanes(4, pool.get(), 3, budget);
      for (int64_t part = 0; part < 40; ++part) {
        ASSERT_TRUE(lanes
                        .Add(part,
                             [&lanes, &most, held](std::size_t) {
                               int64_t now = lanes.pending();
                               int64_t seen = most.load();
                               while (now > seen && !most.compare_exchange_weak(seen, now)) {
                               }
                               return arrow::Status::OK();
                             })
                        .ok());
        EXPECT_LE(lanes.pending(), bound);
      }
      ASSERT_TRUE(lanes.Finish().ok());
      EXPECT_EQ(held.use_count(), 1) << "every merge function released";
    }
    EXPECT_LE(most.load(), bound);
    EXPECT_GE(most.load(), 1);
  }
  pressed.Release(600);
}

// The failure of the smallest (part, lane) wins, whatever the timing; nothing is queued after a
// failure is known; std::bad_alloc becomes OutOfMemory.
TEST(PartitionLanesTest, TheEarliestFailureWins) {
  const auto pool = Pool();
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    for (int run = 0; run < 20; ++run) {
      PartitionLanes lanes(8, executor, 4);
      std::atomic<int64_t> last_added = -1;
      arrow::Status added;
      for (int64_t part = 0; part < 30 && added.ok(); ++part) {
        last_added = part;
        added = lanes.Add(part, [part](std::size_t lane) -> arrow::Status {
          if (part == 9 && lane == 0) {
            return arrow::Status::Invalid("part 9 lane 0");
          }
          if (part == 7 && lane == 2) {
            return arrow::Status::Invalid("part 7 lane 2");
          }
          if (part == 7 && lane == 6) {
            return arrow::Status::IOError("part 7 lane 6");
          }
          return arrow::Status::OK();
        });
      }
      const arrow::Status finished = lanes.Finish();
      EXPECT_TRUE(finished.IsInvalid()) << finished.ToString();
      EXPECT_EQ(finished.message(), "part 7 lane 2");
      EXPECT_FALSE(added.ok());
      EXPECT_EQ(added.message(), "part 7 lane 2");
      EXPECT_LT(last_added.load(), 30);
    }
    PartitionLanes lanes(2, executor, 2);
    ASSERT_TRUE(lanes.Add(0, [](std::size_t) -> arrow::Status { throw std::bad_alloc(); }).ok() ||
                executor == nullptr);
    EXPECT_TRUE(lanes.Finish().IsOutOfMemory());
  }
}

// failed() tells whether a failure is known, without waiting: not before one; right after the Add
// that fails without an executor, once Finish() has waited for the lanes with one; and from then
// on. A merge that still runs does not hold it back.
TEST(PartitionLanesTest, FailedTellsWhetherAFailureIsKnown) {
  const auto pool = Pool();
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    SCOPED_TRACE(executor == nullptr ? "here" : "pool");
    PartitionLanes lanes(3, executor, 4);
    EXPECT_FALSE(lanes.failed());
    EXPECT_TRUE(lanes.Add(0, [](std::size_t) { return arrow::Status::OK(); }).ok());
    EXPECT_TRUE(lanes.Finish().ok());
    EXPECT_FALSE(lanes.failed());
    const arrow::Status added = lanes.Add(1, [](std::size_t lane) {
      return lane == 1 ? arrow::Status::Invalid("part 1 lane 1") : arrow::Status::OK();
    });
    if (executor == nullptr) {
      EXPECT_EQ(added.message(), "part 1 lane 1");
      EXPECT_TRUE(lanes.failed());
    }
    EXPECT_EQ(lanes.Finish().message(), "part 1 lane 1");
    EXPECT_TRUE(lanes.failed());
    EXPECT_FALSE(lanes.Add(2, [](std::size_t) { return arrow::Status::OK(); }).ok());
    EXPECT_TRUE(lanes.failed());
  }
  std::mutex mu;
  std::condition_variable cv;
  bool open = false;
  PartitionLanes lanes(2, pool.get(), 4);
  EXPECT_TRUE(lanes
                  .Add(0,
                       [&](std::size_t) {
                         std::unique_lock lock(mu);
                         cv.wait(lock, [&] { return open; });
                         return arrow::Status::Invalid("part 0");
                       })
                  .ok());
  EXPECT_FALSE(lanes.failed());  // waiting for the merge here would wait forever
  {
    const std::scoped_lock lock(mu);
    open = true;
  }
  cv.notify_all();
  EXPECT_EQ(lanes.Finish().message(), "part 0");
  EXPECT_TRUE(lanes.failed());
}

// A lane whose task cannot be submitted (the pool is shut down) fails Add with the executor's
// status; the part is dropped, nothing waits for it.
TEST(PartitionLanesTest, AFailedSubmitFailsTheLane) {
  auto pool = arrow::internal::ThreadPool::Make(1);
  ASSERT_TRUE(pool.ok());
  ASSERT_TRUE((*pool)->Shutdown().ok());
  PartitionLanes lanes(3, pool->get(), 2);
  EXPECT_FALSE(lanes.Add(0, [](std::size_t) { return arrow::Status::OK(); }).ok());
  EXPECT_EQ(lanes.pending(), 0);
  EXPECT_FALSE(lanes.Finish().ok());
  EXPECT_FALSE(lanes.Add(1, [](std::size_t) { return arrow::Status::OK(); }).ok());
}

// A lane whose task cannot be started because Submit throws std::bad_alloc fails with OutOfMemory:
// Add returns it once the other lanes have merged the part, nothing is queued after it, and the
// lanes finish and go without waiting for a task that never ran.
TEST(PartitionLanesTest, ASubmitThatThrowsFailsTheLane) {
  const auto pool = Pool();
  constexpr std::size_t kLanes = 4;
  testing::ThrowingExecutor executor(pool.get(), /*throw_at=*/2);  // lane 2's task for part 0
  std::vector<std::vector<int64_t>> seen(kLanes);                  // each lane writes only its own
  const auto merge = [&seen](int64_t part) {
    return [&seen, part](std::size_t lane) {
      seen[lane].push_back(part);
      return arrow::Status::OK();
    };
  };
  {
    PartitionLanes lanes(kLanes, &executor, 2);
    const arrow::Status added = lanes.Add(0, merge(0));
    EXPECT_TRUE(added.IsOutOfMemory()) << added.ToString();
    EXPECT_EQ(lanes.pending(), 0);
    const arrow::Status next = lanes.Add(1, merge(1));
    EXPECT_TRUE(next.IsOutOfMemory()) << next.ToString();
    const arrow::Status finished = lanes.Finish();
    EXPECT_TRUE(finished.IsOutOfMemory()) << finished.ToString();
  }
  EXPECT_EQ(seen, (std::vector<std::vector<int64_t>>{{0}, {0}, {}, {0}}));
  EXPECT_EQ(executor.spawns(), static_cast<int>(kLanes));
}

// ForEach runs the tasks on the executor (or here) and reports the first failure in index order,
// whatever the timing; without an executor the tasks after it do not run. std::bad_alloc becomes
// OutOfMemory, and a task that cannot be submitted fails ForEach.
TEST(PartitionLanesTest, ForEachReportsTheFirstFailureInIndexOrder) {
  const auto pool = Pool();
  ProfileNode profile;
  profile.set_cpu_clock([] noexcept -> std::optional<int64_t> { return 0; });
  const CpuScope cpu(&profile);
  for (arrow::internal::Executor* executor : Executors(pool.get())) {
    for (int run = 0; run < 10; ++run) {
      std::vector<int> ran(20, 0);  // each task writes only its own
      const arrow::Status status = ForEach(executor, ran.size(), [&ran, &profile](std::size_t i) {
        EXPECT_EQ(CpuScope::Current(), &profile);
        ran[i] = 1;
        if (i == 13) {
          return arrow::Status::IOError("task 13");
        }
        if (i == 7) {
          return arrow::Status::Invalid("task 7");
        }
        return arrow::Status::OK();
      });
      EXPECT_TRUE(status.IsInvalid()) << status.ToString();
      EXPECT_EQ(status.message(), "task 7");
      EXPECT_EQ(ran[19], executor == nullptr ? 0 : 1);
    }
    const arrow::Status oom = ForEach(executor, 3, [](std::size_t i) -> arrow::Status {
      if (i == 1) {
        throw std::bad_alloc();
      }
      return arrow::Status::OK();
    });
    EXPECT_TRUE(oom.IsOutOfMemory()) << oom.ToString();
    EXPECT_TRUE(
        ForEach(executor, 0, [](std::size_t) { return arrow::Status::Invalid("none"); }).ok());
  }
  auto stopped = arrow::internal::ThreadPool::Make(1);
  ASSERT_TRUE(stopped.ok());
  ASSERT_TRUE((*stopped)->Shutdown().ok());
  EXPECT_FALSE(ForEach(stopped->get(), 2, [](std::size_t) { return arrow::Status::OK(); }).ok());
}

// A Submit that throws std::bad_alloc starts nothing: ForEach fails with OutOfMemory once the tasks
// it has submitted have ended (they still run when it throws), the later tasks never run, and a
// task before it that fails comes first.
TEST(PartitionLanesTest, ForEachWaitsForItsTasksWhenASubmitThrows) {
  const auto pool = Pool();
  constexpr std::size_t kTasks = 8;
  constexpr std::size_t kThrowAt = 6;  // more tasks before it than threads: some wait to start
  for (const bool fail : {false, true}) {
    SCOPED_TRACE(fail);
    std::mutex mu;
    std::condition_variable cv;
    bool thrown = false;
    testing::ThrowingExecutor executor(pool.get(), static_cast<int>(kThrowAt), [&] {
      const std::scoped_lock lock(mu);
      thrown = true;
      cv.notify_all();
    });
    std::vector<int> ended(kTasks, 0);  // each task writes only its own
    const arrow::Status status = ForEach(&executor, kTasks, [&](std::size_t i) {
      std::unique_lock lock(mu);
      cv.wait(lock, [&] { return thrown; });  // no task ends before the submit throws
      ended[i] = 1;
      return fail && i == 4 ? arrow::Status::Invalid("task 4") : arrow::Status::OK();
    });
    if (fail) {
      EXPECT_TRUE(status.IsInvalid()) << status.ToString();
    } else {
      EXPECT_TRUE(status.IsOutOfMemory()) << status.ToString();
    }
    for (std::size_t i = 0; i < kTasks; ++i) {
      EXPECT_EQ(ended[i], i < kThrowAt ? 1 : 0) << i;
    }
    EXPECT_EQ(executor.spawns(), static_cast<int>(kThrowAt) + 1);
  }
}

}  // namespace
}  // namespace antb1::exec
