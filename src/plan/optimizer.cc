#include "antb1/plan/optimizer.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/type.h>

#include "antb1/common/check.h"
#include "antb1/common/int128.h"
#include "antb1/common/knobs.h"
#include "antb1/common/narrow.h"
#include "antb1/plan/join_search_details.h"
#include "antb1/plan/knob_bindings.h"
#include "antb1/plan/literal.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/planner_trace.h"
#include "antb1/plan/shared_sub_plans.h"
#include "antb1/plan/sql_status.h"

#include "aggregate_placement.h"
#include "arithmetic_rewrite.h"
#include "compute_safety.h"
#include "join_cost.h"
#include "join_memory.h"
#include "join_statistics.h"
#include "logical_plan_internal.h"
#include "post_unnesting_search.h"
#include "predicate_domain.h"
#include "union_aggregate.h"
#include "union_branches.h"
#include "unnesting.h"

// Every std::visit below uses a visitor with one overload per node type, so a new node type fails
// to compile until each rule handles it. The rules find columns by their ids and never read or set
// a position: plan::ResolvePositions sets every position at the end (ADR 0022).

namespace antb1::plan {
namespace {

LogicalNodePtr Make(LogicalNode node) {
  return std::make_shared<const LogicalNode>(std::move(node));
}

// The node over its inputs rewritten by `f` (every input, in order); the node itself when no
// input changes.
template <class F>
LogicalNodePtr MapInputs(const LogicalNodePtr& node, const F& f) {
  std::vector<LogicalNodePtr> inputs = InputsOf(*node);
  bool changed = false;
  for (LogicalNodePtr& input : inputs) {
    if (input == nullptr) {
      continue;
    }
    LogicalNodePtr rewritten = f(input);
    if (rewritten != input) {
      input = std::move(rewritten);
      changed = true;
    }
  }
  return changed ? WithInputs(*node, std::move(inputs)) : node;
}

LogicalNodePtr ReduceKeyRestrictions(const LogicalNodePtr& node, PlannerTrace* trace) {
  auto current = MapInputs(
      node, [trace](const LogicalNodePtr& child) { return ReduceKeyRestrictions(child, trace); });
  if (const auto* semi = std::get_if<JoinNode>(current.get());
      semi != nullptr && semi->outer_key_restriction == JoinNode::Restriction::kSafe) {
    if (auto cheaper = CheaperKeyRestriction(*semi, trace)) {
      return cheaper;
    }
  }
  return current;
}

// Report a matched rewrite at the original occurrence. Later root guards can
// discard a locally successful transformation.
void TraceRewrite(PlannerTrace* trace, const LogicalNodePtr& node, std::string_view rule,
                  TraceOutcome outcome, std::string_view reason) {
  if (trace != nullptr && trace->WantsDecision(rule)) {
    trace->Decision("rewrite", rule, outcome, reason, {{"node_id", trace->NodeId(node)}});
  }
}

// COUNT returns BIGINT even when compared to a narrower integer column. Comparing
// these values in their common type is exact and cannot fail on any row.
bool CanReorderCountFilter(const Predicate& predicate) {
  // A folded FALSE ends a serial filter before the join opens. In the original
  // part pipeline the grouped build runs first and can still fail (D35).
  if (predicate.kind == Predicate::Kind::kFalse) {
    return false;
  }
  return CanSkipPredicate(predicate) ||
         (predicate.kind == Predicate::Kind::kCompareColumns && predicate.column &&
          predicate.other && IsInteger(predicate.column->type) && IsInteger(predicate.other->type));
}

bool CanRegroupCountExpressions(const ComputeNode& compute);

// Building the preserved side lets the grouped COUNT borrow the outer keys. The join
// emits unmatched rows last, so stop at order-sensitive consumers, including LIMIT
// above a sort with ties, and at expressions whose first error could change.
LogicalNodePtr PreferCountMembershipBuild(const LogicalNodePtr& node, RowEstimates& estimates,
                                          const BindOptions& options) {
  auto* trace = options.trace;
  const auto reject = [&](std::string_view reason) {
    TraceRewrite(trace, node, "membership_build", TraceOutcome::kRejected, reason);
    return node;
  };
  if (const auto* join = std::get_if<JoinNode>(node.get())) {
    if (join->kind != JoinKind::kLeft || join->build != BuildSide::kRight ||
        !std::holds_alternative<GroupAggregateNode>(*join->right)) {
      return reject("no_grouped_left_join");
    }
    auto changed = *join;
    changed.build = BuildSide::kLeft;
    auto candidate = ResolveSubtreePositions(Make(std::move(changed)));
    const auto& preserved = std::get<JoinNode>(*candidate);
    if (!CanReuseMembershipBuild(preserved)) {
      return reject("no_exact_count_build");
    }
    const auto size = EstimateCountBuild(preserved, estimates);
    if (!size) {
      return reject("unbounded_count_build");
    }
    // The original final join streams the outer rows in parts. Only trade that
    // for a serial gather if its retained payload fits in the grouped payload
    // we avoid building. Duplicate keys multiply only the former.
    const auto& group = std::get<GroupAggregateNode>(*join->right);
    const int64_t group_width =
        JoinFieldBytes(group.keys.front().type) + (8 * std::ssize(group.aggregates));
    const auto bytes = JoinBuildBytes(size->rows, size->width, JoinKind::kLeft, BuildSide::kLeft,
                                      /*keyed=*/true);
    const bool fits = FitsJoinMemory(bytes, options.memory_limit);
    const bool reuse =
        fits && Int128{size->rows} * size->width <= Int128{size->groups} * group_width;
    if (trace != nullptr && trace->WantsDecision("membership_build")) {
      const std::string_view rejection = fits ? "larger_payload" : "over_budget";
      trace->Decision("rewrite", "membership_build",
                      reuse ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                      reuse ? "preserved_count" : rejection,
                      {{"node_id", trace->NodeId(node)},
                       {"rows", size->rows},
                       {"width", size->width},
                       {"groups", size->groups},
                       {"group_width", group_width},
                       {"build_bytes", bytes}});
    }
    return reuse ? candidate : node;
  }
  if (const auto* filter = std::get_if<FilterNode>(node.get())) {
    if (!std::ranges::all_of(filter->predicates, CanReorderCountFilter)) {
      return reject("unsafe_filter");
    }
  } else if (const auto* compute = std::get_if<ComputeNode>(node.get())) {
    if (!CanRegroupCountExpressions(*compute)) {
      return reject("unsafe_compute");
    }
  } else if (const auto* project = std::get_if<ProjectNode>(node.get())) {
    // Project expands a constant once per row of the new, potentially larger batch.
    if (std::ranges::any_of(project->constants, [](const auto& value) {
          return value && value->type == LogicalType::kVarchar;
        })) {
      return reject("string_projection");
    }
  } else if (const auto* aggregate = std::get_if<AggregateNode>(node.get())) {
    if (!std::ranges::all_of(aggregate->aggregates, IsPlainCount)) {
      return reject("other_aggregate");
    }
  } else if (!std::holds_alternative<SortNode>(*node)) {
    return reject("order_sensitive");
  }
  return MapInputs(node, [&](const LogicalNodePtr& input) {
    return PreferCountMembershipBuild(input, estimates, options);
  });
}

void TraceDiscardedOutput(PlannerTrace* trace, const LogicalNodePtr& retained,
                          const LogicalNodePtr& discarded) {
  if (trace != nullptr && trace->WantsDecision("preserve_output")) {
    trace->Decision("rewrite", "preserve_output", TraceOutcome::kRejected, "output_order_changed",
                    {{"node_id", trace->NodeId(retained)},
                     {"candidate_id", trace->CandidateSnapshot("preserve_output", discarded)}});
  }
}

bool IsOrdinaryEquijoin(const JoinNode& join) {
  return !join.keys.empty() && join.residual.empty() &&
         !join.verify_dimension_business_field.has_value() &&
         std::ranges::none_of(join.keys, &JoinKey::null_equal);
}

// Follow a membership key through projections that only read columns. Positions are resolved
// after the optimizer finishes, so the proof is expressed in column IDs.
const LogicalNode* MembershipKeyInput(const LogicalNode* node, ColumnId& id) {
  while (const auto* project = std::get_if<ProjectNode>(node)) {
    const auto at = std::ranges::find(project->ids, id);
    if (id == kNoColumnId || at == project->ids.end() || !project->constants.empty()) {
      return nullptr;
    }
    const auto slot = static_cast<std::size_t>(at - project->ids.begin());
    if (slot >= project->columns.size()) {
      return nullptr;
    }
    id = project->columns[slot].id;
    node = project->input.get();
  }
  return id == kNoColumnId ? nullptr : node;
}

std::optional<int> ScanField(const ScanNode& scan, ColumnId id) {
  const auto at = std::ranges::find(scan.ids, id);
  if (id == kNoColumnId || at == scan.ids.end()) {
    return std::nullopt;
  }
  const auto slot = static_cast<std::size_t>(at - scan.ids.begin());
  return slot < scan.fields.size() ? std::optional(scan.fields[slot]) : std::nullopt;
}

// A self-join field must be identified on both sides, with a distinct ID for each scan.
std::optional<int> MatchingScanField(const ScanNode& left, ColumnId left_id, const ScanNode& right,
                                     ColumnId right_id) {
  const auto field = ScanField(left, left_id);
  if (!field || field != ScanField(right, right_id) || ScanField(right, left_id) ||
      ScanField(left, right_id)) {
    return std::nullopt;
  }
  return field;
}

struct SelfJoinMembership {
  const Table* table;
  int key;
  int compared;

