#include "inner_join_inputs.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/type.h>

#include "antb1/common/check.h"
#include "antb1/common/narrow.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/optimizer.h"
#include "antb1/plan/planner_trace.h"
#include "antb1/plan/types.h"

#include "compute_safety.h"
#include "join_region.h"
#include "join_statistics.h"
#include "key_type.h"
#include "logical_plan_internal.h"

namespace antb1::plan {
namespace {

// Only a direct copy or an exact widening preserves both the domain and NULLs.
const ColumnExpr* DomainSource(const Expr* expr) {
  while (const auto* cast = std::get_if<CastExpr>(&expr->node)) {
    if (!IsExactWidening(cast->operand->type, expr->type)) {
      return nullptr;
    }
    expr = cast->operand.get();
  }
  return std::get_if<ColumnExpr>(&expr->node);
}

// Only called for inputs outside the admitted scan/filter/compute chain.
JoinSearchReason OpaqueInputReason(const LogicalNode& node) {
  using enum JoinSearchReason;
  if (const auto* join = std::get_if<JoinNode>(&node)) {
    const auto reason = JoinRegionRejection(*join, JoinRegionMode::kDirected);
    return reason == kNone ? kNestedJoinInput : reason;
  }
  if (std::holds_alternative<LimitNode>(node)) {
    return kLimitBarrier;
  }
  if (std::holds_alternative<WindowNode>(node)) {
    return kWindowBarrier;
  }
  if (std::holds_alternative<SetOperationNode>(node) ||
      std::holds_alternative<UnionAllNode>(node)) {
    return kSetOperationBarrier;
  }
  if (std::holds_alternative<AggregateNode>(node) ||
      std::holds_alternative<GroupAggregateNode>(node) ||
      std::holds_alternative<GroupingSetsNode>(node)) {
    return kAggregateInput;
  }
  return kUnsupportedInput;
}

struct InputBuilder {
  RowEstimates& estimates;
  JoinSearchReason& reason;
  PlannerTrace* trace;
  ScanFilterMode filters = ScanFilterMode::kStrongest;
  std::size_t input = 0;
  InnerInputs out;
  std::set<ColumnId> keys;
  std::vector<ColumnId> reads;

  // Use the same input ordinal below a compute or a scalar aggregate. The
  // node and slot identify the local proof within that input.
  bool InputSafety(const LogicalNodePtr& node, JoinSearchReason why, std::string_view detail = {},
                   std::optional<std::size_t> slot = {}, ColumnId column = kNoColumnId) {
    const bool safe = why == JoinSearchReason::kNone;
    if (trace != nullptr && trace->WantsDecision("input_safety")) {
      trace->Decision("dphyp", "input_safety",
                      safe ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                      detail.empty() ? JoinSearchReasonName(why) : detail,
                      {{"node_id", trace->NodeId(node)},
                       {"input", input},
                       {"slot", slot ? Narrow<int64_t>(*slot) : -1},
                       {"column", std::to_underlying(column)}});
    }
    if (!safe) {
      reason = why;
    }
    return safe;
  }

  bool ScalarProof(const LogicalNodePtr& node, JoinSearchReason why, std::string_view detail = {},
                   std::optional<std::size_t> slot = {}, ColumnId column = kNoColumnId,
                   std::optional<AggKind> aggregate = {}) {
    const bool safe = why == JoinSearchReason::kNone;
    if (trace != nullptr && trace->WantsDecision("scalar_proof")) {
      trace->Decision("dphyp", "scalar_proof",
                      safe ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                      detail.empty() ? JoinSearchReasonName(why) : detail,
                      {{"node_id", trace->NodeId(node)},
                       {"input", input},
                       {"slot", slot ? Narrow<int64_t>(*slot) : -1},
                       {"column", std::to_underlying(column)},
                       {"aggregate", aggregate ? std::to_underlying(*aggregate) : -1}});
    }
    if (!safe) {
      reason = why;
    }
    return safe;
  }

