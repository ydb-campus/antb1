#include "post_unnesting_search.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "antb1/plan/join_search_details.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/optimizer.h"
#include "antb1/plan/plan_options.h"
#include "antb1/plan/planner_trace.h"

#include "compute_safety.h"
#include "directed_join_search.h"
#include "dphyp.h"
#include "inner_join_search.h"
#include "join_memory.h"
#include "join_region.h"
#include "join_statistics.h"
#include "logical_plan_internal.h"

namespace antb1::plan {

// A two-way join (including one introduced by unnesting) and an ordinary
// ineligible input can keep their order. A provisional multi-way seed is
// different: if we cannot prove it safe, even keeping it could move a
// checked expression across a filter, or change which rows reach a LIMIT.
bool HasDeferredOrder(const LogicalNodePtr& node) {
  return HasJoinOrder(node, JoinOrderSource::kDeferred);
}

bool HasJoinOrder(const LogicalNodePtr& node, JoinOrderSource source) {
  const auto* join = std::get_if<JoinNode>(node.get());
  return (join != nullptr && join->order_source == source) ||
         std::ranges::any_of(InputsOf(*node), [source](const auto& child) {
           return child && HasJoinOrder(child, source);
         });
}

namespace {

using enum JoinSearchReason;

JoinSearchReason AggregateBarrier(const AggregateCall& call) {
  switch (call.kind) {
    case AggKind::kCountStar:
    case AggKind::kCount:
    case AggKind::kCountDistinct:
      return kNone;
    case AggKind::kMin:
    case AggKind::kMax:
    case AggKind::kSum:
    case AggKind::kAvg:
      // Checked accumulators can overflow before cancellation. A cast
      // feeding the aggregate must also pass the Compute check below.
      if (!call.arg) {
        return kOrderSensitiveAggregate;
      }
      if (call.arg->type == LogicalType::kDouble) {
        return kFloatingPointAggregate;
      }
      if (CanFailOnGroup(call)) {
        return kOverflowSensitiveAggregate;
      }
      return kNone;
    default:
      return kOrderSensitiveAggregate;
  }
}

// Changing batch and row order can expose a different error or affect which
// rows reach a consumer. Return the first failed proof at this boundary.
JoinSearchReason TraversalBarrier(const LogicalNodePtr& node, PlannerTrace* events) {
  const auto report = [&](JoinSearchReason reason, std::string_view proof,
                          TraceNumber slot = {"slot", -1}) {
    if (events != nullptr && events->WantsDecision("traversal_safety")) {
      events->Decision("dphyp", "traversal_safety",
                       reason == kNone ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                       reason == kNone ? proof : JoinSearchReasonName(reason),
                       {{"node_id", events->NodeId(node)}, slot});
    }
    return reason;
  };
  const auto aggregates = [&](const std::vector<AggregateCall>& calls) {
    for (std::size_t i = 0; i < calls.size(); ++i) {
      if (const auto reason = AggregateBarrier(calls[i]); reason != kNone) {
        return report(reason, {}, {"aggregate", i});
      }
    }
    return report(kNone, "safe_aggregates", {"aggregates", calls.size()});
  };
  if (const auto* group = std::get_if<GroupAggregateNode>(node.get())) {
    for (std::size_t i = 0; i < group->keys.size(); ++i) {
      if (group->keys[i].type == LogicalType::kDouble) {
        return report(kFloatingPointAggregate, {}, {"group_key", i});
      }
    }
    return aggregates(group->aggregates);
  }
  if (const auto* global = std::get_if<AggregateNode>(node.get())) {
    return aggregates(global->aggregates);
  }
  if (const auto* filter = std::get_if<FilterNode>(node.get())) {
    for (std::size_t i = 0; i < filter->predicates.size(); ++i) {
      if (!CanSkipPredicate(filter->predicates[i])) {
        return report(kUnsafeFilter, {}, {"predicate", i});
      }
    }
    return report(kNone, "safe_filter", {"predicates", filter->predicates.size()});
  }
  const auto check = [&](const std::vector<ExprPtr>& expressions, const LogicalNodePtr& input,
                         JoinSearchReason unsafe, JoinExpression site) {
    const bool residual = site == JoinExpression::kResidual;
    for (std::size_t i = 0; i < expressions.size(); ++i) {
      const auto proof = CheckJoinExpression(expressions[i], input, site, events);
      if (proof == ReorderProof::kVolatile || proof == ReorderProof::kUnsafe) {
        return report(proof == ReorderProof::kVolatile ? kVolatileExpression : unsafe, {},
                      {residual ? "residual" : "expression", i});
      }
    }
    return report(kNone, residual ? "safe_join" : "safe_compute",
                  {"expressions", expressions.size()});
  };
  if (const auto* compute = std::get_if<ComputeNode>(node.get())) {
    return check(compute->exprs, compute->input, kUnsafeCompute, JoinExpression::kCompute);
  }
  if (const auto* join = std::get_if<JoinNode>(node.get())) {
    const auto traits = Traits(join->kind);
    // Outside a fully proved region the sibling can fail. Changing the
    // probe pipeline could make PreparePhysicalJoins reverse a preserved
    // build, changing which input an empty build skips.
    if (join->build == BuildSide::kLeft && EmitsBuildRows(join->kind, join->build)) {
      return report(kPreservedBuild, {});
    }
    if (GuardedJoin(*join)) {
      return report(kGuardedJoin, {});
    }
    if (traits.single_match || traits.one_row) {
      return report(kScalarBarrier, {});
    }
    return check(join->residual, node, kUnsafeResidual, JoinExpression::kResidual);
  }
  if (std::holds_alternative<LimitNode>(*node)) {
    return report(kLimitBarrier, {});
  }
  if (std::holds_alternative<WindowNode>(*node)) {
    return report(kWindowBarrier, {});
  }
  if (std::holds_alternative<SetOperationNode>(*node)) {
    return report(kSetOperationBarrier, {});
  }
  // UNION ALL branches are independent. Sort without LIMIT drains its input.
  if (std::holds_alternative<ProjectNode>(*node) || std::holds_alternative<SortNode>(*node) ||
      std::holds_alternative<UnionAllNode>(*node)) {
    return report(kNone, "pass_through");
  }
  // An ordinary scan is a leaf, with no possible join below it.
  return std::holds_alternative<ScanNode>(*node) ? kOtherBarrier : report(kOtherBarrier, {});
}

// A provisional child's estimate can flip its parent's build side. In
// particular, an empty build can skip the other input. Check both subtrees,
// including branches that contain no provisional join of their own.
LogicalNodePtr UnsafeParentInput(const LogicalNodePtr& node, PlannerTrace* events) {
  if (std::holds_alternative<ScanNode>(*node)) {
    return nullptr;
  }
  if (const auto* join = std::get_if<JoinNode>(node.get());
      join != nullptr && (join->kind != JoinKind::kInner || join->keys.empty())) {
    return node;
  }
  if (TraversalBarrier(node, events) != kNone) {
    return node;
  }
  for (const auto& input : InputsOf(*node)) {
    if (auto unsafe = UnsafeParentInput(input, events)) {
      return unsafe;
    }
  }
  return nullptr;
}

// A direct projection and the join it covers have one extraction result.
// Carry the decision through those projections even with diagnostics off.
enum class RegionEntry { kStart, kCovered, kSingleInner };

// Only a fixed, lone INNER can keep its build without proving a local
// association. Visit must still validate each child separately.
bool CanKeepParent(const LogicalNodePtr& node, const JoinNode& join, RegionEntry entry,
                   PlannerTrace* events) {
  const auto report = [&](bool keep, std::string_view reason, const LogicalNodePtr& unsafe = {}) {
    if (events != nullptr && events->WantsDecision("keep_parent")) {
      const auto* child = std::get_if<JoinNode>(unsafe.get());
      events->Decision("dphyp", "keep_parent",
                       keep ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
                       {{"node_id", events->NodeId(node)},
                        {"failed_input", events->NodeId(unsafe)},
                        {"non_inner", child != nullptr && child->kind != JoinKind::kInner},
                        {"keyless", child != nullptr && child->keys.empty()}});
    }
    return keep;
  };
  if (entry != RegionEntry::kSingleInner) {
    return report(false, "not_single_inner");
  }
  if (join.order_source != JoinOrderSource::kFixed) {
    return report(false, "order_not_fixed");
  }
  if (join.keys.empty() || !join.residual.empty()) {
    return report(false, join.keys.empty() ? "no_keys" : "residual");
  }
  if (const auto unsafe = UnsafeParentInput(join.left, events)) {
    return report(false, "unsafe_left", unsafe);
  }
  if (const auto unsafe = UnsafeParentInput(join.right, events)) {
    return report(false, "unsafe_right", unsafe);
  }
  return report(true, "safe_inputs");
}

bool StartsRegion(LogicalNodePtr top) {
  while (const auto* alias = DirectProject(top)) {
    top = alias->input;
  }
  return std::holds_alternative<JoinNode>(*top);
}

// The observer follows only the unmodified input tree. It never constructs
// plans, reads estimates or runs a second search on a skipped branch.
struct SearchTrace {
  JoinSearchDetails& details;
  PlannerTrace* events;
  std::vector<std::size_t> path;
  // An exhausted region or a traversal barrier can suppress several siblings.
  // Remember its identity even when a region filter selects only the skipped one.
  LogicalNodePtr blocker;
  std::size_t blocking_region = 0;

