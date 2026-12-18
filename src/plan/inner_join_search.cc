#include "inner_join_search.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "antb1/common/check.h"
#include "antb1/common/int128.h"
#include "antb1/common/narrow.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/optimizer.h"
#include "antb1/plan/planner_trace.h"
#include "antb1/plan/types.h"

#include "compute_safety.h"
#include "dphyp.h"
#include "dphyp_trace.h"
#include "inner_join_inputs.h"
#include "join_cost.h"
#include "join_graph.h"
#include "join_memory.h"
#include "join_order.h"
#include "join_region.h"
#include "join_statistics.h"

namespace antb1::plan {
namespace {

// SubsetRows rounds as it incorporates each input. A second search must use
// the same order even after the first one changed the tree and pruned scans.
// Number by the smallest surviving source id, independent of projection aliases.
void NumberForSearch(JoinRegion& region, PlannerTrace* trace) {
  const auto n = region.inputs.size();
  std::vector<std::pair<ColumnId, std::size_t>> order;
  order.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    order.emplace_back(kNoColumnId, i);
  }
  auto reads = region.output;
  for (const auto& op : region.joins) {
    for (const auto& key : op.node().keys) {
      reads.push_back(key.left.id);
      reads.push_back(key.right.id);
    }
    for (const auto& expr : op.node().residual) {
      CollectColumnIds(*expr, reads);
    }
  }
  for (const auto id : reads) {
    const auto& column = region.SourceOf(id);
    auto& first = order[column.producer].first;
    if (first == kNoColumnId || column.source < first) {
      first = column.source;
    }
  }
  std::ranges::sort(order);
  std::vector<std::size_t> index(n);
  auto inputs = std::exchange(region.inputs, {});
  region.inputs.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    index[order[i].second] = i;
    region.inputs.push_back(std::move(inputs[order[i].second]));
    // Eligibility can fail before the enumerator emits any vertex events.
    if (trace != nullptr && trace->WantsDecision("input_order")) {
      trace->Decision("dphyp", "input_order",
                      order[i].second == i ? TraceOutcome::kUnchanged : TraceOutcome::kApplied,
                      "source_order",
                      {{"node_id", trace->NodeId(region.inputs.back())},
                       {"original_input", order[i].second},
                       {"input", i},
                       {"source", std::to_underlying(order[i].first)}});
    }
  }
  const auto renumber = [&](JoinMask set) {
    JoinMask mask = 0;
    for (std::size_t i = 0; i < n; ++i) {
      if ((set & JoinVertex(i)) != 0) {
        mask |= JoinVertex(index[i]);
      }
    }
    return mask;
  };
  for (auto& [id, column] : region.columns) {
    column.producer = index[column.producer];
  }
  for (auto& op : region.joins) {
    op.left = renumber(op.left);
    op.right = renumber(op.right);
    for (auto& edge : op.keys) {
      edge = JoinHyperedge(renumber(edge.left()), renumber(edge.right()), edge.predicate());
    }
    for (auto& residual : op.residuals) {
      residual.inputs = renumber(residual.inputs);
      residual.reads = residual.inputs;  // A pure inner region has no mark producers.
    }
  }
  auto projections = std::exchange(region.projections, {});
  for (auto& [set, nodes] : projections) {
    region.projections.emplace(renumber(set), std::move(nodes));
  }
}

struct Residual {
  JoinPredicateId id;
  JoinMask required;
  ExprPtr expr;
};

struct InnerGraph {
  const JoinRegion& region;
  const InnerInputs& inputs;
  std::vector<JoinEdge> keys;
  std::vector<JoinHyperedge> graph;  // keys in order, followed by eligible residuals
  std::vector<Residual> residuals;
  std::vector<SourceSpan> spans;  // indexed by predicate id, including inferred keys
  std::vector<RelationSet> comparisons;
  std::vector<JoinCostColumn> columns;
  std::size_t written_keys = 0;

  void CloseEqualities(PlannerTrace* trace) {
    // Keep a separate proof for each NULL mode, even in a mixed class. A generated
    // key gets its own id after all written predicates, including the residuals.
    for (const bool null_equal : {false, true}) {
      std::vector<JoinEdge> group;
      for (const auto& key : keys) {
        if (key.null_equal == null_equal) {
          group.push_back(key);
        }
      }
      const auto written = group.size();
      InferJoinEdges(group, trace);
      for (const auto& key : std::span(group).subspan(written)) {
        keys.push_back(key);
        graph.emplace_back(JoinVertex(key.a), JoinVertex(key.b), JoinPredicateId{spans.size()});
        spans.push_back(region.joins.back().node().span);
      }
    }
    for (auto& key : keys) {
      inputs.SetDomains(key, trace);
    }
  }