  bool Scan(const ScanNode& scan, const LogicalNode& filtered, const LogicalNodePtr& node) {
    if (!scan.table || scan.fields.size() != scan.ids.size()) {
      return InputSafety(node, JoinSearchReason::kInvalidScan,
                         !scan.table ? "missing_table" : "field_count_mismatch");
    }
    const auto& schema = scan.table->schema();
    const auto rows = scan.table->exact_row_count();
    for (std::size_t i = 0; i < scan.ids.size(); ++i) {
      const int field = scan.fields[i];
      if (field < 0 || field >= schema->num_fields()) {
        return InputSafety(node, JoinSearchReason::kInvalidScan, "invalid_field", i, scan.ids[i]);
      }
      const auto& physical = schema->field(field);
      const auto type = FromArrow(*physical->type());
      if (!type.ok()) {
        continue;  // Before pruning, a scan can include unsupported, unused fields.
      }
      const ColumnId id = scan.ids[i];
      auto& info = out.columns[id];
      info.column = {
          .id = id, .name = physical->name(), .type = *type, .qualifier = scan.table_name};
      if (keys.contains(id)) {
        const auto& [range, domain] = estimates.Column(scan.table, field);
        info.domain = domain;
        info.non_null = range.exact && rows == range.non_null;
        if (trace != nullptr) {
          trace->Decision("statistics", "input_domain", TraceOutcome::kApplied, "scan",
                          {{"column", std::to_underlying(id)},
                           {"field", field},
                           {"domain", domain.value_or(-1)},
                           {"non_null", info.non_null}});
        }
        if (range.exact && rows && range.non_null < *rows) {
          info.nullable_scan = NullableKey{.non_null = range.non_null, .rows = *rows};
        }
      }
    }
    auto& relation = out.relations.emplace_back();
    if (rows) {
      relation.rows = estimates.FilteredScanRows(filtered, *rows, filters);
    }
    return InputSafety(node, JoinSearchReason::kNone, "scan");
  }

  bool Input(const LogicalNodePtr& root) {
    const auto* node = &root;
    while (const auto* filter = std::get_if<FilterNode>(node->get())) {
      for (std::size_t i = 0; i < filter->predicates.size(); ++i) {
        const auto& predicate = filter->predicates[i];
        if (!CanSkipPredicate(predicate)) {
          return InputSafety(*node, JoinSearchReason::kUnsafeFilter, {}, i,
                             predicate.column ? predicate.column->id : kNoColumnId);
        }
        if (predicate.column) {
          reads.push_back(predicate.column->id);
        }
        if (predicate.other) {
          reads.push_back(predicate.other->id);
        }
      }
      InputSafety(*node, JoinSearchReason::kNone, "total_filter");
      node = &filter->input;
    }
    if (const auto* scan = std::get_if<ScanNode>(node->get())) {
      return Scan(*scan, *root, *node);  // Only direct scan filters have field estimates.
    }
    const auto* compute = std::get_if<ComputeNode>(node->get());
    if (compute == nullptr) {
      return InputSafety(*node, OpaqueInputReason(**node));
    }
    // Pass key demand down to the scan, then copy its statistics back up.
    std::vector<std::pair<ColumnId, ColumnId>> copies;
    for (std::size_t i = 0; i < compute->exprs.size(); ++i) {
      const auto& expr = compute->exprs[i];
      const auto proof = CheckJoinExpression(expr, compute->input, JoinExpression::kCompute, trace);
      if (proof != ReorderProof::kTotal) {
        const auto why = proof == ReorderProof::kVolatile ? JoinSearchReason::kVolatileExpression
                                                          : JoinSearchReason::kUnsafeCompute;
        return InputSafety(*node, why, {}, i, compute->ids[i]);
      }
      CollectColumnIds(*expr, reads);
      const ColumnId id = compute->ids[i];
      InputSafety(*node, JoinSearchReason::kNone, "total_compute", i, id);
      out.columns[id].column = {.id = id, .name = expr->name, .type = expr->type};
      if (keys.contains(id)) {
        const auto* source = DomainSource(expr.get());
        if (source != nullptr) {
          keys.insert(source->id);
          copies.emplace_back(id, source->id);
        }
        if (trace != nullptr) {
          trace->Decision("statistics", "input_domain",
                          source != nullptr ? TraceOutcome::kApplied : TraceOutcome::kSkipped,
                          source != nullptr ? "copy_or_widen" : "computed_value",
                          {{"column", std::to_underlying(id)},
                           {"source", source != nullptr ? std::to_underlying(source->id) : 0}});
        }
      }
    }
    if (!Input(compute->input)) {
      return false;
    }
    for (const auto& [id, source] : copies) {
      const auto from = out.columns.find(source);
      if (from == out.columns.end()) {
        return InputSafety(*node, JoinSearchReason::kUnsupportedColumn, "missing_copy_source", {},
                           source);
      }
      auto& to = out.columns[id];
      to.domain = from->second.domain;
      to.non_null = from->second.non_null;
    }
    return true;
  }

