#include "antb1/exec/physical_planner.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <format>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <numeric>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/api.h>

#include "antb1/common/int128.h"
#include "antb1/common/narrow.h"
#include "antb1/exec/compute.h"
#include "antb1/exec/filter.h"
#include "antb1/exec/group_aggregate.h"
#include "antb1/exec/grouping_sets.h"
#include "antb1/exec/join_table.h"
#include "antb1/exec/key_filter.h"
#include "antb1/exec/limit.h"
#include "antb1/exec/profile.h"
#include "antb1/exec/project.h"
#include "antb1/exec/row_count.h"
#include "antb1/exec/scalar_aggregate.h"
#include "antb1/exec/scan_filter.h"
#include "antb1/exec/sort.h"
#include "antb1/exec/table_scan.h"
#include "antb1/plan/catalog.h"
#include "antb1/plan/deferred_dimension_join.h"
#include "antb1/plan/explain.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/optimizer.h"
#include "antb1/plan/planner_trace.h"
#include "antb1/plan/shared_sub_plans.h"
#include "antb1/plan/sql_status.h"
#include "antb1/plan/types.h"

#include "aggregate_set.h"
#include "deferred_dimension_join.h"
#include "encoded_lookup_cache.h"
#include "group_key_dictionary.h"
#include "grouping_sets_shape.h"
#include "hash_join.h"
#include "materialized_table.h"
#include "parallel_compute.h"
#include "part_operators.h"
#include "part_pruning.h"
#include "profiled_operator.h"
#include "set_operation.h"
#include "shared_builds.h"
#include "union_all.h"
#include "window.h"

namespace antb1::exec {
namespace {

using OperatorResult = arrow::Result<std::unique_ptr<Operator>>;

// Eager rewrites report directly to the recorder. Deferred rebuilds and operator
// choices have only the rule copied into the profile before execution.
bool WantsChoice(const ProfileNode* slot, std::string_view rule,
                 const plan::PlannerTrace* trace = nullptr) {
  if (trace != nullptr) {
    return trace->WantsDecision(rule);
  }
  if (slot == nullptr || slot->choices() == nullptr) {
    return false;
  }
  const auto& selected = slot->choices()->selected_rule;
  return selected.empty() || selected == rule;
}

// The joins whose probes run in one part pipeline, and their builds, outermost join first.
// PrepareBuilds can prepare a moved INNER's build before its ANTI parent. Made once per
// pipeline, before the factory of its parts, so every part's probe reads the same build and no
// part number of the pipeline ever reaches a build input.
struct PipelineBuilds {
  std::vector<const plan::JoinNode*> joins;
  // Eligibility is per lookup, even when several joins share the same probe pipeline.
  std::vector<const plan::JoinNode*> probe_only;
  // A payload read only by the grouped consumer directly above the pipeline's first join.
  std::optional<int> grouped_lookup;
  const plan::ComputeNode* compact_compute = nullptr;
  std::vector<int> live_compute_input;
  std::vector<std::shared_ptr<JoinBuild>> builds;  // of each join

