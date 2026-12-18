#include "directed_join_search.h"

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "antb1/common/check.h"
#include "antb1/common/int128.h"
#include "antb1/plan/join_kind.h"
#include "antb1/plan/join_search_reason.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/optimizer.h"
#include "antb1/plan/planner_trace.h"
#include "antb1/plan/types.h"

#include "compute_safety.h"
#include "dphyp.h"
#include "dphyp_trace.h"
#include "inner_join_inputs.h"
#include "join_conflicts.h"
#include "join_cost.h"
#include "join_graph.h"
#include "join_memory.h"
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

struct Plan {
  Output output;
  int64_t cost = 0;
  JoinMemory memory;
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
  int64_t bytes = 0;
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
    const auto type = inputs.Column(id).column.type;
    const auto width = FieldWidth(type);
    total.words += width.words;
    total.gather += width.gather;
    total.bytes += JoinFieldBytes(type);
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

  int64_t Survivors(int64_t probe, int64_t witness, std::size_t index,
                    const JoinCostTrace& context) const {
    const auto original = probe;
    const auto record = [&](std::string_view reason, int64_t rows, int64_t matched = -1,
                            const JoinEdge* controlling = nullptr) {
      if (context.trace != nullptr) {
        context.trace->Decision(
            "cost", "witness_rows", TraceOutcome::kApplied, reason,
            {{"candidate", context.candidate},
             {"operator", index},
             {"kind", std::to_underlying(kind)},
             {"probe_rows", original},
             {"witness_rows", witness},
             {"witness_has_null", witness_has_null},
             {"probe_non_null", nullable_probe ? nullable_probe->non_null : -1},
             {"probe_total", nullable_probe ? nullable_probe->rows : -1},
             {"eligible", probe},
             {"matched", matched},
             {"rows", rows},
             {"key", controlling != nullptr ? controlling - keys.data() : -1},
             {"probe_key",
              std::to_underlying(controlling != nullptr ? controlling->a_key : kNoColumnId)},
             {"witness_key",
              std::to_underlying(controlling != nullptr ? controlling->b_key : kNoColumnId)},
             {"probe_domain", controlling != nullptr ? controlling->a_domain.value_or(-1) : -1},
             {"witness_domain", controlling != nullptr ? controlling->b_domain.value_or(-1) : -1}});
      }
      return rows;
    };
    if (witness == 0) {
      return record("empty_witness", kind == JoinKind::kSemi ? 0 : probe, 0);
    }
    if (kind == JoinKind::kNullAwareAnti) {
      if (witness_has_null) {
        return record("null_witness", 0);
      }
      if (nullable_probe) {
        probe = SaturatedEstimate(Int128{probe} * nullable_probe->non_null / nullable_probe->rows);
      }
    }
    if (has_residual) {
      return record("residual_unknown", probe);
    }
    // Estimate a composite key by its most selective component. A repeated
    // witness never multiplies a probe. ANTI keeps the complement.
    int64_t matched = probe;
    const JoinEdge* controlling = nullptr;
    for (const auto& key : keys) {
      if (!key.a_domain || !key.b_domain) {
        return record("unknown_domain", probe, -1, &key);
      }
      const auto domain = *key.a_domain;
      const auto covered = std::min(witness, *key.b_domain);
      if (domain == 0 || covered == 0) {
        matched = 0;
        controlling = &key;
        break;
      }
      const auto previous = matched;
      if (covered < domain) {
        matched = std::min(matched, SaturatedEstimate(Int128{probe} * covered / domain));
      }
      if (context.trace != nullptr && (matched < previous || controlling == nullptr)) {
        controlling = &key;
      }
    }
    return kind == JoinKind::kSemi ? record("matches", matched, matched, controlling)
                                   : record("complement", probe - matched, matched, controlling);
  }

