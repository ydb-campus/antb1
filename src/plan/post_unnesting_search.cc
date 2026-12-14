#include "post_unnesting_search.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <set>
#include <utility>
#include <variant>
#include <vector>

#include "antb1/plan/logical_plan.h"
#include "antb1/plan/optimizer.h"
#include "antb1/plan/plan_options.h"

#include "compute_safety.h"
#include "directed_join_search.h"
#include "dphyp.h"
#include "inner_join_search.h"
#include "join_region.h"
#include "join_statistics.h"
#include "logical_plan_internal.h"

namespace antb1::plan {

// A two-way join (including one introduced by unnesting) and an ordinary
// ineligible input can keep their order. A provisional multi-way seed is
// different: if we cannot prove it safe, even keeping it could move a
// checked expression across a filter, or change which rows reach a LIMIT.
bool HasDeferredOrder(const LogicalNodePtr& node) {
  const auto* join = std::get_if<JoinNode>(node.get());
  return (join != nullptr && join->deferred_order) ||
         std::ranges::any_of(InputsOf(*node),
                             [](const auto& child) { return child && HasDeferredOrder(child); });
}

namespace {

bool OrderIndependent(const AggregateCall& call) {
  switch (call.kind) {
    case AggKind::kCountStar:
    case AggKind::kCount:
    case AggKind::kCountDistinct:
      return true;
    case AggKind::kMin:
    case AggKind::kMax:
    case AggKind::kSum:
    case AggKind::kAvg:
      // Checked accumulators can overflow before cancellation. A cast
      // feeding the aggregate must also pass the Compute check below.
      return call.arg && call.arg->type != LogicalType::kDouble && !CanFailOnGroup(call);
    default:
      return false;
  }
}

// Changing batch and row order can expose a different error or affect which
// rows reach a consumer. Keep LIMIT (including OFFSET), windows, set operations
// other than UNION ALL and unproved scalar checks intact. UNION ALL branches
// are independent. Sort without LIMIT drains its input.
bool CanReorderBelow(const LogicalNodePtr& node) {
  if (const auto* group = std::get_if<GroupAggregateNode>(node.get())) {
    return std::ranges::none_of(
               group->keys,
               [](const BoundColumn& key) { return key.type == LogicalType::kDouble; }) &&
           std::ranges::all_of(group->aggregates, OrderIndependent);
  }
  if (const auto* global = std::get_if<AggregateNode>(node.get())) {
    return std::ranges::all_of(global->aggregates, OrderIndependent);
  }
  if (const auto* filter = std::get_if<FilterNode>(node.get())) {
    return std::ranges::all_of(filter->predicates, CanSkipPredicate);
  }
  const auto safe = [](const std::vector<ExprPtr>& expressions, const LogicalNodePtr& input) {
    return std::ranges::all_of(expressions, [&](const ExprPtr& expr) {
      return IsDeterministic(expr) && CanEvaluateOnUnmatchedRow(*expr, input);
    });
  };
  if (const auto* compute = std::get_if<ComputeNode>(node.get())) {
    return safe(compute->exprs, compute->input);
  }
  if (const auto* join = std::get_if<JoinNode>(node.get())) {
    const auto traits = Traits(join->kind);
    // Outside a fully proved region the sibling can fail. Changing the
    // probe pipeline could make PreparePhysicalJoins reverse a preserved
    // build, changing which input an empty build skips.
    if (join->build == BuildSide::kLeft && EmitsBuildRows(join->kind, join->build)) {
      return false;
    }
    return !GuardedJoin(*join) && !traits.single_match && !traits.one_row &&
           safe(join->residual, node);
  }
  return std::holds_alternative<ProjectNode>(*node) || std::holds_alternative<SortNode>(*node) ||
         std::holds_alternative<UnionAllNode>(*node);
}

struct RegionSearch {
  RowEstimates& estimates;
  int64_t ratio;
  const std::set<const LogicalNode*>& preserve;
  DPhypLimits limits;
  JoinSearchStats& stats;

  bool Protected(const LogicalNodePtr& node) const {
    return preserve.contains(node.get()) ||
           std::ranges::any_of(InputsOf(*node),
                               [&](const auto& input) { return input && Protected(input); });
  }

  template <class Result>
  LogicalNodePtr Finish(const LogicalNodePtr& root, const Result& result) {
    if (!result.search) {
      return nullptr;
    }
    stats.pairs += result.pairs;
    stats.work += result.work;
    stats.entries += result.entries;
    switch (*result.search) {
      case DPhypStatus::kComplete:
        ++stats.completed;
        if (result.root != root) {
          ++stats.changed;
        }
        break;
      case DPhypStatus::kVertexLimit:
        ++stats.vertex_limit;
        break;
      case DPhypStatus::kWorkLimit:
        ++stats.work_limit;
        break;
      case DPhypStatus::kMemoLimit:
        ++stats.memo_limit;
        break;
      case DPhypStatus::kNoPlan:
        ++stats.no_plan;
        break;
    }
    return result.root;
  }

  // A null result is an ineligible region. Only then try smaller regions
  // below the boundary. A completed search or a budget stop owns the
  // whole region, including on a tie, so never re-search its subsets.
  LogicalNodePtr TryRegion(const LogicalNodePtr& node) {
    if (!preserve.empty() && Protected(node)) {
      return nullptr;
    }
    bool oversized = false;
    auto region = ExtractJoinRegion(node, JoinRegionMode::kDirected, &oversized);
    if (oversized) {
      ++stats.vertex_limit;
      return node;
    }
    if (!region) {
      return nullptr;
    }
    if (std::ranges::all_of(region->joins, [](const RegionJoin& op) {
          return op.node().kind == JoinKind::kInner;
        })) {
      // One INNER has no alternative association. Repricing its build
      // from individual filter estimates can undo a better binder choice
      // when the filters are correlated (ADR 0044, J9 measurements).
      if (region->joins.size() == 1) {
        return nullptr;
      }
      return Finish(node, SearchInnerRegion(node, *region, estimates, ratio, limits));
    }
    return Finish(node, SearchDirectedRegion(node, *region, estimates, ratio, limits));
  }

  LogicalNodePtr Visit(const LogicalNodePtr& node, bool start = true) {
    if (stats.NeedsLegacyPlan()) {
      return node;
    }
    if (preserve.contains(node.get())) {
      stats.unproved_order = HasDeferredOrder(node);
      return node;
    }
    const bool project = DirectProject(node) != nullptr;
    if (start) {
      auto top = node;
      while (const auto* alias = DirectProject(top)) {
        top = alias->input;
      }
      if (std::holds_alternative<JoinNode>(*top)) {
        if (auto result = TryRegion(node)) {
          return result;
        }
        ++stats.declined;
      }
    }
    if (!CanReorderBelow(node)) {
      stats.unproved_order = HasDeferredOrder(node);
      return node;
    }
    if (std::holds_alternative<JoinNode>(*node) && HasDeferredOrder(node)) {
      // A declined join can already depend on a provisional descendant:
      // its row estimate can reverse the parent build and expose a failing
      // sibling. Proving just the child would not validate that choice.
      stats.unproved_order = true;
      return node;
    }
    auto inputs = InputsOf(*node);
    bool changed = false;
    for (auto& input : inputs) {
      if (input) {
        auto next = Visit(input, !project);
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
  RegionSearch search{.estimates = estimates,
                      .ratio = options.build_side_ratio,
                      .preserve = preserve,
                      .limits = limits,
                      .stats = stats};
  return search.Visit(root);
}

}  // namespace antb1::plan