  // The spanning forest that supplies divisors must also be independent of
  // which edges happened to be written in the incoming plan. A mixed cycle
  // provides only one path of value constraints for costing. Its NULL checks
  // remain distinct in the graph used to infer keys and rebuild the plan.
  std::vector<JoinEdge> CostKeys() const {
    auto cost_keys = keys;
    std::ranges::sort(cost_keys, {}, [](const JoinEdge& key) {
      const auto [a, b] = std::minmax(key.a_key, key.b_key);
      return std::tuple{a, b, key.null_equal};
    });
    for (auto& key : cost_keys) {
      key.null_equal = false;
    }
    return cost_keys;
  }

  JoinMask Reads(const Expr& expr) const {
    std::vector<ColumnId> ids;
    CollectColumnIds(expr, ids);
    JoinMask mask = 0;
    for (const auto id : ids) {
      mask |= JoinVertex(region.SourceOf(id).producer);
    }
    return mask;
  }

  void Connect(const Residual& residual) {
    const auto* test = std::get_if<PredicateExpr>(&residual.expr->node);
    if (test == nullptr || test->operands.size() != 2) {
      return;
    }
    const auto& p = test->predicate;
    if (p.kind != Predicate::Kind::kCompareColumns && p.kind != Predicate::Kind::kIsDistinct &&
        p.kind != Predicate::Kind::kIsNotDistinct) {
      return;
    }
    const JoinMask a = Reads(*test->operands[0]);
    const JoinMask b = Reads(*test->operands[1]);
    if (a == 0 || b == 0 || (a & b) != 0) {
      return;
    }
    static_assert(Traits(JoinKind::kInner).nested_loop);
    graph.emplace_back(a, b, residual.id);
    if (p.kind == Predicate::Kind::kCompareColumns && p.op != CompareOp::kEq &&
        p.op != CompareOp::kNe) {
      comparisons.emplace_back(a | b);
    }
  }

  JoinSearchReason Collect(PlannerTrace* trace) {
    for (const RegionJoin& op : region.joins) {
      const auto& join = op.node();
      for (std::size_t i = 0; i < op.keys.size(); ++i) {
        auto key = inputs.Key(region, join.keys[i]);
        if (!key) {
          return JoinSearchReason::kUnsupportedKey;
        }
        keys.push_back(*key);
        graph.push_back(op.keys[i]);
        spans.push_back(join.span);
      }
      for (std::size_t i = 0; i < op.residuals.size(); ++i) {
        const auto& expr = join.residual[i];
        const auto proof = CheckJoinExpression(expr, op.original, JoinExpression::kResidual, trace);
        const auto id = op.residuals[i].predicate;
        const auto reads = op.residuals[i].inputs;
        // A constant or a single-input test has no split of its own. Anchor it to
        // the smallest new subtree containing all inputs of the original operator.
        const JoinMask required = std::popcount(reads) < 2 ? op.left | op.right : reads;
        if (trace != nullptr) {
          const bool safe = proof == ReorderProof::kTotal;
          std::string_view reason = "requires_inputs";
          if (!safe) {
            reason = proof == ReorderProof::kVolatile ? "volatile" : "may_fail";
          } else if (std::popcount(reads) < 2) {
            reason = reads == 0 ? "constant" : "single_input";
          }
          trace->Decision("dphyp", "residual_anchor",
                          safe ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
                          {{"predicate", id.index},
                           {"reads", reads},
                           {"required", required},
                           {"left", op.left},
                           {"right", op.right}});
        }
        if (proof != ReorderProof::kTotal) {
          return proof == ReorderProof::kVolatile ? JoinSearchReason::kVolatileExpression
                                                  : JoinSearchReason::kUnsafeResidual;
        }
        residuals.push_back(
            {.id = id, .required = required, .expr = MapColumns(expr, [&](ColumnExpr read) {
                                               read.id = region.SourceOf(read.id).source;
                                               return read;
                                             })});
        spans.push_back(join.span);
      }
    }
    written_keys = keys.size();
    CloseEqualities(trace != nullptr && trace->WantsSearch() ? trace : nullptr);
    for (const auto& residual : residuals) {
      Connect(residual);
    }
    return JoinSearchReason::kNone;
  }

