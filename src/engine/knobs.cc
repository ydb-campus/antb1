#include "knobs.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <memory>
#include <ranges>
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
#include "antb1/plan/knob_bindings.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/planner_trace.h"

namespace antb1::engine {
namespace {

using Binding = std::shared_ptr<const plan::ProbeRowFilterBinding>;

// Split only qualified visits to a shared input. All other visits can reuse one copy.
class ExecutionTree {
 public:
  ExecutionTree(std::span<const Binding> bindings, const plan::KnobBindings& matches,
                plan::PlannerTrace* trace)
      : bindings_(bindings),
        global_(matches.global ? bindings[*matches.global] : nullptr),
        trace_(trace) {}

  plan::LogicalNodePtr Annotate(const plan::LogicalNodePtr& node,
                                const plan::KnobTargets* targets) {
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
      auto input = Annotate(inputs[i], targets == nullptr ? nullptr : targets->Child(i));
      changed = changed || input != inputs[i];
      inputs[i] = std::move(input);
    }
    auto result = changed ? plan::WithInputs(*node, std::move(inputs)) : node;
    const auto& binding =
        targets != nullptr && targets->local ? bindings_[*targets->local] : global_;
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
  std::span<const Binding> bindings_;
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
  // Planning entries use run zero and can occur between two drains during a replan.
  std::size_t run = 1;
  for (const auto& evaluation : std::views::reverse(report_.evaluations)) {
    if (evaluation.run != 0) {
      run = evaluation.run + 1;
      break;
    }
  }
  first_ = report_.evaluations.size();
  const plan::KnobContext context{.settings = settings, .report = report_, .attempt = attempt};
  ARROW_ASSIGN_OR_RAISE(auto sharing,
                        plan::ResolveKnobs(chosen.root, KnobId::kSharedSubplans, context, run));
  const auto probe_first = report_.evaluations.size();
  ARROW_ASSIGN_OR_RAISE(auto matches,
                        plan::ResolveKnobs(chosen.root, KnobId::kProbeRowFilter, context, run));
  // The target tree uses absolute evaluation indices. Only entries from this drain get
  // new read flags, even when a replan appended another set of planning entries.
  reads_.resize(report_.evaluations.size());
  auto bound = chosen;
  if (sharing.global) {
    const auto index = *sharing.global;
    reads_[index] = std::make_shared<std::atomic<bool>>(false);
    bound.shared_subplans = {
        .disabled = settings[report_.evaluations[index].setting].value == KnobValue::kOff,
        .read = reads_[index]};
  }
  if (probe_first == reads_.size()) {
    return bound;
  }
  std::vector<Binding> bindings(reads_.size());
  const auto bind = [&](std::size_t index, Binding global) {
    const auto& evaluation = report_.evaluations[index];
    reads_[index] = std::make_shared<std::atomic<bool>>(false);
    bindings[index] =
        std::make_shared<const plan::ProbeRowFilterBinding>(plan::ProbeRowFilterBinding{
            .disabled = settings[evaluation.setting].value == KnobValue::kOff,
            .local = evaluation.local,
            .read = reads_[index],
            .global = std::move(global)});
  };
  if (matches.global) {
    bind(*matches.global, nullptr);
  }
  for (auto i = probe_first; i < reads_.size(); ++i) {
    const auto& evaluation = report_.evaluations[i];
    if (evaluation.local && evaluation.outcome == KnobOutcome::kUnread) {
      bind(i, matches.global ? bindings[*matches.global] : nullptr);
    }
  }
  ExecutionTree tree(bindings, matches, trace);
  bound.root = tree.Annotate(chosen.root, &matches.root);
  return bound;
}

void RunKnobs::Finish(bool retained) {
  for (auto i = first_; i < reads_.size(); ++i) {
    auto& evaluation = report_.evaluations[i];
    evaluation.retained = retained;
    if (reads_[i] && reads_[i]->load(std::memory_order_relaxed)) {
      evaluation.outcome = KnobOutcome::kApplied;
    }
  }
}

void RetainPlanning(KnobReport& report, std::size_t attempt) {
  for (auto& evaluation : report.evaluations) {
    if (evaluation.run == 0) {
      evaluation.retained = evaluation.attempt == attempt;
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
