#pragma once

#include "antb1/common/json.h"
#include "antb1/plan/knob_bindings.h"
#include "antb1/plan/planner_trace.h"

namespace antb1::engine {

// ADR 0048. OnEvent receives decision evidence. OnStep borrows a private EXPLAIN
// document for the current plan. Return false to abandon the call. OnSetting
// reports preview evaluations before validation, separately from trace events.
// Callbacks may not reenter the session or throw.
class DebugListener : public plan::PlannerTraceSink {
 public:
  virtual bool OnStep(const plan::TraceEvent& step, const Json& document) = 0;
  virtual void OnSetting(const plan::KnobEvaluation& setting) = 0;
};

}  // namespace antb1::engine
