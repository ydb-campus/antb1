#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "antb1/exec/profile.h"
#include "antb1/plan/planner_trace.h"

namespace antb1::engine {

// One physical build and drain. Emit only on the session thread, before Open and after
// Close. A pipeline has one profile node across all parts. A shared producer can occur under
// several readers. A local fallback can add new operators between these two traversals.
class OperatorTrace {
 public:
  explicit OperatorTrace(plan::PlannerTrace& trace) : trace_(trace) {}

  void Planned(const exec::ProfileNode& root) { Visit(&root, 0, false); }

  void Executed(const exec::ProfileNode& root, bool succeeded = true) {
    succeeded_ = succeeded;
    visited_.clear();
    Visit(&root, 0, true);
  }

 private:
  using Outcome = plan::TraceOutcome;
  using Metrics = std::vector<exec::ProfileMetric>;

  // Names in a trace have static storage. No profile details (which can include private
  // identifiers or literals), arbitrary strings or error messages cross this boundary.
  static std::string_view OperatorName(std::string_view name) {
    static constexpr auto kNames = std::to_array<std::string_view>({"Scan",
                                                                    "RankNeighbors",
                                                                    "Filter",
                                                                    "Window",
                                                                    "Compute",
                                                                    "Project",
                                                                    "PartTwoLevelAggregate",
                                                                    "PartAggregate",
                                                                    "ScalarAggregate",
                                                                    "ParallelDecimalAverage",
                                                                    "GroupedFullJoinCounts",
                                                                    "PartGroupAggregate",
                                                                    "GroupAggregate",
                                                                    "PartGroupingSets",
                                                                    "GroupingSets",
                                                                    "Sort",
                                                                    "PartTopN",
                                                                    "TopN",
                                                                    "Limit",
                                                                    "RowCount",
                                                                    "FullJoinCounts",
                                                                    "PeriodLookup",
                                                                    "HashJoin",
                                                                    "HashBuild",
                                                                    "UnionAll",
                                                                    "SetOperation",
                                                                    "RightJoin",
                                                                    "FusedSemiAntiJoin",
                                                                    "SharedCandidateJoin",
                                                                    "ExistenceProbe",
                                                                    "PartUnion",
                                                                    "SharedJoinedInput",
                                                                    "ParallelSharedReaders",
                                                                    "SharedGroupPartitions",
                                                                    "DeferredDimensionJoin"});
    for (const auto label : kNames) {
      if (label == name) {
        return label;
      }
    }
    return "unknown";
  }

  static int64_t Count(const Metrics& metrics, std::string_view key, int64_t missing = 0) {
    const auto at = std::ranges::find(metrics, key, &exec::ProfileMetric::name);
    return at == metrics.end() ? missing : at->value;
  }

