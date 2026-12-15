#include "directed_join_search.h"

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#include "antb1/common/check.h"
#include "antb1/common/int128.h"
#include "antb1/plan/join_kind.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/optimizer.h"
#include "antb1/plan/types.h"

#include "dphyp.h"
#include "inner_join_inputs.h"
#include "join_conflicts.h"
#include "join_cost.h"
#include "join_graph.h"
#include "join_region.h"
#include "join_statistics.h"

namespace antb1::plan {
namespace {

using Rows = std::optional<int64_t>;

// A subset alone no longer describes the result. Keep separate entries for
// distinct consumed operators, visibility, pipelines and row estimates.
// CD-C checks padding-sensitive rotations. Prepare already excludes unsafe
// domain reductions, so no later decision needs a separate padding mask.
// In particular, a more expensive child can make its parent cheaper.
struct Output {
  JoinMask used = 0;
  JoinMask visible = 0;
  bool streaming = true;  // A preserved build requires a streaming probe.
  Rows rows;
  auto operator<=>(const Output&) const = default;
};

// Group fields with identical lifetimes so a wide projection does not
// add a per-column loop to every candidate split.
struct Lifetime {
  JoinMask source = 0;  // the input occurrence or the operator that made a mark
  JoinMask consumers = 0;
  auto operator<=>(const Lifetime&) const = default;
};

struct Width {
  int64_t words = 0;
  int64_t gather = 0;
};

struct Payload {
  Lifetime lifetime;
  Width width;
};

// A fixed-width gather copies at least one word. Use the same 32-byte
// VARCHAR estimate as the inner search. JoinRowRef gathers of packed
// booleans take the slice path in gather.cc, unpacking and repacking bits.
Width FieldWidth(LogicalType type) {
  if (type == LogicalType::kBoolean) {
    return {.words = 1, .gather = 2};
  }
  if (type == LogicalType::kVarchar) {
    return {.words = 4, .gather = 4};
  }
  const bool wide =
      type == LogicalType::kHugeInt ||
      (type == LogicalType::kDecimal && type.width() > LogicalType::kMaxNarrowDecimalWidth);
  const int64_t words = wide ? 2 : 1;
  return {.words = words, .gather = words};
}

std::vector<Payload> DescribePayload(const JoinRegion& region, const InnerInputs& inputs) {
  std::map<ColumnId, Lifetime> fields;
  const auto field = [&](ColumnId id) -> Lifetime& {
    const auto& column = region.SourceOf(id);
    return fields.try_emplace(column.source, Lifetime{.source = column.Visibility()}).first->second;
  };
  // Price the same output contract before and after a reorder. Restore
  // can introduce a projection that reads all these columns, even when
  // the old root join had a narrower needed_above hint.
  for (const auto id : region.output) {
    field(id).consumers = std::numeric_limits<JoinMask>::max();
  }
  for (std::size_t i = 0; i < region.joins.size(); ++i) {
    const auto& join = region.joins[i].node();
    for (const auto& key : join.keys) {
      field(key.left.id).consumers |= JoinVertex(i);
      field(key.right.id).consumers |= JoinVertex(i);
    }
    std::vector<ColumnId> reads;
    for (const auto& residual : join.residual) {
      CollectColumnIds(*residual, reads);
    }
    for (const auto id : reads) {
      field(id).consumers |= JoinVertex(i);
    }
  }
  std::map<Lifetime, Width> groups;
  for (const auto& [id, lifetime] : fields) {
    auto& total = groups[lifetime];
    const auto width = FieldWidth(inputs.Column(id).column.type);
    total.words += width.words;
    total.gather += width.gather;
  }
  std::vector<Payload> payload;
  payload.reserve(groups.size());
  for (const auto& [lifetime, width] : groups) {
    payload.push_back({.lifetime = lifetime, .width = width});
  }
  return payload;
}

// Each operation owns its keys and all of its residuals. In particular two
// equalities in a SEMI join constrain one witness, even if they read different
// probes. All discovery edges of an operation share a single identity.
struct Operation {
  JoinKind kind;
  JoinMask reads = 0;
  std::vector<JoinEdge> keys;
  std::vector<std::size_t> crossing;
  bool has_residual = false;
  bool witness_has_null = false;
  // Fraction of non-NULL probe keys for NOT IN. Unknown keeps every probe
  // eligible for the coverage estimate.
  std::optional<NullableKey> nullable_probe;

