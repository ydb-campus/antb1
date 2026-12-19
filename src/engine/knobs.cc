#include "knobs.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/result.h>
#include <arrow/status.h>

#include "antb1/common/knobs.h"
#include "antb1/engine/session.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/planner_trace.h"
#include "antb1/plan/stable_id.h"

namespace antb1::engine {
namespace {

using Binding = std::shared_ptr<const plan::ProbeRowFilterBinding>;

// Only split a shared input along a qualified path. All unqualified visits to the same input
// can reuse one copy, even when the number of paths through that input is exponential.
struct Targets {
  Binding local;
  std::map<std::size_t, Targets> inputs;
};

class ExecutionTree {
 public:
  ExecutionTree(Binding global, plan::PlannerTrace* trace)
      : global_(std::move(global)), trace_(trace) {}

  plan::LogicalNodePtr Annotate(const plan::LogicalNodePtr& node, const Targets* targets) {
    if (!node || (!global_ && targets == nullptr)) {
      return node;
    }
    if (targets == nullptr) {
      if (const auto it = copies_.find(node.get()); it != copies_.end()) {
        return it->second;
      }
    }
    auto inputs = plan::InputsOf(*node);
    bool changed = false;
    for (std::size_t i = 0; i < inputs.size(); ++i) {
      const Targets* child = nullptr;
      if (targets != nullptr) {
        const auto it = targets->inputs.find(i);
        if (it != targets->inputs.end()) {
          child = &it->second;
        }
      }
      auto input = Annotate(inputs[i], child);
      changed = changed || input != inputs[i];
      inputs[i] = std::move(input);
    }
    auto result = changed ? plan::WithInputs(*node, std::move(inputs)) : node;
    const auto& binding = targets != nullptr && targets->local ? targets->local : global_;
    if (binding && std::holds_alternative<plan::JoinNode>(*result)) {
      auto join = std::get<plan::JoinNode>(*result);
      join.probe_row_filter = binding;
      result = std::make_shared<const plan::LogicalNode>(std::move(join));
    }
    if (targets == nullptr) {
      copies_.emplace(node.get(), result);
    }
    if (trace_ != nullptr && result != node) {
      trace_->LinkExecutionCopy(node, result);
    }
    return result;
  }

 private:
  Binding global_;
  plan::PlannerTrace* trace_;
  std::unordered_map<const plan::LogicalNode*, plan::LogicalNodePtr> copies_;
};

}  // namespace

std::string_view KnobOutcomeName(KnobOutcome outcome) {
  switch (outcome) {
    case KnobOutcome::kApplied:
      return "applied";
    case KnobOutcome::kUnresolved:
      return "unresolved";
    case KnobOutcome::kAmbiguous:
      return "ambiguous";
    case KnobOutcome::kUnread:
      return "unread";
  }
  std::unreachable();
}

arrow::Result<plan::LogicalPlan> RunKnobs::Bind(const plan::LogicalPlan& chosen,
                                                std::span<const KnobSetting> settings,
                                                std::size_t attempt, plan::PlannerTrace* trace) {
  const auto run = report_.evaluations.empty() ? 1U : report_.evaluations.back().run + 1;
  reads_.resize(settings.size());
  Binding global;
  Targets root;
  std::optional<plan::PlanAddresses> addresses;
  std::vector<KnobEvaluation> evaluations;
  evaluations.reserve(settings.size());
  for (std::size_t i = 0; i < settings.size(); ++i) {
    const auto& setting = settings[i];
    const auto descriptor = std::ranges::find(KnobRegistry(), setting.id, &KnobDescriptor::id);
    const bool local = !setting.selector.empty();
    evaluations.push_back({.setting = i,
                           .site = descriptor->site,
                           .attempt = attempt,
                           .run = run,
                           .local = local,
                           .id = setting.id});
    if (!local) {
      reads_[i] = std::make_shared<std::atomic<bool>>(false);
      global = std::make_shared<const plan::ProbeRowFilterBinding>(plan::ProbeRowFilterBinding{
          .disabled = setting.value == KnobValue::kOff, .read = reads_[i]});
    }
  }
  for (auto& evaluation : evaluations) {
    if (!evaluation.local) {
      continue;
    }
    const auto& setting = settings[evaluation.setting];
    // A selector of another kind cannot be an owner, even if it matches several paths.
    if (!setting.selector.starts_with("Join:")) {
      evaluation.outcome = KnobOutcome::kUnresolved;
      continue;
    }
    if (!addresses) {
      addresses.emplace(chosen.root);
    }
    const auto match = addresses->Resolve(setting.selector);
    if (match.status == plan::AddressStatus::kAmbiguous) {
      evaluation.outcome = KnobOutcome::kAmbiguous;
      continue;
    }
    if (match.status != plan::AddressStatus::kResolved ||
        !std::holds_alternative<plan::JoinNode>(*match.node)) {
      evaluation.outcome = KnobOutcome::kUnresolved;
      continue;
    }
    auto* target = &root;
    for (const auto input : match.path) {
      target = &target->inputs[input];
    }
    if (target->local) {
      report_.usage_error = true;
      return arrow::Status::Invalid("duplicate settings for the same knob and operator");
    }
    auto& read = reads_[evaluation.setting];
    read = std::make_shared<std::atomic<bool>>(false);
    target->local = std::make_shared<const plan::ProbeRowFilterBinding>(
        plan::ProbeRowFilterBinding{.disabled = setting.value == KnobValue::kOff,
                                    .local = true,
                                    .read = read,
                                    .global = global});
  }
  report_.evaluations.insert(report_.evaluations.end(), evaluations.begin(), evaluations.end());
  ExecutionTree tree(std::move(global), trace);
  return plan::LogicalPlan{.root = tree.Annotate(chosen.root, &root), .output = chosen.output};
}

void RunKnobs::Finish(bool retained) {
  auto evaluations = std::span(report_.evaluations).last(reads_.size());
  for (auto& evaluation : evaluations) {
    const auto& read = reads_[evaluation.setting];
    evaluation.retained = retained;
    if (read && read->load(std::memory_order_relaxed)) {
      evaluation.outcome = KnobOutcome::kApplied;
    }
  }
}

arrow::Status CheckKnobs(KnobReport& report, bool strict) {
  if (strict && std::ranges::any_of(report.evaluations, [](const KnobEvaluation& evaluation) {
        return evaluation.retained && evaluation.outcome != KnobOutcome::kApplied;
      })) {
    report.strict_failure = true;
    return arrow::Status::Invalid("one or more settings were not applied (--knobs-strict)");
  }
  return arrow::Status::OK();
}

}  // namespace antb1::engine
