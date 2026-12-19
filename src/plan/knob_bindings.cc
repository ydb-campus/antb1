#include "antb1/plan/knob_bindings.h"

#include <cstddef>
#include <optional>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/result.h>
#include <arrow/status.h>

#include "antb1/common/knobs.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/stable_id.h"

namespace antb1::plan {
namespace {

std::string_view OwnerPrefix(KnobScope scope) {
  switch (scope) {
    case KnobScope::kGlobalOrJoin:
      return "Join:";
    case KnobScope::kGlobalOrAggregate:
      return "Aggregate:";
    case KnobScope::kGlobal:
      return {};
  }
  std::unreachable();
}

bool IsOwner(KnobScope scope, const LogicalNode& node) {
  switch (scope) {
    case KnobScope::kGlobalOrJoin:
      return std::holds_alternative<JoinNode>(node);
    case KnobScope::kGlobalOrAggregate:
      return std::holds_alternative<AggregateNode>(node);
    case KnobScope::kGlobal:
      return false;
  }
  std::unreachable();
}

}  // namespace

const KnobTargets* KnobTargets::Child(std::size_t index) const {
  const auto it = inputs.find(index);
  return it == inputs.end() ? nullptr : &it->second;
}

arrow::Result<KnobBindings> ResolveKnobs(const LogicalNodePtr& input, KnobId id,
                                         const KnobContext& context, std::size_t run) {
  const auto& descriptor = KnobInfo(id);
  const auto kind = OwnerPrefix(descriptor.scope);
  KnobBindings result;
  std::optional<PlanAddresses> addresses;
  std::vector<KnobEvaluation> pending;
  auto& report = context.report;
  for (std::size_t i = 0; i < context.settings.size(); ++i) {
    const auto& setting = context.settings[i];
    if (setting.id != id) {
      continue;
    }
    const auto index = report.evaluations.size() + pending.size();
    pending.push_back({.setting = i,
                       .site = descriptor.site,
                       .attempt = context.attempt,
                       .run = run,
                       .local = !setting.selector.empty(),
                       .id = id});
    if (setting.selector.empty()) {
      result.global = index;
      continue;
    }
    // A selector of another kind cannot be an owner, even if it matches several paths.
    if (kind.empty() || !setting.selector.starts_with(kind)) {
      pending.back().outcome = KnobOutcome::kUnresolved;
      continue;
    }
    if (!addresses) {
      addresses.emplace(input);
    }
    const auto match = addresses->Resolve(setting.selector);
    if (match.status == AddressStatus::kAmbiguous) {
      pending.back().outcome = KnobOutcome::kAmbiguous;
      continue;
    }
    if (match.status != AddressStatus::kResolved || !IsOwner(descriptor.scope, *match.node)) {
      pending.back().outcome = KnobOutcome::kUnresolved;
      continue;
    }
    auto* target = &result.root;
    for (const auto slot : match.path) {
      target = &target->inputs[slot];
    }
    if (target->local) {
      report.usage_error = true;
      return arrow::Status::Invalid("duplicate settings for the same knob and operator");
    }
    target->local = index;
  }
  report.evaluations.insert(report.evaluations.end(), pending.begin(), pending.end());
  return result;
}

}  // namespace antb1::plan