  JoinRegionStats& Begin(const LogicalNodePtr& node) {
    auto& record = details.regions.emplace_back();
    record.id = details.regions.size();
    record.trial = details.trials;
    record.path = path;
    record.has_deferred_order = HasDeferredOrder(node);
    if (events != nullptr) {
      events->SetRegion(record.id);
    }
    return record;
  }

  // This is the local decision, before sharing can restart the trial or
  // a later failure can invalidate every replacement in this attempt.
  void End(const LogicalNodePtr& node, const JoinRegionStats& record) {
    if (events == nullptr) {
      return;
    }
    if (record.caused_fallback) {
      blocker = node;
      blocking_region = record.id;
    }
    if (!events->WantsDecision("region")) {
      events->SetRegion(0);
      return;
    }
    auto outcome = TraceOutcome::kRejected;
    if (record.stage == "inventory") {
      outcome = TraceOutcome::kSkipped;
    } else if (record.stage == "cost") {
      outcome = record.retained ? TraceOutcome::kApplied : TraceOutcome::kUnchanged;
    }
    events->Decision("dphyp", "region", outcome, JoinSearchReasonName(record.reason),
                     {{"node_id", events->NodeId(node)},
                      {"deferred", record.has_deferred_order},
                      {"fallback", record.caused_fallback},
                      {"blocker_node", record.stage == "inventory" ? events->NodeId(blocker) : 0},
                      {"blocker_region", record.stage == "inventory" ? blocking_region : 0},
                      {"inputs", record.inputs},
                      {"joins", record.joins},
                      {"hyperedges", record.hyperedges},
                      {"work", record.work},
                      {"pairs", record.pairs},
                      {"entries", record.entries},
                      {"initial_cost", record.initial_cost.value_or(-1)},
                      {"best_cost", record.best_cost.value_or(-1)},
                      {"initial_peak_bytes", record.initial_peak_bytes.value_or(-1)},
                      {"best_peak_bytes", record.best_peak_bytes.value_or(-1)}});
    events->SetRegion(0);
  }