  void Choice(const exec::ProfileNode& node, const Metrics& metrics, uint64_t id, uint64_t parent,
              bool rebuilt) {
    const auto* choices = node.choices();
    if (trace_.WantsDecision("operator")) {
      const auto logical_id =
          choices != nullptr && trace_.WantsOperators() ? trace_.OwnerId(choices->logical) : 0;
      trace_.Decision("physical", "operator", Outcome::kApplied, OperatorName(node.name()),
                      {{"operator_id", id},
                       {"parent_operator_id", parent},
                       {"node_id", logical_id},
                       {"per_part", node.per_part()},
                       {"rebuilt", rebuilt}});
    }
    if (choices != nullptr && !choices->build_side.empty() && node.name() != "PartUnion") {
      trace_.Decision(
          "physical", "join_build", Outcome::kApplied, choices->build_side,
          {{"operator_id", id}, {"keys", choices->keys}, {"residuals", choices->residuals}});
    }
    const auto parts = Count(metrics, "parts", -1);
    if (parts >= 0) {
      trace_.Decision(
          "physical", "pipeline", Outcome::kApplied, "part_scan",
          {{"operator_id", id}, {"parts", parts}, {"skipped", Count(metrics, "skipped")}});
    }
    const auto saved = Count(metrics, "candidate_saved_inserts_estimate", -1);
    if (saved >= 0) {
      const auto extra = Count(metrics, "candidate_extra_work_estimate");
      const bool shared = node.name() == "SharedCandidateJoin";
      trace_.Decision("physical", "share_candidates",
                      shared ? Outcome::kApplied : Outcome::kRejected,
                      shared ? "saves_work" : "no_savings",
                      {{"operator_id", id}, {"saved_inserts", saved}, {"extra_work", extra}});
    }
    if (choices == nullptr) {
      return;
    }
    if (!choices->declined_guard.empty()) {
      trace_.Decision("physical", "guard", Outcome::kRejected, choices->declined_guard,
                      {{"operator_id", id}});
    }
    if (node.name() == "Scan") {
      trace_.Decision("physical", "scan_filters", Outcome::kApplied,
                      choices->pushed_predicates != 0 ? "pushed" : "no_pushdown",
                      {{"operator_id", id},
                       {"predicates", choices->pushed_predicates},
                       {"key_candidates", choices->key_candidates}});
    }
    if (!choices->group_layout.empty()) {
      trace_.Decision("physical", "group_layout", Outcome::kApplied, choices->group_layout,
                      {{"operator_id", id},
                       {"partition_top_n", choices->partition_top_n},
                       {"dictionaries", Count(metrics, "group_key_dictionaries")},
                       {"tuple_columns", Count(metrics, "tuple_group_key_columns")}});
    }
    if (!choices->late_materialization.empty()) {
      trace_.Decision(
          "physical", "late_materialization",
          choices->late_materialization == "narrow_scan" ? Outcome::kApplied : Outcome::kRejected,
          choices->late_materialization, {{"operator_id", id}});
    }
  }

  void Observed(const exec::ProfileNode& node, const Metrics& metrics, uint64_t id) {
    // estimated_rows is set only by Profiled on the operator producing the whole join,
    // never on its partial probe or surrounding PartUnion. Rows are observed output,
    // which can be a prefix under a LIMIT or on a failed run.
    const auto estimated = Count(metrics, "estimated_rows", -1);
    const bool opened = node.instances() != 0 || node.batches() != 0;
    if (opened) {
      const auto* choices = node.choices();
      const auto exhausted = choices != nullptr ? choices->exhausted.load() : 0;
      const auto failures = choices != nullptr ? choices->failed.load() : 0;
      const bool complete = succeeded_ && failures == 0 && node.instances() > 0 &&
                            exhausted == node.instances() && Replacement(node) == nullptr;
      trace_.Decision("runtime", "cardinality", Outcome::kApplied,
                      estimated < 0 ? "no_estimate" : "join_output",
                      {{"operator_id", id},
                       {"estimated_rows", estimated},
                       {"actual_rows", node.rows()},
                       {"complete", complete},
                       {"exhausted", exhausted},
                       {"failures", failures},
                       {"run_succeeded", succeeded_},
                       {"instances", node.instances()}});
    } else {
      trace_.Decision("runtime", "cardinality", Outcome::kSkipped, "unobserved",
                      {{"operator_id", id}, {"estimated_rows", estimated}, {"complete", false}});
    }
    if (const auto* choices = node.choices();
        choices != nullptr && !choices->verification.empty()) {
      const auto reason = choices->verification;
      trace_.Decision("runtime", "guard",
                      reason == "verified" ? Outcome::kApplied : Outcome::kRejected, reason,
                      {{"operator_id", id}});
    }
    // A projection of existing counters. They are aggregated across parts by the operator
    // itself. Tests and users of the original profile continue to see the same metrics.
    static constexpr auto kAdaptive =
        std::to_array<std::string_view>({"key_filter",
                                         "key_exact_filter",
                                         "key_pruned",
                                         "key_dropped",
                                         "key_exact_dropped",
                                         "cols_filter_only",
                                         "dict_pieces",
                                         "direct",
                                         "unique",
                                         "cols_dropped",
                                         "period_route",
                                         "parallel_probe_batches",
                                         "grouped_lookup_rows",
                                         "one_pass_lookup_rows",
                                         "composite_filter_bypassed_batches",
                                         "raw_parts",
                                         "partitioned_local_parts",
                                         "single_local_parts",
                                         "hybrid_local_parts",
                                         "promoted_local_parts",
                                         "narrow_scan_parts",
                                         "wide_scan_parts",
                                         "ordered_sum",
                                         "ordered_sum_fallback",
                                         "group_parts_per_task",
                                         "group_task_retries",
                                         "group_task_downgrades",
                                         "pruned",
                                         "late_parts",
                                         "direct_sets",
                                         "colocated_sets",
                                         "chained_sets",
                                         "tuple_id_bitmap",
                                         "shared_rows",
                                         "dimension_verified",
                                         "dimension_fallbacks",
                                         "shared_fallbacks",
                                         "shared_window_fallbacks",
                                         "tuple_group_key_fallbacks",
                                         "rank_buckets",
                                         "packed_sort_rows",
                                         "local_rank_order_rows"});
    for (const auto metric : kAdaptive) {
      const auto value = Count(metrics, metric, -1);
      if (value >= 0) {
        trace_.Decision("runtime", "adaptive", Outcome::kApplied, metric,
                        {{"operator_id", id}, {"value", value}});
      }
    }
  }