  Rows Estimate(Rows left, Rows right, std::size_t index, const JoinCostTrace& context) const {
    const auto record = [&](std::string_view reason, Rows rows, int64_t matches = -1) {
      if (context.trace != nullptr) {
        context.trace->Decision("cost", "directed_rows", TraceOutcome::kApplied, reason,
                                {{"candidate", context.candidate},
                                 {"operator", index},
                                 {"kind", std::to_underlying(kind)},
                                 {"left", context.left},
                                 {"right", context.right},
                                 {"left_rows", left.value_or(-1)},
                                 {"right_rows", right.value_or(-1)},
                                 {"matches", matches},
                                 {"rows", rows.value_or(-1)}});
      }
      return rows;
    };
    const auto traits = Traits(kind);
    if (traits.appends_mark || traits.single_match || traits.one_row) {
      return record("preserve_left", left);
    }
    if (!left || !right) {
      return record("unknown_input", std::nullopt);
    }
    if (traits.filters_left) {
      return record("witness", Survivors(*left, *right, index, context));
    }
    const auto matches = JoinRowsOf(keys, *left, *right, crossing, context.trace);
    const std::string_view reason = kind == JoinKind::kLeft ? "preserved_floor" : "matches";
    return record(kind == JoinKind::kFull ? "full_upper_bound" : reason,
                  PaddedJoinRows(kind, matches, *left, *right), matches);
  }

  int64_t Threshold(int64_t ratio) const {
    return kind == JoinKind::kLeft ? std::max(ratio, kPreservedBuildRatio) : ratio;
  }

  std::string_view BuildConstraint(bool right_streams) const {
    if (!Traits(kind).may_build_left) {
      return "right_only";
    }
    if (keys.empty() && kind == JoinKind::kLeft) {
      return "keyless_left";
    }
    if (EmitsBuildRows(kind, BuildSide::kLeft) && !right_streams) {
      return "non_streaming_probe";
    }
    return {};
  }

  BuildSide Executable(BuildSide proposed, bool right_streams) const {
    if (proposed == BuildSide::kLeft && !BuildConstraint(right_streams).empty()) {
      return BuildSide::kRight;
    }
    return proposed;
  }

  void TraceBuild(PlannerTrace& trace, const Output& left, const Output& right,
                  std::optional<int64_t> ratio, std::size_t index, std::size_t candidate,
                  BuildSide proposed, BuildSide side, bool reconstructed) const {
    if (!trace.WantsDecision("directed_build")) {
      return;
    }
    auto reason = BuildConstraint(right.streaming);
    if (reason.empty()) {
      if (!left.rows || !right.rows) {
        reason = "unknown_rows";
      } else {
        reason = *left.rows <= 0 || *right.rows <= 0 ? "nonpositive_rows" : "ratio";
      }
    }
    trace.Decision("cost", "directed_build", TraceOutcome::kApplied, reason,
                   {{"candidate", candidate},
                    {"operator", index},
                    {"kind", std::to_underlying(kind)},
                    {"left_rows", left.rows.value_or(-1)},
                    {"right_rows", right.rows.value_or(-1)},
                    {"ratio", ratio.value_or(-1)},
                    {"threshold", ratio ? Threshold(*ratio) : -1},
                    {"right_streams", right.streaming},
                    {"proposed_left", proposed == BuildSide::kLeft},
                    {"build_left", side == BuildSide::kLeft},
                    {"input_override", !ratio.has_value()},
                    {"reconstructed", reconstructed}});
  }

