#include "post_unnesting_search.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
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

JoinSearchReason AggregateBarrier(const std::vector<AggregateCall>& calls) {
  for (const auto& call : calls) {
    switch (call.kind) {
      case AggKind::kCountStar:
      case AggKind::kCount:
      case AggKind::kCountDistinct:
        break;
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
        break;
      default:
        return kOrderSensitiveAggregate;
    }
  }
  return kNone;
}

// Changing batch and row order can expose a different error or affect which
// rows reach a consumer. Return the first failed proof at this boundary.
JoinSearchReason TraversalBarrier(const LogicalNodePtr& node, PlannerTrace* events) {
  if (const auto* group = std::get_if<GroupAggregateNode>(node.get())) {
    if (std::ranges::any_of(
            group->keys, [](const BoundColumn& key) { return key.type == LogicalType::kDouble; })) {
      return kFloatingPointAggregate;
    }
    return AggregateBarrier(group->aggregates);
  }
  if (const auto* global = std::get_if<AggregateNode>(node.get())) {
    return AggregateBarrier(global->aggregates);
  }
  if (const auto* filter = std::get_if<FilterNode>(node.get())) {
    return std::ranges::all_of(filter->predicates, CanSkipPredicate) ? kNone : kUnsafeFilter;
  }
  const auto check = [events](const std::vector<ExprPtr>& expressions, const LogicalNodePtr& input,
                              JoinSearchReason unsafe, JoinExpression site) {
    for (const auto& expr : expressions) {
      const auto proof = CheckJoinExpression(expr, input, site, events);
      if (proof == ReorderProof::kVolatile) {
        return kVolatileExpression;
      }
      if (proof == ReorderProof::kUnsafe) {
        return unsafe;
      }
    }
    return kNone;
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
      return kPreservedBuild;
    }
    if (GuardedJoin(*join)) {
      return kGuardedJoin;
    }
    if (traits.single_match || traits.one_row) {
      return kScalarBarrier;
    }
    return check(join->residual, node, kUnsafeResidual, JoinExpression::kResidual);
  }
  if (std::holds_alternative<LimitNode>(*node)) {
    return kLimitBarrier;
  }
  if (std::holds_alternative<WindowNode>(*node)) {
    return kWindowBarrier;
  }
  if (std::holds_alternative<SetOperationNode>(*node)) {
    return kSetOperationBarrier;
  }
  // UNION ALL branches are independent. Sort without LIMIT drains its input.
  return std::holds_alternative<ProjectNode>(*node) || std::holds_alternative<SortNode>(*node) ||
                 std::holds_alternative<UnionAllNode>(*node)
             ? kNone
             : kOtherBarrier;
}

// A provisional child's estimate can flip its parent's build side. In
// particular, an empty build can skip the other input. Check both subtrees,
// including branches that contain no provisional join of their own.
bool SafeParentInput(const LogicalNodePtr& node, PlannerTrace* events) {
  if (std::holds_alternative<ScanNode>(*node)) {
    return true;
  }
  if (const auto* join = std::get_if<JoinNode>(node.get());
      join != nullptr && (join->kind != JoinKind::kInner || join->keys.empty())) {
    return false;
  }
  return TraversalBarrier(node, events) == kNone &&
         std::ranges::all_of(InputsOf(*node), [events](const auto& input) {
           return SafeParentInput(input, events);
         });
}

// A direct projection and the join it covers have one extraction result.
// Carry the decision through those projections even with diagnostics off.
enum class RegionEntry { kStart, kCovered, kSingleInner };

// Only a fixed, lone INNER can keep its build without proving a local
// association. Visit must still validate each child separately.
bool CanKeepParent(const JoinNode& join, RegionEntry entry, PlannerTrace* events) {
  return entry == RegionEntry::kSingleInner && join.order_source == JoinOrderSource::kFixed &&
         !join.keys.empty() && join.residual.empty() && SafeParentInput(join.left, events) &&
         SafeParentInput(join.right, events);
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
  void End(const LogicalNodePtr& node, const JoinRegionStats& record) const {
    if (events == nullptr) {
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
    Inventory(node, kAncestorBarrier, join);
    if (!join && details.regions.size() == count) {
      return;  // A leaf or an operator with no join to hide.
    }
    details.barriers.push_back({.trial = details.trials,
                                .path = path,
                                .reason = reason,
                                .has_deferred_order = deferred,
                                .caused_fallback = deferred});
    if (events != nullptr) {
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
    return preserve.contains(node.get()) ||
           std::ranges::any_of(InputsOf(*node),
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
    auto region = ExtractJoinRegion(node, JoinRegionMode::kDirected, &oversized,
                                    record != nullptr ? &record->reason : nullptr);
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
    auto* events = trace != nullptr ? trace->events : nullptr;
    if (std::ranges::all_of(region->joins, [](const RegionJoin& op) {
          return op.node().kind == JoinKind::kInner;
        })) {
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

  LogicalNodePtr Attempt(const LogicalNodePtr& node, RegionEntry& entry) {
    if (trace == nullptr) {
      return TryRegion(node, nullptr, entry);
    }
    using Clock = std::chrono::steady_clock;
    auto& record = trace->Begin(node);
    const auto start = Clock::now();
    auto result = TryRegion(node, &record, entry);
    record.search_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
    trace->End(node, record);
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
    if (stats.NeedsLegacyPlan()) {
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
      if (auto result = Attempt(node, entry)) {
        // An aggregate reads by column id and defines a new output order. A
        // generated permutation would make Prune keep every build field alive.
        // Leave aliases, partial projections and the public result intact.
        if (by_id && !project) {
          const auto* restore = DirectProject(result);
          if (restore != nullptr &&
              std::ranges::equal(restore->columns, restore->ids, {}, &BoundColumn::id) &&
              restore->ids.size() == OutputIds(*restore->input).size()) {
            return restore->input;
          }
        }
        return result;
      }
      ++stats.declined;
    }
    auto* events = trace != nullptr ? trace->events : nullptr;
    if (const auto reason = TraversalBarrier(node, events); reason != kNone) {
      return Stop(node, reason);
    }
    if (const auto* join = std::get_if<JoinNode>(node.get());
        join != nullptr && HasDeferredOrder(node) && !CanKeepParent(*join, entry, events)) {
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

LogicalNodePtr SearchJoinRegions(const LogicalNodePtr& root, RowEstimates& estimates,
                                 const BindOptions& options,
                                 const std::set<const LogicalNode*>& preserve, DPhypLimits limits) {
  JoinSearchStats local;
  auto& stats = options.join_search_stats != nullptr ? *options.join_search_stats : local;
  // A previous sharing trial already requested a rebind and counted its
  // unvisited siblings. A retry from the root must not count them again.
  if (stats.NeedsLegacyPlan()) {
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