  int64_t Survivors(int64_t probe, int64_t witness) const {
    if (witness == 0) {
      return kind == JoinKind::kSemi ? 0 : probe;
    }
    if (kind == JoinKind::kNullAwareAnti) {
      if (witness_has_null) {
        return 0;
      }
      if (nullable_probe) {
        probe = SaturatedEstimate(Int128{probe} * nullable_probe->non_null / nullable_probe->rows);
      }
    }
    if (has_residual) {
      return probe;  // Unknown coverage. Do not predict a reduction for either kind.
    }
    // Estimate a composite key by its most selective component. A repeated
    // witness never multiplies a probe. ANTI keeps the complement.
    int64_t matched = probe;
    for (const auto& key : keys) {
      if (!key.a_domain || !key.b_domain) {
        return probe;
      }
      const auto domain = *key.a_domain;
      const auto covered = std::min(witness, *key.b_domain);
      if (domain == 0 || covered == 0) {
        matched = 0;
        break;
      }
      if (covered < domain) {
        matched = std::min(matched, SaturatedEstimate(Int128{probe} * covered / domain));
      }
    }
    return kind == JoinKind::kSemi ? matched : probe - matched;
  }

  Rows Estimate(Rows left, Rows right) const {
    const auto traits = Traits(kind);
    if (traits.appends_mark || traits.single_match || traits.one_row) {
      return left;
    }
    if (!left || !right) {
      return std::nullopt;
    }
    if (traits.filters_left) {
      return Survivors(*left, *right);
    }
    const auto matches = JoinRowsOf(keys, *left, *right, crossing);
    return PaddedJoinRows(kind, matches, *left, *right);
  }

  BuildSide Executable(BuildSide proposed, bool right_streams) const {
    if (proposed == BuildSide::kLeft &&
        (!Traits(kind).may_build_left || (keys.empty() && kind == JoinKind::kLeft) ||
         (EmitsBuildRows(kind, proposed) && !right_streams))) {
      return BuildSide::kRight;
    }
    return proposed;
  }

  BuildSide Build(const Output& left, const Output& right, int64_t ratio) const {
    const auto threshold = kind == JoinKind::kLeft ? std::max(ratio, kPreservedBuildRatio) : ratio;
    return Executable(ChooseBuildSide(left.rows, right.rows, threshold), right.streaming);
  }

  Output Produce(const Output& left, const Output& right, BuildSide side, std::size_t index) const {
    const auto& probe = side == BuildSide::kLeft ? right : left;
    const auto traits = Traits(kind);
    JoinMask visible = left.visible;
    if (traits.outputs_right) {
      visible |= right.visible;
    }
    if (traits.appends_mark) {
      visible |= MarkBit(index);
    }
    return {.used = left.used | right.used | JoinVertex(index),
            .visible = visible,
            .streaming = probe.streaming && !EmitsBuildRows(kind, side),
            .rows = Estimate(left.rows, right.rows)};
  }

  int64_t Cost(const Output& left, const Output& right, const Output& output, BuildSide side,
               const std::vector<Payload>& payload) const {
    constexpr int64_t kUnknown = std::numeric_limits<int64_t>::max();
    const auto& build = side == BuildSide::kLeft ? left : right;
    const auto& probe = side == BuildSide::kLeft ? right : left;
    const int64_t emitted = output.rows.value_or(kUnknown);
    const int64_t held = build.rows.value_or(kUnknown);
    Int128 work = Int128{emitted} + held;
    const auto traits = Traits(kind);
    // ONE-ROW broadcasts slices of a prebuilt vector. It does no hash
    // probe and gathers no build values per row (NextOneRow).
    if (traits.one_row) {
      return SaturatedEstimate(work);
    }
    const auto matches = [&] {
      return left.rows && right.rows ? JoinRowsOf(keys, *left.rows, *right.rows, crossing)
                                     : kUnknown;
    };
    if (keys.empty()) {
      work += Int128{left.rows.value_or(kUnknown)} * right.rows.value_or(kUnknown);
    } else if (traits.filters_left || traits.appends_mark || traits.single_match) {
      work += probe.rows.value_or(kUnknown);
      // A lookup with a residual must assemble and test candidate pairs
      // before deciding which probes matched.
      if (has_residual) {
        // A proven SINGLE has at most one candidate per probe.
        const auto pairs = traits.single_match ? std::min(matches(), emitted) : matches();
        work += Int128{2} * pairs;
      }
    }
    // LEFT has to emit a padded row for every unmatched preserved row.
    // A right build reads payload only for matches. FULL's row estimate
    // includes both padding bounds, including the entire build.
    int64_t gathered = emitted;
    if (kind == JoinKind::kLeft) {
      const auto pairs = matches();
      work += emitted - pairs;
      if (side == BuildSide::kRight) {
        gathered = pairs;
      }
    } else if (kind == JoinKind::kFull) {
      gathered = SaturatedEstimate(Int128{matches()} + held);
    }
    // A preserved build (including left-build SEMI or ANTI) gathers
    // its own rows. A hidden right witness contributes no output fields.
    if (traits.outputs_right || EmitsBuildRows(kind, side)) {
      const auto spent = left.used | right.used;
      Width live;
      for (const auto& [life, width] : payload) {
        // GatherBuild reads retained keys too, even on their last use.
        if ((life.source & build.visible) != 0 && (life.consumers & ~spent) != 0) {
          live.words += width.words;
          live.gather += width.gather;
        }
      }
      // The base charge covers one word of the build key. Price the
      // rest of a wide or composite key just like other live columns.
      if (!keys.empty()) {
        --live.words;
        --live.gather;
      }
      work += (Int128{held} * live.words) + (Int128{gathered} * live.gather);
    }
    return SaturatedEstimate(work);
  }
};

struct Problem {
  const JoinRegion& region;
  const InnerInputs& inputs;
  std::vector<JoinEligibility> eligibility;
  std::vector<Payload> payload;
  std::vector<Operation> operations;
  std::vector<JoinHyperedge> graph;
  JoinMask outputs = 0;