  // The build of `join`; nullptr if it is none of the pipeline's joins.
  [[nodiscard]] std::shared_ptr<JoinBuild> Find(const plan::JoinNode* join) const {
    for (std::size_t i = 0; i < joins.size(); ++i) {
      if (joins[i] == join) {
        return builds[i];
      }
    }
    return nullptr;
  }
};

// A key filter published by a join *above* this node. A grouped probe can drop
// entire groups and a direct UNION ALL probe can drop rows from eligible branches.
//
// This restores what ADR 0023's unnesting discards. Its Path 2 replaces the domain D with a map
// (the formalization's Lemma 4.2), which keeps the answer and drops the restriction D carried,
// because a map restricts nothing -- so a grouped aggregate under a join ends up grouping a whole
// table by a key when the join above it will read a fraction of those groups. The join's build has
// the keys that matter and already publishes them (ADR 0029's D1); this is the one place more that
// the published filter has to reach for grouped probes.
//
// The key travels as a **ColumnId and not an index**, because every node between the join and the
// aggregate moves positions while an id survives one (logical_plan.h). It is remapped, not merely
// passed: a Project may mint a new id for a column it passes through.
struct AggregateFilter {
  // The build, not its filter: this is decided while the planner builds operators, and a build
  // publishes its filter only when it is prepared, which happens later. D1 reads `key_filter()` at
  // the same late moment and for the same reason.
  std::shared_ptr<JoinBuild> build;
  plan::ColumnId key = plan::kNoColumnId;
  // Positional keys of an already checked anti-join input below a grouped probe.
  std::shared_ptr<const JoinQuantityProbes> quantity_probes;
  // Proven only for the direct grouped probe of this build.
  bool reuse_membership = false;
  // Group input positions mapped to the enclosing build's retained columns.
  std::shared_ptr<const std::vector<int>> grouped_columns;
  // Only for a UNION ALL directly probed by the join, never an intervening operator.
  bool union_probe = false;
};

// Only projections and filters carry these consumers. A limit, window or other
// intervening operator could observe the order in which the groups are emitted.
struct GroupingConsumer {
  const plan::GroupAggregateNode* ordered_sum = nullptr;  // SEMI build below HAVING
  std::span<const plan::AggregateCall> scalar;
};

// Builds a node's operators. Without a part, a part pipeline (PipelineScan) becomes the part
// operators over it; with one, the node is inside the pipeline of that part, whose joins' builds
// are `builds`. With a profile node (`slot`), the operator is profiled into it (profile.h) and its
// inputs into its children. With `top_n` (a top-N right above `node`), a partitioned grouped
// aggregation keeps only each partition's first rows in its order (PartitionTopN). With `above`, a
// join over this node offers a filter to a grouped or UNION ALL probe (AggregateFilter).
OperatorResult Build(const plan::LogicalNodePtr& node, std::optional<int64_t> part = std::nullopt,
                     ProfileNode* slot = nullptr, const LateScan* late = nullptr,
                     const PartitionTopN* top_n = nullptr, const PipelineBuilds* builds = nullptr,
                     const AggregateFilter* above = nullptr, bool keep_dense_probe = false,
                     GroupingConsumer consumer = {});
// The operator profiled into `slot` (with the node's EXPLAIN line when it has no detail yet); the
// operator itself without a slot.
OperatorResult Profiled(OperatorResult op, const plan::LogicalNodePtr& node, ProfileNode* slot);

// A batching-only physical optimization. A null result leaves the ordinary plan in place.
OperatorResult BuildQuantityFilteredInput(const plan::FilterNode& filter, ProfileNode* slot);

// The node below `node` that a part pipeline goes on through: the input of a Filter, a Compute or
// a Project, and a join's probe input (the input it does not build on: the left one, but for an
// inner join that builds on the left); nullptr for any other node. PipelineScan, FiltersOnScan and
// PipelineBuildsOf all walk a pipeline with it, so they never disagree on its nodes.
const plan::LogicalNode* PipelineInput(const plan::LogicalNode& node) {
  if (const auto* filter = std::get_if<plan::FilterNode>(&node)) {
    return filter->input.get();
  }
  if (const auto* compute = std::get_if<plan::ComputeNode>(&node)) {
    return compute->input.get();
  }
  if (const auto* project = std::get_if<plan::ProjectNode>(&node)) {
    return project->input.get();
  }
  if (const auto* join = std::get_if<plan::JoinNode>(&node)) {
    // The probe is whichever input the join does not build on, for every kind: a semi, anti or
    // outer join that builds on its left input probes with its right (ADR 0026's C2b), and the part
    // pipeline is that side's.
    const bool build_left = join->build == plan::BuildSide::kLeft;
    return (build_left ? join->right : join->left).get();
  }
  return nullptr;
}

// Whether `node` is a join that emits its build rows (EmitsBuildRows), which only the top of a
// part pipeline may be: such a join is the sink of its own probe pipeline, so a node above it is
// not in that pipeline and has no part pipeline of its own.
bool IsRightJoin(const plan::LogicalNode& node) {
  const auto* join = std::get_if<plan::JoinNode>(&node);
  return join != nullptr && EmitsBuildRows(join->kind, join->build);
}

// The scan at the bottom of a part pipeline, a chain of streaming nodes over a scan (Filter,
// Compute, Project and joins' probes, PipelineInput); nullptr if `node` is not the top of one. Any
// other node ends the chain: an aggregation, a sort, a limit.
//
// A join that emits its build rows ends the chain too, because it is the sink of its own probe
// pipeline and never a node inside another's. `through_right_join` is how its own sink asks the
// other question -- where does the pipeline this join tops begin -- and only Build's dispatch and
// the PartsOf below it pass true. Every other caller is asking whether it may run `node` inside a
// pipeline of its own, and for such a join the answer is no: an operator above it is serial.
const plan::ScanNode* PipelineScan(const plan::LogicalNodePtr& node,
                                   bool through_right_join = false, ProfileNode* slot = nullptr) {
  for (const plan::LogicalNode* n = node.get(); n != nullptr;) {
    if (IsRightJoin(*n) && (!through_right_join || n != node.get())) {
      TraceChoice(slot, "physical", "pipeline_boundary", plan::TraceOutcome::kRejected,
                  "emits_build", {{"root", n == node.get()}, {"through", through_right_join}});
      return nullptr;
    }
    if (const auto* scan = std::get_if<plan::ScanNode>(n)) {
      // A materialized group partition stands in the same place as the blocking aggregate.
      // Do not turn a parent into a part pipeline or offer it a new dynamic row filter.
      if (!scan->table ||
          dynamic_cast<const MaterializedGroupPartition*>(scan->table.get()) != nullptr) {
        TraceChoice(slot, "physical", "pipeline_boundary", plan::TraceOutcome::kRejected,
                    scan->table ? "group_partition" : "missing_table");
        return nullptr;
      }
      TraceChoice(slot, "physical", "pipeline_boundary", plan::TraceOutcome::kApplied, "scan",
                  {{"through", through_right_join}});
      return scan;
    }
    const auto* next = PipelineInput(*n);
    if (next == nullptr) {
      TraceChoice(slot, "physical", "pipeline_boundary", plan::TraceOutcome::kRejected,
                  "blocking_operator", {{"kind", n->index()}, {"root", n == node.get()}});
    }
    n = next;
  }
  return nullptr;
}

// A limit can stop a streaming input, including a branch of UNION ALL, before the input
// finishes. A sort or aggregate consumes the whole input before a limit can stop it.
bool InputMayStopEarly(const plan::LogicalNode& node, bool may_stop_early) {
  if (const auto* limit = std::get_if<plan::LimitNode>(&node)) {
    return may_stop_early || limit->limit.has_value();
  }
  return may_stop_early && (std::holds_alternative<plan::FilterNode>(node) ||
                            std::holds_alternative<plan::ProjectNode>(node) ||
                            std::holds_alternative<plan::ComputeNode>(node) ||
                            std::holds_alternative<plan::JoinNode>(node) ||
                            std::holds_alternative<plan::UnionAllNode>(node));
}

// The grouped probe is blocking, but the SEMI below it must still run in a part
// pipeline to borrow the preserved side's table. Recheck after substitutions.
bool CanSharePreservedBuild(const plan::JoinNode& join) {
  if (join.kind != plan::JoinKind::kLeft || !plan::CanReuseMembershipBuild(join)) {
    return false;
  }
  return PipelineScan(std::get<plan::GroupAggregateNode>(*join.right).input) != nullptr;
}

// Resolve build-side fallbacks before a consumer asks PipelineScan about its input.
// Otherwise that consumer sees a left-building sink, chooses a serial implementation, and only
// later discovers that Build turned the join into a streaming right build. Resolve children first:
// a child falling back can restore the probe pipeline of its parent too. Shared producers are
// normalized separately from the substituted consumer tree, after sharing has chosen its scans.
plan::LogicalNodePtr PreparePhysicalJoins(const plan::LogicalNodePtr& node,
                                          plan::GroupFilterContext context = {},
                                          bool may_stop_early = false,
                                          plan::PlannerTrace* trace = nullptr,
                                          ProfileNode* slot = nullptr,
                                          bool shared_producer = false) {
  if (node == nullptr) {
    return node;
  }
  std::vector<plan::LogicalNodePtr> inputs = plan::InputsOf(*node);
  bool changed = false;
  const bool input_may_stop_early = InputMayStopEarly(*node, may_stop_early);
  for (auto& input : inputs) {
    auto normalized = PreparePhysicalJoins(input, context.ForInput(*node), input_may_stop_early,
                                           trace, slot, shared_producer);
    changed = changed || normalized != input;
    input = std::move(normalized);
  }
  auto current = changed ? plan::WithInputs(*node, std::move(inputs)) : node;
  const auto* join = std::get_if<plan::JoinNode>(current.get());
  if (shared_producer && join != nullptr && join->probe_row_filter &&
      join->probe_row_filter->local) {
    // The chosen member represents several consumers. No single occurrence owns the producer.
    auto combined = *join;
    combined.probe_row_filter = join->probe_row_filter->global;
    current = std::make_shared<const plan::LogicalNode>(std::move(combined));
    join = std::get_if<plan::JoinNode>(current.get());
  }
  if (join != nullptr && join->build == plan::BuildSide::kLeft &&
      plan::Traits(join->kind).may_build_left && EmitsBuildRows(join->kind, join->build) &&
      // The preserved-build sink buffers a part's pairs before yielding its first row.
      ((join->kind == plan::JoinKind::kLeft && (join->keys.empty() || may_stop_early)) ||
       (PipelineScan(current, /*through_right_join=*/true) == nullptr &&
        !CanSharePreservedBuild(*join)))) {
    plan::JoinNode right = *join;
    right.build = plan::BuildSide::kRight;
    auto rebuilt = std::make_shared<const plan::LogicalNode>(std::move(right));
    if (WantsChoice(slot, "build_right", trace)) {
      std::string_view reason = "no_probe_pipeline";
      if (join->kind == plan::JoinKind::kLeft) {
        if (join->keys.empty()) {
          reason = "keyless_left";
        } else if (may_stop_early) {
          reason = "early_stop";
        }
      }
      if (trace != nullptr) {
        trace->Decision(
            "physical", "build_right", plan::TraceOutcome::kApplied, reason,
            {{"node_id", trace->NodeId(node)}, {"replacement_id", trace->NodeId(rebuilt)}});
      } else {
        TraceChoice(slot, "physical", "build_right", plan::TraceOutcome::kApplied, reason,
                    {{"kind", std::to_underlying(join->kind)}});
      }
    }
    return rebuilt;
  }
  if (join != nullptr && WantsChoice(slot, "keep_build", trace)) {
    std::string_view reason = "probe_pipeline";
    if (join->build == plan::BuildSide::kRight) {
      reason = "already_right";
    } else if (!plan::Traits(join->kind).may_build_left) {
      reason = "fixed_side";
    } else if (!EmitsBuildRows(join->kind, join->build)) {
      reason = "streams_probe";
    } else if (join->kind == plan::JoinKind::kLeft &&
               std::holds_alternative<plan::GroupAggregateNode>(*join->right)) {
      reason = "count_membership";
    }
    if (trace != nullptr) {
      trace->Decision("physical", "keep_build", plan::TraceOutcome::kUnchanged, reason,
                      {{"node_id", trace->NodeId(node)},
                       {"kind", std::to_underlying(join->kind)},
                       {"build_left", join->build == plan::BuildSide::kLeft}});
    } else {
      TraceChoice(slot, "physical", "keep_build", plan::TraceOutcome::kUnchanged, reason,
                  {{"kind", std::to_underlying(join->kind)},
                   {"build_left", join->build == plan::BuildSide::kLeft}});
    }
  }
  // Downstream filters can inspect masked rows, and a LIMIT can expose batch boundaries.
  if (const auto* filter = std::get_if<plan::FilterNode>(current.get())) {
    const bool record = WantsChoice(slot, "filter_grouped_probe", trace);
    std::string_view refusal = "preserve_batches";
    auto pushed = context.CanMove()
                      ? plan::FilterGroupedProbe(*filter, plan::GroupedProbeFilterMode::kPhysical,
                                                 record ? &refusal : nullptr)
                      : nullptr;
    if (record) {
      const auto outcome = pushed ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected;
      const auto reason = pushed ? "movable" : refusal;
      if (trace != nullptr) {
        trace->Decision("physical", "filter_grouped_probe", outcome, reason,
                        {{"node_id", trace->NodeId(node)},
                         {"replacement_id", trace->NodeId(pushed)},
                         {"predicates", filter->predicates.size()}});
      } else {
        TraceChoice(slot, "physical", "filter_grouped_probe", outcome, reason,
                    {{"predicates", filter->predicates.size()}});
      }
    }
    if (pushed) {
      return pushed;
    }
  }
  return current;
}

// The predicates of the Filters directly on the scan of the part pipeline whose top is `node`
// (below any other node of it: a Compute, a Project, a join): their columns are the scan's output
// columns. A Filter above a join reads the join's columns, so it is never one of them.
std::vector<plan::Predicate> FiltersOnScan(const plan::LogicalNodePtr& node) {
  std::vector<const plan::LogicalNode*> chain;  // top to scan
  for (const plan::LogicalNode* n = node.get(); n != nullptr; n = PipelineInput(*n)) {
    chain.push_back(n);
  }
  std::vector<plan::Predicate> predicates;
  for (std::size_t i = chain.size(); i-- > 1;) {  // from just above the scan up
    const auto* filter = std::get_if<plan::FilterNode>(chain[i - 1]);
    if (filter == nullptr) {
      break;
    }
    predicates.insert(predicates.end(), filter->predicates.begin(), filter->predicates.end());
  }
  return predicates;
}

// The table field of `key`'s column, for a top-N whose part pipeline's top is `node`: the field a
// part's statistics of that key live under (exec::PartMayBeat), or empty when there are none to
// read.
//
// The pipeline must be the scan itself or nothing but Filters over it -- every node from its top
// down to the scan -- exactly as FiltersOnScan requires, and for the same reason: a Filter keeps
// its input's columns, so the key's index is still the scan's output column. Every other node moves
// them. A Compute appends, a Project may reorder or drop, and a join prepends the columns of the
// input it does not probe, so above a build-on-the-left join the key's index is the probe's
// position plus the build's width. Taking `scan->fields[index]` there reads another column's
// statistics and prunes parts that hold the answer, so none of them may qualify.
//
// The key's type must be one part statistics exist for as well (ParquetTable::part_stats keeps them
// for the integer types and DATE, and for nothing else). A VARCHAR or DOUBLE key would read no
// statistics and prune nothing, so the top-N does not take the bound's cost for it either.
std::optional<int> LeadingKeyField(const plan::LogicalNodePtr& node, const plan::SortKey& key) {
  const plan::ScanNode* scan = PipelineScan(node);
  // A DECIMAL key is admitted as well (ADR 0021's part-statistics item): its bound and the
  // statistics it is compared with are the same column's unscaled values, so no scale enters.
  if (scan == nullptr || key.column.index < 0 || !plan::HasComparableStatistics(key.column.type)) {
    return std::nullopt;
  }
  std::vector<const plan::LogicalNode*> chain;  // the top down to the scan
  for (const plan::LogicalNode* n = node.get(); n != nullptr; n = PipelineInput(*n)) {
    chain.push_back(n);
  }
  for (std::size_t i = 0; i + 1 < chain.size(); ++i) {  // the top included, the scan not
    if (!std::holds_alternative<plan::FilterNode>(*chain[i])) {
      return std::nullopt;
    }
  }
  if (std::cmp_greater_equal(key.column.index, scan->fields.size())) {
    return std::nullopt;
  }
  return scan->fields[static_cast<std::size_t>(key.column.index)];
}

// A join as a hash join runs it: its probe and build inputs, and their keys (a key's left column is
// on the left input, its right column on the right one; a one-row join has none).
struct JoinShape {
  plan::LogicalNodePtr probe;
  plan::LogicalNodePtr build;
  std::vector<int> probe_keys;                // columns of the probe input's output
  std::vector<plan::BoundColumn> build_keys;  // columns of the build input's output
  std::vector<bool> null_equal;               // per key: JoinKey::null_equal
};

// Invalid, never unsupported, for what a correct plan never holds, in this order: a missing input;
// a one-row join with keys or residuals; any other kind without keys; a null-aware
// anti join of other than one key, with residuals or with a NULL-equal key; a residual that is
// missing or not BOOLEAN; a key whose two columns differ in type (the binder casts them to one
// type); a DOUBLE or BOOLEAN key (E1's table takes neither: such an equality is a residual).
// Checked before any profile line names the join by its EXPLAIN text, which reads every residual.
// The columns of its keys and residuals are checked against its inputs once their operators are
// made (JoinBuildSpec::Make, HashJoinOperator::Make): Invalid too.
arrow::Result<JoinShape> ShapeOf(const plan::JoinNode& join) {
  if (join.left == nullptr || join.right == nullptr) {
    return arrow::Status::Invalid("a join without its inputs");
  }
  const std::string_view kind = plan::ToString(join.kind);
  const plan::JoinKindTraits traits = plan::Traits(join.kind);
  if (traits.one_row) {
    if (!join.keys.empty() || !join.residual.empty()) {
      return arrow::Status::Invalid("a ONE-ROW join with keys or residuals");
    }
  } else if (join.keys.empty() && !traits.nested_loop) {
    // A nested loop may have no keys (ADR 0040); no other kind may.
    return arrow::Status::Invalid("a ", kind, " hash join without keys");
  }
  if (traits.null_aware && (join.keys.size() != 1 || !join.residual.empty())) {
    return arrow::Status::Invalid("a ", kind, " join of ", join.keys.size(), " keys and ",
                                  join.residual.size(), " residuals");
  }
  if (traits.null_aware && join.keys.front().null_equal) {
    return arrow::Status::Invalid("a ", kind, " join with a NULL-equal key");
  }
  if (std::ranges::any_of(join.residual,
                          [](const plan::ExprPtr& residual) { return residual == nullptr; })) {
    return arrow::Status::Invalid("a join residual that is missing");
  }
  if (std::ranges::any_of(join.residual, [](const plan::ExprPtr& residual) {
        return residual->type != plan::LogicalType::kBoolean;
      })) {
    return arrow::Status::Invalid("a join residual that is not BOOLEAN");
  }
  const bool build_left = join.build == plan::BuildSide::kLeft;
  JoinShape shape{.probe = build_left ? join.right : join.left,
                  .build = build_left ? join.left : join.right,
                  .probe_keys = {},
                  .build_keys = {},
                  .null_equal = {}};
  for (const plan::JoinKey& key : join.keys) {
    if (key.left.type != key.right.type) {
      return arrow::Status::Invalid("a join key of two types: ", plan::ToString(key.left.type),
                                    " and ", plan::ToString(key.right.type));
    }
    if (key.left.type == plan::LogicalType::kDouble ||
        key.left.type == plan::LogicalType::kBoolean) {
      return arrow::Status::Invalid("a hash join key of type ", plan::ToString(key.left.type));
    }
    shape.probe_keys.push_back((build_left ? key.right : key.left).index);
    shape.build_keys.push_back(build_left ? key.left : key.right);
    shape.null_equal.push_back(key.null_equal);
  }
  return shape;
}

struct DictionaryGroupKey {
  const plan::JoinNode* join;
  int build_column;
  int group_column;
  std::shared_ptr<GroupKeyDictionary> dictionary;
  std::vector<int> tuple_build_columns;
  std::vector<int> tuple_group_columns;
  std::shared_ptr<EncodedLookupCache> cache;
  std::optional<int64_t> lookup_rows;
  bool last_lookup = false;
};

enum class DictionaryMode { kScalar, kAllowTuple, kRollup };

// Encode a lookup payload used only as a group key. Interning on the build preserves equality
// across join keys with the same label, and the join still probes with its original key.
std::optional<DictionaryGroupKey> FindDictionaryGroupKey(std::span<const plan::BoundColumn> keys,
                                                         const plan::ScanNode& fact,
                                                         const plan::JoinNode& lookup,
                                                         std::span<const int> other_reads,
                                                         DictionaryMode mode, int probe_offset,
                                                         ProfileNode* slot) {
  const bool allow_tuples = mode != DictionaryMode::kScalar;
  const auto reject = [&](std::string_view reason, int64_t key = -1) {
    TraceChoice(slot, "physical", "dictionary_key", plan::TraceOutcome::kRejected, reason,
                {{"probe_offset", probe_offset},
                 {"build_left", lookup.build == plan::BuildSide::kLeft},
                 {"key", key}});
    return std::nullopt;
  };
  if (lookup.verify_dimension_business_field) {
    return reject("guarded_lookup");
  }
  const bool build_left = lookup.build == plan::BuildSide::kLeft;
  const bool allow_scalar = !build_left && probe_offset == 0;
  if (!allow_scalar && !allow_tuples) {
    return reject("unsupported_side");
  }
  const auto& build = build_left ? lookup.left : lookup.right;
  const auto& probe = build_left ? lookup.right : lookup.left;
  const auto* build_scan = PipelineScan(build, false, slot);
  if (build_scan == nullptr) {
    return reject("opaque_lookup");
  }
  for (const auto* n = build.get(); n != nullptr; n = PipelineInput(*n)) {
    if (std::holds_alternative<plan::JoinNode>(*n)) {
      return reject("joined_lookup");
    }
  }
  const auto* period = std::get_if<plan::JoinNode>(probe.get());
  const auto rows = build_scan->table->exact_row_count();
  constexpr int64_t kMaxPeriodDictionaryRows = 1'000'000;
  constexpr int64_t kMaxLookupDictionaryRows = 1024;
  const int64_t limit = period != nullptr && period->routes_periods ? kMaxPeriodDictionaryRows
                                                                    : kMaxLookupDictionaryRows;
  const auto cap = allow_tuples ? kMaxPeriodDictionaryRows : limit;
  if (!rows || *rows <= 0 || *rows > cap) {
    TraceChoice(slot, "physical", "dictionary_key", plan::TraceOutcome::kRejected, "row_limit",
                {{"lookup_rows", rows.value_or(-1)}, {"limit", cap}});
    return std::nullopt;
  }
  const auto fact_rows = fact.table->exact_row_count();
  if (*rows > fact_rows.value_or(0) / 8) {
    TraceChoice(slot, "physical", "dictionary_key", plan::TraceOutcome::kRejected, "fact_share",
                {{"lookup_rows", *rows}, {"fact_rows", fact_rows.value_or(-1)}, {"share", 8}});
    return std::nullopt;
  }
  const auto build_ids = plan::OutputIds(*build);
  const int build_offset =
      probe_offset + (build_left ? 0 : Narrow<int>(plan::OutputIds(*probe).size()));
  const auto& join_key = lookup.keys.front();
  const int build_key = (build_left ? join_key.left : join_key.right).index;
  std::optional<DictionaryGroupKey> result;
  for (std::size_t i = 0; i < keys.size(); ++i) {
    const auto& key = keys[i];
    const auto field = std::ranges::find(build_ids, key.id);
    if (key.type != plan::LogicalType::kVarchar || key.id == plan::kNoColumnId ||
        field == build_ids.end()) {
      continue;
    }
    const int build_column = Narrow<int>(field - build_ids.begin());
    if (!allow_tuples && result) {
      return reject("multiple_labels", Narrow<int64_t>(i));
    }
    if (build_key == build_column) {
      return reject("join_key", Narrow<int64_t>(i));
    }
    if (key.index < build_offset || key.index - build_offset != build_column) {
      return reject("position_mismatch", Narrow<int64_t>(i));
    }
    if (std::ranges::contains(other_reads, key.index)) {
      return reject("other_reader", Narrow<int64_t>(i));
    }
    if (!result) {
      result = DictionaryGroupKey{
          .join = &lookup, .build_column = build_column, .group_column = Narrow<int>(i)};
    }
    if (allow_tuples) {
      if (std::ranges::contains(result->tuple_build_columns, build_column)) {
        return reject("repeated_column", Narrow<int64_t>(i));
      }
      result->tuple_build_columns.push_back(build_column);
      result->tuple_group_columns.push_back(Narrow<int>(i));
    }
  }
  if (allow_tuples && result && result->tuple_build_columns.size() < 2) {
    if (!allow_scalar || *rows > limit) {
      return reject("scalar_limit");
    }
    result->tuple_build_columns.clear();
    result->tuple_group_columns.clear();
  }
  if (!result) {
    return reject("no_lookup_label");
  }
  if (mode == DictionaryMode::kRollup) {
    if (result->tuple_group_columns.size() != keys.size()) {
      return reject("incomplete_tuple");
    }
    result->lookup_rows = rows;
  }
  TraceChoice(slot, "physical", "dictionary_key", plan::TraceOutcome::kApplied,
              result->tuple_group_columns.empty() ? "label" : "tuple",
              {{"lookup_rows", *rows},
               {"limit", limit},
               {"tuple_limit", cap},
               {"fact_rows", fact_rows.value_or(-1)},
               {"share", 8},
               {"build_column", result->build_column},
               {"group_column", result->group_column},
               {"tuple_columns", result->tuple_group_columns.size()}});
  result->dictionary = std::make_shared<GroupKeyDictionary>();
  return result;
}

// A rollup needs a single dictionary for the complete finest key. The direct inner join
// ensures that no unmatched row can introduce a second representation of an all-NULL tuple.
std::vector<DictionaryGroupKey> RollupLookup(const plan::GroupingSetsNode& node,
                                             const plan::ScanNode& fact,
                                             std::span<const plan::SortKey> order,
                                             ProfileNode* slot) {
  const auto* join = std::get_if<plan::JoinNode>(node.input.get());
  // A nested family has at most one distinct set of each size. Leave longer lists (including
  // large cubes and duplicate-heavy rollups) to the usual shape analysis at Open.
  if (join == nullptr || join->kind != plan::JoinKind::kInner || join->keys.size() != 1 ||
      !join->residual.empty() || node.keys.size() < 2 || order.size() < node.keys.size() ||
      node.sets.size() < 3 || node.sets.size() > node.keys.size() + 1 ||
      !MergesExactly(node.keys, node.aggregates)) {
    return {};
  }
  // Tuple IDs change the hash order within each set. Require a sort that distinguishes
  // every group in a set, so a retry with ordinary keys cannot change an outer sum or
  // which rows survive a limit. Ties across sets retain their original set order.
  for (std::size_t i = 0; i < node.keys.size(); ++i) {
    if (std::ranges::none_of(
            order, [i](const plan::SortKey& key) { return std::cmp_equal(key.column.index, i); })) {
      return {};
    }
  }
  std::vector<int> reads;
  for (const auto& call : node.aggregates) {
    if (call.arg) {
      reads.push_back(call.arg->index);
    }
  }
  auto key = FindDictionaryGroupKey(node.keys, fact, *join, reads, DictionaryMode::kRollup,
                                    /*probe_offset=*/0, slot);
  if (!key) {
    return {};
  }
  const auto shape = PlanGroupingSets(node.sets, true);
  if (shape.rollup.empty() || shape.sets[shape.rollup.front().parent].size() != node.keys.size()) {
    TraceChoice(slot, "physical", "dictionary_group", plan::TraceOutcome::kRejected,
                "requires_rollup");
    return {};
  }
  TraceChoice(slot, "physical", "dictionary_group", plan::TraceOutcome::kApplied, "rollup",
              {{"tuple_columns", node.keys.size()}});
  return {std::move(*key)};
}

struct SetInputPipeline {
  plan::LogicalNodePtr node;
  const plan::ScanNode* scan;
  std::vector<int> columns;
  std::span<const plan::BoundColumn> output;
};

bool IsDistinctIntersection(std::span<const plan::SetTerm> formula) {
  return std::ranges::all_of(formula, [](const auto& term) {
    return term.kind == plan::SetTermKind::kInput || term.kind == plan::SetTermKind::kIntersect;
  });
}

std::vector<DictionaryGroupKey> SharedSetLookupKeys(
    std::span<const SetInputPipeline> inputs, const std::shared_ptr<EncodedLookupCache>& cache,
    const std::shared_ptr<GroupKeyDictionary>& dictionary, ProfileNode* slot) {
  constexpr int64_t kMaxLookupRows = 4'000'000;
  const plan::ScanNode* shared_scan = nullptr;
  int64_t lookup_rows = 0;
  std::vector<DictionaryGroupKey> result;
  const auto reject = [&](std::string_view reason) {
    TraceChoice(
        slot, "physical", "set_dictionary", plan::TraceOutcome::kRejected, reason,
        {{"input", result.size()}, {"lookup_rows", lookup_rows}, {"limit", kMaxLookupRows}});
    return std::vector<DictionaryGroupKey>{};
  };
  for (const auto& input : inputs) {
    if (input.scan == nullptr) {
      return reject("no_pipeline");
    }
    const auto* project = std::get_if<plan::ProjectNode>(input.node.get());
    const auto* join =
        std::get_if<plan::JoinNode>(project == nullptr ? input.node.get() : project->input.get());
    if (join == nullptr || join->kind != plan::JoinKind::kInner ||
        join->build != plan::BuildSide::kRight || join->keys.size() != 1 ||
        !join->residual.empty() || join->verify_dimension_business_field || join->build_row_limit ||
        join->routes_periods || join->prepare_probe_build_first) {
      return reject("join_shape");
    }
    const auto* scan = std::get_if<plan::ScanNode>(join->right.get());
    if (scan == nullptr || scan->table == nullptr ||
        (shared_scan != nullptr &&
         (scan->table != shared_scan->table || scan->fields != shared_scan->fields))) {
      return reject("different_lookup");
    }
    if (shared_scan == nullptr) {
      shared_scan = scan;
      const auto rows = scan->table->exact_row_count();
      lookup_rows = rows.value_or(-1);
      if (lookup_rows <= 0 || lookup_rows > kMaxLookupRows) {
        return reject("row_limit");
      }
    }
    const auto fact_rows = input.scan->table->exact_row_count();
    if (lookup_rows > fact_rows.value_or(0) / 8) {
      TraceChoice(slot, "physical", "set_dictionary", plan::TraceOutcome::kRejected, "fact_share",
                  {{"input", result.size()},
                   {"lookup_rows", lookup_rows},
                   {"fact_rows", fact_rows.value_or(-1)},
                   {"share", 8}});
      return {};
    }
    const auto probe_width = Narrow<int>(plan::OutputIds(*join->left).size());
    const auto schema = scan->table->schema();
    if (!schema || std::ranges::any_of(scan->fields, [&](int field) {
          return field < 0 || field >= schema->num_fields();
        })) {
      return reject("invalid_schema");
    }
    DictionaryGroupKey key{.join = join,
                           .build_column = 0,
                           .group_column = 0,
                           .dictionary = dictionary,
                           .cache = cache,
                           .lookup_rows = lookup_rows,
                           .last_lookup = result.size() + 1 == inputs.size()};
    for (std::size_t k = 0; k < input.columns.size(); ++k) {
      const int output = input.columns[k];
      if (output < 0 ||
          (project != nullptr && std::cmp_greater_equal(output, project->columns.size()))) {
        return reject("invalid_projection");
      }
      const int column =
          project == nullptr ? output : project->columns[static_cast<std::size_t>(output)].index;
      if (column < probe_width) {
        continue;
      }
      const int build_column = column - probe_width;
      if (std::cmp_greater_equal(build_column, scan->fields.size())) {
        continue;
      }
      const auto& field_type =
          schema->field(scan->fields[static_cast<std::size_t>(build_column)])->type();
      const auto type = field_type->id();
      if (type != arrow::Type::BINARY && (dictionary == nullptr || !arrow::is_integer(type))) {
        continue;
      }
      if (build_column == join->keys.front().right.index ||
          std::ranges::contains(key.tuple_build_columns, build_column)) {
        return reject("key_conflict");
      }
      // The encoded set schema drops these fields. Check their original types before encoding.
      const auto output_type = plan::ToArrow(input.output[k].type);
      if (output_type == nullptr || !field_type->Equals(*output_type)) {
        return reject("type_mismatch");
      }
      key.tuple_build_columns.push_back(build_column);
      key.tuple_group_columns.push_back(Narrow<int>(k));
    }
    if (key.tuple_build_columns.size() < 2 ||
        (!result.empty() && (key.tuple_build_columns != result.front().tuple_build_columns ||
                             key.tuple_group_columns != result.front().tuple_group_columns))) {
      return reject(key.tuple_build_columns.size() < 2 ? "too_few_labels" : "tuple_mismatch");
    }
    TraceChoice(slot, "physical", "set_dictionary", plan::TraceOutcome::kApplied,
                "compatible_input",
                {{"input", result.size()},
                 {"lookup_rows", lookup_rows},
                 {"limit", kMaxLookupRows},
                 {"fact_rows", fact_rows.value_or(-1)},
                 {"share", 8},
                 {"tuple_columns", key.tuple_build_columns.size()}});
    result.push_back(std::move(key));
  }
  return result;
}

// Track positions in the aggregate's input as we descend the probe chain. Each left build
// adds a prefix to the probe's columns. Join keys and aggregate expressions stay unencoded.
std::vector<DictionaryGroupKey> FindDictionaryGroupKeys(const plan::GroupAggregateNode& group,
                                                        const plan::ScanNode& fact,
                                                        bool allow_tuples, ProfileNode* slot) {
  if (group.aggregates.empty() || !std::ranges::all_of(group.aggregates, [](const auto& call) {
        return call.kind == plan::AggKind::kSum;
      })) {
    TraceChoice(slot, "physical", "dictionary_group", plan::TraceOutcome::kRejected,
                "requires_sums");
    return {};
  }
  const bool tuples_offered = allow_tuples;
  allow_tuples = allow_tuples && std::ranges::all_of(group.aggregates, [](const auto& call) {
                   if (!call.arg) {
                     return false;
                   }
                   const auto type = call.arg->type;
                   return (plan::IsInteger(type) && type != plan::LogicalType::kHugeInt) ||
                          (type == plan::LogicalType::kDecimal &&
                           type.width() <= plan::LogicalType::kMaxNarrowDecimalWidth);
                 });
  const auto* compute = std::get_if<plan::ComputeNode>(group.input.get());
  std::vector<int> reads;
  if (compute != nullptr) {
    for (const auto& expr : compute->exprs) {
      plan::CollectColumns(*expr, reads);
    }
  }
  for (const auto& call : group.aggregates) {
    if (call.arg) {
      reads.push_back(call.arg->index);
    }
  }
  std::vector<DictionaryGroupKey> result;
  std::vector<DictionaryGroupKey> tuples;
  int probe_offset = 0;
  const auto* next = (compute == nullptr ? group.input : compute->input).get();
  while (const auto* join = std::get_if<plan::JoinNode>(next)) {
    if (join->kind != plan::JoinKind::kInner || join->keys.size() != 1 || !join->residual.empty() ||
        join->left == nullptr || join->right == nullptr) {
      TraceChoice(slot, "physical", "dictionary_key", plan::TraceOutcome::kRejected, "join_shape",
                  {{"kind", std::to_underlying(join->kind)},
                   {"keys", join->keys.size()},
                   {"residuals", join->residual.size()}});
      break;
    }
    const auto mode = allow_tuples ? DictionaryMode::kAllowTuple : DictionaryMode::kScalar;
    if (auto key =
            FindDictionaryGroupKey(group.keys, fact, *join, reads, mode, probe_offset, slot)) {
      if (!key->tuple_build_columns.empty()) {
        tuples.push_back(std::move(*key));
      } else {
        result.push_back(std::move(*key));
      }
    }
    if (join->build == plan::BuildSide::kLeft) {
      if (!allow_tuples) {
        break;
      }
      probe_offset += Narrow<int>(plan::OutputIds(*join->left).size());
      reads.push_back(probe_offset + join->keys.front().right.index);
      next = join->right.get();
    } else {
      reads.push_back(probe_offset + join->keys.front().left.index);
      next = join->left.get();
    }
  }
  const bool found = !result.empty() || !tuples.empty();
  const std::string_view mode = result.empty() ? "tuples" : "scalar_labels";
  TraceChoice(slot, "physical", "dictionary_group",
              found ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected,
              found ? mode : "no_dictionary",
              {{"labels", result.size()},
               {"tuples", tuples.size()},
               {"tuples_offered", tuples_offered},
               {"tuples_allowed", allow_tuples}});
  if (result.empty()) {
    return tuples;
  }
  return result;
}

std::vector<int> LiveGroupedComputeInput(const plan::GroupAggregateNode& group,
                                         const plan::ComputeNode& compute) {
  const int width = Narrow<int>(plan::OutputIds(*compute.input).size());
  std::vector<int> live;
  for (const auto& expr : compute.exprs) {
    plan::CollectColumns(*expr, live);
  }
  for (const auto& key : group.keys) {
    if (key.index < width) {
      live.push_back(key.index);
    }
  }
  for (const auto& call : group.aggregates) {
    if (call.arg && call.arg->index < width) {
      live.push_back(call.arg->index);
    }
  }
  std::ranges::sort(live);
  live.erase(std::ranges::unique(live).begin(), live.end());
  if (live.empty() || live.front() < 0 || live.back() >= width ||
      std::cmp_equal(live.size(), width)) {
    return {};
  }
  return live;
}

// The pipelines of the parts a part pipeline reads: every part of the scan's table but those its
// filters rule out by their statistics (part_pruning.h), in part order, numbered 0 .. count - 1.
struct Parts {
  PartPipeline pipeline;
  int64_t count = 0;
  std::shared_ptr<const std::vector<int64_t>> kept;  // the table part of each part number
  // The first parts that hold kTwoLevelSampleRows rows by the table's part_rows (all of them if
  // they hold fewer): chosen from metadata, so never by the number of threads.
  int64_t sample = 0;
  // The builds of the joins the pipeline probes; nullptr when it probes none.
  std::shared_ptr<const PipelineBuilds> builds;
};

arrow::Result<Parts> PartsOf(const plan::LogicalNodePtr& node, const plan::ScanNode& scan,
                             ProfileNode* consumer = nullptr,
                             const std::shared_ptr<const LateScan>& late = nullptr,
                             const AggregateFilter* above = nullptr,
                             std::optional<int> grouped_lookup = std::nullopt,
                             std::span<const DictionaryGroupKey> dictionary_keys = {},
                             const plan::ComputeNode* compact_compute = nullptr,
                             std::vector<int> live_compute_input = {},
                             const std::shared_ptr<JoinBuild>& shared_top = {});

// Part bounds can rule out disorder between parts, but say nothing about the order within a
// part. The operator checks that order and combines equal keys across boundaries before HAVING.
bool OrderedSumParts(const plan::ScanNode& scan, const plan::BoundColumn& key,
                     const plan::BoundColumn& value) {
  if (scan.table == nullptr) {
    return false;
  }
  const auto matches = [&](const plan::BoundColumn& column) {
    const auto index = TryNarrow<std::size_t>(column.index);
    if (!index || *index >= scan.fields.size()) {
      return false;
    }
    const int field = scan.fields[*index];
    const auto& schema = scan.table->schema();
    return field >= 0 && field < schema->num_fields() &&
           schema->field(field)->type()->Equals(plan::ToArrow(column.type));
  };
  if (!matches(key) || !matches(value)) {
    return false;
  }
  const int field = scan.fields[Narrow<std::size_t>(key.index)];
  Int128 previous = std::numeric_limits<int64_t>::min();
  Int128 rows = 0;
  const int64_t parts = scan.table->num_parts();
  for (int64_t part = 0; part < parts; ++part) {
    const auto stats = scan.table->part_stats(part, field);
    if (!stats || stats->rows <= 0 || stats->null_count != 0 || !stats->min || !stats->max ||
        *stats->min < previous || *stats->max < *stats->min ||
        *stats->max > std::numeric_limits<int64_t>::max()) {
      return false;
    }
    previous = *stats->max;
    rows += stats->rows;
  }
  // With at most INT64_MAX inputs, a sum of signed 64-bit values fits in Int128 in any order.
  return rows > 0 && rows <= std::numeric_limits<int64_t>::max();
}

// Only membership observes these groups. A right-built SEMI emits the probe rows, so no
// consumer can observe the order in which the grouping operator returns the build keys.
// An exact outer-key restriction keeps the same build as an ordinary SEMI.
const plan::GroupAggregateNode* OrderedMembershipSum(const plan::JoinNode& join) {
  using plan::LogicalType;
  using Restriction = plan::JoinNode::Restriction;
  if (join.kind != plan::JoinKind::kSemi || join.build != plan::BuildSide::kRight ||
      join.keys.size() != 1 || join.keys.front().null_equal || !join.residual.empty() ||
      join.keys.front().right.index != 0 || join.keys.front().right.type != LogicalType::kBigInt ||
      (join.outer_key_restriction != Restriction::kNone &&
       join.outer_key_restriction != Restriction::kExact) ||
      join.verify_dimension_business_field || join.prepare_probe_build_first ||
      join.shared_group_prefilter || join.routes_periods || join.build_row_limit) {
    return nullptr;
  }
  const auto* input = join.right.get();
  while (const auto* project = std::get_if<plan::ProjectNode>(input)) {
    if (project->columns.size() != 1 || !project->constants.empty() ||
        project->columns.front().index != 0 ||
        project->columns.front().type != LogicalType::kBigInt) {
      return nullptr;
    }
    input = project->input.get();
  }
  const auto* filter = std::get_if<plan::FilterNode>(input);
  if (input == join.right.get() || filter == nullptr || filter->predicates.size() != 1) {
    return nullptr;
  }
  const auto* group = std::get_if<plan::GroupAggregateNode>(filter->input.get());
  if (group == nullptr || group->keys.size() != 1 ||
      group->keys.front().type != LogicalType::kBigInt || group->aggregates.size() != 1) {
    return nullptr;
  }
  const auto& sum = group->aggregates.front();
  const auto& having = filter->predicates.front();
  if (sum.kind != plan::AggKind::kSum || !sum.arg ||
      having.kind != plan::Predicate::Kind::kCompare || !having.column ||
      having.column->index != 1 || having.column->type != sum.type ||
      !plan::CanSkipPredicate(having)) {
    return nullptr;
  }
  const auto type = sum.arg->type;
  const bool integer = type == LogicalType::kBigInt && sum.type == LogicalType::kHugeInt;
  const bool decimal =
      type == LogicalType::kDecimal && type.width() <= LogicalType::kMaxNarrowDecimalWidth &&
      sum.type == LogicalType::Decimal(LogicalType::kMaxDecimalWidth, type.scale());
  const auto* scan = std::get_if<plan::ScanNode>(group->input.get());
  if ((!integer && !decimal) || scan == nullptr ||
      !OrderedSumParts(*scan, group->keys.front(), *sum.arg)) {
    return nullptr;
  }
  return group;
}

// The build of a join of shape `shape`, profiled into `slot` (nullptr: not profiled): keyless for
// a one-row join, which keeps every column, and for a nested loop (ADR 0040), which keeps those
// read above or by its residuals. A build input that is a part pipeline is built from its parts,
// with the builds of its own joins, which the build prepares first; any other input's operator is
// drained.
arrow::Result<std::shared_ptr<JoinBuild>> MakeJoinBuild(
    const plan::JoinNode& join, const JoinShape& shape, ProfileNode* slot,
    const DictionaryGroupKey* dictionary_key = nullptr) {
  if (slot != nullptr) {
    slot->set_name("HashBuild");
    slot->set_detail(plan::ExplainNode(plan::LogicalNode(join)));
  }
  // A join that emits the build rows which did not match needs the rows whose keys are NULL kept:
  // those are unmatched by definition. One predicate decides it here, in the probe and in the sink
  // (EmitsUnmatchedBuildRows), and the probe refuses a build whose spec disagrees. Note the
  // fallback that rewrites a node with build=kRight runs before this, so the flag follows the side
  // the join really runs on, not the one the logical plan asked for.
  const bool keep_null_keys = EmitsUnmatchedBuildRows(join.kind, join.build);
  // Which of the build's columns it has to hold: the ones a node above the join reads, which Prune
  // recorded on the node, plus its keys (JoinBuildSpec::Make adds those itself). A column the join
  // carries but nothing above reads costs the build its bytes for the build's whole life, and a
  // large build of a wide input is where that is measured in gigabytes.
  //
  // Empty where the plan says nothing -- an unoptimized or hand-built plan, whose `needed_above` is
  // empty -- and then every column is held, as it always was.
  const auto retain_of = [&](const arrow::Schema& schema) {
    std::vector<bool> retain;
    if (join.needed_above.empty()) {
      TraceChoice(slot, "physical", "build_payload", plan::TraceOutcome::kSkipped,
                  "unknown_demand");
      return retain;
    }
    const std::vector<plan::ColumnId> ids = plan::OutputIds(*shape.build);
    if (ids.size() != static_cast<std::size_t>(schema.num_fields())) {
      TraceChoice(slot, "physical", "build_payload", plan::TraceOutcome::kSkipped, "width_mismatch",
                  {{"ids", ids.size()}, {"fields", schema.num_fields()}});
      return retain;  // the build's operator does not output its node's columns one for one
    }
    // **Verified, not trusted.** A column missing from `needed_above` reads as unneeded, so a set
    // that does not describe THIS join would drop a live column -- and the paths that gather a
    // build's output test `retains()` before they touch a chunk, so that would be a NULL in an
    // answer rather than the abort `ChunkColumns` can give. `CloneWithFreshIds` mints ids no
    // earlier pass can know, which is the shape to catch: if any recorded id is not one this join
    // outputs, the set is about some other node and nothing is dropped.
    const std::vector<plan::ColumnId> outputs = plan::OutputIds(plan::LogicalNode(join));
    for (const plan::ColumnId id : join.needed_above) {
      if (std::ranges::find(outputs, id) == outputs.end()) {
        TraceChoice(slot, "physical", "build_payload", plan::TraceOutcome::kSkipped, "foreign_id",
                    {{"column", std::to_underlying(id)}});
        return retain;
      }
    }
    retain.resize(ids.size());
    for (std::size_t i = 0; i < ids.size(); ++i) {
      retain[i] = std::ranges::binary_search(join.needed_above, ids[i]);
      if (retain[i] && WantsChoice(slot, "build_payload")) {
        TraceChoice(slot, "physical", "build_payload", plan::TraceOutcome::kApplied, "needed_above",
                    {{"field", i}, {"column", std::to_underlying(ids[i])}});
      }
    }
    // The join's own residual too, which `needed_above` excludes by construction: that set is what
    // a node ABOVE reads, and a residual is evaluated here. Matched by ID rather than by position:
    // `ResolvePositions` gives every residual column an id that occurs once in the two inputs'
    // outputs, so asking which of the BUILD's ids a conjunct reads needs neither the left input's
    // width (which the probe and build operators may not agree on) nor a test of which side builds.
    for (const plan::ExprPtr& conjunct : join.residual) {
      std::vector<plan::ColumnId> reads;
      plan::CollectColumnIds(*conjunct, reads);
      for (std::size_t i = 0; i < ids.size(); ++i) {
        if (!retain[i] && std::ranges::find(reads, ids[i]) != reads.end()) {
          retain[i] = true;
          TraceChoice(slot, "physical", "build_payload", plan::TraceOutcome::kApplied, "residual",
                      {{"field", i}, {"column", std::to_underlying(ids[i])}});
        }
      }
    }
    if (join.verify_dimension_business_field && *join.verify_dimension_business_field >= 0 &&
        *join.verify_dimension_business_field < schema.num_fields()) {
      retain[Narrow<std::size_t>(*join.verify_dimension_business_field)] = true;
      TraceChoice(slot, "physical", "build_payload", plan::TraceOutcome::kApplied,
                  "verify_dimension", {{"field", *join.verify_dimension_business_field}});
    }
    return retain;
  };
  const auto spec_of = [&](std::shared_ptr<arrow::Schema> schema,
                           const plan::LogicalNode* source = nullptr) {
    std::vector<bool> retain = retain_of(*schema);
    if (dictionary_key != nullptr && !dictionary_key->tuple_build_columns.empty()) {
      if (retain.empty()) {
        retain.resize(static_cast<std::size_t>(schema->num_fields()), true);
      }
      for (const int column : std::span(dictionary_key->tuple_build_columns).subspan(1)) {
        retain[static_cast<std::size_t>(column)] = false;
      }
    }
    if (plan::Traits(join.kind).one_row) {
      return JoinBuildSpec::Keyless(std::move(schema));
    }
    if (join.keys.empty()) {
      return JoinBuildSpec::Keyless(std::move(schema), std::move(retain));
    }
    return JoinBuildSpec::Make(std::move(schema), shape.build_keys, keep_null_keys,
                               std::move(retain), shape.null_equal, source);
  };
  const auto with_row_limit = [&](std::shared_ptr<JoinBuild> build, std::string_view source) {
    if (WantsChoice(slot, "build_payload") || WantsChoice(slot, "build_input")) {
      // Read the final spec. Key retention and tuple encoding can override column demand.
      const auto& spec = *build->spec();
      int retained = 0;
      for (int i = 0; i < spec.schema()->num_fields(); ++i) {
        if (spec.retains(i)) {
          ++retained;
        } else {
          TraceChoice(slot, "physical", "build_payload", plan::TraceOutcome::kSkipped, "dropped",
                      {{"field", i}});
        }
      }
      for (std::size_t i = 0; i < spec.keys().size(); ++i) {
        TraceChoice(slot, "physical", "build_payload", plan::TraceOutcome::kApplied, "key",
                    {{"field", spec.keys()[i].index}, {"null_equal", spec.null_equal(i)}});
      }
      TraceChoice(slot, "physical", "build_input", plan::TraceOutcome::kApplied, source,
                  {{"fields", spec.schema()->num_fields()},
                   {"retained", retained},
                   {"keys", spec.keys().size()},
                   {"keep_null_keys", spec.keep_null_keys()},
                   {"direct_candidate", spec.direct_candidate()},
                   {"build_left", join.build == plan::BuildSide::kLeft},
                   {"row_limit", join.build_row_limit.value_or(-1)}});
    }
    build->SetBuildRowLimit(join.build_row_limit);
    return build;
  };
  if (dictionary_key != nullptr) {
    ARROW_ASSIGN_OR_RAISE(
        auto input, Build(shape.build, std::nullopt, slot == nullptr ? nullptr : slot->Child(0)));
    if (!dictionary_key->tuple_build_columns.empty()) {
      std::unique_ptr<Operator> encoded = std::make_unique<EncodeLookupTuple>(
          std::move(input), dictionary_key->tuple_build_columns, dictionary_key->dictionary,
          dictionary_key->lookup_rows);
      if (dictionary_key->cache != nullptr) {
        encoded = std::make_unique<ReplayEncodedLookup>(std::move(encoded), dictionary_key->cache);
      }
      ARROW_ASSIGN_OR_RAISE(auto spec, spec_of(encoded->output_schema()));
      auto build =
          std::make_shared<JoinBuild>(std::move(spec), std::move(encoded), slot, join.kind);
      if (dictionary_key->cache != nullptr) {
        build->ShareLookup(dictionary_key->cache, dictionary_key->last_lookup);
      }
      return with_row_limit(std::move(build),
                            dictionary_key->cache == nullptr ? "encode_tuple" : "cached_tuple");
    }
    auto encoded = std::make_unique<EncodeLookupKey>(std::move(input), dictionary_key->build_column,
                                                     dictionary_key->dictionary);
    ARROW_RETURN_NOT_OK(encoded->Init());
    ARROW_ASSIGN_OR_RAISE(auto spec, spec_of(encoded->output_schema()));
    return with_row_limit(
        std::make_shared<JoinBuild>(std::move(spec), std::move(encoded), slot, join.kind),
        "encode_key");
  }
  if (const plan::ScanNode* scan = PipelineScan(shape.build, false, slot)) {
    ARROW_ASSIGN_OR_RAISE(Parts parts, PartsOf(shape.build, *scan, slot));
    ARROW_ASSIGN_OR_RAISE(auto sample, parts.pipeline(0));  // for the schema; never opened
    ARROW_ASSIGN_OR_RAISE(auto spec, spec_of(sample->output_schema()));
    return with_row_limit(std::make_shared<JoinBuild>(
                              std::move(spec), std::move(parts.pipeline), parts.count,
                              parts.builds == nullptr ? std::vector<std::shared_ptr<JoinBuild>>{}
                                                      : parts.builds->builds,
                              slot, join.kind, join.verify_dimension_business_field),
                          "gather_parts");
  }
  ARROW_ASSIGN_OR_RAISE(
      auto input,
      Build(shape.build, std::nullopt, slot == nullptr ? nullptr : slot->Child(0), nullptr, nullptr,
            nullptr, nullptr, false, {.ordered_sum = OrderedMembershipSum(join)}));
  ARROW_ASSIGN_OR_RAISE(auto spec, spec_of(input->output_schema(), shape.build.get()));
  return with_row_limit(
      std::make_shared<JoinBuild>(std::move(spec), std::move(input), slot, join.kind,
                                  join.verify_dimension_business_field),
      "drain_input");
}

// A direct lookup can act as a filter when only probe columns are needed. Check demand
// against both inputs here, once per pipeline. A stale or ambiguous ID gives up the hint.
bool ProbeOnlyLookup(const plan::JoinNode& join, const JoinBuildSpec& spec) {
  if (join.kind != plan::JoinKind::kInner || join.build != plan::BuildSide::kRight ||
      !join.residual.empty() || !spec.direct_candidate() || spec.any_null_equal() ||
      join.needed_above.empty() || join.routes_periods || join.verify_dimension_business_field ||
      join.prepare_probe_build_first || join.shared_group_prefilter || join.build_row_limit) {
    return false;
  }
  const auto probe = plan::OutputIds(*join.left);
  const auto build = plan::OutputIds(*join.right);
  return std::cmp_equal(build.size(), spec.schema()->num_fields()) &&
         std::ranges::all_of(join.needed_above, [&](plan::ColumnId id) {
           return id != plan::kNoColumnId && std::ranges::contains(probe, id) &&
                  !std::ranges::contains(build, id);
         });
}

// The builds of the joins in the part pipeline whose top is `top`, outermost first; nullptr when it
// has none. With the profile node of the operator that runs the pipeline (`consumer`), the k-th
// build is profiled into its child 1 + k (child 0 is the pipeline's).
arrow::Result<std::shared_ptr<const PipelineBuilds>> PipelineBuildsOf(
    const plan::LogicalNodePtr& top, ProfileNode* consumer, std::optional<int> grouped_lookup,
    std::span<const DictionaryGroupKey> dictionary_keys, const plan::ComputeNode* compact_compute,
    std::vector<int> live_compute_input, const std::shared_ptr<JoinBuild>& shared_top) {
  auto builds = std::make_shared<PipelineBuilds>();
  builds->grouped_lookup = grouped_lookup;
  builds->compact_compute = compact_compute;
  builds->live_compute_input = std::move(live_compute_input);
  for (const plan::LogicalNode* n = top.get(); n != nullptr; n = PipelineInput(*n)) {
    const auto* join = std::get_if<plan::JoinNode>(n);
    if (join == nullptr) {
      continue;
    }
    if (shared_top != nullptr && n == top.get()) {
      builds->joins.push_back(join);
      builds->builds.push_back(shared_top);
      TraceChoice(consumer, "physical", "build_order", plan::TraceOutcome::kApplied, "shared_top",
                  {{"build", 0}, {"kind", std::to_underlying(join->kind)}});
      continue;
    }
    ARROW_ASSIGN_OR_RAISE(const JoinShape shape, ShapeOf(*join));
    const auto dictionary = std::ranges::find(dictionary_keys, join, &DictionaryGroupKey::join);
    ARROW_ASSIGN_OR_RAISE(
        auto build,
        MakeJoinBuild(*join, shape,
                      consumer == nullptr ? nullptr
                                          : consumer->Child((shared_top == nullptr ? 1 : 0) +
                                                            builds->builds.size()),
                      dictionary == dictionary_keys.end() ? nullptr : &*dictionary));
    if (dictionary == dictionary_keys.end() && !(builds->joins.empty() && grouped_lookup) &&
        ProbeOnlyLookup(*join, *build->spec())) {
      builds->probe_only.push_back(join);
    }
    if (join->routes_periods) {
      build->EnablePeriodRouting();
    }
    builds->joins.push_back(join);
    builds->builds.push_back(std::move(build));
    const auto count = builds->joins.size();
    TraceChoice(consumer, "physical", "build_order", plan::TraceOutcome::kApplied, "hoisted",
                {{"build", count - 1},
                 {"kind", std::to_underlying(join->kind)},
                 {"routes_periods", join->routes_periods},
                 {"build_left", join->build == plan::BuildSide::kLeft}});
    if (count >= 2 && builds->joins[count - 2]->prepare_probe_build_first) {
      TraceChoice(consumer, "physical", "build_order", plan::TraceOutcome::kApplied, "probe_first",
                  {{"build", count - 2}, {"requires", count - 1}});
      builds->builds[count - 2]->SetProbeBuild(builds->builds.back());
    }
  }
  if (builds->builds.empty()) {
    return nullptr;
  }
  return builds;
}

// The most of a probe's rows a build may hold and still be worth filtering with (ADR 0029).
// Use the full scan's cardinality both when preparing the build and in CanFilterRows.
constexpr int64_t kFilterBuildShare = 16;

void PlanScanBitmaps(const plan::ScanNode& scan, const PipelineBuilds& builds,
                     std::span<const int64_t> kept);

// With a profile node of the operator that consumes the parts (`consumer`), the pipeline is
// profiled into its first child, once per part, the builds of its joins into the next ones, and
// the parts read and skipped are counted. With `late` (the late columns of the pipeline's scan and
// its row-id column), every part's scan is narrow (LateScan), numbered by the part's number.
arrow::Result<Parts> PartsOf(const plan::LogicalNodePtr& node, const plan::ScanNode& scan,
                             ProfileNode* consumer, const std::shared_ptr<const LateScan>& late,
                             const AggregateFilter* above, std::optional<int> grouped_lookup,
                             std::span<const DictionaryGroupKey> dictionary_keys,
                             const plan::ComputeNode* compact_compute,
                             std::vector<int> live_compute_input,
                             const std::shared_ptr<JoinBuild>& shared_top) {
  auto kept = std::make_shared<const std::vector<int64_t>>(
      KeptParts(*scan.table, scan.fields, FiltersOnScan(node), consumer));
  // Copy the offer into the factory. A schema sample with no surviving parts
  // must not request a filter that no scan will use.
  const std::optional<AggregateFilter> inherited =
      above == nullptr || kept->empty() ? std::nullopt : std::optional<AggregateFilter>(*above);
  const auto count = static_cast<int64_t>(kept->size());
  ProfileNode* pipeline = consumer == nullptr ? nullptr : consumer->Child(0);
  if (consumer != nullptr) {
    pipeline->set_per_part(true);
    consumer->Max("parts", MetricUnit::kCount, count);
    consumer->Max("skipped", MetricUnit::kCount, scan.table->num_parts() - count);
  }
  ARROW_ASSIGN_OR_RAISE(
      std::shared_ptr<const PipelineBuilds> builds,
      PipelineBuildsOf(node, consumer, grouped_lookup, dictionary_keys, compact_compute,
                       std::move(live_compute_input), shared_top));
  if (builds != nullptr && late == nullptr && above == nullptr && shared_top == nullptr &&
      dictionary_keys.empty()) {
    // Both ordinary and narrow row filters check this limit before considering
    // the key layout. Shared builds can have other readers with a larger probe.
    if (const auto rows = scan.table->exact_row_count(); rows && *rows >= 0) {
      for (const auto& build : builds->builds) {
        if (build->kind() == plan::JoinKind::kInner) {
          build->SetMaxBloomRows(*rows / kFilterBuildShare);
        }
      }
    }
    PlanScanBitmaps(scan, *builds, *kept);
  }
  int64_t sample = 0;
  int64_t rows = 0;
  while (sample < count && rows < kTwoLevelSampleRows) {
    rows += scan.table->part_rows((*kept)[static_cast<std::size_t>(sample)]).value_or(0);
    ++sample;
  }
  return Parts{.pipeline =
                   [node, kept, pipeline, late, builds, inherited](int64_t i) {
                     // Past the kept parts only for the schema sample, which is never opened.
                     const int64_t part =
                         std::cmp_less(i, kept->size()) ? (*kept)[static_cast<std::size_t>(i)] : i;
                     if (late == nullptr) {
                       return Build(node, part, pipeline, nullptr, nullptr, builds.get(),
                                    inherited.has_value() ? &*inherited : nullptr);
                     }
                     LateScan numbered = *late;
                     numbered.ordinal = i;
                     return Build(node, part, pipeline, &numbered, nullptr, builds.get());
                   },
               .count = count,
               .kept = kept,
               .sample = sample,
               .builds = std::move(builds)};
}

// The sink of a part pipeline as it runs: the sink itself when the pipeline probes no build, else
// the operator that prepares its builds before the sink runs a part, and releases them once its
// parts are done (BuildsFirstOperator). The sink adds its own metrics to `slot` either way.
std::unique_ptr<Operator> WithBuilds(std::unique_ptr<PartSink> sink,
                                     const std::shared_ptr<const PipelineBuilds>& builds,
                                     ProfileNode* slot) {
  if (builds == nullptr) {
    return sink;
  }
  sink->set_profile(slot);  // Profiled() profiles the operator returned, which is not the sink
  return std::make_unique<BuildsFirstOperator>(std::move(sink), builds->builds);
}

// A part pipeline's batches in part order. Its sink may cap selected rows for a LIMIT or remove
// repeated keys for a membership-only set operation.
OperatorResult BuildPartUnion(const plan::LogicalNodePtr& node, const plan::ScanNode& scan,
                              std::optional<int64_t> row_cap, ProfileNode* slot,
                              const AggregateFilter* above = nullptr,
                              std::vector<int> distinct_keys = {},
                              std::span<const DictionaryGroupKey> dictionary_keys = {},
                              bool collect_tuple_ids = false,
                              std::shared_ptr<arrow::Schema>* source_schema = nullptr) {
  if (slot != nullptr) {
    slot->set_name("PartUnion");
    if (collect_tuple_ids) {
      slot->set_detail("distinct tuple IDs in part order");
    } else if (!distinct_keys.empty()) {
      slot->set_detail("in part order, adaptive set-key deduplication");
    } else {
      slot->set_detail(row_cap.has_value() ? std::format("at most {} rows per part", *row_cap)
                                           : std::string("in part order"));
    }
  }
  ARROW_ASSIGN_OR_RAISE(Parts parts,
                        PartsOf(node, scan, slot, nullptr, above, std::nullopt, dictionary_keys));
  ARROW_ASSIGN_OR_RAISE(auto sample, parts.pipeline(0));  // for the output schema; never opened
  if (collect_tuple_ids) {
    const int column = distinct_keys.front();
    const auto& schema = sample->output_schema();
    if (column < 0 || column >= schema->num_fields() ||
        schema->field(column)->type()->id() != arrow::Type::INT32) {
      return arrow::Status::Invalid("part pipeline tuple ID column must be INT32");
    }
    if (source_schema != nullptr) {
      *source_schema = schema;
    }
    auto sink = std::make_unique<PartUnionOperator>(
        std::move(parts.pipeline), parts.count, arrow::schema({schema->field(column)}), row_cap);
    // Only this sink consumes the part output, possibly through a column projection.
    // The full set key is the ID in the first encoded field of the outermost lookup.
    const auto& lookup = dictionary_keys.front();
    if (parts.builds && parts.builds->joins.front() == lookup.join && distinct_keys.size() == 1 &&
        !lookup.tuple_build_columns.empty()) {
      parts.builds->builds.front()->UseTupleIds(lookup.tuple_build_columns.front());
    }
    sink->CollectTupleIds(column, lookup.dictionary);
    return WithBuilds(std::move(sink), parts.builds, slot);
  }
  auto sink = std::make_unique<PartUnionOperator>(std::move(parts.pipeline), parts.count,
                                                  sample->output_schema(), row_cap,
                                                  std::move(distinct_keys));
  if (source_schema != nullptr && sink->ProjectSetKeys()) {
    *source_schema = sample->output_schema();
    if (slot != nullptr) {
      slot->Max("project_set_keys", MetricUnit::kCount, 1);
    }
  }
  return WithBuilds(std::move(sink), parts.builds, slot);
}

struct FusedSemiAnti {
  plan::JoinNode join;
  std::pair<int, int> probe_dates;
  std::string rejection;
};

// The two existential tests must disagree only in which probe rows they consider. A single
// candidate build can then collect both marks and emit the rows with a match and no rejection.
std::optional<FusedSemiAnti> FuseSemiAnti(const plan::JoinNode& anti, ProfileNode* slot = nullptr) {
  const auto decline = [&](std::string_view reason) -> std::optional<FusedSemiAnti> {
    TraceChoice(slot, "physical", "fusion", plan::TraceOutcome::kRejected, reason,
                {{"kind", std::to_underlying(anti.kind)},
                 {"keys", anti.keys.size()},
                 {"residuals", anti.residual.size()}});
    return std::nullopt;
  };
  using plan::BuildSide;
  using plan::CompareOp;
  using plan::JoinKind;
  using plan::LogicalType;
  using plan::Predicate;
  const auto ordinary_left_build = [](const plan::JoinNode& join, JoinKind kind) {
    return join.kind == kind && join.build == BuildSide::kLeft && join.keys.size() == 1 &&
           !join.keys.front().null_equal && join.residual.size() == 1 &&
           join.residual.front() != nullptr && !join.prepare_probe_build_first &&
           !join.build_row_limit && !join.verify_dimension_business_field &&
           !join.shared_group_prefilter && !join.routes_periods;
  };
  if (!ordinary_left_build(anti, JoinKind::kAnti)) {
    return decline("anti_shape");
  }
  const auto* semi = std::get_if<plan::JoinNode>(anti.left.get());
  const auto* restricted_probe = std::get_if<plan::FilterNode>(anti.right.get());
  if (semi == nullptr || !ordinary_left_build(*semi, JoinKind::kSemi) || semi->left == nullptr ||
      restricted_probe == nullptr || restricted_probe->predicates.size() != 1) {
    return decline("semi_or_filter_shape");
  }
  const auto* all = std::get_if<plan::ScanNode>(semi->right.get());
  const auto* restricted = std::get_if<plan::ScanNode>(restricted_probe->input.get());
  if (all == nullptr || restricted == nullptr || all->table == nullptr ||
      all->table != restricted->table || all->ids.size() != all->fields.size() ||
      restricted->ids.size() != restricted->fields.size()) {
    return decline("probe_source");
  }
  const auto field = [](const plan::ScanNode& scan, plan::ColumnId id) -> std::optional<int> {
    const auto at = std::ranges::find(scan.ids, id);
    if (id == plan::kNoColumnId || at == scan.ids.end()) {
      return std::nullopt;
    }
    return scan.fields[Narrow<std::size_t>(at - scan.ids.begin())];
  };
  const auto& anti_key = anti.keys.front();
  const auto& semi_key = semi->keys.front();
  const auto key_field = field(*all, semi_key.right.id);
  if (anti_key.left.id != semi_key.left.id || anti_key.left.type != semi_key.left.type ||
      anti_key.right.type != semi_key.right.type || !key_field ||
      field(*restricted, anti_key.right.id) != key_field) {
    return decline("key_mismatch");
  }

  // An integer inequality between a candidate and a probe column is total apart from NULL and
  // has no fallible expressions. Compare probe field identities across the two scan aliases.
  const auto compared =
      [&](const plan::JoinNode& join,
          const plan::ScanNode& probe) -> std::optional<std::pair<plan::ColumnId, int>> {
    const auto* pred = std::get_if<plan::PredicateExpr>(&join.residual.front()->node);
    if (pred == nullptr || pred->predicate.kind != Predicate::Kind::kCompareColumns ||
        pred->predicate.op != CompareOp::kNe || pred->operands.size() != 2 ||
        pred->operands[0] == nullptr || pred->operands[1] == nullptr) {
      return std::nullopt;
    }
    const auto* left = std::get_if<plan::ColumnExpr>(&pred->operands[0]->node);
    const auto* right = std::get_if<plan::ColumnExpr>(&pred->operands[1]->node);
    const auto type = pred->operands[0]->type;
    if (left == nullptr || right == nullptr || type != pred->operands[1]->type ||
        (type != LogicalType::kBigInt && type != LogicalType::kInteger)) {
      return std::nullopt;
    }
    if (field(probe, left->id)) {
      std::swap(left, right);
    }
    const auto probe_field = field(probe, right->id);
    if (!probe_field || left->id == plan::kNoColumnId || field(probe, left->id)) {
      return std::nullopt;
    }
    return std::pair(left->id, *probe_field);
  };
  const auto all_compared = compared(*semi, *all);
  if (!all_compared || compared(anti, *restricted) != all_compared) {
    return decline("inequality_mismatch");
  }
  const auto& check = restricted_probe->predicates.front();
  const auto& later = check.column;
  const auto& earlier = check.other;
  const auto reads_date = [&](const plan::BoundColumn& column) {
    return column.type == LogicalType::kDate && column.index >= 0 &&
           std::cmp_less(column.index, restricted->ids.size()) &&
           restricted->ids[Narrow<std::size_t>(column.index)] == column.id;
  };
  if (check.kind != Predicate::Kind::kCompareColumns || check.op != CompareOp::kGt ||
      !later.has_value() || !earlier.has_value() || !reads_date(*later) || !reads_date(*earlier)) {
    return decline("probe_date_test");
  }

  // Removing the Filter preserves the probe's positions. Removing the semi join leaves the
  // same build columns, so the anti join's keys, residual and pruning metadata apply as-is.
  auto fused = anti;
  if (fused.probe_row_filter && fused.probe_row_filter->local) {
    fused.probe_row_filter = fused.probe_row_filter->global;
  }
  fused.kind = JoinKind::kSemi;
  fused.left = semi->left;
  fused.right = restricted_probe->input;
  TraceChoice(slot, "physical", "fusion", plan::TraceOutcome::kApplied, "same_probe",
              {{"key_field", *key_field},
               {"comparison_field", all_compared->second},
               {"later_field", later->index},
               {"earlier_field", earlier->index}});
  return FusedSemiAnti{.join = std::move(fused),
                       .probe_dates = {later->index, earlier->index},
                       .rejection = plan::ExplainNode(*anti.right)};
}

// The preserved input is the build. Its two equality keys can each rule out a probe
// part, but their independent ranges cannot prove a pair matches. Require a direct
// scan so no skipped probe expression can throw and the positions are scan positions.
std::optional<std::array<int, 2>> CompositeProbeColumns(const plan::JoinNode& join,
                                                        const plan::ScanNode& scan) {
  if (join.kind != plan::JoinKind::kLeft || join.build != plan::BuildSide::kLeft ||
      join.keys.size() != 2 || !join.residual.empty() ||
      std::get_if<plan::ScanNode>(join.right.get()) != &scan) {
    return std::nullopt;
  }
  for (const auto& key : join.keys) {
    const auto& column = key.right;
    if (key.null_equal || column.index < 0 ||
        std::cmp_greater_equal(column.index, scan.fields.size()) ||
        (column.type != plan::LogicalType::kInteger && column.type != plan::LogicalType::kBigInt)) {
      return std::nullopt;
    }
  }
  return std::array{join.keys[0].right.index, join.keys[1].right.index};
}

// A join that emits its build rows (EmitsBuildRows; ADR 0026's C2b) as the sink of its own probe
// pipeline, whose top `node` is the join itself: its parts' probes mark, and it emits the build
// rows the marks select. The one sink whose own build is among the pipeline's builds -- the
// operator that prepares them must prepare it before this one opens, which WithBuilds arranges.
OperatorResult BuildRightJoin(const plan::JoinNode& join, const plan::LogicalNodePtr& node,
                              const plan::ScanNode& scan, ProfileNode* slot,
                              std::optional<std::pair<int, int>> reject_fields = {},
                              std::string_view rejection = {}) {
  if (slot != nullptr) {
    slot->set_name(reject_fields ? "FusedSemiAntiJoin" : "RightJoin");
    auto detail = plan::ExplainNode(plan::LogicalNode(join));
    if (reject_fields) {
      detail.append("; reject on match with ").append(rejection);
    }
    slot->set_detail(std::move(detail));
  }
  ARROW_ASSIGN_OR_RAISE(Parts parts, PartsOf(node, scan, slot));
  const std::shared_ptr<JoinBuild> build =
      parts.builds == nullptr ? nullptr : parts.builds->Find(&join);
  if (build == nullptr) {
    return arrow::Status::Invalid("a join that emits its build rows without its build");
  }
  if (reject_fields) {
    build->SetRejectFields(*reject_fields);
  }
  if (const auto columns = CompositeProbeColumns(join, scan)) {
    build->EnableCompositePruning(*columns);
  }
  ARROW_ASSIGN_OR_RAISE(auto sample, parts.pipeline(0));  // for the output schema; never opened
  return WithBuilds(
      std::make_unique<PartRightJoinOperator>(std::move(parts.pipeline), parts.count,
                                              sample->output_schema(), build, join.build),
      parts.builds, slot);
}

bool CanSkipJoinComparison(const plan::ExprPtr& expr);

std::vector<const plan::JoinNode*> SharedCandidateChain(const plan::LogicalNodePtr& top,
                                                        ProfileNode* slot) {
  using plan::BuildSide;
  using plan::JoinKind;
  const auto* first = std::get_if<plan::JoinNode>(top.get());
  if (first == nullptr || first->keys.empty()) {
    TraceChoice(slot, "physical", "candidate_chain", plan::TraceOutcome::kRejected, "no_key");
    return {};
  }
  std::vector<const plan::JoinNode*> chain;
  for (auto node = top; node != nullptr;) {
    const auto* join = std::get_if<plan::JoinNode>(node.get());
    const auto stop = [&](std::string_view reason) {
      TraceChoice(slot, "physical", "candidate_chain", plan::TraceOutcome::kSkipped, reason,
                  {{"accepted", chain.size()}});
    };
    if (join == nullptr || (join->kind != JoinKind::kSemi && join->kind != JoinKind::kAnti) ||
        join->build != BuildSide::kLeft || join->left == nullptr || join->right == nullptr) {
      stop("end_of_left_builds");
      break;
    }
    if (join->prepare_probe_build_first || join->build_row_limit ||
        join->verify_dimension_business_field || join->shared_group_prefilter ||
        join->routes_periods) {
      stop("guarded");
      break;
    }
    if (PipelineScan(node, /*through_right_join=*/true, slot) == nullptr) {
      stop("no_probe_pipeline");
      break;
    }
    if (!chain.empty() && FuseSemiAnti(*join).has_value()) {
      stop("prefer_fusion");
      break;
    }
    if (!std::ranges::all_of(join->residual, CanSkipJoinComparison)) {
      stop("unsafe_residual");
      break;
    }
    const auto same_key = [](const plan::JoinKey& a, const plan::JoinKey& b) {
      return !a.null_equal && !b.null_equal && a.left.id != plan::kNoColumnId &&
             a.left.id == b.left.id && a.left.index == b.left.index && a.left.type == b.left.type;
    };
    if (!std::ranges::equal(join->keys, first->keys, same_key)) {
      stop("different_keys");
      break;
    }
    chain.push_back(join);
    node = join->left;
  }
  // An initial semi proves that every survivor has a non-NULL build key. Later anti probes can
  // therefore use the same marking probe without retaining the NULL-key payload.
  if (chain.size() < 2 || chain.back()->kind != JoinKind::kSemi) {
    TraceChoice(slot, "physical", "candidate_chain", plan::TraceOutcome::kRejected,
                chain.size() < 2 ? "too_short" : "missing_initial_semi", {{"joins", chain.size()}});
    return {};
  }
  TraceChoice(slot, "physical", "candidate_chain", plan::TraceOutcome::kApplied, "eligible",
              {{"joins", chain.size()}});
  std::ranges::reverse(chain);
  return chain;
}

std::optional<Int128> KeptPartRows(const plan::Table& table, std::span<const int64_t> kept) {
  Int128 total = 0;
  for (const auto part : kept) {
    const auto rows = table.part_rows(part);
    if (!rows || *rows < 0) {
      return std::nullopt;
    }
    total += *rows;
  }
  return total;
}

std::optional<Int128> CandidateProbeRows(const plan::LogicalNodePtr& probe, ProfileNode* slot) {
  for (const auto* node = probe.get(); node != nullptr; node = PipelineInput(*node)) {
    if (const auto* join = std::get_if<plan::JoinNode>(node)) {
      // The topmost probe-side join may shrink or multiply the scan. Use its output estimate.
      return join->estimate;
    }
  }
  const auto* scan = PipelineScan(probe);
  if (scan == nullptr) {
    return std::nullopt;
  }
  return KeptPartRows(*scan->table,
                      KeptParts(*scan->table, scan->fields, FiltersOnScan(probe), slot));
}

bool SharedCandidatesSaveWork(const std::vector<const plan::JoinNode*>& chain, ProfileNode* slot) {
  const auto candidates = chain.front()->estimate;
  if (!candidates || *candidates <= 0) {
    TraceChoice(slot, "physical", "candidate_chain", plan::TraceOutcome::kRejected,
                candidates ? "empty_candidates" : "unknown_candidates");
    return false;
  }
  Int128 later_probe_rows = 0;
  Int128 saved_inserts = 0;
  Int128 extra_lookups = 0;
  constexpr int64_t kRowsPerWord = 64;
  constexpr int64_t kProbeRowsPerExtraLookup = 64;
  auto remaining = *candidates;
  bool may_split_duplicates = !chain.front()->residual.empty();
  for (const auto* join : chain | std::views::drop(1)) {
    const auto rows = CandidateProbeRows(join->right, slot);
    if (!rows || *rows < 0) {
      TraceChoice(slot, "physical", "candidate_chain", plan::TraceOutcome::kRejected,
                  "unknown_probe_rows", {{"joins", chain.size()}});
      return false;
    }
    later_probe_rows += *rows;
    remaining = std::min(remaining, join->estimate.value_or(remaining));
    saved_inserts += std::max<int64_t>(0, remaining) / 2;
    // Charge for checking survivors for probes whose key range could have been split.
    extra_lookups += may_split_duplicates
                         ? *rows
                         : (*rows + kProbeRowsPerExtraLookup - 1) / kProbeRowsPerExtraLookup;
    may_split_duplicates |= !join->residual.empty();
  }

  // Existence joins currently carry the preserved input estimate, with no survival estimate.
  // Cap the surviving row estimate by each phase's estimate and credit half of it for each
  // skipped build. Charge for scanning the bitmap after each phase and indexing it before the
  // next one. A retained table also publishes its original key filter, for which the lookup
  // charge is a proxy.
  const Int128 bitmap_words = (Int128{*candidates} + kRowsPerWord - 1) / kRowsPerWord;
  const Int128 index_passes = bitmap_words > 1 ? chain.size() - 1 : 0;
  const Int128 extra_work = (bitmap_words * (chain.size() + index_passes)) + extra_lookups;
  if (slot != nullptr) {
    const auto metric = [&](std::string_view name, Int128 count) {
      slot->Max(name, MetricUnit::kCount,
                static_cast<int64_t>(std::min(count, Int128{std::numeric_limits<int64_t>::max()})));
    };
    metric("candidate_rows_estimate", *candidates);
    metric("candidate_later_probe_rows_estimate", later_probe_rows);
    metric("candidate_saved_inserts_estimate", saved_inserts);
    metric("candidate_extra_work_estimate", extra_work);
  }
  return saved_inserts > extra_work;
}

// Sharing keeps the original build and an extra bitmap live across later probes. The engine can
// retry the whole query with fresh operators if that state competes with any allocation.
class SharedCandidateJoinOperator final : public Operator {
 public:
  using MakeSeparate = std::function<OperatorResult(ProfileNode*)>;