  void TraceEdges(PlannerTrace& trace) const {
    for (std::size_t i = 0; i < graph.size(); ++i) {
      const auto& edge = graph[i];
      if (i < keys.size()) {
        const auto& key = keys[i];
        trace.Search("dphyp", "hyperedge", TraceOutcome::kApplied,
                     i < written_keys ? "written_key" : "inferred_key",
                     {{"predicate", edge.predicate().index},
                      {"left", edge.left()},
                      {"right", edge.right()},
                      {"left_column", std::to_underlying(key.a_key)},
                      {"right_column", std::to_underlying(key.b_key)},
                      {"left_domain", key.a_domain.value_or(-1)},
                      {"right_domain", key.b_domain.value_or(-1)},
                      {"null_equal", key.null_equal}});
      } else {
        trace.Search("dphyp", "hyperedge", TraceOutcome::kApplied, "residual",
                     {{"predicate", edge.predicate().index},
                      {"left", edge.left()},
                      {"right", edge.right()}});
      }
    }
  }

  // Match the binder's payload model. Direct aliases share one live value.
  void PricePayload() {
    std::map<ColumnId, std::size_t> positions;
    const auto remember = [&](ColumnId id) -> JoinCostColumn& {
      const auto [it, inserted] = positions.try_emplace(id, columns.size());
      if (inserted) {
        columns.push_back({.relation = region.SourceOf(id).producer,
                           .bytes = JoinFieldBytes(inputs.Column(id).column.type)});
      }
      return columns[it->second];
    };
    for (const auto id : region.output) {
      remember(region.SourceOf(id).source).needed_above = true;
    }
    for (const auto& key : keys) {
      const RelationSet use{JoinVertex(key.a) | JoinVertex(key.b)};
      remember(key.a_key).uses.push_back(use);
      remember(key.b_key).uses.push_back(use);
    }
    for (const auto& residual : residuals) {
      std::vector<ColumnId> ids;
      CollectColumnIds(*residual.expr, ids);
      for (const auto id : ids) {
        remember(id).uses.emplace_back(residual.required);
      }
    }
  }
};

// The conservative row count used when the executor chooses a build can
// depend on how the subset was joined. Keep it separate from SubsetRows,
// which can multiply independent divisors when estimating work.
struct Estimate {
  std::optional<int64_t> rows;
  int64_t cost = 0;
  JoinMemory memory;
};

struct Pricing {
  const InnerGraph& g;
  JoinCostModel& model;
  int64_t ratio;
  DPhypLimits limits;
  std::vector<int64_t> widths;

  int64_t Width(JoinMask mask) {
    auto& width = widths[mask];
    if (width < 0) {
      width = model.PayloadBytes(mask);
    }
    return width;
  }

  Estimate Combine(JoinMask a, JoinMask b, const Estimate& left, const Estimate& right,
                   BuildSide side, std::span<const std::size_t> crossing,
                   const JoinCostTrace& context, std::string_view stage, bool uniform = false) {
    const bool first = side == BuildSide::kLeft;
    const auto& build = first ? left : right;
    const auto& probe = first ? right : left;
    const auto width = Width(first ? a : b);
    const auto bytes =
        JoinBuildBytes(build.rows, width, JoinKind::kInner, side, !crossing.empty(), context);
    Estimate out;
    if (left.rows && right.rows) {
      out.rows = JoinRowsOf(g.keys, *left.rows, *right.rows, crossing, context.trace, uniform);
    }
    const auto step = model.StepCost(a, b, side, context.trace);
    out.cost = SaturatedEstimate(Int128{left.cost} + right.cost + step);
    const auto window = JoinProbeBytes(probe.rows, out.rows, width, JoinKind::kInner, side,
                                       !crossing.empty(), limits.batch_size, context);
    out.memory = CombineJoinMemory(build.memory, probe.memory, bytes, window, context);
    if (context.trace != nullptr) {
      context.trace->Decision("cost", "inner_step", TraceOutcome::kApplied, stage,
                              {{"left", a},
                               {"right", b},
                               {"candidate", context.candidate},
                               {"build_left", first},
                               {"rows", out.rows.value_or(-1)},
                               {"left_cost", left.cost},
                               {"right_cost", right.cost},
                               {"step_cost", step},
                               {"cost", out.cost},
                               {"peak_bytes", out.memory.peak},
                               {"retained_bytes", out.memory.retained}});
    }
    return out;
  }

  Estimate Input(PlannerTrace* trace) {
    std::vector<Estimate> estimates(widths.size());
    const auto& relations = g.inputs.relations;
    for (std::size_t i = 0; i < relations.size(); ++i) {
      estimates[JoinVertex(i)].rows = relations[i].rows;
    }
    std::size_t next = 0;
    for (const auto& op : g.region.joins) {
      std::vector<std::size_t> crossing(op.keys.size());
      for (auto& index : crossing) {
        index = next++;
      }
      estimates[op.left | op.right] =
          Combine(op.left, op.right, estimates[op.left], estimates[op.right], op.node().build,
                  crossing, {.trace = trace, .left = op.left, .right = op.right}, "input");
    }
    return estimates.back();
  }