  bool operator==(const SelfJoinMembership&) const = default;
};

// Either copy of the equality key witnesses membership. For a self-join, the table, key field
// and unequal field identify the same key set even when the two scans have different aliases.
std::optional<SelfJoinMembership> UnequalSelfJoin(const LogicalNode* node, ColumnId id) {
  const auto* join = std::get_if<JoinNode>(MembershipKeyInput(node, id));
  if (join == nullptr || join->kind != JoinKind::kInner || join->keys.size() != 1 ||
      join->residual.size() != 1 || join->residual.front() == nullptr ||
      join->verify_dimension_business_field.has_value()) {
    return std::nullopt;
  }
  const auto& key = join->keys.front();
  if (key.null_equal || key.left.type != key.right.type ||
      (id != key.left.id && id != key.right.id)) {
    return std::nullopt;
  }
  const auto* left = std::get_if<ScanNode>(join->left.get());
  const auto* right = std::get_if<ScanNode>(join->right.get());
  if (left == nullptr || right == nullptr || left->table == nullptr ||
      left->table != right->table) {
    return std::nullopt;
  }
  const auto field = MatchingScanField(*left, key.left.id, *right, key.right.id);
  if (!field) {
    return std::nullopt;
  }
  const auto* expr = std::get_if<PredicateExpr>(&join->residual.front()->node);
  if (expr == nullptr || expr->predicate.kind != Predicate::Kind::kCompareColumns ||
      expr->predicate.op != CompareOp::kNe || expr->operands.size() != 2) {
    return std::nullopt;
  }
  const auto read = [&](const std::optional<BoundColumn>& operand, int index) -> const ColumnExpr* {
    const auto& value = expr->operands[static_cast<std::size_t>(index)];
    if (!operand || operand->index != index || value == nullptr || value->type != operand->type) {
      return nullptr;
    }
    return std::get_if<ColumnExpr>(&value->node);
  };
  const auto* a = read(expr->predicate.column, 0);
  const auto* b = read(expr->predicate.other, 1);
  if (a == nullptr || b == nullptr || !CanSkipPredicate(expr->predicate)) {
    return std::nullopt;
  }
  if (!ScanField(*left, a->id)) {
    std::swap(a, b);
  }
  const auto compared = MatchingScanField(*left, a->id, *right, b->id);
  if (!compared) {
    return std::nullopt;
  }
  return SelfJoinMembership{.table = left->table.get(), .key = *field, .compared = *compared};
}

// Semi(Semi(outer, S), R INNER JOIN S) is Semi(Semi(outer, S), R) when all three
// equalities use the same key. Keep the build order: R is read only after the first semi
// leaves survivors, and the discarded self-join has already been evaluated for that key.
LogicalNodePtr RemoveRepeatedSelfJoinMembership(const LogicalNodePtr& node, PlannerTrace* trace) {
  auto current = MapInputs(node, [trace](const LogicalNodePtr& input) {
    return RemoveRepeatedSelfJoinMembership(input, trace);
  });
  const auto* second = std::get_if<JoinNode>(current.get());
  const auto left_semi = [](const JoinNode* join) {
    return join != nullptr && join->kind == JoinKind::kSemi && join->build == BuildSide::kLeft &&
           join->keys.size() == 1 && IsOrdinaryEquijoin(*join);
  };
  if (!left_semi(second)) {
    if (second != nullptr && second->kind == JoinKind::kSemi) {
      TraceRewrite(trace, node, "remove_self_membership", TraceOutcome::kRejected,
                   "semi_build_or_keys");
    }
    return current;
  }
  const auto* first = std::get_if<JoinNode>(second->left.get());
  const auto& second_key = second->keys.front();
  if (!left_semi(first) || second_key.left.id == kNoColumnId ||
      first->keys.front().left.id != second_key.left.id) {
    TraceRewrite(trace, node, "remove_self_membership", TraceOutcome::kRejected,
                 "different_semi_key");
    return current;
  }
  ColumnId id = second_key.right.id;
  const auto* inner = std::get_if<JoinNode>(MembershipKeyInput(second->right.get(), id));
  if (inner == nullptr || inner->kind != JoinKind::kInner || inner->keys.size() != 1 ||
      !IsOrdinaryEquijoin(*inner)) {
    TraceRewrite(trace, node, "remove_self_membership", TraceOutcome::kRejected,
                 "inner_build_shape");
    return current;
  }
  const bool build_left = inner->build == BuildSide::kLeft;
  const auto& build_input = build_left ? inner->left : inner->right;
  const auto& probe_input = build_left ? inner->right : inner->left;
  const auto& equal = inner->keys.front();
  const auto& build_key = build_left ? equal.left : equal.right;
  const auto& probe_key = build_left ? equal.right : equal.left;
  const auto* scan = std::get_if<ScanNode>(build_input.get());
  const std::array equalities{&first->keys.front(), &second_key, &equal};
  if (id != build_key.id || scan == nullptr || scan->table == nullptr || !ScanField(*scan, id)) {
    TraceRewrite(trace, node, "remove_self_membership", TraceOutcome::kRejected,
                 "build_key_not_scan");
    return current;
  }
  if (!std::ranges::all_of(equalities, [&](const JoinKey* equality) {
        return equality->left.type == second_key.left.type &&
               equality->right.type == second_key.left.type;
      })) {
    TraceRewrite(trace, node, "remove_self_membership", TraceOutcome::kRejected,
                 "incompatible_keys");
    return current;
  }
  const auto known = UnequalSelfJoin(first->right.get(), first->keys.front().right.id);
  if (!known || known != UnequalSelfJoin(probe_input.get(), probe_key.id)) {
    TraceRewrite(trace, node, "remove_self_membership", TraceOutcome::kRejected,
                 "membership_unproved");
    return current;
  }
  TraceRewrite(trace, node, "remove_self_membership", TraceOutcome::kApplied, "membership_proved");
  JoinNode out = *second;
  out.right = build_input;
  out.keys.front().right = build_key;
  return Make(std::move(out));
}

// A different build or probe order can skip work on rows that used to be evaluated. Only move
// joins over scans, total filters and ordinary inner equijoins, with no checked computations.
bool IsTotalJoinInput(const LogicalNode& node) {
  if (const auto* filter = std::get_if<FilterNode>(&node)) {
    return std::ranges::all_of(filter->predicates, CanSkipPredicate) &&
           IsTotalJoinInput(*filter->input);
  }
  if (const auto* join = std::get_if<JoinNode>(&node)) {
    return join->kind == JoinKind::kInner && IsOrdinaryEquijoin(*join) &&
           IsTotalJoinInput(*join->left) && IsTotalJoinInput(*join->right);
  }
  return std::holds_alternative<ScanNode>(node);
}

struct ExtractedJoin {
  JoinNode join;
  LogicalNodePtr remaining;
};

// Take the join whose build defines the column from the probe pipeline. A join above it can
// stay in the pipeline only if its probe keys still exist without that build.
std::optional<ExtractedJoin> ExtractJoinForColumn(const LogicalNodePtr& node, ColumnId column) {
  const auto* join = std::get_if<JoinNode>(node.get());
  if (join == nullptr || join->kind != JoinKind::kInner || !IsOrdinaryEquijoin(*join)) {
    return std::nullopt;
  }
  const bool build_left = join->build == BuildSide::kLeft;
  const auto& build = build_left ? join->left : join->right;
  const auto& probe = build_left ? join->right : join->left;
  if (std::ranges::contains(OutputIds(*build), column)) {
    if (join->keys.size() != 1) {
      return std::nullopt;
    }
    return ExtractedJoin{.join = *join, .remaining = probe};
  }

  auto extracted = ExtractJoinForColumn(probe, column);
  if (!extracted) {
    return std::nullopt;
  }
  const auto remaining = OutputIds(*extracted->remaining);
  if (!std::ranges::all_of(join->keys, [&](const JoinKey& key) {
        return std::ranges::contains(remaining, (build_left ? key.right : key.left).id);
      })) {
    return std::nullopt;
  }
  JoinNode out = *join;
  (build_left ? out.right : out.left) = std::move(extracted->remaining);
  (build_left ? out.right_input_estimate : out.left_input_estimate).reset();
  out.estimate.reset();
  extracted->remaining = Make(std::move(out));
  return extracted;
}

bool ScanProvidesProbeKey(const LogicalNode& node, ColumnId key) {
  if (const auto* scan = std::get_if<ScanNode>(&node)) {
    return std::ranges::contains(scan->ids, key);
  }
  if (const auto* filter = std::get_if<FilterNode>(&node)) {
    return ScanProvidesProbeKey(*filter->input, key);
  }
  if (const auto* join = std::get_if<JoinNode>(&node)) {
    return ScanProvidesProbeKey(*(join->build == BuildSide::kLeft ? join->right : join->left), key);
  }
  return false;
}

LogicalNodePtr PlaceScalarEqualityOnBuild(const LogicalNodePtr& node, PlannerTrace* trace) {
  LogicalNodePtr current = MapInputs(node, [trace](const LogicalNodePtr& input) {
    return PlaceScalarEqualityOnBuild(input, trace);
  });
  const auto* filter = std::get_if<FilterNode>(current.get());
  if (filter == nullptr) {
    return current;
  }
  const auto* scalar = std::get_if<JoinNode>(filter->input.get());
  if (scalar == nullptr || scalar->kind != JoinKind::kOneRow) {
    return current;
  }
  if (filter->predicates.size() != 1) {
    TraceRewrite(trace, node, "scalar_on_build", TraceOutcome::kRejected, "predicate_count");
    return current;
  }
  const Predicate& predicate = filter->predicates.front();
  if (predicate.kind != Predicate::Kind::kCompareColumns || predicate.op != CompareOp::kEq ||
      !predicate.column || !predicate.other) {
    TraceRewrite(trace, node, "scalar_on_build", TraceOutcome::kRejected, "not_column_equality");
    return current;
  }
  const BoundColumn& left = *predicate.column;
  const BoundColumn& right = *predicate.other;
  if (left.type != right.type || (!IsInteger(left.type) && left.type != LogicalType::kDate)) {
    TraceRewrite(trace, node, "scalar_on_build", TraceOutcome::kRejected,
                 "unsupported_comparison_type");
    return current;
  }
  if (!IsTotalJoinInput(*scalar->left)) {
    TraceRewrite(trace, node, "scalar_on_build", TraceOutcome::kRejected, "unsafe_input");
    return current;
  }

  const auto scalar_ids = OutputIds(*scalar->right);
  if (scalar_ids.size() != 1) {
    TraceRewrite(trace, node, "scalar_on_build", TraceOutcome::kRejected, "scalar_arity");
    return current;
  }
  const ColumnId value = scalar_ids.front();
  const bool value_on_left = left.id == value;
  if (value_on_left == (right.id == value)) {
    TraceRewrite(trace, node, "scalar_on_build", TraceOutcome::kRejected, "not_one_scalar_operand");
    return current;
  }
  const ColumnId column = value_on_left ? right.id : left.id;
  auto extracted = ExtractJoinForColumn(scalar->left, column);
  if (!extracted) {
    TraceRewrite(trace, node, "scalar_on_build", TraceOutcome::kRejected, "no_matching_build");
    return current;
  }

  // The executor prepares builds from the outside in and can stop at an empty one. Make the
  // filtered join outermost so the scalar is still checked before any other build can stop it.
  // Keep the original scalar plan and comparison, including the NULL and cardinality rules.
  JoinNode& join = extracted->join;
  const bool build_left = join.build == BuildSide::kLeft;
  const JoinKey& key = join.keys.front();
  const BoundColumn& probe_key = build_left ? key.right : key.left;
  if ((!IsInteger(probe_key.type) && probe_key.type != LogicalType::kDate) ||
      !ScanProvidesProbeKey(*extracted->remaining, probe_key.id)) {
    TraceRewrite(trace, node, "scalar_on_build", TraceOutcome::kRejected, "unsupported_probe_key");
    return current;
  }
  TraceRewrite(trace, node, "scalar_on_build", TraceOutcome::kApplied, "preserve_scalar_check");
  auto& build = build_left ? join.left : join.right;
  auto& probe = build_left ? join.right : join.left;
  JoinNode one_row = *scalar;
  one_row.left = std::move(build);
  one_row.estimate = EstimateRows(*one_row.left, trace);
  FilterNode selection = *filter;
  selection.input = Make(std::move(one_row));
  build = Make(std::move(selection));
  probe = std::move(extracted->remaining);
  join.estimate = scalar->estimate;
  join.left_input_estimate.reset();
  join.right_input_estimate.reset();
  return Make(std::move(join));
}

std::optional<int64_t> FilteredJoinRows(int64_t probe_rows, const LogicalNode& input,
                                        const BoundColumn& key, RowEstimates& estimates) {
  const auto* filter = std::get_if<FilterNode>(&input);
  const auto* scan = filter == nullptr ? nullptr : std::get_if<ScanNode>(filter->input.get());
  if (scan == nullptr || scan->table == nullptr || scan->ids.size() != scan->fields.size()) {
    return std::nullopt;
  }
  const auto field_of = [&](ColumnId id) -> std::optional<int> {
    const auto at = std::ranges::find(scan->ids, id);
    if (at == scan->ids.end()) {
      return std::nullopt;
    }
    return scan->fields[Narrow<std::size_t>(at - scan->ids.begin())];
  };
  const auto rows = scan->table->exact_row_count();
  const auto key_field = field_of(key.id);
  if (!rows || *rows <= 0 || !key_field) {
    return std::nullopt;
  }
  const auto domain = estimates.Column(scan->table, *key_field).domain;
  // A domain below the table row count is evidence that one probe may expand into many rows.
  if (!domain || *domain < *rows) {
    return std::nullopt;
  }

  // Use the strongest single restriction. Several filters may describe the same set of rows.
  int64_t kept = *rows;
  for (const Predicate& predicate : filter->predicates) {
    if (!predicate.column || !IsIntegerOrDateEquality(predicate)) {
      continue;
    }
    if (const auto field = field_of(predicate.column->id)) {
      const auto range = estimates.Range(scan->table, *field);
      if (range.exact) {
        kept = std::min(kept,
                        PredicateRows(*rows, predicate, range,
                                      ColumnDomain(*scan->table, *field, range, estimates.trace()),
                                      estimates.trace()));
      }
    }
  }
  if (kept <= 0 || kept == *rows) {
    return std::nullopt;
  }
  // As in JoinRowsOf, divide the product by a known key domain. Using the dimension's domain
  // alone gives a larger estimate than using the larger of the two key domains.
  const Int128 joined = Int128{probe_rows} * kept / *domain;
  return Int128ToInt64(std::max(Int128{1}, joined));
}

std::optional<int64_t> AntiSurvivorEstimate(const JoinNode& anti, int64_t probe_rows,
                                            RowEstimates& estimates) {
  std::vector<ColumnId> keys;
  keys.reserve(anti.keys.size());
  for (const JoinKey& key : anti.keys) {
    keys.push_back(key.left.id);
  }
  const auto domain = DistinctValues(*anti.left, keys, estimates.trace());
  const auto build_rows = estimates.Rows(*anti.right);
  if (!domain || !build_rows || *domain <= *build_rows || *build_rows < 0) {
    return std::nullopt;
  }
  // In the uniform-key estimate, every build row can cover one distinct probe key. Counting
  // all build rows allows for overlap even when the build's own filters lack estimates.
  return Int128ToInt64(Int128{probe_rows} * (*domain - *build_rows) / *domain);
}

bool CanReassociate(const JoinNode& join) {
  return IsOrdinaryEquijoin(join) && !join.prepare_probe_build_first &&
         !join.shared_group_prefilter && !join.routes_periods && !join.build_row_limit;
}

// (A LEFT JOIN B) INNER JOIN C on B's columns rejects the NULL-extended rows
// of B. Build the A/B join from the smaller B/C result when the estimates
// predict a reduction. Bind by column ID until the final position resolution.
LogicalNodePtr ReassociateNullRejectedLeftJoin(const LogicalNodePtr& node, RowEstimates& estimates,
                                               int64_t build_ratio, PlannerTrace* trace) {
  LogicalNodePtr current = MapInputs(node, [&](const LogicalNodePtr& input) {
    return ReassociateNullRejectedLeftJoin(input, estimates, build_ratio, trace);
  });
  const auto* inner = std::get_if<JoinNode>(current.get());
  if (inner == nullptr || inner->kind != JoinKind::kInner || inner->keys.size() != 1 ||
      !CanReassociate(*inner)) {
    return current;
  }
  const auto* outer = std::get_if<JoinNode>(inner->left.get());
  const bool outer_on_left = outer != nullptr && outer->kind == JoinKind::kLeft;
  if (!outer_on_left) {
    outer = std::get_if<JoinNode>(inner->right.get());
  }
  if (outer == nullptr || outer->kind != JoinKind::kLeft) {
    return current;
  }
  if (!CanReassociate(*outer)) {
    TraceRewrite(trace, node, "reassociate_null_rejected_left", TraceOutcome::kRejected,
                 "outer_conditions");
    return current;
  }
  if (!IsTotalJoinInput(*outer->left) || !IsTotalJoinInput(*outer->right)) {
    TraceRewrite(trace, node, "reassociate_null_rejected_left", TraceOutcome::kRejected,
                 "unsafe_outer");
    return current;
  }
  const auto& dimension = outer_on_left ? inner->right : inner->left;
  if (!IsTotalJoinInput(*dimension)) {
    TraceRewrite(trace, node, "reassociate_null_rejected_left", TraceOutcome::kRejected,
                 "unsafe_dimension");
    return current;
  }
  const auto padded_ids = OutputIds(*outer->right);
  const JoinKey& key = inner->keys.front();
  const ColumnId id = (outer_on_left ? key.left : key.right).id;
  if (!std::ranges::contains(padded_ids, id)) {
    TraceRewrite(trace, node, "reassociate_null_rejected_left", TraceOutcome::kRejected,
                 "not_padded_key");
    return current;
  }
  const auto domain = DistinctValues(*outer->right, std::span(&id, 1), trace);
  const auto build_rows = estimates.Rows(*outer->right);
  const auto preserved_rows = estimates.Rows(*outer->left);
  const auto unfiltered_dimension_rows = estimates.Rows(*dimension);
  if (!domain || !build_rows || !preserved_rows || !unfiltered_dimension_rows) {
    TraceRewrite(trace, node, "reassociate_null_rejected_left", TraceOutcome::kRejected,
                 "unknown_estimate");
    return current;
  }
  const int64_t dimension_rows = estimates.FilteredScanRows(*dimension, *unfiltered_dimension_rows);
  if (dimension_rows >= *domain || dimension_rows >= *build_rows) {
    TraceRewrite(trace, node, "reassociate_null_rejected_left", TraceOutcome::kRejected,
                 "no_reduction");
    return current;
  }
  const auto reduced = Int128ToInt64(Int128{*build_rows} * dimension_rows / *domain);
  // An extra pass over B must buy a smaller hash build. Bound that build during execution,
  // since skew and duplicates can invalidate the estimate from the column's range.
  const int64_t build_limit = std::min(*build_rows, *preserved_rows) / 2;
  const bool smaller =
      reduced && *reduced <= build_limit &&
      ChooseBuildSide(preserved_rows, reduced, build_ratio, trace) == BuildSide::kRight;
  if (trace != nullptr && trace->WantsDecision("reassociate_null_rejected_left")) {
    trace->Decision("rewrite", "reassociate_null_rejected_left",
                    smaller ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                    smaller ? "smaller_build" : "build_guard",
                    {{"node_id", trace->NodeId(node)},
                     {"build_rows", *build_rows},
                     {"reduced_rows", reduced.value_or(-1)},
                     {"build_limit", build_limit}});
  }
  if (!smaller) {
    return current;
  }
  JoinNode below = *inner;
  (outer_on_left ? below.left : below.right) = outer->right;
  below.left_input_estimate = outer_on_left ? build_rows : dimension_rows;
  below.right_input_estimate = outer_on_left ? dimension_rows : build_rows;
  below.build =
      ChooseBuildSide(below.left_input_estimate, below.right_input_estimate, build_ratio, trace);
  below.estimate = reduced;
  below.needed_above.clear();
  JoinNode above = *outer;
  above.kind = JoinKind::kInner;
  above.right = Make(std::move(below));
  above.left_input_estimate = preserved_rows;
  above.right_input_estimate = reduced;
  above.build = BuildSide::kRight;
  above.build_row_limit = build_limit;
  above.estimate = inner->estimate;
  above.needed_above.clear();
  return Make(std::move(above));
}

bool ReadsFrom(const std::optional<BoundColumn>& column, const std::vector<ColumnId>& ids) {
  return column && std::ranges::contains(ids, column->id);
}

bool RejectsPadding(const Predicate& predicate, const std::vector<ColumnId>& padded) {
  // Predicate holds bound atoms. Boolean combinations and computed operands that cannot be
  // bound as atoms require a Compute between the filter and the join or an unproven column.
  using enum Predicate::Kind;
  switch (predicate.kind) {
    case kCompareColumns:
      // An ordinary comparison is UNKNOWN when either operand is NULL.
      return ReadsFrom(predicate.column, padded) || ReadsFrom(predicate.other, padded);
    case kCompare:
    case kLike:
    case kNotLike:
    case kIn:
    case kNotIn:
    case kIsNotNull:
    case kIsTrue:
      // Comparison and membership yield UNKNOWN for NULL. The WHERE null and Boolean tests
      // also fail to pass it.
      return ReadsFrom(predicate.column, padded);
    case kIsNull:
    case kIsDistinct:
    case kIsNotDistinct:
    case kFalse:
      // The null-aware tests can accept padding. A constant false result alone does not
      // motivate this rewrite.
      return false;
  }
  return false;
}

const JoinNode* LeftJoinRejectedBy(const FilterNode& filter, PlannerTrace* trace = nullptr) {
  const auto* join = std::get_if<JoinNode>(filter.input.get());
  if (join == nullptr || join->kind != JoinKind::kLeft || !CanReassociate(*join) ||
      !std::ranges::all_of(filter.predicates, CanSkipPredicate)) {
    return nullptr;
  }
  const auto padded = OutputIds(*join->right);
  const auto proof = std::ranges::find_if(
      filter.predicates, [&](const Predicate& p) { return RejectsPadding(p, padded); });
  if (proof == filter.predicates.end()) {
    return nullptr;
  }
  if (trace != nullptr && trace->WantsDecision("padding_proof")) {
    trace->Decision("rewrite", "padding_proof", TraceOutcome::kApplied, "predicate_rejects_null",
                    {{"node_id", trace->NodeId(filter.input)},
                     {"predicate", proof - filter.predicates.begin()},
                     {"predicate_kind", std::to_underlying(proof->kind)}});
  }
  return join;
}

LogicalNodePtr SimplifyFilteredLeftJoins(const LogicalNodePtr& node, RowEstimates& estimates,
                                         int64_t build_ratio, PlannerTrace* trace) {
  auto current = MapInputs(node, [&](const LogicalNodePtr& input) {
    return SimplifyFilteredLeftJoins(input, estimates, build_ratio, trace);
  });
  const auto* filter = std::get_if<FilterNode>(current.get());
  const auto* join = filter == nullptr ? nullptr : LeftJoinRejectedBy(*filter, trace);
  // An empty inner build can skip its probe. Changing the build or pushing a filter can
  // also skip evaluation on either input, so checked computations must keep their order.
  if (join == nullptr || !IsTotalJoinInput(*join->left) || !IsTotalJoinInput(*join->right)) {
    if (trace != nullptr && trace->WantsDecision("left_to_inner") && filter != nullptr) {
      const auto* original = std::get_if<JoinNode>(filter->input.get());
      if (original != nullptr && original->kind == JoinKind::kLeft) {
        trace->Decision("rewrite", "left_to_inner", TraceOutcome::kRejected,
                        join != nullptr ? "unsafe_input" : "null_rejection_unproved",
                        {{"node_id", trace->NodeId(node)}});
      }
    }
    return current;
  }
  JoinNode inner = *join;
  inner.kind = JoinKind::kInner;
  const auto padded = OutputIds(*inner.right);
  FilterNode above = *filter;
  above.predicates.clear();
  FilterNode right{.input = inner.right, .span = filter->span};
  for (const Predicate& predicate : filter->predicates) {
    if (ReadsFrom(predicate.column, padded) &&
        (!predicate.other || ReadsFrom(predicate.other, padded))) {
      right.predicates.push_back(predicate);
    } else {
      above.predicates.push_back(predicate);
    }
  }
  if (!right.predicates.empty()) {
    inner.right = Make(std::move(right));
    if (inner.right_input_estimate) {
      const auto unfiltered = estimates.Rows(*inner.right);
      if (unfiltered) {
        inner.right_input_estimate = std::min(
            *inner.right_input_estimate, estimates.FilteredScanRows(*inner.right, *unfiltered));
      }
    }
  }
  inner.build =
      ChooseBuildSide(inner.left_input_estimate, inner.right_input_estimate, build_ratio, trace);
  if (trace != nullptr && trace->WantsDecision("left_to_inner")) {
    trace->Decision("rewrite", "left_to_inner", TraceOutcome::kApplied, "null_rejected",
                    {{"node_id", trace->NodeId(node)},
                     {"old_build_left", join->build == BuildSide::kLeft},
                     {"build_left", inner.build == BuildSide::kLeft},
                     {"pushed", filter->predicates.size() - above.predicates.size()}});
  }
  above.input = Make(std::move(inner));
  return above.predicates.empty() ? above.input : Make(std::move(above));
}

LogicalNodePtr ReassociatePreservedJoins(const LogicalNodePtr& node, JoinKind kind,
                                         RowEstimates& estimates, int64_t build_ratio,
                                         PlannerTrace* trace,
                                         std::set<LogicalNodePtr>* moved_left = nullptr) {
  LogicalNodePtr current = MapInputs(node, [&](const LogicalNodePtr& input) {
    return ReassociatePreservedJoins(input, kind, estimates, build_ratio, trace, moved_left);
  });
  const auto* inner = std::get_if<JoinNode>(current.get());
  if (inner == nullptr || inner->kind != JoinKind::kInner || !IsOrdinaryEquijoin(*inner)) {
    return current;
  }
  const FilterNode* filter = nullptr;
  const auto find_outer = [&](const LogicalNodePtr& input) -> const JoinNode* {
    filter = kind == JoinKind::kLeft ? std::get_if<FilterNode>(input.get()) : nullptr;
    const auto* join =
        filter == nullptr ? std::get_if<JoinNode>(input.get()) : LeftJoinRejectedBy(*filter, trace);
    return join != nullptr && join->kind == kind ? join : nullptr;
  };
  const auto* outer = find_outer(inner->left);
  const bool outer_on_left = outer != nullptr;
  if (!outer_on_left) {
    outer = find_outer(inner->right);
  }
  const std::string_view rule = kind == JoinKind::kAnti ? "reassociate_anti" : "reassociate_left";
  if (outer == nullptr) {
    return current;
  }
  if (filter == nullptr && outer->build != BuildSide::kRight) {
    TraceRewrite(trace, node, rule, TraceOutcome::kRejected, "outer_build_orientation");
    return current;
  }
  if (!IsOrdinaryEquijoin(*outer) || (filter != nullptr && !CanReassociate(*inner))) {
    TraceRewrite(trace, node, rule, TraceOutcome::kRejected, "unsafe_conditions");
    return current;
  }
  const std::optional<int64_t> preserved_rows = outer->left_input_estimate;
  if (!preserved_rows.has_value() || *preserved_rows == std::numeric_limits<int64_t>::max()) {
    TraceRewrite(trace, node, rule, TraceOutcome::kRejected, "unknown_estimate");
    return current;
  }
  const std::vector<ColumnId> preserved = OutputIds(*outer->left);
  if (!std::ranges::all_of(inner->keys, [&](const JoinKey& key) {
        return std::ranges::contains(preserved, (outer_on_left ? key.left : key.right).id);
      })) {
    TraceRewrite(trace, node, rule, TraceOutcome::kRejected, "not_preserved_key");
    return current;
  }
  const LogicalNodePtr& dimension = outer_on_left ? inner->right : inner->left;
  if (!IsTotalJoinInput(*outer->left) || !IsTotalJoinInput(*outer->right) ||
      !IsTotalJoinInput(*dimension)) {
    TraceRewrite(trace, node, rule, TraceOutcome::kRejected, "unsafe_input");
    return current;
  }
  std::optional<int64_t> joined = inner->estimate;
  std::optional<int64_t> probes = preserved_rows;
  if (kind == JoinKind::kAnti) {
    // Keep both hash builds on the same inputs. Date-first has to produce fewer rows for
    // the second join to probe than anti-first.
    const BuildSide dimension_build = outer_on_left ? BuildSide::kRight : BuildSide::kLeft;
    if (inner->keys.size() != 1 || inner->build != dimension_build) {
      TraceRewrite(trace, node, rule, TraceOutcome::kRejected, "anti_build_orientation");
      return current;
    }
    const JoinKey& key = inner->keys.front();
    joined = FilteredJoinRows(*preserved_rows, *dimension, outer_on_left ? key.right : key.left,
                              estimates);
    probes = AntiSurvivorEstimate(*outer, *preserved_rows, estimates);
  } else if (filter != nullptr) {
    // The binder prices the outer unit before its WHERE filter (RelationEstimate). The
    // parent's estimate therefore measures the effect of the dimension join. For the filtered
    // case, scale it down to the original preserved input before comparing build sizes.
    if (!joined || !outer->estimate || *outer->estimate <= 0 ||
        *joined == std::numeric_limits<int64_t>::max() ||
        *outer->estimate == std::numeric_limits<int64_t>::max()) {
      return current;
    }
    const Int128 product = Int128{*joined} * *preserved_rows;
    joined = Int128ToInt64((product + *outer->estimate - 1) / *outer->estimate);
  }
  const bool fewer = joined && probes && *joined < *probes;
  if (trace != nullptr && trace->WantsDecision(rule)) {
    const std::string_view refusal = !joined || !probes ? "unknown_estimate" : "no_reduction";
    trace->Decision("rewrite", rule, fewer ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                    fewer ? "fewer_probes" : refusal,
                    {{"node_id", trace->NodeId(node)},
                     {"probes_before", probes.value_or(-1)},
                     {"probes_after", joined.value_or(-1)}});
  }
  if (!fewer) {
    return current;
  }

  // Keep the outer orientation while walking up the tree. A left build would
  // block another selective inner join from moving below this same LEFT join.
  JoinNode below = *inner;
  (outer_on_left ? below.left : below.right) = outer->left;
  if (filter != nullptr) {
    const auto dimension_rows = estimates.Rows(*dimension);
    (outer_on_left ? below.left_input_estimate : below.right_input_estimate) = preserved_rows;
    if (dimension_rows) {
      (outer_on_left ? below.right_input_estimate : below.left_input_estimate) =
          estimates.FilteredScanRows(*dimension, *dimension_rows);
      below.build = ChooseBuildSide(below.left_input_estimate, below.right_input_estimate,
                                    build_ratio, trace);
    }
  }
  below.estimate = joined;
  below.needed_above.clear();
  JoinNode above = *outer;
  above.left = Make(std::move(below));
  above.prepare_probe_build_first = kind == JoinKind::kAnti;
  above.estimate = kind == JoinKind::kAnti ? std::nullopt : joined;
  above.left_input_estimate = joined;
  above.needed_above.clear();
  if (filter != nullptr) {
    above.estimate = inner->estimate;
    FilterNode reordered = *filter;
    reordered.input = Make(std::move(above));
    return Make(std::move(reordered));
  }
  auto result = Make(std::move(above));
  if (moved_left != nullptr && CanReassociate(*outer) && !outer->probe_row_filter) {
    moved_left->insert(result);
  }
  return result;
}

LogicalNodePtr ReassociateLeftJoins(const LogicalNodePtr& root, RowEstimates& estimates,
                                    int64_t build_ratio, PlannerTrace* trace) {
  std::set<LogicalNodePtr> moved;
  auto reordered =
      ReassociatePreservedJoins(root, JoinKind::kLeft, estimates, build_ratio, trace, &moved);
  if (reordered == root) {
    return root;
  }
  // Consumers resolve by id. Discard a trial that changes the root's positional output.
  if (OutputIds(*reordered) != OutputIds(*root)) {
    TraceDiscardedOutput(trace, root, reordered);
    return root;
  }

  // Only the last move of each chain survives in the tree. Price its reduced
  // preserved input at the same threshold as a freshly bound LEFT join.
  const auto reprice = [&](this const auto& self, const LogicalNodePtr& node) -> LogicalNodePtr {
    if (!moved.contains(node)) {
      return MapInputs(node, self);
    }
    // Both inputs passed IsTotalJoinInput, so neither contains another LEFT join.
    const auto& join = std::get<JoinNode>(*node);
    const auto build = ChooseBuildSide(join.left_input_estimate, join.right_input_estimate,
                                       std::max(kPreservedBuildRatio, build_ratio), trace);
    if (build == join.build) {
      return node;
    }
    JoinNode changed = join;
    changed.build = build;
    return Make(std::move(changed));
  };
  return moved.empty() ? reordered : reprice(reordered);
}

bool SameEquality(const Predicate& a, const Predicate& b) {
  return IsIntegerOrDateEquality(a) && IsIntegerOrDateEquality(b) && a.column.has_value() &&
         b.column.has_value() && a.column->id == b.column->id &&
         a.constant.type == b.constant.type && a.constant.value == b.constant.value;
}

std::optional<Predicate> ThroughProject(const ProjectNode& project, const Predicate& predicate,
                                        bool check_input_slot = false) {
  ANTB1_CHECK(predicate.column.has_value());  // the equality reads a column
  std::size_t index = 0;
  if (check_input_slot) {
    if (!ReadsSlot(*predicate.column, project.ids)) {
      return std::nullopt;
    }
    index = Narrow<std::size_t>(predicate.column->index);
  } else {
    const auto at = std::ranges::find(project.ids, predicate.column->id);
    if (at == project.ids.end()) {
      return std::nullopt;
    }
    index = Narrow<std::size_t>(at - project.ids.begin());
  }
  if (index >= project.columns.size() ||
      (!project.constants.empty() &&
       (index >= project.constants.size() || project.constants[index].has_value())) ||
      project.columns[index].type != predicate.column->type ||
      (check_input_slot && (project.input == nullptr ||
                            !ReadsSlot(project.columns[index], OutputIds(*project.input))))) {
    return std::nullopt;
  }
  Predicate below = predicate;
  below.column = project.columns[index];
  return below;
}

// DecimalArith multiplies the unscaled values without a rescale. The
// binder can cap precision at 18 or 38, so check both endpoints against
// the actual result type. A DECIMAL column's declared width is no proof.
bool TotalDecimalProduct(const Expr& column, const Expr& factor, LogicalType result) {
  if (!std::holds_alternative<ColumnExpr>(column.node) || !IsInteger(column.type) ||
      column.type == LogicalType::kHugeInt || factor.type != LogicalType::kDecimal ||
      factor.type.scale() != result.scale()) {
    return false;
  }
  const auto* literal = std::get_if<ConstantExpr>(&factor.node);
  const auto* value = literal == nullptr ? nullptr : std::get_if<Int128>(&literal->value.value);
  if (value == nullptr || literal->value.type != factor.type) {
    return false;
  }
  const auto limit = RangeOf(result);
  const auto fits = [&](Int128 endpoint) {
    Int128 product = 0;
    return !__builtin_mul_overflow(endpoint, *value, &product) && product >= limit.min &&
           product <= limit.max;
  };
  const auto range = RangeOf(column.type);
  return fits(range.min) && fits(range.max);
}

// A filter can discard rows before a Compute only if every expression it skips is total.
// Cache exact footer ranges by physical field so multiple consumers of a table pay once.
class ComputeSafety {
 public:
  enum class Use : std::uint8_t { kFilter, kSharedProducer, kScalarKey };
  Use use = Use::kFilter;
  bool use_aggregate_extrema = false;
  bool regroups_batches = false;
  std::optional<JoinExpression> join_expression;
  RowEstimates* estimates = nullptr;
  PlannerTrace* trace = nullptr;

  bool CanWiden(const Expr& operand, LogicalType target, const LogicalNodePtr& input) {
    if (!IsExactWidening(operand.type, target)) {
      return false;
    }
    // A file can contain values outside a DECIMAL column's declared precision.
    // Convert checks the rescaled value even for a widening. Changing join order
    // can skip a cast, and regrouping batches can change which value fails first.
    return (!join_expression && !regroups_batches) || operand.type == target ||
           operand.type != LogicalType::kDecimal || DecimalFits(operand, input);
  }

  bool Total(const Expr& expr, const LogicalNodePtr& input) {
    if (std::holds_alternative<ColumnExpr>(expr.node) ||
        std::holds_alternative<ConstantExpr>(expr.node) || Arithmetic(expr, input)) {
      return true;
    }
    if (use != Use::kSharedProducer) {
      return false;
    }
    if (const auto* test = std::get_if<PredicateExpr>(&expr.node)) {
      return CanSkipPredicate(test->predicate) &&
             std::ranges::all_of(test->operands,
                                 [&](const ExprPtr& arg) { return arg && Total(*arg, input); });
    }
    const auto* arms = std::get_if<CaseExpr>(&expr.node);
    if (arms == nullptr || arms->whens.size() != arms->thens.size()) {
      return false;
    }
    // CASE evaluates and implicitly casts only the selected arm. Every possible arm and
    // conversion must be total before we can omit the expression for a discarded group.
    const auto value = [&](const ExprPtr& arm) {
      return arm == nullptr || ((arm->type == expr.type ||
                                 (IsInteger(arm->type) && IsInteger(expr.type) &&
                                  IsExactWidening(arm->type, expr.type)) ||
                                 (expr.type == LogicalType::kDouble &&
                                  (IsNumeric(arm->type) || arm->type == LogicalType::kDecimal))) &&
                                Total(*arm, input));
    };
    for (std::size_t i = 0; i < arms->whens.size(); ++i) {
      const auto& when = arms->whens[i];
      if ((when == nullptr && arms->thens[i] == nullptr) ||
          (when && (when->type != LogicalType::kBoolean || !Total(*when, input))) ||
          !value(arms->thens[i])) {
        return false;
      }
    }
    return value(arms->otherwise);
  }

  bool Arithmetic(const Expr& expr, const LogicalNodePtr& input) {
    const auto record = [&](bool total, std::string_view proof) {
      if (trace != nullptr && trace->WantsDecision("compute_domain")) {
        trace->Decision("rewrite", "compute_domain",
                        total ? TraceOutcome::kApplied : TraceOutcome::kRejected, proof,
                        {{"node_id", trace->NodeId(input)}, {"total", total}});
      }
      return total;
    };
    const auto* op = std::get_if<ArithExpr>(&expr.node);
    if (op == nullptr || op->left == nullptr || op->right == nullptr) {
      return false;
    }
    if (join_expression == JoinExpression::kCompute && expr.type == LogicalType::kDecimal &&
        op->op == ArithOp::kMultiply) {
      return record(TotalDecimalProduct(*op->left, *op->right, expr.type) ||
                        TotalDecimalProduct(*op->right, *op->left, expr.type),
                    "decimal_product");
    }
    if ((use != Use::kFilter) && NarrowExact(expr.type) &&
        (op->op == ArithOp::kAdd || op->op == ArithOp::kSubtract ||
         (use == Use::kScalarKey && op->op == ArithOp::kMultiply && IsInteger(expr.type)))) {
      const auto left = OperandBounds(*op->left, input, expr.type);
      const auto right = OperandBounds(*op->right, input, expr.type);
      if (left && right) {
        const auto limit = RangeOf(expr.type);
        // Operands fit in int64 at the result scale. The intermediate bounds fit in Int128.
        if (op->op == ArithOp::kMultiply) {
          return record(ProductFits(*left, *right, limit), "product_bounds");
        }
        const bool add = op->op == ArithOp::kAdd;
        return record((add ? left->min + right->min : left->min - right->max) >= limit.min &&
                          (add ? left->max + right->max : left->max - right->min) <= limit.max,
                      "sum_bounds");
      }
      record(false, "missing_bounds");
    }
    if (expr.type == LogicalType::kDecimal &&
        (op->op == ArithOp::kAdd || op->op == ArithOp::kSubtract)) {
      // At the result scale each operand fits with a spare integral digit for the carry.
      // This also proves that rescaling either operand cannot fail before the operation.
      const auto fits = [&](const ExprPtr& arg) {
        return arg->type == LogicalType::kDecimal && arg->type.scale() <= expr.type.scale() &&
               arg->type.width() - arg->type.scale() < expr.type.width() - expr.type.scale() &&
               DecimalFits(*arg, input);
      };
      return record(fits(op->left) && fits(op->right), "decimal_carry");
    }
    if (expr.type != LogicalType::kDouble ||
        (op->op != ArithOp::kAdd && op->op != ArithOp::kSubtract && op->op != ArithOp::kMultiply &&
         op->op != ArithOp::kDivide)) {
      return record(false, "unchecked_arithmetic");
    }
    // These operands convert to DOUBLE without a value error. Its four kernels use IEEE
    // arithmetic, including ordinary division by zero. Integer division and modulo differ.
    const auto total = [&](const ExprPtr& arg) {
      const LogicalType type = arg->type;
      return (type == LogicalType::kDouble || type == LogicalType::kDecimal ||
              type == LogicalType::kSmallInt || type == LogicalType::kUSmallInt ||
              type == LogicalType::kInteger) &&
             (std::holds_alternative<ColumnExpr>(arg->node) ||
              std::holds_alternative<ConstantExpr>(arg->node) || Arithmetic(*arg, input));
    };
    return record(total(op->left) && total(op->right), "double_operands");
  }

  const ColumnRange* RangeFor(const LogicalNodePtr& node, ColumnId id) {
    if (const auto* filter = std::get_if<FilterNode>(node.get())) {
      return RangeFor(filter->input, id);
    }
    if (use == Use::kScalarKey) {
      // Earlier scalar and mark subqueries append values. A later key still reads the same
      // outer column, even when the earlier dependent join has yet to be unnested.
      if (const auto* dep = std::get_if<DependentJoinNode>(node.get())) {
        return RangeFor(dep->left, id);
      }
      if (const auto* join = std::get_if<JoinNode>(node.get())) {
        const auto traits = Traits(join->kind);
        if (traits.one_row || traits.single_match || traits.appends_mark) {
          return RangeFor(join->left, id);
        }
      }
      if (const auto* compute = std::get_if<ComputeNode>(node.get())) {
        return std::ranges::contains(compute->ids, id) ? nullptr : RangeFor(compute->input, id);
      }
      if (const auto* project = std::get_if<ProjectNode>(node.get())) {
        const auto at = std::ranges::find(project->ids, id);
        if (at == project->ids.end()) {
          return nullptr;
        }
        const auto index = Narrow<std::size_t>(at - project->ids.begin());
        return RangeFor(project->input, project->columns.at(index).id);
      }
      // Group outputs keep the input key's non-NULL bounds. Grouping sets can
      // also produce NULL, which does not widen the range of non-NULL operands.
      const auto aggregate_range = [&](const auto& group) -> const ColumnRange* {
        if constexpr (requires { group.key_ids; }) {
          const auto at = std::ranges::find(group.key_ids, id);
          if (at != group.key_ids.end()) {
            const auto index = Narrow<std::size_t>(at - group.key_ids.begin());
            return RangeFor(group.input, group.keys.at(index).id);
          }
        }
        if (!use_aggregate_extrema) {
          return nullptr;
        }
        const auto call = std::ranges::find(group.aggregates, id, &AggregateCall::id);
        if (call == group.aggregates.end() ||
            (call->kind != AggKind::kMin && call->kind != AggKind::kMax) || !call->arg) {
          return nullptr;
        }
        // Every non-NULL extremum was an input value, including in a rollup.
        return RangeFor(group.input, call->arg->id);
      };
      if (const auto* group = std::get_if<GroupAggregateNode>(node.get())) {
        return aggregate_range(*group);
      }
      if (const auto* group = std::get_if<GroupingSetsNode>(node.get())) {
        return aggregate_range(*group);
      }
      if (use_aggregate_extrema) {
        if (const auto* aggregate = std::get_if<AggregateNode>(node.get())) {
          return aggregate_range(*aggregate);
        }
      }
    }
    if (const auto* join = std::get_if<JoinNode>(node.get());
        join != nullptr && (join->kind == JoinKind::kInner ||
                            ((use != Use::kFilter) && join->kind == JoinKind::kLeft))) {
      const ColumnRange* left = RangeFor(join->left, id);
      return left != nullptr ? left : RangeFor(join->right, id);
    }
    const auto* scan = std::get_if<ScanNode>(node.get());
    if (scan == nullptr || scan->table == nullptr || scan->ids.size() != scan->fields.size()) {
      return nullptr;
    }
    const auto at = std::ranges::find(scan->ids, id);
    if (at == scan->ids.end()) {
      return nullptr;
    }
    const int field = scan->fields[Narrow<std::size_t>(at - scan->ids.begin())];
    auto [it, inserted] = ranges_.try_emplace({scan->table.get(), field});
    if (inserted) {
      it->second = estimates != nullptr ? estimates->Range(scan->table, field)
                                        : ColumnRangeOf(*scan->table, field, trace);
    }
    return &it->second;
  }