  SharedCandidateJoinOperator(std::unique_ptr<Operator> fused, MakeSeparate make_separate)
      : fused_(std::move(fused)), make_separate_(std::move(make_separate)) {}

  [[nodiscard]] const std::shared_ptr<arrow::Schema>& output_schema() const override {
    return fused_->output_schema();
  }

  arrow::Status Open(ExecContext& ctx) override try {
    ARROW_RETURN_NOT_OK(Close());
    if (profile() != nullptr) {
      profile()->set_fallback_plan(nullptr);
    }
    if (ctx.shared_candidates_used != nullptr && !ctx.require_unique_join_build) {
      ctx.shared_candidates_used->store(true, std::memory_order_relaxed);
      active_ = fused_.get();
      TraceChoice(profile(), "runtime", "shared_retention", plan::TraceOutcome::kApplied,
                  "shared_candidates");
    } else {
      TraceChoice(profile(), "runtime", "shared_retention", plan::TraceOutcome::kRejected,
                  ctx.require_unique_join_build ? "unique_build" : "independent_candidates",
                  {{"reuse", separate_ != nullptr}});
      if (separate_ == nullptr) {
        separate_profile_ = profile() == nullptr ? nullptr : profile()->Park();
        ARROW_ASSIGN_OR_RAISE(separate_, make_separate_(separate_profile_));
      }
      if (profile() != nullptr) {
        profile()->set_fallback_plan(separate_profile_, "separate_candidates");
      }
      active_ = separate_.get();
    }
    return active_->Open(ctx);
  } catch (const std::bad_alloc&) {
    return arrow::Status::OutOfMemory("out of memory opening an existence join chain");
  }

  arrow::Result<Batch> Next() override {
    if (active_ == nullptr) {
      return arrow::Status::Invalid("shared candidate join: Next() before Open()");
    }
    return active_->Next();
  }

  arrow::Status Close() override {
    auto* active = std::exchange(active_, nullptr);
    return active == nullptr ? arrow::Status::OK() : active->Close();
  }