  // Moving past an empty build can skip or expose the entire scalar input.
  // Admit only total calls, even for an aggregate known to return one row
  // on success (in particular, SINGLE_VALUE can throw on the second row).
  bool AggregateColumns(const LogicalNodePtr& root, const std::vector<AggregateCall>& calls) {
    for (std::size_t i = 0; i < calls.size(); ++i) {
      const auto& call = calls[i];
      const bool total = call.kind == AggKind::kCountStar || call.kind == AggKind::kCount ||
                         call.kind == AggKind::kMin || call.kind == AggKind::kMax;
      if (!total) {
        return ScalarProof(root, JoinSearchReason::kUnsafeScalarAggregate, {}, i, call.id,
                           call.kind);
      }
      ScalarProof(root, JoinSearchReason::kNone, "total_aggregate", i, call.id, call.kind);
    }
    for (const auto& call : calls) {
      out.columns[call.id].column = {
          .id = call.id, .name = std::string{ToString(call.kind)}, .type = call.type};
    }
    return true;
  }

  bool Scalar(const LogicalNodePtr& root, const JoinNode& join, const JoinRegion& region) {
    using enum JoinSearchReason;
    // Keep reads below the aggregate private. Its input IDs are not visible
    // to the region, even for a key passed straight through the grouping.
    InputBuilder child{.estimates = estimates, .reason = reason, .trace = trace, .input = input};
    std::string_view proof;
    if (Traits(join.kind).one_row) {
      if (const auto* count = std::get_if<RowCountNode>(root.get())) {
        if (!count->table || !count->table->exact_row_count()) {
          return ScalarProof(root, kUnprovedScalarCardinality, "inexact_row_count", {}, count->id);
        }
        proof = "exact_row_count";
        out.columns[count->id].column = {.id = count->id, .name = "COUNT"};
      } else {
        const auto* global = std::get_if<AggregateNode>(root.get());
        if (global == nullptr) {
          return ScalarProof(root, kUnprovedScalarCardinality, "not_one_row");
        }
        if (!AggregateColumns(root, global->aggregates)) {
          return false;
        }
        if (!child.Input(global->input)) {
          return ScalarProof(root, reason);
        }
        proof = "global_aggregate";
      }
    } else {
      const auto* group = std::get_if<GroupAggregateNode>(root.get());
      if (group == nullptr || group->keys.empty()) {
        return ScalarProof(root, kUnprovedScalarCardinality,
                           group == nullptr ? "not_grouped" : "no_group_keys");
      }
      if (!AggregateColumns(root, group->aggregates)) {
        return false;
      }
      // Ordinary GROUP BY has at most one row per tuple, including NULLs.
      // Check each output key through direct aliases. Repeated equalities
      // on one key cannot cover another, regardless of estimated NDV.
      for (std::size_t i = 0; i < group->keys.size(); ++i) {
        if (std::ranges::none_of(join.keys, [&](const JoinKey& key) {
              return region.SourceOf(key.right.id).source == group->key_ids[i];
            })) {
          return ScalarProof(root, kUnprovedScalarCardinality, "missing_group_key", i,
                             group->key_ids[i]);
        }
        ScalarProof(root, kNone, "covered_group_key", i, group->key_ids[i]);
        child.keys.insert(group->keys[i].id);
      }
      if (!child.Input(group->input)) {
        return ScalarProof(root, reason);
      }
      for (std::size_t i = 0; i < group->keys.size(); ++i) {
        const auto& key = group->keys[i];
        const auto source = child.out.columns.find(key.id);
        if (source == child.out.columns.end() || source->second.column.type != key.type) {
          return ScalarProof(root, kUnsupportedColumn, "unsupported_group_key", i, key.id);
        }
        auto& column = out.columns[group->key_ids[i]];
        column.column = key;
        column.column.id = group->key_ids[i];
        column.domain = source->second.domain;
        column.non_null = source->second.non_null;
        if (trace != nullptr) {
          trace->Decision("statistics", "input_domain", TraceOutcome::kApplied, "group_key",
                          {{"column", std::to_underlying(column.column.id)},
                           {"source", std::to_underlying(key.id)}});
        }
      }
      proof = "unique_by_group_keys";
    }
    out.relations.push_back({.rows = estimates.Rows(*root)});
    return ScalarProof(root, kNone, proof);
  }
};

}  // namespace

const InnerColumn& InnerInputs::Column(ColumnId source) const {
  const auto it = columns.find(source);
  ANTB1_CHECK(it != columns.end());
  return it->second;
}

std::optional<JoinEdge> InnerInputs::Key(const JoinRegion& region, const JoinKey& key) const {
  const auto& a = region.SourceOf(key.left.id);
  const auto& b = region.SourceOf(key.right.id);
  const auto type = Column(a.source).column.type;
  if (type != Column(b.source).column.type || type != key.left.type || type != key.right.type ||
      !KeyType(type, type)) {
    return std::nullopt;
  }
  return JoinEdge{.a = a.producer,
                  .b = b.producer,
                  .a_key = a.source,
                  .b_key = b.source,
                  .null_equal = key.null_equal};
}

void InnerInputs::SetDomains(JoinEdge& key, PlannerTrace* trace) const {
  const auto& a = Column(key.a_key);
  const auto& b = Column(key.b_key);
  // Non-NULL domains alone cannot rule out matches between two NULLs.
  const bool use = !key.null_equal || a.non_null || b.non_null;
  if (use) {
    key.a_domain = a.domain;
    key.b_domain = b.domain;
  }
  if (trace != nullptr) {
    const std::string_view proof = use ? "non_null_input" : "nulls_can_match";
    trace->Search("statistics", "key_domains",
                  use ? TraceOutcome::kApplied : TraceOutcome::kSkipped,
                  key.null_equal ? proof : "ordinary",
                  {{"left_column", std::to_underlying(key.a_key)},
                   {"right_column", std::to_underlying(key.b_key)},
                   {"left_non_null", a.non_null},
                   {"right_non_null", b.non_null},
                   {"left_domain", a.domain.value_or(-1)},
                   {"right_domain", b.domain.value_or(-1)}});
  }
}

LogicalNodePtr InnerInputs::Restore(const JoinRegion& region, const LogicalNodePtr& original,
                                    LogicalNodePtr root) const {
  if (OutputIds(*root) != region.output) {
    const auto* top = DirectProject(original);
    ProjectNode project{.input = std::move(root), .ids = region.output, .span = SpanOf(*original)};
    for (std::size_t i = 0; i < project.ids.size(); ++i) {
      const auto source = region.SourceOf(project.ids[i]).source;
      auto column = top != nullptr ? top->columns[i] : Column(source).column;
      column.id = source;
      project.columns.push_back(std::move(column));
    }
    root = std::make_shared<const LogicalNode>(std::move(project));
  }
  ANTB1_CHECK(OutputIds(*root) == region.output);
  ANTB1_CHECK(HasResolvableColumns(root));
  return PruneForMaterialization(root);
}

std::optional<InnerInputs> DescribeInnerInputs(const JoinRegion& region, RowEstimates& estimates,
                                               JoinSearchReason* reason, ScanFilterMode filters,
                                               PlannerTrace* trace) {
  JoinSearchReason local = JoinSearchReason::kNone;
  auto& why = reason != nullptr ? *reason : local;
  why = JoinSearchReason::kNone;
  InputBuilder builder{.estimates = estimates,
                       .reason = why,
                       .trace = trace,
                       .filters = filters,
                       .reads = region.output};
  std::vector<const JoinNode*> scalars(region.inputs.size());
  for (const auto& op : region.joins) {
    const auto& join = op.node();
    if (Traits(join.kind).one_row || Traits(join.kind).single_match) {
      if (!std::has_single_bit(op.right)) {
        why = JoinSearchReason::kUnprovedScalarCardinality;
        if (trace != nullptr && trace->WantsDecision("scalar_proof")) {
          trace->Decision("dphyp", "scalar_proof", TraceOutcome::kRejected, "multiple_build_inputs",
                          {{"node_id", trace->NodeId(op.original)}, {"right", op.right}});
        }
        return std::nullopt;
      }
      scalars[Narrow<std::size_t>(std::bit_width(op.right) - 1)] = &join;
    }
    if (Traits(join.kind).appends_mark) {
      builder.out.columns[join.mark].column = {
          .id = join.mark, .name = "mark", .type = LogicalType::kBoolean};
    }
    for (const auto& key : join.keys) {
      builder.keys.insert(region.SourceOf(key.left.id).source);
      builder.keys.insert(region.SourceOf(key.right.id).source);
    }
    for (const auto& expr : join.residual) {
      CollectColumnIds(*expr, builder.reads);
    }
  }
  for (std::size_t i = 0; i < region.inputs.size(); ++i) {
    builder.input = i;
    const auto& input = region.inputs[i];
    const bool admitted =
        scalars[i] != nullptr ? builder.Scalar(input, *scalars[i], region) : builder.Input(input);
    if (!admitted) {
      return std::nullopt;
    }
  }
  const auto unsupported = [&](ColumnId id, std::string_view detail) {
    why = JoinSearchReason::kUnsupportedColumn;
    if (trace != nullptr && trace->WantsDecision("input_safety")) {
      const auto& source = region.SourceOf(id);
      trace->Decision("dphyp", "input_safety", TraceOutcome::kRejected, detail,
                      {{"node_id", trace->NodeId(region.inputs[source.producer])},
                       {"input", source.producer},
                       {"column", std::to_underlying(id)},
                       {"source", std::to_underlying(source.source)}});
    }
  };
  for (const ColumnId id : builder.reads) {
    if (!builder.out.columns.contains(region.SourceOf(id).source)) {
      unsupported(id, "unsupported_read");
      return std::nullopt;
    }
  }
  for (const ColumnId id : builder.keys) {
    if (!builder.out.columns.contains(id)) {
      unsupported(id, "unsupported_key");
      return std::nullopt;
    }
  }
  // A scan carries the table name. Direct key reads retain the binding name
  // needed to distinguish the occurrences of a self join in EXPLAIN.
  for (const auto& op : region.joins) {
    for (const auto& key : op.node().keys) {
      for (const auto* read : {&key.left, &key.right}) {
        if (read->id == region.SourceOf(read->id).source) {
          auto& column = builder.out.columns[read->id].column;
          column.name = read->name;
          column.qualifier = read->qualifier;
        }
      }
    }
  }
  return std::move(builder.out);
}

}  // namespace antb1::plan
