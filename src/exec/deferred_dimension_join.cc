#include "deferred_dimension_join.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <arrow/array.h>
#include <arrow/record_batch.h>
#include <arrow/status.h>
#include <arrow/stl_allocator.h>
#include <arrow/type.h>
#include <arrow/util/byte_size.h>

#include "antb1/exec/profile.h"
#include "antb1/plan/shared_sub_plans.h"
#include "antb1/plan/table.h"

#include "key_table.h"
#include "profiled_operator.h"
#include "scan_finish.h"
#include "shared_builds.h"

namespace antb1::exec {
namespace {

bool SameTypes(const arrow::Schema& first, const arrow::Schema& second) {
  if (first.num_fields() != second.num_fields()) {
    return false;
  }
  for (int i = 0; i < first.num_fields(); ++i) {
    if (!first.field(i)->type()->Equals(*second.field(i)->type())) {
      return false;
    }
  }
  return true;
}

enum class Proof { kUniqueDimension, kSharedGroups };

void DeclineGuard(ProfileNode* profile, std::string_view reason) {
  if (profile != nullptr && profile->choices() != nullptr) {
    // Choice emits the final refusal. Preserve every previous refusal on this slot.
    if (!profile->choices()->declined_guard.empty()) {
      TraceChoice(profile, "physical", "guard", plan::TraceOutcome::kRejected,
                  profile->choices()->declined_guard);
    }
    profile->choices()->declined_guard = reason;
  }
}

class VerifiedPlanOperator final : public Operator {
 public:
  VerifiedPlanOperator(Proof proof, plan::LogicalPlan fast, plan::LogicalPlan original,
                       DimensionPlanBuilder build, DimensionPlanBuilder build_fast,
                       DimensionPlanBuilder build_original, std::shared_ptr<arrow::Schema> schema,
                       std::unique_ptr<Operator> first,
                       std::optional<plan::SharedPartitionOrder> order)
      : proof_(proof),
        fast_(std::move(fast)),
        original_(std::move(original)),
        build_(build),
        build_fast_(build_fast),
        build_original_(build_original),
        schema_(std::move(schema)),
        first_(std::move(first)),
        order_(std::move(order)) {}

  const std::shared_ptr<arrow::Schema>& output_schema() const override { return schema_; }

  arrow::Status Open(ExecContext& ctx) override {
    ARROW_RETURN_NOT_OK(Close());
    ctx_ = ctx;
    finish_fallback_ = ctx.scans == nullptr;
    started_ = false;
    if (profile() != nullptr && profile()->choices() != nullptr) {
      auto& choices = *profile()->choices();
      choices.verification = {};
      choices.retry_plan = nullptr;
      choices.retry_reason = {};
    }
    return arrow::Status::OK();
  }

  arrow::Result<Batch> Next() override {
    if (!ctx_) {
      return arrow::Status::Invalid("verified plan: Next() before Open()");
    }
    ExecContext& ctx = *ctx_;
    if (!started_) {
      started_ = true;
      ARROW_RETURN_NOT_OK(Start(ctx));
    }
    if (original_op_ != nullptr) {
      ARROW_ASSIGN_OR_RAISE(auto batch, original_op_->Next());
      if (batch.end()) {
        auto original = std::move(original_op_);
        ARROW_RETURN_NOT_OK(original->Close());
        if (finish_fallback_) {
          ARROW_RETURN_NOT_OK(FinishScans(ctx));
        }
      }
      return batch;
    }
    if (!output_ || next_ == output_->size()) {
      return Batch{};
    }
    return Batch{.data = std::move((*output_)[next_++]), .selection = nullptr};
  }

  arrow::Status Close() override {
    DiscardOutput();
    auto original = std::move(original_op_);
    const auto status = original == nullptr ? arrow::Status::OK() : original->Close();
    ctx_.reset();
    return status;
  }

 private:
  void Verification(std::string_view reason) const {
    if (profile() != nullptr && profile()->choices() != nullptr) {
      profile()->choices()->verification = reason;
    }
  }