  bool IntegerCastFits(const Expr& operand, LogicalType type, const LogicalNodePtr& input) {
    const auto bounds = OperandBounds(operand, input, operand.type);
    const auto target = RangeOf(type);
    return bounds && bounds->min >= target.min && bounds->max <= target.max;
  }

  // DECIMAL multiplication uses the unscaled operands. A wide result type
  // can still have narrow values when both source ranges are known exactly.
  bool NarrowProduct(const Expr& expr, const LogicalNodePtr& input) {
    const auto* op = std::get_if<ArithExpr>(&expr.node);
    if (op == nullptr || op->op != ArithOp::kMultiply || expr.type != LogicalType::kDecimal ||
        expr.type.scale() != op->left->type.scale() + op->right->type.scale()) {
      return false;
    }
    const auto left = OperandBounds(*op->left, input, op->left->type);
    const auto right = OperandBounds(*op->right, input, op->right->type);
    return left && right && ProductFits(*left, *right, RangeOf(LogicalType::kBigInt));
  }

 private:
  // OperandBounds only returns narrow endpoints. Every product fits in Int128.
  static bool ProductFits(IntegerRange left, IntegerRange right, IntegerRange limit) {
    const auto products = {left.min * right.min, left.min * right.max, left.max * right.min,
                           left.max * right.max};
    const auto [lo, hi] = std::ranges::minmax(products);
    return lo >= limit.min && hi <= limit.max;
  }

  static bool NarrowExact(LogicalType type) {
    return (IsInteger(type) && type != LogicalType::kHugeInt) ||
           (type == LogicalType::kDecimal && type.width() <= LogicalType::kMaxNarrowDecimalWidth);
  }

  // Bounds include every possible non-NULL operand, including the fallback of a COALESCE on
  // the nullable side of a join. Check the source precision before any implicit conversion.
  std::optional<IntegerRange> OperandBounds(const Expr& expr, const LogicalNodePtr& input,
                                            LogicalType target) {
    if (!NarrowExact(expr.type) || !NarrowExact(target) || expr.type.scale() > target.scale()) {
      return std::nullopt;
    }
    IntegerRange bounds;
    if (const auto* col = std::get_if<ColumnExpr>(&expr.node)) {
      const ColumnRange* range = RangeFor(input, col->id);
      if (range == nullptr || !range->exact) {
        if (use != Use::kScalarKey || !IsInteger(expr.type)) {
          return std::nullopt;
        }
        bounds = RangeOf(expr.type);
      } else if (range->non_null > 0) {
        if (!range->min.has_value() || !range->max.has_value()) {
          return std::nullopt;
        }
        bounds = {.min = *range->min, .max = *range->max};
      }
    } else if (const auto* constant = std::get_if<ConstantExpr>(&expr.node)) {
      const auto* value = std::get_if<Int128>(&constant->value.value);
      if (value == nullptr || constant->value.type != expr.type) {
        return std::nullopt;
      }
      bounds = {.min = *value, .max = *value};
    } else if (const auto* cast = std::get_if<CastExpr>(&expr.node);
               use == Use::kScalarKey && cast != nullptr &&
               IsExactWidening(cast->operand->type, expr.type)) {
      return OperandBounds(*cast->operand, input, target);
    } else if (const auto* op = std::get_if<ArithExpr>(&expr.node);
               use == Use::kScalarKey && op != nullptr && op->op == ArithOp::kModulo &&
               IsInteger(expr.type)) {
      const auto* divisor = std::get_if<ConstantExpr>(&op->right->node);
      const auto* value = divisor == nullptr ? nullptr : std::get_if<Int128>(&divisor->value.value);
      const auto operand = OperandBounds(*op->left, input, expr.type);
      if (value == nullptr || *value <= 0 || *value > RangeOf(expr.type).max || !operand) {
        return std::nullopt;
      }
      // A positive divisor bounds the magnitude and the remainder has the dividend's sign.
      const Int128 magnitude = *value - 1;
      bounds = {.min = std::min(Int128{0}, std::max(operand->min, -magnitude)),
                .max = std::max(Int128{0}, std::min(operand->max, magnitude))};
    } else if (const auto* arms = std::get_if<CaseExpr>(&expr.node);
               arms != nullptr && arms->thens.size() == arms->whens.size() &&
               std::ranges::all_of(arms->whens, [](const ExprPtr& when) { return !when; })) {
      const auto include = [&](const ExprPtr& arm) {
        if (arm == nullptr) {
          return false;  // a COALESCE arm must have a value
        }
        const auto value = OperandBounds(*arm, input, expr.type);
        if (!value.has_value()) {
          return false;
        }
        bounds.min = std::min(bounds.min, value->min);
        bounds.max = std::max(bounds.max, value->max);
        return true;
      };
      if (!std::ranges::all_of(arms->thens, include) ||
          (arms->otherwise != nullptr && !include(arms->otherwise))) {
        return std::nullopt;
      }
    } else {
      return std::nullopt;
    }
    const auto source = RangeOf(expr.type);
    if (bounds.min < source.min || bounds.max > source.max) {
      return std::nullopt;
    }
    const Int128 factor = PowerOfTen(target.scale() - expr.type.scale());
    bounds.min *= factor;
    bounds.max *= factor;
    const auto allowed = RangeOf(target);
    return bounds.min >= allowed.min && bounds.max <= allowed.max ? std::optional{bounds}
                                                                  : std::nullopt;
  }

  const ColumnRange* DecimalRangeFor(const LogicalNodePtr& input, ColumnId id) {
    if (join_expression != JoinExpression::kResidual) {
      return RangeFor(input, id);
    }
    // A residual reads the pair before the join hides either input. Look
    // through this join only, keeping ordinary visibility inside each child.
    const auto& join = std::get<JoinNode>(*input);
    const ColumnRange* left = RangeFor(join.left, id);
    return left != nullptr ? left : RangeFor(join.right, id);
  }

  bool DecimalFits(const Expr& expr, const LogicalNodePtr& input) {
    const IntegerRange allowed = RangeOf(expr.type);
    if (const auto* col = std::get_if<ColumnExpr>(&expr.node)) {
      const ColumnRange* range = col->id == kNoColumnId ? nullptr : DecimalRangeFor(input, col->id);
      return range != nullptr && range->exact &&
             (range->non_null == 0 || (range->min.has_value() && range->max.has_value() &&
                                       *range->min >= allowed.min && *range->max <= allowed.max));
    }
    if (const auto* literal = std::get_if<ConstantExpr>(&expr.node)) {
      const auto* value = std::get_if<Int128>(&literal->value.value);
      return value != nullptr && *value >= allowed.min && *value <= allowed.max;
    }
    return Arithmetic(expr, input);
  }

  std::map<std::pair<const Table*, int>, ColumnRange> ranges_;
};

struct PushdownState {
  PlannerTrace* trace = nullptr;
  std::set<const LogicalNode*> preserve;
  ComputeSafety compute_safety;
  std::set<ColumnId> pushed_group_keys;
  // A checked aggregate or an entire UNION ALL input can fail on rows an early filter removes.
  // An inferred filter can depend on other consumers, so preserve the trial for this pass.
  bool keep_filtered_plan = false;
};

LogicalNodePtr PushGroupFilters(const LogicalNodePtr& node, PushdownState& state,
                                GroupFilterContext context = {});

struct GroupEqualities {
  std::vector<Predicate> values;
  bool grouped = false;
  // An inferred empty build can skip this entire source. Keep barriers separate from facts:
  // a filter may establish a new fact above a barrier without making its source safe to skip.
  bool safe = false;
};

// Read footer bounds when placing an actual restriction. Speculative collection of facts
// on every join keeps the cheaper column/literal test.
GroupEqualities KnownGroupEqualities(const LogicalNodePtr& node, ComputeSafety* safety = nullptr);

bool CanSkipCompute(const ComputeNode& compute, ComputeSafety* safety) {
  return std::ranges::all_of(compute.exprs, [&](const ExprPtr& expr) {
    if (safety != nullptr) {
      return expr && safety->Total(*expr, compute.input);
    }
    return expr && (std::holds_alternative<ColumnExpr>(expr->node) ||
                    std::holds_alternative<ConstantExpr>(expr->node));
  });
}

LogicalNodePtr PushKeyFilter(const LogicalNodePtr& node, const Predicate& predicate,
                             PushdownState& state, GroupFilterContext context = {}) {
  const auto record = [&](bool allowed, std::string_view reason) {
    if (state.trace != nullptr && state.trace->WantsDecision("key_safety")) {
      state.trace->Decision("rewrite", "key_safety",
                            allowed ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
                            {{"node_id", state.trace->NodeId(node)}, {"operator", node->index()}});
    }
  };
  if (state.preserve.contains(node.get())) {
    record(false, "protected_producer");
    return Make(FilterNode{.input = node, .predicates = {predicate}, .span = predicate.span});
  }
  ANTB1_CHECK(predicate.column.has_value());  // the equality or its remapped copy
  const GroupFilterContext below_context = context.ForInput(*node);
  if (const auto* filter = std::get_if<FilterNode>(node.get())) {
    if (state.compute_safety.use == ComputeSafety::Use::kSharedProducer &&
        !std::ranges::all_of(filter->predicates, CanSkipPredicate)) {
      record(false, "unsafe_filter");
      return Make(FilterNode{.input = node, .predicates = {predicate}, .span = predicate.span});
    }
    if (std::ranges::any_of(filter->predicates,
                            [&](const Predicate& p) { return SameEquality(p, predicate); })) {
      record(false, "already_present");
      return node;
    }
    LogicalNodePtr below = PushKeyFilter(filter->input, predicate, state, below_context);
    if (const auto* placed = std::get_if<FilterNode>(below.get());
        placed != nullptr && placed->input == filter->input) {
      FilterNode out = *filter;
      out.predicates.push_back(predicate);
      return Make(std::move(out));
    }
    return WithInputs(*node, {std::move(below)});
  }
  if (const auto* project = std::get_if<ProjectNode>(node.get())) {
    if (const auto below = ThroughProject(
            *project, predicate, state.compute_safety.use == ComputeSafety::Use::kSharedProducer)) {
      record(true, "remap_project");
      return WithInputs(*node, {PushKeyFilter(project->input, *below, state, below_context)});
    }
    record(false, "unmapped_projection");
  }
  if (const auto* group = std::get_if<GroupAggregateNode>(node.get())) {
    const auto at = std::ranges::find(group->key_ids, predicate.column->id);
    if (at != group->key_ids.end()) {
      if (std::ranges::any_of(group->aggregates, CanFailOnGroup)) {
        if (state.compute_safety.use == ComputeSafety::Use::kSharedProducer) {
          record(false, "checked_aggregate");
          return Make(FilterNode{.input = node, .predicates = {predicate}, .span = predicate.span});
        }
        state.keep_filtered_plan = true;
      }
      record(true, "group_key");
      Predicate below = predicate;
      below.column = group->keys[Narrow<std::size_t>(at - group->key_ids.begin())];
      auto pushed = PushKeyFilter(group->input, below, state, below_context);
      if (pushed != group->input) {
        state.pushed_group_keys.insert(predicate.column->id);
      }
      return WithInputs(*node, {std::move(pushed)});
    }
    record(false, "not_group_key");
  }
  // Do not move a filter ahead of expressions which may fail, or through a computed key.
  if (const auto* compute = std::get_if<ComputeNode>(node.get()); compute != nullptr) {
    if (std::ranges::contains(compute->ids, predicate.column->id)) {
      record(false, "computed_key");
    } else if (CanSkipCompute(*compute, &state.compute_safety)) {
      record(true, "total_compute");
      return WithInputs(*node, {PushKeyFilter(compute->input, predicate, state, below_context)});
    } else {
      record(false, "unsafe_compute");
    }
  }
  if (const auto* join = std::get_if<JoinNode>(node.get());
      join != nullptr && join->residual.empty() &&
      KnownGroupEqualities(join->left, &state.compute_safety).safe &&
      KnownGroupEqualities(join->right, &state.compute_safety).safe) {
    const auto left_ids = OutputIds(*join->left);
    const auto right_ids = OutputIds(*join->right);
    const bool left = std::ranges::find(left_ids, predicate.column->id) != left_ids.end();
    const bool right = std::ranges::find(right_ids, predicate.column->id) != right_ids.end();
    // A condition on a LEFT join's preserved input may move; one on its nullable input may not.
    if ((left && (join->kind == JoinKind::kInner || join->kind == JoinKind::kLeft)) ||
        (right && join->kind == JoinKind::kInner)) {
      record(true, "join_input");
      JoinNode out = *join;
      auto& input = left ? out.left : out.right;
      input = PushKeyFilter(input, predicate, state, below_context);
      for (const JoinKey& key : join->keys) {
        const BoundColumn& source = left ? key.left : key.right;
        const BoundColumn& target = left ? key.right : key.left;
        if (source.id == predicate.column->id && source.type == target.type) {
          Predicate inferred = predicate;
          inferred.column = target;
          auto& other = left ? out.right : out.left;
          other = PushKeyFilter(other, inferred, state, below_context);
        }
      }
      return Make(std::move(out));
    }
    record(false, "join_semantics_or_key");
  } else if (join != nullptr) {
    record(false, join->residual.empty() ? "unsafe_join_input" : "join_residual");
  }
  LogicalNodePtr placed =
      Make(FilterNode{.input = node, .predicates = {predicate}, .span = predicate.span});
  if (state.compute_safety.use == ComputeSafety::Use::kSharedProducer) {
    const auto distribute = [&](const auto& set) {
      const auto key = std::ranges::find(set.ids, predicate.column->id);
      if (key == set.ids.end()) {
        return placed;
      }
      std::vector<LogicalNodePtr> inputs;
      for (std::size_t i = 0; i < set.inputs.size(); ++i) {
        Predicate branch = predicate;
        branch.column = set.columns[i][Narrow<std::size_t>(key - set.ids.begin())];
        inputs.push_back(PushKeyFilter(set.inputs[i], branch, state, below_context));
      }
      return WithInputs(*node, std::move(inputs));
    };
    if (const auto* set = std::get_if<SetOperationNode>(node.get());
        set != nullptr && std::ranges::all_of(set->formula, [](const SetTerm& term) {
          return term.kind == SetTermKind::kInput || term.kind == SetTermKind::kUnion;
        })) {
      return distribute(*set);
    }
    if (const auto* set = std::get_if<UnionAllNode>(node.get())) {
      return distribute(*set);
    }
  }
  if (std::holds_alternative<UnionAllNode>(*node)) {
    // A new condition above UNION ALL must reach its branches in this Optimize, too. Their
    // projections or aggregates may then admit it farther down. FALSE filters are left alone.
    LogicalNodePtr branches =
        FilterIntoUnionBranches(placed, &state.keep_filtered_plan, state.trace);
    return branches != placed ? PushGroupFilters(branches, state, context) : placed;
  }
  if (state.trace != nullptr && !std::holds_alternative<ProjectNode>(*node) &&
      !std::holds_alternative<ComputeNode>(*node) &&
      !std::holds_alternative<GroupAggregateNode>(*node) &&
      !std::holds_alternative<JoinNode>(*node)) {
    const bool scan = std::holds_alternative<ScanNode>(*node);
    record(scan, scan ? "scan" : "operator_barrier");
  }
  // Windows, limits, global aggregates, grouping sets and distinct set operations are barriers.
  return placed;
}

// Conditions true for every returned row, expressed in this node's output ids. `grouped`
// restricts cross-input inference to grouped relations, whose predicates the binder cannot
// route into their already-bound bodies. A nullable side contributes no guaranteed equality.
GroupEqualities KnownGroupEqualities(const LogicalNodePtr& node, ComputeSafety* safety) {
  if (const auto* filter = std::get_if<FilterNode>(node.get())) {
    if (safety != nullptr && safety->use == ComputeSafety::Use::kSharedProducer &&
        !std::ranges::all_of(filter->predicates, CanSkipPredicate)) {
      return {};
    }
    GroupEqualities out = KnownGroupEqualities(filter->input, safety);
    if (!out.safe) {
      return out;
    }
    for (const Predicate& predicate : filter->predicates) {
      if (IsIntegerOrDateEquality(predicate)) {
        out.values.push_back(predicate);
      }
    }
    return out;
  }
  if (const auto* project = std::get_if<ProjectNode>(node.get())) {
    GroupEqualities out = KnownGroupEqualities(project->input, safety);
    if (!out.safe) {
      return out;
    }
    std::vector<Predicate> mapped;
    for (std::size_t i = 0; i < project->columns.size(); ++i) {
      if (!project->constants.empty() && project->constants[i].has_value()) {
        continue;
      }
      for (const Predicate& predicate : out.values) {
        ANTB1_CHECK(predicate.column.has_value());  // every recorded fact is a column equality
        if (predicate.column->id == project->columns[i].id) {
          Predicate above = predicate;
          BoundColumn column = *predicate.column;
          column.id = project->ids[i];
          above.column = std::move(column);
          mapped.push_back(std::move(above));
        }
      }
    }
    out.values = std::move(mapped);
    return out;
  }
  if (const auto* group = std::get_if<GroupAggregateNode>(node.get())) {
    // An inferred key can empty the opposite build, skipping this aggregate entirely, or
    // remove one of its failing groups when this is the target. A consumer's own filter
    // can still cross a checked group in PushKeyFilter.
    if (std::ranges::any_of(group->aggregates, CanFailOnGroup)) {
      return {};
    }
    GroupEqualities out = KnownGroupEqualities(group->input, safety);
    if (!out.safe) {
      return out;
    }
    std::vector<Predicate> mapped;
    for (std::size_t i = 0; i < group->keys.size(); ++i) {
      for (const Predicate& predicate : out.values) {
        ANTB1_CHECK(predicate.column.has_value());
        if (predicate.column->id == group->keys[i].id) {
          Predicate above = predicate;
          BoundColumn column = *predicate.column;
          column.id = group->key_ids[i];
          above.column = std::move(column);
          mapped.push_back(std::move(above));
        }
      }
    }
    return {.values = std::move(mapped), .grouped = true, .safe = true};
  }
  // Inferred conditions can empty the opposite build and prevent this input from opening at
  // all. Therefore collecting facts observes the same expression-error barriers as moving them.
  if (const auto* compute = std::get_if<ComputeNode>(node.get());
      compute != nullptr && CanSkipCompute(*compute, safety)) {
    return KnownGroupEqualities(compute->input, safety);
  }
  if (const auto* join = std::get_if<JoinNode>(node.get());
      join != nullptr && join->residual.empty() &&
      (join->kind == JoinKind::kLeft || join->kind == JoinKind::kInner ||
       (join->kind == JoinKind::kAnti && IsOrdinaryEquijoin(*join) &&
        IsTotalJoinInput(*join->left) && IsTotalJoinInput(*join->right)))) {
    GroupEqualities left = KnownGroupEqualities(join->left, safety);
    GroupEqualities right = KnownGroupEqualities(join->right, safety);
    if (!left.safe || !right.safe) {
      return {};
    }
    // An anti join only removes left rows. Conditions on its right input say nothing about them.
    if (join->kind != JoinKind::kInner) {
      return left;
    }
    left.grouped = left.grouped || right.grouped;
    left.values.insert(left.values.end(), right.values.begin(), right.values.end());
    return left;
  }
  if (std::holds_alternative<ScanNode>(*node) || std::holds_alternative<RowCountNode>(*node)) {
    return {.safe = true};
  }
  return {};
}

LogicalNodePtr PlaceGroupFilter(const LogicalNodePtr& current, const FilterNode& filter,
                                PushdownState& state, GroupFilterContext context) {
  const auto* join = std::get_if<JoinNode>(filter.input.get());
  const bool grouped_probe =
      join != nullptr && join->kind == JoinKind::kInner && join->residual.empty() &&
      std::get_if<GroupAggregateNode>(
          (join->build == BuildSide::kLeft ? join->right : join->left).get()) != nullptr;
  if (grouped_probe) {
    if (!context.CanMove()) {
      TraceRewrite(state.trace, current, "group_filter", TraceOutcome::kRejected,
                   "order_sensitive");
      return current;
    }
    if (auto moved = FilterGroupedProbe(filter, GroupedProbeFilterMode::kLogical)) {
      TraceRewrite(state.trace, current, "group_filter", TraceOutcome::kApplied, "grouped_probe");
      return moved;
    }
    // A mixed filter may still have an exact key equality eligible for the existing
    // pushdown, provided every conjunct evaluated on the original matches is total.
    if (!std::ranges::all_of(filter.predicates, CanSkipPredicate)) {
      TraceRewrite(state.trace, current, "group_filter", TraceOutcome::kRejected,
                   "unsafe_predicate");
      return current;
    }
  }
  LogicalNodePtr below = filter.input;
  std::vector<Predicate> kept;
  for (std::size_t i = 0; i < filter.predicates.size(); ++i) {
    const auto& predicate = filter.predicates[i];
    const auto verdict = [&](bool moved, std::string_view reason) {
      if (state.trace != nullptr && state.trace->WantsDecision("group_predicate")) {
        state.trace->Decision("rewrite", "group_predicate",
                              moved ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
                              {{"node_id", state.trace->NodeId(current)}, {"predicate", i}});
      }
    };
    if (IsIntegerOrDateEquality(predicate)) {
      LogicalNodePtr pushed = PushKeyFilter(below, predicate, state, context.ForInput(*current));
      const auto* placed = std::get_if<FilterNode>(pushed.get());
      // Keep the original predicate order and filter span when nothing moved. In particular,
      // ordinary scan filters and repeated EXISTS checks need no rewrite here.
      if (pushed != below && (placed == nullptr || placed->input != below)) {
        verdict(true, "key_moved");
        below = std::move(pushed);
        continue;
      }
      verdict(false, "kept_at_boundary");
    } else {
      verdict(false, "not_key_equality");
    }
    kept.push_back(predicate);
  }
  if (kept.size() == filter.predicates.size()) {
    return current;
  }
  if (kept.empty()) {
    return below;
  }
  FilterNode out = filter;
  out.input = std::move(below);
  out.predicates = std::move(kept);
  // An equality moved below the group can leave only comparisons of completed aggregates.
  if (grouped_probe) {
    if (auto moved = FilterGroupedProbe(out, GroupedProbeFilterMode::kLogical)) {
      return moved;
    }
  }
  return Make(std::move(out));
}

LogicalNodePtr PushGroupFilters(const LogicalNodePtr& node, PushdownState& state,
                                GroupFilterContext context) {
  if (state.preserve.contains(node.get())) {
    return node;
  }
  LogicalNodePtr current = MapInputs(node, [&](const LogicalNodePtr& input) {
    return PushGroupFilters(input, state, context.ForInput(*node));
  });
  if (const auto* filter = std::get_if<FilterNode>(current.get())) {
    auto placed = PlaceGroupFilter(current, *filter, state, context);
    if (state.trace != nullptr && state.trace->WantsDecision("group_filter")) {
      state.trace->Decision(
          "rewrite", "group_filter",
          placed == current ? TraceOutcome::kUnchanged : TraceOutcome::kApplied,
          placed == current ? "kept_above" : "pushed_down",
          {{"node_id", state.trace->NodeId(node)}, {"predicates", filter->predicates.size()}});
    }
    current = std::move(placed);
  }
  const auto* join = std::get_if<JoinNode>(current.get());
  if (join != nullptr && (join->kind == JoinKind::kInner || join->kind == JoinKind::kLeft)) {
    JoinNode out = *join;
    const GroupEqualities left = KnownGroupEqualities(out.left);
    const GroupEqualities right = KnownGroupEqualities(out.right);
    if (!left.safe || !right.safe) {
      TraceRewrite(state.trace, node, "propagate_key", TraceOutcome::kRejected, "unsafe_input");
      return current;
    }
    const auto infer = [&](const GroupEqualities& known, bool from_left) {
      if (!known.grouped) {
        TraceRewrite(state.trace, node, "propagate_key", TraceOutcome::kRejected,
                     from_left ? "left_not_grouped" : "right_not_grouped");
        return;
      }
      for (const Predicate& predicate : known.values) {
        ANTB1_CHECK(predicate.column.has_value());
        for (const JoinKey& key : join->keys) {
          const BoundColumn& source = from_left ? key.left : key.right;
          const BoundColumn& target = from_left ? key.right : key.left;
          if (predicate.column->id == source.id && source.type != target.type) {
            TraceRewrite(state.trace, node, "propagate_key", TraceOutcome::kRejected,
                         "incompatible_key");
          }
          if (predicate.column->id == source.id && source.type == target.type) {
            Predicate inferred = predicate;
            inferred.column = target;
            auto& input = from_left ? out.right : out.left;
            auto pushed = PushKeyFilter(input, inferred, state, context.ForInput(*current));
            if (state.trace != nullptr && state.trace->WantsDecision("propagate_key")) {
              state.trace->Decision(
                  "rewrite", "propagate_key",
                  pushed == input ? TraceOutcome::kUnchanged : TraceOutcome::kApplied,
                  from_left ? "left_to_right" : "right_to_left",
                  {{"node_id", state.trace->NodeId(input)}});
            }
            input = std::move(pushed);
          }
        }
      }
    };
    infer(left, true);
    if (join->kind == JoinKind::kInner) {
      infer(out.right == join->right ? right : KnownGroupEqualities(out.right), false);
    } else {
      TraceRewrite(state.trace, node, "propagate_key", TraceOutcome::kRejected,
                   "nullable_to_preserved");
    }
    return out.left == join->left && out.right == join->right ? current : Make(std::move(out));
  }
  if (join != nullptr) {
    TraceRewrite(state.trace, node, "propagate_key", TraceOutcome::kRejected, "join_semantics");
  }
  return current;
}

// Compare the fixed-width grouped build with the columns the scan must retain for the
// grouping above the join. A string costs at least its 32-bit offset, even when empty.
bool GroupedBuildIsNarrower(const GroupAggregateNode& grouped, const GroupAggregateNode& parent,
                            const ScanNode& scan) {
  int64_t group_bits = 0;
  const auto add = [&](LogicalType type) {
    const int bits = ToArrow(type)->bit_width();
    group_bits += std::max(bits, 0);
    return bits > 0;
  };
  for (const auto& key : grouped.keys) {
    if (!add(key.type)) {
      return false;
    }
  }
  for (const auto& call : grouped.aggregates) {
    if (!add(call.type)) {
      return false;
    }
  }
  int64_t scan_bits = 0;
  for (const auto& key : parent.keys) {
    if (std::ranges::contains(scan.ids, key.id)) {
      scan_bits += key.type == LogicalType::kVarchar ? 32 : ToArrow(key.type)->bit_width();
    }
  }
  return group_bits <= scan_bits;
}

// Only change the probe under the result grouping. A nested group can feed its new
// output order to another aggregate or a window, including on a memory retry.
const GroupAggregateNode* ResidualLookupGroup(const LogicalNode& node, BuildSide side) {
  if (const auto* project = std::get_if<ProjectNode>(&node)) {
    return ResidualLookupGroup(*project->input, side);
  }
  if (const auto* limit = std::get_if<LimitNode>(&node)) {
    return ResidualLookupGroup(*limit->input, side);
  }
  if (const auto* sort = std::get_if<SortNode>(&node)) {
    return ResidualLookupGroup(*sort->input, side);
  }
  const auto* group = std::get_if<GroupAggregateNode>(&node);
  const auto* join = group == nullptr ? nullptr : std::get_if<JoinNode>(group->input.get());
  return join != nullptr && join->prefer_lookup_build && join->build == side ? group : nullptr;
}

// A build expression also runs on rows that never match. In particular, substring
// checks its offsets at runtime. A signed INTEGER literal always fits both bounds.
bool TotalLookupOperand(const ExprPtr& value) {
  if (std::holds_alternative<ColumnExpr>(value->node)) {
    return true;
  }
  const auto* fn = std::get_if<FunctionExpr>(&value->node);
  return fn != nullptr && fn->function == Function::kSubstring && fn->args.size() >= 2 &&
         fn->args.size() <= 3 && std::holds_alternative<ColumnExpr>(fn->args.front()->node) &&
         std::ranges::all_of(std::span(fn->args).subspan(1), [](const ExprPtr& arg) {
           return arg->type == LogicalType::kInteger &&
                  std::holds_alternative<ConstantExpr>(arg->node);
         });
}

ExprPtr Disjunction(std::vector<ExprPtr> terms) {
  if (terms.size() == 1) {
    return terms.front();
  }
  std::string name = "(" + terms.front()->name;
  for (const auto& term : std::span(terms).subspan(1)) {
    name.append(" OR ").append(term->name);
  }
  return std::make_shared<const Expr>(
      Expr{.node = BoolExpr{.op = BoolOp::kOr, .args = std::move(terms)},
           .type = LogicalType::kBoolean,
           .name = name + ")"});
}

// The overlap estimate predicts at least twice as many probes as lookup rows. Cache the
// leading lookup predicates as one nullable Boolean, only when it replaces a
// payload column. Leave every later term in place so TRUE still short-circuits
// it and NULL still evaluates it. The result grouping hides the extra column.
bool PrecomputeLookupPrefix(JoinNode& join, ColumnId last_id, const LogicalNodePtr& node,
                            PushdownState& state) {
  const auto reject = [&](std::string_view reason) {
    TraceRewrite(state.trace, node, "prefer_grouped_build", TraceOutcome::kRejected, reason);
    return false;
  };
  if (join.needed_above.empty()) {
    return reject("unknown_lookup_payload");
  }
  if (std::to_underlying(last_id) == std::numeric_limits<std::uint32_t>::max()) {
    return reject("column_ids_exhausted");
  }
  const auto* disjunction =
      join.residual.size() == 1 ? std::get_if<BoolExpr>(&join.residual.front()->node) : nullptr;
  if (disjunction == nullptr || disjunction->op != BoolOp::kOr) {
    return reject("lookup_residual_shape");
  }
  const auto& lookup = std::get<ScanNode>(*join.right);
  const auto& terms = disjunction->args;
  std::vector<ColumnId> moved;
  std::string_view stop = "lookup_only_residual";
  auto split = terms.begin();
  for (; split != terms.end(); ++split) {
    const auto* test = std::get_if<PredicateExpr>(&(*split)->node);
    if (test == nullptr || !CanSkipPredicate(test->predicate) ||
        !std::ranges::all_of(test->operands, TotalLookupOperand)) {
      stop = "unsafe_lookup_prefix";
      break;
    }
    std::vector<ColumnId> reads;
    CollectColumnIds(**split, reads);
    if (reads.empty() || !std::ranges::all_of(reads, [&](ColumnId id) {
          return std::ranges::contains(lookup.ids, id);
        })) {
      stop = "not_lookup_prefix";
      break;
    }
    moved.insert(moved.end(), reads.begin(), reads.end());
  }
  if (split == terms.begin() || split == terms.end()) {
    return reject(stop);
  }
  auto retained = join.needed_above;
  retained.push_back(join.keys.front().right.id);
  for (const auto& term : std::span(split, terms.end())) {
    CollectColumnIds(*term, retained);
  }
  if (std::ranges::all_of(moved,
                          [&](ColumnId id) { return std::ranges::contains(retained, id); })) {
    return reject("retained_lookup_payload");
  }
  // The estimate counts probes before the final equality. Disjoint key ranges
  // mean no pair will ever need the residual, regardless of the probe count.
  const auto& key = join.keys.front();
  const auto* probe = state.compute_safety.RangeFor(join.left, key.left.id);
  const auto* indexed = state.compute_safety.RangeFor(join.right, key.right.id);
  if (probe != nullptr && probe->exact && indexed != nullptr && indexed->exact &&
      (probe->non_null == 0 || indexed->non_null == 0 ||
       (probe->max && indexed->min && *probe->max < *indexed->min) ||
       (indexed->max && probe->min && *indexed->max < *probe->min))) {
    return reject("disjoint_lookup_keys");
  }
  const ColumnId id{std::to_underlying(last_id) + 1};
  join.right = Make(ComputeNode{.input = join.right,
                                .exprs = {Disjunction({terms.begin(), split})},
                                .ids = {id},
                                .span = join.span});
  std::vector<ExprPtr> remaining{std::make_shared<const Expr>(
      Expr{.node = ColumnExpr{.id = id}, .type = LogicalType::kBoolean, .name = "lookup_match"})};
  remaining.insert(remaining.end(), split, terms.end());
  join.residual.front() = Disjunction(std::move(remaining));
  return true;
}

// A grouped probe ends the scan pipeline, so its parent aggregate runs serially. Once
// filters fix every grouping key except the join key, at most one group can match each
// non-NULL value of that key. An ordinary inner join never indexes the NULL group.
LogicalNodePtr PreferGroupedBuild(const LogicalNodePtr& node, PushdownState& state, int64_t ratio,
                                  const GroupAggregateNode* lookup, ColumnId last_id) {
  auto current = MapInputs(node, [&](const LogicalNodePtr& input) {
    return PreferGroupedBuild(input, state, ratio, lookup, last_id);
  });
  const auto* parent = std::get_if<GroupAggregateNode>(current.get());
  const auto* join = parent == nullptr ? nullptr : std::get_if<JoinNode>(parent->input.get());
  if (join == nullptr || join->kind != JoinKind::kInner) {
    return current;
  }
  if (parent == lookup) {
    // Both orientations evaluate the residual on the same candidate pairs. Check that
    // the inputs can still be skipped on an empty build and that a memory retry cannot
    // change the aggregate by feeding its rows in a different order.
    if (ratio != kBuildSideRatio || join->residual.empty() || join->keys.size() != 1 ||
        join->keys.front().null_equal || !std::holds_alternative<ScanNode>(*join->right) ||
        !IsTotalJoinInput(*join->left) || !CanReorderGroups(parent->keys, parent->aggregates)) {
      TraceRewrite(state.trace, node, "prefer_grouped_build", TraceOutcome::kRejected,
                   "unsafe_join_or_aggregate");
      return current;
    }
    TraceRewrite(state.trace, node, "prefer_grouped_build", TraceOutcome::kApplied,
                 "residual_lookup");
    JoinNode changed = *join;
    changed.build = BuildSide::kRight;
    if (PrecomputeLookupPrefix(changed, last_id, node, state)) {
      TraceRewrite(state.trace, node, "prefer_grouped_build", TraceOutcome::kApplied,
                   "precompute_lookup_prefix");
    }
    return WithInputs(*current, {Make(std::move(changed))});
  }
  if (!join->residual.empty() || join->keys.size() != 1 || join->keys.front().null_equal ||
      std::ranges::any_of(parent->aggregates, CanFailOnGroup)) {
    TraceRewrite(state.trace, node, "prefer_grouped_build", TraceOutcome::kRejected,
                 "unsafe_join_or_aggregate");
    return current;
  }
  const bool left = join->build == BuildSide::kLeft;
  const auto& build = left ? join->left : join->right;
  const auto& probe = left ? join->right : join->left;
  const auto* scan = std::get_if<ScanNode>(build.get());
  const auto* group = std::get_if<GroupAggregateNode>(probe.get());
  if (scan == nullptr || scan->table == nullptr || scan->table->num_parts() < 2 ||
      group == nullptr || group->keys.size() < 2 || group->keys.size() != group->key_ids.size()) {
    TraceRewrite(state.trace, node, "prefer_grouped_build", TraceOutcome::kRejected,
                 "scan_or_group_shape");
    return current;
  }
  if (std::ranges::none_of(group->key_ids,
                           [&](ColumnId id) { return state.pushed_group_keys.contains(id); })) {
    TraceRewrite(state.trace, node, "prefer_grouped_build", TraceOutcome::kRejected,
                 "no_pushed_key");
    return current;
  }
  if (!GroupedBuildIsNarrower(*group, *parent, *scan)) {
    TraceRewrite(state.trace, node, "prefer_grouped_build", TraceOutcome::kRejected,
                 "not_narrower");
    return current;
  }
  const auto& key = join->keys.front();
  const auto& scan_key = left ? key.left : key.right;
  const auto& group_key = left ? key.right : key.left;
  const auto at = std::ranges::find(group->key_ids, group_key.id);
  if (at == group->key_ids.end() || group_key.id == kNoColumnId || scan_key.id == kNoColumnId ||
      scan_key.type != group_key.type ||
      (!IsInteger(group_key.type) && group_key.type != LogicalType::kDate) ||
      group_key.type == LogicalType::kHugeInt) {
    TraceRewrite(state.trace, node, "prefer_grouped_build", TraceOutcome::kRejected,
                 "unsupported_key");
    return current;
  }
  const auto facts = KnownGroupEqualities(probe, &state.compute_safety);
  if (!facts.safe || !std::ranges::all_of(group->key_ids, [&](ColumnId id) {
        return id == group_key.id || std::ranges::any_of(facts.values, [&](const Predicate& p) {
                 return p.column.has_value() && p.column->id == id;
               });
      })) {
    TraceRewrite(state.trace, node, "prefer_grouped_build", TraceOutcome::kRejected,
                 "uniqueness_unproved");
    return current;
  }
  const auto id = group->keys[Narrow<std::size_t>(at - group->key_ids.begin())].id;
  auto input = group->input;
  while (const auto* compute = std::get_if<ComputeNode>(input.get())) {
    if (std::ranges::contains(compute->ids, id)) {
      TraceRewrite(state.trace, node, "prefer_grouped_build", TraceOutcome::kRejected,
                   "computed_key");
      return current;
    }
    input = compute->input;
  }
  const auto* domain = state.compute_safety.RangeFor(input, id);
  const auto* indexed = state.compute_safety.RangeFor(build, scan_key.id);
  if (domain == nullptr || !domain->exact || !domain->min.has_value() || !domain->max.has_value() ||
      indexed == nullptr || !indexed->exact || !indexed->min.has_value() ||
      !indexed->max.has_value() || indexed->non_null <= 0 || *indexed->min > *domain->min ||
      *indexed->max < *domain->max || *domain->min < std::numeric_limits<int64_t>::min() ||
      *domain->max > std::numeric_limits<int64_t>::max()) {
    TraceRewrite(state.trace, node, "prefer_grouped_build", TraceOutcome::kRejected,
                 "range_unproved");
    return current;
  }
  // Keep a scan build whose range could prune any of the grouped keys. Inside that range
  // the join indexes at most one row per key; the remaining keys of the group are constant.
  const Int128 groups = std::min<Int128>((*domain->max - *domain->min) + 1, domain->non_null);
  if (groups <= 0 || (groups * ratio) > (Int128{indexed->non_null} * 100)) {
    TraceRewrite(state.trace, node, "prefer_grouped_build", TraceOutcome::kRejected, "build_ratio");
    return current;
  }
  TraceRewrite(state.trace, node, "prefer_grouped_build", TraceOutcome::kApplied,
               "unique_group_keys");
  JoinNode changed = *join;
  changed.build = left ? BuildSide::kRight : BuildSide::kLeft;
  return WithInputs(*current, {Make(std::move(changed))});
}

// ---- rule 1: COUNT(*) without WHERE -> RowCount ----

// Keep the occurrence path in the input of step 5. Rewriting an earlier sibling can
// invalidate a qualified selector's anchor, so no lookup may inspect the changed tree.
struct MetadataCountPolicy {
  const KnobContext* context = nullptr;
  std::optional<std::size_t> global;
  const KnobTargets* targets = nullptr;