  // Every legal split has a key and preserves the same M rows. The
  // executor builds on the right, even if the subset model discounts
  // several independent equalities and predicts a smaller left input.
  bool ConstantRows(PlannerTrace* trace) const {
    const auto rows = g.inputs.relations.front().rows;
    const auto verdict = [&](bool fixed, std::string_view reason) {
      if (trace != nullptr) {
        trace->Decision("cost", "fixed_build",
                        fixed ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
                        {{"first_rows", rows.value_or(-1)},
                         {"keys", g.keys.size()},
                         {"edges", g.graph.size()}});
      }
      return fixed;
    };
    if (rows.value_or(0) <= 0) {
      return verdict(false, "unknown_or_empty");
    }
    if (g.keys.size() != g.graph.size()) {
      return verdict(false, "residual_edge");
    }
    for (const auto& relation : g.inputs.relations) {
      if (relation.rows != rows) {
        return verdict(false, "different_rows");
      }
    }
    for (const auto& key : g.keys) {
      const auto a = key.a_domain.value_or(1);
      const auto b = key.b_domain.value_or(1);
      if (a <= 0 || b <= 0 || std::max(a, b) != rows) {
        return verdict(false, "different_divisor");
      }
    }
    return verdict(true, "constant_rows");
  }

  // If the largest leaf has M rows and every possible split has a
  // divisor >= D, induction bounds a k-input subtree by M*ceil(M/D)^(k-1).
  // Allow D=1 whenever a residual alone can connect a split.
  bool AllFit(PlannerTrace* trace) const {
    if (!limits.memory_limit) {
      if (trace != nullptr) {
        trace->Decision("cost", "memory_bound", TraceOutcome::kSkipped, "unlimited");
      }
      return true;
    }
    int64_t rows = 1;
    for (const auto& relation : g.inputs.relations) {
      if (!relation.rows) {
        if (trace != nullptr) {
          trace->Decision("cost", "memory_bound", TraceOutcome::kRejected, "unknown_rows",
                          {{"limit", *limits.memory_limit}});
        }
        return false;
      }
      rows = std::max(rows, *relation.rows);
    }
    int64_t divisor = g.graph.size() == g.keys.size() ? rows : 1;
    for (const auto& key : g.keys) {
      divisor = std::min(divisor, std::max(key.a_domain.value_or(1), key.b_domain.value_or(1)));
    }
    const auto factor = 1 + ((rows - 1) / std::max<int64_t>(1, divisor));
    const auto joins = g.region.joins.size();
    for (std::size_t i = 1; i < joins; ++i) {
      rows = SaturatedEstimate(Int128{rows} * factor);
    }
    std::vector<int64_t> widths_by_input(g.inputs.relations.size());
    Int128 width = 0;
    for (const auto& field : g.columns) {
      widths_by_input[field.relation] += field.bytes;
      width += field.bytes;
    }
    const Int128 smallest = std::ranges::min(widths_by_input);
    const Int128 table = JoinBuildBytes(rows, 0, JoinKind::kInner, BuildSide::kRight, true);
    const auto emitted = SaturatedEstimate(Int128{rows} * factor);
    const Int128 window = JoinProbeBytes(rows, emitted, 0, JoinKind::kInner, BuildSide::kRight,
                                         true, limits.batch_size);
    const Int128 batch = std::min(emitted, std::max<int64_t>(1, limits.batch_size));

    // Along a probe path the builds are disjoint and exclude the terminal
    // probe input. At most one of them can still be filling from a second
    // streaming path (build.retained + T). That path excludes at least two
    // inputs, and the table being filled has no probe window yet.
    const auto tables = (table * joins) + ((width - smallest) * rows);
    const auto streaming = (window * joins) + ((width - smallest) * batch);
    const auto filling = (window * (joins - 1)) + ((width - (2 * smallest)) * (rows + batch));
    const auto bound = tables + std::max(streaming, filling);
    const bool fits = bound <= *limits.memory_limit;
    if (trace != nullptr) {
      trace->Decision("cost", "memory_bound",
                      fits ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                      fits ? "all_fit" : "needs_frontier",
                      {{"divisor", divisor},
                       {"factor", factor},
                       {"joins", joins},
                       {"build_rows", rows},
                       {"output_rows", emitted},
                       {"tables", SaturatedEstimate(tables)},
                       {"streaming", SaturatedEstimate(streaming)},
                       {"filling", SaturatedEstimate(filling)},
                       {"peak_bound", SaturatedEstimate(bound)},
                       {"limit", *limits.memory_limit}});
    }
    return fits;
  }
};