  // A caller that never pulls the root must not open a dimension file.
  arrow::Status Start(ExecContext& ctx) {
    try {
      const auto kept = KeyTableNoBadAlloc([&] { return TryCandidate(ctx); });
      if (kept.ok() && *kept) {
        Verification("verified");
        if (profile() != nullptr && proof_ == Proof::kUniqueDimension) {
          profile()->AddNoThrow("dimension_verified", MetricUnit::kCount, 1);
        }
        return arrow::Status::OK();
      }
      if (profile() != nullptr && profile()->choices() != nullptr) {
        auto& reason = profile()->choices()->verification;
        // Verify can report a rejected candidate as OK(false). The recorded reason
        // distinguishes its allocation failure from an ordinary refusal.
        if (kept.status().IsOutOfMemory()) {
          reason = "candidate_oom";
        } else if (reason.empty()) {
          reason = "candidate_failed";
        }
        TraceChoice(profile(), "runtime", "guard_retry", plan::TraceOutcome::kApplied, "original",
                    {{"unique_dimension", proof_ == Proof::kUniqueDimension},
                     {"oom", reason == "candidate_oom"}});
      }
      // Drop all speculative memory and scan validation state before the retry. Only the
      // original plan determines which error, if any, is visible.
      first_.reset();
      DiscardOutput();
      if (profile() != nullptr) {
        profile()->AddNoThrow(
            proof_ == Proof::kUniqueDimension ? "dimension_fallbacks" : "shared_fallbacks",
            MetricUnit::kCount, 1);
      }
      const auto caller_scans = std::exchange(ctx.scans, std::make_shared<plan::ScanContext>());
      auto* original_slot = Child(1);
      ARROW_ASSIGN_OR_RAISE(original_op_, build_original_(original_, original_slot, nullptr));
      if (profile() != nullptr && profile()->choices() != nullptr) {
        // The guard owns both child plans. Keep the retry edge separate from the
        // replacement used to hide abandoned operators in EXPLAIN ANALYZE.
        auto& choices = *profile()->choices();
        choices.retry_plan = original_slot;
        choices.retry_reason = choices.verification;
      }
      auto opened = original_op_->Open(ctx);
      if (opened.ok() && caller_scans != nullptr) {
        // Opening a shared build may itself retry with a new context.
        opened = caller_scans->KeepForFinish(ctx.scans);
      }
      if (!opened.ok()) {
        static_cast<void>(Close());
      }
      return opened;
    } catch (const std::bad_alloc&) {
      static_cast<void>(Close());
      return arrow::Status::OutOfMemory("out of memory opening a verified plan");
    }
  }

  ProfileNode* Child(std::size_t index) const {
    return profile() == nullptr ? nullptr : profile()->Child(index);
  }

  void DiscardOutput() {
    output_.reset();
    next_ = 0;
  }

  // SharedPartitionTopN admits only sort types for which RangeEquals agrees with the comparator.
  static bool HasAdjacentTie(const arrow::RecordBatch& rows, const arrow::RecordBatch* previous,
                             std::span<const int> keys) {
    for (int64_t i = 0; i < rows.num_rows(); ++i) {
      const auto* prior = i == 0 ? previous : &rows;
      if (prior == nullptr) {
        continue;
      }
      const int64_t at = i == 0 ? prior->num_rows() - 1 : i - 1;
      if (std::ranges::all_of(keys, [&](int key) {
            return prior->column(key)->RangeEquals(at, at + 1, i, *rows.column(key));
          })) {
        return true;
      }
    }
    return false;
  }

