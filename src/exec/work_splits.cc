#include "work_splits.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string_view>

#include "antb1/common/check.h"
#include "antb1/common/int128.h"
#include "antb1/common/narrow.h"
#include "antb1/exec/profile.h"

namespace antb1::exec {
namespace {

std::size_t Ceiling(std::size_t value, std::size_t divisor) {
  return value == 0 ? 0 : 1 + ((value - 1) / divisor);
}

}  // namespace

bool ReducesLongestTask(std::size_t largest, std::size_t target) {
  // Recombining ranges takes another pass. Require at least a fifth less work
  // on the critical path before paying for it.
  return largest > 0 && target <= largest - Ceiling(largest, 5);
}

WorkSplitPlan PlanWorkSplits(std::span<const std::size_t> weights, std::span<std::size_t> counts,
                             std::size_t workers, bool pressure, ProfileNode* profile,
                             std::size_t minimum, std::size_t max_splits, std::size_t prefix) {
  ANTB1_CHECK(weights.size() == counts.size());
  ANTB1_CHECK(minimum > 0);
  ANTB1_CHECK(max_splits > 0);
  WorkSplitPlan plan;
  UInt128 total = 0;
  for (std::size_t i = 0; i < weights.size(); ++i) {
    counts[i] = weights[i] == 0 ? 0 : 1;
    plan.active += counts[i];
    plan.largest = std::max(plan.largest, weights[i]);
    total += weights[i];
  }
  if (plan.active > 0) {
    plan.mean = static_cast<std::size_t>(total / plan.active);
  }

  // Always split the current longest range, breaking ties in input order. If even
  // one longest range cannot shrink, splitting shorter ranges cannot help either.
  std::size_t longest = plan.largest;
  if (!pressure && plan.largest > prefix && plan.active < workers) {
    const auto remaining = [weights, prefix](std::size_t i) {
      return weights[i] - std::min(weights[i], prefix);
    };
    for (std::size_t slots = plan.active;; ++slots) {
      std::size_t at = 0;
      longest = prefix;
      for (std::size_t i = 0; i < weights.size(); ++i) {
        const auto size = prefix + Ceiling(remaining(i), counts[i]);
        if (size > longest) {
          longest = size;
          at = i;
        }
      }
      if (slots == workers || counts[at] >= max_splits || remaining(at) / minimum <= counts[at]) {
        break;
      }
      ++counts[at];
    }
    if (!ReducesLongestTask(plan.largest, longest)) {
      longest = plan.largest;
    }
    // Drop redundant tasks when several ranges tie and only some could be split.
    // Items completed in the first phase keep their original slot.
    for (std::size_t i = 0; i < weights.size(); ++i) {
      if (weights[i] > prefix) {
        counts[i] = Ceiling(remaining(i), longest - prefix);
        plan.extra += counts[i] - 1;
      }
    }
  }
  if (profile != nullptr) {
    const auto metric = [](std::size_t n) {
      return TryNarrow<int64_t>(n).value_or(std::numeric_limits<int64_t>::max());
    };
    profile->Max("work_active", MetricUnit::kCount, metric(plan.active));
    profile->Max("work_largest", MetricUnit::kCount, metric(plan.largest));
    profile->Max("work_mean", MetricUnit::kCount, metric(plan.mean));
    std::string_view reason = "no_reduction";
    if (pressure) {
      reason = "memory_pressure";
    } else if (plan.active >= workers) {
      reason = "no_spare_workers";
    } else if (plan.extra > 0) {
      reason = "spare_workers";
    }
    TraceChoice(profile, "runtime", "work_split",
                plan.extra > 0 ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected,
                reason,
                {{"workers", workers},
                 {"active", plan.active},
                 {"largest", plan.largest},
                 {"mean", plan.mean},
                 {"extra", plan.extra},
                 {"target", longest}});
  }
  return plan;
}

}  // namespace antb1::exec
