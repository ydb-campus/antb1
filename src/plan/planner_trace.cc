#include "antb1/plan/planner_trace.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/type.h>

#include "antb1/common/narrow.h"
#include "antb1/plan/explain.h"
#include "antb1/plan/join_kind.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/stable_id.h"
#include "antb1/plan/storage_trace.h"
#include "antb1/plan/types.h"

namespace antb1::plan {
namespace {

// Pipeline numbers identify repeated invocations of the same rule.
constexpr std::array<std::string_view, 30> kSteps{"",
                                                  "unnest",
                                                  "reassociate_left",
                                                  "simplify_filtered_left",
                                                  "filter_union",
                                                  "metadata_count",
                                                  "dependent_keys",
                                                  "limit_below_project",
                                                  "placement_policy",
                                                  "exchange_aggregates",
                                                  "rewrite_arithmetic",
                                                  "prune",
                                                  "push_group_filters",
                                                  "prune",
                                                  "check_dependencies",
                                                  "search_join_regions",
                                                  "prune",
                                                  "check_search",
                                                  "exchange_aggregates",
                                                  "prune",
                                                  "rewrite_union_aggregates",
                                                  "prefer_grouped_build",
                                                  "exchange_aggregates",
                                                  "aggregate_window",
                                                  "remove_self_membership",
                                                  "reassociate_null_rejected_left",
                                                  "reassociate_anti",
                                                  "scalar_on_build",
                                                  "prune",
                                                  "resolve_positions"};

int64_t Elapsed(std::chrono::steady_clock::time_point start, const PlannerTrace& trace) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(PlannerTrace::Now(&trace) - start)
      .count();
}

// Describe each column where it originates. A snapshot can reuse an input or replace the
// definition of the same id in another snapshot, so resolve forwarded ids via this node's inputs.
struct SnapshotColumns {
  TraceNode& out;
  bool full;

  void Define(ColumnId id, std::string type, std::string_view name,
              std::vector<ColumnId> sources = {}) const {
    if (id == kNoColumnId) {
      return;
    }
    std::erase(sources, kNoColumnId);
    if (sources.size() > 1) {
      std::set<ColumnId> seen;
      std::erase_if(sources, [&](ColumnId source) { return !seen.insert(source).second; });
    }
    out.definitions.push_back({.id = id,
                               .type = std::move(type),
                               .name = full ? std::string(name) : std::string{},
                               .sources = std::move(sources)});
  }

  void operator()(const ScanNode& node) const {
    if (full) {
      out.relation = node.table_name;
    }
    for (std::size_t i = 0; i < node.ids.size(); ++i) {
      const auto& field = *node.table->schema()->field(node.fields[i]);
      const auto type = FromArrow(*field.type());
      // Before pruning, a scan can include unsupported fields. Arrow's type text can itself
      // contain identifiers (e.g. nested field names), so never serialize it or the error.
      Define(node.ids[i], type.ok() ? ToString(*type) : "UNSUPPORTED", field.name());
    }
  }

  void operator()(const RowCountNode& node) const {
    if (full) {
      out.relation = node.table_name;
    }
    Define(node.id, ToString(LogicalType::kBigInt), "COUNT(*)");
  }

  void operator()(const ProjectNode& node) const {
    for (std::size_t i = 0; i < node.ids.size(); ++i) {
      const auto& column = node.columns[i];
      if (node.ids[i] != column.id) {
        Define(node.ids[i], ToString(column.type), column.name, {column.id});
      }
    }
  }

  void operator()(const ComputeNode& node) const {
    for (std::size_t i = 0; i < node.ids.size(); ++i) {
      const auto& expr = *node.exprs[i];
      std::vector<ColumnId> sources;
      CollectColumnIds(expr, sources);
      Define(node.ids[i], ToString(expr.type), expr.name, std::move(sources));
    }
  }