// Pair discovery and search limits are shared with the one-entry search.
// A child can be more expensive in isolation yet leave room for its parent's
// build. Keep incomparable alternatives until their last possible use.
struct MemorySearch {
  struct Choice {
    Estimate estimate;
    DPhypSplit split;
    const Choice* left = nullptr;
    const Choice* right = nullptr;
    std::size_t id = 0;  // Region-local trace identity. Never participates in dominance.
  };

  Pricing& price;
  PlannerTrace* trace;
  std::size_t next_id = 0;
  DPhypResult result;
  std::vector<std::vector<Choice>> memo;
  bool uniform_keys = false;

  bool Retain(JoinMask set, Choice next, BuildSide side = BuildSide::kRight) {
    auto& choices = memo[set];
    if (trace != nullptr) {
      next.id = ++next_id;
    }
    const auto observe = [&](TraceOutcome outcome, std::string_view reason, std::size_t other = 0) {
      if (trace != nullptr) {
        trace->Search("dphyp", "memo", outcome, reason,
                      {{"set", set},
                       {"left", next.split.left},
                       {"right", next.split.right},
                       {"candidate", next.id},
                       {"dominated_by", other},
                       {"left_candidate", next.left != nullptr ? next.left->id : 0},
                       {"right_candidate", next.right != nullptr ? next.right->id : 0},
                       {"build_left", side == BuildSide::kLeft},
                       {"rows", next.estimate.rows.value_or(-1)},
                       {"cost", next.estimate.cost},
                       {"peak_bytes", next.estimate.memory.peak},
                       {"retained_bytes", next.estimate.memory.retained}});
      }
    };
    const auto dominates = [&](const Choice& a, const Choice& b) {
      return a.estimate.rows == b.estimate.rows &&
             DominatesJoinOrder(a.estimate.cost, a.estimate.memory, b.estimate.cost,
                                b.estimate.memory, price.limits.memory_limit,
                                {.trace = trace, .candidate = a.id, .other = b.id});
    };
    const auto better =
        std::ranges::find_if(choices, [&](const Choice& c) { return dominates(c, next); });
    if (better != choices.end()) {
      observe(TraceOutcome::kRejected, "dominated", better->id);
      return true;
    }
    result.entries -= std::erase_if(choices, [&](const Choice& c) {
      const bool remove = dominates(next, c);
      if (remove && trace != nullptr) {
        trace->Search("dphyp", "evict", TraceOutcome::kApplied, "dominated",
                      {{"set", set}, {"candidate", c.id}, {"dominated_by", next.id}});
      }
      return remove;
    });
    if (result.entries == price.limits.max_entries) {
      result.status = DPhypStatus::kMemoLimit;
      observe(TraceOutcome::kRejected, "memo_limit");
      return false;
    }
    ++result.entries;
    observe(TraceOutcome::kApplied, "insert");
    choices.push_back(next);
    return true;
  }

  // The equalities enforced in each child span exactly the internal key
  // classes of that set. Seed both classes before applying the crossing
  // keys in emission order, so an inferred cycle cannot add a divisor.
  void Crossing(JoinMask a, JoinMask b, std::vector<std::size_t>& crossing) const {
    const auto& graph = price.g;
    crossing.clear();
    if (uniform_keys) {
      // At least one key crosses, and the single-divisor estimate is
      // identical for every nonempty selection of those keys.
      crossing.push_back(0);
      if (trace != nullptr) {
        trace->Search("dphyp", "crossing_key", TraceOutcome::kSkipped, "uniform_domains",
                      {{"left", a}, {"right", b}, {"representative", 0}});
      }
      return;
    }
    IndependentKeys enforced;
    for (const auto& key : graph.keys) {
      const auto pair = JoinVertex(key.a) | JoinVertex(key.b);
      if ((pair & a) == pair || (pair & b) == pair) {
        enforced.Add(key);
      }
    }
    for (std::size_t i = 0; i < graph.keys.size(); ++i) {
      if (!graph.graph[i].Crosses(a, b)) {
        continue;
      }
      const auto& key = graph.keys[i];
      const bool added = enforced.Add(key);
      if (trace != nullptr && trace->WantsDecision("crossing_key")) {
        trace->Search("dphyp", "crossing_key",
                      added ? TraceOutcome::kApplied : TraceOutcome::kSkipped,
                      added ? "independent" : "already_implied",
                      {{"left", a},
                       {"right", b},
                       {"predicate", graph.graph[i].predicate().index},
                       {"a_column", std::to_underlying(key.a_key)},
                       {"b_column", std::to_underlying(key.b_key)},
                       {"null_equal", key.null_equal},
                       {"inferred", i >= graph.written_keys}});
      }
      if (added) {
        crossing.push_back(i);
      }
    }
  }