  JoinSearchReason Prepare() {
    JoinMask padded = 0;
    for (const auto id : region.output) {
      outputs |= region.SourceOf(id).Visibility();
    }
    for (const auto& op : region.joins) {
      const auto& join = op.node();
      Operation operation{.kind = join.kind, .has_residual = !join.residual.empty()};
      for (const auto& key : join.keys) {
        auto edge = inputs.Key(region, key);
        if (!edge) {
          return JoinSearchReason::kUnsupportedKey;
        }
        const auto sources = JoinVertex(edge->a) | JoinVertex(edge->b);
        operation.reads |= sources;
        // Earlier outer joins can invalidate a scan's non-NULL proof.
        if (!key.null_equal || (padded & sources) == 0) {
          inputs.SetDomains(*edge);
        }
        if (join.kind == JoinKind::kNullAwareAnti) {
          // A filter or a join on the matching side may remove the NULL.
          operation.witness_has_null = op.right == JoinVertex(edge->b) &&
                                       std::holds_alternative<ScanNode>(*region.inputs[edge->b]) &&
                                       inputs.Column(edge->b_key).nullable_scan.has_value();
          if ((padded & JoinVertex(edge->a)) == 0 &&
              std::holds_alternative<ScanNode>(*region.inputs[edge->a])) {
            operation.nullable_probe = inputs.Column(edge->a_key).nullable_scan;
          }
        }
        operation.crossing.push_back(operation.keys.size());
        operation.keys.push_back(*edge);
      }
      bool connected = !join.keys.empty();
      for (std::size_t i = 0; i < join.residual.size(); ++i) {
        const auto& expr = join.residual[i];
        if (!IsDeterministic(expr)) {
          return JoinSearchReason::kVolatileExpression;
        }
        if (!CanEvaluateOnUnmatchedRow(*expr, op.original)) {
          return JoinSearchReason::kUnsafeResidual;
        }
        const auto& residual = op.residuals[i];
        operation.reads |= residual.reads;
        connected =
            connected || ((residual.inputs & op.left) != 0 && (residual.inputs & op.right) != 0);
      }
      // Separate single-side terms cannot connect a Cartesian product.
      if (join.kind == JoinKind::kInner && !connected) {
        return JoinSearchReason::kCrossProduct;
      }
      if (Traits(join.kind).pads_left) {
        padded |= op.left;
      }
      if (Traits(join.kind).pads_right) {
        padded |= op.right;
      }
      const auto& endpoints = eligibility[operations.size()];
      // Directed discovery numbers whole condition bundles. A predicate-free
      // ONE-ROW has several possible probes but still consumes one operator.
      const JoinPredicateId id{operations.size()};
      for (const JoinMask anchor : endpoints.LeftEndpoints()) {
        graph.emplace_back(anchor, endpoints.right, id);
      }
      operations.push_back(std::move(operation));
    }
    payload = DescribePayload(region, inputs);
    return JoinSearchReason::kNone;
  }