  void Aggregates(const std::vector<AggregateCall>& calls) const {
    for (const auto& call : calls) {
      if (!call.arg) {
        Define(call.id, ToString(call.type), "COUNT(*)");
        continue;
      }
      std::string name;
      if (full) {
        name = std::format("{}({}{})", ToString(call.kind),
                           call.kind == AggKind::kCountDistinct ? "DISTINCT " : "", call.arg->name);
      }
      Define(call.id, ToString(call.type), name, {call.arg->id});
    }
  }

  void Grouped(const auto& node) const {
    for (std::size_t i = 0; i < node.key_ids.size(); ++i) {
      const auto& key = node.keys[i];
      Define(node.key_ids[i], ToString(key.type), key.name, {key.id});
    }
    Aggregates(node.aggregates);
  }

  void operator()(const AggregateNode& node) const { Aggregates(node.aggregates); }
  void operator()(const GroupAggregateNode& node) const { Grouped(node); }
  void operator()(const GroupingSetsNode& node) const {
    Grouped(node);
    for (const auto& call : node.grouping) {
      std::vector<ColumnId> sources;
      sources.reserve(call.args.size());
      for (const auto index : call.args) {
        sources.push_back(node.keys[index].id);
      }
      Define(call.id, ToString(LogicalType::kBigInt), "GROUPING", std::move(sources));
    }
  }

  void operator()(const WindowNode& node) const {
    for (const auto& call : node.calls) {
      std::vector<ColumnId> sources;
      sources.reserve(call.arguments.size() + call.partition_by.size() + call.order_by.size());
      for (const auto& arg : call.arguments) {
        sources.push_back(arg.id);
      }
      for (const auto& key : call.partition_by) {
        sources.push_back(key.id);
      }
      for (const auto& key : call.order_by) {
        sources.push_back(key.column.id);
      }
      Define(call.id, ToString(call.type), call.name, std::move(sources));
    }
  }

  void SetColumns(const auto& node) const {
    for (std::size_t i = 0; i < node.ids.size(); ++i) {
      const auto& column = node.columns.front()[i];
      std::vector<ColumnId> sources;
      sources.reserve(node.columns.size());
      for (const auto& branch : node.columns) {
        sources.push_back(branch[i].id);
      }
      Define(node.ids[i], ToString(column.type), column.name, std::move(sources));
    }
  }

  void operator()(const UnionAllNode& node) const { SetColumns(node); }
  void operator()(const SetOperationNode& node) const { SetColumns(node); }

  // As in the physical planner, discard stale metadata if even one id is foreign.
  void Demand(const std::vector<ColumnId>& ids) const {
    if (std::ranges::all_of(ids,
                            [&](ColumnId id) { return std::ranges::contains(out.columns, id); })) {
      out.needed_above = ids;
    }
  }

  void operator()(const FilterNode& node) const {
    if (node.needed_above) {
      Demand(*node.needed_above);
    }
  }

  void operator()(const JoinNode& node) const {
    out.join = ToString(node.kind);
    out.build = ToString(node.build);
    out.estimate = node.estimate;
    if (!node.needed_above.empty()) {
      Demand(node.needed_above);
    }
    if (node.mark != kNoColumnId) {
      std::vector<ColumnId> sources;
      sources.reserve(node.keys.size() * 2);
      for (const auto& key : node.keys) {
        sources.push_back(key.left.id);
        sources.push_back(key.right.id);
      }
      for (const auto& expr : node.residual) {
        CollectColumnIds(*expr, sources);
      }
      Define(node.mark, ToString(LogicalType::kBoolean), "mark", std::move(sources));
    }
  }

  void operator()(const DependentJoinNode& node) const {
    if (node.mark != kNoColumnId) {
      std::vector<ColumnId> sources;
      if (node.membership) {
        sources = {node.membership->left.id, node.membership->right.id};
      }
      Define(node.mark, ToString(LogicalType::kBoolean), "mark", std::move(sources));
    }
  }

  void operator()(const SortNode& /*node*/) const {}
  void operator()(const LimitNode& /*node*/) const {}
};

}  // namespace