  // Count the first structural join root per stopped branch. Do not count
  // its nested joins again or imply that a new order here would be legal.
  void Inventory(const LogicalNodePtr& node, JoinSearchReason reason, bool in_region = false) {
    if (!in_region && StartsRegion(node)) {
      auto& record = Begin(node);
      record.stage = "inventory";
      record.outcome = reason == kEarlierFallback ? "unvisited" : "blocked";
      record.reason = reason;
      if (auto region = ExtractJoinRegion(node, JoinRegionMode::kDirected)) {
        record.inputs = region->inputs.size();
        record.joins = region->joins.size();
      }
      End(node, record);
      return;
    }
    // At a declined parent, skip the joins already covered by its extraction.
    // A group, guarded join or other opaque input starts an independent branch.
    const auto* join = std::get_if<JoinNode>(node.get());
    const bool inside =
        in_region &&
        (DirectProject(node) != nullptr ||
         (join != nullptr && JoinRegionRejection(*join, JoinRegionMode::kDirected) == kNone));
    const auto inputs = InputsOf(*node);
    for (std::size_t i = 0; i < inputs.size(); ++i) {
      if (inputs[i]) {
        path.push_back(i);
        Inventory(inputs[i], reason, inside);
        path.pop_back();
      }
    }
  }

  void Fallback(JoinRegionStats& region) const {
    region.caused_fallback = true;
    details.fallback_stage = region.stage;
    details.fallback_reason = region.reason;
  }