 private:
  std::unique_ptr<Operator> fused_;
  MakeSeparate make_separate_;
  std::unique_ptr<Operator> separate_;
  ProfileNode* separate_profile_ = nullptr;
  Operator* active_ = nullptr;
};

OperatorResult BuildSharedCandidateChain(const std::vector<const plan::JoinNode*>& chain,
                                         ProfileNode* slot) {
  auto seed = *chain.front();
  seed.needed_above = chain.back()->needed_above;
  if (!seed.needed_above.empty()) {
    std::vector<plan::ColumnId> reads;
    for (const auto* join : chain) {
      for (const auto& residual : join->residual) {
        plan::CollectColumnIds(*residual, reads);
      }
    }
    if (std::ranges::contains(reads, plan::kNoColumnId)) {
      seed.needed_above.clear();
    } else {
      // Other probes also read the seed's columns. Retain them without changing its residual.
      for (const auto id : plan::OutputIds(*seed.left)) {
        if (std::ranges::contains(reads, id) && !std::ranges::contains(seed.needed_above, id)) {
          seed.needed_above.push_back(id);
        }
      }
      std::ranges::sort(seed.needed_above);
    }
  }
  ARROW_ASSIGN_OR_RAISE(const auto shape, ShapeOf(seed));
  if (slot != nullptr) {
    slot->set_name("SharedCandidateJoin");
    slot->set_detail(std::format("{} ordered existence checks", chain.size()));
  }
  ARROW_ASSIGN_OR_RAISE(auto shared, MakeJoinBuild(seed, shape, slot ? slot->Child(0) : nullptr));

  std::vector<PartRightJoinOperator::ProbePhase> probes;
  // The separate plan's first anti join widens the key fields. Every later phase inherits them.
  const auto schema = HashJoinOperator::PreservedBuildSchema(
      *shared->spec(), std::ranges::any_of(chain, [](const auto* join) {
        return join->kind == plan::JoinKind::kAnti;
      }));
  for (std::size_t i = 0; i < chain.size(); ++i) {
    auto probe = *chain[i];
    probe.left = seed.left;
    probe.kind = plan::JoinKind::kSemi;  // all probes mark; the phase decides which marks survive
    const auto node = std::make_shared<const plan::LogicalNode>(std::move(probe));
    const auto* scan = PipelineScan(node, /*through_right_join=*/true);
    if (scan == nullptr) {
      return arrow::Status::Invalid("shared candidate probe has no part pipeline");
    }
    ProfileNode* phase = slot == nullptr ? nullptr : slot->Child(i + 1);
    if (phase != nullptr) {
      phase->set_name("ExistenceProbe");
      phase->set_detail(plan::ExplainNode(plan::LogicalNode(*chain[i])));
    }
    ARROW_ASSIGN_OR_RAISE(auto parts, PartsOf(node, *scan, phase, nullptr, nullptr, std::nullopt,
                                              {}, nullptr, {}, shared));
    // Initialize every phase's per-part profile before workers start building its operators.
    ARROW_RETURN_NOT_OK(parts.pipeline(0).status());
    const auto& builds = parts.builds->builds;
    probes.push_back(PartRightJoinOperator::ProbePhase{
        .pipeline = std::make_shared<const PartPipeline>(std::move(parts.pipeline)),
        .parts = parts.count,
        .auxiliary_builds = {std::next(builds.begin()), builds.end()},
        .keep_matched = chain[i]->kind == plan::JoinKind::kSemi});
  }
  auto first = std::move(probes.front());
  probes.erase(probes.begin());
  auto sink = std::make_unique<PartRightJoinOperator>(*first.pipeline, first.parts, schema, shared,
                                                      plan::BuildSide::kLeft);
  sink->SetProbeChain(std::move(first.auxiliary_builds), std::move(probes));
  sink->set_profile(slot);
  return std::make_unique<BuildsFirstOperator>(
      std::move(sink), std::vector<std::shared_ptr<JoinBuild>>{std::move(shared)});
}

// UNION ALL delivers mapped batches in branch order. Reduce the appended
// column on its compute worker while it is hot. Arithmetic checks its output
// precision, which bounds the partial sums. A raw DECIMAL can exceed its width.
bool CanAverageUnionBatches(const plan::AggregateNode& node, const plan::ComputeNode& compute) {
  const auto* branches = std::get_if<plan::UnionAllNode>(compute.input.get());
  if (branches == nullptr || branches->columns.empty() || compute.exprs.size() != 1 ||
      node.aggregates.size() != 1) {
    return false;
  }
  const auto& call = node.aggregates.front();
  const auto& expr = *compute.exprs.front();
  return call.kind == plan::AggKind::kAvg && call.arg &&
         std::cmp_equal(call.arg->index, branches->columns.front().size()) &&
         call.arg->type == expr.type && expr.type == plan::LogicalType::kDecimal &&
         std::holds_alternative<plan::ArithExpr>(expr.node);
}

// The column every call counts distinctly, when every call is COUNT(DISTINCT) of the same column.
// A global aggregation of only such calls is planned as a GROUP BY of that column, which merges in
// parallel (partitioned); other aggregations with COUNT(DISTINCT) run in two levels
// (TwoLevelAggregation) when they can.
std::optional<plan::BoundColumn> OnlyDistinctColumn(const std::vector<plan::AggregateCall>& calls,
                                                    ProfileNode* slot) {
  if (calls.empty() || !calls.front().arg.has_value()) {
    TraceChoice(slot, "physical", "distinct_argument", plan::TraceOutcome::kRejected,
                calls.empty() ? "no_calls" : "no_argument");
    return std::nullopt;
  }
  const plan::BoundColumn& first = *calls.front().arg;
  for (std::size_t i = 0; i < calls.size(); ++i) {
    const auto& call = calls[i];
    if (call.kind != plan::AggKind::kCountDistinct || !call.arg.has_value() ||
        call.arg->index != first.index) {
      TraceChoice(
          slot, "physical", "distinct_argument", plan::TraceOutcome::kRejected,
          call.kind != plan::AggKind::kCountDistinct ? "different_call" : "different_argument",
          {{"call", i},
           {"kind", std::to_underlying(call.kind)},
           {"argument", call.arg ? call.arg->index : -1},
           {"first", first.index}});
      return std::nullopt;
    }
  }
  TraceChoice(slot, "physical", "distinct_argument", plan::TraceOutcome::kApplied, "same_column",
              {{"argument", first.index}, {"calls", calls.size()}});
  return first;
}

// The calls counting the distinct column `x`, over a GROUP BY by x: COUNT(key0), which skips the
// NULL group as COUNT(DISTINCT) skips NULL.
std::vector<plan::AggregateCall> CountsOfKey(const std::vector<plan::AggregateCall>& calls,
                                             const plan::BoundColumn& x) {
  std::vector<plan::AggregateCall> counts = calls;
  for (plan::AggregateCall& call : counts) {
    call.kind = plan::AggKind::kCount;
    call.arg = plan::BoundColumn{.index = 0, .name = x.name, .type = x.type};
  }
  return counts;
}

// The most rows a late top-N fetches the late columns of (limit + offset).
constexpr int64_t kMaxLateRows = int64_t{64} * 1024;

// The late columns of a part pipeline under a top-N (ADR 0016): the scan's columns that no Filter,
// no Compute expression and no sort key reads, when the pipeline is Filters and Computes over the
// scan (they pass the scan's columns through at their positions); the first of them carries the row
// ids. std::nullopt when no column is late or the pipeline has another node: a Project, or a join's
// probe (ADR 0016's update: late materialization declines over joins).
std::optional<LateScan> LateSplit(const plan::LogicalNodePtr& top, const plan::ScanNode& scan,
                                  const std::vector<plan::SortKey>& keys) {
  const std::size_t width = scan.fields.size();
  std::vector<bool> early(width, false);
  const auto read = [&](int column) {
    if (column >= 0 && std::cmp_less(column, width)) {
      early[static_cast<std::size_t>(column)] = true;
    }
  };
  for (const plan::SortKey& key : keys) {
    read(key.column.index);
  }
  for (const plan::LogicalNode* n = top.get(); n != nullptr;) {
    if (std::holds_alternative<plan::ScanNode>(*n)) {
      break;
    }
    if (const auto* filter = std::get_if<plan::FilterNode>(n)) {
      for (const plan::Predicate& predicate : filter->predicates) {
        if (predicate.column.has_value()) {
          read(predicate.column->index);
        }
        if (predicate.other.has_value()) {
          read(predicate.other->index);
        }
      }
      n = filter->input.get();
    } else if (const auto* compute = std::get_if<plan::ComputeNode>(n)) {
      for (const plan::ExprPtr& expr : compute->exprs) {
        std::vector<int> columns;
        plan::CollectColumns(*expr, columns);
        for (const int column : columns) {
          read(column);
        }
      }
      n = compute->input.get();
    } else {
      return std::nullopt;  // a Project (or other node) renumbers the columns
    }
  }
  LateScan late{.late = std::vector<bool>(width, false), .row_id = -1, .ordinal = 0};
  for (std::size_t i = 0; i < width; ++i) {
    late.late[i] = !early[i];
    if (late.late[i] && late.row_id < 0) {
      late.row_id = static_cast<int>(i);
    }
  }
  if (late.row_id < 0) {
    return std::nullopt;
  }
  return late;
}

// The fields a part pipeline's scan reads: all of them, or with `late` (a narrow scan) the early
// ones.
std::vector<int> ReadFields(const plan::ScanNode& scan, const LateScan* late) {
  if (late == nullptr) {
    return scan.fields;
  }
  std::vector<int> read;
  for (std::size_t i = 0; i < scan.fields.size(); ++i) {
    if (i >= late->late.size() || !late->late[i]) {
      read.push_back(scan.fields[i]);
    }
  }
  return read;
}

// Which of a scan's fields a pushed predicate reads and nothing else does, so that the scan can
// read and filter on them without putting them in a batch (ADR 0020). Empty where none is, where
// anything is uncertain, or where a late scan already narrows the same request.
//
// **The safety is here and nowhere below.** A field wrongly marked is a column missing from every
// batch, which the operators above would read as the wrong type or not at all, so the set is built
// from three things that must all hold: the field's id is read by a predicate the scan takes; it is
// read by no predicate left for the Filter above; and it is not in the Filter's `needed_above`. The
// last is a recorded set, so as with JoinNode::needed_above it is **verified rather than trusted**
// -- every id in it must be one this Filter outputs, and the whole set is abandoned when one is
// not, because `CloneWithFreshIds` mints ids no earlier pass can know.
std::vector<bool> FilterOnlyFields(const plan::FilterNode& filter, const plan::ScanNode& scan,
                                   const std::vector<plan::Predicate>& pushed,
                                   const std::vector<plan::Predicate>& rest, const LateScan* late,
                                   ProfileNode* slot) {
  if (late != nullptr || !filter.needed_above.has_value() ||
      scan.ids.size() != scan.fields.size()) {
    const std::string_view missing = filter.needed_above ? "invalid_ids" : "unknown_demand";
    TraceChoice(slot, "physical", "filter_only", plan::TraceOutcome::kRejected,
                late != nullptr ? "late_scan" : missing);
    return {};  // nothing recorded, or a request already narrowed for another reason
  }
  // An EMPTY set is the valuable case, not the missing one: COUNT(*) with a WHERE reads nothing
  // above the Filter, so every column the scan reads is read to be compared and for nothing else.
  const std::vector<plan::ColumnId>& needed_above = *filter.needed_above;
  const std::vector<plan::ColumnId> outputs = plan::OutputIds(plan::LogicalNode(filter));
  for (const plan::ColumnId id : needed_above) {
    if (std::ranges::find(outputs, id) == outputs.end()) {
      TraceChoice(slot, "physical", "filter_only", plan::TraceOutcome::kRejected, "stale_demand",
                  {{"column", std::to_underlying(id)}});
      return {};  // the set describes some other shape of this node
    }
  }
  const auto reads = [](const std::vector<plan::Predicate>& predicates, plan::ColumnId id) {
    return std::ranges::any_of(predicates, [&](const plan::Predicate& p) {
      return (p.column.has_value() && p.column->id == id) ||
             (p.other.has_value() && p.other->id == id);
    });
  };
  std::vector<bool> out(scan.fields.size(), false);
  bool any = false;
  for (std::size_t i = 0; i < scan.ids.size(); ++i) {
    const plan::ColumnId id = scan.ids[i];
    // `find`, not `binary_search`: the set is sorted only by Prune's convention and nothing here
    // verifies the order. A linear scan over a handful of ids costs nothing and cannot miss one,
    // where a binary search over an unsorted set would -- and a missed id marks a live column
    // filter-only, which puts NULLs in an answer that no later check can notice.
    if (!reads(pushed, id)) {
      continue;
    }
    const bool residual = reads(rest, id);
    out[i] = !residual && std::ranges::find(needed_above, id) == needed_above.end();
    if (WantsChoice(slot, "filter_only")) {
      const std::string_view retained = residual ? "residual" : "needed_above";
      TraceChoice(slot, "physical", "filter_only",
                  out[i] ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected,
                  out[i] ? "predicate_only" : retained,
                  {{"field", scan.fields[i]}, {"column", std::to_underlying(id)}});
    }
    any = any || out[i];
  }
  return any ? out : std::vector<bool>{};
}

// The most of its own key range a direct-layout build may cover and still be worth filtering with
// when it publishes to a join above the innermost: the filter's cost is paid on every probe row,
// so what it rejects has to be nearly all of them (CanFilterRows carries the two measurements).
constexpr int64_t kFilterKeySpanShare = 8;

// A key filter a join of this part pipeline can offer the scan, and the position of the probe key
// in `scan`'s field list. The conditions, in order:
//
//   - any join of the pipeline is a candidate, and `KeyScanOf` checks them. A key index
//     from a join above the innermost is not a column index at the scan as it stands: the chain
//     down translates direct Project columns back to their input slots. An inner equality can
//     also translate a key from the build input to the probe input. A Compute ends the walk.
//   - the join must not emit an unmatched probe row, or dropping one would lose an answer
//     (plan::ProbeDropsUnmatchedRows): INNER and SEMI never do; ANTI and LEFT only when they build
//     on their left and emit build rows, the form ADR 0026's C2b gave them. A null-aware anti join
//     is excluded outright -- it answers from the whole set, not row by row -- and so is a one-row
//     join, which has no key.
//   - one key whose column maps to a field of the scan and whose type the build and scan hash the
//     same way (CanPublishKeyFilter), or a component selected by PlanScanBitmaps for exact
//     integer membership.
//   - the build must have published a filter, which the type above makes possible and nothing
//     guarantees: its keys may not have fit the budget.
//
// These are the conditions on the *rows* the join can be asked about, so both halves of ADR 0029
// share them: the per-row test (D1, KeyScanOf) and the part test (D2, PartHasNoKey), which then
// require different things of the scan itself.
//
// Called per part, from the part's own pipeline build, which is why the build has already finished
// and `key_filter()` is there to read (hash_join.cc's PrepareBuilds). KeyScanOf checks whether
// the finished build published a filter after ProbeKeyAt checks the shape and key type.
struct ProbeKey {
  const JoinBuild* build = nullptr;
  int column = 0;  // a position in scan.fields, of the probe's one key
  // Whether joins of this pipeline run BELOW the one that published the filter. Where they do, a
  // row the filter clears is a row those joins never probe and never gather either, so what the
  // filter has to beat is their cost and not only the publishing join's -- which is the same
  // distinction ADR 0029 draws for D5 and the reason a direct-layout build can be worth reading
  // here where it is not worth reading at the innermost join.
  bool joins_below = false;
  bool crosses_probe_error_check = false;
  bool remapped_key = false;
  bool shared_group_prefilter = false;
};

// A comparison of two already computed columns of the same type cannot raise a value error.
bool CanSkipJoinComparison(const plan::ExprPtr& expr) {
  const auto* comparison =
      expr == nullptr ? nullptr : std::get_if<plan::PredicateExpr>(&expr->node);
  if (comparison == nullptr ||
      comparison->predicate.kind != plan::Predicate::Kind::kCompareColumns ||
      !plan::CanSkipPredicate(comparison->predicate) || comparison->operands.size() != 2) {
    return false;
  }
  const auto& operands = comparison->operands;
  const auto& predicate = comparison->predicate;
  return predicate.column && predicate.other && predicate.column->index == 0 &&
         predicate.other->index == 1 && operands[0] != nullptr && operands[1] != nullptr &&
         std::holds_alternative<plan::ColumnExpr>(operands[0]->node) &&
         std::holds_alternative<plan::ColumnExpr>(operands[1]->node) &&
         operands[0]->type == predicate.column->type && operands[1]->type == predicate.other->type;
}

// The conditions on the join and the chain down to the scan are facts of the plan. KeyScanOf
// checks at run time whether the build actually published a filter; KeyFilterCandidates uses
// this function to report what the plan could do.
// The probe key of one join of the pipeline, `from_innermost` levels above the deepest. Every join
// of a left-deep pipeline probes the same scan, so each of them has a filter to offer it; the
// deepest is not always the one worth taking, since a pipeline whose innermost join reduces nothing
// offers a filter that rejects nothing while the selective build sits a level or two up.
std::optional<ProbeKey> ProbeKeyAt(const plan::ScanNode& scan, const PipelineBuilds* builds,
                                   const std::optional<LateScan>& late, std::size_t from_innermost,
                                   std::optional<std::size_t> component = std::nullopt) {
  if (builds == nullptr || builds->joins.empty() || builds->builds.empty() || late.has_value()) {
    return std::nullopt;  // a narrow scan reads other fields: its indices are the late scan's
  }
  if (from_innermost >= builds->joins.size()) {
    return std::nullopt;
  }
  const std::size_t at = builds->joins.size() - 1 - from_innermost;
  const plan::JoinNode* join = builds->joins[at];
  const std::shared_ptr<JoinBuild>& build = builds->builds[at];
  if (join == nullptr || build == nullptr) {
    return std::nullopt;
  }
  if (!plan::ProbeDropsUnmatchedRows(join->kind, join->build)) {
    return std::nullopt;
  }
  // Only the ordinary filter hashes the probe. A component bitmap compares integer values.
  if (!component && !CanPublishKeyFilter(build->spec())) {
    return std::nullopt;
  }
  const arrow::Result<JoinShape> shape = ShapeOf(*join);
  if (!shape.ok() || shape->probe_keys.size() != (component ? 2U : 1U) ||
      component.value_or(0) >= join->keys.size()) {
    return std::nullopt;
  }
  const auto& equality_key = join->keys[component.value_or(0)];
  const auto& probe_key =
      join->build == plan::BuildSide::kLeft ? equality_key.right : equality_key.left;
  int column = probe_key.index;
  plan::ColumnId id = probe_key.id;
  if (column < 0) {
    return std::nullopt;
  }
  // From the join's probe input down to the scan, carrying the key's position with it: a position
  // in the probe input's output, which is the scan's own only at the innermost join. A Filter only
  // removes rows, so it leaves the position alone. A Join the pipeline continues into the LEFT
  // input of leaves it alone too, its output beginning with that input's columns; one continued
  // into the RIGHT input carries them behind the left's, so the left's width comes off -- the
  // hazard LeadingKeyField states, answered rather than avoided.
  //
  bool crosses_probe_error_check = false;
  bool remapped_key = false;
  bool crosses_residual = false;
  bool crosses_fallible_residual = false;
  for (const plan::LogicalNode* n = PipelineInput(*join); n != nullptr;) {
    if (std::holds_alternative<plan::ScanNode>(*n)) {
      if (&std::get<plan::ScanNode>(*n) != &scan) {
        return std::nullopt;  // another scan of the pipeline, not this one
      }
      break;
    }
    if (const auto* filter = std::get_if<plan::FilterNode>(n)) {
      crosses_probe_error_check = crosses_probe_error_check ||
                                  !std::ranges::all_of(filter->predicates, plan::CanSkipPredicate);
      n = filter->input.get();
      continue;
    }
    if (const auto* project = std::get_if<plan::ProjectNode>(n)) {
      const auto slot = static_cast<std::size_t>(column);
      if (slot >= project->columns.size() || slot >= project->ids.size() ||
          id == plan::kNoColumnId || project->ids[slot] != id ||
          (!project->constants.empty() &&
           (project->constants.size() != project->columns.size() || project->constants[slot]))) {
        return std::nullopt;
      }
      const plan::BoundColumn& source = project->columns[slot];
      if (source.index < 0 || source.id == plan::kNoColumnId || source.type != probe_key.type) {
        return std::nullopt;
      }
      column = source.index;
      id = source.id;
      remapped_key = true;
      n = project->input.get();
      continue;
    }
    const auto* below = std::get_if<plan::JoinNode>(n);
    const plan::LogicalNode* next = below == nullptr ? nullptr : PipelineInput(*below);
    if (next == nullptr) {
      return std::nullopt;
    }
    // **A join that emits its build rows is never passed.** Such a join emits the build rows that
    // found no match, so a probe row removed before it reaches one turns a matched build row into
    // an unmatched one and ADDS a row to the answer -- the one way dropping probe rows can do
    // anything but drop output. The publishing join is already refused this shape (the kind test
    // above); this refuses it anywhere in between, so the argument is local to this walk rather
    // than resting on `IsRightJoin` ending every pipeline such a join tops.
    if (IsRightJoin(*n)) {
      return std::nullopt;
    }
    crosses_probe_error_check = crosses_probe_error_check || plan::Traits(below->kind).single_match;
    crosses_residual = crosses_residual || !below->residual.empty();
    crosses_fallible_residual =
        crosses_fallible_residual || !std::ranges::all_of(below->residual, CanSkipJoinComparison);
    const bool build_left = below->build == plan::BuildSide::kLeft;
    if (build_left && !plan::Traits(below->kind).outputs_right) {
      return std::nullopt;
    }
    const bool can_remap_right_key =
        !build_left && below->kind == plan::JoinKind::kInner && id != plan::kNoColumnId &&
        std::ranges::any_of(below->keys,
                            [&](const plan::JoinKey& key) { return key.right.id == id; });
    if (build_left || can_remap_right_key) {
      const auto left_ids = plan::OutputIds(*below->left);
      const bool on_left = std::cmp_less(column, left_ids.size());
      if (on_left == build_left) {
        // The key comes from the build input. Only an ordinary inner equality proves that every
        // output row has that same key in the probe. Check the slots on both sides before using it.
        if (below->kind != plan::JoinKind::kInner || left_ids.empty() ||
            std::ranges::contains(left_ids, plan::kNoColumnId)) {
          return std::nullopt;
        }
        const auto right_ids = plan::OutputIds(*below->right);
        const int build_slot = build_left ? column : column - Narrow<int>(left_ids.size());
        const auto& build_ids = build_left ? left_ids : right_ids;
        const auto& probe_ids = build_left ? right_ids : left_ids;
        const auto equality = std::ranges::find_if(below->keys, [&](const plan::JoinKey& key) {
          const auto& from = build_left ? key.left : key.right;
          const auto& to = build_left ? key.right : key.left;
          return !key.null_equal && from.type == probe_key.type && to.type == probe_key.type &&
                 from.id == id && id != plan::kNoColumnId && from.index == build_slot &&
                 std::cmp_less(from.index, build_ids.size()) &&
                 build_ids[static_cast<std::size_t>(from.index)] == from.id &&
                 to.id != plan::kNoColumnId && to.index >= 0 &&
                 std::cmp_less(to.index, probe_ids.size()) &&
                 probe_ids[static_cast<std::size_t>(to.index)] == to.id;
        });
        if (equality == below->keys.end()) {
          return std::nullopt;
        }
        const auto& target = build_left ? equality->right : equality->left;
        column = target.index;
        id = target.id;
        remapped_key = true;
      } else if (build_left) {
        if (left_ids.empty() || std::ranges::contains(left_ids, plan::kNoColumnId)) {
          return std::nullopt;
        }
        column -= Narrow<int>(left_ids.size());
      }
    }
    n = next;
  }
  if (std::cmp_greater_equal(column, scan.fields.size())) {
    return std::nullopt;
  }
  if (remapped_key) {
    const auto slot = static_cast<std::size_t>(column);
    if (slot >= scan.ids.size() || scan.ids[slot] != id || crosses_probe_error_check ||
        crosses_fallible_residual) {
      return std::nullopt;
    }
  }
  return ProbeKey{
      .build = build.get(),
      .column = column,
      .joins_below = from_innermost > 0,
      .crosses_probe_error_check = crosses_probe_error_check || (!remapped_key && crosses_residual),
      .remapped_key = remapped_key,
      .shared_group_prefilter = join->shared_group_prefilter};
}

// A missing integer key (or one component of a pair) proves the row cannot match.
// The innermost single key can replace Bloom with exact bits. A lone two-key join
// can reject rows before decoding the other columns and hashing both keys. In a
// chain, reserve the component bitmap for a join that can skip an earlier probe.
// Check the mapping once per pipeline, before Prepare and before any part can read it.
void PlanScanBitmaps(const plan::ScanNode& scan, const PipelineBuilds& builds,
                     std::span<const int64_t> kept) {
  constexpr int64_t kMinProbeRows = int64_t{16} * 1024 * 1024;
  constexpr int64_t kMaxBuildRows = int64_t{8} * 1024 * 1024;
  int64_t build_limit = 0;
  const auto joins = builds.joins.size();
  for (std::size_t i = 0; i < joins; ++i) {
    const auto at = joins - 1 - i;
    const auto& build = builds.builds[at];
    const auto& spec = *build->spec();
    const bool single = spec.keys().size() == 1;
    if (spec.any_null_equal()) {
      continue;
    }
    if (i == 0 && !single) {
      if (joins != 1 || spec.keys().size() != 2 ||
          builds.joins[at]->build != plan::BuildSide::kRight ||
          (build->kind() != plan::JoinKind::kInner && build->kind() != plan::JoinKind::kSemi)) {
        continue;
      }
    } else if (build->kind() != plan::JoinKind::kInner ||
               (single ? !spec.direct_candidate() : spec.keys().size() != 2)) {
      continue;
    }
    if (build_limit == 0) {
      // Only parts left after pruning can repay a bitmap. Count them once for all candidates.
      const auto rows = std::cmp_equal(kept.size(), scan.table->num_parts())
                            ? std::optional<Int128>(scan.table->exact_row_count())
                            : KeptPartRows(*scan.table, kept);
      if (!rows || *rows < kMinProbeRows ||
          !scan.table->supports_scan_filter(ReadFields(scan, nullptr))) {
        return;
      }
      build_limit =
          static_cast<int64_t>(std::min<Int128>(kMaxBuildRows, *rows / kFilterBuildShare));
    }
    std::array<int, 2> columns{-1, -1};
    for (std::size_t k = 0; k < spec.keys().size(); ++k) {
      const auto type = spec.keys()[k].type;
      if (type != plan::LogicalType::kInteger && type != plan::LogicalType::kBigInt) {
        continue;
      }
      const auto key =
          ProbeKeyAt(scan, &builds, std::nullopt, i, single ? std::nullopt : std::optional{k});
      if (!key || key->crosses_probe_error_check) {
        continue;
      }
      const int field = scan.fields[Narrow<std::size_t>(key->column)];
      const auto& schema = scan.table->schema();
      if (field >= 0 && field < schema->num_fields() &&
          schema->field(field)->type()->id() ==
              (type == plan::LogicalType::kInteger ? arrow::Type::INT32 : arrow::Type::INT64)) {
        columns[k] = key->column;
      }
    }
    if (i == 0 && single) {
      // The ordinary row filter already has a build size limit. An exact rejection
      // must also be safe across every predicate between this join and its scan.
      if (columns[0] >= 0) {
        build->EnableHashedBitmap();
      }
      continue;
    }
    if (single && columns[0] >= 0) {
      const auto inner = ProbeKeyAt(scan, &builds, std::nullopt, 0);
      if (!inner || inner->column == columns[0]) {
        continue;
      }
    }
    if (columns[0] >= 0 || columns[1] >= 0) {
      build->EnableComponentFilter(columns, build_limit);
    }
  }
}

// The field of `scan` a key filter could be applied to, as a position in `scan.fields`: every
// condition a plan decides holds, and none of the four only a run can test -- whether the build
// published a filter at all, whether it stayed small enough for D1's share gate, which layout it
// chose, and whether a part's statistics exclude its keys.
// For `explain --physical`, which reports what the planner decided and must not claim what it
// cannot know, so what this finds is a *candidate*.
std::vector<int> KeyFilterCandidates(const plan::ScanNode& scan, const PipelineBuilds* builds,
                                     const std::optional<LateScan>& late) {
  const std::size_t joins = builds == nullptr ? 0 : builds->joins.size();
  std::vector<int> out;
  const auto add = [&](int column) {
    if (column >= 0 && !std::ranges::contains(out, column)) {
      out.push_back(column);
    }
  };
  for (std::size_t i = 0; i < joins; ++i) {
    const std::optional<ProbeKey> key = ProbeKeyAt(scan, builds, late, i);
    if (key) {
      add(key->column);
    } else if (const auto& candidate = builds->builds[joins - 1 - i]->component_filter()) {
      for (const int column : candidate->columns) {
        add(column);
      }
    }
  }
  return out;
}

// A scan field's name as EXPLAIN writes a column (plan/explain.cc's Name): a plain identifier as
// is, anything else double-quoted.
std::string ScanFieldName(const plan::ScanNode& scan, int column) {
  const std::string& name =
      scan.table->schema()->field(scan.fields[static_cast<std::size_t>(column)])->name();
  return plan::IsPlainIdentifier(name) ? name : "\"" + plan::EscapeText(name, '"') + "\"";
}

// Whether `scan` can reject rows with the build's filter, row by row as it decodes them (ADR
// 0029's D1). When an earlier build has claimed part pruning only, a dense direct build above
// it can supply a row filter if its key span is narrow relative to the part being scanned.
bool CanFilterRows(const plan::ScanNode& scan, const ProbeKey& key,
                   std::optional<int64_t> narrow_part = std::nullopt,
                   bool sample_sparse_direct = false) {
  if (!scan.table->supports_scan_filter(ReadFields(scan, nullptr))) {
    return false;
  }
  const std::shared_ptr<const JoinTable>& table = key.build->table();
  const std::optional<int64_t> probe_rows = scan.table->exact_row_count();
  if (table == nullptr || !probe_rows.has_value() ||
      table->num_rows() > *probe_rows / kFilterBuildShare) {
    return false;
  }
  const bool direct = table->layout() == JoinTable::Layout::kDirect;
  if (narrow_part.has_value()) {
    if (!direct || !key.joins_below || key.crosses_probe_error_check) {
      return false;
    }
    const int64_t span = table->key_span();
    const auto stats =
        scan.table->part_stats(*narrow_part, scan.fields[Narrow<std::size_t>(key.column)]);
    if (span <= 0 || !stats || !stats->min || !stats->max || *stats->max < *stats->min) {
      return false;
    }
    Int128 distance = 0;
    return __builtin_sub_overflow(*stats->max, *stats->min, &distance) ||
           distance >= (Int128{span} * kFilterKeySpanShare) - 1;
  }
  // **Do not add a Bloom filter to an innermost direct-layout build.** A direct probe is two
  // loads of `offsets_` and no hash. Hashing every probe key in the scan can cost more than the
  // work it prevents, even when it rejects almost everything. Measured (ADR 0029's D1): refusing it
  // is 0.999x over the 22 **while removing filters that reject 137,992,368 and 58,293,472 probe
  // rows**, which is the mechanism confirmed by removal rather than by addition; and a dense-key
  // build of 5,000,000 keys under a 200,000,000-row probe it covers entirely goes 0.691x, the
  // filter having cost 45% for nothing.
  //
  // **This gates the probe-side arm of D1, and deliberately not the other two paths.** D2 keeps the
  // interval it prunes parts with, because the build still publishes its filter and `KeyScanOf`
  // asks `PartHasNoKey` separately -- a direct build still skips a part that holds no key of its.
  // And D5, the filter a join above a grouped aggregate offers that aggregate's own scan, still
  // takes a direct build's filter (its own share gate is inline below): **the argument above does
  // not transfer to it, measured.** What D5 buys is groups the aggregate never builds, so what it
  // has to beat is the aggregate's per-row cost and not the join probe's -- a cheap probe bounds
  // neither. Extending this refusal to D5 costs **1.849x** on a direct build above a grouped
  // aggregate (ADR 0029 carries the construction), where refusing it here is worth 0.594x to
  // 0.765x. The two paths want opposite answers for the same build.
  //
  // **One exception, and the gate it needs.** The argument above prices a rejected row at the one
  // probe it skips. That is the whole benefit only at the innermost join, where nothing of the
  // pipeline runs between the scan and the probe; a filter a join FURTHER UP offers also spares
  // every join below it, which is the same "what it has to beat is not this probe's cost" that D5
  // turns on. So a direct build is read there -- but only when it rejects nearly every key,
  // because the filter's cost is paid on every probe row whether it rejects or not while the
  // benefit scales with what it rejects.
  //
  // The share of its own key range the build occupies estimates that, and `key_span` is the one
  // measure of it to hand: no statistics, and `num_rows() >= distinct keys`, so it reads high and
  // the gate errs towards refusing. It is exact where the two sides draw their keys from the same
  // domain, which a foreign key does, and pessimistic for a build whose range is far narrower than
  // the probe's. The part-specific fallback above accounts for this case. Measured over the 22
  // at 14 threads, both sides of the gate: Q09, where
  // the build covers 0.054 of its span, goes **0.849x**, four joins above the scan losing 17s of
  // summed self time; Q05, where it covers 0.200, rejects 480,000,000 of 600,037,902 probe rows
  // all the same and still **loses 6%** -- its scan pays 5.2s of summed filter time for 3.1s saved
  // at the two cheap probes above it. Ungated, admitting this case is 1.005x geomean over the 22
  // and gated it is 0.993x, with Q09 keeping all of its 0.849x.
  // The shared producer's lookup can avoid decoding and grouping fact rows.
  // It has already priced the bounded lookup against the fact scan.
  if (direct && !key.shared_group_prefilter) {
    if (!key.joins_below) {
      // The exact bitmap uses a bounded offset lookup. Require payload columns to save copying
      // and use only cases where early rejection cannot hide checks in the probe pipeline.
      const auto& filter = key.build->key_filter();
      if (!sample_sparse_direct || filter == nullptr || !filter->has_exact_bitmap() ||
          scan.fields.size() <= 1 || key.crosses_probe_error_check) {
        return false;
      }
      const int field = scan.fields[Narrow<std::size_t>(key.column)];
      const auto& schema = scan.table->schema();
      if (field < 0 || field >= schema->num_fields()) {
        return false;
      }
      const auto type = schema->field(field)->type()->id();
      return type == arrow::Type::INT32 || type == arrow::Type::INT64;
    }
    const int64_t span = table->key_span();
    if (span <= 0 || table->num_rows() > span / kFilterKeySpanShare) {
      return false;
    }
  }
  // The build must be small against what it filters, or the filter holds so many keys that it
  // rejects nothing and the probe pays the hash for it. A build's rows are an upper bound on its
  // distinct keys, and the probe's table rows a lower bound on what the filter is asked about, so
  // the ratio errs towards refusing -- which is the right direction for a filter that is only ever
  // an optimisation. Measured: the four queries this helps build 0.01 to 0.02 of their probe's
  // rows, and the one it cost 14% builds 0.25 of them (every key of the probe's domain), so the
  // share separates them by an order of magnitude either way. It bounds the build's ROWS against
  // the probe table's and so says nothing about key coverage, which is why the layout test above
  // does the work for the shape that covers everything.
  return true;
}

// A small dense build can use an interval instead of hashing each row. Require the interval
// to cover at most a quarter of the part's key span before choosing the filtered decoder.
bool CanFilterDenseRange(const plan::ScanNode& scan, const ProbeKey& key, int64_t part) {
  constexpr int64_t kRangeShare = 4;
  const auto& filter = key.build->key_filter();
  if (key.crosses_probe_error_check || !filter || !filter->dense_range()) {
    return false;
  }
  const auto& table = key.build->table();
  if (table == nullptr || table->layout() != JoinTable::Layout::kDirect || table->key_span() <= 0 ||
      table->key_span() > JoinTable::kMaxDenseFilterSpan) {
    return false;
  }
  const int field = scan.fields[Narrow<std::size_t>(key.column)];
  const auto& schema = scan.table->schema();
  if (field < 0 || field >= schema->num_fields()) {
    return false;
  }
  const auto type = schema->field(field)->type()->id();
  if ((type != arrow::Type::INT32 && type != arrow::Type::INT64) ||
      !scan.table->supports_scan_filter(ReadFields(scan, nullptr))) {
    return false;
  }
  const auto stats = scan.table->part_stats(part, field);
  if (!stats || !stats->min || !stats->max || *stats->max < *stats->min) {
    return false;
  }
  Int128 distance = 0;
  return __builtin_sub_overflow(*stats->max, *stats->min, &distance) ||
         distance >= (Int128{table->key_span()} * kRangeShare) - 1;
}

// Whether part `part` of `scan` holds no key the build `key` names published, so that it matches
// nothing and need not be read at all: no open, no decode, no filtering (ADR 0029's D2).
//
// It asks less of the scan than the per-row filter does, and deliberately so. A part that is never
// read needs no filtered decoder, so `supports_scan_filter` is beside the point; it takes none of
// the single filter slot, so a scan that already pushes static predicates can still be skipped; and
// the test costs one binary search whether it prunes or not, so the build's share of the probe --
// which bounds the per-row filter's cost -- has nothing to say about it either.
//
// Statistics the table does not have never prune. A part whose key column is entirely NULL always
// does: a NULL key matches nothing on either side, which is the answer the join gives anyway and is
// why the build published no NULL key to test against. A NULL-equal key's NULL does match one of
// the build's, so a build holding one publishes no values and nothing gets this far (ADR 0037's
// OJ5).
bool PartHasNoKey(const plan::ScanNode& scan, const ProbeKey& key, int64_t part) {
  if (!key.build->key_filter()->prunes_parts()) {
    return false;
  }
  const std::optional<plan::PartStats> stats =
      scan.table->part_stats(part, scan.fields[static_cast<std::size_t>(key.column)]);
  if (!stats.has_value() || stats->rows <= 0) {
    return false;
  }
  if (!stats->min.has_value() || !stats->max.has_value()) {
    return stats->null_count >= stats->rows;  // every value NULL, so no value to match
  }
  return !key.build->key_filter()->MayHoldAKeyIn(*stats->min, *stats->max);
}

// A tiny key set from a later join can pay for an extra scan predicate by avoiding the
// materialization and gathers of the joins below it. Use the probe part's range as the
// selectivity hint, including keys outside the build's own range.
bool CanFilterExactKeys(const plan::ScanNode& scan, const ProbeKey& key, const KeyFilter& filter,
                        int64_t part) {
  constexpr std::size_t kMaxKeys = 4;
  const auto keys = filter.published_keys();
  if (!key.joins_below || key.crosses_probe_error_check || keys.empty() || keys.size() > kMaxKeys ||
      !scan.table->supports_scan_filter(ReadFields(scan, nullptr))) {
    return false;
  }
  const int field = scan.fields[Narrow<std::size_t>(key.column)];
  const auto& schema = scan.table->schema();
  if (field < 0 || field >= schema->num_fields()) {
    return false;
  }
  const auto type = schema->field(field)->type()->id();
  if (type != arrow::Type::INT32 && type != arrow::Type::INT64) {
    return false;
  }
  const int64_t min_key = type == arrow::Type::INT32 ? std::numeric_limits<int32_t>::min()
                                                     : std::numeric_limits<int64_t>::min();
  const int64_t max_key = type == arrow::Type::INT32 ? std::numeric_limits<int32_t>::max()
                                                     : std::numeric_limits<int64_t>::max();
  if (keys.front() < min_key || keys.back() > max_key) {
    return false;
  }
  const auto stats = scan.table->part_stats(part, field);
  return stats && stats->min && stats->max && *stats->min >= min_key && *stats->max <= max_key &&
         *stats->max >= *stats->min &&
         *stats->max - *stats->min + 1 >= Int128{keys.size()} * kFilterKeySpanShare;
}

// Only BuildRightJoin enables this, on a pipeline consisting of the join and its scan.
const JoinBuild::CompositePruning* CompositePruningOf(const PipelineBuilds* builds) {
  if (builds == nullptr || builds->builds.size() != 1) {
    return nullptr;
  }
  const auto& pruning = builds->builds.front()->composite_pruning();
  return pruning ? &*pruning : nullptr;
}

bool PartOutsideRange(const plan::ScanNode& scan, int column, int64_t part,
                      plan::IntegerRange range) {
  const auto stats = scan.table->part_stats(part, scan.fields[Narrow<std::size_t>(column)]);
  if (!stats || stats->rows <= 0) {
    return false;
  }
  if (!stats->min || !stats->max) {
    return stats->null_count == stats->rows;
  }
  return *stats->min <= *stats->max && (*stats->max < range.min || *stats->min > range.max);
}

// Any eligible build can rule out a part (D2). Prefer the innermost join for row filtering (D1).
// When it only prunes parts, a higher join may fill the unused slot if filtering can safely skip
// the intervening probe work.
arrow::Result<std::optional<TableScanOperator::KeyScan>> KeyScanOf(
    const plan::ScanNode& scan, const PipelineBuilds* builds, const std::optional<LateScan>& late,
    int64_t part, ProfileNode* profile, bool prune_only = false) {
  // The schema-only sample precedes PrepareBuilds. Its filters are still unpublished
  // by construction. Profiled binds the scan after that sample and before any worker runs.
  ProfileNode* const slot =
      WantsChoice(profile, "key_scan") && profile->choices()->bound ? profile : nullptr;
  if (const auto* pruning = CompositePruningOf(builds)) {
    if (pruning->ranges) {
      for (std::size_t i = 0; i < pruning->columns.size(); ++i) {
        const int column = pruning->columns[i];
        if (PartOutsideRange(scan, column, part, (*pruning->ranges)[i])) {
          TraceChoice(slot, "runtime", "key_scan", plan::TraceOutcome::kApplied, "skip_part",
                      {{"join", 0}, {"column", column}});
          return TableScanOperator::KeyScan{
              .filter = nullptr, .column = column, .part_has_no_key = true};
        }
      }
    }
    return std::nullopt;
  }
  std::optional<TableScanOperator::KeyScan> row_filter;
  const plan::ProbeRowFilterBinding* setting = nullptr;
  std::optional<TableScanOperator::KeyScan> narrow_filter;
  std::optional<TableScanOperator::KeyScan> range_filter;
  std::vector<TableScanOperator::ExactKeyScan> exact;
  const JoinBuild::ComponentFilter* direct = nullptr;
  const JoinBuild::ComponentFilter* component = nullptr;
  const plan::ProbeRowFilterBinding* component_setting = nullptr;
  bool choose_rows = true;
  const std::size_t joins = builds == nullptr ? 0 : builds->joins.size();
  for (std::size_t i = 0; i < joins; ++i) {
    const std::optional<ProbeKey> key = ProbeKeyAt(scan, builds, late, i);
    if (!key.has_value()) {
      const auto at = joins - 1 - i;
      const auto& candidate = builds->builds[at]->component_filter();
      if (component == nullptr && !prune_only && candidate && candidate->bitmap != nullptr) {
        component = &*candidate;
        component_setting = builds->joins[at]->probe_row_filter.get();
        TraceChoice(slot, "runtime", "key_scan", plan::TraceOutcome::kApplied,
                    "component_candidate", {{"join", i}, {"column", candidate->column}});
        continue;
      }
      TraceChoice(slot, "runtime", "key_scan", plan::TraceOutcome::kRejected, "no_probe_key",
                  {{"join", i}});
      continue;
    }
    // Retry if the build belongs to the original search or can provide additional pruning.
    // A combined build can request a retry even when it did not publish a filter.
    if ((choose_rows || !key->crosses_probe_error_check) && key->build->needs_pruning_retry()) {
      TraceChoice(slot, "runtime", "key_scan", plan::TraceOutcome::kRejected, "pruning_retry",
                  {{"join", i}, {"column", key->column}});
      return arrow::Status::Invalid("cannot preserve part pruning for a combined join build");
    }
    const auto& filter = key->build->key_filter();
    if (filter == nullptr) {
      TraceChoice(slot, "runtime", "key_scan", plan::TraceOutcome::kSkipped, "unpublished",
                  {{"join", i}, {"column", key->column}});
      continue;
    }
    // The innermost build can supply only part pruning. A remapped filter can still be worth
    // applying row by row before the intervening joins.
    const bool additional_choice =
        !row_filter && !narrow_filter &&
        (key->remapped_key || (!range_filter && !key->crosses_probe_error_check));
    // A sampled filter can decline when the reader opens. Offer this path only when there
    // are no other row filters it could displace during planning.
    const bool sample_sparse_direct = joins == 1;
    const bool filter_rows = (choose_rows || additional_choice) &&
                             CanFilterRows(scan, *key, std::nullopt, sample_sparse_direct);
    // Keep the original key choice, including its row filter. Additional pruning must preserve
    // intervening predicate, residual and scalar cardinality checks.
    const bool original_pruning_key = choose_rows && (i == 0 || filter_rows);
    if ((original_pruning_key || !key->crosses_probe_error_check) &&
        PartHasNoKey(scan, *key, part)) {
      // TableScanOperator skips the part before opening it or using a row filter.
      TraceChoice(slot, "runtime", "key_scan", plan::TraceOutcome::kApplied, "skip_part",
                  {{"join", i}, {"column", key->column}});
      return TableScanOperator::KeyScan{
          .filter = nullptr, .column = key->column, .part_has_no_key = true};
    }
    // Two distinct columns suffice: only the eventual ordinary row filter can collide.
    const bool try_exact =
        exact.size() < 2 && (exact.empty() || exact.front().column != key->column);
    const bool add_exact = try_exact && CanFilterExactKeys(scan, *key, *filter, part);
    if (add_exact) {
      exact.push_back({.keys = filter, .column = key->column});
    }
    // PrepareBuilds pairs this bitmap only with the innermost hashed build.
    // Its row filter may have both a bitmap and a published key list.
    const auto& candidate = key->build->component_filter();
    const bool add_direct = candidate && candidate->bitmap && !prune_only && row_filter &&
                            row_filter->column != key->column &&
                            (!row_filter->filter->has_exact_bitmap() ||
                             row_filter->filter == builds->builds.back()->key_filter());
    if (add_direct) {
      direct = &*candidate;
    }
    const bool narrow = !filter_rows && !choose_rows && !row_filter && !narrow_filter &&
                        CanFilterRows(scan, *key, part);
    if (filter_rows) {
      // Disabling an existing filter across a potentially throwing probe step could expose
      // errors on rows that the normal plan omits. Keep that choice outside the switch.
      if (!key->crosses_probe_error_check) {
        setting = builds->joins[joins - 1 - i]->probe_row_filter.get();
      }
      row_filter = TableScanOperator::KeyScan{
          .filter = filter,
          .column = key->column,
          .sample_exact = sample_sparse_direct && !key->shared_group_prefilter &&
                          filter->has_exact_bitmap() &&
                          key->build->table()->layout() == JoinTable::Layout::kDirect};
    } else if (narrow) {
      narrow_filter = TableScanOperator::KeyScan{.filter = filter, .column = key->column};
    }
    // Retain the innermost interval path. A later interval can fill the unused row-filter slot
    // after an earlier build claimed the original pruning choice. If no earlier build claimed
    // that choice, the later join still uses the original row-filter rules.
    const bool try_range = (i == 0 || !choose_rows) && !row_filter && !range_filter;
    const bool range = try_range && CanFilterDenseRange(scan, *key, part);
    if (range) {
      range_filter = TableScanOperator::KeyScan{
          .filter = filter, .column = key->column, .use_dense_range = true};
    }
    if (slot != nullptr) {
      // Report only gates evaluated above. Never re-open a part or export its key bounds.
      const bool accepted = filter_rows || add_exact || add_direct || narrow || range;
      std::string_view reason = "ineligible";
      if (accepted) {
        reason = "candidate";
      } else if (key->crosses_probe_error_check) {
        reason = "error_barrier";
      } else if (!choose_rows && !additional_choice) {
        reason = "earlier_filter";
      }
      TraceChoice(slot, "runtime", "key_scan",
                  accepted ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected, reason,
                  {{"join", i},
                   {"column", key->column},
                   {"original", original_pruning_key},
                   {"remapped", key->remapped_key},
                   {"row_filter", filter_rows},
                   {"narrow", narrow},
                   {"try_exact", try_exact},
                   {"exact", add_exact || add_direct},
                   {"try_range", try_range},
                   {"range", range}});
    }
    choose_rows = choose_rows && !original_pruning_key;
  }
  const bool use_narrow = !row_filter && narrow_filter;
  if (!row_filter.has_value()) {
    row_filter = narrow_filter ? std::move(narrow_filter) : std::move(range_filter);
  }
  const auto extra = std::ranges::find_if(exact, [&](const auto& candidate) {
    return !row_filter.has_value() || row_filter->column != candidate.column;
  });
  if (extra != exact.end()) {
    if (!row_filter.has_value()) {
      row_filter = TableScanOperator::KeyScan{.filter = nullptr};
    }
    row_filter->exact = std::move(*extra);
  } else if (direct != nullptr && row_filter) {
    row_filter->exact =
        TableScanOperator::ExactKeyScan{.keys = direct->bitmap, .column = direct->column};
  }
  // Prefer every existing row filter. A component bitmap is only a fallback, and a
  // part that samples too few misses uses the ordinary unfiltered decoder.
  if (!row_filter && component != nullptr) {
    row_filter = TableScanOperator::KeyScan{
        .filter = component->bitmap, .column = component->column, .sample_exact = true};
    setting = component_setting;
  }
  // Apply the override after choosing all candidates. Disabling the ordinary attachment must
  // neither change part pruning nor promote another key past an error barrier.
  if (!prune_only && setting != nullptr && row_filter) {
    row_filter->probe_setting_read = setting->read;
    if (setting->disabled) {
      row_filter->filter.reset();
      row_filter->sample_exact = false;
    }
  }
  if (slot != nullptr && joins != 0) {
    if (prune_only) {
      // A routed period scan consumes only part_has_no_key, handled above.
      TraceChoice(slot, "runtime", "key_scan", plan::TraceOutcome::kSkipped, "period_route",
                  {{"row_filter_offered", row_filter.has_value()}});
    } else if (row_filter && !row_filter->filter && !row_filter->exact) {
      TraceChoice(slot, "runtime", "key_scan", plan::TraceOutcome::kSkipped, "knob_disabled");
    } else if (row_filter) {
      std::string_view reason = row_filter->filter ? "rows" : "exact_only";
      if (use_narrow) {
        reason = "narrow";
      } else if (row_filter->use_dense_range) {
        reason = "dense_range";
      } else if (row_filter->sample_exact) {
        reason = "sample_exact";
      }
      TraceChoice(slot, "runtime", "key_scan", plan::TraceOutcome::kApplied, reason,
                  {{"column", row_filter->filter ? row_filter->column : -1},
                   {"exact_column", row_filter->exact ? row_filter->exact->column : -1}});
    } else {
      TraceChoice(slot, "runtime", "key_scan", plan::TraceOutcome::kSkipped, "no_row_filter");
    }
  }
  return row_filter;
}

// One overload per logical node type: a node type without one fails to compile.
// The filter `node` may offer a grouped aggregate or direct UNION ALL probe, or none.
//
// One key, because the aggregate applies it to one column; the probe side's key by id, since that
// is what survives the nodes in between. The join must not emit an unmatched probe row -- dropping
// rows from the aggregate's input drops whole groups and so drops probe rows -- which is D1's rule
// (plan::ProbeDropsUnmatchedRows, which also excludes a null-aware anti join and a one-row join).
AggregateFilter ProbeAggregateFilter(const plan::JoinNode& node, const JoinShape& shape,
                                     const std::shared_ptr<JoinBuild>& build,
                                     std::span<const plan::AggregateCall> scalar) {
  if (build == nullptr || node.keys.size() != 1 || shape.probe == nullptr) {
    return {};
  }
  if (!plan::ProbeDropsUnmatchedRows(node.kind, node.build)) {
    return {};
  }
  const plan::BoundColumn& key =
      node.build == plan::BuildSide::kLeft ? node.keys.front().right : node.keys.front().left;
  if (key.id == plan::kNoColumnId) {
    return {};
  }
  AggregateFilter filter{
      .build = build, .key = key.id, .reuse_membership = plan::CanReuseMembershipBuild(node)};
  if (std::holds_alternative<plan::UnionAllNode>(*shape.probe) &&
      node.kind == plan::JoinKind::kInner && !build->spec()->any_null_equal() &&
      (key.type == plan::LogicalType::kInteger || key.type == plan::LogicalType::kBigInt)) {
    filter.union_probe = true;
  }
  if (auto columns = plan::GroupedBuildColumns(node, scalar)) {
    filter.grouped_columns = std::make_shared<const std::vector<int>>(*std::move(columns));
  }
  return filter;
}

// UNION ALL casts are computed below the union. An integer widening cannot
// fail on a rejected row. A narrowing cast, arithmetic or even a DECIMAL
// widening (malformed input may exceed its declared width) needs evaluation.
bool CanSkipUnionExpression(const plan::ExprPtr& expr) {
  if (!expr || expr->type == plan::LogicalType::kVarchar) {
    return false;
  }
  const auto* cast = std::get_if<plan::CastExpr>(&expr->node);
  if (cast != nullptr) {
    return cast->operand && plan::IsInteger(cast->operand->type) &&
           plan::IsExactWidening(cast->operand->type, expr->type) &&
           CanSkipUnionExpression(cast->operand);
  }
  return std::holds_alternative<plan::ColumnExpr>(expr->node) ||
         std::holds_alternative<plan::ConstantExpr>(expr->node);
}

// Remap the union output to this branch's own column ID. Project and Compute
// continue the mapping inside the part pipeline. Refuse any branch where
// removing a row could change another row or hide an expression error.
std::optional<AggregateFilter> UnionBranchFilter(const plan::UnionAllNode& node, std::size_t branch,
                                                 const AggregateFilter* above) {
  if (above == nullptr || !above->union_probe || branch >= node.columns.size()) {
    return std::nullopt;
  }
  const auto at = std::ranges::find(node.ids, above->key);
  const auto index = Narrow<std::size_t>(at - node.ids.begin());
  if (at == node.ids.end() || index >= node.columns[branch].size()) {
    return std::nullopt;
  }
  const auto& key = node.columns[branch][index];
  if (key.id == plan::kNoColumnId || key.type != above->build->spec()->keys().front().type) {
    return std::nullopt;
  }
  for (const auto* n = node.inputs[branch].get(); n != nullptr; n = PipelineInput(*n)) {
    if (std::holds_alternative<plan::ScanNode>(*n)) {
      return AggregateFilter{.build = above->build, .key = key.id, .union_probe = true};
    }
    if (const auto* project = std::get_if<plan::ProjectNode>(n)) {
      if (std::ranges::any_of(project->constants, [](const auto& value) {
            return value && value->type == plan::LogicalType::kVarchar;
          })) {
        return std::nullopt;
      }
    } else if (const auto* compute = std::get_if<plan::ComputeNode>(n);
               compute == nullptr || !std::ranges::all_of(compute->exprs, CanSkipUnionExpression)) {
      return std::nullopt;
    }
  }
  return std::nullopt;
}

// A build may prune a column that only the independent grouped scan reads. Never
// aggregate the NULL placeholders, or widen the build just to enable this shortcut.
bool RetainsGroupInput(const JoinBuildSpec& spec, const arrow::Schema& input,
                       std::span<const int> columns) {
  if (!std::cmp_equal(columns.size(), input.num_fields())) {
    return false;
  }
  // The parent gathers all retained fields in probe order, including fields
  // the group never reads. A new batch can overflow a binary array's offsets.
  for (int field = 0; field < spec.schema()->num_fields(); ++field) {
    if (spec.retains(field) && !arrow::is_fixed_width(spec.schema()->field(field)->type()->id())) {
      return false;
    }
  }
  for (int i = 0; i < input.num_fields(); ++i) {
    const int field = columns[Narrow<std::size_t>(i)];
    if (field < 0 || field >= spec.schema()->num_fields() || !spec.retains(field) ||
        !input.field(i)->type()->Equals(*spec.schema()->field(field)->type())) {
      return false;
    }
  }
  return true;
}

// An exact table count is only an upper bound after filtering. Count whole parts whose sole IN
// predicate accepts every row, discounting NULL join keys as the inner hash build does. A mixed
// or unknown part contributes nothing to this lower bound.
bool ExceedsExactKeyLimit(const plan::JoinNode& join) {
  const bool left = join.build == plan::BuildSide::kLeft;
  const auto* filter = std::get_if<plan::FilterNode>((left ? join.left : join.right).get());
  if (filter == nullptr || filter->predicates.size() != 1 || join.keys.size() != 1) {
    return false;
  }
  const auto& predicate = filter->predicates.front();
  const auto* scan = std::get_if<plan::ScanNode>(filter->input.get());
  if (scan == nullptr || predicate.kind != plan::Predicate::Kind::kIn || !predicate.column) {
    return false;
  }
  if (const auto rows = scan->table->exact_row_count();
      rows && *rows <= KeyFilter::kMaxPublishedKeys) {
    return false;
  }
  const auto& key = left ? join.keys.front().left : join.keys.front().right;
  const auto key_slot = TryNarrow<std::size_t>(key.index);
  const auto value_slot = TryNarrow<std::size_t>(predicate.column->index);
  if (!key_slot || *key_slot >= scan->fields.size() || !value_slot ||
      *value_slot >= scan->fields.size()) {
    return false;
  }
  int64_t remaining = KeyFilter::kMaxPublishedKeys;
  for (int64_t part = 0; part < scan->table->num_parts(); ++part) {
    const auto values = scan->table->part_stats(part, scan->fields[*value_slot]);
    if (!values || values->rows <= 0 || values->null_count != 0 || !values->min ||
        values->min != values->max ||
        !std::ranges::any_of(predicate.values, [&](const auto& constant) {
          const auto* value = std::get_if<Int128>(&constant.value);
          return value != nullptr && *value == *values->min;
        })) {
      continue;
    }
    const auto keys =
        key_slot == value_slot ? values : scan->table->part_stats(part, scan->fields[*key_slot]);
    if (keys && keys->rows == values->rows && keys->null_count >= 0 &&
        keys->null_count <= keys->rows) {
      const int64_t non_null = keys->rows - keys->null_count;
      if (non_null > remaining) {
        return true;
      }
      remaining -= non_null;
    }
  }
  return false;
}

// A scan of a retained shared result points at the producer's profile. The first build of the
// plan writes it; later builds of a part pipeline only read the node.
void NoteSharedProducer(ProfileNode& slot, const plan::Table& table) {
  if (slot.shared_producer() != nullptr) {
    return;
  }
  const ProfileNode* producer = nullptr;
  if (const auto* shared = dynamic_cast<const MaterializedTable*>(&table)) {
    producer = shared->shared_profile();
  } else if (const auto* part = dynamic_cast<const MaterializedGroupPartition*>(&table)) {
    producer = part->shared_profile();
  } else if (const auto* neighbors = dynamic_cast<const MaterializedRankJoin*>(&table)) {
    producer = neighbors->shared_profile();
  }
  if (producer != nullptr) {
    slot.set_shared_producer(producer);
  }
}

// All removed expressions must belong to this family. A single original value is used
// unchanged, and unmatched rows supply NULL. Keep the original call slots distinct so
// the group tables build and merge one accumulator per literal.
std::optional<RoutedSums> FindRoutedSums(const plan::GroupAggregateNode& node,
                                         const plan::ComputeNode& compute, ProfileNode* slot) {
  const auto reject = [&](std::string_view reason, std::size_t call = 0) {
    TraceChoice(slot, "physical", "routed_sums", plan::TraceOutcome::kRejected, reason,
                {{"call", call},
                 {"calls", node.aggregates.size()},
                 {"expressions", compute.exprs.size()},
                 {"limit", RoutedSums::kMaxBuckets}});
    return std::nullopt;
  };
  const auto input_width = Narrow<int>(plan::OutputIds(*compute.input).size());
  if (compute.exprs.size() != node.aggregates.size() || compute.exprs.size() < 2 ||
      compute.exprs.size() > RoutedSums::kMaxBuckets ||
      std::ranges::any_of(node.keys,
                          [input_width](const auto& key) { return key.index >= input_width; })) {
    return reject("shape");
  }
  RoutedSums result;
  for (std::size_t i = 0; i < node.aggregates.size(); ++i) {
    const auto& call = node.aggregates[i];
    if (call.kind != plan::AggKind::kSum || !call.arg || call.arg->index < input_width ||
        std::cmp_greater_equal(call.arg->index - input_width, compute.exprs.size())) {
      return reject("sum_argument", i);
    }
    const auto& expr = *compute.exprs[Narrow<std::size_t>(call.arg->index - input_width)];
    const bool exact_sum =
        (plan::IsInteger(expr.type) && expr.type != plan::LogicalType::kHugeInt) ||
        (expr.type == plan::LogicalType::kDecimal &&
         expr.type.width() <= plan::LogicalType::kMaxNarrowDecimalWidth);
    const auto* conditional = std::get_if<plan::CaseExpr>(&expr.node);
    if (!exact_sum || call.arg->type != expr.type || conditional == nullptr ||
        conditional->whens.size() != 1 || conditional->thens.size() != 1 ||
        !conditional->whens.front() || !conditional->thens.front() ||
        conditional->thens.front()->type != expr.type) {
      return reject("conditional_shape", i);
    }
    if (conditional->otherwise) {
      const auto* fallback = std::get_if<plan::ConstantExpr>(&conditional->otherwise->node);
      if (fallback == nullptr || !std::holds_alternative<std::monostate>(fallback->value.value)) {
        return reject("non_null_default", i);
      }
    }
    const auto* value = std::get_if<plan::ColumnExpr>(&conditional->thens.front()->node);
    const auto* condition = std::get_if<plan::PredicateExpr>(&conditional->whens.front()->node);
    if (value == nullptr || condition == nullptr ||
        condition->predicate.kind != plan::Predicate::Kind::kCompare ||
        condition->predicate.op != plan::CompareOp::kEq || condition->operands.size() != 1 ||
        !condition->operands.front() ||
        condition->operands.front()->type != plan::LogicalType::kVarchar) {
      return reject("selector_equality", i);
    }
    const auto* selector = std::get_if<plan::ColumnExpr>(&condition->operands.front()->node);
    const auto* literal = std::get_if<std::string>(&condition->predicate.constant.value);
    if (selector == nullptr || literal == nullptr || selector->index < 0 ||
        selector->index >= input_width || value->index < 0 || value->index >= input_width ||
        (i != 0 && (result.selector != selector->index || result.value != value->index))) {
      return reject("source_mismatch", i);
    }
    result.selector = selector->index;
    result.value = value->index;
    result.buckets.emplace_back(*literal, i);
  }
  std::ranges::sort(result.buckets, {}, &RoutedSums::Bucket::first);
  if (std::ranges::adjacent_find(result.buckets, {}, &RoutedSums::Bucket::first) !=
      result.buckets.end()) {
    return reject("duplicate_bucket");
  }
  TraceChoice(slot, "physical", "routed_sums", plan::TraceOutcome::kApplied, "disjoint_buckets",
              {{"selector", result.selector},
               {"value_column", result.value},
               {"buckets", result.buckets.size()}});
  return result;
}

// An integer key's inclusive range bounds its number of groups. Include a slot if
// any part contains NULL, since the pre-aggregate groups even rows the join will drop.
std::optional<Int128> ScanGroupDomain(const plan::ScanNode& scan, int field) {
  std::optional<Int128> min;
  std::optional<Int128> max;
  bool nullable = false;
  for (int64_t part = 0; part < scan.table->num_parts(); ++part) {
    const auto stats = scan.table->part_stats(part, field);
    if (!stats || stats->null_count < 0 || stats->null_count > stats->rows) {
      return std::nullopt;
    }
    nullable |= stats->null_count > 0;
    if (stats->rows == stats->null_count) {
      continue;
    }
    if (!stats->min || !stats->max || *stats->min > *stats->max) {
      return std::nullopt;
    }
    min = std::min(min.value_or(*stats->min), *stats->min);
    max = std::max(max.value_or(*stats->max), *stats->max);
  }
  const Int128 non_null = min && max ? *max - *min + 1 : Int128{0};
  return non_null + (nullable ? 1 : 0);
}

// If all SUMs use the same exact value and the selector comes entirely from the
// lookup, factor them into one subtotal per fact key and join key. Only those
// subtotals need to probe the lookup and evaluate the CASE expressions.
plan::LogicalNodePtr PreaggregateConditionalSums(const plan::LogicalNodePtr& node,
                                                 ProfileNode* slot) {
  const auto reject = [&](std::string_view reason) {
    TraceChoice(slot, "physical", "conditional_sums", plan::TraceOutcome::kRejected, reason);
    return node;
  };
  if (const auto* project = std::get_if<plan::ProjectNode>(node.get())) {
    auto input = PreaggregateConditionalSums(project->input, slot);
    return input == project->input ? node : plan::WithInputs(*node, {std::move(input)});
  }
  const auto* group = std::get_if<plan::GroupAggregateNode>(node.get());
  const auto* compute =
      group == nullptr ? nullptr : std::get_if<plan::ComputeNode>(group->input.get());
  const auto* join =
      compute == nullptr ? nullptr : std::get_if<plan::JoinNode>(compute->input.get());
  if (join == nullptr || join->kind != plan::JoinKind::kInner ||
      join->build != plan::BuildSide::kRight || join->keys.size() != 1 || !join->residual.empty() ||
      join->keys.front().null_equal || join->keys.front().left.type != plan::LogicalType::kBigInt ||
      join->verify_dimension_business_field || group->keys.size() != 2) {
    return reject("join_shape");
  }
  const auto* prefilter = std::get_if<plan::JoinNode>(join->left.get());
  const auto* fact = std::get_if<plan::ScanNode>(prefilter != nullptr &&
                                                         prefilter->kind == plan::JoinKind::kSemi &&
                                                         prefilter->shared_group_prefilter
                                                     ? prefilter->left.get()
                                                     : join->left.get());
  const auto sums = FindRoutedSums(*group, *compute, slot);
  if (fact == nullptr || !sums) {
    return reject(fact == nullptr ? "fact_shape" : "unsupported_sums");
  }
  const auto width = Narrow<int>(fact->fields.size());
  const auto fact_key = group->keys[0].index < width ? 0U : 1U;
  const auto& key = group->keys[fact_key];
  const auto& lookup_key = group->keys[1U - fact_key];
  const auto& join_key = join->keys.front().left;
  // Subtotals can change which representation of a DOUBLE group arrives first.
  if (sums->selector < width || sums->value >= width || key.index >= width ||
      lookup_key.index < width || lookup_key.type == plan::LogicalType::kDouble ||
      key.id == join_key.id || !plan::IsInteger(key.type) ||
      key.type == plan::LogicalType::kHugeInt) {
    return reject("unsafe_columns");
  }
  // Cap the size of the extra hash table, even with a very large fact scan.
  constexpr int64_t kMaxSubtotals = 1'048'576;
  constexpr int64_t kMinReduction = 16;
  const auto rows = fact->table->exact_row_count();
  const auto limit = std::min(kMaxSubtotals, rows.value_or(0) / kMinReduction);
  TraceChoice(slot, "physical", "subtotal_limit",
              limit > 0 ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected,
              rows ? "row_bound" : "unknown_rows",
              {{"rows", rows.value_or(-1)},
               {"reduction", kMinReduction},
               {"cap", kMaxSubtotals},
               {"limit", limit}});
  if (limit <= 0) {
    return reject("row_limit");
  }
  const auto group_domain = ScanGroupDomain(*fact, fact->fields[Narrow<std::size_t>(key.index)]);
  const auto join_domain =
      ScanGroupDomain(*fact, fact->fields[Narrow<std::size_t>(join_key.index)]);
  const bool fits =
      group_domain && join_domain && *group_domain != 0 && *join_domain <= limit / *group_domain;
  if (WantsChoice(slot, "subtotal_domains")) {
    const auto domain = [](const std::optional<Int128>& estimate) {
      return static_cast<int64_t>(
          std::min<Int128>(estimate.value_or(-1), std::numeric_limits<int64_t>::max()));
    };
    const std::string_view reason =
        !group_domain || !join_domain ? "missing_domain" : "domain_limit";
    TraceChoice(slot, "physical", "subtotal_domains",
                fits ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected,
                fits ? "within_limit" : reason,
                {{"group_domain", domain(group_domain)},
                 {"join_domain", domain(join_domain)},
                 {"limit", limit}});
  }
  if (!fits) {
    return reject("domain_limit");
  }

  const auto first_id = std::to_underlying(plan::MaxColumnId(*node));
  if (first_id > std::numeric_limits<std::uint32_t>::max() - 3) {
    return reject("no_column_ids");
  }
  const plan::ColumnId grouped_key{first_id + 1};
  const plan::ColumnId grouped_join_key{first_id + 2};
  const plan::ColumnId subtotal_id{first_id + 3};
  const auto& expr = *compute->exprs.front();
  const auto sum_type = group->aggregates.front().type;
  const plan::BoundColumn value{.index = sums->value,
                                .id = fact->ids[Narrow<std::size_t>(sums->value)],
                                .name = std::get<plan::CaseExpr>(expr.node).thens.front()->name,
                                .type = expr.type};
  // Each contribution fits a 64-bit value and the row count fits int64. A subtotal
  // therefore fits both HUGEINT and DECIMAL(38, scale), even for unmatched groups.
  plan::JoinNode lookup = *join;
  lookup.left = std::make_shared<const plan::LogicalNode>(
      plan::GroupAggregateNode{.input = join->left,
                               .keys = {key, join_key},
                               .key_ids = {grouped_key, grouped_join_key},
                               .aggregates = {{.kind = plan::AggKind::kSum,
                                               .arg = value,
                                               .type = sum_type,
                                               .id = subtotal_id,
                                               .span = group->aggregates.front().span}},
                               .span = group->span});
  lookup.keys.front().left.id = grouped_join_key;
  lookup.needed_above.clear();
  lookup.estimate = limit;
  lookup.left_input_estimate = limit;

  auto routed = *compute;
  routed.input = std::make_shared<const plan::LogicalNode>(std::move(lookup));
  for (auto& current : routed.exprs) {
    auto conditional = std::get<plan::CaseExpr>(current->node);
    const auto name = conditional.thens.front()->name;
    conditional.thens.front() = std::make_shared<const plan::Expr>(
        plan::Expr{.node = plan::ColumnExpr{.id = subtotal_id}, .type = sum_type, .name = name});
    conditional.otherwise.reset();  // the original fallback was NULL
    current = std::make_shared<const plan::Expr>(
        plan::Expr{.node = std::move(conditional), .type = sum_type, .name = current->name});
  }
  auto final = *group;
  final.input = std::make_shared<const plan::LogicalNode>(std::move(routed));
  final.keys[fact_key].id = grouped_key;
  for (auto& call : final.aggregates) {
    if (!call.arg) {
      return reject("missing_argument");
    }
    call.arg->type = sum_type;
  }
  TraceChoice(
      slot, "physical", "conditional_sums", plan::TraceOutcome::kApplied, "factor_subtotals",
      {{"fact_key", key.index}, {"join_key", join_key.index}, {"calls", final.aggregates.size()}});
  return plan::ResolveSubtreePositions(std::make_shared<const plan::LogicalNode>(std::move(final)));
}

// A widened producer can use the probe arrays directly when the only build value
// consumed is the BIGINT partition key. Check both positions and IDs.
std::optional<int> GroupedLookupField(const plan::GroupAggregateNode& group, ProfileNode* profile,
                                      const plan::ComputeNode* compute,
                                      std::span<const int> live_input) {
  const auto reject = [&](std::string_view reason) {
    TraceChoice(profile, "physical", "grouped_lookup", plan::TraceOutcome::kRejected, reason);
    return std::nullopt;
  };
  const auto* join =
      std::get_if<plan::JoinNode>(compute != nullptr ? compute->input.get() : group.input.get());
  if (join == nullptr || join->kind != plan::JoinKind::kInner ||
      join->build != plan::BuildSide::kRight || join->keys.size() != 1 ||
      join->keys.front().null_equal || !join->residual.empty() ||
      std::get_if<plan::ScanNode>(join->left.get()) == nullptr || !join->right ||
      group.keys.size() != 2 || group.aggregates.empty()) {
    return reject("join_shape");
  }

  const auto probe = plan::OutputIds(*join->left);
  const auto& probe_key = group.keys.front();
  const auto& build_key = group.keys.back();
  const auto lookup = plan::OutputIds(*join->right);
  const auto from_probe = [&](const plan::BoundColumn& column) {
    const auto slot = TryNarrow<std::size_t>(column.index);
    return slot && *slot < probe.size() && column.id != plan::kNoColumnId &&
           probe[*slot] == column.id;
  };
  const auto slot = TryNarrow<std::size_t>(build_key.index);
  if (!from_probe(probe_key) || !plan::IsInteger(probe_key.type) ||
      probe_key.type == plan::LogicalType::kHugeInt ||
      build_key.type != plan::LogicalType::kBigInt || build_key.id == plan::kNoColumnId || !slot ||
      *slot < probe.size()) {
    return reject("invalid_keys");
  }
  const auto field = *slot - probe.size();
  if (field >= lookup.size() || lookup[field] != build_key.id) {
    return reject("lookup_position");
  }

  if (compute != nullptr) {
    // Only BIGINT can produce the grouping key in one pass. Otherwise keep the
    // ordinary join's compact gather for sparse windows before the compute.
    if (join->keys.front().right.type != plan::LogicalType::kBigInt) {
      return reject("computed_lookup_key_type");
    }
    // The lookup leaves typed NULLs in all other build slots. LiveGroupedComputeInput
    // includes every expression input, even when the aggregate reads only its result.
    if (live_input.empty() || std::ranges::any_of(live_input, [&](int column) {
          return std::cmp_greater_equal(column, probe.size()) && column != build_key.index;
        })) {
      return reject("compute_build_input");
    }
    const auto& sum = group.aggregates.front();
    if (group.aggregates.size() != 1 || sum.kind != plan::AggKind::kSum || !sum.arg ||
        sum.type != plan::LogicalType::kDouble || sum.arg->type != sum.type ||
        compute->exprs.size() != 1 || compute->ids.size() != 1 ||
        compute->exprs.front()->type != sum.type || sum.arg->id != compute->ids.front() ||
        std::cmp_not_equal(sum.arg->index, probe.size() + lookup.size())) {
      return reject("computed_sum");
    }
    TraceChoice(profile, "physical", "grouped_lookup", plan::TraceOutcome::kApplied,
                "computed_probe_arrays", {{"field", field}, {"lookup_key", build_key.index}});
    return Narrow<int>(field);
  }

  for (const auto& call : group.aggregates) {
    if (call.kind == plan::AggKind::kCountStar && !call.arg) {
      continue;
    }
    if (!call.arg || !from_probe(*call.arg)) {
      return reject("argument_source");
    }
    const auto type = call.arg->type;
    const bool exact_sum = call.kind == plan::AggKind::kSum &&
                           ((plan::IsInteger(type) && type != plan::LogicalType::kHugeInt) ||
                            (type == plan::LogicalType::kDecimal &&
                             type.width() <= plan::LogicalType::kMaxNarrowDecimalWidth));
    if (call.kind != plan::AggKind::kCount && !exact_sum) {
      return reject("inexact_aggregate");
    }
  }
  TraceChoice(profile, "physical", "grouped_lookup", plan::TraceOutcome::kApplied, "probe_arrays",
              {{"field", field}, {"probe_key", probe_key.index}, {"lookup_key", build_key.index}});
  return Narrow<int>(field);
}

std::optional<unsigned> JoinKeyPresenceMask(const plan::Expr& expr, const plan::JoinNode& join,
                                            HashJoinOperator::FullJoinCounts& counts) {
  if (const auto* boolean = std::get_if<plan::BoolExpr>(&expr.node)) {
    if (boolean->op == plan::BoolOp::kNot) {
      if (boolean->args.size() != 1 || !boolean->args.front()) {
        return std::nullopt;
      }
      const auto child = JoinKeyPresenceMask(*boolean->args.front(), join, counts);
      if (!child) {
        return std::nullopt;
      }
      return 0b1111U ^ *child;
    }
    if (boolean->args.empty()) {
      return std::nullopt;
    }
    const bool conjunction = boolean->op == plan::BoolOp::kAnd;
    unsigned mask = conjunction ? 0b1111U : 0U;
    for (const auto& arg : boolean->args) {
      if (!arg) {
        return std::nullopt;
      }
      const auto child = JoinKeyPresenceMask(*arg, join, counts);
      if (!child) {
        return std::nullopt;
      }
      mask = conjunction ? mask & *child : mask | *child;
    }
    return mask;
  }
  using Kind = plan::Predicate::Kind;
  const auto* predicate = std::get_if<plan::PredicateExpr>(&expr.node);
  if (predicate == nullptr || predicate->operands.size() != 1 || !predicate->operands.front() ||
      predicate->predicate.kind != Kind::kIsNull) {
    return std::nullopt;
  }
  const auto* column = std::get_if<plan::ColumnExpr>(&predicate->operands.front()->node);
  if (column == nullptr || column->id == plan::kNoColumnId) {
    return std::nullopt;
  }
  for (const auto& key : join.keys) {
    const auto& probe = key.left;
    const auto& build = key.right;
    const bool on_probe = column->id == probe.id;
    if (!on_probe && column->id != build.id) {
      continue;
    }
    int& field = on_probe ? counts.probe_key : counts.build_key;
    const int index = on_probe ? probe.index : build.index;
    if (field >= 0 && field != index) {
      return std::nullopt;
    }
    field = index;
    return on_probe ? 0b0101U : 0b0011U;
  }
  return std::nullopt;
}

bool JoinCountLiteral(const plan::ExprPtr& expr, Int128 expected) {
  if (!expr || !plan::IsInteger(expr->type)) {
    return false;
  }
  const auto* literal = std::get_if<plan::ConstantExpr>(&expr->node);
  const auto* value = literal != nullptr ? std::get_if<Int128>(&literal->value.value) : nullptr;
  return value != nullptr && *value == expected;
}

std::optional<HashJoinOperator::FullJoinCounts> FindFullJoinCounts(
    const plan::AggregateNode& aggregate, const plan::ComputeNode& compute,
    const plan::JoinNode& join, ProfileNode* slot) {
  const auto decline =
      [&](std::string_view reason) -> std::optional<HashJoinOperator::FullJoinCounts> {
    TraceChoice(slot, "physical", "full_counts", plan::TraceOutcome::kRejected, reason,
                {{"kind", std::to_underlying(join.kind)},
                 {"keys", join.keys.size()},
                 {"residuals", join.residual.size()},
                 {"calls", aggregate.aggregates.size()}});
    return std::nullopt;
  };
  if (aggregate.aggregates.empty() || join.kind != plan::JoinKind::kFull ||
      join.build != plan::BuildSide::kRight || !join.residual.empty() || join.keys.empty() ||
      std::ranges::any_of(join.keys, &plan::JoinKey::null_equal) ||
      PipelineScan(compute.input, /*through_right_join=*/true, slot) != nullptr) {
    return decline("join_shape");
  }
  HashJoinOperator::FullJoinCounts counts;
  const auto width = plan::OutputIds(*compute.input).size();
  std::vector<bool> used(compute.exprs.size());
  for (const auto& call : aggregate.aggregates) {
    if (call.kind != plan::AggKind::kSum || call.type != plan::LogicalType::kHugeInt || !call.arg ||
        std::cmp_less(call.arg->index, width)) {
      return decline("aggregate_call");
    }
    const auto index = Narrow<std::size_t>(call.arg->index) - width;
    if (index >= compute.exprs.size() || !compute.exprs[index] ||
        !plan::IsInteger(compute.exprs[index]->type)) {
      return decline("missing_expression");
    }
    const auto* select = std::get_if<plan::CaseExpr>(&compute.exprs[index]->node);
    if (select == nullptr || select->whens.size() != 1 || select->thens.size() != 1 ||
        !select->whens.front() || !JoinCountLiteral(select->thens.front(), 1) ||
        !JoinCountLiteral(select->otherwise, 0)) {
      return decline("indicator_case");
    }
    const auto mask = JoinKeyPresenceMask(*select->whens.front(), join, counts);
    if (!mask) {
      return decline("key_presence");
    }
    TraceChoice(slot, "physical", "full_counts", plan::TraceOutcome::kApplied, "presence_mask",
                {{"call", counts.masks.size()}, {"expression", index}, {"mask", *mask}});
    counts.masks.push_back(*mask);
    used[index] = true;
  }
  if (!std::ranges::all_of(used, [](bool value) { return value; })) {
    return decline("unused_expression");
  }
  if (counts.probe_key < 0) {
    counts.probe_key = join.keys.front().left.index;
  }
  if (counts.build_key < 0) {
    counts.build_key = join.keys.front().right.index;
  }
  TraceChoice(slot, "physical", "full_counts", plan::TraceOutcome::kApplied, "count_matches",
              {{"probe_key", counts.probe_key},
               {"build_key", counts.build_key},
               {"calls", counts.masks.size()}});
  return counts;
}

struct FullCountGroups {
  plan::LogicalNodePtr node;
  const plan::ProjectNode* project = nullptr;