  [[nodiscard]] bool Disabled() const {
    const auto index = targets != nullptr && targets->local ? targets->local : global;
    if (!index) {
      return false;
    }
    auto& evaluation = context->report.evaluations[*index];
    evaluation.outcome = KnobOutcome::kApplied;
    return context->settings[evaluation.setting].value == KnobValue::kOff;
  }
};

LogicalNodePtr CountStarToRowCount(const LogicalNodePtr& node, PlannerTrace* trace,
                                   const MetadataCountPolicy& policy) {
  if (const auto* agg = std::get_if<AggregateNode>(node.get())) {
    const auto* scan = std::get_if<ScanNode>(agg->input.get());
    if (agg->aggregates.size() == 1 && agg->aggregates.front().kind == AggKind::kCountStar) {
      if (scan == nullptr || !scan->table->exact_row_count().has_value()) {
        TraceRewrite(trace, node, "metadata_count", TraceOutcome::kRejected,
                     scan == nullptr ? "not_direct_scan" : "unknown_count");
      } else if (policy.Disabled()) {
        // The ordinary aggregate reads a zero-column scan after pruning. Keep the aggregate
        // and its input intact so subsequent passes see the original column IDs.
        TraceRewrite(trace, node, "metadata_count", TraceOutcome::kSkipped, "knob_disabled");
        return node;
      } else {
        TraceRewrite(trace, node, "metadata_count", TraceOutcome::kApplied, "exact_count");
        return Make(RowCountNode{.table = scan->table,
                                 .table_name = scan->table_name,
                                 .id = agg->aggregates.front().id,
                                 .span = agg->aggregates.front().span,
                                 .registered_source = scan->registered_source});
      }
    }
  }
  std::size_t index = 0;
  return MapInputs(node, [&](const LogicalNodePtr& input) {
    auto child = policy;
    if (policy.targets != nullptr) {
      child.targets = policy.targets->Child(index);
      ++index;
    }
    return CountStarToRowCount(input, trace, child);
  });
}

// ---- rule 2: GROUP BY keys that are functions of other keys ----

// A key computed from other keys alone (docs/adr/0018-dependent-group-keys.md) cannot split or
// merge groups: GroupAggregate(k, f(k)) over Compute becomes
// Project(Compute(f)(GroupAggregate(k))), which gives the same rows in the same output order,
// hashes fewer keys and computes f once per group. A key is dependent when it is an expression of
// the Compute right below the GroupAggregate that reads at least one column, and every column it
// reads is a key passed through that Compute and not DOUBLE (a DOUBLE key groups -0.0 with 0.0 and
// every NaN together, which a function of it could tell apart). Nothing sits between the Compute
// and the GroupAggregate, so the expression sees the same values either way: an error (an overflow)
// happens for the same input.
// The name of an aggregate's output column, as EXPLAIN shows the call: COUNT(*), SUM(x).
std::string CallName(const AggregateCall& call) {
  if (!call.arg.has_value()) {
    return "COUNT(*)";
  }
  return std::format("{}({}{})", ToString(call.kind),
                     call.kind == AggKind::kCountDistinct ? "DISTINCT " : "", call.arg->name);
}

// The expression of `compute` that defines column `id`; nullptr if the column passes through.
const ExprPtr* ComputedBy(const ComputeNode& compute, ColumnId id) {
  const auto it = std::ranges::find(compute.ids, id);
  if (it == compute.ids.end()) {
    return nullptr;
  }
  return &compute.exprs.at(Narrow<std::size_t>(it - compute.ids.begin()));
}

LogicalNodePtr GroupByDeterminingKeys(const GroupAggregateNode& group, PlannerTrace* trace) {
  const auto* compute = std::get_if<ComputeNode>(group.input.get());
  if (compute == nullptr) {
    return nullptr;
  }
  // Whether each key is dependent: computed by the Compute from keys alone. An expression of the
  // Compute reads only the Compute's input, so a key it reads is passed through.
  std::vector<bool> dependent(group.keys.size(), false);
  for (std::size_t k = 0; k < group.keys.size(); ++k) {
    const ExprPtr* expr = ComputedBy(*compute, group.keys[k].id);
    if (expr == nullptr) {
      continue;
    }
    std::vector<ColumnId> reads;
    CollectColumnIds(**expr, reads);
    bool approximate = false;
    dependent[k] = !reads.empty() && std::ranges::all_of(reads, [&](ColumnId read) {
      return std::ranges::any_of(group.keys, [&](const BoundColumn& key) {
        if (key.id != read) {
          return false;
        }
        approximate = key.type == LogicalType::kDouble;
        return !approximate;
      });
    });
    if (trace != nullptr && trace->WantsDecision("dependency_proof")) {
      const std::string_view invalid = approximate ? "double_key" : "non_key_input";
      const std::string_view reason = reads.empty() ? "no_input" : invalid;
      trace->Decision("rewrite", "dependency_proof",
                      dependent[k] ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                      dependent[k] ? "key_inputs_only" : reason,
                      {{"node_id", trace->NodeId(group.input)},
                       {"key", k},
                       {"column", std::to_underlying(group.keys[k].id)},
                       {"inputs", reads.size()}});
    }
  }
  if (std::ranges::none_of(dependent, [](bool d) { return d; })) {
    return nullptr;
  }
  // The GroupAggregate by the determining keys; `output` maps the input column of a kept key to the
  // key's output column.
  GroupAggregateNode kept = group;
  kept.keys.clear();
  kept.key_ids.clear();
  std::map<ColumnId, ColumnId> output;
  for (std::size_t k = 0; k < group.keys.size(); ++k) {
    if (!dependent[k]) {
      output.emplace(group.keys[k].id, group.key_ids.at(k));
      kept.keys.push_back(group.keys[k]);
      kept.key_ids.push_back(group.key_ids.at(k));
    }
  }
  // The dependent keys over its output, in key order, each the column it was as a key; the Project
  // passes every column through, so the nodes above read the same columns as before.
  ComputeNode above{.input = Make(std::move(kept)), .exprs = {}, .ids = {}, .span = compute->span};
  ProjectNode out{.input = nullptr, .columns = {}, .constants = {}, .ids = {}, .span = group.span};
  for (std::size_t k = 0; k < group.keys.size(); ++k) {
    BoundColumn column = group.keys[k];
    column.id = group.key_ids.at(k);
    if (dependent[k]) {
      above.exprs.push_back(
          MapColumns(*ComputedBy(*compute, group.keys[k].id), [&](ColumnExpr read) {
            const auto key = output.find(read.id);
            ANTB1_CHECK(key != output.end());
            read.id = key->second;
            return read;
          }));
      above.ids.push_back(column.id);
    }
    out.ids.push_back(column.id);
    out.columns.push_back(std::move(column));
  }
  for (const AggregateCall& call : group.aggregates) {
    out.columns.push_back(BoundColumn{.id = call.id, .name = CallName(call), .type = call.type});
    out.ids.push_back(call.id);
  }
  out.input = Make(std::move(above));
  return Make(std::move(out));
}

// Rewrites every GroupAggregate whose whole output is read. Under a Limit with no Sort in between,
// the nodes above stop reading after the rows they need: a key computed above the GroupAggregate
// would then be computed for those groups only, and an error (an overflow) in another group would
// no longer fail the query, as it does when every row computes it. A Sort reads everything. Both
// inputs of a join count as limited under a Limit (a probe may stop early; conservative for the
// build).
LogicalNodePtr DependentKeys(const LogicalNodePtr& node, bool limited, PlannerTrace* trace) {
  if (std::holds_alternative<LimitNode>(*node)) {
    limited = true;
  } else if (std::holds_alternative<SortNode>(*node)) {
    limited = false;
  }
  // A set operation reads every input in full (ADR 0039), as a GROUP BY does.
  const bool group = std::holds_alternative<GroupAggregateNode>(*node) ||
                     std::holds_alternative<SetOperationNode>(*node);
  LogicalNodePtr current = MapInputs(node, [&](const LogicalNodePtr& input) {
    return DependentKeys(input, limited && !group, trace);
  });
  if (const auto* aggregate = std::get_if<GroupAggregateNode>(current.get())) {
    if (limited) {
      TraceRewrite(trace, node, "dependent_keys", TraceOutcome::kRejected, "early_stop");
    } else if (LogicalNodePtr rewritten = GroupByDeterminingKeys(*aggregate, trace)) {
      TraceRewrite(trace, node, "dependent_keys", TraceOutcome::kApplied,
                   "determined_by_other_keys");
      return rewritten;
    } else {
      TraceRewrite(trace, node, "dependent_keys", TraceOutcome::kRejected, "no_safe_dependency");
    }
  }
  return current;
}

// ---- rule 3: Limit below Project and Compute ----

// Limit(Project(x)) -> Project(Limit(x)), and likewise for Compute: both keep every row, so
// limiting first gives the same rows, copies or computes only the rows kept, and puts the Limit
// right above a Sort (top-N). A Limit never moves below a Join.
LogicalNodePtr LimitBelowProject(const LogicalNodePtr& node, PlannerTrace* trace) {
  if (const auto* limit = std::get_if<LimitNode>(node.get())) {
    if (const auto* project = std::get_if<ProjectNode>(limit->input.get())) {
      TraceRewrite(trace, node, "limit_below_project", TraceOutcome::kApplied,
                   "row_preserving_project");
      LimitNode below = *limit;
      below.input = project->input;
      ProjectNode above = *project;
      above.input = LimitBelowProject(Make(std::move(below)), trace);
      return Make(std::move(above));
    }
    if (const auto* compute = std::get_if<ComputeNode>(limit->input.get())) {
      TraceRewrite(trace, node, "limit_below_project", TraceOutcome::kApplied,
                   "row_preserving_compute");
      LimitNode below = *limit;
      below.input = compute->input;
      ComputeNode above = *compute;
      above.input = LimitBelowProject(Make(std::move(below)), trace);
      return Make(std::move(above));
    }
    if (trace != nullptr && trace->WantsDecision("limit_barrier")) {
      trace->Decision(
          "rewrite", "limit_barrier", TraceOutcome::kSkipped, "operator_boundary",
          {{"node_id", trace->NodeId(limit->input)}, {"operator", limit->input->index()}});
    }
  }
  return MapInputs(
      node, [trace](const LogicalNodePtr& input) { return LimitBelowProject(input, trace); });
}

// ---- rule 4: projection pruning ----

// The columns a node's output must keep, by id. Ids of columns the node does not output match
// nothing (ids are unique in the plan).
using Needed = std::set<ColumnId>;

void Need(Needed& needed, const BoundColumn& column) { needed.insert(column.id); }

LogicalNodePtr Prune(const LogicalNodePtr& node, Needed needed, bool before_exchange = false,
                     PlannerTrace* trace = nullptr);

LogicalNodePtr AntiJoinForFilter(const FilterNode& filter, const Needed& needed,
                                 PlannerTrace* trace) {
  const auto* join = std::get_if<JoinNode>(filter.input.get());
  // Keep the right-build probe order. Residual predicates can fail on a later matching pair
  // that an anti join would skip after the first match.
  if (join == nullptr || join->kind != JoinKind::kLeft) {
    return nullptr;
  }
  if (join->build != BuildSide::kRight || !join->residual.empty() ||
      join->verify_dimension_business_field.has_value() || filter.predicates.size() != 1) {
    const std::string_view barrier =
        filter.predicates.size() != 1 ? "predicate_count" : "checked_match";
    TraceRewrite(trace, filter.input, "anti_join", TraceOutcome::kRejected,
                 join->build != BuildSide::kRight ? "left_build" : barrier);
    return nullptr;
  }
  const Predicate& predicate = filter.predicates.front();
  if (predicate.kind != Predicate::Kind::kIsNull || !predicate.column.has_value() ||
      !ReadsSlot(*predicate.column, OutputIds(*filter.input))) {
    TraceRewrite(trace, filter.input, "anti_join", TraceOutcome::kRejected, "no_null_test");
    return nullptr;
  }
  const auto right_ids = OutputIds(*join->right);
  // An ordinary equality makes this right key non-NULL in every match, so the filter keeps
  // exactly the padded rows. Only replace those rows if nothing above reads a padded value.
  const bool rejects_matches = std::ranges::any_of(join->keys, [&](const JoinKey& key) {
    return !key.null_equal && key.right.id == predicate.column->id &&
           ReadsSlot(key.right, right_ids);
  });
  if (!rejects_matches ||
      std::ranges::any_of(right_ids, [&](ColumnId id) { return needed.contains(id); })) {
    TraceRewrite(trace, filter.input, "anti_join", TraceOutcome::kRejected,
                 rejects_matches ? "right_output_required" : "match_may_be_null");
    return nullptr;
  }
  JoinNode anti = *join;
  anti.kind = JoinKind::kAnti;
  anti.estimate.reset();  // The LEFT join's estimate includes matches and padding.
  return Make(std::move(anti));
}

// Rewrites a node so that its output keeps at least the columns in `needed`. Only a Scan drops
// columns (fields) and only a Compute drops expressions, keeping their order; Filter, Sort and
// Limit pass the request through (with the columns they read), Project, Aggregate and
// GroupAggregate ask their input for exactly what they read, a Join asks both inputs for the
// request plus its keys and residual columns (each input keeps the ones it outputs), and a UnionAll
// asks each input for the columns it reads of it.
struct Pruner {
  const LogicalNodePtr& node;
  Needed& needed;
  bool before_exchange;
  PlannerTrace* trace;