std::string_view ToString(TraceOutcome outcome) {
  switch (outcome) {
    case TraceOutcome::kApplied:
      return "applied";
    case TraceOutcome::kRejected:
      return "rejected";
    case TraceOutcome::kSkipped:
      return "skipped";
    case TraceOutcome::kUnchanged:
      return "unchanged";
    case TraceOutcome::kFailed:
      return "failed";
  }
  std::unreachable();
}

PlannerTrace::PlannerTrace(PlannerTraceSink& sink, PlannerTraceOptions options,
                           PlanningObserver* observer)
    : sink_(sink), options_(std::move(options)), observer_(observer) {
  if (options_.workload) {
    options_.plans = TracePlans::kNone;
    options_.full = false;
    if (options_.level == TraceLevel::kSearch) {
      options_.level = TraceLevel::kDecisions;
    }
  }
  scope_.query_id = options_.query_id;
  scope_.try_id = options_.try_id;
}

std::chrono::steady_clock::time_point PlannerTrace::Now(const PlannerTrace* trace) {
  return Clock::now() - (trace == nullptr ? Clock::duration{} : trace->paused_);
}

bool PlannerTrace::Checkpoint(std::string_view phase, int step, std::string_view rule,
                              const LogicalNodePtr& root, TraceOutcome outcome,
                              std::string_view reason, std::optional<int64_t> duration_ns) {
  if (!debugging() || stopped_) {
    return !stopped_;
  }
  TraceEvent event = scope_;
  event.phase = phase;
  event.step = step;
  event.rule = rule;
  event.outcome = outcome;
  event.reason = reason;
  event.duration_ns = duration_ns;
  return Pause(event, root);
}

bool PlannerTrace::Pause(TraceEvent& event, const LogicalNodePtr& root) {
  event.evidence_truncated = dropped_ != 0;
  const auto start = Clock::now();
  stopped_ = !observer_->Pause(event, root);
  paused_ += Clock::now() - start;
  return !stopped_;
}

void PlannerTrace::Emit(TraceEvent& event, bool terminal) {
  if (!terminal && events_ >= options_.max_events) {
    ++dropped_;
    return;
  }
  if (options_.workload) {
    event.node_id = 0;
    event.block_id = 0;
    // Allow only recorder metadata and flags. Even anonymous plan structure
    // and cardinalities stay out of the workload sidecar (ADR 0006).
    if (event.phase != "statement") {
      std::erase_if(event.evidence, [](const TraceNumber& fact) { return fact.key != "fallback"; });
    }
  }
  event.event_id = ++events_;
  sink_.OnEvent(event);
}

void PlannerTrace::Start() {
  stopped_ = false;
  paused_ = {};
  nodes_.clear();
  last_snapshot_.reset();
  node_count_ = events_ = dropped_ = trials_ = blocks_ = statement_ = attempts_ = runs_ = 0;
  saved_.reset();
  input_.reset();
  scope_ = {};
  scope_.query_id = options_.query_id;
  scope_.try_id = options_.try_id;
  start_ = Clock::now();
  Summary("statement", "start", TraceOutcome::kApplied, "requested",
          {{"level", std::to_underlying(options_.level)},
           {"plans", std::to_underlying(options_.plans)},
           {"full", options_.full},
           {"max_events", options_.max_events}});
  statement_ = events_;
  scope_.parent_id = statement_;
}

void PlannerTrace::Finish(bool ok) {
  TraceEvent event = scope_;
  event.parent_id = statement_;
  event.phase = "statement";
  event.rule = "finish";
  event.outcome = ok ? TraceOutcome::kApplied : TraceOutcome::kFailed;
  event.reason = ok ? "completed" : "failed";
  if (dropped_ != 0) {
    event.reason = "truncated";
  }
  event.duration_ns = Elapsed(start_, *this);
  event.evidence = {{"dropped", dropped_},
                    {"events", events_},
                    {"attempts", attempts_},
                    {"runs", runs_},
                    {"trials", trials_}};
  Emit(event, true);
  nodes_.clear();
  last_snapshot_.reset();
}