  [[nodiscard]] std::optional<int> GroupKey(int field) const {
    if (field < 0) {
      return std::nullopt;
    }
    if (project == nullptr) {
      return field;
    }
    if (std::cmp_greater_equal(field, project->columns.size())) {
      return std::nullopt;
    }
    return project->columns[Narrow<std::size_t>(field)].index;
  }
};

std::optional<FullCountGroups> FindFullCountGroups(const plan::LogicalNodePtr& input,
                                                   ProfileNode* slot) {
  const auto* project = std::get_if<plan::ProjectNode>(input.get());
  if (project != nullptr && std::ranges::any_of(project->constants, [](const auto& value) {
        return value.has_value();
      })) {
    TraceChoice(slot, "physical", "full_count_groups", plan::TraceOutcome::kRejected,
                "constant_projection");
    return std::nullopt;
  }
  const auto& node = project != nullptr ? project->input : input;
  const auto* group = std::get_if<plan::GroupAggregateNode>(node.get());
  if (group == nullptr || !group->aggregates.empty() || group->keys.empty()) {
    TraceChoice(slot, "physical", "full_count_groups", plan::TraceOutcome::kRejected,
                "not_distinct_keys");
    return std::nullopt;
  }
  if (PipelineScan(group->input, false, slot) == nullptr) {
    TraceChoice(slot, "physical", "full_count_groups", plan::TraceOutcome::kRejected,
                "no_pipeline");
    return std::nullopt;
  }
  if (!std::ranges::all_of(group->keys,
                           [](const auto& key) { return plan::IsInteger(key.type); })) {
    TraceChoice(slot, "physical", "full_count_groups", plan::TraceOutcome::kRejected,
                "non_integer");
    return std::nullopt;
  }
  TraceChoice(slot, "physical", "full_count_groups", plan::TraceOutcome::kApplied, "integer_keys",
              {{"keys", group->keys.size()}});
  return FullCountGroups{.node = node, .project = project};
}

// Deferred dimension readers consume partials directly. Ordinary split readers may
// feed another aggregate that depends on the original group order and batch boundaries.
struct SplitGroups {
  std::span<const plan::Predicate> predicates;
  bool deferred_dimension;
};

struct Builder {
  std::optional<int64_t> part;     // inside the pipeline of this part
  ProfileNode* slot = nullptr;     // the profile node of the operator built (nullptr: no profile)
  const LateScan* late = nullptr;  // the narrow scan of the part pipeline (late materialization)
  const PartitionTopN* top_n = nullptr;    // a top-N right above this node
  const PipelineBuilds* builds = nullptr;  // with `part`: the builds of the pipeline's joins
  // A grouped probe can remap an offered filter through filters and projections.
  // A direct UNION ALL probe checks each branch separately in UnionBranchFilter.
  const AggregateFilter* above = nullptr;
  bool keep_dense_probe = false;  // this chain feeds live-column compaction
  GroupingConsumer consumer;

  // The profile node of the operator's input `k` (per part as the operator is). A node's name,
  // detail and per-part flag are written by the first build of its plan (at planning time, before
  // the query runs); the builds of the other parts, on worker threads, only read them.
  [[nodiscard]] ProfileNode* Input(std::size_t k = 0) const {
    if (slot == nullptr) {
      return nullptr;
    }
    ProfileNode* input = slot->Child(k);
    if (input->per_part() != slot->per_part()) {
      input->set_per_part(slot->per_part());
    }
    return input;
  }
  void Name(std::string_view name, std::string detail = {}) const {
    if (slot != nullptr && slot->name().empty()) {
      slot->set_name(std::string(name));
      if (!detail.empty()) {
        slot->set_detail(std::move(detail));
      }
    }
  }

  // The fields of `node` a key filter could be applied to, from either source a run would take one
  // from: a join of this pipeline (ADR 0029's D1 and D2, KeyFilterCandidates) or a join above the
  // grouped aggregate or union this scan feeds. Only the conditions a plan decides, so the answer
  // is a candidate and never a fact; none outside a part pipeline, which is the only place either
  // is attached.
  //
  // More than one where the pipeline has joins above the innermost whose keys also reach the scan:
  // which of them a run reads depends on which builds publish a filter and on what each would
  // reject, neither of which a plan can know, so a report that named only the first would be read
  // as a claim about a filter in use. The innermost join is listed first.
  [[nodiscard]] std::vector<int> CandidateKeyFields(
      const plan::ScanNode& node, const std::optional<LateScan>& late_scan) const {
    if (!part.has_value()) {
      return {};
    }
    if (const auto* pruning = CompositePruningOf(builds)) {
      const auto [first, second] = pruning->columns;
      return first == second ? std::vector{first} : std::vector{first, second};
    }
    if (std::vector<int> columns = KeyFilterCandidates(node, builds, late_scan); !columns.empty()) {
      return columns;
    }
    // CanPublishKeyFilter here too, and for the same reason it is in ProbeKeyAt: this arm
    // reads its filter from a build as well, so a key no build can publish for has no candidate on
    // either of them. The run path tests it through `above->build->key_filter()`, which is null for
    // such a key -- the very implication a report cannot lean on.
    if (above == nullptr || above->build == nullptr || late_scan.has_value() ||
        !CanPublishKeyFilter(above->build->spec()) ||
        (!above->union_probe && !node.table->supports_scan_filter(ReadFields(node, nullptr)))) {
      return {};
    }
    const auto at = std::ranges::find(node.ids, above->key);
    if (at == node.ids.end()) {
      return {};
    }
    return {static_cast<int>(at - node.ids.begin())};
  }