  bool Consider(JoinMask a, JoinMask b, const Choice& left, const Choice& right,
                std::span<const std::size_t> crossing) {
    if (result.work == price.limits.max_work) {
      result.status = DPhypStatus::kWorkLimit;
      if (trace != nullptr) {
        trace->Search("dphyp", "work_limit", TraceOutcome::kRejected, "orientation",
                      {{"left", a},
                       {"right", b},
                       {"left_candidate", left.id},
                       {"right_candidate", right.id},
                       {"work", result.work},
                       {"max_work", price.limits.max_work}});
      }
      return false;
    }
    ++result.work;
    // Match Winner's normalization of a single unknown input.
    const bool reverse = left.estimate.rows && !right.estimate.rows;
    if (reverse) {
      std::swap(a, b);
    }
    const auto& x = reverse ? right : left;
    const auto& y = reverse ? left : right;
    const auto side = ChooseBuildSide(x.estimate.rows, y.estimate.rows, price.ratio, trace);
    const auto estimate =
        price.Combine(a, b, x.estimate, y.estimate, side, crossing,
                      {.trace = trace, .left = a, .right = b, .candidate = next_id + 1},
                      "candidate", uniform_keys);
    return Retain(a | b,
                  {.estimate = estimate, .split = {.left = a, .right = b}, .left = &x, .right = &y},
                  side);
  }

  bool Visit(JoinMask a, JoinMask b, std::vector<std::size_t>& crossing) {
    if (memo[a].empty() || memo[b].empty()) {
      TraceMissingChild(trace, a, b, memo[a].empty(), memo[b].empty());
      return true;
    }
    ++result.pairs;
    Crossing(a, b, crossing);
    // Buckets finish all smaller sets first. Appending to the parent's
    // frontier cannot move or invalidate the saved child pointers.
    for (const auto& x : memo[a]) {
      for (const auto& y : memo[b]) {
        if (!Consider(a, b, x, y, crossing) || !Consider(b, a, y, x, crossing)) {
          return false;
        }
      }
    }
    return true;
  }

  void Save(JoinMask set, const Choice& choice) {
    result.memo[set] = {.cost = choice.estimate.cost, .split = choice.split};
    if (choice.left != nullptr) {
      Save(choice.split.left, *choice.left);
      Save(choice.split.right, *choice.right);
    }
  }

  DPhypResult Solve() {
    const auto& relations = price.g.inputs.relations;
    memo.resize(price.widths.size());
    const auto& keys = price.g.keys;
    uniform_keys =
        !keys.empty() && keys.size() == price.g.graph.size() &&
        std::ranges::all_of(keys, [&](const JoinEdge& key) {
          return key.a_domain == keys.front().a_domain && key.b_domain == keys.front().b_domain;
        });
    for (std::size_t i = 0; i < relations.size(); ++i) {
      if (!Retain(JoinVertex(i), {.estimate = {.rows = relations[i].rows}})) {
        return std::move(result);
      }
    }
    const auto pairs =
        DiscoverDPhypPairs(relations.size(), price.g.graph, price.limits.max_work, trace);
    result.work = pairs.work;
    if (!pairs.complete) {
      result.status = DPhypStatus::kWorkLimit;
      return std::move(result);
    }
    std::vector<std::size_t> crossing;
    for (const auto& bucket : pairs.buckets) {
      for (const auto& [a, b] : bucket) {
        if (!Visit(a, b, crossing)) {
          return std::move(result);
        }
      }
    }
    const auto best = std::ranges::min_element(memo.back(), [&](const Choice& a, const Choice& b) {
      return BetterJoinOrder(a.estimate.cost, a.estimate.memory.peak, b.estimate.cost,
                             b.estimate.memory.peak, price.limits.memory_limit,
                             {.trace = trace, .candidate = a.id, .other = b.id});
    });
    if (best != memo.back().end()) {
      result.status = DPhypStatus::kComplete;
      result.memo.resize(memo.size());
      Save(Narrow<JoinMask>(memo.size() - 1), *best);
      if (trace != nullptr) {
        trace->Search("dphyp", "winner", TraceOutcome::kApplied, "best_memo_entry",
                      {{"candidate", best->id},
                       {"cost", best->estimate.cost},
                       {"peak_bytes", best->estimate.memory.peak}});
      }
    }
    return std::move(result);
  }
};

struct Built {
  LogicalNodePtr root;
  Estimate estimate;
};

struct Winner {
  const InnerGraph& g;
  Pricing& price;
  PlannerTrace* trace;
  std::span<const DPhypEntry> memo;
  IndependentKeys enforced;
  JoinMask leaves = 0;
  std::vector<bool> accounted;

