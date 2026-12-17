#pragma once

#include <algorithm>
#include <string_view>

#include <gtest/gtest.h>

#include "antb1/exec/profile.h"

namespace antb1::exec::testing {

// Check recorded choices after workers have drained. Other choices and evidence may coexist.
inline void ExpectRuntimeChoice(const ProfileNode& profile, std::string_view rule,
                                std::string_view reason, plan::TraceOutcome outcome,
                                plan::PlannerTrace::Facts facts = {}) {
  ASSERT_NE(profile.choices(), nullptr);
  const auto matches = [&](const OperatorDecision& event) {
    if (event.phase != "runtime" || event.rule != rule || event.reason != reason ||
        event.outcome != outcome) {
      return false;
    }
    return std::ranges::all_of(facts, [&](const auto& wanted) {
      return std::ranges::any_of(event.evidence, [&](const auto& actual) {
        return actual.key == wanted.key && actual.value == wanted.value;
      });
    });
  };
  EXPECT_TRUE(std::ranges::any_of(profile.choices()->decisions, matches))
      << "Missing runtime decision or evidence for " << rule << " / " << reason;
}

}  // namespace antb1::exec::testing