  OperatorResult operator()(const plan::ScanNode& node) const {
    if (node.table == nullptr) {
      return arrow::Status::Invalid("scan without a table");
    }
    const std::optional<LateScan> late_scan =
        late == nullptr ? std::nullopt : std::optional<LateScan>(*late);
    // A dynamic join filter, where this scan is the probe side of a join whose build published one
    // (ADR 0029). Both halves are attached here and in the pushdown branch of the FilterNode below:
    // a scan takes one ScanFilter, and where it also has predicates of its own it applies the
    // conjunction of the two (MakeBothScanFilters).
    std::optional<TableScanOperator::KeyScan> key_scan;
    if (part.has_value()) {
      ARROW_ASSIGN_OR_RAISE(key_scan, KeyScanOf(node, builds, late_scan, *part, slot));
    }
    // A branch of a serial UNION ALL probe. The join prepares the build before
    // opening the first branch. Only the schema sample requests publication.
    // The full join still checks every survivor, including duplicate keys.
    if (above != nullptr && above->union_probe && part.has_value()) {
      const auto at = std::ranges::find(node.ids, above->key);
      if (at != node.ids.end()) {
        const auto& build = above->build;
        const int column = Narrow<int>(at - node.ids.begin());
        const ProbeKey key{.build = build.get(), .column = column};
        const auto record = [&](plan::TraceOutcome outcome, std::string_view reason) {
          TraceChoice(slot, "runtime", "key_scan", outcome, reason,
                      {{"column", column}, {"union_probe", 1}});
        };
        if (build->table() == nullptr) {
          build->SetFilterUse(JoinBuild::FilterUse::kDirectRange);
        } else if (!build->key_filter()) {
          record(plan::TraceOutcome::kSkipped, "unpublished");
        } else if (PartHasNoKey(node, key, *part)) {
          record(plan::TraceOutcome::kApplied, "skip_part");
          key_scan = TableScanOperator::KeyScan{
              .filter = nullptr, .column = column, .part_has_no_key = true};
        } else if (!CanFilterDenseRange(node, key, *part)) {
          record(plan::TraceOutcome::kSkipped, "no_row_filter");
        } else if (!build->TryUseUnionRangeFilter()) {
          record(plan::TraceOutcome::kRejected, "memory_retry");
        } else {
          record(plan::TraceOutcome::kApplied, "dense_range");
          key_scan = TableScanOperator::KeyScan{
              .filter = build->key_filter(), .column = column, .use_dense_range = true};
        }
      }
    }
    // A filter from a join above the grouped aggregate this scan feeds, where the scan still has
    // the column it groups by. Finding the key among `node.ids` is also the check that nothing
    // between here and the aggregate moved it: only a Filter keeps an id in place, which is the
    // same chain D1 requires. It yields to a filter of this scan's own, since a scan takes one.
    if (!key_scan.has_value() && above != nullptr && !above->union_probe && part.has_value() &&
        !late_scan.has_value() && above->build != nullptr &&
        (above->build->table() == nullptr || above->build->key_filter() != nullptr) &&
        node.table->supports_scan_filter(node.fields)) {
      const auto at = std::ranges::find(node.ids, above->key);
      const std::shared_ptr<const JoinTable>& table = above->build->table();
      const std::optional<int64_t> rows = node.table->exact_row_count();
      const bool eligible = at != node.ids.end() && rows.has_value();
      // Only the schema sample sees an unprepared build. The serial join prepares
      // the table before opening the probe, so workers never change this decision.
      if (eligible && table == nullptr) {
        above->build->SetFilterUse(JoinBuild::FilterUse::kFull);
      }
      // The same share the per-row filter is gated on, and for the same reason: a build holding
      // too many of the keys asked about rejects nothing and the scan pays the hash for it.
      if (eligible && table != nullptr && above->build->key_filter() != nullptr &&
          table->num_rows() <= *rows / kFilterBuildShare) {
        key_scan = TableScanOperator::KeyScan{
            .filter = above->build->key_filter(),
            .column = static_cast<int>(at - node.ids.begin()),
        };
      }
      if (above->build->key_filter() != nullptr && WantsChoice(slot, "group_filter")) {
        const std::string_view rejected = eligible ? "build_share" : "missing_key_or_rows";
        TraceChoice(slot, "runtime", "group_filter",
                    key_scan ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected,
                    key_scan ? "row_filter" : rejected,
                    {{"key", std::to_underlying(above->key)},
                     {"build_rows", table != nullptr ? table->num_rows() : -1},
                     {"rows", rows.value_or(-1)},
                     {"share", kFilterBuildShare}});
      }
    }
    if (slot != nullptr && slot->name().empty()) {
      NoteSharedProducer(*slot, *node.table);
    }
    Name(dynamic_cast<const MaterializedRankJoin*>(node.table.get()) != nullptr ? "RankNeighbors"
                                                                                : "Scan");
    // What a key filter could do here, which is all a plan knows and all `explain --physical`
    // reports: the planner's own conditions hold on this scan's field, and the conditions that
    // decide whether a filter is really attached are the build's at run time. Written on the first
    // build of the plan only, where the detail is still empty (Profiled fills it after this), and
    // the node is rewrapped for ExplainNode because a visitor sees the alternative and not the
    // LogicalNode holding it -- a copy of a scan's vectors, once per scan, at planning time.
    if (slot != nullptr && slot->detail().empty()) {
      if (const std::vector<int> columns = CandidateKeyFields(node, late_scan); !columns.empty()) {
        // Which of the two mechanisms this scan could take, which is not the same question as
        // whether a key reaches it: the per-row filter needs a filtered decoder over the fields
        // this scan reads, and a part the published keys are not in is skipped whole and needs
        // none (ADR 0029's D2). Without that decoder the honest claim is the narrower one.
        if (auto* choices = slot->choices(); choices != nullptr) {
          choices->key_candidates = columns.size();
        }
        const bool rows = CompositePruningOf(builds) == nullptr &&
                          node.table->supports_scan_filter(ReadFields(node, nullptr));
        TraceChoice(slot, "physical", "scan_candidate", plan::TraceOutcome::kApplied,
                    rows ? "row_filter_or_part_skip" : "part_skip_only",
                    {{"columns", columns.size()}});
        std::string on;
        for (const int column : columns) {
          on += (on.empty() ? "" : " or ") + ScanFieldName(node, column);
        }
        slot->set_detail(std::format("{}, {} candidate on {}",
                                     plan::ExplainNode(plan::LogicalNode(node)),
                                     rows ? "key filter" : "part skip", on));
      }
    }
    // Per part, so a reader can see the filter is in use. It is a metric and not the node's detail
    // because the plan-time build of this pipeline runs before the join's build exists and so
    // carries no filter -- and only that first build may write a name or a detail.
    if (key_scan.has_value() && slot != nullptr) {
      if (key_scan->filter != nullptr && !key_scan->sample_exact) {
        slot->Max("key_filter", MetricUnit::kCount, 1);
      }
      if (key_scan->exact.has_value()) {
        slot->Max("key_exact_filter", MetricUnit::kCount, 1);
      }
      if (key_scan->part_has_no_key) {
        slot->Add("key_pruned", MetricUnit::kCount, 1);
      }
    }
    return std::make_unique<TableScanOperator>(node.table, node.fields, part, late_scan,
                                               std::vector<plan::Predicate>{}, std::move(key_scan));
  }
  OperatorResult operator()(const plan::FilterNode& node) const {
    Name("Filter");
    if (!part.has_value() && late == nullptr && above == nullptr) {
      ARROW_ASSIGN_OR_RAISE(auto input, BuildQuantityFilteredInput(node, Input()));
      if (input != nullptr) {
        return std::make_unique<FilterOperator>(std::move(input), node.predicates);
      }
    }
    if (const auto* scan = std::get_if<plan::ScanNode>(node.input.get());
        scan != nullptr && scan->table != nullptr && part.has_value() &&
        scan->table->supports_scan_filter(ReadFields(*scan, late))) {
      // Filter pushdown (ADR 0020): the scan applies the predicates it can while it decodes.
      std::vector<plan::Predicate> pushed;
      std::vector<plan::Predicate> rest;
      for (const plan::Predicate& predicate : node.predicates) {
        const bool pushable = PushableToScan(predicate);
        if (WantsChoice(slot, "scan_predicate")) {
          TraceChoice(
              slot, "physical", "scan_predicate",
              pushable ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected,
              pushable ? "pushable" : "residual",
              {{"predicate", pushed.size() + rest.size()},
               {"kind", std::to_underlying(predicate.kind)},
               {"column", predicate.column ? std::to_underlying(predicate.column->id) : 0}});
        }
        (pushable ? pushed : rest).push_back(predicate);
      }
      if (!pushed.empty() && std::ranges::none_of(rest, [](const plan::Predicate& p) {
            return p.kind == plan::Predicate::Kind::kFalse;
          })) {
        TraceChoice(slot, "physical", "filter_placement", plan::TraceOutcome::kApplied, "decode",
                    {{"pushed", pushed.size()}, {"residuals", rest.size()}});
        ProfileNode* input_slot = Input();
        if (above != nullptr && above->build != nullptr) {
          TraceChoice(input_slot, "physical", "group_filter", plan::TraceOutcome::kSkipped,
                      "pushed_predicates", {{"key", std::to_underlying(above->key)}});
        }
        const bool names_it = input_slot != nullptr && input_slot->name().empty();
        if (names_it) {
          NoteSharedProducer(*input_slot, *scan->table);
          input_slot->set_name("Scan");
          input_slot->set_detail(std::format("{}, {} pushed predicate{}",
                                             plan::ExplainNode(*node.input), pushed.size(),
                                             pushed.size() == 1 ? "" : "s"));
        }
        const std::optional<LateScan> late_scan =
            late == nullptr ? std::nullopt : std::optional<LateScan>(*late);
        // What a key filter could do here, for `explain --physical`, and it is the same as on a
        // scan with no predicates of its own now that the two can be applied together.
        if (names_it) {
          std::string on;
          const auto candidates = KeyFilterCandidates(*scan, builds, late_scan);
          if (auto* choices = input_slot->choices(); choices != nullptr) {
            choices->pushed_predicates = pushed.size();
            choices->key_candidates = candidates.size();
            if (!candidates.empty()) {
              TraceChoice(input_slot, "physical", "scan_candidate", plan::TraceOutcome::kApplied,
                          "combined_row_filter", {{"columns", candidates.size()}});
            }
          }
          for (const int column : candidates) {
            on += (on.empty() ? "" : " or ") + ScanFieldName(*scan, column);
          }
          if (!on.empty()) {
            input_slot->set_detail(input_slot->detail() +
                                   std::format(", key filter candidate on {}", on));
          }
        }
        // **Both halves of ADR 0029 over pushed predicates.** The part test never needed the filter
        // slot -- a part no published key can be in is not read at all -- and the per-row filter no
        // longer competes for it either: the scan applies the conjunction of the two
        // (MakeBothScanFilters), which is the item that ADR deferred. A scan reaching here is
        // already decoding with a filter because of its predicates, so the key filter adds its own
        // cost and nothing else; measured 0.992x over the 22, with no query slower.
        ARROW_ASSIGN_OR_RAISE(auto key_scan,
                              KeyScanOf(*scan, builds, late_scan, *part, input_slot));
        if (key_scan.has_value() && input_slot != nullptr) {
          // The same two metrics as the branch above, now that the same two things can happen here:
          // a filter that runs unreported is one no test can assert and no profile can explain.
          if (key_scan->filter != nullptr && !key_scan->sample_exact) {
            input_slot->Max("key_filter", MetricUnit::kCount, 1);
          }
          if (key_scan->exact.has_value()) {
            input_slot->Max("key_exact_filter", MetricUnit::kCount, 1);
          }
          if (key_scan->part_has_no_key) {
            input_slot->Add("key_pruned", MetricUnit::kCount, 1);
          }
        }
        std::vector<bool> filter_only =
            FilterOnlyFields(node, *scan, pushed, rest, late, input_slot);
        ARROW_ASSIGN_OR_RAISE(
            auto input, Profiled(std::make_unique<TableScanOperator>(
                                     scan->table, scan->fields, part, late_scan, std::move(pushed),
                                     std::move(key_scan), std::move(filter_only)),
                                 node.input, input_slot));
        return std::make_unique<FilterOperator>(std::move(input), std::move(rest));
      }
      TraceChoice(slot, "physical", "filter_placement", plan::TraceOutcome::kRejected,
                  pushed.empty() ? "none_pushable" : "false_residual",
                  {{"residuals", node.predicates.size()}});
    } else {
      std::string_view reason = "no_decoder";
      if (scan == nullptr || scan->table == nullptr) {
        reason = "not_scan";
      } else if (!part) {
        reason = "serial";
      }
      TraceChoice(slot, "physical", "filter_placement", plan::TraceOutcome::kRejected, reason,
                  {{"residuals", node.predicates.size()}});
    }
    // `above` carried on: a Filter only removes rows, so it neither mints nor moves a ColumnId and
    // the key the aggregate below groups by is still the key the join above published (the field's
    // own contract). The branch over this one does not read it -- it builds the scan itself, from
    // the joins of the scan's own pipeline -- which is why an offer does not reach a scan whose
    // predicates are pushed. Not the filter slot: a scan applies the conjunction of the two.
    ARROW_ASSIGN_OR_RAISE(auto input, Build(node.input, part, Input(), late, nullptr, builds, above,
                                            false, consumer));
    return std::make_unique<FilterOperator>(std::move(input), node.predicates);
  }
  OperatorResult operator()(const plan::WindowNode& node) const {
    for (const auto& call : node.calls) {
      if (call.kind != plan::WindowCall::Kind::kAggregate) {
        if (call.frame || !call.frame_omitted) {
          return plan::UnsupportedError("W8: explicit ranking frames are not supported",
                                        call.over_span);
        }
        continue;
      }
      const bool whole = call.frame == plan::WindowCall::Frame::kWholePartition &&
                         call.frame_omitted && call.order_by.empty();
      const bool prefix = call.frame == plan::WindowCall::Frame::kRowsPrefix && !call.frame_omitted;
      if (!whole && !prefix) {
        return plan::UnsupportedError("W6–W8: deferred window frame", call.over_span);
      }
      if (call.aggregate == plan::AggKind::kCountDistinct) {
        return plan::UnsupportedError("W10a: window DISTINCT is not supported", call.span);
      }
    }
    Name("Window");
    // A serial boundary over a gathered upstream; runtime filters and top-N offers stop here.
    ARROW_ASSIGN_OR_RAISE(auto input, Build(node.input, std::nullopt, Input()));
    return std::make_unique<WindowOperator>(std::move(input), node.calls);
  }
  OperatorResult operator()(const plan::ComputeNode& node) const {
    Name("Compute");
    // A Compute appends, so its input's ids are its own: the key passes through unchanged unless it
    // *is* one of the appended expressions, which is a computed column and never a grouping key.
    const AggregateFilter* carried = above;
    if (carried != nullptr && std::ranges::contains(node.ids, carried->key)) {
      carried = nullptr;
    }
    const bool compact = builds != nullptr && builds->compact_compute == &node;
    TraceChoice(slot, "physical", "compute_layout", plan::TraceOutcome::kApplied,
                part ? "part_pipeline" : "parallel_batches",
                {{"compact", compact},
                 {"expressions", node.exprs.size()},
                 {"filter_offered", above != nullptr},
                 {"filter_carried", carried != nullptr}});
    ARROW_ASSIGN_OR_RAISE(
        auto input, Build(node.input, part, Input(), late, nullptr, builds, carried, compact));
    if (!part.has_value()) {  // over a whole input (an aggregation, a sort): batches in parallel
      return std::make_unique<ParallelComputeOperator>(std::move(input), node.exprs);
    }
    // Only the split grouped lookup consumes the computed column with a join selection.
    return std::make_unique<ComputeOperator>(
        std::move(input), node.exprs, compact ? builds->live_compute_input : std::vector<int>{},
        /*allow_selection=*/compact && builds->grouped_lookup.has_value());
  }
  OperatorResult operator()(const plan::ProjectNode& node) const {
    Name("Project");
    // A Project renames: the key arrives as one of *its* output ids, and what the input calls that
    // column is the id the matching entry reads. Without this remap the match at the aggregate
    // fails silently, since a Project mints a new id even for a column it only passes through.
    AggregateFilter remapped;
    const AggregateFilter* carried = nullptr;
    if (above != nullptr && above->quantity_probes != nullptr) {
      carried = above;
    } else if (above != nullptr) {
      for (std::size_t i = 0; i < node.ids.size() && i < node.columns.size(); ++i) {
        if (node.ids[i] == above->key && node.columns[i].id != plan::kNoColumnId) {
          remapped = AggregateFilter{.build = above->build,
                                     .key = node.columns[i].id,
                                     .grouped_columns = above->grouped_columns,
                                     .union_probe = above->union_probe};
          carried = &remapped;
          break;
        }
      }
    }
    // Project broadcasts each literal over the whole join batch. Keep the
    // original batch boundaries when that can overflow binary offsets.
    auto next = consumer;
    if (!next.scalar.empty() && std::ranges::any_of(node.constants, [](const auto& value) {
          return value && value->type == plan::LogicalType::kVarchar;
        })) {
      next.scalar = {};
    }
    ARROW_ASSIGN_OR_RAISE(auto input, Build(node.input, part, Input(), nullptr, nullptr, builds,
                                            carried, false, next));
    std::vector<int> columns;
    std::vector<std::shared_ptr<arrow::Scalar>> constants;
    columns.reserve(node.columns.size());
    for (std::size_t i = 0; i < node.columns.size(); ++i) {
      std::shared_ptr<arrow::Scalar> constant;
      if (!node.constants.empty()) {
        if (const std::optional<plan::Constant>& value = node.constants[i]; value.has_value()) {
          ARROW_ASSIGN_OR_RAISE(constant, plan::ToArrowScalar(*value));
        }
      }
      columns.push_back(node.columns[i].index);
      constants.push_back(std::move(constant));
    }
    return std::make_unique<ProjectOperator>(std::move(input), std::move(columns),
                                             std::move(constants));
  }
  OperatorResult operator()(const plan::AggregateNode& node) const {
    if (!part) {
      const auto* compute = std::get_if<plan::ComputeNode>(node.input.get());
      if (compute != nullptr && CanAverageUnionBatches(node, *compute)) {
        const auto& call = node.aggregates.front();
        TraceChoice(slot, "physical", "aggregate_path", plan::TraceOutcome::kApplied,
                    "decimal_batch_average", {{"width", compute->exprs.front()->type.width()}});
        Name("ParallelDecimalAverage");
        ARROW_ASSIGN_OR_RAISE(auto input, Build(compute->input, std::nullopt, Input()));
        return std::make_unique<ParallelComputeOperator>(std::move(input), compute->exprs, call);
      }
      const auto* join =
          compute != nullptr ? std::get_if<plan::JoinNode>(compute->input.get()) : nullptr;
      if (join != nullptr) {
        if (auto counts = FindFullJoinCounts(node, *compute, *join, slot)) {
          auto schema = AggregateSet::ResultSchema(node.aggregates);
          ARROW_ASSIGN_OR_RAISE(auto grouped,
                                BuildGroupedFullCount(compute->input, *join, *counts, schema));
          if (grouped != nullptr) {
            return grouped;
          }
          return BuildHashJoin(*join, std::move(counts), std::move(schema));
        }
      }
    }
    const auto x = OnlyDistinctColumn(node.aggregates, slot);
    const auto* scan = PipelineScan(node.input, false, slot);
    if (x && scan != nullptr) {
      TraceChoice(slot, "physical", "aggregate_path", plan::TraceOutcome::kApplied,
                  "group_then_count", {{"argument", x->index}});
      // COUNT(DISTINCT x) only: the rows grouped by x in parallel (partitioned GROUP BY), then
      // COUNT(x) over the groups. The same DOUBLE normalization groups x as COUNT(DISTINCT) does.
      const auto groups = std::make_shared<const plan::LogicalNode>(
          plan::GroupAggregateNode{.input = node.input, .keys = {*x}, .aggregates = {}});
      return (*this)(plan::AggregateNode{
          .input = groups, .aggregates = CountsOfKey(node.aggregates, *x), .span = node.span});
    }
    if (scan != nullptr) {
      ARROW_ASSIGN_OR_RAISE(Parts parts, PartsOf(node.input, *scan, slot));
      ARROW_ASSIGN_OR_RAISE(auto sample, parts.pipeline(0));
      const int width = sample->output_schema()->num_fields();
      if (TwoLevelAggregation({}, node.aggregates)) {
        TraceChoice(slot, "physical", "aggregate_path", plan::TraceOutcome::kApplied, "two_level",
                    {{"parts", parts.count}, {"calls", node.aggregates.size()}});
        Name("PartTwoLevelAggregate");
        // COUNT(DISTINCT) of several columns, or with other calls: grouped by each column in
        // parallel, then counted.
        const ScalarAggregateOperator serial(std::move(sample), node.aggregates);
        return WithBuilds(std::make_unique<PartTwoLevelAggregateOperator>(
                              std::move(parts.pipeline), parts.count, parts.sample, width,
                              std::vector<plan::BoundColumn>{}, node.aggregates,
                              serial.output_schema(), /*global=*/true),
                          parts.builds, slot);
      }
      // Aggregated per part, the parts' states merged in part order.
      TraceChoice(slot, "physical", "aggregate_path", plan::TraceOutcome::kApplied, "merge_parts",
                  {{"parts", parts.count}, {"calls", node.aggregates.size()}});
      Name("PartAggregate");
      return WithBuilds(std::make_unique<PartAggregateOperator>(
                            std::move(parts.pipeline), parts.count, width, node.aggregates),
                        parts.builds, slot);
    }
    if (!part && !node.aggregates.empty() &&
        std::ranges::all_of(node.aggregates, [](const auto& call) {
          return call.kind == plan::AggKind::kCountStar && !call.arg;
        })) {
      if (const auto* set = std::get_if<plan::SetOperationNode>(node.input.get());
          set != nullptr && IsLeftDistinctDifference(set->formula)) {
        // A retry drops the shared lookup, but the aggregate still observes only the row count.
        auto build_count = [source = node.input, calls = node.aggregates](
                               ProfileNode* aggregate_slot,
                               std::shared_ptr<EncodedLookupCache>* shared =
                                   nullptr) -> OperatorResult {
          const Builder aggregate{.slot = aggregate_slot};
          aggregate.Name("ScalarAggregate");
          ProfileNode* child = aggregate.Input();
          ARROW_ASSIGN_OR_RAISE(auto input, Profiled(Builder{.slot = child}.Set(
                                                         std::get<plan::SetOperationNode>(*source),
                                                         SetMode::kCountDifference, shared),
                                                     source, child));
          return std::make_unique<ScalarAggregateOperator>(std::move(input), calls);
        };
        std::shared_ptr<EncodedLookupCache> cache;
        ARROW_ASSIGN_OR_RAISE(auto count, build_count(slot, &cache));
        TraceChoice(slot, "physical", "aggregate_path", plan::TraceOutcome::kApplied,
                    cache != nullptr ? "encoded_difference" : "count_difference");
        if (cache == nullptr) {
          return count;
        }
        return std::make_unique<WithEncodedLookup>(std::move(count), std::move(cache),
                                                   std::move(build_count));
      }
    }
    TraceChoice(slot, "physical", "aggregate_path", plan::TraceOutcome::kApplied,
                x ? "distinct_without_pipeline" : "scalar");
    Name("ScalarAggregate");
    ARROW_ASSIGN_OR_RAISE(auto input, Build(node.input, std::nullopt, Input(), nullptr, nullptr,
                                            nullptr, nullptr, false, {.scalar = node.aggregates}));
    return std::make_unique<ScalarAggregateOperator>(std::move(input), node.aggregates);
  }
  OperatorResult BuildGroupedFullCount(const plan::LogicalNodePtr& logical,
                                       const plan::JoinNode& join,
                                       HashJoinOperator::FullJoinCounts counts,
                                       const std::shared_ptr<arrow::Schema>& schema) const {
    const auto reject = [&](std::string_view reason) {
      TraceChoice(slot, "physical", "full_count_groups", plan::TraceOutcome::kRejected, reason,
                  {{"keys", join.keys.size()}});
      return std::unique_ptr<Operator>{};
    };
    const auto left = FindFullCountGroups(join.left, slot);
    const auto right = FindFullCountGroups(join.right, slot);
    if (!left || !right) {
      return reject("input_shape");
    }
    const auto& left_group = std::get<plan::GroupAggregateNode>(*left->node);
    const auto& right_group = std::get<plan::GroupAggregateNode>(*right->node);
    if (join.keys.size() != left_group.keys.size() || join.keys.size() != right_group.keys.size()) {
      return reject("key_count");
    }
    std::vector<bool> used(join.keys.size());
    for (const auto& key : join.keys) {
      const auto a = left->GroupKey(key.left.index);
      const auto b = right->GroupKey(key.right.index);
      if (!a || a != b || *a < 0 || std::cmp_greater_equal(*a, used.size())) {
        return reject("position");
      }
      const auto index = Narrow<std::size_t>(*a);
      if (used[index] || left_group.keys[index].type != key.left.type ||
          right_group.keys[index].type != key.right.type || key.right.type != key.left.type) {
        return reject("duplicate_or_type");
      }
      used[index] = true;
    }
    const auto probe_key = left->GroupKey(counts.probe_key);
    const auto build_key = right->GroupKey(counts.build_key);
    if (!probe_key || !build_key || *probe_key < 0 || *build_key < 0 ||
        std::cmp_greater_equal(*probe_key, used.size()) ||
        std::cmp_greater_equal(*build_key, used.size())) {
      return reject("presence_key");
    }
    auto fallback = [logical, original = counts, schema](ProfileNode* fallback_slot) {
      return Profiled(Builder{.slot = fallback_slot}.BuildHashJoin(
                          std::get<plan::JoinNode>(*logical), original, schema),
                      logical, fallback_slot);
    };
    counts.probe_key = *probe_key;
    counts.build_key = *build_key;
    auto probe_tables = std::make_unique<GroupedFullJoinCountsOperator::Handoff>();
    auto build_tables = std::make_unique<GroupedFullJoinCountsOperator::Handoff>();
    const auto group_input = [this](const FullCountGroups& input,
                                    GroupedFullJoinCountsOperator::Handoff& output,
                                    std::size_t child) -> OperatorResult {
      auto* group_slot = Input(child);
      auto op = Builder{.slot = group_slot}.Grouped(std::get<plan::GroupAggregateNode>(*input.node),
                                                    false, nullptr, nullptr, false, &output);
      return Profiled(std::move(op), input.node, group_slot);
    };
    ARROW_ASSIGN_OR_RAISE(auto probe_input, group_input(*left, *probe_tables, 0));
    ARROW_ASSIGN_OR_RAISE(auto build_input, group_input(*right, *build_tables, 1));
    TraceChoice(slot, "physical", "full_count_groups", plan::TraceOutcome::kApplied,
                "matching_keys",
                {{"keys", join.keys.size()}, {"probe", *probe_key}, {"build", *build_key}});
    Name("GroupedFullJoinCounts");
    return std::make_unique<GroupedFullJoinCountsOperator>(
        std::move(probe_input), std::move(build_input), std::move(probe_tables),
        std::move(build_tables), std::move(counts), schema, std::move(fallback));
  }
  OperatorResult Grouped(const plan::GroupAggregateNode& node, bool check_widened_build,
                         const SplitGroups* split = nullptr, ProfileNode* guard_profile = nullptr,
                         bool allow_tuples = true,
                         PartGroupAggregateOperator::TableHandoff* handoff = nullptr) const {
    if (const plan::ScanNode* scan = PipelineScan(node.input, false, slot)) {
      const auto* compute = std::get_if<plan::ComputeNode>(node.input.get());
      auto routed_sums = compute != nullptr && split == nullptr && !check_widened_build
                             ? FindRoutedSums(node, *compute, slot)
                             : std::nullopt;
      const auto& input = routed_sums ? compute->input : node.input;
      // A filter the join above offered, if its key is one this aggregate **groups by**: then the
      // filter drops whole groups and never changes a surviving group's value, which is the whole
      // correctness argument. On any other column it would corrupt every aggregate, so the key has
      // to be found among key_ids and nowhere else. `keys[i]` is what the input calls that column.
      AggregateFilter inner;
      const AggregateFilter* below = nullptr;
      if (above != nullptr && above->quantity_probes != nullptr) {
        below = above;
      } else if (above != nullptr) {
        for (std::size_t i = 0; i < node.key_ids.size() && i < node.keys.size(); ++i) {
          if (node.key_ids[i] == above->key && node.keys[i].id != plan::kNoColumnId) {
            inner = AggregateFilter{.build = above->build, .key = node.keys[i].id};
            below = &inner;
            break;
          }
        }
      }
      if (above != nullptr && above->build != nullptr) {
        TraceChoice(slot, "physical", "group_filter",
                    below != nullptr ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected,
                    below != nullptr ? "group_key" : "not_grouped",
                    {{"key", std::to_underlying(above->key)}});
      }
      const bool dictionaries =
          split == nullptr && above == nullptr && !check_widened_build && handoff == nullptr;
      if (!dictionaries) {
        TraceChoice(slot, "physical", "dictionary_group", plan::TraceOutcome::kSkipped,
                    "pipeline_constraints",
                    {{"split", split != nullptr},
                     {"filter", above != nullptr},
                     {"widened", check_widened_build},
                     {"handoff", handoff != nullptr}});
      }
      const auto dictionary_keys =
          dictionaries ? FindDictionaryGroupKeys(node, *scan,
                                                 allow_tuples && top_n == nullptr && !part &&
                                                     late == nullptr && builds == nullptr,
                                                 slot)
                       : std::vector<DictionaryGroupKey>{};
      std::vector<DecodeGroupTuple::Tuple> tuples;
      std::vector<int> omitted;
      int64_t tuple_columns = 0;
      for (const auto& dictionary : dictionary_keys) {
        if (!dictionary.tuple_group_columns.empty()) {
          tuples.push_back(
              {.columns = dictionary.tuple_group_columns, .dictionary = dictionary.dictionary});
          omitted.insert(omitted.end(), dictionary.tuple_group_columns.begin() + 1,
                         dictionary.tuple_group_columns.end());
          tuple_columns += Narrow<int64_t>(dictionary.tuple_group_columns.size());
        }
      }
      if (slot != nullptr && !dictionary_keys.empty()) {
        slot->Max("group_key_dictionaries", MetricUnit::kCount,
                  Narrow<int64_t>(dictionary_keys.size()));
      }
      if (slot != nullptr && !tuples.empty()) {
        slot->Max("tuple_group_key_columns", MetricUnit::kCount, tuple_columns);
        slot->Max("tuple_group_key_dictionaries", MetricUnit::kCount,
                  Narrow<int64_t>(tuples.size()));
      }
      // IDs are assigned in first-seen order. When a label is a sort key, compare decoded labels
      // in the final TopN.
      const auto* partition_top_n = top_n;
      if (top_n != nullptr && std::ranges::any_of(dictionary_keys, [&](const auto& dictionary) {
            return std::ranges::any_of(top_n->keys, [&](const auto& key) {
              return key.column.index == dictionary.group_column;
            });
          })) {
        partition_top_n = nullptr;
      }
      auto keys = node.keys;
      for (const auto& dictionary : dictionary_keys) {
        keys[Narrow<std::size_t>(dictionary.group_column)].type = plan::LogicalType::kInteger;
      }
      std::ranges::sort(omitted, std::greater{});
      for (const int column : omitted) {
        keys.erase(keys.begin() + column);
      }
      auto live_input = compute != nullptr && compute->input != nullptr && !routed_sums &&
                                std::holds_alternative<plan::JoinNode>(*compute->input)
                            ? LiveGroupedComputeInput(node, *compute)
                            : std::vector<int>{};
      const auto* compact_compute = live_input.empty() ? nullptr : compute;
      std::optional<int> grouped_lookup;
      if (check_widened_build && top_n == nullptr) {
        if (split == nullptr) {
          grouped_lookup = GroupedLookupField(node, slot, nullptr, {});
        } else if (split->deferred_dimension && compact_compute != nullptr) {
          grouped_lookup = GroupedLookupField(node, slot, compact_compute, live_input);
        }
      }
      // The restriction stays in the pipeline. Only its build changes: it reads the
      // already prepared outer table instead of evaluating a clone of the outer joins.
      std::shared_ptr<JoinBuild> membership;
      if (above != nullptr && above->reuse_membership && below != nullptr && split == nullptr &&
          !check_widened_build) {
        // The membership join borrows the filter even though it stops the scan offer.
        above->build->SetFilterUse(JoinBuild::FilterUse::kFull);
        membership = std::make_shared<JoinBuild>(above->build, slot);
      }
      // Grouped per part, the parts' groups merged in part order.
      ARROW_ASSIGN_OR_RAISE(
          Parts parts, PartsOf(input, *scan, slot, nullptr, below, grouped_lookup, dictionary_keys,
                               compact_compute, std::move(live_input), membership));
      // The widened producer contains at most one join. Refuse it without reading its lookup
      // when the probe would request D2 and the lookup is certain to exceed its exact-key cap.
      if (check_widened_build && parts.count > 0 &&
          ProbeKeyAt(*scan, parts.builds.get(), std::nullopt, 0).has_value() &&
          ExceedsExactKeyLimit(*parts.builds->joins.back())) {
        // The rejected producer's temporary profile will be discarded. Keep its reason
        // on the guard that selects the independent plan.
        TraceChoice(guard_profile, "physical", "group_strategy", plan::TraceOutcome::kRejected,
                    "exact_key_limit",
                    {{"parts", parts.count}, {"limit", KeyFilter::kMaxPublishedKeys}});
        return std::unique_ptr<Operator>{};
      }
      ARROW_ASSIGN_OR_RAISE(auto sample, parts.pipeline(0));
      // The accumulator declarations keep their original, distinct computed argument slots.
      // The routed update reads the common source value column instead.
      const int width = sample->output_schema()->num_fields() +
                        (routed_sums ? Narrow<int>(routed_sums->buckets.size()) : 0);
      std::vector<PredicateEvaluator> domain_predicates;
      if (split != nullptr) {
        for (auto predicate : split->predicates) {
          if (!predicate.column || predicate.column->index < 0 ||
              std::cmp_greater_equal(predicate.column->index, node.keys.size())) {
            return arrow::Status::Invalid("split group: invalid domain key");
          }
          predicate.column = node.keys[Narrow<std::size_t>(predicate.column->index)];
          ARROW_ASSIGN_OR_RAISE(auto evaluator,
                                PredicateEvaluator::Make(predicate, *sample->output_schema()));
          domain_predicates.push_back(std::move(evaluator));
        }
      }
      const bool reuse_rows = above != nullptr && above->grouped_columns && below != nullptr &&
                              !check_widened_build && split == nullptr && handoff == nullptr &&
                              node.input.get() == input.get() &&
                              RetainsGroupInput(*above->build->spec(), *sample->output_schema(),
                                                *above->grouped_columns);
      // The output schema, as the serial operator names it.
      const GroupAggregateOperator serial(std::move(sample), keys, node.aggregates);
      if (TwoLevelAggregation(node.keys, node.aggregates)) {
        // COUNT(DISTINCT): an inner GROUP BY of the keys and each distinct column, an outer one
        // of the keys, both partitioned with the heavy keys spread (ADR 0014).
        TraceChoice(slot, "physical", "aggregate_path", plan::TraceOutcome::kApplied, "two_level",
                    {{"parts", parts.count}, {"calls", node.aggregates.size()}});
        Name("PartTwoLevelAggregate");
        return WithBuilds(std::make_unique<PartTwoLevelAggregateOperator>(
                              std::move(parts.pipeline), parts.count, parts.sample, width,
                              node.keys, node.aggregates, serial.output_schema(),
                              /*global=*/false),
                          parts.builds, slot);
      }
      Name("PartGroupAggregate",
           partition_top_n == nullptr
               ? std::string()
               : std::format("{} top-N per partition keep={}",
                             plan::ExplainNode(plan::LogicalNode(node)), partition_top_n->keep));
      auto layout = LocalGroupLayout::kAdaptive;
      if (handoff != nullptr) {
        layout = LocalGroupLayout::kPartitioned;
      } else if (grouped_lookup || (split != nullptr && split->deferred_dimension)) {
        // For split sums, update each table from its selection over the original batch.
        // Open retains the adaptive layout if fixed-key updates are unavailable.
        layout = LocalGroupLayout::kSingle;
      }
      if (slot != nullptr && slot->choices() != nullptr) {
        auto& choices = *slot->choices();
        choices.group_layout = "adaptive";
        if (layout == LocalGroupLayout::kPartitioned) {
          choices.group_layout = "partitioned_handoff";
        } else if (layout == LocalGroupLayout::kSingle) {
          choices.group_layout = split != nullptr ? "single_split" : "single_lookup";
        } else if (consumer.ordered_sum == &node) {
          choices.group_layout = "ordered_sum_candidate";
        }
        choices.partition_top_n = partition_top_n != nullptr;
        TraceChoice(slot, "physical", "group_strategy", plan::TraceOutcome::kApplied,
                    choices.group_layout,
                    {{"handoff", handoff != nullptr},
                     {"lookup", grouped_lookup.has_value()},
                     {"split", split != nullptr},
                     {"parts", parts.count},
                     {"width", width},
                     {"keys", keys.size()},
                     {"compact", compact_compute != nullptr}});
        if (top_n != nullptr) {
          TraceChoice(
              slot, "physical", "partition_limit",
              partition_top_n != nullptr ? plan::TraceOutcome::kApplied
                                         : plan::TraceOutcome::kRejected,
              partition_top_n != nullptr ? "ordered_keys" : "decode_sort_key",
              {{"sort_keys", top_n->keys.size()}, {"dictionaries", dictionary_keys.size()}});
        }
      }
      auto op = std::make_unique<PartGroupAggregateOperator>(
          std::move(parts.pipeline), parts.count, width, std::move(keys), node.aggregates,
          serial.output_schema(),
          partition_top_n == nullptr ? std::nullopt
                                     : std::optional<PartitionTopN>(*partition_top_n),
          layout);
      if (consumer.ordered_sum == &node) {
        op->AllowOrderedSum();
      } else if (reuse_rows) {
        op->UseBuildRows(above->build, *above->grouped_columns);
      }
      if (handoff != nullptr) {
        op->HandOffTables(*handoff);
      }
      if (tuples.size() > 1) {
        op->SetEncodedStringKeys();
      }
      if (routed_sums) {
        op->RouteConditionalSums(std::move(*routed_sums));
      }
      if (!domain_predicates.empty()) {
        op->SplitDomains(std::move(domain_predicates),
                         guard_profile == nullptr ? nullptr : guard_profile->Child(0));
      }
      auto grouped = WithBuilds(std::move(op), parts.builds, slot);
      if (!tuples.empty()) {
        auto fallback = [logical = std::make_shared<const plan::LogicalNode>(node)](
                            ProfileNode* fallback_slot) {
          return Profiled(
              Builder{.slot = fallback_slot}.Grouped(std::get<plan::GroupAggregateNode>(*logical),
                                                     /*check_widened_build=*/false, nullptr,
                                                     nullptr, /*allow_tuples=*/false),
              logical, fallback_slot);
        };
        return std::make_unique<DecodeGroupTuple>(std::move(grouped), std::move(tuples),
                                                  GroupAggregateSchema(node.keys, node.aggregates),
                                                  slot, std::move(fallback));
      }
      for (const auto& dictionary : dictionary_keys) {
        auto decoded = std::make_unique<DecodeGroupKey>(std::move(grouped), dictionary.group_column,
                                                        dictionary.dictionary, slot);
        ARROW_RETURN_NOT_OK(decoded->Init());
        grouped = std::move(decoded);
      }
      return grouped;
    }
    if (split != nullptr) {
      TraceChoice(guard_profile, "physical", "group_strategy", plan::TraceOutcome::kRejected,
                  "split_requires_pipeline", {{"top_n", top_n != nullptr}});
      return std::unique_ptr<Operator>{};
    }
    TraceChoice(slot, "physical", "group_strategy", plan::TraceOutcome::kApplied, "serial",
                {{"top_n", top_n != nullptr}});
    Name("GroupAggregate");
    ARROW_ASSIGN_OR_RAISE(auto input, Build(node.input, std::nullopt, Input()));
    return std::make_unique<GroupAggregateOperator>(std::move(input), node.keys, node.aggregates);
  }
  OperatorResult operator()(const plan::GroupAggregateNode& node) const {
    return Grouped(node, /*check_widened_build=*/false);
  }
  // ROLLUP, CUBE and GROUPING SETS (ADR 0038): over a part pipeline, every root set grouped per
  // part and merged in part order, the other sets merged from them; otherwise serially.
  OperatorResult operator()(const plan::GroupingSetsNode& node) const {
    return GroupingSets(node, {});
  }
  OperatorResult GroupingSets(const plan::GroupingSetsNode& node,
                              std::span<const plan::SortKey> order) const {
    if (const plan::ScanNode* scan = PipelineScan(node.input, false, slot)) {
      const auto keys = RollupLookup(node, *scan, order, slot);
      ARROW_ASSIGN_OR_RAISE(Parts parts,
                            PartsOf(node.input, *scan, slot, nullptr, nullptr, std::nullopt, keys));
      ARROW_ASSIGN_OR_RAISE(auto sample, parts.pipeline(0));
      const int width = sample->output_schema()->num_fields();
      // Filters and projections cannot expand the scan. Neither can a probing semi/anti/mark
      // join or a one-row join. Pair-producing joins need an actual unique build, checked at
      // Open after PrepareBuilds. Joins that also emit build rows end a part pipeline.
      auto row_bound = [checked = WideDecimalInputsChecked(node, slot), table = scan->table,
                        pipeline_builds = parts.builds, profile = slot] -> std::optional<int64_t> {
        if (!checked) {
          return std::nullopt;
        }
        if (pipeline_builds != nullptr) {
          for (const auto& build : pipeline_builds->builds) {
            const auto traits = plan::Traits(build->kind());
            if (traits.outputs_right && !traits.one_row &&
                (build->table() == nullptr || !build->table()->unique())) {
              TraceChoice(profile, "physical", "grouping_bound", plan::TraceOutcome::kRejected,
                          "unproved_unique_build");
              return std::nullopt;
            }
          }
        }
        const auto bound = table->exact_row_count();
        TraceChoice(profile, "physical", "grouping_bound",
                    bound ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected,
                    bound ? "scan_rows" : "unknown_rows", {{"rows", bound.value_or(-1)}});
        return bound;
      };
      Name("PartGroupingSets");
      auto op = std::make_unique<PartGroupingSetsOperator>(
          std::move(parts.pipeline), parts.count, width, node.keys, node.sets, node.aggregates,
          node.grouping, /*per_set=*/false, std::move(row_bound));
      if (keys.empty()) {
        return WithBuilds(std::move(op), parts.builds, slot);
      }
      if (slot != nullptr) {
        slot->Max("tuple_group_key_columns", MetricUnit::kCount, Narrow<int64_t>(node.keys.size()));
        slot->Max("tuple_group_key_dictionaries", MetricUnit::kCount, 1);
      }
      op->SetRootDictionary(keys.front().dictionary);
      auto fallback =
          [logical = std::make_shared<const plan::LogicalNode>(node)](ProfileNode* fallback_slot) {
            return Build(logical, std::nullopt, fallback_slot);
          };
      return std::make_unique<WithEncodedLookup>(WithBuilds(std::move(op), parts.builds, slot),
                                                 keys.front().dictionary, std::move(fallback));
    }
    Name("GroupingSets");
    ARROW_ASSIGN_OR_RAISE(auto input, Build(node.input, std::nullopt, Input()));
    return std::make_unique<GroupingSetsOperator>(std::move(input), node.keys, node.sets,
                                                  node.aggregates, node.grouping, false, slot);
  }
  // Only an immediate sort or top-N can hide a rollup's internal order. Other consumers
  // get the ordinary operator, so a ranking window can still request label partitioning.
  OperatorResult SortInput(const plan::SortNode& sort) const {
    auto* child = Input();
    if (const auto* sets = std::get_if<plan::GroupingSetsNode>(sort.input.get())) {
      return Profiled(Builder{.slot = child}.GroupingSets(*sets, sort.keys), sort.input, child);
    }
    return Build(sort.input, std::nullopt, child);
  }
  OperatorResult operator()(const plan::SortNode& node) const {
    TraceChoice(slot, "physical", "top_n", plan::TraceOutcome::kSkipped, "standalone_sort",
                {{"keys", node.keys.size()}});
    Name("Sort");
    ARROW_ASSIGN_OR_RAISE(auto input, SortInput(node));
    return std::make_unique<SortOperator>(std::move(input), node.keys);
  }
  OperatorResult operator()(const plan::LimitNode& node) const {
    // Limit(Sort) with a limit is a top-N: it keeps only limit + offset rows while it reads.
    const auto* sort = std::get_if<plan::SortNode>(node.input.get());
    if (sort != nullptr && node.limit.has_value() && *node.limit > 0) {
      const std::string detail =
          plan::ExplainNode(*node.input) + " " + plan::ExplainNode(plan::LogicalNode(node));
      if (const plan::ScanNode* scan = PipelineScan(sort->input, false, slot)) {
        // Every part keeps its own first rows, merged in part order.
        Name("PartTopN", detail);
        ARROW_ASSIGN_OR_RAISE(Parts parts, PartsOf(sort->input, *scan, slot));
        ARROW_ASSIGN_OR_RAISE(auto sample, parts.pipeline(0));
        int64_t keep = 0;
        if (__builtin_add_overflow(*node.limit, node.offset, &keep)) {
          keep = std::numeric_limits<int64_t>::max();
        }
        TraceChoice(slot, "physical", "top_n", plan::TraceOutcome::kApplied, "part_top_n",
                    {{"parts", parts.count}, {"keys", sort->keys.size()}});
        // The first sort key's table field, when its statistics can skip a part as the top-N runs.
        const std::optional<int> key_field = LeadingKeyField(sort->input, sort->keys.front());
        const auto pruning = [&](const std::shared_ptr<const std::vector<int64_t>>& kept) {
          return key_field.has_value()
                     ? std::optional(
                           TopNPruning{.table = scan->table, .field = *key_field, .parts = kept})
                     : std::nullopt;
        };
        // Late materialization (ADR 0016): the parts read only the columns the pipeline and the
        // keys use, when at most half of the parts can own a row of the result.
        auto split = LateSplit(sort->input, *scan, sort->keys);
        if (WantsChoice(slot, "late_materialization") || WantsChoice(slot, "late_gate")) {
          auto& decision = slot->choices()->late_materialization;
          if (!split.has_value()) {
            decision = "no_late_columns";
          } else if (keep > kMaxLateRows) {
            decision = "row_cap";
          } else {
            decision = keep > parts.count / 2 ? "part_share" : "narrow_scan";
          }
          // Report comparisons only. Even a capped keep count can reveal a literal LIMIT.
          TraceChoice(slot, "physical", "late_gate",
                      decision == "narrow_scan" ? plan::TraceOutcome::kApplied
                                                : plan::TraceOutcome::kRejected,
                      decision,
                      {{"parts", parts.count},
                       {"max_parts", parts.count / 2},
                       {"row_cap", kMaxLateRows},
                       {"over_cap", keep > kMaxLateRows},
                       {"over_share", keep > parts.count / 2},
                       {"late_columns", split ? std::ranges::count(split->late, true) : 0},
                       {"pruning_field", key_field.value_or(-1)}});
        }
        if (split.has_value() && keep <= kMaxLateRows && keep <= parts.count / 2) {
          const auto spec = std::make_shared<const LateScan>(std::move(*split));
          ARROW_ASSIGN_OR_RAISE(Parts narrow, PartsOf(sort->input, *scan, slot, spec));
          ARROW_ASSIGN_OR_RAISE(auto narrow_sample, narrow.pipeline(0));
          LateColumns columns{.table = scan->table,
                              .slots = {},
                              .fields = {},
                              .row_id = spec->row_id,
                              .parts = narrow.kept,
                              .narrow_schema = narrow_sample->output_schema()};
          for (std::size_t i = 0; i < spec->late.size(); ++i) {
            if (spec->late[i]) {
              columns.slots.push_back(static_cast<int>(i));
              columns.fields.push_back(scan->fields[i]);
            }
          }
          if (slot != nullptr) {
            slot->set_detail(std::format("{} late={} columns", detail, columns.slots.size()));
          }
          return WithBuilds(
              std::make_unique<PartTopNOperator>(
                  std::move(narrow.pipeline), narrow.count, sample->output_schema(), sort->keys,
                  *node.limit, node.offset, std::move(columns), pruning(narrow.kept)),
              narrow.builds, slot);
        }
        return WithBuilds(
            std::make_unique<PartTopNOperator>(std::move(parts.pipeline), parts.count,
                                               sample->output_schema(), sort->keys, *node.limit,
                                               node.offset, std::nullopt, pruning(parts.kept)),
            parts.builds, slot);
      }
      Name("TopN", detail);
      const bool offer = std::holds_alternative<plan::GroupAggregateNode>(*sort->input);
      TraceChoice(slot, "physical", "top_n", plan::TraceOutcome::kApplied,
                  offer ? "offer_partitions" : "global_top_n", {{"keys", sort->keys.size()}});
      if (offer) {
        // A partitioned GROUP BY below keeps only each partition's first rows (in parallel).
        int64_t keep = 0;
        if (__builtin_add_overflow(*node.limit, node.offset, &keep)) {
          keep = std::numeric_limits<int64_t>::max();
        }
        const PartitionTopN partition_top_n{.keys = sort->keys, .keep = keep};
        ARROW_ASSIGN_OR_RAISE(auto input,
                              Build(sort->input, std::nullopt, Input(), nullptr, &partition_top_n));
        return std::make_unique<SortOperator>(std::move(input), sort->keys, node.limit,
                                              node.offset);
      }
      ARROW_ASSIGN_OR_RAISE(auto input, SortInput(*sort));
      return std::make_unique<SortOperator>(std::move(input), sort->keys, node.limit, node.offset);
    }
    const std::string_view limit_reason = node.limit ? "zero_limit" : "offset_only";
    TraceChoice(slot, "physical", "top_n", plan::TraceOutcome::kRejected,
                sort != nullptr ? limit_reason : "no_sort");
    std::unique_ptr<Operator> input;
    if (const plan::ScanNode* scan = PipelineScan(node.input, false, slot)) {
      // No part needs more than limit + offset rows.
      std::optional<int64_t> cap;
      if (node.limit.has_value()) {
        int64_t rows = 0;
        cap = __builtin_add_overflow(*node.limit, node.offset, &rows)
                  ? std::nullopt
                  : std::optional<int64_t>(rows);
      }
      const std::string_view missing = node.limit ? "overflow" : "offset_only";
      TraceChoice(slot, "physical", "partition_limit",
                  cap ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kSkipped,
                  cap ? "local_cap" : missing);
      ARROW_ASSIGN_OR_RAISE(
          input, Profiled(BuildPartUnion(node.input, *scan, cap, Input()), node.input, Input()));
    } else {
      ARROW_ASSIGN_OR_RAISE(input, Build(node.input, std::nullopt, Input()));
    }
    Name("Limit");
    return std::make_unique<LimitOperator>(std::move(input), node.limit, node.offset);
  }
  OperatorResult operator()(const plan::RowCountNode& node) const {
    const auto rows = node.table == nullptr ? std::nullopt : node.table->exact_row_count();
    if (!rows) {
      return arrow::Status::Invalid("RowCount over a table without an exact row count");
    }
    Name("RowCount");
    return std::make_unique<RowCountOperator>("count_star()", *rows);
  }
  OperatorResult operator()(const plan::JoinNode& node) const {
    return BuildHashJoin(node, std::nullopt, nullptr);
  }
  OperatorResult BuildHashJoin(const plan::JoinNode& node,
                               std::optional<HashJoinOperator::FullJoinCounts> counts,
                               std::shared_ptr<arrow::Schema> count_schema) const {
    // A join is a hash join (ADR 0022): a build of one input, probed by the other.
    ARROW_ASSIGN_OR_RAISE(JoinShape shape, ShapeOf(node));
    if (counts) {
      Name("FullJoinCounts");
    } else {
      Name(node.routes_periods ? "PeriodLookup" : "HashJoin");
    }
    std::shared_ptr<JoinBuild> build;
    std::unique_ptr<Operator> probe;
    // Keep dense selections inside a probe chain rooted at a grouped compute. A probe-only
    // lookup can also choose a mask independently for its own window.
    const bool carry_selection = keep_dense_probe && node.kind == plan::JoinKind::kInner &&
                                 !shape.probe_keys.empty() && node.residual.empty();
    if (part.has_value()) {
      // A probe of the part pipeline: its build was made with the pipeline (PartsOf), once for
      // all parts, and the operator that runs the pipeline prepares it. The part reaches the
      // probe input only, and only the probe input is profiled under this node.
      build = builds == nullptr ? nullptr : builds->Find(&node);
      if (build == nullptr) {
        return arrow::Status::Invalid("a hash join probe without its build");
      }
      if (const auto* scan = std::get_if<plan::ScanNode>(shape.probe.get());
          node.routes_periods && node.kind == plan::JoinKind::kInner &&
          node.build == plan::BuildSide::kRight && node.residual.empty() && scan != nullptr &&
          scan->table != nullptr && shape.probe_keys.size() == 1 && build->period_routes() &&
          scan->table->supports_mapped_scan_filter() &&
          scan->table->supports_scan_filter(scan->fields)) {
        ARROW_ASSIGN_OR_RAISE(const auto hint, KeyScanOf(*scan, builds, std::nullopt, *part, slot,
                                                         /*prune_only=*/true));
        if (slot != nullptr) {
          slot->Max("period_route", MetricUnit::kCount, 1);
        }
        return MakeRoutedPeriodScan(*scan, *part, shape.probe_keys.front(),
                                    *build->spec()->schema(), build->period_routes(),
                                    hint && hint->part_has_no_key);
      }
      ARROW_ASSIGN_OR_RAISE(probe, Build(shape.probe, part, Input(), nullptr, nullptr, builds,
                                         nullptr, carry_selection));
    } else {
      // A probe over a serial input (no part pipeline below it) prepares its own build at its
      // first Next, profiled under it after its input.
      ARROW_ASSIGN_OR_RAISE(build,
                            MakeJoinBuild(node, shape, slot == nullptr ? nullptr : slot->Child(1)));
      // Only a grouped or UNION ALL probe can use this serial build's optional filter. Let the
      // receiving scan or a membership join borrowing the build request publication.
      build->SetFilterUse(JoinBuild::FilterUse::kNone);
      const AggregateFilter offered = ProbeAggregateFilter(node, shape, build, consumer.scalar);
      ARROW_ASSIGN_OR_RAISE(probe,
                            Build(shape.probe, std::nullopt, Input(), nullptr, nullptr, nullptr,
                                  offered.build == nullptr ? nullptr : &offered, carry_selection));
    }
    ARROW_ASSIGN_OR_RAISE(
        std::unique_ptr<HashJoinOperator> join,
        HashJoinOperator::Make(std::move(probe), std::move(build), std::move(shape.probe_keys),
                               node.build, node.residual, /*prepares=*/!part.has_value()));
    if (part.has_value() && above != nullptr && above->quantity_probes != nullptr &&
        node.kind == plan::JoinKind::kAnti && node.build == plan::BuildSide::kRight &&
        node.residual.empty()) {
      join->UseEarlyQuantityFilter(above->quantity_probes);
    }
    if (keep_dense_probe && node.kind == plan::JoinKind::kInner) {
      join->KeepDenseProbe();
    }
    if (builds != nullptr && std::ranges::contains(builds->probe_only, &node)) {
      join->AllowProbeMask();
    }
    if (builds != nullptr && builds->grouped_lookup && !builds->joins.empty() &&
        builds->joins.front() == &node) {
      join->UseGroupedLookup(*builds->grouped_lookup);
    }
    if (counts) {
      join->UseFullJoinCounts(*std::move(counts), std::move(count_schema));
    }
    return join;
  }
  OperatorResult operator()(const plan::DependentJoinNode& node) const {
    // No operator runs a dependent join: the first pass of plan::Optimize replaces every one or
    // rejects the query, so only a plan a test builds by hand reaches here. kUnsupported, never
    // NotImplemented, so that such a plan exits 4 as the same query does (ADR 0023, ADR 0005).
    return plan::UnsupportedError("a correlated subquery is not supported", node.span);
  }
  OperatorResult operator()(const plan::UnionAllNode& node) const {
    // No part pipeline goes through a union (PipelineInput), so each input is planned on its own --
    // its part pipelines and builds its own -- and run one after another on the consumer's thread
    // (ADR 0036). A direct probe can pass a key filter to independent scan branches.
    if (part.has_value()) {
      return arrow::Status::Invalid("a UNION ALL inside a part pipeline");
    }
    Name("UnionAll");
    std::vector<std::unique_ptr<Operator>> inputs;
    std::vector<std::vector<int>> columns;
    inputs.reserve(node.inputs.size());
    columns.reserve(node.columns.size());
    for (std::size_t k = 0; k < node.inputs.size(); ++k) {
      const auto filter = UnionBranchFilter(node, k, above);
      ARROW_ASSIGN_OR_RAISE(auto input, Build(node.inputs[k], std::nullopt, Input(k), nullptr,
                                              nullptr, nullptr, filter ? &*filter : nullptr));
      inputs.push_back(std::move(input));
    }
    for (const std::vector<plan::BoundColumn>& input : node.columns) {
      std::vector<int>& picked = columns.emplace_back();
      for (const plan::BoundColumn& column : input) {
        picked.push_back(column.index);
      }
    }
    // Column i has one type in every input, as it has in the plan (the binder casts below the
    // union); the operator then checks each input's arrays against it.
    std::vector<plan::LogicalType> types;
    if (!node.columns.empty()) {
      for (const plan::BoundColumn& column : node.columns.front()) {
        types.push_back(column.type);
      }
    }
    for (std::size_t k = 1; k < node.columns.size(); ++k) {
      for (std::size_t i = 0; i < node.columns[k].size() && i < types.size(); ++i) {
        if (node.columns[k][i].type != types[i]) {
          return arrow::Status::Invalid("UNION ALL: column ", i, " is ", plan::ToString(types[i]),
                                        " in input 0 and ", plan::ToString(node.columns[k][i].type),
                                        " in input ", k);
        }
      }
    }
    ARROW_ASSIGN_OR_RAISE(std::unique_ptr<UnionAllOperator> union_all,
                          UnionAllOperator::Make(std::move(inputs), std::move(columns), types));
    return union_all;
  }
  enum class SetMode : std::uint8_t { kRows, kEncodeIntersection, kCountDifference };