  void Demand(std::string_view reason, std::size_t count) const {
    if (trace != nullptr && trace->WantsDecision("column_demand")) {
      trace->Decision("rewrite", "column_demand", TraceOutcome::kApplied, reason,
                      {{"node_id", trace->NodeId(node)}, {"propagated_ids", count}});
    }
  }

  [[nodiscard]] LogicalNodePtr PruneInput(const LogicalNodePtr& input, Needed columns) const {
    return Prune(input, std::move(columns), before_exchange, trace);
  }

  // `node` (of one input) over its input pruned to `below`.
  [[nodiscard]] LogicalNodePtr Over(Needed below) const {
    return WithInputs(*node, {PruneInput(InputsOf(*node).at(0), std::move(below))});
  }

  LogicalNodePtr operator()(const ScanNode& scan) const {
    ScanNode out = scan;
    out.fields.clear();
    out.ids.clear();
    for (std::size_t i = 0; i < scan.fields.size(); ++i) {
      if (needed.contains(scan.ids.at(i))) {
        out.fields.push_back(scan.fields[i]);
        out.ids.push_back(scan.ids.at(i));
      }
    }
    if (trace != nullptr && trace->WantsDecision("scan_columns")) {
      const bool changed = out.ids.size() != scan.ids.size();
      trace->Decision("rewrite", "scan_columns",
                      changed ? TraceOutcome::kApplied : TraceOutcome::kUnchanged,
                      changed ? "unused_columns" : "all_required",
                      {{"node_id", trace->NodeId(node)},
                       {"input_columns", scan.ids.size()},
                       {"required_columns", out.ids.size()}});
    }
    return Make(std::move(out));
  }

  LogicalNodePtr operator()(const FilterNode& filter) const {
    if (auto anti = AntiJoinForFilter(filter, needed, trace)) {
      if (trace != nullptr && trace->WantsDecision("anti_join")) {
        trace->Decision("rewrite", "anti_join", TraceOutcome::kApplied, "unmatched_only",
                        {{"node_id", trace->NodeId(node)}});
      }
      return PruneInput(anti, std::move(needed));
    }
    FilterNode out = filter;
    // `needed` as it arrives is the demand this Filter is under, recorded before its own
    // predicates join it below -- and **intersected with this node's own outputs**, because the
    // same set is carried down both branches of every join above, so under one of those it also
    // holds the ids of an ancestor's other branch. Replaced rather than appended to: `out` is a
    // copy of a node that may have been pruned before, and `Optimize` is idempotent. Both of those
    // were review findings on JoinNode::needed_above, the first of which silently disabled that
    // item wherever it was worth the most. Sorted, so a pass is a function of its input and not of
    // a hash order.
    std::vector<ColumnId> above;
    for (const ColumnId id : OutputIds(*node)) {
      if (needed.contains(id)) {
        above.push_back(id);
      }
    }
    std::ranges::sort(above);
    out.needed_above = std::move(above);  // set, and empty where nothing above reads a column
    for (const Predicate& p : filter.predicates) {
      if (p.column.has_value()) {
        Need(needed, *p.column);
      }
      if (p.other.has_value()) {
        Need(needed, *p.other);
      }
    }
    Demand("filter_predicates", needed.size());
    const LogicalNodePtr with = Make(std::move(out));
    return WithInputs(*with, {PruneInput(filter.input, std::move(needed))});
  }

  // Keeps the needed expressions; the input keeps the needed columns and what they read.
  LogicalNodePtr operator()(const WindowNode& window) const {
    // Keep every call, including unused results, and all dependencies. W1 windows are barriers.
    for (const WindowCall& call : window.calls) {
      needed.erase(call.id);
      for (const BoundColumn& arg : call.arguments) {
        Need(needed, arg);
      }
      for (const BoundColumn& key : call.partition_by) {
        Need(needed, key);
      }
      for (const SortKey& key : call.order_by) {
        Need(needed, key.column);
      }
    }
    Demand("window_barrier", needed.size());
    return Over(std::move(needed));
  }

  LogicalNodePtr operator()(const ComputeNode& compute) const {
    ComputeNode out{.input = nullptr, .exprs = {}, .ids = {}, .span = compute.span};
    for (std::size_t k = 0; k < compute.exprs.size(); ++k) {
      if (needed.contains(compute.ids.at(k))) {
        std::vector<ColumnId> reads;
        CollectColumnIds(*compute.exprs[k], reads);
        needed.insert(reads.begin(), reads.end());
        out.exprs.push_back(compute.exprs[k]);
        out.ids.push_back(compute.ids.at(k));
      } else if (trace != nullptr && trace->WantsDecision("prune_compute")) {
        trace->Decision("rewrite", "prune_compute", TraceOutcome::kApplied, "unused_expression",
                        {{"node_id", trace->NodeId(node)},
                         {"expression", k},
                         {"column", std::to_underlying(compute.ids.at(k))}});
      }
    }
    TraceRewrite(trace, node, "prune_compute",
                 out.exprs.empty() ? TraceOutcome::kApplied : TraceOutcome::kUnchanged,
                 out.exprs.empty() ? "remove_compute" : "keep_compute");
    out.input = PruneInput(compute.input, std::move(needed));
    return out.exprs.empty() ? out.input : Make(std::move(out));
  }

  LogicalNodePtr operator()(const ProjectNode& project) const {
    Needed below;
    for (std::size_t i = 0; i < project.columns.size(); ++i) {
      if (project.constants.empty() || !project.constants[i].has_value()) {
        Need(below, project.columns[i]);
      }
    }
    return Over(std::move(below));
  }

  LogicalNodePtr operator()(const AggregateNode& aggregate) const {
    Needed below;
    for (const AggregateCall& call : aggregate.aggregates) {
      if (call.arg.has_value()) {
        Need(below, *call.arg);
      }
    }
    return Over(std::move(below));
  }

  LogicalNodePtr operator()(const GroupAggregateNode& group) const {
    Needed below;
    for (const BoundColumn& key : group.keys) {
      Need(below, key);
    }
    for (const AggregateCall& call : group.aggregates) {
      if (call.arg.has_value()) {
        Need(below, *call.arg);
      }
    }
    return Over(std::move(below));
  }

  LogicalNodePtr operator()(const SortNode& sort) const {
    for (const SortKey& key : sort.keys) {
      Need(needed, key.column);
    }
    return Over(std::move(needed));
  }

  LogicalNodePtr operator()(const LimitNode& /*limit*/) const { return Over(std::move(needed)); }

  LogicalNodePtr operator()(const RowCountNode& /*rows*/) const { return node; }

  LogicalNodePtr operator()(const JoinNode& join) const {
    JoinNode out = join;
    // `needed` as it arrives is the demand this join is under, recorded before the join's own keys
    // and residual join it below -- but it is **not** a set of this join's columns. The same set is
    // carried down both branches of every join above, so at a nested join it also holds the ids of
    // an ancestor's other branch. Intersecting with this join's own outputs is what makes the field
    // mean what its name says, and it is load-bearing rather than tidy: the consumer refuses the
    // whole set when an id in it is not one the join outputs, so leaving a sibling's id in it
    // disabled the pruning on exactly the nested joins it is worth the most on.
    //
    // Sorted, and **replacing** whatever the field held: `out` is a copy of a node that may have
    // been pruned before (`Optimize` is idempotent and the tests assert it), and appending to an
    // already-recorded set would leave every id twice. Nothing reads the field by position, so that
    // would answer the same -- and go unnoticed, since EXPLAIN prints only what is *not* in it.
    out.needed_above.clear();
    for (const ColumnId id : OutputIds(*node)) {
      if (needed.contains(id)) {
        out.needed_above.push_back(id);
      }
    }
    std::ranges::sort(out.needed_above);
    for (const JoinKey& key : join.keys) {
      Need(needed, key.left);
      Need(needed, key.right);
    }
    Demand("join_keys", needed.size());
    for (const ExprPtr& conjunct : join.residual) {
      std::vector<ColumnId> reads;
      CollectColumnIds(*conjunct, reads);
      needed.insert(reads.begin(), reads.end());
    }
    Demand("join_residuals", needed.size());
    // Pruning preserves input cardinality. WithInputs would invalidate
    // the filtered right estimate on a pointer change, so the deferred
    // placement gate would compare unfiltered rows with filtered output.
    out.left = PruneInput(join.left, needed);
    out.right = PruneInput(join.right, needed);
    if (!before_exchange && out.right != join.right) {
      out.right_input_estimate.reset();  // retain the usual WithInputs behavior
    }
    return Make(std::move(out));
  }
  LogicalNodePtr operator()(const DependentJoinNode& /*join*/) const {
    // Prune nothing through a dependent join: its right input reads columns of its left input as
    // free variables, which no walk of the right input can see, so pruning the left input by what
    // the nodes above it need would drop them. Unreachable in a plan that Optimize returns, since
    // the unnesting pass runs first and replaces every dependent join or rejects the query; a plan
    // test that prunes a hand-built one gets this rule.
    return node;
  }
  // Needs its keys and its calls' arguments, as a GroupAggregate does.
  // Keeps every output and every input column: each is a key of the deduplication, so no column can
  // go unread (ADR 0039), unlike a union's.
  LogicalNodePtr operator()(const SetOperationNode& set) const {
    std::vector<LogicalNodePtr> inputs;
    inputs.reserve(set.inputs.size());
    for (std::size_t k = 0; k < set.inputs.size(); ++k) {
      Needed below;
      for (const BoundColumn& column : set.columns.at(k)) {
        Need(below, column);
      }
      Demand("deduplication_keys", below.size());
      inputs.push_back(PruneInput(set.inputs[k], std::move(below)));
    }
    return WithInputs(*node, std::move(inputs));
  }
  LogicalNodePtr operator()(const GroupingSetsNode& group) const {
    Needed below;
    for (const BoundColumn& key : group.keys) {
      Need(below, key);
    }
    for (const AggregateCall& call : group.aggregates) {
      if (call.arg.has_value()) {
        Need(below, *call.arg);
      }
    }
    return Over(std::move(below));
  }
  // Keeps every output, as a Project does: a column nothing above reads is still computed in every
  // branch, as a derived table's is (narrowing both is a later item of ADR 0036).
  LogicalNodePtr operator()(const UnionAllNode& union_all) const {
    std::vector<LogicalNodePtr> inputs;
    inputs.reserve(union_all.inputs.size());
    for (std::size_t k = 0; k < union_all.inputs.size(); ++k) {
      Needed below;
      for (const BoundColumn& column : union_all.columns.at(k)) {
        Need(below, column);
      }
      Demand("union_outputs", below.size());
      inputs.push_back(PruneInput(union_all.inputs[k], std::move(below)));
    }
    return WithInputs(*node, std::move(inputs));
  }
};

LogicalNodePtr Prune(const LogicalNodePtr& node, Needed needed, bool before_exchange,
                     PlannerTrace* trace) {
  return std::visit(
      Pruner{.node = node, .needed = needed, .before_exchange = before_exchange, .trace = trace},
      *node);
}

// Rule 6: every expression a Compute or a join's residual computes, rewritten by
// RewriteArithmetic (arithmetic_rewrite.h). Reads no column id and adds none.
LogicalNodePtr RewriteArithmeticIn(const LogicalNodePtr& node, PlannerTrace* trace) {
  LogicalNodePtr out = MapInputs(
      node, [trace](const LogicalNodePtr& input) { return RewriteArithmeticIn(input, trace); });
  const auto rewrite = [&](std::vector<ExprPtr>& exprs) {
    bool changed = false;
    for (std::size_t i = 0; i < exprs.size(); ++i) {
      auto& expr = exprs[i];
      ExprPtr rewritten = RewriteArithmetic(expr, trace);
      if (trace != nullptr && trace->WantsDecision("arithmetic")) {
        trace->Decision("rewrite", "arithmetic",
                        rewritten != expr ? TraceOutcome::kApplied : TraceOutcome::kUnchanged,
                        rewritten != expr ? "normalized" : "kept_expression",
                        {{"node_id", trace->NodeId(node)}, {"expression", i}});
      }
      if (rewritten != expr) {
        expr = std::move(rewritten);
        changed = true;
      }
    }
    return changed;
  };
  if (const auto* compute = std::get_if<ComputeNode>(out.get())) {
    ComputeNode rewritten = *compute;
    return rewrite(rewritten.exprs) ? Make(std::move(rewritten)) : out;
  }
  if (const auto* join = std::get_if<JoinNode>(out.get())) {
    JoinNode rewritten = *join;
    return rewrite(rewritten.residual) ? Make(std::move(rewritten)) : out;
  }
  return out;
}

// Aggregate output ids belong to one reference and survive filter movement and the switch to
// partial/final aggregation. Keep the nested aggregates too: a consumer-specific outer group
// can become cheap to recompute if every consumer still reads the same materialized partial.
void CollectAggregateIds(const LogicalNodePtr& node, std::vector<ColumnId>& ids) {
  if (std::holds_alternative<AggregateNode>(*node) ||
      std::holds_alternative<GroupAggregateNode>(*node)) {
    const auto output = OutputIds(*node);
    ids.push_back(output.empty() ? kNoColumnId : output.front());
  }
  for (const LogicalNodePtr& input : InputsOf(*node)) {
    CollectAggregateIds(input, ids);
  }
}

struct ReusableAggregate {
  std::vector<LogicalNodePtr> members;
  std::size_t widest = 0;
  // One set per aggregate in the common subtree, one id per consumer of that aggregate.
  std::vector<std::set<ColumnId>> consumers;
};

struct SharingEstimates {
  PlannerTrace* trace = nullptr;
  int remaining = kSharingEstimateBudget;
  // A rewrite often keeps its producers unchanged. Remember the decisions that spent the
  // allowance so exhausting it later cannot make the same producer appear to have lost reuse.
  std::map<LogicalNodePtr, bool> refined;