  int64_t InputCost() const {
    std::vector<Output> outputs_by_set(std::size_t{1} << region.inputs.size());
    for (std::size_t i = 0; i < region.inputs.size(); ++i) {
      outputs_by_set[JoinVertex(i)] = {.visible = JoinVertex(i), .rows = inputs.relations[i].rows};
    }
    Int128 cost = 0;
    for (std::size_t i = 0; i < operations.size(); ++i) {
      const auto& op = region.joins[i];
      const auto& left = outputs_by_set[op.left];
      const auto& right = outputs_by_set[op.right];
      const auto side = operations[i].Executable(op.node().build, right.streaming);
      const auto output = operations[i].Produce(left, right, side, i);
      outputs_by_set[op.left | op.right] = output;
      cost += operations[i].Cost(left, right, output, side, payload);
    }
    return SaturatedEstimate(cost);
  }
};

struct Choice {
  int64_t cost = 0;
  std::size_t index = 0;  // input for a leaf, operator otherwise
  Rows rows;
  BuildSide build = BuildSide::kRight;
  bool reversed = false;
  const Choice* left = nullptr;
  const Choice* right = nullptr;
};

struct Search {
  const Problem& problem;
  int64_t ratio;
  DPhypLimits limits;
  DirectedJoinResult& result;
  // The enumerator completes each size before visiting its parents. References
  // to the chosen children remain stable for the lifetime of this search.
  std::vector<std::map<Output, Choice>> memo;

  bool Retain(JoinMask set, const Output& properties, const Choice& plan) {
    auto& entries = memo[set];
    const auto prior = entries.find(properties);
    if (prior != entries.end()) {
      if (plan.cost < prior->second.cost) {
        prior->second = plan;
      }
      return true;
    }
    if (result.entries == limits.max_entries) {
      result.search = DPhypStatus::kMemoLimit;
      return false;
    }
    ++result.entries;
    entries.emplace(properties, plan);
    return true;
  }

  bool CanHide(JoinMask hidden, JoinMask used) const {
    if ((hidden & problem.outputs) != 0) {
      return false;
    }
    for (std::size_t i = 0; i < problem.operations.size(); ++i) {
      if ((used & JoinVertex(i)) == 0 && (hidden & problem.operations[i].reads) != 0) {
        return false;
      }
    }
    return true;
  }

  bool Combine(JoinMask a, JoinMask b) {
    for (const auto& [x, left] : memo[a]) {
      for (const auto& [y, right] : memo[b]) {
        // Charge an attempted orientation even if the directed edge forbids it.
        if (result.work == limits.max_work) {
          result.search = DPhypStatus::kWorkLimit;
          return false;
        }
        ++result.work;
        const auto visible = x.visible | y.visible;
        for (std::size_t i = 0; i < problem.operations.size(); ++i) {
          const auto& op = problem.operations[i];
          const auto& rule = problem.eligibility[i];
          if (((x.used | y.used) & JoinVertex(i)) != 0 || (op.reads & visible) != op.reads) {
            continue;
          }
          const bool reversed = !rule.Applies(a, b);
          // A logical FULL swap reorients the keys. Executable still
          // requires a right build, now on the opposite input.
          const bool commutes = op.kind == JoinKind::kInner || op.kind == JoinKind::kFull;
          if (reversed && (!commutes || !rule.Applies(b, a))) {
            continue;
          }
          const JoinMask used = x.used | y.used | JoinVertex(i);
          const auto traits = Traits(op.kind);
          // A witness is indivisible. Optimize its interior, but never hide
          // a different collection of inputs or a still-live column.
          if (!traits.outputs_right &&
              (b != problem.region.joins[i].right || !CanHide(y.visible, used))) {
            continue;
          }
          const auto side = op.Build(x, y, ratio);
          const auto output = op.Produce(x, y, side, i);
          const int64_t cost = SaturatedEstimate(Int128{left.cost} + right.cost +
                                                 op.Cost(x, y, output, side, problem.payload));
          if ((a | b) == memo.size() - 1) {
            ++result.complete_orders;
          }
          if (!Retain(a | b, output,
                      {.cost = cost,
                       .index = i,
                       .rows = output.rows,
                       .build = side,
                       .reversed = reversed,
                       .left = &left,
                       .right = &right})) {
            return false;
          }
        }
      }
    }
    return true;
  }

