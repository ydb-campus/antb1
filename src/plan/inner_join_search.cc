#include "inner_join_search.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/type.h>

#include "antb1/common/check.h"
#include "antb1/common/int128.h"
#include "antb1/common/narrow.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/optimizer.h"
#include "antb1/plan/types.h"

#include "dphyp.h"
#include "inner_join_inputs.h"
#include "join_cost.h"
#include "join_graph.h"
#include "join_order.h"
#include "join_region.h"
#include "join_statistics.h"
#include "key_type.h"
#include "logical_plan_internal.h"

namespace antb1::plan {
namespace {

// SubsetRows rounds as it incorporates each input. A second search must use
// the same order even after the first one changed the tree and pruned scans.
// Number by the smallest surviving source id, independent of projection aliases.
void NumberForSearch(JoinRegion& region) {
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
    const auto [i, source] = region.SourceOf(id);
    auto& first = order[i].first;
    if (first == kNoColumnId || source < first) {
      first = source;
    }
  }
  std::ranges::sort(order);
  std::vector<std::size_t> index(n);
  auto inputs = std::exchange(region.inputs, {});
  region.inputs.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    index[order[i].second] = i;
    region.inputs.push_back(std::move(inputs[order[i].second]));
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
    column.input = index[column.input];
  }
  for (auto& op : region.joins) {
    op.left = renumber(op.left);
    op.right = renumber(op.right);
    for (auto& edge : op.keys) {
      edge = JoinHyperedge(renumber(edge.left()), renumber(edge.right()), edge.predicate());
    }
    for (auto& residual : op.residuals) {
      residual.inputs = renumber(residual.inputs);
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

  const InnerColumn& Column(ColumnId source) const {
    const auto it = inputs.columns.find(source);
    ANTB1_CHECK(it != inputs.columns.end());
    return it->second;
  }

  bool AddKey(const JoinKey& key, const JoinHyperedge& edge) {
    const auto& a = region.SourceOf(key.left.id);
    const auto& b = region.SourceOf(key.right.id);
    const auto type = Column(a.source).column.type;
    if (type != Column(b.source).column.type || type != key.left.type || type != key.right.type ||
        !KeyType(type, type)) {
      return false;
    }
    keys.push_back({.a = a.input,
                    .b = b.input,
                    .a_key = a.source,
                    .b_key = b.source,
                    .null_equal = key.null_equal});
    graph.push_back(edge);
    return true;
  }

  void CloseEqualities() {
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
      InferJoinEdges(group);
      for (const auto& key : std::span(group).subspan(written)) {
        keys.push_back(key);
        graph.emplace_back(JoinVertex(key.a), JoinVertex(key.b), JoinPredicateId{spans.size()});
        spans.push_back(region.joins.back().node().span);
      }
    }
    for (auto& key : keys) {
      const auto& a = Column(key.a_key);
      const auto& b = Column(key.b_key);
      // The domains count non-NULLs only. When NULL can match NULL, even an
      // all-NULL column gives no evidence that the join is empty.
      if (!key.null_equal || a.non_null || b.non_null) {
        key.a_domain = a.domain;
        key.b_domain = b.domain;
      }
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
      mask |= JoinVertex(region.SourceOf(id).input);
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

  bool Collect() {
    for (const RegionJoin& op : region.joins) {
      const auto& join = op.node();
      for (std::size_t i = 0; i < op.keys.size(); ++i) {
        if (!AddKey(join.keys[i], op.keys[i])) {
          return false;
        }
        spans.push_back(join.span);
      }
      for (std::size_t i = 0; i < op.residuals.size(); ++i) {
        const auto& expr = join.residual[i];
        if (!IsDeterministic(expr) || !CanEvaluateOnUnmatchedRow(*expr, op.original)) {
          return false;
        }
        const auto [id, reads] = op.residuals[i];
        // A constant or a single-input test has no split of its own. Anchor it to
        // the smallest new subtree containing all inputs of the original operator.
        const JoinMask required = std::popcount(reads) < 2 ? op.left | op.right : reads;
        residuals.push_back(
            {.id = id, .required = required, .expr = MapColumns(expr, [&](ColumnExpr read) {
                                               read.id = region.SourceOf(read.id).source;
                                               return read;
                                             })});
        spans.push_back(join.span);
      }
    }
    written_keys = keys.size();
    CloseEqualities();
    for (const auto& residual : residuals) {
      Connect(residual);
    }
    return true;
  }

  // Match the binder's payload model. Direct aliases share one live value.
  void PricePayload() {
    if (comparisons.empty()) {
      return;
    }
    std::map<ColumnId, std::size_t> positions;
    const auto remember = [&](ColumnId id) -> JoinCostColumn& {
      const auto [it, inserted] = positions.try_emplace(id, columns.size());
      if (inserted) {
        const int64_t bits = ToArrow(Column(id).column.type)->bit_width();
        columns.push_back(
            {.relation = region.SourceOf(id).input, .bytes = bits > 0 ? (bits + 7) / 8 : 32});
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

struct Built {
  LogicalNodePtr root;
  std::optional<int64_t> rows;
};

struct Winner {
  const InnerGraph& g;
  JoinCostModel& model;
  std::span<const DPhypEntry> memo;
  int64_t ratio;
  Int128 cost = 0;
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
      return {.root = g.region.inputs[i], .rows = g.inputs.relations[i].rows};
    }
    auto [a, b] = memo[set].split;
    auto left = Build(a);
    auto right = Build(b);
    if (!right.rows && left.rows) {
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
      if (!enforced.Add(key)) {
        continue;
      }
      crossing.push_back(i);
      const bool forward = (a & edge.left()) != 0;
      join.keys.push_back({.left = g.Column(forward ? key.a_key : key.b_key).column,
                           .right = g.Column(forward ? key.b_key : key.a_key).column,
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
        if (join.keys.empty() && join.residual.empty()) {
          join.span = g.spans[r.id.index];
        }
        join.residual.push_back(r.expr);
      }
    }
    if (join.keys.empty()) {
      ANTB1_CHECK(!join.residual.empty());
    }
    join.build = ChooseBuildSide(left.rows, right.rows, ratio);
    cost += model.StepCost(a, b, join.build);
    // Unknown counts stay unknown through the join. Dividing a sentinel by a
    // large domain could otherwise make an unknown subtree look cheap to build.
    if (left.rows && right.rows) {
      join.estimate = JoinRowsOf(g.keys, *left.rows, *right.rows, crossing);
    }
    const auto rows = join.estimate;
    return {.root = std::make_shared<const LogicalNode>(std::move(join)), .rows = rows};
  }

  LogicalNodePtr Restore(const LogicalNodePtr& original) {
    const auto all = Narrow<JoinMask>(memo.size() - 1);
    auto root = Build(all).root;
    ANTB1_CHECK(leaves == all);
    ANTB1_CHECK(std::ranges::all_of(accounted, [](bool done) { return done; }));
    if (OutputIds(*root) != g.region.output) {
      const auto* top = DirectProject(original);
      ProjectNode project{
          .input = std::move(root), .ids = g.region.output, .span = SpanOf(*original)};
      for (std::size_t i = 0; i < project.ids.size(); ++i) {
        const auto source = g.region.SourceOf(project.ids[i]).source;
        auto column = top != nullptr ? top->columns[i] : g.Column(source).column;
        column.id = source;
        project.columns.push_back(std::move(column));
      }
      root = std::make_shared<const LogicalNode>(std::move(project));
    }
    ANTB1_CHECK(OutputIds(*root) == g.region.output);
    ANTB1_CHECK(HasResolvableColumns(root));
    return PruneForMaterialization(root);
  }
};

}  // namespace

InnerJoinResult SearchInnerJoins(const LogicalNodePtr& root, RowEstimates& estimates,
                                 int64_t build_side_ratio, DPhypLimits limits) {
  InnerJoinResult result{.root = root};
  auto region = ExtractJoinRegion(root);
  if (!region) {
    return result;
  }
  NumberForSearch(*region);
  const auto inputs = DescribeInnerInputs(*region, estimates);
  if (!inputs) {
    return result;
  }
  InnerGraph g{.region = *region, .inputs = *inputs};
  if (!g.Collect()) {
    return result;
  }
  g.PricePayload();
  const JoinCostInputs payload{
      .comparisons = g.comparisons, .columns = g.columns, .build_side_ratio = build_side_ratio};
  const auto cost_keys = g.CostKeys();
  JoinCostModel model(inputs->relations, cost_keys, payload);
  Int128 cost = 0;
  for (const auto& op : region->joins) {
    cost += model.StepCost(op.left, op.right, op.node().build);
  }
  result.input_cost = SaturatedEstimate(cost);
  result.inferred_keys = g.keys.size() - g.written_keys;
  const auto search = SearchDPhyp(
      {.relations = inputs->relations, .keys = cost_keys, .graph = g.graph, .inputs = payload},
      limits);
  result.search = search.status;
  result.entries = search.entries;
  result.work = search.work;
  if (search.status == DPhypStatus::kComplete) {
    result.best_cost = search.memo.back().cost;
    if (result.best_cost < result.input_cost) {
      Winner winner{.g = g,
                    .model = model,
                    .memo = search.memo,
                    .ratio = build_side_ratio,
                    .accounted = std::vector<bool>(g.spans.size())};
      auto candidate = winner.Restore(root);
      // Conservative single-divisor estimates at emission may change the build
      // side from the subset model's prediction. Compare the actual choices.
      result.best_cost = SaturatedEstimate(winner.cost);
      if (result.best_cost < result.input_cost) {
        result.root = std::move(candidate);
      }
    }
  }
  return result;
}

}  // namespace antb1::plan