void PlannerTrace::BeginAttempt() {
  if (scope_.attempt_id != 0 && (!saved_ || saved_->id != scope_.attempt_id)) {
    Summary("planning", "attempt", TraceOutcome::kRejected, "superseded");
  }
  scope_.attempt_id = ++attempts_;
  scope_.parent_id = statement_;
  Summary("planning", "attempt", TraceOutcome::kApplied, "begin");
  scope_.parent_id = events_;
}

void PlannerTrace::BeginReplan() {
  saved_ = Attempt{.id = scope_.attempt_id, .parent = scope_.parent_id};
}

void PlannerTrace::EndReplan(bool accepted) {
  if (saved_ && scope_.attempt_id != saved_->id) {
    // Stamp the terminal event with the abandoned attempt's identity.
    const Attempt previous = *saved_;
    const Attempt replacement{.id = scope_.attempt_id, .parent = scope_.parent_id};
    if (accepted) {
      scope_.attempt_id = previous.id;
      scope_.parent_id = previous.parent;
    }
    Summary("planning", "attempt", TraceOutcome::kRejected, "superseded");
    const auto& kept = accepted ? replacement : previous;
    scope_.attempt_id = kept.id;
    scope_.parent_id = kept.parent;
  }
  saved_.reset();
}

void PlannerTrace::BeginRun() {
  scope_.run_id = ++runs_;
  run_parent_ = scope_.parent_id;
  Summary("execution", "run", TraceOutcome::kApplied, "begin");
  scope_.parent_id = events_;
}

void PlannerTrace::EndRun() {
  scope_.parent_id = run_parent_;
  scope_.run_id = 0;
}

uint64_t PlannerTrace::BeginBlock() { return std::exchange(scope_.block_id, ++blocks_); }

void PlannerTrace::EndBlock(uint64_t previous) { scope_.block_id = previous; }

void PlannerTrace::BeginTrial() {
  scope_.trial_id = ++trials_;
  Summary("sharing", "trial", TraceOutcome::kApplied, "begin");
}

void PlannerTrace::EndTrial(bool retained, const LogicalNodePtr& rejected) {
  // Search trials contain their own complete steps. Other trials run inside a
  // single pass, whose ordinary terminal event only describes the final tree.
  if (debugging() && scope_.step != 0) {
    if (retained) {
      retained_trial_ = scope_.trial_id;
    } else if (rejected) {
      Checkpoint("logical", scope_.step, kSteps[Narrow<std::size_t>(scope_.step)], rejected,
                 TraceOutcome::kRejected, "lost_consumer", Elapsed(step_start_, *this));
    }
  }
  const auto* reason = retained ? "retained" : "lost_consumer";
  Summary("sharing", "trial", retained ? TraceOutcome::kApplied : TraceOutcome::kRejected,
          stopped_ ? "cancelled" : reason);
  scope_.trial_id = 0;
  if (stopped_) {
    // A stop inside the trial unwinds the enclosing pass without calling EndStep.
    input_.reset();
    scope_.step = 0;
  }
}

void PlannerTrace::Summary(std::string_view phase, std::string_view rule, TraceOutcome outcome,
                           std::string_view reason, Facts facts) {
  const bool omitted = events_ >= options_.max_events;
  if (omitted) {
    ++dropped_;
    if (!debugging() ||
        (rule != "trial" && rule != "attempt" && rule != "winner" && rule != "region")) {
      return;
    }
  }
  TraceEvent event = scope_;
  event.phase = phase;
  event.rule = rule;
  event.outcome = outcome;
  event.reason = reason;
  for (const auto& fact : facts) {
    if (fact.key == "node_id") {
      event.node_id = Narrow<uint64_t>(fact.value);
    }
  }
  event.evidence = facts;
  if (omitted) {
    observer_->OnOmittedSummary(event);
  } else {
    Emit(event);
  }
}