  void Account(JoinPredicateId id) {
    ANTB1_CHECK(id.index < accounted.size());
    ANTB1_CHECK(!accounted[id.index]);
    accounted[id.index] = true;
  }

  Built Build(JoinMask set) {
    if (std::has_single_bit(set)) {
      ANTB1_CHECK((leaves & set) == 0);
      leaves |= set;
      const auto i = Narrow<std::size_t>(std::bit_width(set) - 1);
      return {.root = g.region.inputs[i], .estimate = {.rows = g.inputs.relations[i].rows}};
    }
    auto [a, b] = memo[set].split;
    auto left = Build(a);
    auto right = Build(b);
    if (!right.estimate.rows && left.estimate.rows) {
      // ChooseBuildSide keeps the right on unknown counts. Probe the unknown input.
      std::swap(left, right);
      std::swap(a, b);
    }
    JoinNode join{.left = std::move(left.root), .right = std::move(right.root)};
    std::vector<std::size_t> crossing;
    for (std::size_t i = 0; i < g.keys.size(); ++i) {
      const auto& edge = g.graph[i];
      if (!edge.Crosses(a, b)) {
        continue;
      }
      Account(edge.predicate());
      const auto& key = g.keys[i];
      // Postorder makes a path of already emitted equalities the proof for
      // every omitted key. Written keys take precedence at the same split.
      const bool independent = enforced.Add(key);
      if (trace != nullptr) {
        trace->Decision("dphyp", "reconstruct_key",
                        independent ? TraceOutcome::kApplied : TraceOutcome::kSkipped,
                        independent ? "crossing" : "already_implied",
                        {{"predicate", edge.predicate().index},
                         {"left", a},
                         {"right", b},
                         {"a_column", std::to_underlying(key.a_key)},
                         {"b_column", std::to_underlying(key.b_key)},
                         {"null_equal", key.null_equal},
                         {"inferred", i >= g.written_keys}});
      }
      if (!independent) {
        continue;
      }
      crossing.push_back(i);
      const bool forward = (a & edge.left()) != 0;
      join.keys.push_back({.left = g.inputs.Column(forward ? key.a_key : key.b_key).column,
                           .right = g.inputs.Column(forward ? key.b_key : key.a_key).column,
                           .null_equal = key.null_equal});
      if (join.keys.size() == 1) {
        join.span = g.spans[edge.predicate().index];
      }
    }
    // Exactly one split first unites all required inputs. A residual may be
    // ready even when its own hyperedge was not the one that found the split.
    for (const auto& r : g.residuals) {
      if ((r.required & set) == r.required && (r.required & a) != 0 && (r.required & b) != 0) {
        Account(r.id);
        if (trace != nullptr) {
          trace->Decision(
              "dphyp", "reconstruct_residual", TraceOutcome::kApplied, "first_covering_split",
              {{"predicate", r.id.index}, {"left", a}, {"right", b}, {"required", r.required}});
        }
        if (join.keys.empty() && join.residual.empty()) {
          join.span = g.spans[r.id.index];
        }
        join.residual.push_back(r.expr);
      }
    }
    if (join.keys.empty()) {
      ANTB1_CHECK(!join.residual.empty());
    }
    join.build = ChooseBuildSide(left.estimate.rows, right.estimate.rows, price.ratio, trace);
    const auto estimate = price.Combine(a, b, left.estimate, right.estimate, join.build, crossing,
                                        {.trace = trace, .left = a, .right = b}, "reconstructed");
    join.estimate = estimate.rows;
    if (trace != nullptr) {
      trace->Decision("dphyp", "reconstruct", TraceOutcome::kApplied, "executable_build",
                      {{"left", a},
                       {"right", b},
                       {"build_left", join.build == BuildSide::kLeft},
                       {"rows", estimate.rows.value_or(-1)},
                       {"memo_cost", memo[set].cost},
                       {"cost", estimate.cost},
                       {"peak_bytes", estimate.memory.peak}});
    }
    return {.root = std::make_shared<const LogicalNode>(std::move(join)), .estimate = estimate};
  }

  Built Rebuild() {
    const auto all = Narrow<JoinMask>(memo.size() - 1);
    auto root = Build(all);
    ANTB1_CHECK(leaves == all);
    ANTB1_CHECK(std::ranges::all_of(accounted, [](bool done) { return done; }));
    return root;
  }
};

}  // namespace

InnerJoinResult SearchInnerJoins(const LogicalNodePtr& root, RowEstimates& estimates,
                                 int64_t build_side_ratio, DPhypLimits limits) {
  JoinSearchReason reason{};
  auto region =
      ExtractJoinRegion(root, JoinRegionMode::kInner, nullptr, &reason, estimates.trace());
  if (!region) {
    return {.root = root, .reason = reason};
  }
  return SearchInnerRegion(root, *region, estimates, build_side_ratio, limits, estimates.trace());
}

