#include "shared_builds.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <new>
#include <string_view>
#include <utility>

#include <arrow/record_batch.h>
#include <arrow/result.h>
#include <arrow/status.h>

#include "antb1/exec/operator.h"
#include "antb1/exec/profile.h"
#include "antb1/plan/table.h"

namespace antb1::exec {
namespace {

using AppendResult = MaterializedTable::AppendResult;

arrow::Result<AppendResult> FillTable(Operator& producer, MaterializedTable& table,
                                      const ExecContext& ctx, int64_t max_bytes) {
  while (true) {
    ARROW_ASSIGN_OR_RAISE(const Batch batch, producer.Next());
    if (batch.end()) {
      return AppendResult::kAppended;
    }
    ARROW_ASSIGN_OR_RAISE(auto rows, Materialize(batch, ctx.pool));
    if (rows->num_rows() > 0) {
      ARROW_ASSIGN_OR_RAISE(const auto result, table.TryAppend(std::move(rows), max_bytes));
      if (result != AppendResult::kAppended) {
        return result;
      }
    }
  }
}

arrow::Result<bool> Prepare(SharedBuild& build, ExecContext& ctx, ProfileNode* profile,
                            std::size_t index, std::string_view& append_refusal) {
  int64_t max_bytes = MaterializedTable::kMaxBytes;
  const auto decide = [&](bool keep, std::string_view reason) {
    TraceChoice(profile, "runtime", "shared_retention",
                keep ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected, reason,
                {{"producer", index},
                 {"window", build.window_result},
                 {"deferred_window", build.window_input != nullptr},
                 {"combined", build.join_filter != CombinedJoinFilter::kOrdinary},
                 {"max_bytes", max_bytes}});
    return keep;
  };
  if (build.window_result && ctx.shared_window_used == nullptr) {
    return decide(false, "speculation_disabled");
  }
  if (build.window_input != nullptr) {
    max_bytes =
        std::clamp(ctx.shared_window_retention_limit.value_or(max_bytes), int64_t{0}, max_bytes) -
        build.window_input->retained_bytes();
    const auto rows = build.window_input->exact_row_count();
    if (!rows || max_bytes <= 0 || *rows > max_bytes / build.window_bytes_per_row) {
      return decide(false, rows ? "window_budget" : "unknown_rows");
    }
  }
  auto producer = std::move(build.first_producer);
  ExecContext combined = ctx;
  combined.join_filter = build.join_filter;
  combined.require_unique_join_build = build.require_unique_join_build;
  bool kept = false;
  std::string_view reason = "open_failed";
  try {
    build.table->Reset(ctx.budget, ctx.pool);
    if (producer == nullptr) {
      auto rebuilt = build.make_producer();
      if (!rebuilt.ok() || !*rebuilt) {
        return decide(false, "rebuild_failed");
      }
      producer = std::move(*rebuilt);
    }
    combined.rank_neighbors = build.table->rank_layout();
    ExecContext& run = combined.rank_neighbors != nullptr ||
                               build.join_filter != CombinedJoinFilter::kOrdinary ||
                               build.require_unique_join_build
                           ? combined
                           : ctx;
    const arrow::Status opened = producer->Open(run);
    if (opened.ok()) {
      const auto filled = FillTable(*producer, *build.table, run, max_bytes);
      if (!filled.ok()) {
        reason = filled.status().IsOutOfMemory() ? "producer_oom" : "producer_error";
      } else if (*filled != AppendResult::kAppended) {
        reason = *filled == AppendResult::kDecimalBound ? "decimal_bound" : "retention_limit";
        append_refusal = reason;
      } else {
        kept = true;
      }
    } else if (opened.IsOutOfMemory()) {
      reason = "open_oom";
    }
    // A producer can fail when its original consumers would have skipped it. Let the original
    // plan decide which errors are visible, in the order it would have encountered them.
  } catch (const std::bad_alloc&) {
    // Retaining the result can also exhaust allocations outside the query budget.
    kept = false;
    reason = "allocation_failed";
  }
  if (producer != nullptr) {
    ARROW_RETURN_NOT_OK(producer->Close());
  }
  if (kept && build.table->RankLayoutReady()) {
    build.table->Finish();
    if (build.window_result && build.window_input == nullptr) {
      ctx.shared_window_used->store(true, std::memory_order_relaxed);
    }
    return decide(true, "retained");
  }
  return decide(false, kept ? "rank_layout" : reason);
}

}  // namespace

arrow::Status SharedBuildsOperator::Open(ExecContext& ctx) {
  active_input_ = input_.get();
  guard_refusal_ = {};
  use_fallback_ = false;
  retry_if_empty_ = require_nonempty_result_;
  // A previous Open may have fallen back. This run starts from the shared plan; PrepareFallback
  // sets the pointer again only if this run drops sharing too.
  if (profile() != nullptr) {
    profile()->set_fallback_plan(nullptr);
  }
  int64_t shared_rows = 0;
  int64_t shared_window_rows = 0;
  bool retained_windows = false;
  // A later refusal can discard even an earlier, successfully materialized table.
  // A window-only retry still consumes the completed base producers.
  PartReads producers;
  PartReads windows;
  std::size_t index = 0;
  for (SharedBuild& build : builds_) {
    const ProfileTimer timer(profile(), "shared");
    ExecContext attempt = ctx;
    attempt.knob_reads = build.window_input != nullptr ? &windows : &producers;
    std::string_view append_refusal;
    const auto kept = Prepare(build, attempt, profile(), index++, append_refusal);
    // A nested shared build can replace its scan context during Open.
    ctx.scans = std::move(attempt.scans);
    if (!kept.ok()) {
      ReleaseBuilds();
      return kept.status();
    }
    if (!*kept) {
      if (build.window_input != nullptr) {
        // The fallback tree drops every deferred window and reads the completed aggregate tables.
        for (SharedBuild& window : builds_) {
          if (window.window_input != nullptr) {
            window.first_producer.reset();
            window.table->Release();
          }
        }
        retained_windows = false;
        const auto fallback = PrepareWindowFallback();
        if (!fallback.ok()) {
          ReleaseBuilds();
          return fallback;
        }
        break;
      }
      ReleaseBuilds();
      if (!fallback_) {
        // The guard must release any buffered result and run the original readers
        // under the caller's ordinary limits. It owns the retry, including scan validation.
        guard_refusal_ = append_refusal;
        return arrow::Status::Invalid("cannot retain a guarded shared producer");
      }
      ARROW_RETURN_NOT_OK(PrepareFallback(ctx));
      break;
    }
    const auto rows = build.table->exact_row_count().value_or(0);
    if (build.window_input != nullptr) {
      shared_window_rows += rows;
      retained_windows = true;
    } else {
      shared_rows += rows;
    }
    retry_if_empty_ |= build.join_filter != CombinedJoinFilter::kOrdinary;
  }
  if (retained_windows) {
    ctx.shared_window_used->store(true, std::memory_order_relaxed);
    shared_rows += shared_window_rows;
  }
  if (!use_fallback_ && profile() != nullptr) {
    profile()->Add("shared_rows", MetricUnit::kCount, shared_rows);
  }
  const arrow::Status opened = ActiveInput().Open(ctx);
  if (!opened.ok()) {
    static_cast<void>(Close());
  } else if (!use_fallback_) {
    producers.Commit(ctx.knob_reads);
    if (retained_windows) {
      windows.Commit(ctx.knob_reads);
    }
  }
  return opened;
}

arrow::Status SharedBuildsOperator::PrepareWindowFallback() {
  try {
    if (independent_windows_ == nullptr) {
      window_fallback_profile_ =
          profile() == nullptr ? nullptr : profile()->Child(profile()->children().size());
      ARROW_ASSIGN_OR_RAISE(independent_windows_, window_fallback_(window_fallback_profile_));
    }
    active_input_ = independent_windows_.get();
    if (profile() != nullptr) {
      profile()->set_fallback_plan(window_fallback_profile_, "drop_shared_windows");
      profile()->Add("shared_window_fallbacks", MetricUnit::kCount, 1);
    }
    return arrow::Status::OK();
  } catch (const std::bad_alloc&) {
    return arrow::Status::OutOfMemory("out of memory preparing independent windows");
  }
}

arrow::Status SharedBuildsOperator::PrepareFallback(ExecContext& ctx) {
  // No consumer has opened yet. Drop scan validation state from the abandoned producers as well
  // as their tables, so the original plan only validates the inputs it actually needed.
  try {
    if (ctx.scans != nullptr) {
      ctx.scans = std::make_shared<plan::ScanContext>();
    }
    if (unshared_ == nullptr) {
      fallback_profile_ =
          profile() == nullptr ? nullptr : profile()->Child(profile()->children().size());
      ARROW_ASSIGN_OR_RAISE(unshared_, fallback_(fallback_profile_));
    }
    use_fallback_ = true;
    active_input_ = unshared_.get();
    if (profile() != nullptr) {
      profile()->set_fallback_plan(fallback_profile_, "drop_sharing");
      profile()->Add("shared_fallbacks", MetricUnit::kCount, 1);
    }
    return arrow::Status::OK();
  } catch (const std::bad_alloc&) {
    return arrow::Status::OutOfMemory("out of memory preparing the unshared plan");
  }
}

arrow::Result<Batch> SharedBuildsOperator::Next() {
  ARROW_ASSIGN_OR_RAISE(auto batch, ActiveInput().Next());
  if (retry_if_empty_ && !use_fallback_) {
    // A row from the guarded inner joins proves every fact branch was used. An empty result
    // could have skipped a probe entirely. Let the guard retry before publishing any scans.
    if (batch.end()) {
      if (require_nonempty_result_) {
        guard_refusal_ = "empty_key_restriction";
        TraceChoice(profile(), "runtime", "shared_retention", plan::TraceOutcome::kRejected,
                    guard_refusal_);
        return arrow::Status::Invalid("cannot verify the scans of an empty key restriction");
      }
      TraceChoice(profile(), "runtime", "shared_retention", plan::TraceOutcome::kRejected,
                  "empty_combined_join");
      return arrow::Status::Invalid("cannot verify the scans of an empty combined join");
    }
    retry_if_empty_ = batch.selected_rows() == 0;
  }
  return batch;
}

arrow::Status SharedBuildsOperator::Close() {
  const arrow::Status status = ActiveInput().Close();
  ReleaseBuilds();
  return status;
}

bool SharedBuildsOperator::UsedCombinedDomains() const {
  return !use_fallback_ && std::ranges::any_of(builds_, [](const SharedBuild& build) {
    return build.join_filter != CombinedJoinFilter::kOrdinary;
  });
}

void SharedBuildsOperator::ReleaseBuilds() {
  for (SharedBuild& build : builds_) {
    build.first_producer.reset();
    build.table->Release();
  }
}

}  // namespace antb1::exec