  OperatorResult operator()(const plan::SetOperationNode& node) const {
    return Set(node, SetMode::kEncodeIntersection);
  }

  OperatorResult Set(const plan::SetOperationNode& node, SetMode mode,
                     std::shared_ptr<EncodedLookupCache>* shared = nullptr) const {
    // Read operands in written order. Distinct intersections and left-associated differences
    // need only the presence of each key, so part workers can discard repeated keys.
    if (part.has_value()) {
      return arrow::Status::Invalid("a set operation inside a part pipeline");
    }
    if (node.columns.size() != node.inputs.size()) {
      return arrow::Status::Invalid("set operation: ", node.columns.size(), " column lists for ",
                                    node.inputs.size(), " inputs");
    }
    std::vector<SetInputPipeline> pipelines;
    pipelines.reserve(node.inputs.size());
    const bool intersection = node.inputs.size() > 1 && IsDistinctIntersection(node.formula);
    const bool distinct_membership =
        intersection || (node.inputs.size() > 1 && IsLeftDistinctDifference(node.formula));
    for (std::size_t k = 0; k < node.inputs.size(); ++k) {
      std::vector<int> picked;
      picked.reserve(node.columns[k].size());
      for (const auto& column : node.columns[k]) {
        picked.push_back(column.index);
      }
      auto input = node.inputs[k];
      const auto* scan = distinct_membership ? PipelineScan(input, false, slot) : nullptr;
      // Only membership matters. Bypass a keys-only aggregate directly below the set
      // operation; a limit or offset above it would make the deduplication observable.
      // Keep worker-local adaptive deduplication to bound work on duplicate-heavy parts.
      if (distinct_membership) {
        const auto* group = std::get_if<plan::GroupAggregateNode>(input.get());
        if (group != nullptr && !group->keys.empty() && group->aggregates.empty() &&
            std::ranges::all_of(node.columns[k], [&](const auto& column) {
              return column.index >= 0 && std::cmp_less(column.index, group->keys.size()) &&
                     column.type == group->keys[static_cast<std::size_t>(column.index)].type &&
                     (k != 0 || column.type != plan::LogicalType::kDouble);
            })) {
          if (const auto* group_scan = PipelineScan(group->input, false, slot)) {
            for (int& column : picked) {
              column = group->keys[static_cast<std::size_t>(column)].index;
            }
            input = group->input;
            scan = group_scan;
          }
        }
      }
      pipelines.push_back({.node = std::move(input),
                           .scan = scan,
                           .columns = std::move(picked),
                           .output = node.columns[k]});
    }
    std::shared_ptr<EncodedLookupCache> cache;
    std::shared_ptr<GroupKeyDictionary> dictionary;
    if (mode == SetMode::kEncodeIntersection && intersection) {
      cache = std::make_shared<EncodedLookupCache>();
      dictionary = std::make_shared<GroupKeyDictionary>();
    } else if (shared != nullptr) {
      cache = std::make_shared<EncodedLookupCache>();
    }
    if (cache == nullptr || !distinct_membership) {
      TraceChoice(slot, "physical", "set_dictionary", plan::TraceOutcome::kSkipped,
                  distinct_membership ? "no_cache" : "multiplicity_required");
    }
    const auto lookup_keys = cache == nullptr || !distinct_membership
                                 ? std::vector<DictionaryGroupKey>{}
                                 : SharedSetLookupKeys(pipelines, cache, dictionary, slot);
    if (lookup_keys.empty()) {
      dictionary.reset();
    } else if (shared != nullptr) {
      *shared = cache;
    }
    const bool bitmap = dictionary != nullptr && lookup_keys.front().tuple_group_columns.size() ==
                                                     node.columns.front().size();
    const std::string_view encoded_mode = bitmap ? "bitmap" : "tuple";
    TraceChoice(slot, "physical", "set_layout", plan::TraceOutcome::kApplied,
                lookup_keys.empty() ? "original_columns" : encoded_mode,
                {{"inputs", pipelines.size()},
                 {"membership", distinct_membership},
                 {"intersection", intersection}});
    Name("SetOperation");
    if (slot != nullptr && !lookup_keys.empty()) {
      slot->Max("shared_lookup_tuple_columns", MetricUnit::kCount,
                Narrow<int64_t>(lookup_keys.front().tuple_group_columns.size()));
    }
    std::vector<std::unique_ptr<Operator>> inputs;
    std::vector<std::vector<int>> columns;
    arrow::FieldVector decoded_fields;
    inputs.reserve(pipelines.size());
    columns.reserve(pipelines.size());
    for (std::size_t k = 0; k < pipelines.size(); ++k) {
      auto& [input, scan, picked, output] = pipelines[k];
      const auto original = k == 0 && dictionary != nullptr ? picked : std::vector<int>{};
      std::span<const DictionaryGroupKey> dictionaries;
      if (!lookup_keys.empty()) {
        dictionaries = std::span(lookup_keys).subspan(k, 1);
        for (const int column :
             std::span(dictionaries.front().tuple_group_columns).subspan(1) | std::views::reverse) {
          picked.erase(picked.begin() + column);
        }
      }
      ProfileNode* input_profile = Input(k);
      std::shared_ptr<arrow::Schema> source_schema;
      ARROW_ASSIGN_OR_RAISE(
          auto op, scan == nullptr
                       ? Build(input, std::nullopt, input_profile)
                       : Profiled(BuildPartUnion(input, *scan, std::nullopt, input_profile, nullptr,
                                                 picked, dictionaries, bitmap, &source_schema),
                                  input, input_profile));
      // The decoder needs original field names even when the part sink projects only the keys.
      const auto& input_schema = source_schema != nullptr ? source_schema : op->output_schema();
      for (std::size_t i = 0; i < original.size(); ++i) {
        const int column = original[i];
        if (column < 0 || column >= input_schema->num_fields()) {
          return arrow::Status::Invalid("encoded set operation column outside its input");
        }
        decoded_fields.push_back(
            arrow::field(input_schema->field(column)->name(), plan::ToArrow(output[i].type)));
      }
      inputs.push_back(std::move(op));
      if (source_schema != nullptr) {
        std::ranges::iota(picked, 0);
      }
      columns.push_back(std::move(picked));
    }
    std::vector<plan::LogicalType> types;
    if (!node.columns.empty()) {
      for (const plan::BoundColumn& column : node.columns.front()) {
        types.push_back(column.type);
      }
    }
    for (std::size_t k = 1; k < node.columns.size(); ++k) {
      for (std::size_t i = 0; i < node.columns[k].size() && i < types.size(); ++i) {
        if (node.columns[k][i].type != types[i]) {
          return arrow::Status::Invalid("set operation: column ", i, " is ",
                                        plan::ToString(types[i]), " in input 0 and ",
                                        plan::ToString(node.columns[k][i].type), " in input ", k);
        }
      }
    }
    if (!lookup_keys.empty()) {
      const auto& tuple = lookup_keys.front().tuple_group_columns;
      types[static_cast<std::size_t>(tuple.front())] = plan::LogicalType::kInteger;
      for (const int column : std::span(tuple).subspan(1) | std::views::reverse) {
        types.erase(types.begin() + column);
      }
    }
    ARROW_ASSIGN_OR_RAISE(
        std::unique_ptr<SetOperationOperator> set_operation,
        SetOperationOperator::Make(std::move(inputs), std::move(columns), types, node.formula));
    if (mode == SetMode::kCountDifference) {
      set_operation->CountOnlyDifference();
    }
    if (dictionary != nullptr) {
      set_operation->set_profile(slot);
      if (bitmap) {
        set_operation->IntersectTupleIds(dictionary);
      }
      std::vector<DecodeGroupTuple::Tuple> tuples{
          {.columns = lookup_keys.front().tuple_group_columns, .dictionary = dictionary}};
      auto encoded = std::make_unique<DecodeGroupTuple>(std::move(set_operation), std::move(tuples),
                                                        arrow::schema(std::move(decoded_fields)),
                                                        slot, DecodeGroupTuple::Fallback{});
      auto fallback =
          [logical = std::make_shared<const plan::LogicalNode>(node)](ProfileNode* fallback_slot) {
            return Profiled(Builder{.slot = fallback_slot}.Set(
                                std::get<plan::SetOperationNode>(*logical), SetMode::kRows),
                            logical, fallback_slot);
          };
      return std::make_unique<WithEncodedLookup>(std::move(encoded), std::move(cache),
                                                 std::move(fallback));
    }
    return set_operation;
  }
};

bool IsIntegerZero(const plan::Constant& constant) {
  const auto* value = std::get_if<Int128>(&constant.value);
  return value != nullptr && *value == 0 && plan::IsInteger(constant.type);
}

std::optional<int> PositiveCoalesceColumn(const plan::Expr& expr) {
  const auto* comparison = std::get_if<plan::PredicateExpr>(&expr.node);
  if (comparison == nullptr || comparison->predicate.kind != plan::Predicate::Kind::kCompare ||
      comparison->predicate.op != plan::CompareOp::kGt ||
      !IsIntegerZero(comparison->predicate.constant) || comparison->operands.size() != 1 ||
      comparison->operands.front() == nullptr || !comparison->predicate.column ||
      comparison->predicate.column->index != 0) {
    return std::nullopt;
  }
  const plan::Expr& operand = *comparison->operands.front();
  const auto* coalesce = std::get_if<plan::CaseExpr>(&operand.node);
  if (coalesce == nullptr || coalesce->whens.size() != 1 || coalesce->whens.front() != nullptr ||
      coalesce->thens.size() != 1 || coalesce->thens.front() == nullptr ||
      coalesce->otherwise == nullptr || comparison->predicate.constant.type != operand.type ||
      comparison->predicate.column->type != operand.type) {
    return std::nullopt;
  }
  const auto* fallback = std::get_if<plan::ConstantExpr>(&coalesce->otherwise->node);
  const plan::Expr& value = *coalesce->thens.front();
  const auto* column = std::get_if<plan::ColumnExpr>(&value.node);
  if (fallback == nullptr || !IsIntegerZero(fallback->value) || column == nullptr ||
      (value.type != plan::LogicalType::kBigInt && value.type != plan::LogicalType::kHugeInt) ||
      !plan::IsExactWidening(value.type, operand.type)) {
    return std::nullopt;
  }
  return column->index;
}

const plan::JoinNode* RightBuiltLeftJoin(const plan::LogicalNodePtr& node) {
  const auto* join = std::get_if<plan::JoinNode>(node.get());
  if (join == nullptr || join->kind != plan::JoinKind::kLeft ||
      join->build != plan::BuildSide::kRight || join->left == nullptr || join->right == nullptr ||
      join->keys.empty() || !join->residual.empty()) {
    return nullptr;
  }
  return join;
}

// Skipping a group must not hide an error finalizing its aggregate. These sums fit in
// 38 digits even at the maximum int64 row count, with neither per-add overflow nor rescaling.
bool CanDropQuantityGroup(const plan::AggregateCall& call) {
  if (call.kind != plan::AggKind::kSum || !call.arg) {
    return false;
  }
  const plan::LogicalType input = call.arg->type;
  if (plan::IsInteger(input)) {
    return input != plan::LogicalType::kHugeInt && call.type == plan::LogicalType::kHugeInt;
  }
  return input == plan::LogicalType::kDecimal && input.width() <= 18 &&
         call.type == plan::LogicalType::Decimal(38, input.scale());
}

std::shared_ptr<const JoinQuantityProbes> GroupInputQuantityProbes(
    const plan::LogicalNodePtr& input, JoinQuantityProbes probes, ProfileNode* slot) {
  const auto decline = [&](std::string_view reason) -> std::shared_ptr<const JoinQuantityProbes> {
    TraceChoice(slot, "physical", "quantity_group", plan::TraceOutcome::kRejected, reason);
    return nullptr;
  };
  const auto* project = std::get_if<plan::ProjectNode>(input.get());
  const auto* group = std::get_if<plan::GroupAggregateNode>(
      project == nullptr ? input.get() : project->input.get());
  if (group == nullptr || !std::ranges::all_of(group->aggregates, CanDropQuantityGroup)) {
    return decline("unsafe_group");
  }
  const auto* anti = std::get_if<plan::JoinNode>(group->input.get());
  if (anti == nullptr || anti->kind != plan::JoinKind::kAnti ||
      anti->build != plan::BuildSide::kRight || !anti->residual.empty()) {
    return decline("anti_shape");
  }

  for (auto& probe : probes) {
    for (int& field : probe.keys) {
      if (field < 0) {
        return decline("missing_key");
      }
      if (project != nullptr) {
        const auto i = Narrow<std::size_t>(field);
        if (i >= project->columns.size() ||
            (!project->constants.empty() && project->constants[i])) {
          return decline("projected_constant");
        }
        field = project->columns[i].index;
      }
      if (field < 0 || !std::cmp_less(field, group->keys.size())) {
        return decline("non_group_key");
      }
      const auto& group_key = group->keys[Narrow<std::size_t>(field)];
      if (!plan::IsInteger(group_key.type)) {
        return decline("non_integer");
      }
      field = group_key.index;
    }
  }
  TraceChoice(slot, "physical", "quantity_group", plan::TraceOutcome::kApplied, "group_keys",
              {{"keys", group->keys.size()}, {"calls", group->aggregates.size()}});
  return std::make_shared<const JoinQuantityProbes>(std::move(probes));
}

OperatorResult BuildQuantityFilteredInput(const plan::FilterNode& filter, ProfileNode* slot) {
  const auto decline = [&](std::string_view reason) -> OperatorResult {
    TraceChoice(slot, "physical", "quantity_filter", plan::TraceOutcome::kRejected, reason,
                {{"predicates", filter.predicates.size()}});
    return nullptr;
  };
  const auto* compute = std::get_if<plan::ComputeNode>(filter.input.get());
  if (compute == nullptr || compute->exprs.size() != 1 || compute->exprs.front() == nullptr ||
      filter.predicates.size() != 1) {
    return decline("compute_shape");
  }
  const auto* disjunction = std::get_if<plan::BoolExpr>(&compute->exprs.front()->node);
  const auto& predicate = filter.predicates.front();
  if (disjunction == nullptr || disjunction->op != plan::BoolOp::kOr ||
      disjunction->args.size() != 2 || disjunction->args[0] == nullptr ||
      disjunction->args[1] == nullptr || predicate.kind != plan::Predicate::Kind::kIsTrue ||
      !predicate.column || predicate.column->type != plan::LogicalType::kBoolean) {
    return decline("predicate_shape");
  }
  auto lower_quantity = PositiveCoalesceColumn(*disjunction->args[0]);
  auto upper_quantity = PositiveCoalesceColumn(*disjunction->args[1]);
  if (!lower_quantity || !upper_quantity) {
    return decline("positive_coalesce");
  }
  if (*lower_quantity > *upper_quantity) {
    std::swap(lower_quantity, upper_quantity);
  }

  const auto* upper = RightBuiltLeftJoin(compute->input);
  if (upper == nullptr) {
    return decline("upper_join");
  }
  const auto* lower = RightBuiltLeftJoin(upper->left);
  if (lower == nullptr) {
    return decline("lower_join");
  }
  const auto base_width = Narrow<int>(plan::OutputIds(*lower->left).size());
  const auto lower_width = Narrow<int>(plan::OutputIds(*upper->left).size());
  const auto upper_width = Narrow<int>(plan::OutputIds(*compute->input).size());
  if (predicate.column->index != upper_width || *lower_quantity < base_width ||
      *lower_quantity >= lower_width || *upper_quantity < lower_width ||
      *upper_quantity >= upper_width) {
    return decline("quantity_positions");
  }
  if (std::ranges::any_of(upper->keys, [&](const plan::JoinKey& key) {
        return key.left.index < 0 || key.left.index >= base_width;
      })) {
    return decline(
        "upper_probe_keys");  // the upper probe must read its keys from the original input
  }

  ProfileNode* upper_slot = slot == nullptr ? nullptr : slot->Child(0);
  ProfileNode* lower_slot = upper_slot == nullptr ? nullptr : upper_slot->Child(0);
  ARROW_ASSIGN_OR_RAISE(auto upper_shape, ShapeOf(*upper));
  ARROW_ASSIGN_OR_RAISE(auto lower_shape, ShapeOf(*lower));
  ARROW_ASSIGN_OR_RAISE(
      auto upper_build,
      MakeJoinBuild(*upper, upper_shape, upper_slot == nullptr ? nullptr : upper_slot->Child(1)));
  ARROW_ASSIGN_OR_RAISE(
      auto lower_build,
      MakeJoinBuild(*lower, lower_shape, lower_slot == nullptr ? nullptr : lower_slot->Child(1)));
  const auto eligible_payload = [](const JoinBuild& build, int index) {
    const auto& schema = *build.spec()->schema();
    if (index >= schema.num_fields()) {
      return false;
    }
    const auto type = schema.field(index)->type()->id();
    return type == arrow::Type::INT64 || type == arrow::Type::DECIMAL128;
  };
  const int inner_index = *lower_quantity - base_width;
  const int outer_index = *upper_quantity - lower_width;
  const bool payloads =
      eligible_payload(*lower_build, inner_index) && eligible_payload(*upper_build, outer_index);
  AggregateFilter early;
  if (payloads) {
    early.quantity_probes = GroupInputQuantityProbes(
        lower->left,
        {JoinQuantityProbe{
             .build = lower_build, .keys = lower_shape.probe_keys, .quantity = inner_index},
         JoinQuantityProbe{
             .build = upper_build, .keys = upper_shape.probe_keys, .quantity = outer_index}},
        slot);
  }
  ARROW_ASSIGN_OR_RAISE(
      auto base,
      Build(lower->left, std::nullopt, lower_slot == nullptr ? nullptr : lower_slot->Child(0),
            nullptr, nullptr, nullptr, early.quantity_probes != nullptr ? &early : nullptr));
  ARROW_ASSIGN_OR_RAISE(
      auto lower_probe,
      HashJoinOperator::Make(std::move(base), lower_build, std::move(lower_shape.probe_keys),
                             lower->build, {}, /*prepares=*/true));
  if (payloads && lower_probe->output_schema()->num_fields() == lower_width) {
    TraceChoice(slot, "physical", "quantity_filter", plan::TraceOutcome::kApplied,
                "joined_payloads",
                {{"inner", inner_index},
                 {"outer", outer_index},
                 {"before_group", early.quantity_probes != nullptr}});
    lower_probe->UseJoinedQuantityFilter(upper_build, upper_shape.probe_keys, inner_index,
                                         outer_index);
  } else {
    TraceChoice(slot, "physical", "quantity_filter", plan::TraceOutcome::kRejected,
                payloads ? "probe_width" : "payload_type",
                {{"inner", inner_index}, {"outer", outer_index}});
  }
  if (lower_slot != nullptr) {
    lower_slot->set_name("HashJoin");
  }
  ARROW_ASSIGN_OR_RAISE(auto inner, Profiled(std::move(lower_probe), upper->left, lower_slot));
  ARROW_ASSIGN_OR_RAISE(auto upper_probe,
                        HashJoinOperator::Make(std::move(inner), std::move(upper_build),
                                               std::move(upper_shape.probe_keys), upper->build, {},
                                               /*prepares=*/true));
  if (upper_slot != nullptr) {
    upper_slot->set_name("HashJoin");
  }
  ARROW_ASSIGN_OR_RAISE(auto joined, Profiled(std::move(upper_probe), compute->input, upper_slot));
  if (slot != nullptr) {
    slot->set_name("Compute");
  }
  return Profiled(std::make_unique<ParallelComputeOperator>(std::move(joined), compute->exprs),
                  filter.input, slot);
}

OperatorResult Profiled(OperatorResult op, const plan::LogicalNodePtr& node, ProfileNode* slot) {
  if (!op.ok()) {
    TraceChoice(slot, "physical", "build_failure", plan::TraceOutcome::kFailed, "operator",
                {{"kind", node->index()}, {"status", static_cast<int>(op.status().code())}});
    return op;
  }
  if (slot == nullptr) {
    return op;
  }
  // As with the name and detail, the schema sample binds a pipeline's slot before any
  // worker builds a part. The per-part builds only read this flag.
  if (auto* choices = slot->choices(); choices != nullptr && !choices->bound) {
    if (WantsChoice(slot, "operator")) {
      choices->logical = node;
    }
    if (const auto* join = std::get_if<plan::JoinNode>(node.get());
        join != nullptr && WantsChoice(slot, "join_build")) {
      choices->build_side = plan::ToString(join->build);
      choices->keys = join->keys.size();
      choices->residuals = join->residual.size();
    }
    choices->bound = true;
  }
  // Compare a logical estimate only with the operator emitting that join's
  // complete output. A PartUnion can wrap the same join, and the per-part
  // probe under a RightJoin can emit just matches or mark build rows.
  if (const auto* join = std::get_if<plan::JoinNode>(node.get());
      join != nullptr && join->estimate) {
    const auto& name = slot->name();
    const bool sink =
        name == "RightJoin" || name == "FusedSemiAntiJoin" || name == "SharedCandidateJoin";
    const bool probe = (name == "HashJoin" || name == "PeriodLookup") &&
                       (!slot->per_part() || !plan::EmitsBuildRows(join->kind, join->build));
    if (sink || probe) {
      // Rebuilding a pipeline for another part sees the same whole-join estimate.
      slot->Max("estimated_rows", MetricUnit::kCount, *join->estimate);
    }
  }
  if (slot->detail().empty()) {
    slot->set_detail(plan::ExplainNode(*node));
  }
  (*op)->set_profile(slot);
  return std::make_unique<ProfiledOperator>(*std::move(op), slot);
}

OperatorResult Build(const plan::LogicalNodePtr& node, std::optional<int64_t> part,
                     ProfileNode* slot, const LateScan* late, const PartitionTopN* top_n,
                     const PipelineBuilds* builds, const AggregateFilter* above,
                     bool keep_dense_probe, GroupingConsumer consumer) {
  if (node == nullptr) {
    TraceChoice(slot, "physical", "build_failure", plan::TraceOutcome::kFailed, "missing_input");
    return arrow::Status::Invalid("logical plan node without its input");
  }
  if (!part.has_value() && IsRightJoin(*node)) {
    if (auto fused = FuseSemiAnti(std::get<plan::JoinNode>(*node), slot)) {
      const auto merged = std::make_shared<const plan::LogicalNode>(std::move(fused->join));
      const auto& join = std::get<plan::JoinNode>(*merged);
      const auto& scan = std::get<plan::ScanNode>(*join.right);
      return Profiled(
          BuildRightJoin(join, merged, scan, slot, fused->probe_dates, fused->rejection), merged,
          slot);
    }
    if (auto chain = SharedCandidateChain(node, slot);
        !chain.empty() && SharedCandidatesSaveWork(chain, slot)) {
      ARROW_ASSIGN_OR_RAISE(auto shared, BuildSharedCandidateChain(chain, slot));
      auto separate = [node](ProfileNode* fallback) {
        return Profiled(
            BuildRightJoin(std::get<plan::JoinNode>(*node), node,
                           *PipelineScan(node, /*through_right_join=*/true, fallback), fallback),
            node, fallback);
      };
      return Profiled(std::make_unique<SharedCandidateJoinOperator>(std::move(shared), separate),
                      node, slot);
    }
    // It emits the build's rows, so it has to see every part's marks before it emits one: it is
    // the sink of its own probe pipeline.
    if (const plan::ScanNode* scan = PipelineScan(node, /*through_right_join=*/true, slot)) {
      return Profiled(BuildRightJoin(std::get<plan::JoinNode>(*node), node, *scan, slot), node,
                      slot);
    }
    // Its probe has no part pipeline under it, so there are no parts and no sink to emit from.
    const auto& join = std::get<plan::JoinNode>(*node);
    if (!plan::EmitsProbeAndBuildRows(join.kind, join.build)) {
      // The build side of a semi or anti join is a performance choice and never a semantic one
      // (ADR 0026), so the join runs the way every join ran before C2b instead: building on its
      // right input. The node carries the side it really runs, so a profile and an EXPLAIN name
      // that one.
      plan::JoinNode right = join;
      right.build = plan::BuildSide::kRight;
      const auto rebuilt = std::make_shared<const plan::LogicalNode>(plan::LogicalNode(right));
      return Build(rebuilt, part, slot, late, top_n, builds);
    }
    // A FULL join or a LEFT join sharing its build with a grouped COUNT prepares its
    // own build and marks, then emits unmatched build rows after the serial probe ends.
  }
  if (!part.has_value()) {
    if (const plan::ScanNode* scan = PipelineScan(node, false, slot)) {
      const auto* filter = above != nullptr && above->union_probe ? above : nullptr;
      return Profiled(BuildPartUnion(node, *scan, std::nullopt, slot, filter), node, slot);
    }
  }
  return Profiled(std::visit(Builder{.part = part,
                                     .slot = slot,
                                     .late = late,
                                     .top_n = top_n,
                                     .builds = builds,
                                     .above = above,
                                     .keep_dense_probe = keep_dense_probe,
                                     .consumer = consumer},
                             *node),
                  node, slot);
}

// `root` with every node of `replacements` replaced by its scan of a shared result.
plan::LogicalNodePtr Substituted(
    const plan::LogicalNodePtr& root,
    const std::unordered_map<const plan::LogicalNode*, plan::LogicalNodePtr>& replacements) {
  if (root == nullptr) {
    return root;
  }
  if (const auto found = replacements.find(root.get()); found != replacements.end()) {
    return found->second;
  }
  std::vector<plan::LogicalNodePtr> inputs = plan::InputsOf(*root);
  bool changed = false;
  for (plan::LogicalNodePtr& input : inputs) {
    plan::LogicalNodePtr next = Substituted(input, replacements);
    changed = changed || next.get() != input.get();
    input = std::move(next);
  }
  return changed ? plan::WithInputs(*root, std::move(inputs)) : root;
}

// Live previews report rewrite evidence at the pass that collected it. Ordinary
// traces publish these choices with the corresponding operator after construction.
struct RewriteDecisions {
  ProfileNode* slot;
  plan::PlannerTrace* trace;

  void Rank(plan::TraceOutcome outcome, std::string_view reason,
            plan::PlannerTrace::Facts facts = {}) const {
    if (trace != nullptr && trace->debugging()) {
      trace->Decision("physical", "rank_neighbors", outcome, reason, facts);
    } else {
      TraceChoice(slot, "physical", "rank_neighbors", outcome, reason, facts);
    }
  }

