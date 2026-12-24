#include "debug_history.h"

#include <algorithm>
#include <format>
#include <map>
#include <string_view>
#include <utility>

#include "antb1/engine/session.h"

namespace antb1::cli::tui {
namespace {
constexpr std::size_t kMaxEvidence = 128uz * 1024;

std::string Attributes(const Json& node) {
  const auto& name = node.at("name").text();
  std::string_view detail = node.at("detail").text();
  if (detail.starts_with(name) && (detail.size() == name.size() || detail[name.size()] == ' ')) {
    detail.remove_prefix(std::min(detail.size(), name.size() + 1));
  }
  std::string result(detail);
  if (const auto* part = node.find("per_part"); part != nullptr && part->boolean()) {
    result += " [per part]";
  }
  if (const auto* notes = node.find("notes")) {
    for (const auto& note : notes->array()) {
      result += std::format("  [{}]", note.text());
    }
  }
  return result;
}

void ReadTree(const Json& node, const std::string& path, const std::string& prefix, bool last,
              DebugTree& tree, std::vector<DebugTarget>& targets) {
  if (node.is_null()) {
    return;
  }
  const auto& name = node.at("name").text();
  const bool root = path.empty();
  const auto* branch = last ? "└─" : "├─";
  tree.push_back({.path = path,
                  .branch = root ? "" : prefix + branch,
                  .name = name,
                  .attributes = Attributes(node)});
  if (const auto* address = node.find("address");
      address != nullptr && address->text() != "unavailable") {
    for (const auto& knob : KnobRegistry()) {
      if ((knob.scope == KnobScope::kGlobalOrJoin && name == "Join") ||
          (knob.scope == KnobScope::kGlobalOrAggregate && name == "Aggregate")) {
        targets.push_back({.id = knob.id,
                           .selector = address->text(),
                           .label = name + path + " " + tree.back().attributes});
      }
    }
  }
  const auto& inputs = node.at("inputs").array();
  const auto* indent = last ? "  " : "│ ";
  const auto next = root ? "" : prefix + indent;
  for (std::size_t i = 0; i < inputs.size(); ++i) {
    ReadTree(inputs[i], std::format("{}/{}", path, i), next, i + 1 == inputs.size(), tree, targets);
  }
}

std::size_t Bytes(const DebugTree& tree) {
  std::size_t bytes = sizeof(DebugNode) * tree.size();
  for (const auto& node : tree) {
    bytes += node.path.size() + node.branch.size() + node.name.size() + node.attributes.size();
  }
  return bytes;
}

bool Transient(const plan::TraceEvent& event, std::string_view key) {
  if (key.ends_with("_ns") || key.ends_with("_id") || key == "elapsed" || key == "candidate_root" ||
      key == "node" || key.ends_with("_node")) {
    return true;
  }
  // Some rules use short names for trace identities. The same names can
  // denote real input positions elsewhere, e.g. compact_periods.reader.
  if (event.phase == "sharing") {
    return key == "dependency" || key == "representative" || key == "producer" ||
           key == "other_producer" || (event.rule == "protect" && key == "candidate") ||
           (event.rule == "fact_filter" && (key == "lookup" || key == "result")) ||
           (event.rule == "lookup_keys" && (key == "reader" || key == "result"));
  }
  if (event.phase == "dphyp" || event.phase == "cost") {
    return key == "failed_input" || key == "blocker_region" || key == "candidate" ||
           key == "left_candidate" || key == "right_candidate" || key == "dominated_by" ||
           key == "other";
  }
  return false;
}

std::size_t Bytes(const DebugTarget& target) {
  return sizeof(DebugTarget) + target.selector.size() + target.label.size();
}
}  // namespace

bool DebugStep::SamePass(const DebugStep& other) const {
  return event.attempt_id == other.event.attempt_id && event.trial_id == other.event.trial_id &&
         event.phase == other.event.phase && event.step == other.event.step &&
         event.rule == other.event.rule;
}

StepComparison DebugStep::Compare(const DebugStep& other) const {
  // Pass metadata is always retained and trees are stored whole or omitted.
  // Only the evidence text can be partial, so compare it only when complete.
  if (!SamePass(other) || event.outcome != other.event.outcome ||
      event.reason != other.event.reason || (tree && other.tree && *tree != *other.tree)) {
    return StepComparison::kDifferent;
  }
  if (truncated || other.truncated || !tree || !other.tree) {
    return StepComparison::kTruncated;
  }
  return evidence == other.evidence ? StepComparison::kSame : StepComparison::kDifferent;
}

RestartTarget::RestartTarget(Restart mode, std::vector<DebugStep> previous, std::size_t selected) {
  if (mode == Restart::kSelected && selected < previous.size()) {
    for (std::size_t i = 0; i <= selected; ++i) {
      if (previous[i].SamePass(previous[selected])) {
        ++occurrence_;
      }
    }
    previous_.push_back(std::move(previous[selected]));
  } else if (mode == Restart::kDivergence) {
    previous_ = std::move(previous);
  }
}

std::string_view RestartTarget::Visit(const DebugStep& step) {
  if (!seeking()) {
    return {};
  }
  std::string_view message;
  if (occurrence_ > 0) {
    if (!step.SamePass(previous_.front()) || --occurrence_ != 0) {
      return {};
    }
    message = "Selected pass";
  } else {
    // Drop each saved tree and its evidence as soon as the comparison moves past it.
    const auto saved = std::move(previous_[next_++]);
    switch (step.Compare(saved)) {
      case StepComparison::kDifferent:
        message = "First divergence";
        break;
      case StepComparison::kTruncated:
        message = "Comparison stopped at truncated evidence";
        break;
      case StepComparison::kSame:
        if (next_ < previous_.size()) {
          return {};
        }
        message = "No divergence in saved steps";
        break;
    }
  }
  previous_.clear();
  return message;
}

TreeChanges CompareTrees(const DebugTree& before, const DebugTree& after) {
  // Reserve exact occurrences first so an insertion cannot steal the match
  // belonging to a later identical sibling. Match remaining moves by content.
  using Key = std::pair<std::string_view, std::string_view>;
  std::map<Key, std::size_t> slots;
  for (std::size_t i = 0; i < before.size(); ++i) {
    slots.emplace(Key{before[i].name, before[i].path}, i);
  }
  TreeChanges diff;
  diff.marks.assign(after.size(), Change::kNew);
  std::vector<bool> used(before.size());
  for (std::size_t i = 0; i < after.size(); ++i) {
    const auto& node = after[i];
    const auto it = slots.find({node.name, node.path});
    if (it != slots.end() && before[it->second].attributes == node.attributes) {
      used[it->second] = true;
      diff.marks[i] = Change::kSame;
    }
  }
  std::map<Key, std::vector<std::size_t>> unmatched;
  for (std::size_t i = 0; i < before.size(); ++i) {
    if (!used[i]) {
      unmatched[{before[i].name, before[i].attributes}].push_back(i);
    }
  }
  for (std::size_t i = 0; i < after.size(); ++i) {
    if (diff.marks[i] == Change::kNew) {
      auto& matches = unmatched[{after[i].name, after[i].attributes}];
      if (!matches.empty()) {
        used[matches.back()] = true;
        matches.pop_back();
        diff.marks[i] = Change::kMoved;
      }
    }
  }
  for (std::size_t i = 0; i < after.size(); ++i) {
    const auto it = slots.find({after[i].name, after[i].path});
    if (diff.marks[i] == Change::kNew && it != slots.end() && !used[it->second]) {
      used[it->second] = true;
      diff.marks[i] = Change::kChanged;
    }
  }
  for (std::size_t i = 0; i < before.size(); ++i) {
    if (!used[i]) {
      diff.removed.push_back(before[i].name + " " + before[i].attributes);
    }
  }
  return diff;
}

void DebugHistory::OnSetting(const plan::KnobEvaluation& setting) {
  const bool pending = setting.run != 0 && setting.outcome == plan::KnobOutcome::kUnread;
  const auto line =
      std::format("{} [{}]  {}  {}\n", KnobName(setting.id), setting.setting + 1,
                  setting.local ? "local" : "global",
                  pending ? "pending execution" : engine::KnobOutcomeName(setting.outcome));
  if (line.size() + summary_.size() + pending_.size() <= std::min(kMaxEvidence, remaining_)) {
    summary_ += line;
  } else {
    dropped_ = truncated = true;
  }
}

void DebugHistory::OnEvent(const plan::TraceEvent& event) {
  if (event.reason == "truncated") {
    truncated = true;
  }
  if (event.outcome == plan::TraceOutcome::kRejected && event.reason != "cancelled" &&
      (event.rule == "trial" || event.rule == "attempt")) {
    for (auto& step : steps) {
      if (step.event.attempt_id == event.attempt_id &&
          (event.rule == "attempt" || step.event.trial_id == event.trial_id)) {
        step.rejected = true;
      }
    }
  }
  const bool summary = event.rule == "winner" || event.rule == "region";
  if (event.phase == "statement" || event.phase == "logical" || (dropped_ && !summary)) {
    return;
  }
  std::string line = std::format("{}.{}  {}  {}\n", event.phase, event.rule,
                                 plan::ToString(event.outcome), event.reason);
  for (const auto& fact : event.evidence) {
    if (!Transient(event, fact.key)) {
      line +=
          std::format("  {} = {}\n", fact.key, fact.value < 0 ? "—" : std::to_string(fact.value));
    }
  }
  // Keep the winning cost and its alternatives visible even after thousands
  // of individual candidate comparisons have filled the detail pane.
  const auto capacity = std::min(kMaxEvidence, remaining_);
  if (line.size() + pending_.size() + summary_.size() >
      (summary ? capacity : capacity - (capacity / 8))) {
    dropped_ = truncated = true;
  } else {
    (summary ? summary_ : pending_) += line;
  }
}

bool DebugHistory::OnStep(const plan::TraceEvent& step, const Json& document) {
  if (step.phase == "logical" && step.step == 0) {
    for (const auto& target : targets) {
      remaining_ += Bytes(target);
    }
    targets.clear();
  }
  DebugTree nodes;
  std::vector<DebugTarget> selectors;
  ReadTree(document.at("plan"), "", "", true, nodes, selectors);
  // Keep the pass sequence even when detail is exhausted. Variable-size
  // evidence and node data belong only in the budgeted display fields.
  DebugStep record{.event = {.attempt_id = step.attempt_id,
                             .trial_id = step.trial_id,
                             .step = step.step,
                             .phase = step.phase,
                             .rule = step.rule,
                             .outcome = step.outcome,
                             .reason = step.reason,
                             .duration_ns = step.duration_ns},
                   .tree = {},
                   .evidence = std::exchange(summary_, {}) + std::exchange(pending_, {}),
                   .rejected = step.outcome == plan::TraceOutcome::kRejected,
                   .truncated = std::exchange(dropped_, false) || step.evidence_truncated};
  truncated |= record.truncated;
  remaining_ -= record.evidence.size();
  if (!steps.empty() && steps.back().tree && *steps.back().tree == nodes) {
    record.tree = steps.back().tree;
  } else {
    const auto bytes = Bytes(nodes);
    if (bytes <= remaining_) {
      remaining_ -= bytes;
      record.tree = std::make_shared<const DebugTree>(std::move(nodes));
      record.changed = true;
    } else {
      record.truncated = truncated = true;
      record.changed = steps.empty() || (step.outcome != plan::TraceOutcome::kSkipped &&
                                         step.outcome != plan::TraceOutcome::kUnchanged);
    }
  }
  for (auto& target : selectors) {
    const bool join = KnobInfo(target.id).scope == KnobScope::kGlobalOrJoin;
    if (join != (step.phase == "physical")) {
      continue;
    }
    const auto bytes = Bytes(target);
    if (bytes <= remaining_) {
      remaining_ -= bytes;
      targets.push_back(std::move(target));
    } else {
      record.truncated = truncated = true;
    }
  }
  steps.push_back(std::move(record));
  return !pause || pause();
}

}  // namespace antb1::cli::tui