bool PlannerTrace::Selected(std::string_view rule) const {
  return (options_.rule.empty() || options_.rule == rule) &&
         (options_.attempt_id == 0 || scope_.attempt_id == options_.attempt_id) &&
         (options_.trial_id == 0 || scope_.trial_id == options_.trial_id) &&
         (options_.region_id == 0 || scope_.region_id == options_.region_id);
}

void PlannerTrace::Decision(std::string_view phase, std::string_view rule, TraceOutcome outcome,
                            std::string_view reason, Facts facts) {
  if (WantsDecision(rule)) {
    Summary(phase, rule, outcome, reason, facts);
  }
}

void PlannerTrace::Search(std::string_view phase, std::string_view rule, TraceOutcome outcome,
                          std::string_view reason, Facts facts) {
  if (WantsSearch() && Selected(rule)) {
    Summary(phase, rule, outcome, reason, facts);
  }
}

void PlannerTrace::OperatorDecision(uint64_t id, std::string_view phase, std::string_view rule,
                                    TraceOutcome outcome, std::string_view reason,
                                    std::vector<TraceNumber> evidence, uint64_t occurrences) {
  if (!WantsOperators() || !Selected(rule)) {
    if (events_ >= options_.max_events && Selected(rule)) {
      ++dropped_;
    }
    return;
  }
  TraceEvent event = scope_;
  event.phase = phase;
  event.rule = rule;
  event.outcome = outcome;
  event.reason = reason;
  event.evidence = std::move(evidence);
  event.evidence.emplace_back("operator_id", id);
  event.evidence.emplace_back("occurrences", occurrences);
  Emit(event);
}