  const Choice* Solve() {
    const auto n = problem.region.inputs.size();
    for (std::size_t i = 0; i < n; ++i) {
      const auto rows = problem.inputs.relations[i].rows;
      if (!Retain(JoinVertex(i), {.visible = JoinVertex(i), .rows = rows},
                  {.index = i, .rows = rows})) {
        return nullptr;
      }
    }
    const auto pairs = DiscoverDPhypPairs(n, problem.graph, limits.max_work);
    result.work = pairs.work;
    if (!pairs.complete) {
      result.search = DPhypStatus::kWorkLimit;
      return nullptr;
    }
    for (const auto& bucket : pairs.buckets) {
      for (const auto& [a, b] : bucket) {
        if (memo[a].empty() || memo[b].empty()) {
          continue;
        }
        ++result.pairs;
        if (!Combine(a, b) || !Combine(b, a)) {
          return nullptr;
        }
      }
    }
    const Choice* best = nullptr;
    for (const auto& [properties, choice] : memo.back()) {
      ANTB1_CHECK(properties.used == JoinVertex(n - 1) - 1);
      if (best == nullptr || choice.cost < best->cost) {
        best = &choice;
      }
    }
    result.search = best == nullptr ? DPhypStatus::kNoPlan : DPhypStatus::kComplete;
    return best;
  }
};

struct Winner {
  const Problem& problem;
  JoinMask leaves = 0;
  JoinMask used = 0;

  LogicalNodePtr Build(const Choice& plan) {
    const auto& region = problem.region;
    const auto bit = JoinVertex(plan.index);
    if (plan.left == nullptr) {
      ANTB1_CHECK((leaves & bit) == 0);
      leaves |= bit;
      return region.inputs[plan.index];
    }
    ANTB1_CHECK((used & bit) == 0);
    used |= bit;
    const auto& op = problem.operations[plan.index];
    const auto& original = region.joins[plan.index].node();
    JoinNode join{.kind = op.kind,
                  .left = Build(*plan.left),
                  .right = Build(*plan.right),
                  .mark = original.mark,
                  .build = plan.build,
                  .estimate = plan.rows,
                  .span = original.span};
    if (Traits(op.kind).pads_right) {
      join.left_input_estimate = plan.left->rows;
      join.right_input_estimate = plan.right->rows;
    }
    for (const auto& key : op.keys) {
      const auto& a = problem.inputs.Column(key.a_key).column;
      const auto& b = problem.inputs.Column(key.b_key).column;
      join.keys.push_back({.left = plan.reversed ? b : a,
                           .right = plan.reversed ? a : b,
                           .null_equal = key.null_equal});
    }
    for (const auto& expr : original.residual) {
      join.residual.push_back(MapColumns(expr, [&](ColumnExpr read) {
        read.id = region.SourceOf(read.id).source;
        return read;
      }));
    }
    return std::make_shared<const LogicalNode>(std::move(join));
  }
};

}  // namespace

DirectedJoinResult SearchDirectedJoins(const LogicalNodePtr& root, RowEstimates& estimates,
                                       int64_t build_side_ratio, DPhypLimits limits) {
  JoinSearchReason reason{};
  const auto region = ExtractJoinRegion(root, JoinRegionMode::kDirected, nullptr, &reason);
  if (!region) {
    return {.root = root, .reason = reason};
  }
  if (std::ranges::all_of(
          region->joins, [](const RegionJoin& op) { return op.node().kind == JoinKind::kInner; })) {
    return {.root = root, .reason = JoinSearchReason::kUnsupportedJoinShape};
  }
  return SearchDirectedRegion(root, *region, estimates, build_side_ratio, limits);
}

DirectedJoinResult SearchDirectedRegion(const LogicalNodePtr& root, const JoinRegion& region,
                                        RowEstimates& estimates, int64_t build_side_ratio,
                                        DPhypLimits limits) {
  DirectedJoinResult result{.root = root};
  const auto inputs = DescribeInnerInputs(region, estimates, &result.reason);
  if (!inputs) {
    return result;
  }
  Problem problem{.region = region, .inputs = *inputs, .eligibility = DetectJoinConflicts(region)};
  result.reason = problem.Prepare();
  if (result.reason != JoinSearchReason::kNone) {
    return result;
  }
  result.hyperedges = problem.graph.size();
  result.input_cost = problem.InputCost();
  Search search{.problem = problem, .ratio = build_side_ratio, .limits = limits, .result = result};
  search.memo.resize(std::size_t{1} << region.inputs.size());
  if (const auto* best = search.Solve()) {
    result.best_cost = best->cost;
    if (best->cost < result.input_cost) {
      Winner winner{.problem = problem};
      auto tree = winner.Build(*best);
      ANTB1_CHECK(winner.leaves == search.memo.size() - 1);
      ANTB1_CHECK(winner.used == JoinVertex(region.joins.size()) - 1);
      result.root = inputs->Restore(region, root, std::move(tree));
    }
  }
  return result;
}

}  // namespace antb1::plan