  Output Produce(const Output& left, const Output& right, BuildSide side, std::size_t index,
                 const JoinCostTrace& context) const {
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
            .rows = Estimate(left.rows, right.rows, index, context)};
  }

  int64_t Cost(const Output& left, const Output& right, const Output& output, BuildSide side,
               Width live, std::size_t index, const JoinCostTrace& context) const {
    constexpr int64_t kUnknown = std::numeric_limits<int64_t>::max();
    const auto& build = side == BuildSide::kLeft ? left : right;
    const auto& probe = side == BuildSide::kLeft ? right : left;
    const int64_t emitted = output.rows.value_or(kUnknown);
    const int64_t held = build.rows.value_or(kUnknown);
    const auto traits = Traits(kind);
    // Keep individual charges in the same precision as the total. Only the
    // exported measurements and the final step cost saturate to 64 bits.
    int64_t lookups = 0;
    Int128 pairs_work = 0;
    int64_t padding = 0;
    Int128 payload_work = 0;
    Int128 gather_work = 0;
    const auto finish = [&] {
      const auto step = SaturatedEstimate(Int128{emitted} + held + lookups + pairs_work + padding +
                                          payload_work + gather_work);
      if (context.trace != nullptr) {
        const std::string_view method = keys.empty() ? "nested_loop" : "keyed";
        context.trace->Decision("cost", "directed_work", TraceOutcome::kApplied,
                                traits.one_row ? "broadcast" : method,
                                {{"candidate", context.candidate},
                                 {"operator", index},
                                 {"left", context.left},
                                 {"right", context.right},
                                 {"kind", std::to_underlying(kind)},
                                 {"build_left", side == BuildSide::kLeft},
                                 {"output_work", emitted},
                                 {"build_work", held},
                                 {"lookup_work", lookups},
                                 {"pair_work", SaturatedEstimate(pairs_work)},
                                 {"padding_work", padding},
                                 {"payload_work", SaturatedEstimate(payload_work)},
                                 {"gather_work", SaturatedEstimate(gather_work)},
                                 {"step_cost", step}});
      }
      return step;
    };
    // ONE-ROW broadcasts slices of a prebuilt vector. It does no hash
    // probe and gathers no build values per row (NextOneRow).
    if (traits.one_row) {
      return finish();
    }
    const auto matches = [&] {
      return left.rows && right.rows
                 ? JoinRowsOf(keys, *left.rows, *right.rows, crossing, context.trace)
                 : kUnknown;
    };
    if (keys.empty()) {
      pairs_work = Int128{left.rows.value_or(kUnknown)} * right.rows.value_or(kUnknown);
    } else if (traits.filters_left || traits.appends_mark || traits.single_match) {
      lookups = probe.rows.value_or(kUnknown);
      // A lookup with a residual must assemble and test candidate pairs
      // before deciding which probes matched.
      if (has_residual) {
        // A proven SINGLE has at most one candidate per probe.
        const auto pairs = traits.single_match ? std::min(matches(), emitted) : matches();
        pairs_work = Int128{2} * pairs;
      }
    }
    // LEFT has to emit a padded row for every unmatched preserved row.
    // A right build reads payload only for matches. FULL's row estimate
    // includes both padding bounds, including the entire build.
    int64_t gathered = emitted;
    if (kind == JoinKind::kLeft) {
      const auto pairs = matches();
      padding = emitted - pairs;
      if (side == BuildSide::kRight) {
        gathered = pairs;
      }
    } else if (kind == JoinKind::kFull) {
      gathered = SaturatedEstimate(Int128{matches()} + held);
    }
    // A preserved build (including left-build SEMI or ANTI) gathers
    // its own rows. A hidden right witness contributes no output fields.
    if (traits.outputs_right || EmitsBuildRows(kind, side)) {
      // The base charge covers one word of the build key. Price the
      // rest of a wide or composite key just like other live columns.
      if (!keys.empty()) {
        --live.words;
        --live.gather;
      }
      payload_work = Int128{held} * live.words;
      gather_work = Int128{gathered} * live.gather;
    }
    return finish();
  }

  Plan Combine(const Plan& left, const Plan& right, BuildSide side, std::size_t index,
               const std::vector<Payload>& payload, int64_t batch_size,
               const JoinCostTrace& context) const {
    const auto& build = side == BuildSide::kLeft ? left : right;
    const auto& probe = side == BuildSide::kLeft ? right : left;
    const auto spent = left.output.used | right.output.used;
    Width live;
    for (const auto& [life, width] : payload) {
      // Include keys even on their last use. A hidden witness can still
      // need payload to evaluate the residual, though it emits none.
      if ((life.source & build.output.visible) != 0 && (life.consumers & ~spent) != 0) {
        live.words += width.words;
        live.gather += width.gather;
        live.bytes += width.bytes;
      }
    }
    const auto output = Produce(left.output, right.output, side, index, context);
    const auto step = Cost(left.output, right.output, output, side, live, index, context);
    auto bytes = JoinBuildBytes(build.output.rows, live.bytes, kind, side, !keys.empty(), context);
    int64_t window = 0;
    if (Traits(kind).one_row) {
      // The repeated values are allocated before preparing the probe.
      const auto batch = std::max<int64_t>(batch_size, 1);
      const Int128 repeated = Int128{batch} * live.bytes;
      const auto table = bytes;
      bytes = SaturatedEstimate(table + repeated);
      if (context.trace != nullptr) {
        context.trace->Decision("cost", "broadcast_memory", TraceOutcome::kApplied,
                                "repeated_values",
                                {{"candidate", context.candidate},
                                 {"operator", index},
                                 {"batch_size", batch},
                                 {"width", live.bytes},
                                 {"table_bytes", table},
                                 {"repeated_bytes", SaturatedEstimate(repeated)},
                                 {"build_bytes", bytes}});
      }
    } else {
      window = JoinProbeBytes(probe.output.rows, output.rows, live.bytes, kind, side, !keys.empty(),
                              batch_size, context);
    }
    return {.output = output,
            .cost = SaturatedEstimate(Int128{left.cost} + right.cost + step),
            .memory = CombineJoinMemory(build.memory, probe.memory, bytes, window, context)};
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

  JoinSearchReason Prepare(PlannerTrace* trace) {
    JoinMask padded = 0;
    const bool observe = trace != nullptr && trace->WantsDecision("directed_proof");
    for (const auto id : region.output) {
      outputs |= region.SourceOf(id).Visibility();
    }
    for (const auto& op : region.joins) {
      const auto& join = op.node();
      Operation operation{.kind = join.kind, .has_residual = !join.residual.empty()};
      const auto reject = [&](JoinSearchReason reason, std::size_t item) {
        if (observe) {
          std::string_view field = "residual";
          if (reason == JoinSearchReason::kUnsupportedKey) {
            field = "key";
          } else if (reason == JoinSearchReason::kCrossProduct) {
            field = "residuals";
          }
          trace->Decision("cost", "directed_proof", TraceOutcome::kRejected,
                          JoinSearchReasonName(reason),
                          {{"operator", operations.size()},
                           {"node_id", trace->NodeId(op.original)},
                           {"left", op.left},
                           {"right", op.right},
                           {field, item}});
        }
        return reason;
      };
      for (const auto& key : join.keys) {
        auto edge = inputs.Key(region, key);
        if (!edge) {
          return reject(JoinSearchReason::kUnsupportedKey, operation.keys.size());
        }
        const auto sources = JoinVertex(edge->a) | JoinVertex(edge->b);
        operation.reads |= sources;
        // Earlier outer joins can invalidate a scan's non-NULL proof.
        if (!key.null_equal || (padded & sources) == 0) {
          inputs.SetDomains(*edge, trace);
        } else if (observe) {
          trace->Decision("cost", "directed_proof", TraceOutcome::kSkipped, "padded_null_equal",
                          {{"operator", operations.size()},
                           {"key", operation.keys.size()},
                           {"left_key", std::to_underlying(edge->a_key)},
                           {"right_key", std::to_underlying(edge->b_key)},
                           {"sources", sources},
                           {"padded", padded & sources}});
        }
        if (join.kind == JoinKind::kNullAwareAnti) {
          // A filter or a join on the matching side may remove the NULL.
          const bool raw_witness = op.right == JoinVertex(edge->b) &&
                                   std::holds_alternative<ScanNode>(*region.inputs[edge->b]);
          operation.witness_has_null =
              raw_witness && inputs.Column(edge->b_key).nullable_scan.has_value();
          const bool raw_probe = (padded & JoinVertex(edge->a)) == 0 &&
                                 std::holds_alternative<ScanNode>(*region.inputs[edge->a]);
          if (raw_probe) {
            operation.nullable_probe = inputs.Column(edge->a_key).nullable_scan;
          }
          if (observe) {
            trace->Decision("cost", "directed_proof", TraceOutcome::kApplied, "null_evidence",
                            {{"operator", operations.size()},
                             {"raw_witness", raw_witness},
                             {"witness_has_null", operation.witness_has_null},
                             {"raw_probe", raw_probe},
                             {"padded_probe", (padded & JoinVertex(edge->a)) != 0},
                             {"probe_fraction_known", operation.nullable_probe.has_value()}});
          }
        }
        operation.crossing.push_back(operation.keys.size());
        operation.keys.push_back(*edge);
      }
      bool connected = !join.keys.empty();
      for (std::size_t i = 0; i < join.residual.size(); ++i) {
        const auto& expr = join.residual[i];
        const auto proof = CheckJoinExpression(expr, op.original, JoinExpression::kResidual, trace);
        if (proof == ReorderProof::kVolatile) {
          return reject(JoinSearchReason::kVolatileExpression, i);
        }
        if (proof == ReorderProof::kUnsafe) {
          return reject(JoinSearchReason::kUnsafeResidual, i);
        }
        const auto& residual = op.residuals[i];
        operation.reads |= residual.reads;
        connected =
            connected || ((residual.inputs & op.left) != 0 && (residual.inputs & op.right) != 0);
      }
      // Separate single-side terms cannot connect a Cartesian product.
      if (join.kind == JoinKind::kInner && !connected) {
        return reject(JoinSearchReason::kCrossProduct, join.residual.size());
      }
      if (observe) {
        const std::string_view reason = connected ? "residual_connects" : "directed";
        trace->Decision("cost", "directed_proof", TraceOutcome::kApplied,
                        !join.keys.empty() ? "keyed" : reason,
                        {{"operator", operations.size()},
                         {"node_id", trace->NodeId(op.original)},
                         {"left", op.left},
                         {"right", op.right},
                         {"keys", join.keys.size()},
                         {"residuals", join.residual.size()}});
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

  void TraceEdges(PlannerTrace& trace) const {
    // All anchors of a directed operator consume the same predicate bundle.
    if (trace.WantsDecision("hyperedge")) {
      for (const auto& edge : graph) {
        const auto i = edge.predicate().index;
        const auto& op = operations[i];
        trace.Search("dphyp", "hyperedge", TraceOutcome::kApplied, "operator_bundle",
                     {{"predicate", i},
                      {"left", edge.left()},
                      {"right", edge.right()},
                      {"node_id", trace.NodeId(region.joins[i].original)},
                      {"kind", std::to_underlying(op.kind)},
                      {"reads", op.reads},
                      {"fixed_right", eligibility[i].fixed_right},
                      {"keys", op.keys.size()},
                      {"residual", op.has_residual}});
      }
    }
    if (!trace.WantsDecision("conflict")) {
      return;
    }
    for (std::size_t i = 0; i < eligibility.size(); ++i) {
      for (const auto& rule : eligibility[i].conflicts) {
        trace.Search("dphyp", "conflict", TraceOutcome::kApplied, "required_inputs",
                     {{"predicate", i}, {"trigger", rule.trigger}, {"required", rule.required}});
      }
    }
  }

  Plan InputPlan(int64_t batch_size, PlannerTrace* trace) const {
    std::vector<Plan> plans(std::size_t{1} << region.inputs.size());
    for (std::size_t i = 0; i < region.inputs.size(); ++i) {
      plans[JoinVertex(i)].output = {.visible = JoinVertex(i), .rows = inputs.relations[i].rows};
    }
    for (std::size_t i = 0; i < operations.size(); ++i) {
      const auto& op = region.joins[i];
      const auto& left = plans[op.left];
      const auto& right = plans[op.right];
      const auto side = operations[i].Executable(op.node().build, right.output.streaming);
      if (trace != nullptr && side != op.node().build) {
        // The input supplies its own build side. No ratio was tested to override it.
        operations[i].TraceBuild(*trace, left.output, right.output, std::nullopt, i, 0,
                                 op.node().build, side, false);
      }
      plans[op.left | op.right] =
          operations[i].Combine(left, right, side, i, payload, batch_size,
                                {.trace = trace, .left = op.left, .right = op.right});
    }
    return plans.back();
  }
};

struct Choice {
  Plan plan;
  std::size_t index = 0;  // input for a leaf, operator otherwise
  BuildSide build = BuildSide::kRight;
  BuildSide proposed = BuildSide::kRight;  // Before executable constraints, for reconstruction.
  bool reversed = false;
  std::size_t id = 0;  // Region-local trace identity. Only output properties order the memo.
  const Choice* left = nullptr;
  const Choice* right = nullptr;

  // Only entries with identical output properties compete for a place
  // on the same work and memory frontier.
  bool operator<(const Choice& other) const { return plan.output < other.plan.output; }
};

struct Search {
  const Problem& problem;
  int64_t ratio;
  DPhypLimits limits;
  DirectedJoinResult& result;
  PlannerTrace* trace;
  std::size_t next_id = 0;
  // The enumerator completes each size before visiting its parents. References
  // to the chosen children remain stable for the lifetime of this search.
  std::vector<std::multiset<Choice>> memo;

  bool Retain(JoinMask set, Choice choice, DPhypSplit split = {}) {
    auto& entries = memo[set];
    if (trace != nullptr) {
      choice.id = ++next_id;
    }
    const auto observe = [&](TraceOutcome outcome, std::string_view reason, std::size_t other = 0) {
      if (trace != nullptr) {
        const auto& plan = choice.plan;
        trace->Search("dphyp", "memo", outcome, reason,
                      {{"set", set},
                       {"left", split.left},
                       {"right", split.right},
                       {"candidate", choice.id},
                       {"dominated_by", other},
                       {"left_candidate", choice.left != nullptr ? choice.left->id : 0},
                       {"right_candidate", choice.right != nullptr ? choice.right->id : 0},
                       {"operator", choice.index},
                       {"reversed", choice.reversed},
                       {"build_left", choice.build == BuildSide::kLeft},
                       {"used", plan.output.used},
                       {"visible", plan.output.visible},
                       {"streaming", plan.output.streaming},
                       {"rows", plan.output.rows.value_or(-1)},
                       {"cost", plan.cost},
                       {"peak_bytes", plan.memory.peak},
                       {"retained_bytes", plan.memory.retained}});
      }
    };
    const auto [first, last] = entries.equal_range(choice);
    const auto dominates = [&](const Choice& a, const Choice& b) {
      return DominatesJoinOrder(a.plan.cost, a.plan.memory, b.plan.cost, b.plan.memory,
                                limits.memory_limit,
                                {.trace = trace, .candidate = a.id, .other = b.id});
    };
    const auto better = std::ranges::find_if(
        first, last, [&](const Choice& other) { return dominates(other, choice); });
    if (better != last) {
      observe(TraceOutcome::kRejected, "dominated", better->id);
      return true;
    }
    for (auto it = first; it != last;) {
      if (dominates(choice, *it)) {
        if (trace != nullptr) {
          trace->Search("dphyp", "evict", TraceOutcome::kApplied, "dominated",
                        {{"set", set}, {"candidate", it->id}, {"dominated_by", choice.id}});
        }
        it = entries.erase(it);
        --result.entries;
      } else {
        ++it;
      }
    }
    if (result.entries == limits.max_entries) {
      result.search = DPhypStatus::kMemoLimit;
      observe(TraceOutcome::kRejected, "memo_limit");
      return false;
    }
    ++result.entries;
    observe(TraceOutcome::kApplied, "insert");
    entries.insert(last, choice);
    return true;
  }

  bool CanHide(JoinMask hidden, JoinMask used, const auto& reject) const {
    if ((hidden & problem.outputs) != 0) {
      // The region output remains live even after the last operator.
      reject("live_witness", {"live", hidden & problem.outputs}, {"consumer", -1});
      return false;
    }
    for (std::size_t i = 0; i < problem.operations.size(); ++i) {
      if ((used & JoinVertex(i)) == 0 && (hidden & problem.operations[i].reads) != 0) {
        reject("live_witness", {"live", hidden & problem.operations[i].reads}, {"consumer", i});
        return false;
      }
    }
    return true;
  }

  bool Combine(JoinMask a, JoinMask b) {
    for (const auto& left : memo[a]) {
      const auto& x = left.plan.output;
      for (const auto& right : memo[b]) {
        const auto& y = right.plan.output;
        // Charge an attempted orientation even if the directed edge forbids it.
        if (result.work == limits.max_work) {
          result.search = DPhypStatus::kWorkLimit;
          if (trace != nullptr) {
            trace->Search("dphyp", "work_limit", TraceOutcome::kRejected, "orientation",
                          {{"left", a},
                           {"right", b},
                           {"left_candidate", left.id},
                           {"right_candidate", right.id},
                           {"work", result.work},
                           {"max_work", limits.max_work}});
          }
          return false;
        }
        ++result.work;
        const auto visible = x.visible | y.visible;
        for (std::size_t i = 0; i < problem.operations.size(); ++i) {
          const auto& op = problem.operations[i];
          const auto& rule = problem.eligibility[i];
          const auto reject = [&](std::string_view reason, TraceNumber first, TraceNumber second) {
            if (trace != nullptr) {
              trace->Search("dphyp", "split", TraceOutcome::kRejected, reason,
                            {{"left", a},
                             {"right", b},
                             {"operator", i},
                             {"left_candidate", left.id},
                             {"right_candidate", right.id},
                             first,
                             second});
            }
          };
          if (((x.used | y.used) & JoinVertex(i)) != 0) {
            reject("operator_consumed", {"left_used", x.used}, {"right_used", y.used});
            continue;
          }
          if ((op.reads & visible) != op.reads) {
            reject("missing_input", {"reads", op.reads}, {"missing", op.reads & ~visible});
            continue;
          }
          const bool reversed = !rule.Applies(a, b, i, trace);
          // A logical FULL swap reorients the keys. Executable still
          // requires a right build, now on the opposite input.
          const bool commutes = op.kind == JoinKind::kInner || op.kind == JoinKind::kFull;
          if (reversed && (!commutes || !rule.Applies(b, a, i, trace))) {
            reject("ineligible_orientation", {"tried_reverse", commutes},
                   {"fixed_right", rule.fixed_right});
            continue;
          }
          const JoinMask used = x.used | y.used | JoinVertex(i);
          const auto traits = Traits(op.kind);
          // A witness is indivisible. Optimize its interior, but never hide
          // a different collection of inputs or a still-live column.
          if (!traits.outputs_right) {
            const auto witness = problem.region.joins[i].right;
            if (b != witness) {
              reject("split_witness", {"witness", witness}, {"visible", y.visible});
              continue;
            }
            if (!CanHide(y.visible, used, reject)) {
              continue;
            }
          }
          const auto proposed = ChooseBuildSide(x.rows, y.rows, op.Threshold(ratio), trace);
          const auto side = op.Executable(proposed, y.streaming);
          // Retain consumes the next candidate ID even when the candidate loses.
          const JoinCostTrace context{
              .trace = trace, .left = a, .right = b, .candidate = next_id + 1};
          if (trace != nullptr) {
            op.TraceBuild(*trace, x, y, ratio, i, context.candidate, proposed, side, false);
          }
          const auto plan = op.Combine(left.plan, right.plan, side, i, problem.payload,
                                       limits.batch_size, context);
          if ((a | b) == memo.size() - 1) {
            ++result.complete_orders;
          }
          if (!Retain(a | b,
                      {.plan = plan,
                       .index = i,
                       .build = side,
                       .proposed = proposed,
                       .reversed = reversed,
                       .left = &left,
                       .right = &right},
                      {.left = a, .right = b})) {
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
      if (!Retain(JoinVertex(i),
                  {.plan = {.output = {.visible = JoinVertex(i), .rows = rows}}, .index = i})) {
        return nullptr;
      }
    }
    const auto pairs = DiscoverDPhypPairs(n, problem.graph, limits.max_work, trace);
    result.work = pairs.work;
    if (!pairs.complete) {
      result.search = DPhypStatus::kWorkLimit;
      return nullptr;
    }
    for (const auto& bucket : pairs.buckets) {
      for (const auto& [a, b] : bucket) {
        if (memo[a].empty() || memo[b].empty()) {
          TraceMissingChild(trace, a, b, memo[a].empty(), memo[b].empty());
          continue;
        }
        ++result.pairs;
        if (!Combine(a, b) || !Combine(b, a)) {
          return nullptr;
        }
      }
    }
    const Choice* best = nullptr;
    for (const auto& choice : memo.back()) {
      ANTB1_CHECK(choice.plan.output.used == JoinVertex(n - 1) - 1);
      if (best == nullptr ||
          BetterJoinOrder(choice.plan.cost, choice.plan.memory.peak, best->plan.cost,
                          best->plan.memory.peak, limits.memory_limit,
                          {.trace = trace, .candidate = choice.id, .other = best->id})) {
        best = &choice;
      }
    }
    result.search = best == nullptr ? DPhypStatus::kNoPlan : DPhypStatus::kComplete;
    if (trace != nullptr && best != nullptr) {
      trace->Search("dphyp", "winner", TraceOutcome::kApplied, "best_memo_entry",
                    {{"candidate", best->id},
                     {"cost", best->plan.cost},
                     {"peak_bytes", best->plan.memory.peak}});
    }
    return best;
  }
};

struct Winner {
  const Problem& problem;
  int64_t ratio;
  PlannerTrace* trace;
  JoinMask leaves = 0;
  JoinMask used = 0;

  LogicalNodePtr Build(const Choice& choice) {
    const auto& region = problem.region;
    const auto bit = JoinVertex(choice.index);
    if (choice.left == nullptr) {
      ANTB1_CHECK((leaves & bit) == 0);
      leaves |= bit;
      return region.inputs[choice.index];
    }
    ANTB1_CHECK((used & bit) == 0);
    used |= bit;
    const auto& op = problem.operations[choice.index];
    const auto& original = region.joins[choice.index].node();
    JoinNode join{.kind = op.kind,
                  .left = Build(*choice.left),
                  .right = Build(*choice.right),
                  .mark = original.mark,
                  .build = choice.build,
                  .estimate = choice.plan.output.rows,
                  .span = original.span};
    if (Traits(op.kind).pads_right) {
      join.left_input_estimate = choice.left->plan.output.rows;
      join.right_input_estimate = choice.right->plan.output.rows;
    }
    for (const auto& key : op.keys) {
      const auto& a = problem.inputs.Column(key.a_key).column;
      const auto& b = problem.inputs.Column(key.b_key).column;
      join.keys.push_back({.left = choice.reversed ? b : a,
                           .right = choice.reversed ? a : b,
                           .null_equal = key.null_equal});
    }
    for (const auto& expr : original.residual) {
      join.residual.push_back(MapColumns(expr, [&](ColumnExpr read) {
        read.id = region.SourceOf(read.id).source;
        return read;
      }));
    }
    if (trace != nullptr) {
      op.TraceBuild(*trace, choice.left->plan.output, choice.right->plan.output, ratio,
                    choice.index, choice.id, choice.proposed, choice.build, true);
      trace->Decision("dphyp", "reconstruct", TraceOutcome::kApplied, "executable_build",
                      {{"candidate", choice.id},
                       {"operator", choice.index},
                       {"reversed", choice.reversed},
                       {"build_left", choice.build == BuildSide::kLeft},
                       {"rows", choice.plan.output.rows.value_or(-1)},
                       {"cost", choice.plan.cost},
                       {"peak_bytes", choice.plan.memory.peak}});
    }
    return std::make_shared<const LogicalNode>(std::move(join));
  }
};

}  // namespace

DirectedJoinResult SearchDirectedJoins(const LogicalNodePtr& root, RowEstimates& estimates,
                                       int64_t build_side_ratio, DPhypLimits limits) {
  JoinSearchReason reason{};
  const auto region =
      ExtractJoinRegion(root, JoinRegionMode::kDirected, nullptr, &reason, estimates.trace());
  if (!region) {
    return {.root = root, .reason = reason};
  }
  if (std::ranges::all_of(
          region->joins, [](const RegionJoin& op) { return op.node().kind == JoinKind::kInner; })) {
    return {.root = root, .reason = JoinSearchReason::kUnsupportedJoinShape};
  }
  return SearchDirectedRegion(root, *region, estimates, build_side_ratio, limits,
                              estimates.trace());
}

DirectedJoinResult SearchDirectedRegion(const LogicalNodePtr& root, const JoinRegion& region,
                                        RowEstimates& estimates, int64_t build_side_ratio,
                                        DPhypLimits limits, PlannerTrace* trace) {
  DirectedJoinResult result{.root = root};
  const auto inputs =
      DescribeInnerInputs(region, estimates, &result.reason, ScanFilterMode::kStrongest, trace);
  if (!inputs) {
    return result;
  }
  Problem problem{
      .region = region, .inputs = *inputs, .eligibility = DetectJoinConflicts(region, trace)};
  result.reason = problem.Prepare(trace);
  if (result.reason != JoinSearchReason::kNone) {
    return result;
  }
  result.hyperedges = problem.graph.size();
  const auto input = problem.InputPlan(limits.batch_size, trace);
  result.input_cost = input.cost;
  result.input_peak_bytes = input.memory.peak;
  if (trace != nullptr) {
    TraceDPhypInputs(*trace, region, inputs->relations, limits, build_side_ratio, "directed");
    if (trace->WantsSearch()) {
      problem.TraceEdges(*trace);
    }
  }
  Search search{.problem = problem,
                .ratio = build_side_ratio,
                .limits = limits,
                .result = result,
                .trace = trace != nullptr && trace->WantsSearch() ? trace : nullptr};
  search.memo.resize(std::size_t{1} << region.inputs.size());
  if (const auto* best = search.Solve()) {
    result.best_cost = best->plan.cost;
    result.best_peak_bytes = best->plan.memory.peak;
    if (BetterJoinOrder(result.best_cost, result.best_peak_bytes, result.input_cost,
                        result.input_peak_bytes, limits.memory_limit,
                        {.trace = trace, .candidate = best->id})) {
      Winner winner{.problem = problem, .ratio = build_side_ratio, .trace = trace};
      auto tree = winner.Build(*best);
      ANTB1_CHECK(winner.leaves == search.memo.size() - 1);
      ANTB1_CHECK(winner.used == JoinVertex(region.joins.size()) - 1);
      result.root = inputs->Restore(region, root, std::move(tree));
    }
  }
  return result;
}

}  // namespace antb1::plan