  void Stop(const LogicalNodePtr& node, JoinSearchReason reason, bool deferred) {
    const auto count = details.regions.size();
    const bool join = std::holds_alternative<JoinNode>(*node);
    if (events != nullptr) {
      blocker = node;
      blocking_region = 0;
    }
    Inventory(node, kAncestorBarrier, join);
    if (!join && details.regions.size() == count) {
      return;  // A leaf or an operator with no join to hide.
    }
    details.barriers.push_back({.trial = details.trials,
                                .path = path,
                                .reason = reason,
                                .has_deferred_order = deferred,
                                .caused_fallback = deferred});
    if (events != nullptr && events->WantsDecision("barrier")) {
      events->Decision("dphyp", "barrier", TraceOutcome::kRejected, JoinSearchReasonName(reason),
                       {{"node_id", events->NodeId(node)}, {"fallback", deferred}});
    }
    if (deferred) {
      details.fallback_stage = "traversal";
      details.fallback_reason = reason;
    }
  }
};

struct RegionSearch {
  RowEstimates& estimates;
  int64_t ratio;
  const std::set<const LogicalNode*>& preserve;
  DPhypLimits limits;
  JoinSearchStats& stats;
  SearchTrace* trace;

  bool Protected(const LogicalNodePtr& node) const {
    if (preserve.contains(node.get())) {
      auto* events = trace != nullptr ? trace->events : nullptr;
      if (events != nullptr && events->WantsDecision("region_entry")) {
        events->Decision("dphyp", "region_entry", TraceOutcome::kRejected,
                         JoinSearchReasonName(kProtectedSharedInput),
                         {{"node_id", events->NodeId(node)}});
      }
      return true;
    }
    return std::ranges::any_of(InputsOf(*node),
                               [&](const auto& input) { return input && Protected(input); });
  }

  template <class Result>
  LogicalNodePtr Finish(const LogicalNodePtr& root, const Result& result, JoinRegionStats* record) {
    if (record != nullptr) {
      record->stage = result.search ? "search" : "eligibility";
      record->reason = result.reason;
      record->hyperedges = result.hyperedges;
      record->pairs = result.pairs;
      record->work = result.work;
      record->entries = result.entries;
      if (result.input_cost >= 0) {
        record->initial_cost = result.input_cost;
      }
      if (result.input_peak_bytes >= 0) {
        record->initial_peak_bytes = result.input_peak_bytes;
      }
    }
    if (!result.search) {
      return nullptr;
    }
    stats.pairs += result.pairs;
    stats.work += result.work;
    stats.entries += result.entries;
    JoinSearchReason reason = kNone;
    switch (*result.search) {
      case DPhypStatus::kComplete:
        ++stats.completed;
        if (result.root != root) {
          ++stats.changed;
        }
        if (record != nullptr) {
          record->stage = "cost";
          record->best_cost = result.best_cost;
          if (result.best_peak_bytes >= 0) {
            record->best_peak_bytes = result.best_peak_bytes;
          }
          record->retained = result.root != root;
          record->outcome = record->retained ? "reordered" : "unchanged";
          if (record->initial_peak_bytes && record->best_peak_bytes &&
              FitsJoinMemory(*record->initial_peak_bytes, limits.memory_limit) !=
                  FitsJoinMemory(*record->best_peak_bytes, limits.memory_limit)) {
            record->reason = kBetterMemoryFit;
          } else if (record->retained) {
            record->reason = kCheaperPlanFound;
          } else {
            record->reason =
                result.input_cost == result.best_cost ? kEqualCost : kInitialPlanCheaper;
          }
        }
        return result.root;
      case DPhypStatus::kVertexLimit:
        ++stats.vertex_limit;
        reason = kVertexLimit;
        break;
      case DPhypStatus::kWorkLimit:
        ++stats.work_limit;
        reason = kWorkLimit;
        break;
      case DPhypStatus::kMemoLimit:
        ++stats.memo_limit;
        reason = kMemoLimit;
        break;
      case DPhypStatus::kNoPlan:
        ++stats.no_plan;
        reason = kNoPlan;
        break;
    }
    if (record != nullptr) {
      record->reason = reason;
      record->outcome = reason == kNoPlan ? "no_plan" : "exhausted";
      trace->Fallback(*record);
    }
    return result.root;
  }

