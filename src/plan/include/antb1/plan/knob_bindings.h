#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <arrow/result.h>

#include "antb1/common/knobs.h"
#include "antb1/plan/logical_plan.h"

namespace antb1::plan {

enum class KnobOutcome : std::uint8_t { kApplied, kUnresolved, kAmbiguous, kUnread };

// Ordinals identify settings without disclosing selectors. Run 0 means planning. Execution
// runs start at 1 within each statement. Trial 0 is outside a speculative planner trial.
struct KnobEvaluation {
  std::size_t setting = 0;  // zero-based index in the caller's settings
  std::string_view site;
  std::size_t attempt = 0;
  std::size_t trial = 0;
  std::size_t run = 0;
  bool local = false;
  KnobId id = KnobId::kProbeRowFilter;
  KnobOutcome outcome = KnobOutcome::kUnread;
  bool retained = false;
};

struct KnobReport {
  std::vector<KnobEvaluation> evaluations;
  bool usage_error = false;
  bool strict_failure = false;
};

// One statement. The binder advances the attempt on a rebind. A saved tree retains its
// original attempt even when a speculative replan has appended more evaluations.
struct KnobContext {
  std::span<const KnobSetting> settings;
  KnobReport& report;
  std::size_t attempt = 1;
};

// One sparse tree per decision input. Index paths distinguish visits to a shared node.
// Indices into the report remain valid when another decision appends evaluations.
struct KnobTargets {
  std::optional<std::size_t> local;
  std::map<std::size_t, KnobTargets> inputs;

  [[nodiscard]] const KnobTargets* Child(std::size_t index) const;
};

struct KnobBindings {
  std::optional<std::size_t> global;
  KnobTargets root;
};

// Collect all matches before a site can consult any of them (ADR 0031). A syntactically valid
// selector can fail resolution. Two spellings naming the same occurrence are a usage error.
arrow::Result<KnobBindings> ResolveKnobs(const LogicalNodePtr& input, KnobId id,
                                         const KnobContext& context, std::size_t run);

}  // namespace antb1::plan