InnerJoinResult SearchInnerRegion(const LogicalNodePtr& root, JoinRegion& region,
                                  RowEstimates& estimates, int64_t build_side_ratio,
                                  DPhypLimits limits, PlannerTrace* trace) {
  InnerJoinResult result{.root = root};
  NumberForSearch(region, trace);
  const auto filters =
      region.joins.size() > 1 ? ScanFilterMode::kDistinctDomains : ScanFilterMode::kStrongest;
  const auto inputs = DescribeInnerInputs(region, estimates, &result.reason, filters, trace);
  if (!inputs) {
    return result;
  }
  InnerGraph g{.region = region, .inputs = *inputs};
  result.reason = g.Collect(trace);
  if (result.reason != JoinSearchReason::kNone) {
    return result;
  }
  result.hyperedges = g.graph.size();
  g.PricePayload();
  const JoinCostInputs payload{
      .comparisons = g.comparisons, .columns = g.columns, .build_side_ratio = build_side_ratio};
  const auto cost_keys = g.CostKeys();
  auto* detail = trace != nullptr && trace->WantsSearch() ? trace : nullptr;
  JoinCostModel model(inputs->relations, cost_keys, payload, detail);
  Pricing price{.g = g,
                .model = model,
                .ratio = build_side_ratio,
                .limits = limits,
                .widths = std::vector<int64_t>(std::size_t{1} << region.inputs.size(), -1)};
  const auto initial = price.Input(trace);
  result.input_cost = initial.cost;
  result.input_peak_bytes = initial.memory.peak;
  result.inferred_keys = g.keys.size() - g.written_keys;
  // Preserve the work-only search for unlimited sessions. With a finite
  // limit, proving every order fits removes memory from dominance, but
  // differing row estimates can still affect an ancestor's build side.
  const bool all_fit = price.AllFit(trace);
  if (all_fit) {
    price.limits.memory_limit.reset();
  }
  DPhypProblem problem{
      .relations = inputs->relations, .keys = cost_keys, .graph = g.graph, .inputs = payload};
  if (limits.memory_limit && all_fit && price.ConstantRows(trace)) {
    problem.fixed_build = BuildSide::kRight;
  }
  if (trace != nullptr) {
    std::string_view strategy = "work_only";
    if (problem.fixed_build) {
      strategy = "constant_rows";
    } else if (limits.memory_limit) {
      strategy = all_fit ? "all_fit" : "memory_frontier";
    }
    TraceDPhypInputs(*trace, region, inputs->relations, limits, build_side_ratio, strategy);
    if (trace->WantsSearch()) {
      g.TraceEdges(*trace);
    }
  }
  const auto search = !limits.memory_limit || problem.fixed_build
                          ? SearchDPhyp(problem, limits, nullptr, detail)
                          : MemorySearch{.price = price, .trace = detail}.Solve();
  result.search = search.status;
  result.pairs = search.pairs;
  result.entries = search.entries;
  result.work = search.work;
  if (search.status == DPhypStatus::kComplete) {
    // Preserve J13's first comparison for an unlimited session. The
    // emitted build can reprice a memo tie in either direction. A finite
    // budget needs the executable peak even when the work estimate ties.
    result.best_cost = search.memo.back().cost;
    const bool skip = !limits.memory_limit && result.best_cost >= result.input_cost;
    if (trace != nullptr) {
      const std::string_view reason = skip ? "no_work_saving" : "verify_saving";
      trace->Decision("cost", "reprice", skip ? TraceOutcome::kSkipped : TraceOutcome::kApplied,
                      limits.memory_limit ? "need_peak" : reason,
                      {{"input_cost", result.input_cost}, {"memo_cost", result.best_cost}});
    }
    if (skip) {
      return result;
    }
    Winner winner{.g = g,
                  .price = price,
                  .trace = trace,
                  .memo = search.memo,
                  .accounted = std::vector<bool>(g.spans.size())};
    auto candidate = winner.Rebuild();
    // The work-only search can predict a different build side. Always
    // compare the actual choices, including the original tree on a tie.
    result.best_cost = candidate.estimate.cost;
    result.best_peak_bytes = candidate.estimate.memory.peak;
    if (BetterJoinOrder(result.best_cost, result.best_peak_bytes, result.input_cost,
                        result.input_peak_bytes, limits.memory_limit, {.trace = trace})) {
      result.root = inputs->Restore(region, root, std::move(candidate.root));
    }
  }
  return result;
}

}  // namespace antb1::plan
