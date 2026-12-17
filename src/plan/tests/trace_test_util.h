#pragma once

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "antb1/plan/planner_trace.h"

namespace antb1::plan::testing {

struct TraceRecorder final : PlannerTraceSink {
  std::vector<TraceEvent> events;

  void OnEvent(const TraceEvent& event) override { events.push_back(event); }

  [[nodiscard]] const TraceEvent* Find(std::string_view rule, std::string_view reason = {},
                                       uint64_t attempt = 0) const {
    for (const TraceEvent& event : events) {
      if (event.rule == rule && (reason.empty() || event.reason == reason) &&
          (attempt == 0 || event.attempt_id == attempt)) {
        return &event;
      }
    }
    return nullptr;
  }
};

inline std::optional<int64_t> Fact(const TraceEvent& event, std::string_view key) {
  for (const auto& fact : event.evidence) {
    if (fact.key == key) {
      return fact.value;
    }
  }
  return std::nullopt;
}

}  // namespace antb1::plan::testing
