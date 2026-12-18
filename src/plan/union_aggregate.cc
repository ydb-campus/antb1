#include "union_aggregate.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "antb1/common/int128.h"
#include "antb1/common/narrow.h"
#include "antb1/plan/planner_trace.h"

#include "join_statistics.h"

namespace antb1::plan {
namespace {

LogicalNodePtr Make(LogicalNode node) {
  return std::make_shared<const LogicalNode>(std::move(node));
}

ColumnId Mint(ColumnId& last) {
  last = ColumnId{std::to_underlying(last) + 1};
  return last;
}

// Pass through projections of scan columns only. A cast, filter or computed projection needs
// different row, error and domain reasoning.
const LogicalNode* BelowProjects(const LogicalNode* node) {
  while (const auto* project = std::get_if<ProjectNode>(node)) {
    if (std::ranges::any_of(project->constants, [](const auto& c) { return c.has_value(); })) {
      return nullptr;
    }
    node = project->input.get();
  }
  return node;
}

std::optional<std::size_t> Position(const std::vector<ColumnId>& ids, ColumnId id) {
  const auto it = std::ranges::find(ids, id);
  if (it == ids.end()) {
    return std::nullopt;
  }
  return static_cast<std::size_t>(it - ids.begin());
}

std::optional<ColumnId> ThroughProjects(const LogicalNode* node, ColumnId id) {
  while (const auto* project = std::get_if<ProjectNode>(node)) {
    const auto pos = Position(project->ids, id);
    if (!pos.has_value() || (!project->constants.empty() && project->constants[*pos].has_value())) {
      return std::nullopt;
    }
    id = project->columns[*pos].id;
    node = project->input.get();
  }
  return id;
}

// Use a table-wide bound including NULL. A single part's dictionary hint cannot bound an arm.
ScanKeyDomain GroupDomain(const LogicalNodePtr& input, ColumnId id, PlannerTrace* trace) {
  const auto column = ThroughProjects(input.get(), id);
  if (!column.has_value()) {
    return {};
  }
  std::array<ScanKeyDomain, 1> source;
  EachDistinctValues(*input, std::array{*column}, source, trace);
  return source.front();
}

struct Arm {
  int64_t rows;
  int64_t parts;
  int64_t largest;
};

std::optional<Arm> ScanArm(const LogicalNodePtr& input, std::size_t index, const auto& reject) {
  const auto* source = BelowProjects(input.get());
  const auto* scan = std::get_if<ScanNode>(source);
  if (scan == nullptr || !scan->table) {
    return reject(scan == nullptr ? "arm_not_scan" : "missing_arm_table", {"arm", index},
                  {"constant_projection", source == nullptr});
  }
  const auto total = scan->table->exact_row_count();
  if (!total || *total < 0) {
    return reject(total ? "negative_arm_rows" : "unknown_arm_rows", {"arm", index},
                  {"rows", total.value_or(-1)});
  }
  Arm arm{.rows = *total, .parts = 0, .largest = 0};
  for (int64_t p = 0; p < scan->table->num_parts(); ++p) {
    const auto rows = scan->table->part_rows(p);
    if (!rows.has_value() || *rows < 0) {
      return reject(rows ? "negative_part_rows" : "unknown_part_rows", {"arm", index}, {"part", p});
    }
    if (*rows > 0) {
      ++arm.parts;
      arm.largest = std::max(arm.largest, *rows);
    }
  }
  return arm;
}

bool NarrowSum(LogicalType type) {
  return (IsInteger(type) && type != LogicalType::kHugeInt) ||
         (type == LogicalType::kDecimal && type.width() <= LogicalType::kMaxNarrowDecimalWidth);
}

// An empty reason means the call can be merged even at the join's upper row bound.
std::string_view MergeBlocker(const AggregateCall& call, Int128 max_join_rows) {
  if (call.kind == AggKind::kCount || call.kind == AggKind::kCountStar) {
    return max_join_rows <= std::numeric_limits<int64_t>::max() ? "" : "count_overflow";
  }
  if (!call.arg.has_value() || call.arg->type == LogicalType::kVarchar ||
      call.arg->type == LogicalType::kDouble) {
    return call.arg ? "argument_type" : "missing_argument";
  }
  if (call.kind == AggKind::kMin || call.kind == AggKind::kMax) {
    return {};
  }
  if (call.kind != AggKind::kSum || !NarrowSum(call.arg->type)) {
    return call.kind == AggKind::kSum ? "wide_sum" : "aggregate_kind";
  }
  // Bound every intermediate as well as the final decimal(38,s) partial. Even a decimal64
  // outside the declared precision lies within the physical signed 64-bit range.
  const Int128 limit = (PowerOfTen(38) - 1) / (Int128{std::numeric_limits<int64_t>::max()} + 1);
  return max_join_rows <= limit ? "" : "sum_overflow";
}

struct Candidate {
  const GroupAggregateNode& group;
  const ComputeNode* compute;
  const JoinNode& join;
  const LogicalNodePtr& probe;
  const LogicalNodePtr& build;
  const UnionAllNode& branches;
  std::vector<Arm> arms;
  int64_t build_rows;
  int64_t groups;
  int64_t rows;
};

std::optional<Candidate> Find(const LogicalNodePtr& node, const GroupAggregateNode& group,
                              PlannerTrace* trace) {
  const auto* compute = std::get_if<ComputeNode>(group.input.get());
  const auto* join =
      std::get_if<JoinNode>(compute != nullptr ? compute->input.get() : group.input.get());
  const bool observe = trace != nullptr && trace->WantsDecision("union_eligibility");
  const auto reject = [&](std::string_view reason, TraceNumber first, TraceNumber second) {
    if (observe) {
      trace->Decision("placement", "union_eligibility", TraceOutcome::kRejected, reason,
                      {{"node_id", trace->NodeId(node)}, first, second});
    }
    return std::nullopt;
  };
  if (join == nullptr || join->kind != JoinKind::kInner) {
    return reject(join == nullptr ? "no_join" : "join_kind", {"compute", compute != nullptr},
                  {"kind", join == nullptr ? -1 : std::to_underlying(join->kind)});
  }
  if (join->keys.size() != 1 || !join->residual.empty()) {
    return reject(join->keys.size() != 1 ? "join_keys" : "residual", {"keys", join->keys.size()},
                  {"residuals", join->residual.size()});
  }
  if (group.keys.size() != 1 || group.aggregates.empty()) {
    return reject(group.keys.size() != 1 ? "group_keys" : "no_calls", {"keys", group.keys.size()},
                  {"calls", group.aggregates.size()});
  }
  const auto& probe = join->build == BuildSide::kRight ? join->left : join->right;
  const auto& build = join->build == BuildSide::kRight ? join->right : join->left;
  const auto* probe_source = BelowProjects(probe.get());
  const auto* branches = std::get_if<UnionAllNode>(probe_source);
  if (branches == nullptr || branches->inputs.size() < 2) {
    return reject(branches == nullptr ? "probe_not_union" : "too_few_arms",
                  {"constant_projection", probe_source == nullptr},
                  {"arms", branches == nullptr ? 0 : branches->inputs.size()});
  }
  const auto* build_source = BelowProjects(build.get());
  const auto* dim = std::get_if<ScanNode>(build_source);
  if (dim == nullptr || !dim->table) {
    return reject(dim == nullptr ? "build_not_scan" : "missing_build_table",
                  {"build_left", join->build == BuildSide::kLeft},
                  {"constant_projection", build_source == nullptr});
  }
  const auto& key = group.keys.front();
  if (key.type == LogicalType::kDouble || key.type == LogicalType::kVarchar) {
    return reject("group_type", {"column", std::to_underlying(key.id)},
                  {"type", std::to_underlying(key.type.id())});
  }
  const auto build_rows = dim->table->exact_row_count();
  const auto domain = GroupDomain(build, key.id, trace);
  if (!build_rows || *build_rows <= 0) {
    return reject(build_rows ? "non_positive_build_rows" : "unknown_build_rows",
                  {"build_rows", build_rows.value_or(-1)},
                  {"groups", domain.max_values.value_or(-1)});
  }
  if (!domain.max_values) {
    return reject(domain.scan == nullptr ? "group_not_from_build" : "unknown_group_domain",
                  {"column", std::to_underlying(key.id)}, {"build_rows", *build_rows});
  }
  Candidate candidate{.group = group,
                      .compute = compute,
                      .join = *join,
                      .probe = probe,
                      .build = build,
                      .branches = *branches,
                      .arms = {},
                      .build_rows = *build_rows,
                      .groups = *domain.max_values,
                      .rows = 0};
  for (const auto& input : branches->inputs) {
    const auto index = candidate.arms.size();
    const auto arm = ScanArm(input, index, reject);
    if (!arm.has_value()) {
      return std::nullopt;
    }
    if (arm->rows > std::numeric_limits<int64_t>::max() - candidate.rows) {
      return reject("union_rows_overflow", {"arm", index}, {"rows_before", candidate.rows});
    }
    candidate.arms.push_back(*arm);
    candidate.rows += arm->rows;
  }
  if (candidate.rows == 0) {
    return reject("empty_union", {"arms", candidate.arms.size()}, {"rows", candidate.rows});
  }
  const Int128 max_rows = Int128{candidate.rows} * candidate.build_rows;
  for (std::size_t i = 0; i < group.aggregates.size(); ++i) {
    const auto& call = group.aggregates[i];
    const auto reason = MergeBlocker(call, max_rows);
    if (!reason.empty()) {
      if (observe) {
        trace->Decision("placement", "union_eligibility", TraceOutcome::kRejected, reason,
                        {{"node_id", trace->NodeId(node)},
                         {"call", i},
                         {"kind", std::to_underlying(call.kind)},
                         {"column", std::to_underlying(call.arg ? call.arg->id : kNoColumnId)},
                         {"type", call.arg ? std::to_underlying(call.arg->type.id()) : -1},
                         {"rows", candidate.rows},
                         {"build_rows", candidate.build_rows}});
      }
      return std::nullopt;
    }
  }
  if (observe) {
    trace->Decision("placement", "union_eligibility", TraceOutcome::kApplied, "mergeable",
                    {{"node_id", trace->NodeId(node)},
                     {"column", std::to_underlying(key.id)},
                     {"groups", candidate.groups},
                     {"calls", group.aggregates.size()},
                     {"arms", candidate.arms.size()},
                     {"rows", candidate.rows},
                     {"build_rows", candidate.build_rows}});
  }
  return candidate;
}

// An arm index identifies a pre-sum. The split check covers all arms together.
bool FitsStates(const LogicalNodePtr& node, const BindOptions& options, int64_t groups,
                std::size_t columns, int64_t arm = -1) {
  const bool observe = options.trace != nullptr && options.trace->WantsDecision("union_states");
  if (!options.memory_limit.has_value()) {
    if (observe) {
      options.trace->Decision("placement", "union_states", TraceOutcome::kSkipped, "unlimited",
                              {{"node_id", options.trace->NodeId(node)},
                               {"arm", arm},
                               {"groups", groups},
                               {"columns", columns}});
    }
    return true;
  }
  // The scheduler holds at most four parts per worker, plus the branch and final tables.
  // Reserve room for hash slots, keys, validity, aggregate state and table growth. The rest
  // of the budget covers the join and batches; their actual sizes are charged at execution.
  const Int128 per_group = Int128{128} + (64 * Int128{columns});
  const Int128 tables = (4 * Int128{options.threads}) + 2;
  const Int128 bytes = per_group * groups * tables;
  const auto budget = *options.memory_limit / 2;
  const bool fits = bytes <= budget;
  if (observe) {
    options.trace->Decision("placement", "union_states",
                            fits ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                            fits ? "within_budget" : "over_budget",
                            {{"node_id", options.trace->NodeId(node)},
                             {"arm", arm},
                             {"groups", groups},
                             {"columns", columns},
                             {"threads", options.threads},
                             {"tables", SaturatedEstimate(tables)},
                             {"bytes_per_group", SaturatedEstimate(per_group)},
                             {"required_bytes", SaturatedEstimate(bytes)},
                             {"memory_limit", *options.memory_limit},
                             {"budget", budget}});
  }
  return fits;
}

bool WorthSplitting(const LogicalNodePtr& node, const Candidate& c, const BindOptions& options) {
  const bool observe = options.trace != nullptr && options.trace->WantsDecision("union_split");
  const auto reject = [&](std::string_view reason) {
    if (observe) {
      options.trace->Decision("placement", "union_split", TraceOutcome::kRejected, reason,
                              {{"node_id", options.trace->NodeId(node)},
                               {"groups", c.groups},
                               {"threads", options.threads},
                               {"batch_size", options.batch_size},
                               {"group_limit", std::min<int64_t>(65536, options.batch_size) / 4},
                               {"memory_limit", options.memory_limit.value_or(-1)}});
    }
    return false;
  };
  if (options.threads < 2) {
    return reject("single_thread");
  }
  if (Int128{4} * c.groups > std::min<int64_t>(65536, options.batch_size)) {
    return reject("too_many_groups");
  }
  if (!FitsStates(node, options, c.groups, c.group.aggregates.size())) {
    return reject("state_budget");
  }
  // Units of probe rows: charge a build row or a serial state merge four units and a task 1024.
  // Fold the largest-part limit into the quotient rather than rounding the effective workers.
  const int workers = std::min(options.threads, 4);
  const Int128 build = Int128{4} * c.build_rows;
  const Int128 keep = c.rows + build;
  Int128 split = 0;
  std::size_t priced = 0;
  for (const auto& arm : c.arms) {
    // Even an empty arm may open its join build.
    const int64_t lanes = std::min<int64_t>(workers, arm.parts);
    const Int128 balanced = lanes > 0 ? (Int128{arm.rows} + lanes - 1) / lanes : 0;
    const Int128 probe = std::max<Int128>(arm.largest, balanced);
    const Int128 merge = lanes > 0 ? Int128{4} * (arm.parts + Int128{1}) * c.groups : 0;
    const Int128 tasks = Int128{1024} * arm.parts;
    split += build + probe + merge + tasks;
    if (options.trace != nullptr && options.trace->WantsDecision("union_arm_cost")) {
      const std::string_view limit = arm.largest > balanced ? "largest_part" : "balanced";
      options.trace->Decision("placement", "union_arm_cost", TraceOutcome::kApplied,
                              lanes > 0 ? limit : "empty_arm",
                              {{"node_id", options.trace->NodeId(node)},
                               {"arm", priced},
                               {"rows", arm.rows},
                               {"parts", arm.parts},
                               {"lanes", lanes},
                               {"largest_part", arm.largest},
                               {"balanced_rows", SaturatedEstimate(balanced)},
                               {"build_cost", SaturatedEstimate(build)},
                               {"probe_cost", SaturatedEstimate(probe)},
                               {"merge_cost", SaturatedEstimate(merge)},
                               {"task_cost", SaturatedEstimate(tasks)},
                               {"running_cost", SaturatedEstimate(split)}});
    }
    ++priced;
    if (split > keep) {
      break;
    }
  }
  const bool worth = split <= keep && 5 * split <= 4 * keep;
  if (observe) {
    const std::string_view loss = split > keep ? "cost_exceeded" : "insufficient_margin";
    options.trace->Decision("placement", "union_split",
                            worth ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                            worth ? "lower_cost" : loss,
                            {{"node_id", options.trace->NodeId(node)},
                             {"keep_cost", SaturatedEstimate(keep)},
                             {"split_cost", SaturatedEstimate(split)},
                             {"rows", c.rows},
                             {"build_rows", c.build_rows},
                             {"max_split_cost", SaturatedEstimate((4 * keep) / 5)},
                             {"priced_arms", priced},
                             {"stopped_early", priced < c.arms.size()},
                             {"workers", workers},
                             {"groups", c.groups},
                             {"arms", c.arms.size()}});
  }
  return worth;
}

LogicalNodePtr ReplaceUnion(const LogicalNodePtr& probe, const LogicalNodePtr& arm) {
  if (const auto* p = std::get_if<ProjectNode>(probe.get())) {
    return WithInputs(*probe, {ReplaceUnion(p->input, arm)});
  }
  return arm;
}

LogicalNodePtr JoinOver(const Candidate& c, const LogicalNodePtr& probe) {
  auto join = c.join;
  (join.build == BuildSide::kRight ? join.left : join.right) = probe;
  join.estimate.reset();
  join.needed_above.clear();
  return Make(std::move(join));
}

// SUM(CASE WHEN <build predicate> THEN <probe column> END) can consume a sum for the
// probe key. Retain the original join: duplicate build keys must repeat the partial,
// missing keys must discard it, and a NULL partial must stay NULL.
std::optional<std::size_t> UnionSlot(const Candidate& c, ColumnId id) {
  const auto column = ThroughProjects(c.probe.get(), id);
  return column ? Position(c.branches.ids, *column) : std::nullopt;
}

struct Measure {
  std::size_t slot;
  LogicalType sum_type;
  ColumnId partial;
};

LogicalNodePtr PreSum(const LogicalNodePtr& node, const Candidate& c, const BindOptions& options,
                      ColumnId& last) {
  auto* trace = options.trace;
  const bool observe = trace != nullptr && trace->WantsDecision("union_pre_sum");
  const auto reject = [&](std::string_view reason, TraceNumber first, TraceNumber second) {
    if (observe) {
      trace->Decision("placement", "union_pre_sum", TraceOutcome::kRejected, reason,
                      {{"node_id", trace->NodeId(node)}, first, second});
    }
    return nullptr;
  };
  if (c.compute == nullptr) {
    return reject("no_compute", {"calls", c.group.aggregates.size()}, {"arms", c.arms.size()});
  }
  const auto& pair = c.join.keys.front();
  const BoundColumn& key = c.join.build == BuildSide::kRight ? pair.left : pair.right;
  const auto key_slot = UnionSlot(c, key.id);
  if (!key_slot || key.type == LogicalType::kVarchar || key.type == LogicalType::kDouble) {
    return reject(key_slot ? "probe_key_type" : "probe_key_not_union",
                  {"column", std::to_underlying(key.id)},
                  {"type", std::to_underlying(key.type.id())});
  }
  const auto build_ids = OutputIds(*c.build);
  std::vector<Measure> measures;
  auto compute = *c.compute;
  auto final = c.group;
  std::vector<bool> used(compute.exprs.size(), false);
  for (std::size_t i = 0; i < final.aggregates.size(); ++i) {
    auto& call = final.aggregates[i];
    const auto refuse_call = [&](std::string_view reason, int64_t operand = -1,
                                 ColumnId column = kNoColumnId) {
      if (observe) {
        trace->Decision("placement", "union_pre_sum", TraceOutcome::kRejected, reason,
                        {{"node_id", trace->NodeId(node)},
                         {"call", i},
                         {"kind", std::to_underlying(call.kind)},
                         {"argument", std::to_underlying(call.arg ? call.arg->id : kNoColumnId)},
                         {"operand", operand},
                         {"column", std::to_underlying(column)}});
      }
      return nullptr;
    };
    if (call.kind != AggKind::kSum || !call.arg) {
      return refuse_call(call.kind == AggKind::kSum ? "missing_argument" : "not_sum");
    }
    const auto pos = Position(compute.ids, call.arg->id);
    if (!pos) {
      return refuse_call("argument_not_computed");
    }
    const Expr& original = *c.compute->exprs[*pos];
    const auto* conditional = std::get_if<CaseExpr>(&original.node);
    if (conditional == nullptr || conditional->whens.size() != 1) {
      return refuse_call(conditional == nullptr ? "not_case" : "case_arity");
    }
    if (!conditional->whens[0] || !conditional->thens[0]) {
      return refuse_call(!conditional->whens[0] ? "missing_when" : "missing_then");
    }
    if (conditional->otherwise || conditional->thens[0]->type != original.type) {
      return refuse_call(conditional->otherwise ? "explicit_else" : "then_type");
    }
    const auto* column = std::get_if<ColumnExpr>(&conditional->thens[0]->node);
    const auto* pred = std::get_if<PredicateExpr>(&conditional->whens[0]->node);
    if (column == nullptr || pred == nullptr) {
      return refuse_call(column == nullptr ? "then_not_column" : "when_not_predicate");
    }
    for (std::size_t j = 0; j < pred->operands.size(); ++j) {
      const auto* read = std::get_if<ColumnExpr>(&pred->operands[j]->node);
      if (read == nullptr || !std::ranges::contains(build_ids, read->id)) {
        return refuse_call(read == nullptr ? "when_not_column" : "when_not_build",
                           Narrow<int64_t>(j), read == nullptr ? kNoColumnId : read->id);
      }
    }
    const auto slot = UnionSlot(c, column->id);
    if (!slot) {
      return refuse_call("then_not_union", -1, column->id);
    }
    auto measure = std::ranges::find(measures, *slot, &Measure::slot);
    const bool reuse = measure != measures.end();
    if (!reuse) {
      measures.push_back({.slot = *slot, .sum_type = call.type, .partial = Mint(last)});
      measure = std::prev(measures.end());
    }
    // The same input can feed several conditional sums. Identify the proposed state
    // by ordinal, since its tentative column ID can be reused if this rewrite loses.
    if (trace != nullptr && trace->WantsDecision("union_measure")) {
      trace->Decision("placement", "union_measure", TraceOutcome::kApplied,
                      reuse ? "reuse_measure" : "new_measure",
                      {{"node_id", trace->NodeId(node)},
                       {"call", i},
                       {"expression", *pos},
                       {"column", std::to_underlying(column->id)},
                       {"key_slot", *key_slot},
                       {"slot", *slot},
                       {"measure", measure - measures.begin()}});
    }
    auto value = *conditional->thens[0];
    value.node = ColumnExpr{.id = measure->partial};
    value.type = measure->sum_type;
    auto widened = *conditional;
    widened.thens[0] = std::make_shared<const Expr>(std::move(value));
    compute.exprs[*pos] = std::make_shared<const Expr>(
        Expr{.node = std::move(widened), .type = call.type, .name = original.name});
    call.arg->type = call.type;
    used[*pos] = true;
  }
  const auto unused = std::ranges::find(used, false);
  if (unused != used.end()) {
    const auto index = Narrow<std::size_t>(unused - used.begin());
    return reject("unused_compute", {"slot", index},
                  {"column", std::to_underlying(compute.ids[index])});
  }

  UnionAllNode partials{.ids = {key.id}, .span = c.branches.span};
  for (const auto& measure : measures) {
    partials.ids.push_back(measure.partial);
  }
  Int128 output_groups = 0;
  for (std::size_t i = 0; i < c.arms.size(); ++i) {
    const auto& input = c.branches.inputs[i];
    const auto& columns = c.branches.columns[i];
    const auto& arm_key = columns[*key_slot];
    const auto source = GroupDomain(input, arm_key.id, trace);
    const auto domain = source.max_values;
    if (!domain || !FitsStates(node, options, *domain, measures.size(), Narrow<int64_t>(i))) {
      if (observe) {
        trace->Decision("placement", "union_pre_sum", TraceOutcome::kRejected,
                        domain ? "state_budget" : "unknown_domain",
                        {{"node_id", trace->NodeId(node)},
                         {"arm", i},
                         {"column", std::to_underlying(arm_key.id)},
                         {"from_scan", source.scan != nullptr},
                         {"domain", domain.value_or(-1)}});
      }
      return nullptr;
    }
    output_groups += *domain;
    GroupAggregateNode partial{
        .input = input, .keys = {arm_key}, .key_ids = {Mint(last)}, .span = c.group.span};
    std::vector<BoundColumn> outputs{arm_key};
    outputs[0].id = partial.key_ids[0];
    for (const auto& measure : measures) {
      auto value = columns[measure.slot];
      // UnionAll's binder makes all casts explicit on the inputs. Require a direct scan
      // column of the exact measure type so no failing expression runs on unmatched rows.
      const auto id = Mint(last);
      partial.aggregates.push_back({.kind = AggKind::kSum,
                                    .arg = value,
                                    .type = measure.sum_type,
                                    .id = id,
                                    .span = c.group.span});
      value.id = id;
      value.type = measure.sum_type;
      outputs.push_back(std::move(value));
    }
    partials.columns.push_back(std::move(outputs));
    partials.inputs.push_back(Make(std::move(partial)));
  }
  // Reserve a substantial reduction for the extra scan-side hash aggregation. Every emitted
  // group is a row the join still has to probe, including groups from different arms.
  if (observe) {
    const bool worth = 8 * output_groups <= c.rows;
    trace->Decision("placement", "union_pre_sum",
                    worth ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                    worth ? "reduction" : "no_reduction",
                    {{"node_id", trace->NodeId(node)},
                     {"key_slot", *key_slot},
                     {"measures", measures.size()},
                     {"groups", SaturatedEstimate(output_groups)},
                     {"rows", c.rows},
                     {"min_reduction", 8}});
  }
  if (8 * output_groups > c.rows) {
    return nullptr;
  }
  compute.input = JoinOver(c, Make(std::move(partials)));
  final.input = Make(std::move(compute));
  return Make(std::move(final));
}

LogicalNodePtr Split(const Candidate& c, ColumnId& last) {
  auto final = c.group;
  UnionAllNode result{.span = c.branches.span};
  std::vector<BoundColumn> output = final.keys;
  for (auto& key : final.keys) {
    key.id = Mint(last);
    result.ids.push_back(key.id);
  }
  for (auto& call : final.aggregates) {
    BoundColumn state{
        .id = Mint(last), .name = call.arg ? call.arg->name : "count_star()", .type = call.type};
    output.push_back(state);
    result.ids.push_back(state.id);
    call.arg = state;
    if (call.kind == AggKind::kCount || call.kind == AggKind::kCountStar) {
      call.kind = AggKind::kSumCounts;
    }
  }
  for (std::size_t i = 0; i < c.arms.size(); ++i) {
    auto alias = Make(ProjectNode{.input = c.branches.inputs[i],
                                  .columns = c.branches.columns[i],
                                  .ids = c.branches.ids,
                                  .span = c.branches.span});
    auto child = JoinOver(c, ReplaceUnion(c.probe, alias));
    auto partial = c.group;
    partial.input = c.compute != nullptr ? WithInputs(*c.group.input, {child}) : child;
    auto cloned = CloneWithFreshIds(Make(std::move(partial)), last);
    const auto ids = OutputIds(*cloned);
    auto columns = output;
    for (std::size_t j = 0; j < ids.size(); ++j) {
      columns[j].id = ids[j];
    }
    result.columns.push_back(std::move(columns));
    result.inputs.push_back(std::move(cloned));
  }
  final.input = Make(std::move(result));
  return Make(std::move(final));
}

}  // namespace

LogicalNodePtr RewriteUnionAggregates(const LogicalNodePtr& root, const BindOptions& options,
                                      ColumnId& last_id,
                                      const std::set<const LogicalNode*>& preserve) {
  if (!root || preserve.contains(root.get())) {
    if (root && options.trace != nullptr && options.trace->WantsDecision("union_candidate")) {
      options.trace->Decision("placement", "union_candidate", TraceOutcome::kSkipped,
                              "protected_member", {{"node_id", options.trace->NodeId(root)}});
    }
    return root;
  }
  auto inputs = InputsOf(*root);
  bool changed = false;
  for (auto& input : inputs) {
    auto rewritten = RewriteUnionAggregates(input, options, last_id, preserve);
    changed |= rewritten != input;
    input = std::move(rewritten);
  }
  auto here = changed ? WithInputs(*root, std::move(inputs)) : root;
  if (const auto* group = std::get_if<GroupAggregateNode>(here.get())) {
    const auto c = Find(here, *group, options.trace);
    if (options.trace != nullptr && options.trace->WantsDecision("union_candidate")) {
      options.trace->Decision(
          "placement", "union_candidate", c ? TraceOutcome::kApplied : TraceOutcome::kSkipped,
          c ? "eligible" : "no_eligible_union", {{"node_id", options.trace->NodeId(here)}});
    }
    if (c) {
      ColumnId tentative = last_id;
      if (auto partial = PreSum(here, *c, options, tentative)) {
        last_id = tentative;
        return partial;
      }
      if (WorthSplitting(here, *c, options)) {
        return Split(*c, last_id);
      }
    }
  }
  return here;
}

}  // namespace antb1::plan