  // A null result is an ineligible region. Only then try smaller regions
  // below the boundary. A completed search or a budget stop owns the
  // whole region, including on a tie, so never re-search its subsets.
  LogicalNodePtr TryRegion(const LogicalNodePtr& node, JoinRegionStats* record,
                           RegionEntry& entry) {
    if (!preserve.empty() && Protected(node)) {
      if (record != nullptr) {
        record->reason = kProtectedSharedInput;
      }
      return nullptr;
    }
    bool oversized = false;
    auto* events = trace != nullptr ? trace->events : nullptr;
    auto region = ExtractJoinRegion(node, JoinRegionMode::kDirected, &oversized,
                                    record != nullptr ? &record->reason : nullptr, events);
    if (oversized) {
      ++stats.vertex_limit;
      if (record != nullptr) {
        record->outcome = "exhausted";
        trace->Fallback(*record);
      }
      return node;
    }
    if (!region) {
      return nullptr;
    }
    if (record != nullptr) {
      record->inputs = region->inputs.size();
      record->joins = region->joins.size();
    }
    const bool inner = std::ranges::all_of(
        region->joins, [](const RegionJoin& op) { return op.node().kind == JoinKind::kInner; });
    if (events != nullptr && events->WantsDecision("region_entry")) {
      const bool single = inner && region->joins.size() == 1;
      const std::string_view strategy = inner ? "inner" : "directed";
      events->Decision("dphyp", "region_entry",
                       single ? TraceOutcome::kSkipped : TraceOutcome::kApplied,
                       single ? "single_inner" : strategy,
                       {{"node_id", events->NodeId(node)},
                        {"inputs", region->inputs.size()},
                        {"joins", region->joins.size()}});
    }
    if (inner) {
      // One INNER has no alternative association. Repricing its build
      // from individual filter estimates can undo a better binder choice
      // when the filters are correlated (ADR 0044, J9 measurements).
      if (region->joins.size() == 1) {
        entry = RegionEntry::kSingleInner;
        if (record != nullptr) {
          record->reason = kSingleInner;
        }
        return nullptr;
      }
      return Finish(node, SearchInnerRegion(node, *region, estimates, ratio, limits, events),
                    record);
    }
    return Finish(node, SearchDirectedRegion(node, *region, estimates, ratio, limits, events),
                  record);
  }

  LogicalNodePtr Attempt(const LogicalNodePtr& node, RegionEntry& entry, bool by_id) {
    using Clock = std::chrono::steady_clock;
    auto* record = trace != nullptr ? &trace->Begin(node) : nullptr;
    const auto start = record != nullptr ? Clock::now() : Clock::time_point{};
    auto result = TryRegion(node, record, entry);
    if (record != nullptr) {
      record->search_ns =
          std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
    }
    // An aggregate reads by column id and defines a new output order. A
    // generated permutation would make Prune keep every build field alive.
    // Leave aliases, partial projections and the public result intact.
    const auto* restore = result && by_id ? DirectProject(result) : nullptr;
    const bool remove = restore != nullptr &&
                        std::ranges::equal(restore->columns, restore->ids, {}, &BoundColumn::id) &&
                        restore->ids.size() == OutputIds(*restore->input).size();
    if (record != nullptr) {
      auto* events = trace->events;
      if (events != nullptr && events->WantsDecision("descent")) {
        std::string_view reason = "check_boundary";
        if (record->caused_fallback) {
          reason = "fallback";
        } else if (result) {
          reason = remove ? "remove_permutation" : "region_owns_subsets";
        }
        events->Decision("dphyp", "descent",
                         result && !remove ? TraceOutcome::kSkipped : TraceOutcome::kApplied,
                         reason, {{"node_id", events->NodeId(node)}, {"by_id", by_id}});
      }
      trace->End(node, *record);
    }
    if (remove) {
      return restore->input;
    }
    return result;
  }

  LogicalNodePtr Stop(const LogicalNodePtr& node, JoinSearchReason reason) {
    stats.unproved_order = HasDeferredOrder(node);
    if (trace != nullptr) {
      trace->Stop(node, reason, stats.unproved_order);
    }
    return node;
  }

