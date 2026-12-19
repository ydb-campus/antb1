#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <memory>
#include <span>
#include <vector>

#include <arrow/result.h>
#include <arrow/status.h>

#include "antb1/common/knobs.h"
#include "antb1/engine/session.h"
#include "antb1/plan/logical_plan.h"

namespace antb1::engine {

// One resolution per attempted drain, including conservative retries of the same tree. No
// report storage escapes to workers, only handles to the current run's read bits.
class RunKnobs {
 public:
  explicit RunKnobs(KnobReport& report) : report_(report) {}
  arrow::Result<plan::LogicalPlan> Bind(const plan::LogicalPlan& chosen,
                                        std::span<const KnobSetting> settings, std::size_t attempt,
                                        plan::PlannerTrace* trace);
  void Finish(bool retained);

 private:
  KnobReport& report_;
  std::size_t first_ = 0;
  std::vector<std::shared_ptr<std::atomic<bool>>> reads_;
};

// Only the attempt that supplied a successful plan contributes to strict mode.
void RetainPlanning(KnobReport& report, std::size_t attempt);
arrow::Status CheckKnobs(KnobReport& report, bool strict);

template <class Run>
auto RunWithKnobs(const plan::LogicalPlan& chosen, std::span<const KnobSetting> settings,
                  std::size_t attempt, KnobReport& report, plan::PlannerTrace* trace, Run run)
    -> decltype(run(chosen)) {
  if (settings.empty()) {
    return run(chosen);
  }
  const auto execute = [&]() -> decltype(run(chosen)) {
    if (std::ranges::none_of(settings, [](const KnobSetting& setting) {
          return KnobInfo(setting.id).phase == KnobPhase::kExecution;
        })) {
      return run(chosen);
    }
    RunKnobs knobs(report);
    ARROW_ASSIGN_OR_RAISE(auto bound, knobs.Bind(chosen, settings, attempt, trace));
    auto result = run(bound);
    knobs.Finish(result.ok());
    return result;
  };
  auto result = execute();
  if (result.ok()) {
    RetainPlanning(report, attempt);
  }
  return result;
}

}  // namespace antb1::engine