  bool WorthHolding(const SharedSubPlan& group) {
    const auto& producer = group.members[group.widest];
    const int before = remaining;
    const auto report = [&](bool worth, std::string_view reason) {
      if (trace != nullptr && trace->WantsDecision("hold_estimate")) {
        trace->Decision("sharing", "hold_estimate",
                        worth ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
                        {{"node_id", trace->NodeId(producer)},
                         {"members", group.members.size()},
                         {"before_budget", before},
                         {"remaining", remaining}});
      }
      return worth;
    };
    if (const auto found = refined.find(producer); found != refined.end()) {
      return report(found->second, "cached");
    }
    const bool worth = WorthSharing(group, remaining, trace);
    if (remaining < before) {
      refined.emplace(producer, worth);
      return report(worth, "refined");
    }
    return report(worth, "direct");
  }
};

std::vector<ReusableAggregate> ReusableAggregates(const LogicalNodePtr& root,
                                                  SharingEstimates& estimates) {
  std::vector<ReusableAggregate> result;
  for (SharedSubPlan& group : SharedSubPlans({.root = root, .output = {}}, estimates.trace)) {
    if (estimates.WorthHolding(group)) {
      ReusableAggregate reuse{
          .members = std::move(group.members), .widest = group.widest, .consumers = {}};
      for (const LogicalNodePtr& member : reuse.members) {
        std::vector<ColumnId> ids;
        CollectAggregateIds(member, ids);
        // SharedSubPlans compares inputs in order, so the same traversal of each member
        // visits corresponding aggregates in the same order, even across different aliases.
        reuse.consumers.resize(ids.size());
        for (std::size_t i = 0; i < ids.size(); ++i) {
          reuse.consumers[i].insert(ids[i]);
        }
      }
      result.push_back(std::move(reuse));
    }
  }
  return result;
}

bool StillShared(const ReusableAggregate& before, const ReusableAggregate& after) {
  return std::ranges::any_of(before.consumers, [&](const auto& old_consumers) {
    return !old_consumers.contains(kNoColumnId) && old_consumers.size() == before.members.size() &&
           std::ranges::any_of(after.consumers, [&](const auto& new_consumers) {
             return std::ranges::includes(new_consumers, old_consumers);
           });
  });
}

// The comparison uses sets, which lose the association between a member and its output.
// Recover that association only for a selected refusal. An old consumer can still be in
// a different reusable group even though no group covers the entire original cohort.
void TraceLostConsumers(PlannerTrace& trace, const ReusableAggregate& group,
                        const std::vector<ReusableAggregate>& after) {
  for (const auto& member : group.members) {
    std::vector<ColumnId> ids;
    CollectAggregateIds(member, ids);
    for (std::size_t i = 0; i < ids.size(); ++i) {
      const auto id = ids[i];
      const auto survivor = std::ranges::find_if(after, [&](const auto& candidate) {
        return std::ranges::any_of(candidate.consumers,
                                   [id](const auto& consumers) { return consumers.contains(id); });
      });
      const bool found = survivor != after.end();
      std::string_view reason = found ? "split_group" : "no_reuse";
      if (id == kNoColumnId || i >= group.consumers.size() ||
          group.consumers[i].size() != group.members.size()) {
        reason = "ambiguous_output";
      }
      trace.Decision(
          "sharing", "protect_consumer", TraceOutcome::kRejected, reason,
          {{"node_id", trace.NodeId(member)},
           {"producer", trace.NodeId(group.members[group.widest])},
           {"aggregate", i},
           {"output_id", std::to_underlying(id)},
           {"other_producer", found ? trace.NodeId(survivor->members[survivor->widest]) : 0}});
    }
  }
}

// Try the ordinary rewrite first. All consumers can benefit when their inputs are rewritten
// alike. If a materializable aggregate loses a consumer, retry from the original tree with
// those producers as boundaries, so the consumer's restriction stays above the shared result.
template <class Rewrite>
arrow::Result<LogicalNodePtr> PreserveSharedAggregates(const LogicalNodePtr& root,
                                                       SharingEstimates& estimates,
                                                       PushdownState& state, PlannerTrace* trace,
                                                       const Rewrite& rewrite) {
  const auto record = [&](const LogicalNodePtr& candidate, TraceOutcome outcome,
                          std::string_view reason, std::size_t previous, std::size_t lost = 0) {
    if (trace != nullptr && trace->WantsDecision("protect")) {
      trace->Decision("sharing", "protect", outcome, reason,
                      {{"node_id", trace->NodeId(root)},
                       {"candidate", trace->NodeId(candidate)},
                       {"lost_groups", lost},
                       {"previous", previous},
                       {"protected", state.preserve.size()}});
    }
  };
  const auto trial = [&] -> arrow::Result<LogicalNodePtr> {
    if (trace != nullptr) {
      trace->BeginTrial();
    }
    // The join search has checkpoints inside the trial. A stop there
    // must unwind before checking sharing or starting another trial.
    arrow::Result<LogicalNodePtr> result = rewrite(state);
    if (!result.ok() && trace != nullptr) {
      trace->EndTrial(false);
    }
    return result;
  };
  ARROW_ASSIGN_OR_RAISE(auto next, trial());
  const auto keep = [&](std::string_view reason) {
    if (trace != nullptr) {
      record(next, next == root ? TraceOutcome::kUnchanged : TraceOutcome::kApplied, reason,
             state.preserve.size());
      trace->EndTrial(true);
    }
  };
  if (next == root || state.keep_filtered_plan) {
    keep(next == root ? "unchanged" : "required_filter");
    return next;
  }
  std::vector<ColumnId> aggregate_ids;
  CollectAggregateIds(root, aggregate_ids);
  if (aggregate_ids.size() < 2) {
    keep("too_few_aggregates");
    return next;
  }
  const auto before = ReusableAggregates(root, estimates);
  while (!before.empty()) {
    const auto after = ReusableAggregates(next, estimates);
    const auto previous = state.preserve.size();
    std::size_t lost = 0;
    for (const auto& group : before) {
      if (std::ranges::none_of(
              after, [&](const auto& candidate) { return StillShared(group, candidate); })) {
        ++lost;
        if (trace != nullptr && trace->WantsDecision("protect_consumer")) {
          TraceLostConsumers(*trace, group, after);
        }
        for (const LogicalNodePtr& member : group.members) {
          state.preserve.insert(member.get());
        }
      }
    }
    if (lost == 0) {
      break;
    }
    const bool retry = state.preserve.size() != previous;
    if (trace != nullptr) {
      record(next, TraceOutcome::kRejected, retry ? "retry" : "restore_original", previous, lost);
      trace->EndTrial(false, next);
      if (trace->stopped()) {
        return arrow::Status::Cancelled("planning stopped");
      }
    }
    if (!retry) {
      return root;  // A change outside the protected members also obscured their sharing.
    }
    ARROW_ASSIGN_OR_RAISE(next, trial());
  }
  keep(before.empty() ? "no_reusable_group" : "reuse_preserved");
  return next;
}

// The input joins can have different physical build sides, so require total filters
// and no residuals before eliminating one branch. A narrow DECIMAL times at most
// INT64_MAX rows fits in DECIMAL(38, s), in any accumulation and merge order.
std::optional<int64_t> WindowSourceRowBound(const LogicalNode& node) {
  if (const auto* scan = std::get_if<ScanNode>(&node)) {
    return scan->table ? scan->table->exact_row_count() : std::nullopt;
  }
  if (const auto* filter = std::get_if<FilterNode>(&node)) {
    return std::ranges::all_of(filter->predicates, CanSkipPredicate)
               ? WindowSourceRowBound(*filter->input)
               : std::nullopt;
  }
  const auto* join = std::get_if<JoinNode>(&node);
  if (join == nullptr || join->kind != JoinKind::kInner || !join->residual.empty()) {
    return std::nullopt;
  }
  const auto left = WindowSourceRowBound(*join->left);
  const auto right = WindowSourceRowBound(*join->right);
  int64_t product = 0;
  if (!left || !right || __builtin_mul_overflow(*left, *right, &product)) {
    return std::nullopt;
  }
  return product;
}

bool ExactWindowDetail(const ProjectNode& detail, const BoundColumn& avg_argument,
                       bool& missing_bound) {
  const auto* group = std::get_if<GroupAggregateNode>(detail.input.get());
  const auto arg = std::ranges::find(detail.ids, avg_argument.id);
  if (group == nullptr || group->aggregates.size() != 1 || arg == detail.ids.end() ||
      !std::ranges::all_of(group->keys,
                           [](const BoundColumn& key) { return IsInteger(key.type); })) {
    return false;
  }
  const auto& sum = group->aggregates.front();
  if (detail.columns[Narrow<std::size_t>(arg - detail.ids.begin())].id != sum.id ||
      sum.kind != AggKind::kSum || !sum.arg || sum.arg->type != LogicalType::kDecimal ||
      sum.arg->type.width() > LogicalType::kMaxNarrowDecimalWidth) {
    return false;
  }
  missing_bound = !WindowSourceRowBound(*group->input).has_value();
  return !missing_bound;
}

// Admit a single numeric comparison in DOUBLE and require total operands.
bool TotalWindowResidual(const LogicalNodePtr& node, const JoinNode& join) {
  if (join.residual.empty()) {
    return true;
  }
  if (join.residual.size() != 1) {
    return false;
  }
  const ExprPtr& residual = join.residual.front();
  const auto* pred = std::get_if<PredicateExpr>(&residual->node);
  const auto numeric = [](const ExprPtr& operand) {
    return IsNumeric(operand->type) || operand->type == LogicalType::kDecimal;
  };
  return pred != nullptr && pred->predicate.kind == Predicate::Kind::kCompareColumns &&
         pred->operands.size() == 2 && std::ranges::all_of(pred->operands, numeric) &&
         (pred->operands.front()->type == LogicalType::kDouble ||
          pred->operands.back()->type == LogicalType::kDouble) &&
         CanPrecomputeScalarKey(*residual, node);
}

// A structural group compares scan names. Dropping a branch also requires that its
// scans read the same Table objects at the same input paths.
bool SameWindowTables(const LogicalNodePtr& source, const LogicalNodePtr& peer) {
  if (const auto* scan = std::get_if<ScanNode>(source.get())) {
    const auto* other = std::get_if<ScanNode>(peer.get());
    return other != nullptr && scan->table == other->table;
  }
  return std::ranges::equal(InputsOf(*source), InputsOf(*peer), SameWindowTables);
}

// Map each peer output to the same origin and input path in the retained subtree.
std::vector<std::size_t> WindowPeerSlots(const SharedSubPlan& group, const LogicalNodePtr& source,
                                         const LogicalNodePtr& peer) {
  const auto from = std::ranges::find(group.members, source);
  const auto to = std::ranges::find(group.members, peer);
  if (from == group.members.end() || to == group.members.end() || group.combined_producer ||
      group.separate_partition_states || !group.reader_predicates.empty() ||
      !SameWindowTables(source, peer)) {
    return {};
  }
  const auto& source_columns = group.columns[Narrow<std::size_t>(from - group.members.begin())];
  const auto& peer_columns = group.columns[Narrow<std::size_t>(to - group.members.begin())];
  std::vector<std::size_t> result;
  for (const int column : peer_columns) {
    const auto found = std::ranges::find(source_columns, column);
    if (found == source_columns.end()) {
      return {};
    }
    result.push_back(Narrow<std::size_t>(found - source_columns.begin()));
  }
  return result;
}

LogicalNodePtr TryAggregateWindow(const LogicalNodePtr& node, const JoinNode& join,
                                  bool summary_left, const LogicalNodePtr& root,
                                  std::optional<std::vector<SharedSubPlan>>& shared,
                                  ColumnId& last_id, PlannerTrace* trace) {
  const auto reject = [&](std::string_view reason) {
    if (trace != nullptr && trace->WantsDecision("window_proof")) {
      trace->Decision("rewrite", "window_proof", TraceOutcome::kRejected, reason,
                      {{"node_id", trace->NodeId(node)}, {"summary_left", summary_left}});
    }
    return node;
  };
  const auto* summary = DirectProject(summary_left ? join.left : join.right);
  const auto& peer_node = summary_left ? join.right : join.left;
  const auto* peer = DirectProject(peer_node);
  if (summary == nullptr || peer == nullptr) {
    return reject("project_shape");
  }
  const auto* group = std::get_if<GroupAggregateNode>(summary->input.get());
  if (group == nullptr || group->keys.size() != 1 || group->aggregates.size() != 1 ||
      !IsInteger(group->keys.front().type)) {
    return reject("group_shape");
  }
  const auto& avg = group->aggregates.front();
  const auto* avg_argument = avg.arg ? &*avg.arg : nullptr;
  const auto* detail = DirectProject(group->input);
  const auto& partition = group->keys.front();
  const auto& key = join.keys.front();
  const auto summary_key = summary_left ? key.left.id : key.right.id;
  const auto peer_key = summary_left ? key.right.id : key.left.id;
  const auto key_slot = std::ranges::find(summary->ids, summary_key);
  if (avg.kind != AggKind::kAvg || avg_argument == nullptr || detail == nullptr ||
      key_slot == summary->ids.end() ||
      summary->columns[Narrow<std::size_t>(key_slot - summary->ids.begin())].id !=
          group->key_ids.front()) {
    return reject("summary_key");
  }
  bool missing_bound = false;
  if (!ExactWindowDetail(*detail, *avg_argument, missing_bound)) {
    return reject(missing_bound ? "unknown_row_bound" : "inexact_argument");
  }
  if (!TotalWindowResidual(node, join)) {
    return reject("unsafe_residual");
  }
  if (!shared.has_value()) {
    shared = SharedSubPlans({.root = root, .output = {}}, trace);
  }
  std::vector<BoundColumn> peer_columns;
  for (const auto& match : *shared) {
    for (const auto slot : WindowPeerSlots(match, group->input, peer_node)) {
      peer_columns.push_back(detail->columns[slot]);
      peer_columns.back().id = detail->ids[slot];
    }
    if (!peer_columns.empty()) {
      break;
    }
  }
  const auto peer_slot = std::ranges::find(peer->ids, peer_key);
  if (peer_columns.size() != peer->ids.size() || peer_slot == peer->ids.end() ||
      peer_columns[Narrow<std::size_t>(peer_slot - peer->ids.begin())].id != partition.id) {
    return reject("source_mismatch");
  }

  ProjectNode output{.ids = OutputIds(*node), .span = join.span};
  std::vector<BoundColumn> summary_columns;
  for (const auto& column : summary->columns) {
    if (column.id != group->key_ids.front() && column.id != avg.id) {
      return reject("unexpected_output");
    }
    auto& mapped = summary_columns.emplace_back(column);
    mapped.id = column.id == avg.id ? avg.id : partition.id;
  }
  const auto& left = summary_left ? summary_columns : peer_columns;
  const auto& right = summary_left ? peer_columns : summary_columns;
  output.columns = left;
  output.columns.insert(output.columns.end(), right.begin(), right.end());
  auto window_input = group->input;
  // An ordinary equality rejects the NULL partition. The proven bound makes the
  // skipped average total, and the detail aggregate still consumes its full input.
  if (!key.null_equal) {
    window_input =
        Make(FilterNode{.input = std::move(window_input),
                        .predicates = {{.kind = Predicate::Kind::kIsNotNull, .column = partition}},
                        .span = join.span});
  }
  output.input = Make(WindowNode{.input = std::move(window_input),
                                 .calls = {{.aggregate = avg.kind,
                                            .arguments = {*avg_argument},
                                            .partition_by = {partition},
                                            .frame = WindowCall::Frame::kWholePartition,
                                            .type = avg.type,
                                            .name = "avg",
                                            .id = avg.id,
                                            .span = avg.span}},
                                 .span = join.span});
  if (!join.residual.empty()) {
    if (last_id == kNoColumnId) {
      last_id = MaxColumnId(*root);
    }
    last_id = ColumnId{std::to_underlying(last_id) + 1};
    const ColumnId id = last_id;
    const auto expr = MapColumns(join.residual.front(), [&](const ColumnExpr& column) {
      const auto slot = std::ranges::find(output.ids, column.id);
      ANTB1_CHECK(slot != output.ids.end());
      return ColumnExpr{.id = output.columns[Narrow<std::size_t>(slot - output.ids.begin())].id};
    });
    auto computed = Make(ComputeNode{
        .input = std::move(output.input), .exprs = {expr}, .ids = {id}, .span = join.span});
    output.input = Make(
        FilterNode{.input = std::move(computed),
                   .predicates = {{.kind = Predicate::Kind::kIsTrue,
                                   .column = BoundColumn{.id = id, .type = LogicalType::kBoolean}}},
                   .span = join.span});
  }
  return Make(std::move(output));
}

// The scalar branch still has to evaluate on an empty input, when the window
// has no rows. A literal product propagates the NULL sum without other work.
bool ScaledSum(const ComputeNode& compute, ColumnId total) {
  if (compute.exprs.size() != 1 || compute.ids.size() != 1) {
    return false;
  }
  const auto* op = std::get_if<ArithExpr>(&compute.exprs.front()->node);
  const auto product = [&](const ExprPtr& value, const ExprPtr& scale) {
    const auto* column = std::get_if<ColumnExpr>(&value->node);
    return column != nullptr && column->id == total &&
           std::holds_alternative<ConstantExpr>(scale->node);
  };
  return op != nullptr && op->op == ArithOp::kMultiply &&
         (product(op->left, op->right) || product(op->right, op->left));
}

bool SameSummand(const LogicalNodePtr& grouped, ColumnId subtotal_arg, const LogicalNodePtr& scalar,
                 ColumnId total_arg, const std::vector<SharedSubPlan>& shared) {
  const auto source = OutputIds(*grouped);
  const auto peer = OutputIds(*scalar);
  const auto arg = std::ranges::find(peer, total_arg);
  if (arg == peer.end()) {
    return false;
  }
  const auto slot = Narrow<std::size_t>(arg - peer.begin());
  return std::ranges::any_of(shared, [&](const auto& match) {
    const auto slots = WindowPeerSlots(match, grouped, scalar);
    return slot < slots.size() && source[slots[slot]] == subtotal_arg;
  });
}

// A second parallel scan can be cheaper than buffering and summing every
// subtotal. On a simple integer scan the crossover was about eight rows per
// group. Allow small windows outright and keep the savings of avoiding a join.
bool PreferSeparateScalarSum(const LogicalNode& source, const LogicalNode& grouped, int64_t rows,
                             RowEstimates& estimates) {
  constexpr int64_t kSmallWindowGroups = 4096;
  constexpr int64_t kRowsPerGroup = 8;
  const auto* input = &source;
  while (const auto* filter = std::get_if<FilterNode>(input)) {
    input = filter->input.get();
  }
  if (!std::holds_alternative<ScanNode>(*input) || rows <= kSmallWindowGroups) {
    return false;
  }
  // Both counts refer to the unfiltered scan. Missing key ranges give no
  // evidence that grouping reduces the number of rows.
  const auto groups = estimates.Rows(grouped).value_or(rows);
  return groups > std::max(kSmallWindowGroups, rows / kRowsPerGroup);
}

// Each input row belongs to exactly one group, including the NULL key. With
// at most INT64_MAX narrow terms, even the sum of absolute values fits both
// HUGEINT and DECIMAL(38, s). The window ignores NULL subtotals just as the
// scalar ignores NULL terms. Apply HAVING only after it has seen every group.
LogicalNodePtr TryScalarSumWindow(const LogicalNodePtr& node, const JoinNode& join,
                                  const LogicalNodePtr& root,
                                  std::optional<std::vector<SharedSubPlan>>& shared,
                                  RowEstimates& estimates) {
  auto* trace = estimates.trace();
  const auto reject = [&](std::string_view reason) {
    TraceRewrite(trace, node, "window_proof", TraceOutcome::kRejected, reason);
    return node;
  };
  const auto* group = std::get_if<GroupAggregateNode>(join.left.get());
  const auto* project = DirectProject(join.right);
  const auto& value = project != nullptr ? project->input : join.right;
  const auto* scale = std::get_if<ComputeNode>(value.get());
  const auto* scalar = std::get_if<AggregateNode>((scale != nullptr ? scale->input : value).get());
  if (group == nullptr || group->aggregates.size() != 1 || scalar == nullptr ||
      scalar->aggregates.size() != 1 || join.build != BuildSide::kRight || !join.keys.empty() ||
      !join.residual.empty()) {
    return reject("scalar_shape");
  }
  const auto& subtotal = group->aggregates.front();
  const auto& total = scalar->aggregates.front();
  if (subtotal.kind != AggKind::kSum || total.kind != AggKind::kSum || !subtotal.arg ||
      !total.arg || subtotal.arg->type != total.arg->type || subtotal.type != total.type ||
      (!IsInteger(subtotal.arg->type) && subtotal.arg->type != LogicalType::kDecimal)) {
    return reject("inexact_argument");
  }
  // Compute appends a value. Only a projection can hide the original total.
  if ((scale != nullptr && (project == nullptr || !ScaledSum(*scale, total.id))) ||
      (project != nullptr &&
       (project->columns.size() != 1 ||
        project->columns.front().id != (scale != nullptr ? scale->ids.front() : total.id)))) {
    return reject("scalar_expression");
  }
  // The summand may be computed (including checked arithmetic). The same
  // expression still runs on all matching input rows in the retained branch.
  const auto* compute = std::get_if<ComputeNode>(group->input.get());
  if (compute != nullptr &&
      (compute->ids.size() != 1 || compute->ids.front() != subtotal.arg->id)) {
    return reject("summand_shape");
  }
  const auto& source = *(compute != nullptr ? compute->input : group->input);
  const auto rows = WindowSourceRowBound(source);
  if (!rows) {
    return reject("unknown_row_bound");
  }
  if (PreferSeparateScalarSum(source, *join.left, *rows, estimates)) {
    return reject("insufficient_reduction");
  }
  if (!shared) {
    shared = SharedSubPlans({.root = root, .output = {}}, trace);
  }
  if (!SameSummand(group->input, subtotal.arg->id, scalar->input, total.arg->id, *shared)) {
    return reject("source_mismatch");
  }
  if (CanFailOnGroup(subtotal)) {
    ComputeSafety safety;
    safety.trace = trace;
    if (compute == nullptr || !safety.NarrowProduct(*compute->exprs.front(), compute->input)) {
      return reject("wide_summand");
    }
  }
  const auto result = project != nullptr ? project->ids.front() : total.id;
  const BoundColumn sum{.id = subtotal.id, .name = "sum", .type = subtotal.type};
  auto window = Make(WindowNode{.input = join.left,
                                .calls = {{.aggregate = AggKind::kSum,
                                           .arguments = {sum},
                                           .frame = WindowCall::Frame::kWholePartition,
                                           .type = total.type,
                                           .name = "sum",
                                           .id = scale != nullptr ? total.id : result,
                                           .span = total.span}},
                                .span = join.span});
  if (scale == nullptr) {
    return window;
  }
  // Keep the original result scale and checked multiplication. Hide the
  // intermediate total so the replacement has exactly the join's output ids.
  ProjectNode output{.input = WithInputs(*value, {window}),
                     .columns = group->keys,
                     .ids = OutputIds(*node),
                     .span = join.span};
  for (std::size_t i = 0; i < output.columns.size(); ++i) {
    output.columns[i].id = group->key_ids[i];
  }
  output.columns.push_back(sum);
  output.columns.push_back({.id = scale->ids.front(), .type = scale->exprs.front()->type});
  return Make(std::move(output));
}

// Match against the original tree. A successful match replaces the entire subtree.
LogicalNodePtr RewriteAggregateWindow(const LogicalNodePtr& root, RowEstimates& estimates) {
  auto* trace = estimates.trace();
  ColumnId last_id = kNoColumnId;
  std::optional<std::vector<SharedSubPlan>> shared;
  const auto rewrite = [&](this const auto& self, const LogicalNodePtr& node,
                           GroupFilterContext context) -> LogicalNodePtr {
    // The comparison still reads every group. Check the context outside
    // this filter and join together, including any early stop above them.
    if (const auto* filter = std::get_if<FilterNode>(node.get());
        filter != nullptr && filter->predicates.size() == 1 &&
        filter->predicates.front().kind == Predicate::Kind::kCompareColumns) {
      if (const auto* scalar = std::get_if<JoinNode>(filter->input.get());
          scalar != nullptr && scalar->kind == JoinKind::kOneRow &&
          context.ForInput(*filter->input).CanMove()) {
        auto candidate = TryScalarSumWindow(filter->input, *scalar, root, shared, estimates);
        if (candidate != filter->input) {
          TraceRewrite(trace, filter->input, "aggregate_window", TraceOutcome::kApplied,
                       "scalar_sum");
          return WithInputs(*node, {candidate});
        }
      }
    }
    if (const auto* join = std::get_if<JoinNode>(node.get());
        context.CanMove() && join != nullptr && join->kind == JoinKind::kInner &&
        join->keys.size() == 1) {
      for (const bool summary_left : {true, false}) {
        if (auto candidate =
                TryAggregateWindow(node, *join, summary_left, root, shared, last_id, trace);
            candidate != node) {
          TraceRewrite(trace, node, "aggregate_window", TraceOutcome::kApplied,
                       summary_left ? "summary_left" : "summary_right");
          return candidate;
        }
      }
      TraceRewrite(trace, node, "aggregate_window", TraceOutcome::kRejected, "no_matching_summary");
    }
    return MapInputs(
        node, [&](const LogicalNodePtr& input) { return self(input, context.ForInput(*node)); });
  };
  return rewrite(root, {});
}

}  // namespace

LogicalNodePtr PruneForMaterialization(const LogicalNodePtr& producer) {
  const auto outputs = OutputIds(*producer);
  return ResolveSubtreePositions(Prune(producer, Needed(outputs.begin(), outputs.end())));
}

LogicalNodePtr PrepareSharedKeyRestriction(const SharedSubPlan& group, PlannerTrace* trace) {
  if (!group.parallel_restriction) {
    return nullptr;
  }
  const auto& semi = std::get<JoinNode>(*group.parallel_restriction);
  const auto cheaper = CheaperKeyRestriction(semi, trace, group.members);
  if (!cheaper) {
    return nullptr;
  }
  // The original join may need fields that its replacement never reads.
  // Keep the shared probe and its existing consumer demand intact.
  const auto& reduced = std::get<JoinNode>(*cheaper);
  Needed fields;
  for (const auto& key : reduced.keys) {
    Need(fields, key.right);
  }
  const auto build = Prune(reduced.right, std::move(fields));
  return ResolveSubtreePositions(WithInputs(*cheaper, {reduced.left, build}));
}

// These tests read already computed columns and can evaluate every value of their bound types.
bool CanSkipPredicate(const Predicate& p) {
  using enum Predicate::Kind;
  if (p.kind == kFalse || p.kind == kIsNull || p.kind == kIsNotNull || p.kind == kIsTrue) {
    return true;
  }
  if (!p.column) {
    return false;
  }
  if (p.kind == kCompare) {
    return p.column->type == p.constant.type || ComparesDecimalInDouble(*p.column, p.constant);
  }
  if (p.kind == kLike || p.kind == kNotLike) {
    return p.column->type == LogicalType::kVarchar && p.constant.type == LogicalType::kVarchar &&
           std::holds_alternative<std::string>(p.constant.value);
  }
  if (p.kind == kIn || p.kind == kNotIn) {
    return std::ranges::all_of(p.values,
                               [&](const Constant& v) { return v.type == p.column->type; });
  }
  return (p.kind == kCompareColumns || p.kind == kIsDistinct || p.kind == kIsNotDistinct) &&
         p.other && p.column->type == p.other->type;
}

// Wide sums check the accumulator and AVG(DATE) checks the conversion to timestamp. Groups
// removed by a consumer's pushed filter must stay unevaluated regardless of the sharing gate.
bool CanFailOnGroup(const AggregateCall& call) {
  if (!call.arg.has_value() || (call.kind != AggKind::kSum && call.kind != AggKind::kAvg)) {
    return false;
  }
  const LogicalType type = call.arg->type;
  return type == LogicalType::kHugeInt ||
         (type == LogicalType::kDecimal && type.width() > LogicalType::kMaxNarrowDecimalWidth) ||
         (call.kind == AggKind::kAvg && type == LogicalType::kDate);
}

namespace {

bool SafeScalarOperand(const Expr& expr, const LogicalNodePtr& input, bool check_comparisons,
                       ComputeSafety& safety) {
  if (safety.regroups_batches && expr.type == LogicalType::kVarchar) {
    return false;
  }
  if (std::holds_alternative<ColumnExpr>(expr.node) ||
      std::holds_alternative<ConstantExpr>(expr.node)) {
    return true;
  }
  if (const auto* cast = std::get_if<CastExpr>(&expr.node)) {
    return safety.CanWiden(*cast->operand, expr.type, input) &&
           SafeScalarOperand(*cast->operand, input, check_comparisons, safety);
  }
  if (const auto* fn = std::get_if<FunctionExpr>(&expr.node)) {
    return (fn->function == Function::kStrlen || fn->function == Function::kLower ||
            fn->function == Function::kUpper) &&
           SafeScalarOperand(*fn->args.front(), input, check_comparisons, safety);
  }
  if (const auto* op = std::get_if<ArithExpr>(&expr.node);
      op != nullptr && IsInteger(expr.type) &&
      (op->op == ArithOp::kModulo || op->op == ArithOp::kIntegerDivide)) {
    const auto* divisor = std::get_if<ConstantExpr>(&op->right->node);
    const auto* value = divisor == nullptr ? nullptr : std::get_if<Int128>(&divisor->value.value);
    return value != nullptr && *value > 0 && *value <= RangeOf(expr.type).max &&
           IsExactWidening(op->left->type, expr.type) &&
           SafeScalarOperand(*op->left, input, check_comparisons, safety);
  }
  const auto safe = [&](const ExprPtr& operand) {
    return SafeScalarOperand(*operand, input, check_comparisons, safety);
  };
  if (const auto* pred = std::get_if<PredicateExpr>(&expr.node)) {
    return (!check_comparisons || CanSkipPredicate(pred->predicate)) &&
           std::ranges::all_of(pred->operands, safe);
  }
  if (const auto* boolean = std::get_if<BoolExpr>(&expr.node)) {
    return std::ranges::all_of(boolean->args, safe);
  }
  if (const auto* arms = std::get_if<CaseExpr>(&expr.node)) {
    const auto safe_arm = [&](const ExprPtr& arm) {
      return arm == nullptr || (safety.CanWiden(*arm, expr.type, input) &&
                                SafeScalarOperand(*arm, input, check_comparisons, safety));
    };
    return std::ranges::all_of(arms->whens,
                               [&](const ExprPtr& when) {
                                 return when == nullptr ||
                                        SafeScalarOperand(*when, input, check_comparisons, safety);
                               }) &&
           std::ranges::all_of(arms->thens, safe_arm) && safe_arm(arms->otherwise);
  }
  return safety.Arithmetic(expr, input);
}

// Intermediate strings can also exceed the offset limit in a combined batch,
// even if the final expression is fixed-width.
bool CanRegroupCountExpressions(const ComputeNode& compute) {
  ComputeSafety safety;
  safety.use = ComputeSafety::Use::kScalarKey;
  safety.regroups_batches = true;
  return std::ranges::all_of(compute.exprs, [&](const ExprPtr& expr) {
    return SafeScalarOperand(*expr, compute.input, true, safety);
  });
}

}  // namespace

bool CanPrecomputeScalarKey(const Expr& expr, const LogicalNodePtr& input) {
  ComputeSafety safety;
  safety.use = ComputeSafety::Use::kScalarKey;
  return SafeScalarOperand(expr, input, false, safety);
}

bool CanEvaluateScalarDomainArithmetic(const std::set<const Expr*>& operands,
                                       const LogicalNodePtr& source) {
  ComputeSafety safety;
  safety.use = ComputeSafety::Use::kScalarKey;
  safety.use_aggregate_extrema = true;
  return std::ranges::all_of(operands, [&](const Expr* expr) {
    return IsInteger(expr->type) && safety.Arithmetic(*expr, source);
  });
}

namespace {

bool IsDeterministic(Function function) {
  switch (function) {  // no default: a function added later (random(), now()) is decided here
    case Function::kStrlen:
    case Function::kRegexpReplace:
    case Function::kEpochMs:
    case Function::kExtract:
    case Function::kDateTrunc:
    case Function::kSubstring:
    case Function::kRound:
    case Function::kAbs:
    case Function::kUpper:
    case Function::kLower:
    case Function::kConcat:
      return true;
  }
  return false;
}

}  // namespace

// Whether `expr` gives the same value, or the same error, on rows that hold the same values in the
// columns it reads. Every kind is listed, as in shared_sub_plans.cc's ExprKey, so that a new kind
// does not compile until it is decided.
bool IsDeterministic(const ExprPtr& expr) {
  if (expr == nullptr) {
    return true;  // a CASE without ELSE, or THEN NULL
  }
  const auto all = [](const std::vector<ExprPtr>& list) {
    return std::ranges::all_of(list, [](const ExprPtr& e) { return IsDeterministic(e); });
  };
  return std::visit(
      [&](const auto& e) -> bool {
        using T = std::decay_t<decltype(e)>;
        if constexpr (std::is_same_v<T, ColumnExpr> || std::is_same_v<T, ConstantExpr>) {
          return true;
        } else if constexpr (std::is_same_v<T, ArithExpr>) {
          return IsDeterministic(e.left) && IsDeterministic(e.right);
        } else if constexpr (std::is_same_v<T, NegateExpr> || std::is_same_v<T, CastExpr>) {
          return IsDeterministic(e.operand);
        } else if constexpr (std::is_same_v<T, FunctionExpr>) {
          return IsDeterministic(e.function) && all(e.args);
        } else if constexpr (std::is_same_v<T, PredicateExpr>) {
          return all(e.operands);
        } else if constexpr (std::is_same_v<T, BoolExpr>) {
          return all(e.args);
        } else if constexpr (std::is_same_v<T, CaseExpr>) {
          return all(e.whens) && all(e.thens) && IsDeterministic(e.otherwise);
        } else {
          static_assert(false, "an expression kind not known to be deterministic");
        }
      },
      expr->node);
}

ReorderProof CheckJoinExpression(const ExprPtr& expr, const LogicalNodePtr& input,
                                 JoinExpression site, PlannerTrace* trace,
                                 RowEstimates* estimates) {
  const auto verdict = [&](ReorderProof proof, std::string_view reason) {
    if (trace != nullptr && trace->WantsDecision("join_expression")) {
      trace->Decision(
          "rewrite", "join_expression",
          proof == ReorderProof::kTotal ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
          {{"node_id", trace->NodeId(input)}, {"site", std::to_underlying(site)}});
    }
    return proof;
  };
  if (!IsDeterministic(expr)) {
    return verdict(ReorderProof::kVolatile, "volatile_expression");
  }
  ComputeSafety safety;
  safety.use = ComputeSafety::Use::kScalarKey;
  safety.regroups_batches = site == JoinExpression::kRegroupedCompute;
  safety.join_expression = safety.regroups_batches ? JoinExpression::kCompute : site;
  safety.estimates = estimates;
  safety.trace = trace;
  if (!SafeScalarOperand(*expr, input, /*check_comparisons=*/true, safety)) {
    return verdict(ReorderProof::kUnsafe, "may_fail");
  }
  return verdict(ReorderProof::kTotal, "deterministic_and_total");
}

bool CanEvaluateOnUnmatchedRow(const Expr& expr, const LogicalNodePtr& input) {
  ComputeSafety safety;
  safety.use = ComputeSafety::Use::kScalarKey;
  return SafeScalarOperand(expr, input, true, safety);
}

std::optional<std::size_t> FirstUnsafeUnmatchedOperand(std::span<const Expr* const> operands,
                                                       const LogicalNodePtr& input) {
  ComputeSafety safety;
  safety.use = ComputeSafety::Use::kScalarKey;
  for (std::size_t i = 0; i < operands.size(); ++i) {
    if (!SafeScalarOperand(*operands[i], input, /*check_comparisons=*/true, safety)) {
      return i;
    }
  }
  return std::nullopt;
}

bool CanEvaluateUnboundProjection(const Expr& expr, const LogicalNodePtr& input) {
  if (CanPrecomputeScalarKey(expr, input)) {
    return true;
  }
  const auto* cast = std::get_if<CastExpr>(&expr.node);
  if (cast == nullptr || !IsInteger(cast->operand->type) || !IsInteger(expr.type)) {
    return false;
  }
  const auto* column = std::get_if<ColumnExpr>(&cast->operand->node);
  if (column == nullptr) {
    return false;
  }
  ComputeSafety safety;
  safety.use = ComputeSafety::Use::kScalarKey;
  const ColumnRange* range = safety.RangeFor(input, column->id);
  const auto target = RangeOf(expr.type);
  return range != nullptr && range->exact &&
         (range->non_null == 0 ||
          (range->min && *range->min >= target.min && range->max && *range->max <= target.max));
}

bool CanEvaluateBoundedRemainderCast(const Expr& expr, const LogicalNodePtr& input) {
  const auto* cast = std::get_if<CastExpr>(&expr.node);
  if (cast == nullptr || !IsInteger(cast->operand->type) || !IsInteger(expr.type)) {
    return false;
  }
  const auto* op = std::get_if<ArithExpr>(&cast->operand->node);
  if (op == nullptr || op->op != ArithOp::kModulo) {
    return false;
  }
  ComputeSafety safety;
  safety.use = ComputeSafety::Use::kScalarKey;
  return safety.IntegerCastFits(*cast->operand, expr.type, input);
}

GroupFilterContext GroupFilterContext::ForInput(const LogicalNode& parent) const {
  // A sort emits fresh windows and a global aggregate emits a single row after consuming
  // its input. In either case, operators above it cannot observe input batch boundaries.
  if (std::holds_alternative<SortNode>(parent) || std::holds_alternative<AggregateNode>(parent)) {
    return {};
  }
  GroupFilterContext next = *this;
  if (const auto* limit = std::get_if<LimitNode>(&parent)) {
    next.limited_ = limited_ || limit->limit.has_value();
  } else if (const auto* filter = std::get_if<FilterNode>(&parent)) {
    // A filter inspects the full batch, even with a selection mask. Comparing columns can
    // require a value-dependent conversion; rebatching can expose previously rejected rows.
    // Unary tests validate their literal and input type at Open and are total on every value.
    next.preserve_batches_ |= std::ranges::any_of(
        filter->predicates, [](const Predicate& p) { return p.other.has_value(); });
  } else if (limited_ && !std::holds_alternative<ProjectNode>(parent)) {
    // LIMIT may stop before a later qualifying row. An intervening operator could now
    // evaluate that row in an earlier batch and fail; a projection only selects columns.
    next.preserve_batches_ = true;
  }
  return next;
}

std::vector<Predicate> SharedConsumerFilters::ReaderPredicates(const LogicalNodePtr& member,
                                                               PlannerTrace* trace) const {
  std::vector<Predicate> result;
  std::size_t materialized = 0;
  std::vector<const ProjectNode*> projects;
  ComputeSafety safety;
  safety.trace = trace;
  safety.use = ComputeSafety::Use::kSharedProducer;
  const auto record = [&](TraceOutcome outcome, std::string_view reason, std::size_t dropped = 0) {
    if (trace != nullptr && trace->WantsDecision("reader_filter")) {
      trace->Decision("sharing", "reader_filter", outcome, reason,
                      {{"node_id", trace->NodeId(member)},
                       {"projects", projects.size()},
                       {"retained", result.size()},
                       {"materialized", materialized},
                       {"discarded", dropped}});
    }
  };
  // Walk from the shared output towards this reader. Only a restriction reached before a
  // barrier holds for the producer. A node reached through two edges ends the walk as well.
  for (auto at = parents_.find(member.get()); at != parents_.end();
       at = parents_.find(at->second)) {
    const LogicalNode* parent = at->second;
    if (parent == nullptr) {
      record(TraceOutcome::kSkipped, "multiple_parents");
      break;
    }
    if (const auto* filter = std::get_if<FilterNode>(parent)) {
      // Adjacent filters evaluate on the same batch before combining masks. A Project or
      // Compute between them materializes the lower selection, so that restriction stands.
      if (!std::ranges::all_of(filter->predicates, CanSkipPredicate)) {
        const auto dropped = result.size() - materialized;
        result.resize(materialized);
        record(TraceOutcome::kRejected, "unsafe_filter", dropped);
        break;
      }
      const auto ids = OutputIds(*filter->input);
      for (const auto& predicate : filter->predicates) {
        if (!predicate.column ||
            (!HasBoundedDomain(predicate) && predicate.kind != Predicate::Kind::kCompare) ||
            !ReadsSlot(*predicate.column, ids)) {
          record(TraceOutcome::kSkipped, "ineligible_predicate");
          continue;
        }
        std::optional<Predicate> below = predicate;
        for (const auto* project : projects | std::views::reverse) {
          below = ThroughProject(*project, *below, /*check_input_slot=*/true);
          if (!below) {
            break;
          }
        }
        if (below) {
          result.push_back(std::move(*below));
          record(TraceOutcome::kApplied, "mapped");
        } else {
          record(TraceOutcome::kRejected, "unmapped_projection");
        }
      }
    } else if (const auto* project = std::get_if<ProjectNode>(parent)) {
      materialized = result.size();
      projects.push_back(project);
    } else if (const auto* compute = std::get_if<ComputeNode>(parent);
               compute != nullptr && CanSkipCompute(*compute, &safety)) {
      materialized = result.size();
    } else {
      record(TraceOutcome::kSkipped, compute != nullptr ? "unsafe_compute" : "boundary");
      break;
    }
  }
  record(result.empty() ? TraceOutcome::kSkipped : TraceOutcome::kApplied,
         result.empty() ? "unrestricted" : "collected");
  return result;
}

LogicalNodePtr SharedConsumerFilters::PushGroupKey(const LogicalNodePtr& producer,
                                                   const Predicate& predicate,
                                                   PlannerTrace* trace) {
  PushdownState state{.trace = trace};
  state.compute_safety.trace = trace;
  state.compute_safety.use = ComputeSafety::Use::kSharedProducer;
  auto filtered = PushKeyFilter(producer, predicate, state);
  const bool pushed = !state.pushed_group_keys.empty();
  auto result = pushed ? ResolveSubtreePositions(filtered) : producer;
  if (trace != nullptr && trace->WantsDecision("push_group_key")) {
    trace->Decision("sharing", "push_group_key",
                    pushed ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                    pushed ? "below_group" : "no_group_crossed",
                    {{"node_id", trace->NodeId(producer)},
                     {"producer", trace->NodeId(result)},
                     {"slot", predicate.column ? predicate.column->index : -1},
                     {"values", predicate.values.size()},
                     {"group_keys", state.pushed_group_keys.size()}});
  }
  return result;
}

namespace {

constexpr int64_t kMinFactToLookupRows = 32;

// A reader may restrict a group key with an ordinary inner join to a filtered lookup.
// Check the whole lookup path before evaluating a copy ahead of the shared build.
std::optional<int64_t> FilteredLookupRows(const LogicalNodePtr& input) {
  bool filtered = false;
  const LogicalNode* node = input.get();
  while (const auto* filter = std::get_if<FilterNode>(node)) {
    if (!std::ranges::all_of(filter->predicates, CanSkipPredicate)) {
      return std::nullopt;
    }
    filtered |= !filter->predicates.empty();
    node = filter->input.get();
  }
  const auto* scan = std::get_if<ScanNode>(node);
  return filtered && scan != nullptr && scan->table != nullptr ? scan->table->exact_row_count()
                                                               : std::nullopt;
}

// Follow the chosen key through a shared aggregate into its fact scan. A membership test
// may remove whole groups, so stop at checked expressions, aggregates or joins.
LogicalNodePtr FilterSharedFact(const LogicalNodePtr& node, BoundColumn key,
                                const LogicalNodePtr& lookup, const BoundColumn& lookup_key,
                                int64_t lookup_rows, ComputeSafety& safety, PlannerTrace* trace,
                                bool grouped = false) {
  const auto decide = [&](const LogicalNodePtr& result, std::string_view reason,
                          int64_t fact_rows = -1) {
    if (trace != nullptr && trace->WantsDecision("fact_filter")) {
      trace->Decision("sharing", "fact_filter",
                      result == node ? TraceOutcome::kRejected : TraceOutcome::kApplied, reason,
                      {{"node_id", trace->NodeId(node)},
                       {"result", trace->NodeId(result)},
                       {"lookup", trace->NodeId(lookup)},
                       {"grouped", grouped},
                       {"lookup_rows", lookup_rows},
                       {"fact_rows", fact_rows},
                       {"min_ratio", kMinFactToLookupRows},
                       {"max_lookup_rows", fact_rows < 0 ? -1 : fact_rows / kMinFactToLookupRows}});
    }
    return result;
  };
  if (node == nullptr) {
    return decide(node, "missing_input");
  }
  LogicalNodePtr input;
  if (const auto* project = std::get_if<ProjectNode>(node.get())) {
    const auto below = ThroughProject(*project, Predicate{.column = key}, true);
    if (!below || !below->column) {
      return decide(node, "unmapped_projection");
    }
    key = *below->column;
    input = project->input;
  } else if (const auto* group = std::get_if<GroupAggregateNode>(node.get());
             group != nullptr && !grouped) {
    const auto at = std::ranges::find(group->key_ids, key.id);
    if (at == group->key_ids.end()) {
      return decide(node, "not_group_key");
    }
    if (std::ranges::any_of(group->aggregates, CanFailOnGroup)) {
      return decide(node, "checked_aggregate");
    }
    key = group->keys[Narrow<std::size_t>(at - group->key_ids.begin())];
    input = group->input;
    grouped = true;
  } else if (const auto* filter = std::get_if<FilterNode>(node.get()); filter != nullptr) {
    if (!std::ranges::all_of(filter->predicates, CanSkipPredicate)) {
      return decide(node, "unsafe_filter");
    }
    input = filter->input;
  } else if (const auto* compute = std::get_if<ComputeNode>(node.get()); compute != nullptr) {
    if (!CanSkipCompute(*compute, &safety)) {
      return decide(node, "unsafe_compute");
    }
    input = compute->input;
  } else if (const auto* join = std::get_if<JoinNode>(node.get()); join != nullptr && grouped &&
                                                                   join->kind == JoinKind::kInner &&
                                                                   IsOrdinaryEquijoin(*join)) {
    // Keep the fact scan on the probe pipeline and leave the existing lookup build intact.
    const bool left = join->build == BuildSide::kRight;
    const auto& probe = left ? join->left : join->right;
    const auto& build = left ? join->right : join->left;
    if (probe == nullptr || build == nullptr || !KnownGroupEqualities(build, &safety).safe) {
      return decide(node, "unsafe_join_build");
    }
    const auto rewritten =
        FilterSharedFact(probe, key, lookup, lookup_key, lookup_rows, safety, trace, grouped);
    return rewritten == probe ? node
                              : WithInputs(*node, left ? std::vector{rewritten, build}
                                                       : std::vector{build, rewritten});
  } else if (const auto* scan = std::get_if<ScanNode>(node.get());
             scan != nullptr && grouped && scan->table != nullptr &&
             std::ranges::contains(scan->ids, key.id)) {
    // Price the additional lookup work against the raw fact scan. The lookup bound includes
    // rows its own filters discard, and the fact scan must be large enough to repay a probe.
    const auto rows = scan->table->exact_row_count();
    if (!rows || *rows <= 0) {
      return decide(node, "missing_fact_rows", rows.value_or(-1));
    }
    if (lookup_rows > *rows / kMinFactToLookupRows) {
      return decide(node, "lookup_too_large", *rows);
    }
    return decide(Make(JoinNode{.kind = JoinKind::kSemi,
                                .left = node,
                                .right = lookup,
                                .keys = {{.left = key, .right = lookup_key}},
                                .shared_group_prefilter = true}),
                  "semi_join", *rows);
  }
  if (input == nullptr) {
    return decide(node, grouped ? "unsupported_input" : "missing_group");
  }
  auto rewritten =
      FilterSharedFact(input, key, lookup, lookup_key, lookup_rows, safety, trace, grouped);
  return rewritten == input ? node : WithInputs(*node, {std::move(rewritten)});
}

struct PeriodReader {
  const LogicalNode* aggregate = nullptr;
  const GroupAggregateNode* partial = nullptr;
  LogicalNodePtr lookup;
  std::vector<BoundColumn> lookup_columns;
  // Each final grouping key is either a partial grouping key or a lookup column.
  std::vector<int> partial_slots;
  std::vector<std::optional<Constant>> equalities;
  int date_slot = -1;
  int64_t lookup_rows = 0;
};

struct PeriodOrigin {
  const LogicalNode* node;
  BoundColumn column;
};

std::optional<PeriodOrigin> PeriodColumn(const LogicalNode* node, const std::vector<ColumnId>& ids,
                                         BoundColumn key) {
  const auto slot = std::ranges::find(ids, key.id);
  if (key.id == kNoColumnId || slot == ids.end()) {
    return std::nullopt;
  }
  key.index = Narrow<int>(slot - ids.begin());
  // A projection may rename or reorder a grouping key, but it must still read that key.
  while (const auto* project = std::get_if<ProjectNode>(node)) {
    const auto below = ThroughProject(*project, Predicate{.column = key}, true);
    if (!below || !below->column) {
      return std::nullopt;
    }
    key = *below->column;
    node = project->input.get();
  }
  return PeriodOrigin{.node = node, .column = std::move(key)};
}

std::optional<PeriodReader> ReadPeriod(const LogicalNode* reader, const LogicalNode* parent,
                                       const LogicalNode* outer, const auto& reject) {
  const auto* joined = std::get_if<JoinNode>(parent);
  const auto* final = std::get_if<GroupAggregateNode>(outer);
  if (joined == nullptr || joined->kind != JoinKind::kInner || joined->keys.size() != 1 ||
      !IsOrdinaryEquijoin(*joined)) {
    return reject("requires_inner_equality");
  }
  if (final == nullptr || final->aggregates.size() != 1 ||
      final->keys.size() != final->key_ids.size()) {
    return reject("invalid_regroup");
  }
  const bool left = joined->left.get() == reader;
  if (!left && joined->right.get() != reader) {
    return reject("missing_reader");
  }
  const auto& other = left ? joined->right : joined->left;
  const auto rows = FilteredLookupRows(other);
  const auto& equality = joined->keys.front();
  const auto& date = left ? equality.left : equality.right;
  const auto& lookup_key = left ? equality.right : equality.left;
  const auto ids = OutputIds(*reader);
  if (!rows || *rows < 0) {
    return reject("unproved_filtered_lookup");
  }
  if (!ReadsSlot(date, ids) || date.type != lookup_key.type ||
      ((!IsInteger(date.type) || date.type == LogicalType::kHugeInt) &&
       date.type != LogicalType::kDate)) {
    return reject("invalid_date_key");
  }
  const auto partial_date = PeriodColumn(reader, ids, date);
  if (!partial_date) {
    return reject("date_projection");
  }
  const auto* partial = std::get_if<GroupAggregateNode>(partial_date->node);
  if (partial == nullptr || partial->aggregates.size() != 1 ||
      !std::cmp_less(partial_date->column.index, partial->keys.size())) {
    return reject("invalid_partial_group");
  }
  const auto& subtotal = partial->aggregates.front();
  const auto& sum = final->aggregates.front();
  const auto sum_argument = sum.arg ? PeriodColumn(reader, ids, *sum.arg) : std::nullopt;
  // A build-side uniqueness guard bounds both plans by the fact row count. With narrow
  // inputs this makes every subtotal and every merge order safe within the exact SUM range.
  if (subtotal.kind != AggKind::kSum || !subtotal.arg || CanFailOnGroup(subtotal) ||
      (!IsInteger(subtotal.arg->type) && subtotal.arg->type != LogicalType::kDecimal)) {
    return reject("unsafe_subtotal");
  }
  if (sum.kind != AggKind::kSum || !sum_argument || sum_argument->column.id != subtotal.id ||
      sum_argument->column.type != subtotal.type || sum.type != subtotal.type) {
    return reject("incompatible_sum");
  }
  const auto lookup_ids = OutputIds(*other);
  if (!ReadsSlot(lookup_key, lookup_ids)) {
    return reject("invalid_lookup_slot");
  }
  const auto constraints = KnownGroupEqualities(other).values;
  PeriodReader out{.aggregate = outer,
                   .partial = partial,
                   .lookup = other,
                   .lookup_columns = {lookup_key},
                   .date_slot = partial_date->column.index,
                   .lookup_rows = *rows};
  for (const BoundColumn& key : final->keys) {
    if (key.type == LogicalType::kDouble || key.id == date.id || key.id == lookup_key.id) {
      return reject("unsafe_group_key");
    }
    const auto partial_key = PeriodColumn(reader, ids, key);
    if (partial_key && std::ranges::contains(partial->key_ids, partial_key->column.id)) {
      out.partial_slots.push_back(partial_key->column.index);
      out.equalities.emplace_back();
      continue;
    }
    const auto slot = std::ranges::find(lookup_ids, key.id);
    if (slot == lookup_ids.end()) {
      return reject("unknown_group_key");
    }
    auto column = key;
    column.index = Narrow<int>(slot - lookup_ids.begin());
    out.lookup_columns.push_back(std::move(column));
    out.partial_slots.push_back(-1);
    const auto match = std::ranges::find_if(constraints, [&](const Predicate& predicate) {
      return predicate.column && predicate.column->id == key.id &&
             predicate.constant.type == key.type;
    });
    out.equalities.push_back(match == constraints.end() ? std::nullopt
                                                        : std::optional(match->constant));
  }
  return out;
}

// Only share disjoint slices. Each lookup row is retained with its original multiplicity.
std::optional<std::size_t> PeriodPartition(const std::vector<PeriodReader>& readers,
                                           PlannerTrace* trace) {
  for (std::size_t k = 0; k < readers.front().equalities.size(); ++k) {
    std::set<Int128> values;
    if (std::ranges::all_of(readers, [&](const PeriodReader& reader) {
          const auto& value = reader.equalities[k];
          if (value && values.insert(std::get<Int128>(value->value)).second) {
            return true;
          }
          if (trace != nullptr && trace->WantsDecision("compact_periods") &&
              reader.partial_slots[k] < 0) {
            trace->Decision("sharing", "compact_periods", TraceOutcome::kSkipped,
                            value ? "periods_overlap" : "missing_period_equality",
                            {{"node_id", trace->NodeId(reader.lookup)},
                             {"key", k},
                             {"distinct_periods", values.size()}});
          }
          return false;
        })) {
      return k;
    }
  }
  return std::nullopt;
}

bool RoutedPeriodType(LogicalType type) {
  return type == LogicalType::kInteger || type == LogicalType::kBigInt;
}

// A single period identifies the other lookup keys when all slices constrain those keys to the
// same literals. Restore the literals once at group output instead of carrying them per fact row.
std::optional<std::vector<std::optional<Constant>>> CommonPeriodKeys(
    const std::vector<PeriodReader>& readers, std::size_t partition, PlannerTrace* trace) {
  const auto& first = readers.front();
  std::vector<std::optional<Constant>> constants(first.partial_slots.size());
  for (std::size_t k = 0; k < constants.size(); ++k) {
    if (first.partial_slots[k] >= 0 || k == partition) {
      continue;
    }
    const auto& common = first.equalities[k];
    for (const auto& reader : readers) {
      const auto& value = reader.equalities[k];
      if (!common || !value || value->type != common->type || value->value != common->value) {
        if (trace != nullptr && trace->WantsDecision("compact_periods")) {
          trace->Decision(
              "sharing", "compact_periods", TraceOutcome::kSkipped,
              value ? "different_fixed_key" : "missing_fixed_key",
              {{"node_id", trace->NodeId(reader.lookup)}, {"key", k}, {"period_key", partition}});
        }
        return std::nullopt;
      }
    }
    constants[k] = common;
  }
  return constants;
}

// Keep the fact scan on the probe side so both lookup builds are checked for uniqueness before
// grouping. Keep the original address join above the date lookup.
LogicalNodePtr JoinPeriodLookup(const GroupAggregateNode& partial, const BoundColumn& date,
                                const LogicalNodePtr& lookup, const BoundColumn& lookup_key,
                                int64_t lookup_rows, bool route, PlannerTrace* trace) {
  const auto* address = std::get_if<JoinNode>(partial.input.get());
  const auto& input = address == nullptr ? partial.input : address->left;
  const auto decide = [&](LogicalNodePtr result, std::string_view reason, int64_t rows = -1) {
    if (trace != nullptr && trace->WantsDecision("period_lookup")) {
      trace->Decision("sharing", "period_lookup",
                      result ? TraceOutcome::kApplied : TraceOutcome::kRejected, reason,
                      {{"node_id", trace->NodeId(partial.input)},
                       {"lookup_id", trace->NodeId(lookup)},
                       {"result_id", trace->NodeId(result)},
                       {"address_join", address != nullptr},
                       {"fact_rows", rows},
                       {"lookup_rows", lookup_rows},
                       {"min_ratio", kMinFactToLookupRows},
                       {"route", route}});
    }
    return result;
  };
  const auto* fact = std::get_if<ScanNode>(input.get());
  if (fact == nullptr || fact->table == nullptr) {
    return decide(nullptr, "missing_fact_scan");
  }
  if (!std::ranges::contains(fact->ids, date.id)) {
    return decide(nullptr, "date_not_in_fact");
  }
  if (address != nullptr &&
      (address->kind != JoinKind::kInner || address->build != BuildSide::kRight ||
       !IsOrdinaryEquijoin(*address) || address->right == nullptr ||
       !std::holds_alternative<ScanNode>(*address->right))) {
    return decide(nullptr, "incompatible_address_join");
  }
  const int64_t fact_rows = fact->table->exact_row_count().value_or(-1);
  if (fact_rows <= 0) {
    return decide(nullptr, "unknown_or_empty_fact", fact_rows);
  }
  if (lookup_rows > fact_rows / kMinFactToLookupRows) {
    return decide(nullptr, "lookup_too_large", fact_rows);
  }
  auto joined = Make(JoinNode{.kind = JoinKind::kInner,
                              .left = input,
                              .right = lookup,
                              .keys = {{.left = date, .right = lookup_key}},
                              .shared_group_prefilter = true,
                              .routes_periods = route});
  if (address == nullptr) {
    return decide(std::move(joined), "join_before_grouping", fact_rows);
  }
  auto above = *address;
  above.left = std::move(joined);
  above.needed_above.clear();  // The new grouping reads columns from the period lookup.
  return decide(Make(std::move(above)), "join_below_address", fact_rows);
}

}  // namespace

std::optional<SharedSubPlan> SharedConsumerFilters::CompactPeriods(const SharedSubPlan& group,
                                                                   PlannerTrace* trace) const {
  const bool explain = trace != nullptr && trace->WantsDecision("compact_periods");
  const auto reject = [&](std::string_view reason, std::size_t reader) {
    if (explain) {
      const auto& node = reader < group.members.size() ? group.members[reader] : root_;
      trace->Decision("sharing", "compact_periods", TraceOutcome::kRejected, reason,
                      {{"node_id", trace->NodeId(node)},
                       {"reader", reader},
                       {"readers", group.members.size()},
                       {"widest", group.widest}});
    }
    return std::nullopt;
  };
  if (group.combined_producer || group.members.size() < 2 ||
      group.members.size() != group.columns.size() || group.widest >= group.members.size()) {
    return reject(group.combined_producer ? "already_combined" : "invalid_group", group.widest);
  }
  const auto parent_of = [&](const LogicalNode* node) -> const LogicalNode* {
    const auto at = parents_.find(node);
    return at == parents_.end() ? nullptr : at->second;
  };
  std::vector<PeriodReader> readers;
  int64_t lookup_rows = 0;
  for (const auto& member : group.members) {
    const LogicalNode* input = member.get();
    const auto* join = parent_of(input);
    while (std::get_if<ProjectNode>(join) != nullptr) {
      input = join;
      join = parent_of(input);
    }
    auto reader = ReadPeriod(input, join, parent_of(join), [&](std::string_view reason) {
      return reject(reason, readers.size());
    });
    if (!reader) {
      return std::nullopt;
    }
    if (reader->lookup_rows > std::numeric_limits<int64_t>::max() - lookup_rows) {
      return reject("lookup_rows_overflow", readers.size());
    }
    lookup_rows += reader->lookup_rows;
    readers.push_back(std::move(*reader));
  }
  const auto& widest = readers[group.widest];
  const auto& partial = *widest.partial;
  const auto& final = std::get<GroupAggregateNode>(*widest.aggregate);
  const auto date_slot = TryNarrow<std::size_t>(widest.date_slot);
  if (!date_slot || *date_slot >= partial.keys.size()) {
    return reject("invalid_date_slot", group.widest);
  }
  for (std::size_t i = 0; i < readers.size(); ++i) {
    const auto& reader = readers[i];
    const auto& outer = std::get<GroupAggregateNode>(*reader.aggregate);
    if (reader.date_slot != widest.date_slot || reader.partial_slots != widest.partial_slots) {
      return reject("different_group_slots", i);
    }
    if (outer.aggregates.front().type != final.aggregates.front().type ||
        !std::ranges::equal(outer.keys, final.keys, {}, &BoundColumn::type, &BoundColumn::type)) {
      return reject("different_group_types", i);
    }
    if (!std::ranges::equal(reader.lookup_columns, widest.lookup_columns, {}, &BoundColumn::type,
                            &BoundColumn::type)) {
      return reject("different_lookup_types", i);
    }
  }
  const auto partition = PeriodPartition(readers, trace);
  if (!partition) {
    return reject("no_disjoint_period", group.widest);
  }
  const bool routable = RoutedPeriodType(partial.keys[*date_slot].type) &&
                        RoutedPeriodType(final.keys[*partition].type);
  if (!routable && explain) {
    trace->Decision(
        "sharing", "compact_periods", TraceOutcome::kSkipped, "unsupported_route_type",
        {{"node_id", trace->NodeId(group.members[group.widest])}, {"period_key", *partition}});
  }
  const auto constants = routable ? CommonPeriodKeys(readers, *partition, trace) : std::nullopt;
  const bool route = constants.has_value();
  const auto period_column = Narrow<std::size_t>(std::ranges::count(
                                 std::span(widest.partial_slots).first(*partition), -1)) +
                             1;
  UnionAllNode lookup;
  // The lookup scans are distinct occurrences taken from the original tree. The producer
  // uses all of them and replaces their enclosing aggregates as a unit.
  const auto last = std::to_underlying(MaxColumnId(*root_));
  const std::size_t lookup_width = route ? 2 : widest.lookup_columns.size();
  if (lookup_width > std::numeric_limits<std::uint32_t>::max() - last) {
    return reject("column_ids_exhausted", group.widest);
  }
  for (std::size_t k = 0; k < lookup_width; ++k) {
    lookup.ids.push_back(ColumnId{last + Narrow<std::uint32_t>(k + 1)});
  }
  for (const auto& reader : readers) {
    lookup.inputs.push_back(reader.lookup);
    if (route) {
      lookup.columns.push_back(
          {reader.lookup_columns.front(), reader.lookup_columns[period_column]});
    } else {
      lookup.columns.push_back(reader.lookup_columns);
    }
  }
  auto lookup_key = widest.lookup_columns.front();
  lookup_key.id = lookup.ids.front();
  lookup_key.index = 0;
  auto combined = final;
  const auto lookup_ids = lookup.ids;
  combined.input = JoinPeriodLookup(partial, partial.keys[*date_slot], Make(std::move(lookup)),
                                    lookup_key, lookup_rows, route, trace);
  if (combined.input == nullptr) {
    return reject("lookup_not_eligible", group.widest);
  }
  combined.aggregates.front().arg = partial.aggregates.front().arg;
  combined.keys.clear();
  combined.key_ids.clear();
  ProjectNode restore;
  std::size_t lookup_slot = 1;
  for (std::size_t k = 0; k < final.keys.size(); ++k) {
    const auto slot = widest.partial_slots[k];
    auto key = final.keys[k];
    auto output = key;
    output.id = final.key_ids[k];
    restore.ids.push_back(output.id);
    const auto constant = constants ? (*constants)[k] : std::nullopt;
    restore.constants.push_back(constant);
    if (constant) {
      restore.columns.push_back(BoundColumn{.index = -1});
      continue;
    }
    restore.columns.push_back(std::move(output));
    if (slot < 0) {
      key.id = lookup_ids[lookup_slot++];
    } else if (std::cmp_less(slot, partial.keys.size()) && slot != widest.date_slot) {
      key = partial.keys[Narrow<std::size_t>(slot)];
    } else {
      return reject("unmapped_partial_key", group.widest);
    }
    combined.keys.push_back(std::move(key));
    combined.key_ids.push_back(final.key_ids[k]);
  }
  auto producer = Make(std::move(combined));
  if (std::ranges::any_of(restore.constants,
                          [](const auto& constant) { return constant.has_value(); })) {
    const auto& sum = final.aggregates.front();
    restore.ids.push_back(sum.id);
    restore.columns.push_back(BoundColumn{.id = sum.id, .type = sum.type});
    restore.constants.emplace_back();
    restore.input = std::move(producer);
    producer = Make(std::move(restore));
  }
  SharedSubPlan result{.widest = group.widest,
                       .combined_producer = ResolveSubtreePositions(producer),
                       .require_unique_join_build = true};
  std::vector<int> columns;
  for (std::size_t k = 0; k <= final.keys.size(); ++k) {
    columns.push_back(Narrow<int>(k));
  }
  for (const auto& reader : readers) {
    const auto& outer = std::get<GroupAggregateNode>(*reader.aggregate);
    const auto& literal = reader.equalities[*partition];
    if (!literal) {
      return reject("missing_reader_predicate", result.members.size());
    }
    BoundColumn key = outer.keys[*partition];
    key.id = outer.key_ids[*partition];
    key.index = Narrow<int>(*partition);
    result.members.emplace_back(root_, reader.aggregate);
    result.columns.push_back(columns);
    result.reader_predicates.push_back({.kind = Predicate::Kind::kCompare,
                                        .column = std::move(key),
                                        .op = CompareOp::kEq,
                                        .constant = *literal});
  }
  if (explain) {
    trace->Decision("sharing", "compact_periods", TraceOutcome::kApplied,
                    route ? "route_period" : "carry_lookup_keys",
                    {{"node_id", trace->NodeId(group.members[group.widest])},
                     {"producer_id", trace->NodeId(result.combined_producer)},
                     {"readers", result.members.size()},
                     {"widest", group.widest},
                     {"period_key", *partition},
                     {"date_slot", widest.date_slot},
                     {"lookup_rows", lookup_rows},
                     {"lookup_width", lookup_width},
                     {"fixed_keys", widest.lookup_columns.size() - lookup_width},
                     {"reader_predicates", result.reader_predicates.size()}});
  }
  return result;
}

LogicalNodePtr SharedConsumerFilters::JoinKeyProducer(const SharedSubPlan& group,
                                                      const LogicalNodePtr& producer,
                                                      PlannerTrace* trace,
                                                      const JoinNode* reduced) const {
  SetOperationNode lookup;
  ColumnId last_id = kNoColumnId;
  const auto ids = OutputIds(*producer);
  std::optional<BoundColumn> producer_key;
  int64_t lookup_rows = 0;
  const auto record = [&](TraceOutcome outcome, std::string_view reason, std::size_t reader,
                          const LogicalNodePtr& result = {}) {
    if (trace != nullptr && trace->WantsDecision("lookup_keys")) {
      trace->Decision(
          "sharing", "lookup_keys", outcome, reason,
          {{"node_id", trace->NodeId(producer)},
           {"members", group.members.size()},
           {"reader", reader < group.members.size() ? trace->NodeId(group.members[reader]) : 0},
           {"lookup_rows", lookup_rows},
           {"slot", producer_key ? producer_key->index : -1},
           {"result", trace->NodeId(result)}});
    }
  };
  // The original membership build contained a copy of the outer reader.
  // Once replaced it contributes neither keys nor cost to the union.
  const auto discarded = [&](const LogicalNode* reader) {
    if (reduced == nullptr || !group.parallel_restriction) {
      return false;
    }
    for (auto at = parents_.find(reader); at != parents_.end() && at->second != nullptr;
         at = parents_.find(at->second)) {
      if (at->second == group.parallel_restriction.get()) {
        return at->first == std::get<JoinNode>(*at->second).right.get();
      }
    }
    return false;
  };
  for (std::size_t i = 0; i < group.members.size(); ++i) {
    const LogicalNode* reader = group.members[i].get();
    if (discarded(reader)) {
      record(TraceOutcome::kSkipped, "replaced_membership_build", i);
      continue;
    }
    std::vector<const ProjectNode*> projects;
    auto at = parents_.find(reader);
    while (at != parents_.end()) {
      const auto* project = std::get_if<ProjectNode>(at->second);
      if (project == nullptr) {
        break;
      }
      projects.push_back(project);
      reader = at->second;
      at = parents_.find(reader);
    }
    // The guarded semi probe now reads a filtered lookup, just like the inner
    // readers. Include its own key domain, which can use a different field.
    const auto* parent = at == parents_.end() ? nullptr : at->second;
    const bool membership = reduced != nullptr && parent == group.parallel_restriction.get() &&
                            reader == reduced->left.get();
    const auto* join = membership ? reduced : std::get_if<JoinNode>(parent);
    if (join == nullptr || (!membership && join->kind != JoinKind::kInner) ||
        join->keys.size() != 1 || !IsOrdinaryEquijoin(*join)) {
      record(TraceOutcome::kRejected, "requires_inner_equality", i);
      return producer;
    }
    const bool left = join->left.get() == reader;
    if (!left && join->right.get() != reader) {
      record(TraceOutcome::kRejected, "missing_reader", i);
      return producer;
    }
    const auto& source = left ? join->right : join->left;
    const auto& join_key = join->keys.front();
    const auto& source_key = left ? join_key.right : join_key.left;
    std::optional<Predicate> mapped = Predicate{.column = left ? join_key.left : join_key.right};
    for (const auto* project : projects | std::views::reverse) {
      mapped = ThroughProject(*project, *mapped, true);
      if (!mapped) {
        record(TraceOutcome::kRejected, "unmapped_projection", i);
        return producer;
      }
    }
    if (!mapped || !mapped->column) {
      record(TraceOutcome::kRejected, "missing_key", i);
      return producer;
    }
    const auto& key = *mapped->column;
    const auto rows = FilteredLookupRows(source);
    if (!rows || *rows < 0) {
      record(TraceOutcome::kRejected, "requires_filtered_lookup", i);
      return producer;
    }
    if (*rows > std::numeric_limits<int64_t>::max() - lookup_rows) {
      record(TraceOutcome::kRejected, "row_count_overflow", i);
      return producer;
    }
    if (key.type != source_key.type ||
        ((!IsInteger(key.type) || key.type == LogicalType::kHugeInt) &&
         key.type != LogicalType::kDate)) {
      record(TraceOutcome::kRejected, "key_type", i);
      return producer;
    }
    if (!ReadsSlot(key, OutputIds(*group.members[i]))) {
      record(TraceOutcome::kRejected, "reader_slot", i);
      return producer;
    }
    const auto source_ids = OutputIds(*source);
    if (!ReadsSlot(source_key, source_ids)) {
      record(TraceOutcome::kRejected, "lookup_slot", i);
      return producer;
    }
    const int pos = group.columns[i][Narrow<std::size_t>(key.index)];
    if (producer_key && (producer_key->index != pos || producer_key->type != key.type)) {
      record(TraceOutcome::kRejected, "different_keys", i);
      return producer;
    }
    producer_key = key;
    producer_key->index = pos;
    producer_key->id = ids[Narrow<std::size_t>(pos)];
    lookup_rows += *rows;
    if (lookup.inputs.empty()) {
      last_id = MaxColumnId(*producer);
    }
    // A filtered scan defines only its output ids. Save one for the union.
    if (source_ids.size() >=
        std::numeric_limits<std::uint32_t>::max() - std::to_underlying(last_id)) {
      record(TraceOutcome::kRejected, "column_id_limit", i);
      return producer;
    }
    auto copy = CloneWithFreshIds(source, last_id);
    auto column = source_key;
    column.id = OutputIds(*copy)[Narrow<std::size_t>(column.index)];
    lookup.formula.push_back({.kind = SetTermKind::kInput, .input = lookup.inputs.size()});
    lookup.inputs.push_back(std::move(copy));
    lookup.columns.push_back({std::move(column)});
    record(TraceOutcome::kApplied, "mapped", i);
  }
  if (!producer_key || lookup.inputs.size() < 2) {
    record(TraceOutcome::kRejected, "too_few_readers", group.members.size());
    return producer;
  }
  // UNION DISTINCT bounds the lookup to one row per key even with overlap or duplicates.
  // The readers keep their original joins, which still decide per-period multiplicities.
  lookup.formula.push_back({.kind = SetTermKind::kUnion, .operands = lookup.inputs.size()});
  BoundColumn lookup_key = *producer_key;
  lookup_key.index = 0;
  lookup_key.id = ColumnId{std::to_underlying(last_id) + 1};
  lookup.ids = {lookup_key.id};
  ComputeSafety safety;
  safety.trace = trace;
  safety.use = ComputeSafety::Use::kSharedProducer;
  const auto filtered = FilterSharedFact(producer, *producer_key, Make(std::move(lookup)),
                                         lookup_key, lookup_rows, safety, trace);
  if (filtered == producer) {
    record(TraceOutcome::kRejected, "fact_unchanged", group.members.size(), producer);
    return producer;
  }
  auto result = ResolveSubtreePositions(filtered);
  record(TraceOutcome::kApplied, "union_distinct", group.members.size(), result);
  return result;
}

LogicalPlan RetryWithoutLookupPrefix(const LogicalPlan& optimized, const LogicalPlan& saved) {
  if (!optimized.root || !saved.root) {
    return {};
  }
  // The marked lookup starts as a scan. Only PrecomputeLookupPrefix puts a Compute on it.
  const auto* chosen = ResidualLookupGroup(*optimized.root, BuildSide::kRight);
  if (chosen == nullptr ||
      !std::holds_alternative<ComputeNode>(*std::get<JoinNode>(*chosen->input).right)) {
    return {};
  }
  const auto* original = ResidualLookupGroup(*saved.root, BuildSide::kLeft);
  if (original == nullptr ||
      !std::holds_alternative<ScanNode>(*std::get<JoinNode>(*original->input).right)) {
    return {};
  }
  // The saved tree already has the full residual and its input columns. Build side alone
  // changes no positions, so copy only the path from the result to this join.
  const auto restore = [&](this const auto& self, const LogicalNodePtr& node) -> LogicalNodePtr {
    if (node == original->input) {
      auto join = std::get<JoinNode>(*node);
      join.build = BuildSide::kRight;
      return Make(std::move(join));
    }
    return MapInputs(node, self);
  };
  return {.root = restore(saved.root), .output = saved.output};
}

arrow::Result<LogicalPlan> Optimize(const LogicalPlan& plan, const BindOptions& options,
                                    LogicalPlan* memory_fallback) {
  RowEstimates estimates(options.trace);
  return OptimizeBoundPlan(plan, options, memory_fallback, estimates);
}

arrow::Result<LogicalPlan> OptimizeBoundPlan(const LogicalPlan& plan, const BindOptions& options,
                                             LogicalPlan* memory_fallback,
                                             RowEstimates& join_estimates, SliceOrder slice) {
  if (options.join_search_details != nullptr) {
    *options.join_search_details = {};
  }
  if (options.join_search_stats != nullptr) {
    *options.join_search_stats = {};
  }
  if (memory_fallback != nullptr) {
    *memory_fallback = {};
  }
  if (plan.root == nullptr) {
    return plan;
  }
  auto* trace = options.trace;
  const auto begin = [trace](int step, const LogicalNodePtr& input) {
    if (trace != nullptr) {
      trace->BeginStep(step, input);
    }
  };
  const auto check = [trace, memory_fallback] {
    if (trace != nullptr && trace->stopped()) {
      if (memory_fallback != nullptr) {
        *memory_fallback = {};
      }
      return arrow::Status::Cancelled("planning stopped");
    }
    return arrow::Status::OK();
  };
  const auto end = [trace, &check](const LogicalNodePtr& result, std::string_view reason = {},
                                   std::optional<TraceOutcome> outcome = {}) {
    if (trace != nullptr) {
      trace->EndStep(result, reason, outcome);
    }
    return check();
  };
  const auto skip = [trace, &check](int step, const LogicalNodePtr& input,
                                    std::string_view reason) {
    if (trace != nullptr) {
      trace->Skip(step, input, reason);
    }
    return check();
  };
  const auto resolve = [&](const LogicalNodePtr& input) -> arrow::Result<LogicalPlan> {
    begin(29, input);
    auto result = ResolvePositions({.root = input, .output = plan.output});
    ARROW_RETURN_NOT_OK(end(result.root));
    return result;
  };
  begin(1, plan.root);
  ARROW_RETURN_NOT_OK(check());
  auto unnested = Unnest(plan.root, options.build_side_ratio, nullptr, trace);
  if (!unnested.ok()) {
    ARROW_RETURN_NOT_OK(end(plan.root, "unnesting_refusal", TraceOutcome::kFailed));
    return unnested.status();
  }
  LogicalNodePtr root = *std::move(unnested);
  const bool decorrelated = root != plan.root;
  ARROW_RETURN_NOT_OK(end(root));
  begin(2, root);
  root = ReassociateLeftJoins(root, join_estimates, options.build_side_ratio, trace);
  ARROW_RETURN_NOT_OK(end(root));
  begin(3, root);
  root = SimplifyFilteredLeftJoins(root, join_estimates, options.build_side_ratio, trace);
  // WHERE conditions into the branches of the unions they sit on, and the branches they rule out
  // pruned (ADR 0036's X7a); before ExchangeAggregates, whose gate reads the unions' estimates.
  ARROW_RETURN_NOT_OK(end(root));
  begin(4, root);
  root = FilterIntoUnionBranches(root, nullptr, trace);
  ARROW_RETURN_NOT_OK(end(root));
  begin(5, root);
  if (options.knobs == nullptr) {
    root = CountStarToRowCount(root, trace, {});
  } else {
    auto bindings = ResolveKnobs(root, KnobId::kMetadataCount, *options.knobs, 0);
    if (!bindings.ok()) {
      ARROW_RETURN_NOT_OK(end(root, "duplicate_setting", TraceOutcome::kFailed));
      return bindings.status();
    }
    root = CountStarToRowCount(
        root, trace,
        {.context = options.knobs, .global = bindings->global, .targets = &bindings->root});
  }
  ARROW_RETURN_NOT_OK(end(root));
  begin(6, root);
  root = DependentKeys(root, /*limited=*/false, trace);
  ARROW_RETURN_NOT_OK(end(root));
  begin(7, root);
  root = LimitBelowProject(root, trace);
  ARROW_RETURN_NOT_OK(end(root));
  begin(8, root);
  // DPccp and greedy keep the original G2b placement before normalization.
  // DPhyp must see the whole join region before a partial fixes its order.
  // A sliced statement can arrive with the final binder order (ADR 0044,
  // J12). Check the components that survived unnesting. With no multi-way
  // choice, retain delayed placement and the memory retry where safe.
  const auto replan_for_placement = [&](const LogicalNodePtr& input) -> arrow::Status {
    ARROW_RETURN_NOT_OK(end(input, "aggregate_placement", TraceOutcome::kRejected));
    if (auto* stats = options.join_search_stats) {
      stats->unproved_order = true;
    }
    if (auto* details = options.join_search_details) {
      details->fallback_stage = "placement";
      details->fallback_reason = JoinSearchReason::kAggregatePlacement;
    }
    return arrow::Status::Invalid(
        "aggregate placement requires a DPccp replan via BindAndOptimize");
  };
  auto direct = JoinSearchReason::kNone;
  LogicalNodePtr pending_placement;
  if (slice == SliceOrder::kRefined ||
      (slice == SliceOrder::kBound && HasJoinOrder(root, JoinOrderSource::kDPccp))) {
    direct = JoinSearchReason::kLimitBarrier;
  } else if (slice == SliceOrder::kProvisional && HasDeferredOrder(root)) {
    // The outer slice already requires a rebind unless group-filter pushdown
    // removes every provisional component. Save the original placement input
    // and read its argument ranges only if the slice lets this plan through.
    pending_placement = root;
  } else if (UsesDPhyp(options.join_order) && NeedsOriginalPlacement(root, join_estimates, trace)) {
    // The early exchange can evaluate an argument on discarded rows (D25).
    // Preserve its actual cost decision, including a refusal to move it.
    // A UNION tag predicate may have removed the only provisional component.
    if (HasDeferredOrder(root)) {
      return replan_for_placement(root);
    }
    direct = JoinSearchReason::kAggregatePlacement;
  }
  if (options.join_search_details != nullptr) {
    options.join_search_details->direct_reason = direct;
  }
  const bool deferred = UsesDPhyp(options.join_order) && direct == JoinSearchReason::kNone;
  if (trace != nullptr) {
    std::string_view reason = deferred ? "after_search" : "original_order";
    if (pending_placement) {
      reason = "pending_slice";
    } else if (direct != JoinSearchReason::kNone) {
      reason = JoinSearchReasonName(direct);
    }
    ARROW_RETURN_NOT_OK(end(root, reason, TraceOutcome::kApplied));
  }
  SharingEstimates estimates{.trace = trace};
  ColumnId last_exchanged = MaxColumnId(*root);
  const auto exchange = [&](const LogicalNodePtr& input) {
    const ColumnId last = last_exchanged;
    PushdownState exchange_state;
    return PreserveSharedAggregates(
        input, estimates, exchange_state, trace, [&](const PushdownState& state) {
          last_exchanged = last;
          return ExchangeAggregates(input, last_exchanged, state.preserve,
                                    deferred ? ExchangeMode::kAfterSearch : ExchangeMode::kOriginal,
                                    trace);
        });
  };
  if (!deferred) {
    begin(9, root);
    ARROW_ASSIGN_OR_RAISE(root, exchange(root));
    ARROW_RETURN_NOT_OK(end(root));
  } else {
    ARROW_RETURN_NOT_OK(skip(9, root, "deferred"));
  }
  // Normalize before pruning so a rewritten expression can drop an input.
  begin(10, root);
  root = RewriteArithmeticIn(root, trace);
  ARROW_RETURN_NOT_OK(end(root));
  const std::vector<ColumnId> output = OutputIds(*root);
  begin(11, root);
  root = Prune(root, Needed(output.begin(), output.end()), deferred, trace);
  ARROW_RETURN_NOT_OK(end(root));
  // After limits, projections and unused computations reach their final shape: otherwise a
  // second Optimize could move a predicate farther than the first. Refresh pruning afterwards:
  // new filters and changed join inputs need their own needed_above sets for scan pushdown.
  begin(12, root);
  PushdownState filters{.trace = trace};
  filters.compute_safety.trace = trace;
  ARROW_ASSIGN_OR_RAISE(
      auto pushed,
      PreserveSharedAggregates(root, estimates, filters, trace, [&](PushdownState& state) {
        state.pushed_group_keys.clear();  // each sharing trial starts from the original tree
        return PushGroupFilters(root, state);
      }));
  ARROW_RETURN_NOT_OK(end(pushed));
  const bool reconsider_groups = pushed != root && !filters.pushed_group_keys.empty();
  begin(13, pushed);
  root = Prune(pushed, Needed(output.begin(), output.end()), deferred, trace);
  // A smaller membership build can admit more groups. Preserve the exact
  // restriction before trying it, including for a DPccp replan on OOM.
  const auto retry_root = root;
  if (decorrelated) {
    root = ReduceKeyRestrictions(root, trace);
  }
  ARROW_RETURN_NOT_OK(end(root));
  begin(14, root);
  // A dependent join that Unnest left behind is a bug in the pass, never an unsupported query: no
  // SqlErrorDetail, so it exits 70 and cannot pass for a refusal (ADR 0005, ADR 0023).
  if (FirstDependentJoin(root) != nullptr) {
    ARROW_RETURN_NOT_OK(end(root, "dependency_remaining", TraceOutcome::kFailed));
    return arrow::Status::NotImplemented("the unnesting pass left a dependent join in the plan");
  }
  ARROW_RETURN_NOT_OK(end(root, "no_dependency"));
  // Keep the post-pushdown tree intact for the original-plan retry.
  // Each sharing trial starts there, including its original column demand.
  auto ordered = root;
  if (deferred) {
    JoinSearchStats local;
    auto search_options = options;
    std::optional<JoinSearchDetails> local_details;
    if (trace != nullptr && trace->WantsDecisions() &&
        search_options.join_search_details == nullptr) {
      search_options.join_search_details = &local_details.emplace();
    }
    auto& stats = options.join_search_stats != nullptr ? *options.join_search_stats : local;
    search_options.join_search_stats = &stats;
    const auto start = PlannerTrace::Now(trace);
    PushdownState search_state;
    ARROW_ASSIGN_OR_RAISE(
        ordered,
        PreserveSharedAggregates(
            root, estimates, search_state, trace,
            [&](const PushdownState& state) -> arrow::Result<LogicalNodePtr> {
              begin(15, root);
              stats.changed = 0;
              auto next = SearchJoinRegions(root, join_estimates, search_options, state.preserve);
              ARROW_RETURN_NOT_OK(end(next));
              if (next == root) {
                ARROW_RETURN_NOT_OK(skip(16, root, "same_order"));
                return root;
              }
              begin(16, next);
              auto pruned = Prune(next, Needed(output.begin(), output.end()), deferred, trace);
              ARROW_RETURN_NOT_OK(end(pruned));
              return pruned;
            }));
    stats.search_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(PlannerTrace::Now(trace) - start)
            .count();
    if (auto* details = options.join_search_details) {
      // Earlier sharing trials are evidence of work, not retained replacements.
      for (auto& region : details->regions) {
        region.retained = region.retained && region.trial == details->trials && ordered != root &&
                          !stats.NeedsLegacyPlan();
      }
    }
    begin(17, ordered);
    if (stats.NeedsLegacyPlan()) {
      ARROW_RETURN_NOT_OK(end(ordered, "legacy_required", TraceOutcome::kRejected));
      // Only the statement planner has the SQL needed to repeat binding.
      // Never hand an unchecked initial order to a direct Optimize caller.
      stats.changed = 0;
      if (!HasDeferredOrder(plan.root)) {
        if (trace != nullptr) {
          for (int step = 18; step <= 28; ++step) {
            ARROW_RETURN_NOT_OK(skip(step, root, "return_original"));
          }
        }
        return resolve(retry_root);
      }
      return arrow::Status::Invalid("join search requires a DPccp replan via BindAndOptimize");
    }
    if (pending_placement && NeedsOriginalPlacement(pending_placement, join_estimates, trace)) {
      return replan_for_placement(ordered);
    }
    ARROW_RETURN_NOT_OK(end(ordered, "order_proved"));
    if (ordered == root) {
      stats.changed = 0;
    }
    // Keep IDs of pruned columns reserved as well as those in the winner.
    // Recheck aggregate safety on the normalized inputs. Each sharing
    // trial starts with the same fresh ID range.
    last_exchanged = std::max(last_exchanged, MaxColumnId(*ordered));
    begin(18, ordered);
    ARROW_ASSIGN_OR_RAISE(auto placed, exchange(ordered));
    ARROW_RETURN_NOT_OK(end(placed));
    if (placed != ordered) {
      begin(19, placed);
      ordered = Prune(placed, Needed(output.begin(), output.end()), false, trace);
      ARROW_RETURN_NOT_OK(end(ordered));
    } else {
      ARROW_RETURN_NOT_OK(skip(19, ordered, "same_placement"));
    }
  } else if (trace != nullptr) {
    for (int step = 15; step <= 19; ++step) {
      ARROW_RETURN_NOT_OK(
          skip(step, root,
               direct == JoinSearchReason::kNone ? "binder_order" : JoinSearchReasonName(direct)));
    }
  }
  begin(20, ordered);
  PushdownState union_state;
  ARROW_ASSIGN_OR_RAISE(
      auto rewritten, PreserveSharedAggregates(ordered, estimates, union_state, trace,
                                               [&](const PushdownState& state) {
                                                 ColumnId last_union = last_exchanged;
                                                 return RewriteUnionAggregates(
                                                     ordered, options, last_union, state.preserve);
                                               }));
  // These alternatives may need an OOM retry. Give an admitted UNION placement priority over
  // reconsidering a build on groups that gained a restriction in this pass.
  ARROW_RETURN_NOT_OK(end(rewritten));
  auto candidate = rewritten;
  const auto* lookup = ResidualLookupGroup(*ordered, BuildSide::kLeft);
  if (candidate == ordered && (reconsider_groups || lookup != nullptr)) {
    begin(21, ordered);
    candidate =
        PreferGroupedBuild(ordered, filters, options.build_side_ratio, lookup, last_exchanged);
    ARROW_RETURN_NOT_OK(end(candidate));
  } else {
    ARROW_RETURN_NOT_OK(
        skip(21, candidate, candidate != ordered ? "union_placement" : "no_group_filter"));
  }
  if (reconsider_groups && !deferred) {
    begin(22, candidate);
    // A reader's equality can reach its lookup scan only after group-filter pushdown. Retry just
    // the placements whose estimates now use that restriction.
    const ColumnId last_filtered = MaxColumnId(*candidate);
    PushdownState filtered_exchange;
    ARROW_ASSIGN_OR_RAISE(candidate,
                          PreserveSharedAggregates(candidate, estimates, filtered_exchange, trace,
                                                   [&](const PushdownState& state) {
                                                     ColumnId last_partial = last_filtered;
                                                     return ExchangeAggregates(
                                                         candidate, last_partial, state.preserve,
                                                         ExchangeMode::kFilteredLookups, trace);
                                                   }));
    ARROW_RETURN_NOT_OK(end(candidate));
  } else {
    ARROW_RETURN_NOT_OK(skip(22, candidate, deferred ? "already_deferred" : "no_group_filter"));
  }
  begin(23, candidate);
  candidate = RewriteAggregateWindow(candidate, join_estimates);
  ARROW_RETURN_NOT_OK(end(candidate));
  begin(24, candidate);
  candidate = RemoveRepeatedSelfJoinMembership(candidate, trace);
  if (decorrelated) {
    candidate = PreferCountMembershipBuild(candidate, join_estimates, options);
  }
  ARROW_RETURN_NOT_OK(end(candidate));
  bool guarded_reassociation = false;
  if (memory_fallback != nullptr) {
    begin(25, candidate);
    if (LogicalNodePtr reordered = ReassociateNullRejectedLeftJoin(candidate, join_estimates,
                                                                   options.build_side_ratio, trace);
        reordered != candidate && OutputIds(*reordered) == output) {
      candidate = std::move(reordered);
      guarded_reassociation = true;
    } else if (reordered != candidate) {
      TraceDiscardedOutput(trace, candidate, reordered);
    }
    ARROW_RETURN_NOT_OK(end(candidate));
  } else {
    ARROW_RETURN_NOT_OK(skip(25, candidate, "no_fallback"));
  }
  // Price the anti alternative after restrictions on the dimension reach its scan. Keep the
  // original build order available for the memory retry.
  begin(26, candidate);
  candidate = ReassociatePreservedJoins(candidate, JoinKind::kAnti, join_estimates,
                                        options.build_side_ratio, trace);
  ARROW_RETURN_NOT_OK(end(candidate));
  begin(27, candidate);
  // The reordered build might exhaust the budget before a sibling build proves the join empty.
  // Keep this with the other memory-sensitive alternatives so the retry uses the original order.
  if (LogicalNodePtr placed = PlaceScalarEqualityOnBuild(candidate, trace);
      placed != candidate && OutputIds(*placed) == output) {
    candidate = std::move(placed);
  } else if (placed != candidate) {
    TraceDiscardedOutput(trace, candidate, placed);
  }
  ARROW_RETURN_NOT_OK(end(candidate));
  if (candidate != retry_root) {
    begin(28, candidate);
    if (memory_fallback != nullptr && (options.memory_limit.has_value() || guarded_reassociation)) {
      *memory_fallback = ResolvePositions({.root = retry_root, .output = plan.output});
      TraceRewrite(trace, retry_root, "memory_fallback", TraceOutcome::kApplied,
                   guarded_reassociation ? "guarded_build" : "memory_limit");
    } else {
      TraceRewrite(trace, root, "memory_fallback", TraceOutcome::kSkipped,
                   memory_fallback == nullptr ? "no_fallback" : "no_limit");
    }
    root = Prune(candidate, Needed(output.begin(), output.end()), false, trace);
    ARROW_RETURN_NOT_OK(end(root));
  } else {
    ARROW_RETURN_NOT_OK(skip(28, root, "same_candidate"));
  }
  return resolve(root);
}

}  // namespace antb1::plan