  void Window(plan::TraceOutcome outcome, std::string_view reason,
              plan::PlannerTrace::Facts facts = {}) const {
    if (trace != nullptr && trace->debugging()) {
      trace->Decision("physical", "shared_window", outcome, reason, facts);
    } else {
      TraceChoice(slot, "physical", "shared_window", outcome, reason, facts);
    }
  }
};

// Only row-preserving unary stages may stand between a window and its exact shared input.
std::shared_ptr<MaterializedTable> SharedWindowInput(
    const plan::LogicalNodePtr& window,
    const std::unordered_map<const plan::LogicalNode*, plan::LogicalNodePtr>& replacements,
    const RewriteDecisions& decisions) {
  const auto* node = std::get<plan::WindowNode>(*window).input.get();
  while (node != nullptr) {
    if (const auto found = replacements.find(node); found != replacements.end()) {
      const auto* scan = std::get_if<plan::ScanNode>(found->second.get());
      auto table =
          scan == nullptr ? nullptr : std::dynamic_pointer_cast<MaterializedTable>(scan->table);
      if (!table) {
        decisions.Window(plan::TraceOutcome::kRejected,
                         scan == nullptr ? "replacement_not_scan" : "not_materialized");
      }
      return table;
    }
    if (const auto* project = std::get_if<plan::ProjectNode>(node)) {
      node = project->input.get();
    } else if (const auto* compute = std::get_if<plan::ComputeNode>(node)) {
      node = compute->input.get();
    } else {
      decisions.Window(plan::TraceOutcome::kRejected, "input_boundary", {{"kind", node->index()}});
      return nullptr;
    }
  }
  return nullptr;
}

// A group emits one row per full grouping key. Covering that key with the rank
// partition and ordering columns proves that there are no peers within a partition.
bool RankCoversGroupingKeys(const plan::WindowNode& window, const plan::WindowCall& rank) {
  std::vector<plan::ColumnId> keys;
  keys.reserve(rank.partition_by.size() + rank.order_by.size());
  for (const auto& column : rank.partition_by) {
    keys.push_back(column.id);
  }
  for (const auto& order : rank.order_by) {
    keys.push_back(order.column.id);
  }
  const auto* input = window.input.get();
  while (const auto* project = std::get_if<plan::ProjectNode>(input)) {
    for (auto& key : keys) {
      const auto at = std::ranges::find(project->ids, key);
      if (at == project->ids.end()) {
        key = plan::kNoColumnId;
        continue;
      }
      const auto i = Narrow<std::size_t>(at - project->ids.begin());
      key =
          i < project->columns.size() && (i >= project->constants.size() || !project->constants[i])
              ? project->columns[i].id
              : plan::kNoColumnId;
    }
    input = project->input.get();
  }
  const auto* group = std::get_if<plan::GroupAggregateNode>(input);
  return group != nullptr && !group->key_ids.empty() &&
         std::ranges::all_of(group->key_ids, [&](plan::ColumnId id) {
           return id != plan::kNoColumnId && std::ranges::contains(keys, id);
         });
}

std::optional<RankNeighborKeys> FindRankNeighborKeys(const plan::LogicalNode& producer,
                                                     const RewriteDecisions& decisions) {
  const auto* project = std::get_if<plan::ProjectNode>(&producer);
  const auto* window =
      std::get_if<plan::WindowNode>(project == nullptr ? &producer : project->input.get());
  if (window == nullptr) {
    decisions.Rank(plan::TraceOutcome::kRejected, "not_window");
    return std::nullopt;
  }
  const auto ids = plan::OutputIds(project == nullptr ? producer : *project->input);
  const auto field_of = [&](plan::ColumnId id) -> std::optional<int> {
    if (id == plan::kNoColumnId) {
      return std::nullopt;
    }
    if (project != nullptr) {
      const auto field = std::ranges::find(project->columns, id, &plan::BoundColumn::id);
      return field == project->columns.end()
                 ? std::nullopt
                 : std::optional(Narrow<int>(field - project->columns.begin()));
    }
    const auto field = std::ranges::find(ids, id);
    return field == ids.end() ? std::nullopt : std::optional(Narrow<int>(field - ids.begin()));
  };
  for (const auto& rank : window->calls) {
    const auto report = [&](plan::TraceOutcome outcome, std::string_view reason) {
      decisions.Rank(outcome, reason,
                     {{"column", std::to_underlying(rank.id)},
                      {"order_keys", rank.order_by.size()},
                      {"partition_keys", rank.partition_by.size()}});
    };
    if (rank.kind != plan::WindowCall::Kind::kRank || rank.order_by.empty()) {
      report(plan::TraceOutcome::kRejected, "not_ordered_rank");
      continue;
    }
    if (!RankCoversGroupingKeys(*window, rank)) {
      report(plan::TraceOutcome::kRejected, "unproved_peer_order");
      continue;
    }
    const auto field = field_of(rank.id);
    if (!field) {
      report(plan::TraceOutcome::kRejected, "rank_not_projected");
      continue;
    }
    RankNeighborKeys keys{.rank_id = rank.id, .rank_field = *field};
    for (const auto& partition : rank.partition_by) {
      if (const auto part = field_of(partition.id);
          part && !std::ranges::contains(keys.partition_fields, *part)) {
        keys.partition_fields.push_back(*part);
      }
    }
    if (keys.partition_fields.size() == rank.partition_by.size()) {
      report(plan::TraceOutcome::kApplied, "covers_group_keys");
      return keys;
    }
    report(plan::TraceOutcome::kRejected, "partition_fields");
  }
  return std::nullopt;
}

struct RankJoinInputs {
  std::shared_ptr<MaterializedTable> table;
  std::vector<RankNeighborField> fields;
  arrow::FieldVector schema;
  int probe_distance = 0;
  int readers = 1;
};

bool AddRankShift(RankJoinInputs& out, const plan::ExprPtr& expr, int rank_field) {
  const auto* arith = expr == nullptr ? nullptr : std::get_if<plan::ArithExpr>(&expr->node);
  if (arith == nullptr || arith->left == nullptr || arith->right == nullptr ||
      expr->type != plan::LogicalType::kBigInt ||
      (arith->op != plan::ArithOp::kAdd && arith->op != plan::ArithOp::kSubtract)) {
    return false;
  }
  const auto* ref = std::get_if<plan::ColumnExpr>(&arith->left->node);
  const auto* literal = std::get_if<plan::ConstantExpr>(&arith->right->node);
  const auto* step = literal == nullptr ? nullptr : std::get_if<Int128>(&literal->value.value);
  if (ref == nullptr || ref->index < 0 || !std::cmp_less(ref->index, out.fields.size()) ||
      out.fields[Narrow<std::size_t>(ref->index)].source != rank_field || step == nullptr ||
      *step != 1) {
    return false;
  }
  out.fields.push_back({.source = rank_field,
                        .distance = 0,
                        .rank_shift = arith->op == plan::ArithOp::kAdd ? 1 : -1});
  out.schema.push_back(arrow::field(expr->name, arrow::int64()));
  return true;
}

std::optional<RankJoinInputs> ReadRankJoinInput(const plan::LogicalNode* node,
                                                const RewriteDecisions& decisions) {
  const auto decline = [&](std::string_view reason) -> std::optional<RankJoinInputs> {
    decisions.Rank(plan::TraceOutcome::kRejected, reason);
    return std::nullopt;
  };
  const auto* compute = std::get_if<plan::ComputeNode>(node);
  const auto* scan = std::get_if<plan::ScanNode>(compute == nullptr ? node : compute->input.get());
  if (scan == nullptr || scan->fields.empty()) {
    return decline("scan_shape");
  }
  auto table = std::dynamic_pointer_cast<MaterializedTable>(scan->table);
  if (!table) {
    return decline("not_materialized");
  }
  const auto& rank = table->rank_keys();
  if (!rank) {
    return decline("missing_rank_proof");
  }
  RankJoinInputs out{.table = std::move(table)};
  for (const int field : scan->fields) {
    out.fields.push_back({.source = field, .distance = 0, .rank_shift = 0});
    out.schema.push_back(out.table->schema()->field(field));
  }
  if (compute != nullptr && (compute->exprs.size() != 1 ||
                             !AddRankShift(out, compute->exprs.front(), rank->rank_field))) {
    return decline("rank_shift");
  }
  return out;
}

std::optional<int> MatchRankJoinKeys(const plan::JoinNode& join, const RankJoinInputs& left,
                                     const RankJoinInputs& right) {
  const auto& rank = left.table->rank_keys();
  if (!rank || join.keys.size() != rank->partition_fields.size() + 1) {
    return std::nullopt;
  }
  std::vector<int> partitions;
  std::optional<int> distance;
  for (const auto& key : join.keys) {
    if (key.null_equal || key.left.index < 0 || key.right.index < 0 ||
        !std::cmp_less(key.left.index, left.fields.size()) ||
        !std::cmp_less(key.right.index, right.fields.size())) {
      return std::nullopt;
    }
    const auto& a = left.fields[Narrow<std::size_t>(key.left.index)];
    const auto& b = right.fields[Narrow<std::size_t>(key.right.index)];
    if (a.source != b.source) {
      return std::nullopt;
    }
    if (a.source == rank->rank_field && !distance) {
      distance = (a.distance + a.rank_shift) - (b.distance + b.rank_shift);
    } else if (a.rank_shift == 0 && b.rank_shift == 0 &&
               std::ranges::contains(rank->partition_fields, a.source) &&
               !std::ranges::contains(partitions, a.source)) {
      partitions.push_back(a.source);
    } else {
      return std::nullopt;
    }
  }
  return distance;
}

std::optional<RankJoinInputs> MatchRankJoin(const plan::LogicalNode* node, int remaining,
                                            const RewriteDecisions& decisions) {
  const auto decline = [&](std::string_view reason) -> std::optional<RankJoinInputs> {
    decisions.Rank(plan::TraceOutcome::kRejected, reason, {{"remaining", remaining}});
    return std::nullopt;
  };
  const auto* join = std::get_if<plan::JoinNode>(node);
  if (join == nullptr) {
    return ReadRankJoinInput(node, decisions);
  }
  if (remaining == 0 || join->kind != plan::JoinKind::kInner || !join->residual.empty() ||
      join->verify_dimension_business_field || join->build_row_limit || join->routes_periods) {
    return decline("join_shape");
  }
  auto left = MatchRankJoin(join->left.get(), remaining - 1, decisions);
  auto right = MatchRankJoin(join->right.get(), remaining - 1, decisions);
  if (!left || !right || left->table != right->table || left->readers + right->readers > 3) {
    return decline("incompatible_readers");
  }
  const auto shift = MatchRankJoinKeys(*join, *left, *right);
  if (!shift) {
    return decline("rank_or_partition_keys");
  }
  for (auto field : right->fields) {
    field.distance += *shift;
    left->fields.push_back(field);
  }
  left->schema.append_range(std::move(right->schema));
  left->readers += right->readers;
  if (join->build == plan::BuildSide::kLeft) {
    left->probe_distance = right->probe_distance + *shift;
  }
  return left;
}

plan::LogicalNodePtr RewriteRankNeighbors(const plan::LogicalNodePtr& node,
                                          const RewriteDecisions& decisions) {
  if (node == nullptr) {
    return node;
  }
  if (const auto* join = std::get_if<plan::JoinNode>(node.get()); join != nullptr) {
    auto match = MatchRankJoin(node.get(), 2, decisions);
    if (match && match->readers == 3) {
      std::array<bool, 3> present{};
      bool adjacent = true;
      for (auto& field : match->fields) {
        field.distance -= match->probe_distance;
        adjacent &= field.distance >= -2 && field.distance <= 2;
      }
      const auto first = std::ranges::min(match->fields, {}, &RankNeighborField::distance).distance;
      for (const auto& field : match->fields) {
        if (field.distance - first > 2) {
          adjacent = false;
          break;
        }
        present[Narrow<std::size_t>(field.distance - first)] = true;
      }
      auto ids = plan::OutputIds(*node);
      if (adjacent && std::ranges::all_of(present, std::identity{}) &&
          ids.size() == match->fields.size()) {
        std::vector<int> fields(ids.size());
        std::ranges::iota(fields, 0);
        auto output = std::make_shared<MaterializedRankJoin>(
            match->table, arrow::schema(std::move(match->schema)), std::move(match->fields));
        decisions.Rank(plan::TraceOutcome::kApplied, "adjacent_readers",
                       {{"readers", match->readers}, {"fields", ids.size()}});
        match->table->EnableRankNeighbors();
        return std::make_shared<const plan::LogicalNode>(
            plan::ScanNode{.table = std::move(output),
                           .table_name = "rank-neighbors",
                           .fields = std::move(fields),
                           .ids = std::move(ids),
                           .span = join->span});
      }
      decisions.Rank(plan::TraceOutcome::kRejected,
                     ids.size() == match->fields.size() ? "not_adjacent" : "output_width");
    } else if (match) {
      decisions.Rank(plan::TraceOutcome::kRejected, "reader_count", {{"readers", match->readers}});
    }
  }
  auto inputs = plan::InputsOf(*node);
  bool changed = false;
  for (auto& input : inputs) {
    auto next = RewriteRankNeighbors(input, decisions);
    changed |= next != input;
    input = std::move(next);
  }
  return changed ? plan::WithInputs(*node, std::move(inputs)) : node;
}

SharedPlanGuard OrderedSharedGuard(std::span<const plan::SharedSubPlan> groups) {
  if (std::ranges::any_of(groups, &plan::SharedSubPlan::joined_input)) {
    return SharedPlanGuard::kJoinedInput;
  }
  for (const auto& group : groups) {
    if (group.parallel_decimal_columns) {
      return SharedPlanGuard::kParallelReaders;
    }
  }
  return SharedPlanGuard::kNone;
}

// Only the live preview takes timings and borrows the intermediate trees. The throwaway schema
// probe and execution-time retries run the same builders without a recorder.
class PhysicalSteps {
 public:
  explicit PhysicalSteps(plan::PlannerTrace* trace)
      : trace_(trace != nullptr && trace->debugging() ? trace : nullptr) {
    if (trace_ != nullptr) {
      start_ = plan::PlannerTrace::Now(trace_);
    }
  }

  arrow::Status Pause(int step, std::string_view rule, const plan::LogicalNodePtr& root,
                      plan::TraceOutcome outcome, std::string_view reason) {
    if (trace_ != nullptr) {
      const auto now = plan::PlannerTrace::Now(trace_);
      const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(now - start_);
      start_ = now;
      if (!trace_->Checkpoint("physical", step, rule, root, outcome, reason, elapsed.count())) {
        return arrow::Status::Cancelled("planning stopped");
      }
    }
    return arrow::Status::OK();
  }

 private:
  plan::PlannerTrace* trace_;
  std::chrono::steady_clock::time_point start_;
};

OperatorResult BuildUnconditionalPlan(const plan::LogicalPlan& plan, ProfileNode* profile,
                                      const std::vector<plan::SharedSubPlan>& groups,
                                      SharedPlanGuard guard = SharedPlanGuard::kNone,
                                      std::span<const plan::SharedSubPlan> deferred_windows = {},
                                      plan::PlannerTrace* trace = nullptr) {
  if (!plan.root || plan.output.empty()) {
    return arrow::Status::Invalid("empty logical plan");
  }
  PhysicalSteps steps(trace);
  if ((guard == SharedPlanGuard::kJoinedInput || guard == SharedPlanGuard::kParallelReaders) &&
      profile != nullptr) {
    profile = profile->Child(0);
  }
  // A sub-plan the plan computes more than once is computed once instead, into a table its
  // consumers scan (ADR 0030's E2). Each member becomes its own ScanNode over one shared Table
  // object, carrying its own column ids, so nothing above a consumer is rewritten and no pass ever
  // sees a DAG -- the sharing lives entirely in a shared_ptr<Table> that ScanNode already holds.
  std::vector<SharedBuild> shared;
  bool declined_partition = false;
  bool reduced_domain = false;
  std::vector<plan::LogicalNodePtr> accepted_members;
  std::unordered_map<const plan::LogicalNode*, plan::LogicalNodePtr> replacements;
  std::optional<plan::SharedConsumerFilters> consumer_filters;
  auto add_group = [&](const plan::SharedSubPlan& original_group,
                       std::shared_ptr<MaterializedTable> window_input = {}) -> arrow::Status {
    if (!consumer_filters.has_value()) {
      consumer_filters.emplace(plan);
    }
    const auto compact = guard == SharedPlanGuard::kNone && window_input == nullptr
                             ? consumer_filters->CompactPeriods(original_group, trace)
                             : std::nullopt;
    const auto& group = compact ? *compact : original_group;
    // Choose the guarded membership source before planning the shared aggregate.
    // Its probe and the final reader can now restrict the same grouping key.
    const auto reduced = guard == SharedPlanGuard::kParallelReaders
                             ? plan::PrepareSharedKeyRestriction(group, trace)
                             : nullptr;
    auto node =
        window_input == nullptr
            ? consumer_filters->Producer(group, trace, std::get_if<plan::JoinNode>(reduced.get()))
            : Substituted(group.members[group.widest], replacements);
    if (group.joined_input) {
      // The selected occurrence carries pruning metadata for only its original reader. A
      // materialized reader can ask for any of the producer's output slots.
      node = plan::PruneForMaterialization(Substituted(node, replacements));
    }
    node = PreparePhysicalJoins(node, {}, false, trace, profile, /*shared_producer=*/true);
    if (!compact && group.require_unique_join_build && !group.widens_join_build &&
        !group.separate_partition_states) {
      node = PreaggregateConditionalSums(node, profile);
    }
    const auto* widened =
        group.widens_join_build ? std::get_if<plan::GroupAggregateNode>(node.get()) : nullptr;
    const bool split = group.separate_partition_states;
    // Held aside until the producer is accepted, so a declined group does not park a node on
    // the guard profile.
    std::unique_ptr<ProfileNode> held = profile == nullptr ? nullptr : profile->NewProfile();
    ProfileNode* const producer_profile = held.get();
    auto make_producer = [node, widened, split, predicates = group.reader_predicates, profile,
                          producer_profile, guard] -> OperatorResult {
      if (widened == nullptr) {
        return Build(node, std::nullopt, producer_profile);
      }
      // Grouped names the slot but does not wrap the operator, so its rows and time would stay
      // zero. Profiled is what records them, as Build does for every other producer.
      const SplitGroups domains{.predicates = predicates,
                                .deferred_dimension = guard == SharedPlanGuard::kNone};
      ARROW_ASSIGN_OR_RAISE(auto built, Builder{.slot = producer_profile}.Grouped(
                                            *widened, /*check_widened_build=*/true,
                                            split ? &domains : nullptr, profile));
      if (!built) {
        return std::unique_ptr<Operator>{};
      }
      OperatorResult accepted = std::move(built);
      return Profiled(std::move(accepted), node, producer_profile);
    };
    ARROW_ASSIGN_OR_RAISE(auto op, make_producer());
    if (WantsChoice(profile, "materialize", trace)) {
      std::string_view reason = "shared_producer";
      if (op == nullptr) {
        reason = "producer_declined";
      } else if (compact.has_value()) {
        reason = "compact_periods";
      } else if (group.window_result) {
        reason = "shared_window";
      }
      const auto outcome = op ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kRejected;
      if (trace != nullptr) {
        trace->Decision("physical", "materialize", outcome, reason,
                        {{"node_id", trace->NodeId(group.members[group.widest])},
                         {"consumers", group.members.size()},
                         {"split", split},
                         {"widest", group.widest},
                         {"widened", widened != nullptr}});
      } else {
        TraceChoice(profile, "physical", "materialize", outcome, reason,
                    {{"guard", std::to_underlying(guard)},
                     {"consumers", group.members.size()},
                     {"split", split},
                     {"widest", group.widest},
                     {"widened", widened != nullptr}});
      }
    }
    if (!op) {
      declined_partition |= group.combined_producer != nullptr;
      return arrow::Status::OK();
    }
    if (held != nullptr) {
      profile->Adopt(std::move(held));
    }
    if (group.combined_producer) {
      accepted_members.insert(accepted_members.end(), group.members.begin(), group.members.end());
    }
    auto table =
        std::make_shared<MaterializedTable>(op->output_schema(), group.parallel_decimal_columns);
    table->set_shared_profile(producer_profile);
    if (guard == SharedPlanGuard::kNone && group.window_result) {
      if (auto rank =
              FindRankNeighborKeys(window_input == nullptr ? *node : *group.members[group.widest],
                                   {.slot = producer_profile, .trace = trace})) {
        table->set_rank_keys(std::move(*rank));
      }
    }
    for (std::size_t i = 0; i < group.members.size(); ++i) {
      const plan::LogicalNodePtr& member = group.members[i];
      std::vector<plan::ColumnId> ids = plan::OutputIds(*member);
      if (ids.size() != group.columns[i].size()) {
        return arrow::Status::Invalid("a shared sub-plan's columns do not match its output");
      }
      std::shared_ptr<plan::Table> source = table;
      if (split) {
        const auto& equality = group.reader_predicates[i];
        ARROW_ASSIGN_OR_RAISE(auto value, plan::ToArrowScalar(equality.constant));
        const auto output = Narrow<std::size_t>(equality.column->index);
        source = std::make_shared<MaterializedGroupPartition>(table, group.columns[i][output],
                                                              std::move(value));
      }
      plan::LogicalNodePtr reader =
          std::make_shared<const plan::LogicalNode>(plan::ScanNode{.table = std::move(source),
                                                                   .table_name = "shared",
                                                                   .fields = group.columns[i],
                                                                   .ids = std::move(ids)});
      if (!split && !group.reader_predicates.empty()) {
        const plan::Predicate& equality = group.reader_predicates[i];
        reader = std::make_shared<const plan::LogicalNode>(plan::FilterNode{
            .input = std::move(reader), .predicates = {equality}, .span = equality.span});
      }
      replacements.emplace(member.get(), std::move(reader));
    }
    if (reduced) {
      replacements.emplace(group.parallel_restriction.get(), Substituted(reduced, replacements));
      reduced_domain = true;
    }
    auto join_filter = CombinedJoinFilter::kOrdinary;
    if (group.combined_producer && !compact) {
      join_filter = group.widens_join_build ? CombinedJoinFilter::kWidenedBuild
                                            : CombinedJoinFilter::kUnchangedBuild;
    }
    shared.push_back(SharedBuild{.table = std::move(table),
                                 .first_producer = std::move(op),
                                 .make_producer = std::move(make_producer),
                                 .join_filter = join_filter,
                                 .require_unique_join_build = group.require_unique_join_build,
                                 .window_result = group.window_result,
                                 .window_input = std::move(window_input),
                                 .window_bytes_per_row = group.window_bytes_per_row});
    return arrow::Status::OK();
  };
  for (const auto& group : groups) {
    ARROW_RETURN_NOT_OK(add_group(group));
  }

  if (guard == SharedPlanGuard::kGroupPartitions) {
    // No physical partition sharing survived (e.g. its lookup exceeds the exact-key cap). Leave the
    // guard's profile untouched so the ordinary plan can use its original root and scan boundaries.
    if (accepted_members.empty()) {
      TraceChoice(profile, "physical", "materialize", plan::TraceOutcome::kRejected,
                  "no_viable_partitions", {{"groups", groups.size()}});
      return std::unique_ptr<Operator>{};
    }
    if (declined_partition) {
      // The logical selection treated every candidate as covered. Keep the viable partitions and
      // rediscover exact groups, including members previously covered by a declined split.
      std::erase_if(shared, [](const auto& build) {
        return build.join_filter == CombinedJoinFilter::kOrdinary;
      });
      for (const auto& group : groups) {
        if (!group.combined_producer) {
          for (const auto& member : group.members) {
            replacements.erase(member.get());
          }
        }
      }
      const auto rediscovered = plan::MaterializableIndependentSubPlans(
          plan, accepted_members, /*share_windows=*/true, trace);
      TraceChoice(profile, "physical", "materialize", plan::TraceOutcome::kApplied,
                  "rediscover_after_decline",
                  {{"accepted", accepted_members.size()}, {"rediscovered", rediscovered.size()}});
      for (const auto& group : rediscovered) {
        ARROW_RETURN_NOT_OK(add_group(group));
      }
    }
    profile = profile == nullptr ? nullptr : profile->Child(0);
  }
  const RewriteDecisions decisions{.slot = profile, .trace = trace};
  SharedBuildsOperator::Fallback window_fallback;
  for (const auto& group : deferred_windows) {
    auto base = SharedWindowInput(group.members[group.widest], replacements, decisions);
    if (base == nullptr) {
      continue;
    }
    if (group.window_bytes_per_row <= 0) {
      decisions.Window(plan::TraceOutcome::kRejected, "unknown_width");
      continue;
    }
    bool reusable = true;
    for (std::size_t i = 0; i < group.members.size(); ++i) {
      const auto& member = group.members[i];
      const bool replaced = replacements.contains(member.get());
      if (replaced || SharedWindowInput(member, replacements, decisions) != base) {
        decisions.Window(plan::TraceOutcome::kRejected,
                         replaced ? "already_replaced" : "different_input", {{"reader", i}});
        reusable = false;
        break;
      }
    }
    if (!reusable) {
      continue;
    }
    decisions.Window(
        plan::TraceOutcome::kApplied, "same_materialized_input",
        {{"consumers", group.members.size()}, {"bytes_per_row", group.window_bytes_per_row}});
    if (!window_fallback) {
      // Keep the aggregate replacements in the alternative consumer tree. The window attempt
      // never has to rerun a fact-side producer when it cannot keep its own result.
      window_fallback = [base_root = Substituted(plan.root, replacements)](ProfileNode* slot) {
        return Build(PreparePhysicalJoins(base_root, {}, false, nullptr, slot), std::nullopt, slot);
      };
    }
    ARROW_RETURN_NOT_OK(add_group(group, std::move(base)));
  }
  for (std::size_t i = 0; i < shared.size(); ++i) {
    shared[i].table->set_shared_id(i + 1);
  }
  auto root_node = replacements.empty() ? plan.root : Substituted(plan.root, replacements);
  ARROW_RETURN_NOT_OK(
      steps.Pause(3, "shared_producers", root_node,
                  shared.empty() ? plan::TraceOutcome::kSkipped : plan::TraceOutcome::kApplied,
                  shared.empty() ? "no_shared_producers" : "substituted_consumers"));
  auto prepared = PreparePhysicalJoins(root_node, {}, false, trace, profile);
  const bool changed = prepared != root_node;
  root_node = std::move(prepared);
  ARROW_RETURN_NOT_OK(
      steps.Pause(4, "prepare_joins", root_node,
                  changed ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kUnchanged,
                  changed ? "rewrote_joins_or_grouped_filters" : "preserved_inputs"));
  if (std::ranges::any_of(shared,
                          [](const auto& build) { return build.table->rank_keys().has_value(); })) {
    auto rewritten = RewriteRankNeighbors(root_node, decisions);
    const bool matched = rewritten != root_node;
    root_node = std::move(rewritten);
    ARROW_RETURN_NOT_OK(
        steps.Pause(5, "rank_neighbors", root_node,
                    matched ? plan::TraceOutcome::kApplied : plan::TraceOutcome::kUnchanged,
                    matched ? "adjacent_readers" : "no_adjacent_readers"));
  } else {
    ARROW_RETURN_NOT_OK(steps.Pause(5, "rank_neighbors", root_node, plan::TraceOutcome::kSkipped,
                                    "no_shared_rank_keys"));
  }
  ARROW_ASSIGN_OR_RAISE(auto root, Build(root_node, std::nullopt, profile));
  if (std::cmp_not_equal(root->output_schema()->num_fields(), plan.output.size())) {
    return arrow::Status::Invalid("the physical plan has ", root->output_schema()->num_fields(),
                                  " columns, the logical plan ", plan.output.size());
  }
  if (shared.empty()) {
    return root;
  }
  SharedBuildsOperator::Fallback fallback;
  if (guard == SharedPlanGuard::kNone && std::ranges::any_of(shared, [](const auto& build) {
        return build.window_result && build.window_input == nullptr;
      })) {
    auto fallback_plan = plan;
    fallback = [saved_plan = std::move(fallback_plan)](ProfileNode* fallback_profile) {
      return BuildUnconditionalPlan(
          saved_plan, fallback_profile,
          plan::MaterializableIndependentSubPlans(saved_plan, {}, /*share_windows=*/false));
    };
  } else if (guard == SharedPlanGuard::kNone) {
    fallback = [original = plan.root](ProfileNode* fallback_profile) {
      return Build(PreparePhysicalJoins(original, {}, false, nullptr, fallback_profile),
                   std::nullopt, fallback_profile);
    };
  }
  auto builds = std::make_unique<SharedBuildsOperator>(
      std::move(root), std::move(shared), std::move(fallback), std::move(window_fallback));
  if (reduced_domain) {
    builds->RequireNonemptyResult();
  }
  // `shared` and `shared_rows` stay on this node. The producer tree is parked beside it and each
  // consumer scan points at that tree, so EXPLAIN can draw it once under the first scan.
  builds->set_profile(profile);
  return builds;
}

// Look for viable groups under both policies. An empty search is not a knob read. A
// subsequent guard or cost decline does not undo the decision to try materialization.
bool SharingDisabled(const plan::LogicalPlan& plan, std::size_t groups, ProfileNode* profile,
                     plan::PlannerTrace* trace) {
  const auto& policy = plan.shared_subplans;
  if (groups == 0) {
    return false;
  }
  if (policy.read) {
    policy.read->store(true, std::memory_order_relaxed);
  }
  if (!policy.disabled) {
    return false;
  }
  if (trace != nullptr) {
    trace->Decision("physical", "materialize", plan::TraceOutcome::kSkipped, "knob_disabled",
                    {{"groups", groups}});
  } else {
    TraceChoice(profile, "physical", "materialize", plan::TraceOutcome::kSkipped, "knob_disabled",
                {{"groups", groups}});
  }
  return true;
}

OperatorResult BuildDimensionPlan(const plan::LogicalPlan& plan, ProfileNode* profile,
                                  plan::PlannerTrace* trace) {
  auto groups = plan::MaterializableSubPlans(plan, /*share_filtered_groups=*/true, nullptr, trace);
  if (SharingDisabled(plan, groups.size(), profile, trace)) {
    groups.clear();
  }
  return BuildUnconditionalPlan(plan, profile, groups, SharedPlanGuard::kNone, {}, trace);
}

OperatorResult BuildIndependentGroups(const plan::LogicalPlan& plan, ProfileNode* profile,
                                      plan::PlannerTrace* trace) {
  auto groups = plan::MaterializableIndependentSubPlans(plan, {}, true, trace);
  if (SharingDisabled(plan, groups.size(), profile, trace)) {
    groups.clear();
  }
  return BuildUnconditionalPlan(plan, profile, groups, SharedPlanGuard::kNone, {}, trace);
}

OperatorResult BuildPartitionGroups(const plan::LogicalPlan& plan, ProfileNode* profile,
                                    plan::PlannerTrace* trace) {
  return BuildUnconditionalPlan(plan, profile,
                                plan::MaterializableSubPlans(plan, false, nullptr, trace),
                                SharedPlanGuard::kGroupPartitions, {}, trace);
}

// Rejecting the dimension mapping does not invalidate a shared fact scan in the
// original tree. Rediscover its two-reader sums under their own order and size
// checks. A failure of that guard goes straight to the independent readers.
OperatorResult BuildOriginalGroups(const plan::LogicalPlan& plan, ProfileNode* profile,
                                   plan::PlannerTrace* trace) {
  if (plan::FullyOrderedJoin(plan) != nullptr) {
    const auto groups = plan::MaterializableSubPlans(plan, false, nullptr, trace);
    if (std::ranges::any_of(groups, &plan::SharedSubPlan::separate_partition_states) &&
        !SharingDisabled(plan, groups.size(), profile, trace)) {
      return MakeGuardedSharedGroups(plan, profile, BuildIndependentGroups, BuildPartitionGroups,
                                     SharedPlanGuard::kGroupPartitions,
                                     /*require_unique_order=*/false, trace);
    }
  }
  return BuildIndependentGroups(plan, profile, trace);
}

// Only the reader partitioning was speculative. Independent group discovery would
// also drop aggregates whose size bound depends on checking a unique join build.
OperatorResult BuildSerialSharedReaders(const plan::LogicalPlan& plan, ProfileNode* profile,
                                        plan::PlannerTrace* trace) {
  auto groups = plan::MaterializableSubPlans(plan, false, nullptr, trace);
  if (SharingDisabled(plan, groups.size(), profile, trace)) {
    groups.clear();
  }
  for (auto& group : groups) {
    group.parallel_decimal_columns.reset();
  }
  return BuildUnconditionalPlan(plan, profile, groups, SharedPlanGuard::kNone, {}, trace);
}

}  // namespace

arrow::Result<std::unique_ptr<Operator>> BuildPhysicalPlan(const plan::LogicalPlan& plan,
                                                           ProfileNode* profile) {
  return BuildPhysicalPlan(plan, profile, nullptr);
}

arrow::Result<std::unique_ptr<Operator>> BuildPhysicalPlan(const plan::LogicalPlan& plan,
                                                           ProfileNode* profile,
                                                           plan::PlannerTrace* trace) {
  PhysicalSteps steps(trace);
  const auto candidate = [&](std::string_view reason, std::size_t groups,
                             const plan::LogicalNodePtr& root, bool disabled = false) {
    if (trace == nullptr) {
      return arrow::Status::OK();
    }
    auto outcome = reason == "none" ? plan::TraceOutcome::kSkipped : plan::TraceOutcome::kApplied;
    trace->Decision("physical", "guard_candidate", outcome, reason, {{"groups", groups}});
    // P2 also covers unguarded sharing. Preserve the guard-only file trace above.
    if (disabled) {
      reason = "knob_disabled";
    } else if (reason == "none" && groups != 0) {
      outcome = plan::TraceOutcome::kApplied;
      reason = "shared_subplans";
    }
    return steps.Pause(2, "guard_and_sharing", root, outcome, reason);
  };
  if (auto dimension = plan::FindDeferredDimensionJoin(plan, trace)) {
    ARROW_RETURN_NOT_OK(candidate("deferred_dimension", 0, dimension->root));
    // The original plan must prove its own sharing opportunities on fallback.
    dimension->shared_subplans = plan.shared_subplans;
    return MakeDeferredDimensionJoin(std::move(*dimension), plan, profile, BuildIndependentGroups,
                                     BuildDimensionPlan, trace, BuildOriginalGroups);
  }
  if (trace != nullptr) {
    trace->Decision("physical", "guard_refusal", plan::TraceOutcome::kRejected,
                    "no_deferred_dimension");
  }
  std::vector<plan::SharedSubPlan> deferred_windows;
  const auto groups =
      plan::MaterializableSubPlans(plan, /*share_filtered_groups=*/false, &deferred_windows, trace);
  if (SharingDisabled(plan, groups.size(), profile, trace)) {
    // Both sharing guards and deferred windows require an admitted producer.
    ARROW_RETURN_NOT_OK(candidate("none", 0, plan.root, /*disabled=*/true));
    return BuildUnconditionalPlan(plan, profile, {}, SharedPlanGuard::kNone, {}, trace);
  }
  if (std::ranges::any_of(groups,
                          [](const auto& group) { return group.combined_producer != nullptr; })) {
    const bool require_unique_order = std::ranges::any_of(groups, [](const auto& group) {
      return group.combined_producer && !group.separate_partition_states;
    });
    ARROW_RETURN_NOT_OK(candidate("group_partitions", groups.size(), plan.root));
    return MakeGuardedSharedGroups(plan, profile, BuildIndependentGroups, BuildPartitionGroups,
                                   SharedPlanGuard::kGroupPartitions, require_unique_order, trace);
  }
  if (trace != nullptr) {
    trace->Decision("physical", "guard_refusal", plan::TraceOutcome::kRejected,
                    "no_combined_producer", {{"groups", groups.size()}});
  }
  if (const auto guard = OrderedSharedGuard(groups); guard != SharedPlanGuard::kNone) {
    const auto materialized = [](const plan::LogicalPlan& p, ProfileNode* slot,
                                 plan::PlannerTrace* recorder) {
      const auto selected = plan::MaterializableSubPlans(p, false, nullptr, recorder);
      return BuildUnconditionalPlan(p, slot, selected, OrderedSharedGuard(selected), {}, recorder);
    };
    // Both retained join batches and parallel consumer state can exhaust the query budget.
    // Retry the original readers before publishing any rows.
    const std::string_view reason =
        guard == SharedPlanGuard::kJoinedInput ? "joined_input" : "parallel_readers";
    ARROW_RETURN_NOT_OK(candidate(reason, groups.size(), plan.root));
    const auto retry = guard == SharedPlanGuard::kParallelReaders ? BuildSerialSharedReaders
                                                                  : BuildIndependentGroups;
    return MakeGuardedSharedGroups(plan, profile, retry, materialized, guard,
                                   /*require_unique_order=*/false, trace);
  }
  if (trace != nullptr) {
    trace->Decision("physical", "guard_refusal", plan::TraceOutcome::kRejected, "no_joined_input",
                    {{"groups", groups.size()}});
  }
  ARROW_RETURN_NOT_OK(candidate("none", groups.size(), plan.root));
  return BuildUnconditionalPlan(plan, profile, groups, SharedPlanGuard::kNone, deferred_windows,
                                trace);
}

}  // namespace antb1::exec