  // The planner admits a blocking sort. Keep its final batches until every expression and scan
  // has succeeded: a failure even in a later projected batch can then retry without mixing rows.
  arrow::Result<bool> Collect(Operator& fast, ExecContext& run) {
    ARROW_RETURN_NOT_OK(fast.Open(run));
    auto& output = output_.emplace(OutputAllocator(run.pool));
    int64_t retained_bytes = 0;
    int64_t verified = 0;
    while (true) {
      ARROW_ASSIGN_OR_RAISE(auto batch, fast.Next());
      if (batch.end()) {
        return true;
      }
      ARROW_ASSIGN_OR_RAISE(auto rows, Materialize(batch, run.pool));
      if (rows->num_rows() == 0) {
        continue;
      }
      if (order_) {
        const int64_t take = order_->limit - verified;
        if (HasAdjacentTie(*rows, output.empty() ? nullptr : output.back().get(), order_->keys)) {
          Verification("order_tie");
          return false;
        }
        verified += rows->num_rows();
        if (take <= 0) {
          continue;  // the extra row has served as the boundary check
        }
        if (rows->num_rows() > take) {
          rows = rows->Slice(0, take);
        }
      }
      // The original group calls its outputs key0, key1, ...; the late scan names the table
      // fields. Preserve the operator schema, also for callers outside the SQL session.
      rows = arrow::RecordBatch::Make(schema_, rows->num_rows(), rows->columns());
      const int64_t bytes = arrow::util::TotalBufferSize(*rows);
      constexpr int64_t kEntryBytes = sizeof(std::shared_ptr<arrow::RecordBatch>);
      if (bytes > plan::kMaxSharedResultBytes - retained_bytes - kEntryBytes) {
        Verification("retention_limit");
        return false;
      }
      // The sort already allocated its result buffers from the query pool. Count their sizes
      // toward the result cap; only the vector's storage needs a new allocation from the pool.
      retained_bytes += bytes + kEntryBytes;
      output.push_back(std::move(rows));
    }
  }

  arrow::Result<bool> Verify(Operator& fast, const ExecContext& ctx) {
    // A retry can reuse the same bindings. Keep the candidate's reads private through
    // final scan validation, including reads from any retained shared producers.
    PartReads reads;
    ExecContext run = ctx;
    run.knob_reads = &reads;
    run.scans = std::make_shared<plan::ScanContext>();
    const auto kept = KeyTableNoBadAlloc([&] { return Collect(fast, run); });
    const auto closed = fast.Close();
    if (!closed.ok() || !kept.ok() || !*kept) {
      if (!kept.ok() || !closed.ok()) {
        const auto* shared = dynamic_cast<const SharedBuildsOperator*>(&fast);
        if (kept.status().IsOutOfMemory() || closed.IsOutOfMemory()) {
          Verification("candidate_oom");
        } else if (shared != nullptr && !shared->guard_refusal().empty()) {
          Verification(shared->guard_refusal());
        } else {
          Verification("candidate_error");
        }
      }
      return false;
    }
    ARROW_RETURN_NOT_OK(FinishScans(run));
    if (ctx.scans != nullptr) {
      ARROW_RETURN_NOT_OK(ctx.scans->KeepForFinish(std::move(run.scans)));
    }
    reads.Commit(ctx.knob_reads);
    return true;
  }

  arrow::Result<bool> TryCandidate(const ExecContext& ctx) {
    auto fast = std::move(first_);
    if (fast == nullptr) {
      auto built = KeyTableNoBadAlloc([&] {
        return build_fast_(fast_, proof_ == Proof::kSharedGroups ? profile() : Child(0), nullptr);
      });
      if (built.ok()) {
        fast = *std::move(built);
      } else if (built.status().IsOutOfMemory()) {
        Verification("candidate_oom");
      }
      if (fast == nullptr && (proof_ == Proof::kSharedGroups || build_fast_ == build_)) {
        return false;
      }
    }
    if (fast != nullptr) {
      const auto kept = KeyTableNoBadAlloc([&] { return Verify(*fast, ctx); });
      if (kept.ok() && *kept) {
        return true;
      }
      if (!kept.ok()) {
        // Final scan validation can fail after the candidate itself closed cleanly.
        Verification(kept.status().IsOutOfMemory() ? "candidate_oom" : "candidate_error");
      }
      const auto* shared = dynamic_cast<const SharedBuildsOperator*>(fast.get());
      if (proof_ == Proof::kSharedGroups || shared == nullptr || !shared->UsedCombinedDomains()) {
        const std::string_view shape =
            shared == nullptr ? "no_shared_build" : "independent_domains";
        TraceChoice(profile(), "runtime", "guard_retry", plan::TraceOutcome::kSkipped,
                    proof_ == Proof::kSharedGroups ? "shared_groups" : shape);
        return false;
      }
    }
    // Widening can exhaust the budget in the consumer, or reach EOF before proving which
    // scans were needed. Drop that attempt, including any buffered prefix, and keep the
    // deferred lookup while retrying the independent per-value aggregates.
    const bool built = fast != nullptr;
    if (auto* slot = profile(); slot != nullptr && slot->choices() != nullptr) {
      auto reason = slot->choices()->verification;
      if (reason.empty()) {
        reason = built ? "candidate_failed" : "combined_build_failed";
      }
      TraceChoice(slot, "runtime", "guard", plan::TraceOutcome::kRejected, reason,
                  {{"combined", true}});
      TraceChoice(slot, "runtime", "guard_retry", plan::TraceOutcome::kApplied,
                  "independent_groups", {{"combined_built", built}});
    }
    fast.reset();
    DiscardOutput();
    ProfileNode* retry = Child(0);
    if (retry != nullptr) {
      retry->AddNoThrow("shared_fallbacks", MetricUnit::kCount, 1);
      retry = retry->Child(retry->children().size());
    }
    Verification("independent_failed");
    ARROW_ASSIGN_OR_RAISE(auto independent, build_(fast_, retry, nullptr));
    ARROW_ASSIGN_OR_RAISE(const bool verified, Verify(*independent, ctx));
    // A failed independent attempt still falls through to the original plan in Start.
    // Link the guard to the independent aggregates only when they supply its result.
    if (verified && profile() != nullptr && profile()->choices() != nullptr) {
      auto& choices = *profile()->choices();
      choices.retry_plan = retry;
      choices.retry_reason = "independent_groups";
    }
    return verified;
  }

