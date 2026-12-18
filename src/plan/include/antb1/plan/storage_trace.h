#pragma once

#include <cstdint>
#include <string_view>

#include "antb1/plan/planner_trace.h"

namespace antb1::plan {

// A statement-local table view reports planning decisions in their original scope. During
// Drain even inline scans use the bounded buffer. Detach the recorder before workers start
// and give it back only after they finish. Only the session thread changes modes.
class StorageTrace {
 public:
  StorageTrace(PlannerTrace& trace, uint64_t table_id) : trace_(&trace), table_id_(table_id) {
    choices_.selected_rule = trace.selected_rule();
  }
  [[nodiscard]] bool WantsDecision(std::string_view rule) const {
    if (trace_ == nullptr) {
      return selected_ && (choices_.selected_rule.empty() || choices_.selected_rule == rule);
    }
    return trace_->WantsStorage() && trace_->WantsDecision(rule);
  }
  void Decision(std::string_view phase, std::string_view rule, TraceOutcome outcome,
                std::string_view reason, PlannerTrace::Facts facts = {});
  void BeginDrain();
  void EndDrain(PlannerTrace& trace);

 private:
  void Emit(RecordedDecision decision);
  PlannerTrace* trace_;
  uint64_t table_id_;
  TraceChoices choices_;
  bool selected_ = false;
};

}  // namespace antb1::plan
