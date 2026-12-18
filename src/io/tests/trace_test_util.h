#pragma once

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "antb1/plan/storage_trace.h"

namespace antb1::io {

struct TraceRecorder final : plan::PlannerTraceSink {
  std::vector<plan::TraceEvent> events;

  void OnEvent(const plan::TraceEvent& event) override { events.push_back(event); }

  [[nodiscard]] const plan::TraceEvent* Find(std::string_view rule,
                                             std::string_view reason = {}) const {
    for (const auto& event : events) {
      if (event.phase == "storage" && event.rule == rule &&
          (reason.empty() || event.reason == reason)) {
        return &event;
      }
    }
    return nullptr;
  }
};

inline std::optional<int64_t> Fact(const plan::TraceEvent& event, std::string_view key) {
  for (const auto& fact : event.evidence) {
    if (fact.key == key) {
      return fact.value;
    }
  }
  return std::nullopt;
}

}  // namespace antb1::io