void TraceChoices::Record(std::string_view phase, std::string_view rule, TraceOutcome outcome,
                          std::string_view reason, PlannerTrace::Facts facts) noexcept {
  // A plan may open thousands of identical part operators. Group equal measurements
  // and bound distinct observations without retaining a worker's input or sink.
  constexpr std::size_t kMaxChoices = 128;
  if (!selected_rule.empty() && selected_rule != rule) {
    return;
  }
  try {
    const std::scoped_lock lock(mutex_);
    auto& records = decisions;
    for (auto& record : records) {
      if (record.rule == rule && record.phase == phase && record.reason == reason &&
          record.outcome == outcome &&
          std::ranges::equal(record.evidence, facts, [](const auto& a, const auto& b) {
            return a.key == b.key && a.value == b.value;
          })) {
        ++record.occurrences;
        return;
      }
    }
    if (records.size() == kMaxChoices) {
      dropped.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    records.push_back(
        {.phase = phase, .rule = rule, .outcome = outcome, .reason = reason, .evidence = facts});
  } catch (...) {
    dropped.fetch_add(1, std::memory_order_relaxed);
  }
}

bool PlannerTrace::WantsStorage() const {
  // Avoid creating table views for unrelated filters. Scope filters can start matching
  // later in the statement, e.g. on a replan, so check those at the decision site.
  constexpr auto kStorage = std::to_array<std::string_view>(
      {"override", "projection", "range_stats", "distinct_stats", "filtered_reader", "dictionary",
       "read_strategy", "validation"});
  return WantsDecisions() && !options_.workload &&
         (options_.rule.empty() || std::ranges::contains(kStorage, options_.rule));
}

void StorageTrace::Emit(RecordedDecision decision) {
  TraceEvent event = trace_->scope_;
  event.phase = decision.phase;
  event.rule = decision.rule;
  event.outcome = decision.outcome;
  event.reason = decision.reason;
  event.evidence = std::move(decision.evidence);
  event.evidence.emplace_back("table_id", table_id_);
  event.evidence.emplace_back("occurrences", decision.occurrences);
  trace_->Emit(event);
}

void StorageTrace::Decision(std::string_view phase, std::string_view rule, TraceOutcome outcome,
                            std::string_view reason, PlannerTrace::Facts facts) {
  if (!WantsDecision(rule)) {
    return;
  }
  if (trace_ == nullptr) {
    choices_.Record(phase, rule, outcome, reason, facts);
  } else if (trace_->events_ >= trace_->options_.max_events) {
    trace_->DroppedDecisions(1);
  } else {
    Emit({.phase = phase, .rule = rule, .outcome = outcome, .reason = reason, .evidence = facts});
  }
}

void StorageTrace::BeginDrain() {
  selected_ = trace_->WantsStorage() && trace_->WantsDecision(choices_.selected_rule);
  trace_ = nullptr;
}

void StorageTrace::EndDrain(PlannerTrace& trace) {
  // The recorder stays in the same attempt and run throughout Drain. Publish before
  // closing that scope, including on failure, so a retry cannot inherit these choices.
  trace_ = &trace;
  for (auto& decision : choices_.decisions) {
    Emit(std::move(decision));
  }
  choices_.decisions.clear();
  trace.DroppedDecisions(choices_.dropped.exchange(0));
}

uint64_t PlannerTrace::NodeId(const LogicalNodePtr& node) {
  if (!node) {
    return 0;
  }
  return OwnerId(node);
}

void PlannerTrace::LinkExecutionCopy(const LogicalNodePtr& original, const LogicalNodePtr& copy) {
  if (const auto it = nodes_.find(original); it != nodes_.end()) {
    nodes_.try_emplace(copy, it->second);
  }
}

uint64_t PlannerTrace::OwnerId(const WeakNode& node) {
  const WeakNode empty;
  if (!node.owner_before(empty) && !empty.owner_before(node)) {
    return 0;
  }
  if (const auto it = nodes_.find(node); it != nodes_.end()) {
    return it->second.id;
  }
  const uint64_t id = AllocateId();
  if (id != 0) {
    nodes_.emplace(node, Identity{.id = id});
  }
  return id;
}

uint64_t PlannerTrace::AllocateId() {
  if (node_count_ >= options_.max_events) {
    ++dropped_;
    return 0;
  }
  return ++node_count_;
}

struct PlannerTrace::SnapshotContext {
  StableIds ids;
  std::unordered_map<const LogicalNode*, uint64_t> visited;
};

uint64_t PlannerTrace::Snapshot(const LogicalNodePtr& node) {
  if (!node || options_.plans == TracePlans::kNone) {
    return 0;
  }
  if (!options_.full) {
    return SnapshotNode(node, nullptr);
  }
  // An unchanged root has the same bindings. For a new tree, compute once at the root
  // so dependent right inputs can see their outer columns. Never retain the tree.
  if (!last_snapshot_.owner_before(node) && !node.owner_before(last_snapshot_)) {
    return NodeId(node);
  }
  if (events_ >= options_.max_events) {
    ++dropped_;
    return 0;
  }
  last_snapshot_.reset();
  SnapshotContext context{.ids = ComputeStableIds(node)};
  const uint64_t id = SnapshotNode(node, &context);
  if (id != 0) {
    last_snapshot_ = node;
  }
  return id;
}

uint64_t PlannerTrace::SnapshotNode(const LogicalNodePtr& node, SnapshotContext* context) {
  if (!node) {
    return 0;
  }
  if (context != nullptr) {
    if (const auto it = context->visited.find(node.get()); it != context->visited.end()) {
      return it->second;
    }
  }
  if (NodeId(node) == 0) {
    return 0;
  }
  auto& identity = nodes_.find(node)->second;
  if (context == nullptr && identity.emitted) {
    return identity.id;
  }
  if (events_ >= options_.max_events) {
    ++dropped_;
    return 0;
  }
  TraceEvent event = scope_;
  event.phase = "snapshot";
  event.rule = "node";
  event.reason = "defined";
  event.outcome = TraceOutcome::kApplied;
  auto& data = event.node.emplace();
  data.kind = NodeName(*node);
  for (const auto& input : InputsOf(*node)) {
    const auto child = SnapshotNode(input, context);
    if (child == 0 && input) {
      return 0;
    }
    data.inputs.push_back(child);
  }
  if (context != nullptr) {
    if (const auto it = context->ids.find(node.get()); it != context->ids.end()) {
      data.stable_id = it->second;
    }
    // A changed outer binding can change a descendant even under an unaddressable
    // parent. Check child links as well as the digest, preserving earlier snapshots.
    for (const auto& definition : identity.definitions) {
      if (definition.stable_id == data.stable_id && definition.inputs == data.inputs) {
        identity.id = definition.id;
        context->visited.emplace(node.get(), identity.id);
        return identity.id;
      }
    }
    if (identity.emitted) {
      const auto next = AllocateId();
      if (next == 0) {
        return 0;
      }
      identity.id = next;
    }
    data.detail = ExplainNode(*node);
  }
  event.node_id = identity.id;
  data.columns = OutputIds(*node);
  std::visit(SnapshotColumns{.out = data, .full = options_.full}, *node);
  Emit(event);
  if (event.event_id == 0) {
    return 0;
  }
  identity.emitted = true;
  if (context != nullptr) {
    context->visited.emplace(node.get(), identity.id);
    identity.definitions.push_back({.id = identity.id,
                                    .stable_id = std::move(data.stable_id),
                                    .inputs = std::move(data.inputs)});
  }
  return identity.id;
}

void PlannerTrace::BeginStep(int step, const LogicalNodePtr& input) {
  retained_trial_ = 0;
  scope_.step = step;
  input_ = input;
  before_ = NodeId(input);
  if (step == 1) {
    TraceEvent event = scope_;
    event.phase = "logical";
    event.rule = "initial";
    event.reason = "bound";
    event.outcome = TraceOutcome::kApplied;
    event.after = Snapshot(input);
    if (event.after != 0) {
      before_ = event.after;
    }
    event.node_id = before_;
    Emit(event);
    // Keep the published trace's initial event on pass 1. In the debugger
    // the bound input is a distinct step before unnesting begins.
    if (!Checkpoint(event.phase, 0, event.rule, input, event.outcome, event.reason)) {
      input_.reset();
      scope_.step = 0;
      return;
    }
  }
  step_start_ = Now(this);
}

void PlannerTrace::EndStep(const LogicalNodePtr& output, std::string_view reason,
                           std::optional<TraceOutcome> outcome) {
  TraceEvent event = scope_;
  if (outcome != TraceOutcome::kSkipped) {
    event.duration_ns = Elapsed(step_start_, *this);
  }
  event.phase = "logical";
  event.rule = kSteps[Narrow<std::size_t>(event.step)];
  event.node_id = NodeId(output);
  // Exhausting the node table must never turn two unknown IDs into a match.
  const bool changed = input_.owner_before(output) || output.owner_before(input_);
  input_.reset();
  event.outcome = outcome.value_or(changed ? TraceOutcome::kApplied : TraceOutcome::kUnchanged);
  event.reason = changed ? "root_replaced" : "same_root";
  if (!reason.empty()) {
    event.reason = reason;
  }
  if (options_.plans == TracePlans::kAll ||
      (options_.plans == TracePlans::kChanged && (changed || event.step == 29))) {
    event.before = before_;
    event.after = Snapshot(output);
    if (event.after != 0) {
      event.node_id = event.after;
    }
  }
  Emit(event);
  if (debugging() && !stopped_) {
    if (retained_trial_ != 0) {
      event.trial_id = retained_trial_;
    }
    Pause(event, output);
  }
  scope_.step = 0;
}

void PlannerTrace::Skip(int step, const LogicalNodePtr& root, std::string_view reason) {
  BeginStep(step, root);
  EndStep(root, reason, TraceOutcome::kSkipped);
}

}  // namespace antb1::plan