  Proof proof_;
  plan::LogicalPlan fast_;
  plan::LogicalPlan original_;
  DimensionPlanBuilder build_;
  DimensionPlanBuilder build_fast_;
  DimensionPlanBuilder build_original_;
  std::shared_ptr<arrow::Schema> schema_;
  std::unique_ptr<Operator> first_;
  std::optional<plan::SharedPartitionOrder> order_;
  std::unique_ptr<Operator> original_op_;
  std::optional<ExecContext> ctx_;
  bool finish_fallback_ = false;
  bool started_ = false;
  using OutputAllocator = arrow::stl::allocator<std::shared_ptr<arrow::RecordBatch>>;
  std::optional<std::vector<std::shared_ptr<arrow::RecordBatch>, OutputAllocator>> output_;
  std::size_t next_ = 0;
};

// Both transformations can change the arrival order of tied rows. Compare one row
// beyond the requested window before returning the candidate's original limit.
bool RequestBoundaryRow(plan::LogicalPlan& fast, const plan::SharedPartitionOrder& order,
                        plan::PlannerTrace* trace) {
  const auto candidate_order = plan::SharedPartitionTopN(fast, trace);
  if (!candidate_order || candidate_order->limit != order.limit ||
      candidate_order->keys != order.keys) {
    return false;
  }
  auto project = std::get<plan::ProjectNode>(*fast.root);
  auto limit = std::get<plan::LimitNode>(*project.input);
  // SharedPartitionTopN rejected INT64_MAX, so incrementing is safe. If the widened plan's
  // limit is INT64_MAX, its sharing search can decline and leave the independent plan available.
  limit.limit = order.limit + 1;
  project.input = std::make_shared<plan::LogicalNode>(std::move(limit));
  fast.root = std::make_shared<plan::LogicalNode>(std::move(project));
  return true;
}

arrow::Result<std::unique_ptr<Operator>> MakeVerifiedPlan(
    Proof proof, plan::LogicalPlan fast, plan::LogicalPlan original, ProfileNode* profile,
    DimensionPlanBuilder build, DimensionPlanBuilder build_fast,
    DimensionPlanBuilder build_original, SharedPlanGuard guard,
    std::optional<plan::SharedPartitionOrder> order, plan::PlannerTrace* trace) {
  // This throwaway tree supplies the output schema only. Honor the policy without
  // crediting a sharing opportunity that may exist only in the unused fallback.
  auto read = std::exchange(original.shared_subplans.read, nullptr);
  ARROW_ASSIGN_OR_RAISE(auto ordinary, build(original, nullptr, nullptr));
  original.shared_subplans.read = std::move(read);
  auto schema = ordinary->output_schema();
  ordinary.reset();
  ProfileNode* child = profile;
  if (profile != nullptr && proof == Proof::kUniqueDimension) {
    profile->set_name("DeferredDimensionJoin");
    profile->set_detail("verify unique, non-NULL surrogate and business keys");
    child = profile->Child(0);
  }
  if (build_fast == nullptr) {
    build_fast = build;
  }
  const auto candidate = [&] -> arrow::Result<std::unique_ptr<Operator>> {
    ARROW_ASSIGN_OR_RAISE(auto op, build_fast(fast, child, trace));
    if (op != nullptr && !SameTypes(*schema, *op->output_schema())) {
      return arrow::Status::Invalid("deferred dimension join candidate has incompatible types");
    }
    return op;
  };
  auto first = KeyTableNoBadAlloc(candidate);
  // Stopping the live planner declines the whole preview, including any planning fallback.
  if (!first.ok() && !first.status().IsCancelled() && proof == Proof::kUniqueDimension &&
      build_fast != build) {
    DeclineGuard(profile, "combined_build_failed");
    build_fast = build;
    first = KeyTableNoBadAlloc(candidate);
  }
  if (first.status().IsCancelled()) {
    return first.status();
  }
  if (proof == Proof::kSharedGroups) {
    if (first.ok() && !*first) {
      DeclineGuard(profile, "no_shared_partition");
      return build(original, profile, trace);
    }
    if (profile != nullptr) {
      if (guard == SharedPlanGuard::kParallelReaders) {
        profile->set_name("ParallelSharedReaders");
        profile->set_detail("read a shared aggregate in ordered ranges");
      } else if (guard == SharedPlanGuard::kJoinedInput) {
        profile->set_name("SharedJoinedInput");
        profile->set_detail("materialize a join shared by multiple consumers");
      } else {
        profile->set_name("SharedGroupPartitions");
        profile->set_detail("scan once with independent grouped sums");
      }
    }
  }
  if (!first.ok()) {
    // An optional physical shape may cost more to construct than the ordinary tree.
    if (profile == nullptr) {
      return build_original(original, nullptr, trace);
    }
    DeclineGuard(profile, "candidate_build_failed");
    ARROW_ASSIGN_OR_RAISE(auto fallback, build_original(original, profile->Child(1), trace));
    profile->set_detail("original plan after planning fallback");
    return std::make_unique<ProfiledOperator>(std::move(fallback), profile);
  }
  auto guarded = std::make_unique<VerifiedPlanOperator>(
      proof, std::move(fast), std::move(original), build, build_fast, build_original,
      std::move(schema), *std::move(first), std::move(order));
  if (profile == nullptr) {
    return guarded;
  }
  guarded->set_profile(profile);
  return std::make_unique<ProfiledOperator>(std::move(guarded), profile);
}

}  // namespace

arrow::Result<std::unique_ptr<Operator>> MakeDeferredDimensionJoin(
    plan::LogicalPlan fast, plan::LogicalPlan original, ProfileNode* profile,
    DimensionPlanBuilder build, DimensionPlanBuilder build_fast, plan::PlannerTrace* trace,
    DimensionPlanBuilder build_original) {
  if (build_original == nullptr) {
    build_original = build;
  }
  auto order = plan::FullyOrderedJoin(original) == nullptr
                   ? plan::SharedPartitionTopN(original, trace)
                   : std::nullopt;
  if (order && !RequestBoundaryRow(fast, *order, trace)) {
    DeclineGuard(profile, "boundary_row_unavailable");
    return build_original(original, profile, trace);
  }
  return MakeVerifiedPlan(Proof::kUniqueDimension, std::move(fast), std::move(original), profile,
                          build, build_fast, build_original, SharedPlanGuard::kNone,
                          std::move(order), trace);
}

arrow::Result<std::unique_ptr<Operator>> MakeGuardedSharedGroups(
    const plan::LogicalPlan& plan, ProfileNode* profile, DimensionPlanBuilder independent,
    DimensionPlanBuilder combined, SharedPlanGuard guard, bool require_unique_order,
    plan::PlannerTrace* trace) {
  auto fast = plan;
  std::optional<plan::SharedPartitionOrder> order;
  if (require_unique_order) {
    order = plan::SharedPartitionTopN(plan, trace);
    if (!order || !RequestBoundaryRow(fast, *order, trace)) {
      DeclineGuard(profile, "unique_order_unproved");
      return independent(plan, profile, trace);
    }
  }
  return MakeVerifiedPlan(Proof::kSharedGroups, std::move(fast), plan, profile, independent,
                          combined, independent, guard, std::move(order), trace);
}

}  // namespace antb1::exec