  LogicalNodePtr Visit(const LogicalNodePtr& node, RegionEntry entry = RegionEntry::kStart,
                       bool by_id = false) {
    auto* events = trace != nullptr ? trace->events : nullptr;
    if (stats.NeedsLegacyPlan()) {
      if (events != nullptr && events->WantsDecision("descent")) {
        events->Decision("dphyp", "descent", TraceOutcome::kSkipped, "earlier_fallback",
                         {{"node_id", events->NodeId(node)}});
      }
      if (trace != nullptr) {
        trace->Inventory(node, kEarlierFallback);
      }
      return node;
    }
    if (preserve.contains(node.get())) {
      return Stop(node, kProtectedSharedInput);
    }
    const bool project = DirectProject(node) != nullptr;
    const bool start = entry == RegionEntry::kStart;
    if (start) {
      entry = RegionEntry::kCovered;
    }
    if (start && StartsRegion(node)) {
      if (auto result = Attempt(node, entry, by_id && !project)) {
        return result;
      }
      ++stats.declined;
    }
    if (const auto reason = TraversalBarrier(node, events); reason != kNone) {
      return Stop(node, reason);
    }
    if (const auto* join = std::get_if<JoinNode>(node.get());
        join != nullptr && HasDeferredOrder(node) && !CanKeepParent(node, *join, entry, events)) {
      return Stop(node, kDeclinedParent);
    }
    const bool child_by_id = std::holds_alternative<AggregateNode>(*node) ||
                             std::holds_alternative<GroupAggregateNode>(*node) ||
                             (by_id && (std::holds_alternative<FilterNode>(*node) ||
                                        std::holds_alternative<ComputeNode>(*node) ||
                                        std::holds_alternative<SortNode>(*node)));
    auto inputs = InputsOf(*node);
    bool changed = false;
    for (std::size_t i = 0; i < inputs.size(); ++i) {
      auto& input = inputs[i];
      if (input) {
        if (trace != nullptr) {
          trace->path.push_back(i);
        }
        auto next = Visit(input, project ? entry : RegionEntry::kStart, child_by_id);
        if (trace != nullptr) {
          trace->path.pop_back();
        }
        changed = changed || input != next;
        input = std::move(next);
      }
    }
    return changed ? WithInputs(*node, std::move(inputs)) : node;
  }
};

}  // namespace

bool CanReorderGroups(std::span<const BoundColumn> keys, std::span<const AggregateCall> calls) {
  // Equal floating-point keys can have different representations. A different first
  // match can change the group key even for a simple COUNT.
  return std::ranges::none_of(keys, [](const auto& k) { return k.type == LogicalType::kDouble; }) &&
         std::ranges::all_of(calls, [](const auto& call) {
           return AggregateBarrier(call) == JoinSearchReason::kNone;
         });
}

LogicalNodePtr SearchJoinRegions(const LogicalNodePtr& root, RowEstimates& estimates,
                                 const BindOptions& options,
                                 const std::set<const LogicalNode*>& preserve, DPhypLimits limits) {
  JoinSearchStats local;
  auto& stats = options.join_search_stats != nullptr ? *options.join_search_stats : local;
  // A previous sharing trial already requested a rebind and counted its
  // unvisited siblings. A retry from the root must not count them again.
  if (stats.NeedsLegacyPlan()) {
    if (options.trace != nullptr && options.trace->WantsDecision("descent")) {
      options.trace->Decision("dphyp", "descent", TraceOutcome::kSkipped, "skip_retry",
                              {{"node_id", options.trace->NodeId(root)}});
    }
    return root;
  }
  std::optional<SearchTrace> trace;
  // Direct callers can request a trace independently of benchmark diagnostics.
  std::optional<JoinSearchDetails> local_details;
  auto* details = options.join_search_details;
  auto* events =
      options.trace != nullptr && options.trace->WantsDecisions() ? options.trace : nullptr;
  if (details == nullptr && events != nullptr) {
    details = &local_details.emplace();
  }
  if (details != nullptr) {
    ++details->trials;
    trace.emplace(*details, events);
  }
  // Both resource settings belong to the statement. Callers can override
  // the search work and entry caps independently.
  limits.memory_limit = options.memory_limit;
  limits.batch_size = options.batch_size;
  RegionSearch search{.estimates = estimates,
                      .ratio = options.build_side_ratio,
                      .preserve = preserve,
                      .limits = limits,
                      .stats = stats,
                      .trace = trace ? &*trace : nullptr};
  return search.Visit(root);
}

}  // namespace antb1::plan