  static const exec::ProfileNode* Replacement(const exec::ProfileNode& node) {
    if (const auto* choices = node.choices();
        choices != nullptr && choices->retry_plan != nullptr) {
      return choices->retry_plan;
    }
    return node.fallback_plan();
  }

  void Visit(const exec::ProfileNode* node, uint64_t parent, bool executed) {
    if (node == nullptr || !visited_.insert(node).second) {
      return;
    }
    const auto [it, first] = ids_.try_emplace(node, ids_.size() + 1);
    const uint64_t id = it->second;
    const auto metrics = node->metrics();
    if (first) {
      Choice(*node, metrics, id, parent, executed);
    }
    if (const auto* choices = node->choices()) {
      // Profile writers have not started yet or have all joined. Each phase delivers
      // its own observations, including choices made by a local runtime rebuild.
      auto& cursor = delivered_[node];
      // A part built after Open can repeat the plan-time decision. Export only
      // new occurrences without changing the profile exposed to the caller.
      cursor.counts.resize(choices->decisions.size());
      for (std::size_t i = 0; i < choices->decisions.size(); ++i) {
        const auto& choice = choices->decisions[i];
        if (choice.occurrences > cursor.counts[i]) {
          trace_.OperatorDecision(id, choice.phase, choice.rule, choice.outcome, choice.reason,
                                  choice.evidence, choice.occurrences - cursor.counts[i]);
          cursor.counts[i] = choice.occurrences;
        }
      }
      const auto lost = choices->dropped.load();
      trace_.DroppedDecisions(lost - cursor.lost);
      cursor.lost = lost;
    }
    if (executed) {
      Observed(*node, metrics, id);
    }
    for (const auto* input : node->children()) {
      Visit(input, id, executed);
    }
    if (const auto* producer = node->shared_producer(); producer != nullptr) {
      Visit(producer, id, executed);
      if (first) {
        trace_.Decision("physical", "shared_reader", Outcome::kApplied, "reuse",
                        {{"operator_id", id}, {"producer_id", ids_.at(producer)}});
      }
    }
    if (const auto* fallback = Replacement(*node); fallback != nullptr) {
      Visit(fallback, id, executed);
      const auto* choices = node->choices();
      const std::string_view trigger = choices != nullptr && !choices->retry_reason.empty()
                                           ? choices->retry_reason
                                           : "replaced_operator";
      trace_.Decision("runtime", "local_retry", Outcome::kApplied, trigger,
                      {{"operator_id", id}, {"replacement_id", ids_.at(fallback)}});
    }
  }

  struct Cursor {
    std::vector<uint64_t> counts;
    uint64_t lost = 0;
  };
  bool succeeded_ = true;
  std::unordered_map<const exec::ProfileNode*, Cursor> delivered_;
  plan::PlannerTrace& trace_;
  std::unordered_map<const exec::ProfileNode*, uint64_t> ids_;
  std::unordered_set<const exec::ProfileNode*> visited_;
};

}  // namespace antb1::engine
