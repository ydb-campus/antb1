#include "unnesting.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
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

#include "antb1/common/check.h"
#include "antb1/common/narrow.h"
#include "antb1/plan/branch_truth.h"
#include "antb1/plan/literal.h"
#include "antb1/plan/logical_plan.h"
#include "antb1/plan/optimizer.h"
#include "antb1/plan/planner_trace.h"
#include "antb1/plan/sql_status.h"

#include "arithmetic_rewrite.h"
#include "column_classes.h"
#include "compute_safety.h"
#include "join_cost.h"
#include "join_statistics.h"
#include "key_type.h"
#include "logical_plan_internal.h"
#include "strictness.h"

// The unnesting pass (ADR 0023; ADR 0041's decisions 16 to 20), the first and only fallible step of
// Optimize: it replaces every dependent join with ordinary joins, or rejects the query with exit
// code 4 at the subquery's span. Outermost first, as the top-down algorithm goes. The rules find
// columns by their ids and never read or set a position: plan::ResolvePositions sets every
// position at the end (ADR 0022).

namespace antb1::plan {
namespace {

LogicalNodePtr Make(LogicalNode node) {
  return std::make_shared<const LogicalNode>(std::move(node));
}

// ---- the pieces the rules share ----

// Which side of a dependent join an expression reads.
struct Sides {
  bool inner = false;
  bool outer = false;

  [[nodiscard]] bool both() const { return inner && outer; }
  [[nodiscard]] bool outer_only() const { return outer && !inner; }
};

Sides SidesOf(const Expr& expr, const std::set<ColumnId>& outer_ids) {
  std::vector<ColumnId> reads;
  CollectColumnIds(expr, reads);
  Sides sides;
  for (const ColumnId id : reads) {
    if (id == kNoColumnId) {
      continue;
    }
    (outer_ids.contains(id) ? sides.outer : sides.inner) = true;
  }
  return sides;
}

// The expression of `computed` that defines `id`, or nullptr.
const ExprPtr* DefinedBy(const ComputeNode& computed, ColumnId id) {
  const auto it = std::ranges::find(computed.ids, id);
  if (it == computed.ids.end()) {
    return nullptr;
  }
  return &computed.exprs.at(Narrow<std::size_t>(it - computed.ids.begin()));
}

// A key of the rewritten join, where the conjunct is an equality of a pure-inner and a pure-outer
// side whose common type is not DOUBLE (ADR 0023's Path 1), or an IS NOT DISTINCT FROM of them,
// whose key is NULL-equal (ADR 0037's OJ5b). Both sides must be plain columns: an equality over an
// expression stays a residual, which is always correct and never wrong.
struct KeyParts {
  ColumnExpr inner;
  ColumnExpr outer;
  LogicalType inner_type = LogicalType::kBigInt;
  LogicalType outer_type = LogicalType::kBigInt;
  LogicalType key_type = LogicalType::kBigInt;
  // What the binder calls each side. BindBool's column_of puts the names in the PredicateExpr's
  // own predicate, positionally, while the ids live in the operands; EXPLAIN prints them, so a key
  // built without them reads `keys=[outer = inner]`.
  std::string inner_name;
  std::string outer_name;
  bool null_equal = false;  // IS NOT DISTINCT FROM: a NULL matches a NULL
};

std::optional<KeyParts> ComparedColumns(const Expr& expr, const std::set<ColumnId>& outer_ids) {
  const auto* predicate = std::get_if<PredicateExpr>(&expr.node);
  if (predicate == nullptr || predicate->operands.size() != 2) {
    return std::nullopt;
  }
  const bool null_equal = predicate->predicate.kind == Predicate::Kind::kIsNotDistinct;
  if (!null_equal && predicate->predicate.kind != Predicate::Kind::kIsDistinct &&
      predicate->predicate.kind != Predicate::Kind::kCompareColumns) {
    return std::nullopt;
  }
  const auto* a = std::get_if<ColumnExpr>(&predicate->operands[0]->node);
  const auto* b = std::get_if<ColumnExpr>(&predicate->operands[1]->node);
  if (a == nullptr || b == nullptr) {
    return std::nullopt;
  }
  const bool a_outer = outer_ids.contains(a->id);
  const bool b_outer = outer_ids.contains(b->id);
  if (a_outer == b_outer) {
    return std::nullopt;  // both sides on one side of the join: no key
  }
  const Expr& inner_expr = *predicate->operands[a_outer ? 1 : 0];
  const Expr& outer_expr = *predicate->operands[a_outer ? 0 : 1];
  const std::optional<LogicalType> key = KeyType(inner_expr.type, outer_expr.type);
  if (!key.has_value()) {
    return std::nullopt;  // DOUBLE, or no type holds both: a residual
  }
  const auto name_of = [](const std::optional<BoundColumn>& column, const Expr& fallback) {
    return column.has_value() && !column->name.empty() ? column->name : fallback.name;
  };
  const std::optional<BoundColumn>& first = predicate->predicate.column;
  const std::optional<BoundColumn>& second = predicate->predicate.other;
  return KeyParts{.inner = a_outer ? *b : *a,
                  .outer = a_outer ? *a : *b,
                  .inner_type = inner_expr.type,
                  .outer_type = outer_expr.type,
                  .key_type = *key,
                  .inner_name = name_of(a_outer ? second : first, inner_expr),
                  .outer_name = name_of(a_outer ? first : second, outer_expr),
                  .null_equal = null_equal};
}

bool IsEquality(const Expr& expr) {
  const auto* p = std::get_if<PredicateExpr>(&expr.node);
  return p != nullptr && (p->predicate.kind == Predicate::Kind::kIsNotDistinct ||
                          (p->predicate.kind == Predicate::Kind::kCompareColumns &&
                           p->predicate.op == CompareOp::kEq));
}

std::optional<KeyParts> AsKey(const Expr& expr, const std::set<ColumnId>& outer_ids) {
  return IsEquality(expr) ? ComparedColumns(expr, outer_ids) : std::nullopt;
}

// How many times the aggregation's own input must exceed the outer side before restricting it to
// the keys that side binds is worth a build and a probe (RestrictToTheOuterKeys below).
//
// Four, which is low on purpose, because the outer number is an **upper bound** and can be far
// loose: on the query this gains most it is a semi join's 80,000,000 standing for the 868,888 rows
// the join really yields. A loose bound makes the test refuse where it would have paid, never fire
// where it would not, which is the safe direction for a rewrite that has to pay for itself.
constexpr int64_t kLeastRestriction = 4;

// Whether to restrict: both sides estimated, and the aggregation's input at least
// kLeastRestriction times the outer side. An unknown estimate refuses, as ADR 0032's gate does and
// for its reason -- a small outer side is what argues *for* the rewrite, so an unknown one has to
// argue against. The groups the restriction would avoid building are the quantity that would
// actually decide this, and nothing estimates a group count, so the rows standing in for them are
// the proxy and this is the whole of the evidence.
bool RestrictionIsWorth(const std::optional<int64_t>& outer, const std::optional<int64_t>& inner) {
  if (!outer.has_value() || !inner.has_value() || *outer <= 0 || *inner <= 0) {
    return false;
  }
  return Int128{*inner} >= Int128{kLeastRestriction} * Int128{*outer};
}

// A join or set operation blocks D5. A computed key also has no scan column to filter,
// but for a small input the extra hash build can cost more than grouping the whole input.
// At 3,000 rows with 101 groups it cost 20%; at 4,096 distinct rows it already saved 15%.
constexpr int64_t kMinRestrictionRows = 4096;

bool NeedsKeyRestriction(const LogicalNodePtr& node, ColumnId key, PlannerTrace* trace) {
  if (node == nullptr) {
    return false;
  }
  if (std::holds_alternative<JoinNode>(*node) || std::holds_alternative<UnionAllNode>(*node) ||
      std::holds_alternative<SetOperationNode>(*node)) {
    return true;
  }
  if (const auto* compute = std::get_if<ComputeNode>(node.get());
      compute != nullptr && std::ranges::contains(compute->ids, key) &&
      EstimateRows(*compute->input, trace).value_or(0) >= kMinRestrictionRows) {
    return true;
  }
  if (const auto* project = std::get_if<ProjectNode>(node.get())) {
    const auto at = std::ranges::find(project->ids, key);
    if (at != project->ids.end()) {
      key = project->columns.at(Narrow<std::size_t>(at - project->ids.begin())).id;
    }
  }
  return std::ranges::any_of(InputsOf(*node), [key, trace](const LogicalNodePtr& input) {
    return NeedsKeyRestriction(input, key, trace);
  });
}

const Expr* BeforeExactWidening(const Expr* expr) {
  if (const auto* cast = std::get_if<CastExpr>(&expr->node);
      cast != nullptr && IsExactWidening(cast->operand->type, expr->type)) {
    return BeforeExactWidening(cast->operand.get());
  }
  return expr;
}

// A column and its exact widening casts are safe to evaluate on extra binding or probe rows.
std::optional<ColumnId> WidenedColumn(const Expr& expr) {
  if (const auto* column = std::get_if<ColumnExpr>(&BeforeExactWidening(&expr)->node)) {
    return column->id;
  }
  return std::nullopt;
}

// A generic clone must preserve row identity and values. LIMIT and windows can choose different
// tied rows on replay. A membership set can use the narrower CanReplayWindowMembership proof.
bool UnsafeToClone(const LogicalNodePtr& node) {
  if (node == nullptr) {
    return false;
  }
  if (std::holds_alternative<LimitNode>(*node) || std::holds_alternative<WindowNode>(*node)) {
    return true;
  }
  return std::ranges::any_of(InputsOf(*node),
                             [](const LogicalNodePtr& input) { return UnsafeToClone(input); });
}

// The binding-domain safety proof covers aggregate state and argument evaluation.
// RANK and whole-partition aggregates also associate the same value with each row
// on a second pass. A slice, ROW_NUMBER, or a ROWS prefix can choose different peers.
bool CanReplayWindowMembership(const LogicalNodePtr& node) {
  // Avoid duplicating pending decorrelation work down a chain of memberships.
  if (std::holds_alternative<LimitNode>(*node) ||
      std::holds_alternative<DependentJoinNode>(*node)) {
    return false;
  }
  if (const auto* project = std::get_if<ProjectNode>(node.get());
      project != nullptr && project->columns.size() == 1 &&
      std::ranges::none_of(project->constants, &std::optional<Constant>::has_value)) {
    const auto* window = std::get_if<WindowNode>(project->input.get());
    if (window != nullptr && window->calls.size() == 1 &&
        window->calls.front().kind == WindowCall::Kind::kRowNumber &&
        window->calls.front().id == project->columns.front().id) {
      // Selecting the ordinal alone keeps 1..n in each partition, even if
      // a different input row gets a particular ordinal on the second pass.
      return CanReplayWindowMembership(window->input);
    }
  }
  if (const auto* window = std::get_if<WindowNode>(node.get());
      window != nullptr && std::ranges::any_of(window->calls, [](const WindowCall& call) {
        return call.kind == WindowCall::Kind::kRowNumber ||
               call.frame == WindowCall::Frame::kRowsPrefix;
      })) {
    return false;
  }
  return std::ranges::all_of(InputsOf(*node), CanReplayWindowMembership);
}

// The part of a dependent join's left input that the semi-join reduction clones for its domain, or
// nullptr where it declines: the first node down from `outer` that holds no dependent join and no
// free variable and outputs every column of `keys`, through the nodes that keep a binding's key
// values as they are and add no row -- filters, computes (replaying safe key expressions), the left
// input of a dependent join (stacked correlated subqueries, which the pass rewrites after this
// one), and the left input of a join that outputs no row of it padded. Every binding the outer side
// makes is then a row of the base, so its keys are a superset of the bound ones, which is all a
// domain needs to be: the restriction removes only groups no outer row reads.
LogicalNodePtr DomainBase(const LogicalNodePtr& outer, const std::set<ColumnId>& keys) {
  LogicalNodePtr node = outer;
  while (node != nullptr &&
         (FirstDependentJoin(node) != nullptr || !FreeVariables(*node).empty())) {
    if (const auto* filter = std::get_if<FilterNode>(node.get())) {
      node = filter->input;
    } else if (const auto* compute = std::get_if<ComputeNode>(node.get())) {
      ComputeNode keys_to_replay{.span = compute->span};
      std::set<ColumnId> sources;
      for (const ColumnId key : keys) {
        const ExprPtr* expr = DefinedBy(*compute, key);
        if (expr == nullptr) {
          sources.insert(key);
          continue;
        }
        std::vector<ColumnId> reads;
        CollectColumnIds(**expr, reads);
        if (reads.empty() || std::holds_alternative<ColumnExpr>((*expr)->node)) {
          return nullptr;
        }
        keys_to_replay.ids.push_back(key);
        keys_to_replay.exprs.push_back(*expr);
        sources.insert(reads.begin(), reads.end());
      }
      if (!keys_to_replay.ids.empty()) {
        keys_to_replay.input = DomainBase(compute->input, sources);
        // The base can hold more rows than the outer block. Recheck each expression there
        // before replaying it, including casts of other computed keys.
        if (keys_to_replay.input == nullptr ||
            !std::ranges::all_of(keys_to_replay.exprs, [&](const ExprPtr& expr) {
              return CanPrecomputeScalarKey(*expr, keys_to_replay.input);
            })) {
          return nullptr;
        }
        return Make(std::move(keys_to_replay));
      }
      node = compute->input;
    } else if (const auto* dependent = std::get_if<DependentJoinNode>(node.get())) {
      node = dependent->left;
    } else if (const auto* join = std::get_if<JoinNode>(node.get());
               join != nullptr && !Traits(join->kind).pads_left) {
      node = join->left;
    } else {
      return nullptr;
    }
  }
  if (node == nullptr || UnsafeToClone(node)) {
    return nullptr;
  }
  const std::vector<ColumnId> outputs = OutputIds(*node);
  if (!std::ranges::all_of(keys, [&outputs](ColumnId id) {
        return std::ranges::find(outputs, id) != outputs.end();
      })) {
    return nullptr;
  }
  return node;
}

// A binding that survived an inner join has a witness on either side of
// each equality. Follow those witnesses through aliases, keeping a whole
// tuple on one input. Mixing columns from separate scans would invent pairs.
struct RestrictionSource {
  std::span<const LogicalNodePtr> shared_readers;
  std::optional<int64_t> probe_rows;
  int64_t outer_rows;
  int64_t groups;
  int64_t rows = 0;
  RowEstimates estimates{};
  LogicalNodePtr input;
  std::vector<JoinKey> keys;

  // Decline the entire substitution if a discarded branch could raise an
  // expression error. Aggregates also stay visible for sharing discovery.
  bool Visit(const LogicalNodePtr& node, std::vector<JoinKey> mapped, bool crossed_join) {
    // These exact occurrences will be scans of the same materialized result.
    // Do not descend into the producer or select it as an independent lookup.
    if (std::ranges::contains(shared_readers, node)) {
      return true;
    }
    if (const auto* project = std::get_if<ProjectNode>(node.get())) {
      for (auto& key : mapped) {
        const auto at = std::ranges::find(project->ids, key.right.id);
        if (at == project->ids.end()) {
          // A sibling owns this key. Still validate the discarded subtree.
          return Visit(project->input, {}, crossed_join);
        }
        const auto i = Narrow<std::size_t>(at - project->ids.begin());
        if ((!project->constants.empty() && project->constants[i]) ||
            project->columns[i].type != key.right.type) {
          return false;
        }
        key.right = project->columns[i];
      }
      return Visit(project->input, std::move(mapped), crossed_join);
    }
    if (const auto* join = std::get_if<JoinNode>(node.get())) {
      if (join->kind != JoinKind::kInner || join->keys.empty() || !join->residual.empty() ||
          join->verify_dimension_business_field ||
          std::ranges::any_of(join->keys, &JoinKey::null_equal)) {
        return false;
      }
      auto left = mapped;
      for (const auto& equality : join->keys) {
        for (auto& key : left) {
          if (key.right.id == equality.right.id) {
            key.right = equality.left;
          }
        }
        for (auto& key : mapped) {
          if (key.right.id == equality.left.id) {
            key.right = equality.right;
          }
        }
      }
      return Visit(join->left, std::move(left), true) &&
             Visit(join->right, std::move(mapped), true);
    }
    // Keep filters attached. Cap the entire scan against the probe, then
    // compare the estimated membership builds after filtering.
    const LogicalNode* leaf = node.get();
    while (const auto* filter = std::get_if<FilterNode>(leaf)) {
      if (!std::ranges::all_of(filter->predicates, CanSkipPredicate)) {
        return false;
      }
      leaf = filter->input.get();
    }
    const auto* scan = std::get_if<ScanNode>(leaf);
    if (scan == nullptr || !scan->table) {
      return false;
    }
    const auto count = scan->table->exact_row_count();
    if (!crossed_join || mapped.empty() || !count || *count <= 0 ||
        scan->ids.size() != scan->fields.size()) {
      return true;
    }
    std::vector<std::optional<int64_t>> domains;
    domains.reserve(mapped.size());
    std::set<int> counted;
    for (auto& key : mapped) {
      const auto at = std::ranges::find(scan->ids, key.right.id);
      if (at == scan->ids.end() || key.right.type != key.left.type) {
        return true;
      }
      const auto index = at - scan->ids.begin();
      key.right.index = Narrow<int>(index);
      const int field = scan->fields[Narrow<std::size_t>(index)];
      // Two equality paths may reach the same field. Keep both keys but count it once.
      if (mapped.size() == 1 || counted.insert(field).second) {
        domains.push_back(estimates.Column(scan->table, field).domain);
      }
    }
    const int64_t kept = estimates.FilteredScanRows(*node, *count);
    // Every matching tuple occurs in every scan that supplies the whole key.
    // Even a scan too large to build can reveal a much smaller group count.
    const int64_t distinct = GroupCountFromDomains(domains, kept).value_or(kept);
    if (distinct < groups) {
      groups = distinct;
      input.reset();
    }
    if (kept <= 0 || kept >= outer_rows || distinct > groups || (input && kept >= rows) ||
        !RestrictionIsWorth(count, probe_rows)) {
      return true;
    }
    rows = kept;
    input = node;
    keys = std::move(mapped);
    return true;
  }
};

// ADR 0023's **semi-join reduction**: `input` restricted to the rows whose correlated key the outer
// side binds, or `input` itself where the gate refuses or the pass cannot name a key.
//
// Path 2's substitution drops this restriction. The formalization's Lemma 4.2 puts a map where the
// domain D was, which keeps the answer and loses what D carried, "because a map restricts nothing"
// -- so the aggregation below builds a group for every key of its own table while the join above
// reads a thousandth of them. This puts the restriction back, as the ADR's own deferred item asks.
//
// **A semi join rather than an inner join to a de-duplicated domain**, and each reason earned its
// place in the measurements: it cannot multiply its probe's rows, so duplicate-freeness needs
// neither an argument nor a GROUP BY to enforce it; the restriction gate requires the outer
// domain to be smaller, so ChooseBuildSide keeps that domain on the build side; and it outputs
// only its preserved input's columns, so the
// grouping above it reads exactly what it read before.
//
// The domain starts as a **clone** of the outer side: a plan is a tree, and the same
// node under both the join and this restriction is a column defined twice, which aborts
// (CloneWithFreshIds). An equivalent key on a smaller scan can replace the cloned join when
// evaluating extra groups is safe. The original join above still decides which groups survive.
//
// It removes only rows whose group no outer row reads, so no surviving group's value moves; and the
// join above matches each outer row to at most one group, so no row count above it moves either.
LogicalNodePtr RestrictToTheOuterKeys(LogicalNodePtr input, const DependentJoinNode& join,
                                      const std::map<ColumnId, ColumnId>& equivalent,
                                      const std::set<ColumnId>& null_equal,
                                      const std::map<ColumnId, BoundColumn>& described,
                                      JoinBack join_back, ColumnId& last_id,
                                      int64_t build_side_ratio, PlannerTrace* trace,
                                      const LogicalNodePtr& origin,
                                      bool allow_extra_groups = false) {
  const auto restriction = [&](TraceOutcome outcome, std::string_view reason,
                               int64_t outer_rows = -1, int64_t inner_rows = -1) {
    if (trace != nullptr && trace->WantsDecision("key_restriction")) {
      trace->Decision("unnest", "key_restriction", outcome, reason,
                      {{"node_id", trace->NodeId(origin)},
                       {"keys", equivalent.size()},
                       {"outer_rows", outer_rows},
                       {"inner_rows", inner_rows},
                       {"min_ratio", kLeastRestriction}});
    }
  };
  // **One correlated column over a bare scan is ADR 0029's D5 to restrict, not this -- under an
  // INNER join back.** D5 publishes the join's key set to the aggregation's own scan, which costs a
  // filter rather than a build and a probe, and it takes exactly one key. Where it can apply, this
  // rewrite can only repeat it: measured at SF 100 on the query whose correlation is a single key
  // over a scan, restricting it as well cost **1.420x** -- the aggregate's rows and groups did not
  // move at all, because D5 had already removed the same rows, while the clone re-read the
  // 600-million-row join its outer side is.
  //
  // For a single key, follow the filter through the same column remaps as the physical planner.
  // It stops at a join, a union, or a Compute that defines the key (including SQ10's widening).
  // In those cases the costed semi join can still discard unbound keys before grouping.
  //
  // Measured on the query of the 22 shaped this way: **0.931x** and a peak of 483 MiB against
  // 1,011, its aggregation building 47,107 groups over 64,000 rows where it built 11,829,402 over
  // 16,042,800 -- with every other query of the 22 flat.
  //
  // What a plan may *not* read off is the filter itself: ADR 0029's filters are attached by the
  // physical planner, long after this pass runs, which is why these two structural facts stand in
  // for it. ADR 0030 states the hazard they guard against -- "before costing a shared sub-plan,
  // check whether a consumer is already pruned by one" -- and a wrong guess here is not a wrong
  // answer but a rewrite that pays twice for one reduction.
  //
  // A LEFT join back (ADR 0041's SQ6) initially builds the aggregation. D5 offers keys only
  // to a probe that drops unmatched rows. Keep this restriction even for a bare scan so the
  // original plan groups only relevant keys and a later COUNT rewrite can reuse the outer build.
  if (join_back == JoinBack::kInner && equivalent.size() == 1 &&
      !NeedsKeyRestriction(input, equivalent.begin()->second, trace)) {
    restriction(TraceOutcome::kSkipped, "single_scan_key");
    return input;
  }
  // **An outer side holding a dependent join is not cloned whole, and that is what bounds the
  // copying.** The pass is top-down, so a dependent join still in this one's left input is one this
  // rewrite has not reached: cloning it would duplicate a rewrite that clones in turn, and k
  // stacked correlated subqueries would cost 2^k nodes. Measured before this condition, on a query
  // of k conjuncts over one correlation: 45 plan lines at k=1, 1,533 at k=8 and 24,573 at k=12,
  // where planning alone took 1.3 s. So the clone is of the base below the stack (DomainBase): each
  // join of a chain clones that base once, and a plan's size stays linear in the rewrites, which is
  // what ADR 0022's relation limit needs in order to go on bounding every walk of a plan. Where no
  // such base outputs every key, the restriction declines, as it did for any stack before ADR
  // 0041's SQ6
  // -- where a LEFT join back, which D5 does not reach, would otherwise group every inner key.
  //
  // It also keeps the Lemma 3.1 check below unreachable by construction: a free variable can only
  // enter `join.left` through a dependent join, which the base holds none of, and the clone lands
  // in the new join's right input, where a free variable would fail the query with an internal
  // error rather than decline.
  std::set<ColumnId> wanted;  // the outer columns the restriction keys on
  for (const auto& [outer_id, inner_id] : equivalent) {
    wanted.insert(outer_id);
  }
  const LogicalNodePtr base = DomainBase(join.left, wanted);
  if (base == nullptr) {
    restriction(TraceOutcome::kRejected, "no_cloneable_base");
    return input;
  }
  const auto outer_rows = EstimateRows(*base, trace);
  const auto inner_rows = EstimateRows(*input, trace);
  if (!RestrictionIsWorth(outer_rows, inner_rows)) {
    restriction(TraceOutcome::kRejected,
                !outer_rows || !inner_rows ? "missing_estimate" : "insufficient_reduction",
                outer_rows.value_or(-1), inner_rows.value_or(-1));
    return input;
  }
  const std::vector<ColumnId> outer_ids = OutputIds(*base);
  const LogicalNodePtr domain = CloneWithFreshIds(base, last_id);
  const std::vector<ColumnId> domain_ids = OutputIds(*domain);
  if (domain_ids.size() != outer_ids.size()) {
    restriction(TraceOutcome::kRejected, "clone_columns");
    return input;  // a clone outputs what it cloned: nothing to key on if it does not
  }
  std::vector<JoinKey> keys;
  for (const auto& [outer_id, inner_id] : equivalent) {
    const auto at = std::ranges::find(outer_ids, outer_id);
    const auto inner = described.find(inner_id);
    const auto outer = described.find(outer_id);
    if (at == outer_ids.end() || inner == described.end() || outer == described.end() ||
        inner->second.type != outer->second.type) {
      restriction(TraceOutcome::kRejected, "incompatible_key");
      return input;  // declining costs only speed: Path 2 without the restriction is the plan
    }
    BoundColumn key = outer->second;
    key.id = domain_ids[Narrow<std::size_t>(at - outer_ids.begin())];
    // The key the join above takes, NULL-equal where that one is: a NULL group is read by an outer
    // row whose column is NULL, so it must not be restricted away.
    keys.push_back(JoinKey{.left = inner->second,
                           .right = std::move(key),
                           .null_equal = null_equal.contains(outer_id)});
  }
  if (keys.empty()) {
    restriction(TraceOutcome::kRejected, "no_keys");
    return input;
  }
  const std::optional<int64_t> rows = EstimateRows(*input, trace);
  const BuildSide build =
      ChooseBuildSide(rows, EstimateRows(*domain, trace), build_side_ratio, trace);
  JoinNode semi{.kind = JoinKind::kSemi,
                .left = std::move(input),
                .right = domain,
                .keys = std::move(keys),
                .residual = {},
                .build = build,
                .estimate = rows,  // a semi join keeps a subset of its probe
                .span = join.span};
  if (base == join.left && join_back == JoinBack::kLeft) {
    semi.outer_key_restriction = JoinNode::Restriction::kExact;
  } else if (base == join.left) {
    // Keep the exact clone until the optimizer has saved its memory retry.
    semi.outer_key_restriction =
        allow_extra_groups ? JoinNode::Restriction::kSafe : JoinNode::Restriction::kGuarded;
  }
  restriction(TraceOutcome::kApplied, base == join.left ? "clone_outer" : "clone_base",
              outer_rows.value_or(-1), inner_rows.value_or(-1));
  return Make(std::move(semi));
}

// ---- the rule table (ADR 0041's decisions 16 to 18) ----

// How a dependent join's kind is unnested, read from its traits, never from its name (decision 16).
enum class Mode : std::uint8_t {
  // A join that keeps, drops or marks left rows and reads none of its right input's columns, and
  // that can evaluate the correlated conjuncts over candidate pairs (semi, anti and mark joins):
  // they move into it, as ADR 0023's Path 1 has it.
  kLift,
  // A join that appends its right input's one row (one-row): a static aggregate grouped by the
  // representatives of the outer columns, by substitution, as ADR 0023's Path 2 has it.
  kValue,
  // Preserve maps and partitions for EXISTS, grouped membership and scalar selects.
  kPartitioned,
};

// A membership mark uses lift mode to find its correlation keys, then becomes ordinary marks
// and a Boolean expression. The binder makes no dependent null-aware anti, inner, LEFT or FULL.
std::optional<Mode> ModeOf(JoinKind kind) {
  const JoinKindTraits traits = Traits(kind);
  if (traits.single_match) {
    return Mode::kPartitioned;  // carry binding keys through maps, grouping and HAVING
  }
  if (traits.one_row) {
    return Mode::kValue;
  }
  // UnnestJoin requires membership operands for a null-aware mark.
  if (kind == JoinKind::kNullAwareMark ||
      ((traits.filters_left || traits.appends_mark) && traits.residuals)) {
    return Mode::kLift;
  }
  return std::nullopt;
}

// What every rule reads of the dependent join it unnests (decision 16).
struct Correlation {
  const DependentJoinNode& join;
  Mode mode;
  std::set<ColumnId> outer;  // the left input's output
  ColumnId& last_id;
  int64_t build_side_ratio;
  std::span<const Ancestor> above;  // the plan's root down to the join's parent
  UnnestReport* report = nullptr;
  PlannerTrace* trace = nullptr;
  // Borrow the original occurrence through retries. Resolve its ID only for a selected rule,
  // so filtered decisions cannot exhaust the statement's bounded identity map.
  const LogicalNodePtr& origin;
  bool in_nested_scalar_build = false;
  bool exact_nested_bindings = false;

  // Each nested attempt keeps the ID of the original dependent join. A refusal here can
  // be followed by a different strategy, so it only rejects the current candidate.
  void Record(std::string_view rule, TraceOutcome outcome, std::string_view reason) const {
    if (trace != nullptr && trace->WantsDecision(rule)) {
      trace->Decision("unnest", rule, outcome, reason,
                      {{"node_id", trace->NodeId(origin)},
                       {"kind", std::to_underlying(join.kind)},
                       {"depth", above.size()},
                       {"membership", join.membership.has_value()}});
    }
  }

  // Refuse a shape at the subquery operator. Negation of a mark stands above the join.
  [[nodiscard]] arrow::Status Refuse(std::string_view reason, std::string_view what) const {
    Record("unnest_refusal", TraceOutcome::kRejected, reason);
    if (join.kind == JoinKind::kNullAwareMark) {
      return UnsupportedError(std::format("a correlated membership mark {} is not supported", what),
                              join.span);
    }
    if (join.membership.has_value()) {
      return UnsupportedError(std::format("a correlated {} {} is not supported",
                                          join.kind == JoinKind::kAnti ? "NOT IN" : "IN", what),
                              join.span);
    }
    if (mode == Mode::kValue || Traits(join.kind).single_match) {
      return UnsupportedError(std::format("a correlated scalar subquery {} is not supported", what),
                              join.span);
    }
    const JoinKindTraits traits = Traits(join.kind);
    return UnsupportedError(
        std::format("a correlated {} {} is not supported",
                    traits.drops_unmatched_left || traits.appends_mark ? "EXISTS" : "NOT EXISTS",
                    what),
        join.span);
  }
  // A node on the way to the correlated filter that this mode has no rule for.
  [[nodiscard]] arrow::Status RefuseShape(std::string_view reason) const {
    return Refuse(reason,
                  mode == Mode::kValue
                      ? "over a block that is not an ungrouped aggregate over its correlation"
                      : "over a block that is not a plain FROM and WHERE");
  }
};

// What a node between the dependent join and its correlated filter is to the rewrite (decision 17).
enum class Role : std::uint8_t {
  kDropped,  // lift: the select list, its computed items or its sort, which the join reads none of
  kMap,      // value: a Project or Compute over the static aggregate, rebuilt above it
  kStatic,   // value: the ungrouped Aggregate, grouped by the representatives
  kArguments,    // value: a Compute of the aggregate's arguments, substituted
  kInputFilter,  // value: a local filter reading a scalar supplied by the binding domain
  kHaving,       // value: a HAVING over the static aggregate, a CASE above it (decision 17)
  kJoin,         // a join with an independent right input; 1:1 above a static aggregate
  kGroup,        // EXISTS: append the representatives to the grouping keys
  kSets,         // EXISTS: append them to every nonempty grouping set
  kLimit,        // EXISTS: count surviving rows per binding for OFFSET

  // A scalar over the completed groups of a partitioned scalar.
  kNestedScalar,
};

struct Step {
  LogicalNodePtr node;
  Role role = Role::kDropped;
};

// The way from the dependent join down to its correlated filter, or to the independent
// input of a mark whose selected expression supplies the entire correlation.
struct Spine {
  std::vector<Step> steps;                // top-down
  const FilterNode* filter = nullptr;     // the correlated conjuncts, as kIsTrue over `computed`
  const ComputeNode* computed = nullptr;  // their expressions
  LogicalNodePtr below;                   // the block's own joins, kept whole
  const LogicalNode* filter_node = nullptr;
  bool independent_having = false;
};

// An explicit GROUP BY of enclosing columns has at most one group per binding.
const GroupAggregateNode* BindingGroup(const Spine& spine, const std::set<ColumnId>& outer) {
  for (const Step& step : spine.steps) {
    if (const auto* group = std::get_if<GroupAggregateNode>(step.node.get()); group != nullptr) {
      if (!group->keys.empty() && std::ranges::all_of(group->keys, [&](const BoundColumn& key) {
            return outer.contains(key.id);
          })) {
        return group;
      }
      break;
    }
  }
  return nullptr;
}

bool ReadsOnlyEnclosingBindings(const DependentJoinNode& join, const std::set<ColumnId>& outer) {
  if ((join.kind != JoinKind::kOneRow && join.kind != JoinKind::kSemi &&
       join.kind != JoinKind::kAnti) ||
      join.membership || !FreeVariables(*join.left).empty()) {
    return false;
  }
  const auto free = FreeVariables(*join.right);
  return !free.empty() &&
         std::ranges::all_of(free, [&](ColumnId id) { return outer.contains(id); });
}

bool SafeIndependentHavingInput(const LogicalNodePtr& input);

bool DirectHavingCorrelation(std::span<const Step> steps, const std::set<ColumnId>& outer) {
  const bool reads_binding = std::ranges::any_of(steps, [](const Step& step) {
    return step.role == Role::kHaving && !FreeVariables(*step.node).empty();
  });
  return reads_binding && std::ranges::none_of(steps, [&](const Step& step) {
           if (step.role == Role::kJoin) {
             return true;
           }
           if (const auto* project = std::get_if<ProjectNode>(step.node.get())) {
             return std::ranges::any_of(project->columns, [&](const BoundColumn& column) {
               return outer.contains(column.id);
             });
           }
           if (const auto* compute = std::get_if<ComputeNode>(step.node.get())) {
             return std::ranges::any_of(
                 compute->exprs, [&](const ExprPtr& expr) { return SidesOf(*expr, outer).outer; });
           }
           return false;
         });
}

// The descent: one rule per node type, and no other overload, so that a new node type does not
// compile until it has its rule (decision 17). Each rule records the node and goes on into its
// input, ends the descent at the correlated filter, or declines, which refuses the shape. The first
// Filter over a Compute is the correlated one: the binder pulls every correlated conjunct of a
// block up into it, so nothing below it reads an outer column, which Lemma 3.1's check after the
// rewrite verifies.
struct Descent {
  enum class Stage : std::uint8_t { kAbove, kUnderStatic, kUnderArguments };
  enum class Next : std::uint8_t { kInput, kFound, kDeclined };

  Mode mode;
  const std::set<ColumnId>& outer;
  bool exists_value = false;
  bool allow_nested_scalar = false;
  Stage stage = Stage::kAbove;
  Spine spine;
  LogicalNodePtr node;  // the node the rule is called on

  Next Record(Role role) {
    spine.steps.push_back(Step{.node = node, .role = role});
    return Next::kInput;
  }
  // A correlated filter where the stage admits one: lift mode above everything, value mode under
  // the static aggregate.
  Next Filter(const FilterNode& filter) {
    const bool admitted = mode != Mode::kValue ? stage == Stage::kAbove : stage != Stage::kAbove;
    const auto* computed = std::get_if<ComputeNode>(filter.input.get());
    if (!admitted || computed == nullptr) {
      return Next::kDeclined;
    }
    spine.filter = &filter;
    spine.filter_node = node.get();
    spine.computed = computed;
    spine.below = computed->input;
    return Next::kFound;
  }

  // A Filter above the static aggregate in value mode is its HAVING, which becomes a CASE over the
  // maps above it, never a filter (decision 17's Filter row): a binding whose group it rejects
  // still reads the subquery's value, NULL.
  Next operator()(const FilterNode& filter) {
    if (mode != Mode::kValue) {
      const auto* computed = std::get_if<ComputeNode>(filter.input.get());
      const bool correlated =
          computed != nullptr &&
          std::ranges::any_of(filter.predicates, [&](const Predicate& predicate) {
            const ExprPtr* expr =
                predicate.column.has_value() ? DefinedBy(*computed, predicate.column->id) : nullptr;
            return expr != nullptr && SidesOf(**expr, outer).outer;
          });
      if (correlated) {
        return Filter(filter);
      }
      return mode == Mode::kPartitioned ? Record(Role::kHaving) : Next::kDeclined;
    }
    if (mode == Mode::kValue && stage == Stage::kAbove) {
      return Record(Role::kHaving);
    }
    if (const auto* child = std::get_if<DependentJoinNode>(filter.input.get());
        child != nullptr && ReadsOnlyEnclosingBindings(*child, outer)) {
      return Record(Role::kInputFilter);
    }
    return Filter(filter);
  }
  Next operator()(const ProjectNode& /*project*/) {
    if (mode == Mode::kPartitioned) {
      return Record(Role::kMap);
    }
    if (stage != Stage::kAbove) {
      return Next::kDeclined;
    }
    return Record(mode == Mode::kLift ? Role::kDropped : Role::kMap);
  }
  Next operator()(const WindowNode& /*window*/) { return Next::kDeclined; }
  Next operator()(const ComputeNode& /*compute*/) {
    if (mode == Mode::kPartitioned) {
      return Record(Role::kMap);
    }
    switch (stage) {
      case Stage::kAbove:
        return Record(mode == Mode::kLift ? Role::kDropped : Role::kMap);
      case Stage::kUnderStatic:
      case Stage::kUnderArguments:
        // A FILTER mask reads columns from the eager argument and predicate stage.
        // Replay both stages in input order under the grouped aggregate.
        stage = Stage::kUnderArguments;
        return Record(Role::kArguments);
    }
    return Next::kDeclined;
  }
  // An ORDER BY nothing limits orders rows no semi or anti join reads in order. A scalar block's
  // ORDER BY over one aggregated row is one the binder never leaves.
  Next operator()(const SortNode& /*sort*/) {
    return mode != Mode::kValue && stage == Stage::kAbove ? Record(Role::kDropped)
                                                          : Next::kDeclined;
  }
  // The static aggregate of a scalar subquery (decision 17's "Aggregate (static)" row); an EXISTS
  // over one is SQ8's.
  Next operator()(const AggregateNode& aggregate) {
    if (mode == Mode::kPartitioned) {
      return Record(Role::kStatic);
    }
    if (mode != Mode::kValue || stage != Stage::kAbove) {
      return Next::kDeclined;
    }
    // An enclosing aggregate can supply the only correlation in HAVING.
    // Keep the independent aggregate once and apply the HAVING above its join.
    if (!spine.independent_having && !aggregate.aggregates.empty() &&
        DirectHavingCorrelation(spine.steps, outer) && SafeIndependentHavingInput(node)) {
      spine.independent_having = true;
    }
    stage = Stage::kUnderStatic;
    return Record(Role::kStatic);
  }
  // SQ8 and SQ14 (LIMIT), SQ8 and SQ4b (GROUP BY), SQ16 (grouping sets), SQ15 (set operations),
  // SQ8 and SQ10 (joins on the way, decision 17's join rule), and the leaves and a nested dependent
  // join, which stand below a correlated filter, never above one.
  Next operator()(const LimitNode& /*limit*/) {
    return mode == Mode::kPartitioned ? Record(Role::kLimit) : Next::kDeclined;
  }
  Next operator()(const GroupAggregateNode& /*group*/) {
    return mode == Mode::kPartitioned ? Record(Role::kGroup) : Next::kDeclined;
  }
  Next operator()(const GroupingSetsNode& sets) {
    return mode == Mode::kPartitioned &&
                   std::ranges::none_of(sets.sets, [](const auto& set) { return set.empty(); })
               ? Record(Role::kSets)
               : Next::kDeclined;
  }
  Next operator()(const UnionAllNode& /*union_all*/) { return Next::kDeclined; }
  Next operator()(const SetOperationNode& /*set_operation*/) { return Next::kDeclined; }
  // Decision 17's Join rule, the one piece SQ6 needs: an uncorrelated value's one-row join over the
  // static aggregate, from the slot after the aggregation, moves up with the select list, so that a
  // binding without rows reads the empty value combined with the value. It appends to each row of
  // its left input and pads none, and its right input reads no outer column, so the descent goes on
  // into its left. SQ8b also carries EXISTS through left-preserving joins with an independent
  // right input, and moves HAVING marks above a static aggregate's empty-value join back.
  Next operator()(const JoinNode& join) {
    const JoinKindTraits traits = Traits(join.kind);
    const bool allowed = mode == Mode::kPartitioned
                             ? !traits.pads_left
                             : traits.one_row || (exists_value && traits.appends_mark);
    if (mode == Mode::kLift || stage != Stage::kAbove || !allowed ||
        !FreeVariables(*join.right).empty()) {
      return Next::kDeclined;
    }
    return Record(Role::kJoin);
  }
  Next operator()(const DependentJoinNode& join) {
    if (mode == Mode::kValue && ReadsOnlyEnclosingBindings(join, outer)) {
      if (stage == Stage::kAbove) {
        const auto* aggregate = std::get_if<AggregateNode>(join.left.get());
        if (join.kind == JoinKind::kOneRow && aggregate != nullptr &&
            !aggregate->aggregates.empty()) {
          spine.independent_having = true;
          return Record(Role::kNestedScalar);
        }
        return Next::kDeclined;
      }
      spine.steps.push_back(Step{.node = node, .role = Role::kNestedScalar});
      spine.below = join.left;
      return Next::kFound;
    }
    const auto traits = Traits(join.kind);
    if (!allow_nested_scalar ||
        (!traits.one_row && !traits.single_match && !traits.appends_mark && !traits.filters_left)) {
      return Next::kDeclined;
    }
    const auto ids = OutputIds(*join.left);
    if (!std::ranges::all_of(FreeVariables(*join.right),
                             [&](ColumnId id) { return std::ranges::contains(ids, id); })) {
      return Next::kDeclined;
    }
    return Record(Role::kNestedScalar);
  }
  Next operator()(const ScanNode& /*scan*/) { return Next::kDeclined; }
  Next operator()(const RowCountNode& /*row_count*/) { return Next::kDeclined; }
};

// The spine of `root`, a dependent join's right input, or std::nullopt where a rule declines, the
// node it declined at in `declined`.
std::optional<Spine> Descend(Mode mode, const LogicalNodePtr& root, LogicalNodePtr* declined,
                             const std::set<ColumnId>& outer, PlannerTrace* trace,
                             const LogicalNodePtr& origin, bool exists_value = false,
                             bool allow_nested_scalar = false) {
  Descent descent{.mode = mode,
                  .outer = outer,
                  .exists_value = exists_value,
                  .allow_nested_scalar = allow_nested_scalar,
                  .stage = Descent::Stage::kAbove,
                  .spine = {},
                  .node = root};
  const auto record = [&](TraceOutcome outcome, std::string_view reason) {
    if (trace != nullptr && trace->WantsDecision("descent")) {
      trace->Decision("unnest", "descent", outcome, reason,
                      {{"node_id", trace->NodeId(origin)},
                       {"operator_id", trace->NodeId(descent.node)},
                       {"operator_kind", descent.node->index()},
                       {"mode", std::to_underlying(mode)},
                       {"depth", descent.spine.steps.size()}});
    }
  };
  while (descent.node != nullptr) {
    if (descent.spine.independent_having && descent.stage == Descent::Stage::kUnderStatic) {
      // The child's left is the static aggregate over an independent input.
      record(TraceOutcome::kApplied, "independent_having");
      descent.spine.below = descent.node;
      return std::move(descent.spine);
    }
    if (mode == Mode::kPartitioned && BindingGroup(descent.spine, outer) != nullptr &&
        FreeVariables(*descent.node).empty() && FirstDependentJoin(descent.node) == nullptr) {
      // Preserve the whole independent input, including a derived table's own sort or limit.
      record(TraceOutcome::kApplied, "independent_group_input");
      descent.spine.below = descent.node;
      return std::move(descent.spine);
    }
    if (mode == Mode::kValue && descent.stage == Descent::Stage::kUnderArguments &&
        FreeVariables(*descent.node).empty() && FirstDependentJoin(descent.node) == nullptr &&
        std::ranges::any_of(descent.spine.steps, [&](const Step& step) {
          if (step.role != Role::kArguments) {
            return false;
          }
          const auto& arguments = std::get<ComputeNode>(*step.node);
          return std::ranges::any_of(
              arguments.exprs, [&](const ExprPtr& expr) { return SidesOf(*expr, outer).outer; });
        })) {
      // The argument supplies the correlation when there is no WHERE
      // conjunct. Attach the binding before evaluating it.
      record(TraceOutcome::kApplied, "correlated_arguments");
      descent.spine.below = descent.node;
      return std::move(descent.spine);
    }
    switch (std::visit(descent, *descent.node)) {
      case Descent::Next::kFound:
        record(TraceOutcome::kApplied,
               descent.spine.filter != nullptr ? "correlated_filter" : "nested_scalar");
        return std::move(descent.spine);
      case Descent::Next::kDeclined:
        record(TraceOutcome::kRejected, "operator_barrier");
        *declined = descent.node;
        return std::nullopt;
      case Descent::Next::kInput:
        if (trace != nullptr) {
          const auto role = descent.spine.steps.back().role;
          if (role == Role::kDropped) {
            record(TraceOutcome::kApplied, std::holds_alternative<SortNode>(*descent.node)
                                               ? "discard_order"
                                               : "discard_projection");
          } else {
            record(TraceOutcome::kApplied, role == Role::kMap ? "carry_map" : "carry_operator");
          }
        }
        break;
    }
    if (const auto* join = std::get_if<JoinNode>(descent.node.get())) {
      descent.node = join->left;  // the admitted join's correlated input
      continue;
    }
    if (const auto* join = std::get_if<DependentJoinNode>(descent.node.get())) {
      descent.node = join->left;
      continue;
    }
    const std::vector<LogicalNodePtr> inputs = InputsOf(*descent.node);
    if (inputs.size() != 1) {
      return std::nullopt;
    }
    descent.node = inputs.front();
  }
  return std::nullopt;
}

// ---- the static aggregate's rule: its calls and their empty values (decisions 17 and 19) ----

// Whether the rule answers a static aggregate's call: each has its empty value (decision 19), which
// the LEFT join back gives an outer row with no group (decision 21) -- COUNT's 0 through a
// COALESCE.
bool AnsweredCall(AggKind kind) {
  switch (kind) {
    case AggKind::kSum:
    case AggKind::kAvg:
    case AggKind::kMin:
    case AggKind::kMax:
    case AggKind::kCountStar:
    case AggKind::kCount:
    case AggKind::kCountDistinct:
    // A sum of counts is 0 over no rows, by design (ADR 0032's G2c). Unreachable today, since the
    // unnesting runs before the exchange that makes one, and correct if that ever changes.
    case AggKind::kSumCounts:
    case AggKind::kStddevSamp:
    case AggKind::kStddevPop:
    case AggKind::kVarSamp:
    case AggKind::kVarPop:
      return true;
    // The binder wraps only an uncorrelated subquery in it, so no dependent join holds one; its
    // check of the row count belongs to each binding, which grouping by the correlated keys would
    // lose (ADR 0041's decision 22), and the executor has no grouped state for it.
    case AggKind::kSingleValue:
      return false;
  }
  return false;
}

bool IsNull(const EmptyValue& value) {
  return value.has_value() && std::holds_alternative<std::monostate>(value->value);
}

// The ids the maps above a block's topmost HAVING define -- its select list's own columns -- or
// std::nullopt where the block has no HAVING. A value the dependent join appends that is not among
// them is defined below the HAVING, which decides it all the same.
std::optional<std::set<ColumnId>> IdsAboveHaving(const Spine& spine) {
  if (std::ranges::none_of(spine.steps,
                           [](const Step& step) { return step.role == Role::kHaving; })) {
    return std::nullopt;
  }
  std::set<ColumnId> above;
  for (const Step& step : spine.steps) {
    if (step.role == Role::kHaving) {
      break;
    }
    if (const auto* compute = std::get_if<ComputeNode>(step.node.get())) {
      above.insert(compute->ids.begin(), compute->ids.end());
    } else if (const auto* project = std::get_if<ProjectNode>(step.node.get())) {
      for (std::size_t i = 0; i < project->ids.size() && i < project->columns.size(); ++i) {
        const bool constant = i < project->constants.size() && project->constants[i].has_value();
        if (constant || project->columns[i].id != project->ids[i]) {
          above.insert(project->ids[i]);
        }
      }
    }
  }
  return above;
}

// The empty value of each column the static aggregate and the maps above it define (decision 19):
// each call's, then, bottom-up through the maps, NULL for a strict combination (IsStrict) that
// reads at least one NULL, a Project's column its source's, and not known otherwise. IsStrict alone
// does not make a NULL: a constant is strict and reads no call, and so is the select item of
// `SELECT 1 ... ORDER BY COUNT(*)`, whose aggregation is left with no call at all -- 1 over no
// rows, not NULL (ADR 0023's update of 2026-11-08). A constant item keeps its constant, a NULL one
// excepted, which no select list the binder leaves here holds. A HAVING decides what the maps above
// it give: NULL where it rejects the empty row, their value where it keeps it, and not known
// otherwise.
std::map<ColumnId, EmptyValue> EmptyValues(const AggregateNode& aggregate, const Spine& spine,
                                           const std::vector<ColumnId>& outputs) {
  std::map<ColumnId, EmptyValue> values;
  for (const AggregateCall& call : aggregate.aggregates) {
    values.insert_or_assign(call.id, EmptyValueOf(call));
  }
  const auto value_of = [&values](const std::optional<BoundColumn>& column) -> EmptyValue {
    if (!column.has_value()) {
      return std::nullopt;
    }
    const auto it = values.find(column->id);
    return it == values.end() ? std::nullopt : it->second;
  };
  BranchTruth having = BranchTruth::kAlways;  // the HAVING clauses below, over the empty row
  const auto record = [&values, &having](ColumnId id, LogicalType type, EmptyValue value) {
    switch (having) {
      case BranchTruth::kNever:
        value = Constant{.type = type, .value = std::monostate{}};
        break;
      case BranchTruth::kUnknown:
        value = std::nullopt;
        break;
      case BranchTruth::kAlways:
        break;
    }
    values.insert_or_assign(id, std::move(value));
  };
  for (const Step& step : std::ranges::reverse_view(spine.steps)) {
    if (step.role == Role::kHaving) {
      for (const Predicate& predicate : std::get<FilterNode>(*step.node).predicates) {
        const BranchTruth truth =
            TruthOver(predicate, value_of(predicate.column), value_of(predicate.other));
        if (truth == BranchTruth::kNever) {
          having = BranchTruth::kNever;
        } else if (truth == BranchTruth::kUnknown && having == BranchTruth::kAlways) {
          having = BranchTruth::kUnknown;
        }
      }
      continue;
    }
    if (step.role != Role::kMap) {
      continue;
    }
    if (const auto* compute = std::get_if<ComputeNode>(step.node.get())) {
      for (std::size_t i = 0; i < compute->exprs.size(); ++i) {
        std::vector<ColumnId> reads;
        CollectColumnIds(*compute->exprs[i], reads);
        const bool null =
            IsStrict(*compute->exprs[i]) && std::ranges::any_of(reads, [&](ColumnId id) {
              const auto it = values.find(id);
              return it != values.end() && IsNull(it->second);
            });
        record(
            compute->ids[i], compute->exprs[i]->type,
            null ? EmptyValue(Constant{.type = compute->exprs[i]->type, .value = std::monostate{}})
                 : EmptyValue());
      }
      continue;
    }
    const auto& project = std::get<ProjectNode>(*step.node);
    for (std::size_t i = 0; i < project.columns.size() && i < project.ids.size(); ++i) {
      const std::optional<Constant>* entry =
          i < project.constants.size() ? &project.constants[i] : nullptr;
      if (const auto* constant = entry != nullptr && entry->has_value() ? &**entry : nullptr;
          constant != nullptr) {
        record(project.ids[i], constant->type,
               std::holds_alternative<std::monostate>(constant->value) ? EmptyValue()
                                                                       : EmptyValue(*constant));
        continue;
      }
      const auto it = values.find(project.columns[i].id);
      record(project.ids[i], project.columns[i].type,
             it == values.end() ? EmptyValue() : it->second);
    }
  }
  // The values the join appends from below the topmost HAVING, which it decides as well.
  if (const std::optional<std::set<ColumnId>> above = IdsAboveHaving(spine); above.has_value()) {
    for (const ColumnId id : outputs) {
      const auto it = values.find(id);
      if (above->contains(id) || it == values.end()) {
        continue;
      }
      const LogicalType type = it->second.has_value() ? it->second->type : LogicalType::kBigInt;
      record(id, type, it->second);
    }
  }
  return values;
}

// The static aggregate's rule in value mode: its calls, then the empty values of the columns it and
// the maps over it define. Any select item over the calls is answered: the consumer proof joins
// back INNER only where the comparison rejects the subquery's empty value, and LEFT otherwise,
// which gives an outer row with no group the item over the empty values (decision 21).
arrow::Status CheckStatic(const Correlation& correlation, const Spine& spine,
                          std::map<ColumnId, EmptyValue>& values) {
  const AggregateNode* aggregate = nullptr;
  for (const Step& step : spine.steps) {
    if (step.role == Role::kStatic) {
      aggregate = &std::get<AggregateNode>(*step.node);
    }
  }
  ANTB1_CHECK(aggregate != nullptr);  // the descent finds the filter in value mode only under one
  if (!std::ranges::all_of(aggregate->aggregates,
                           [](const AggregateCall& call) { return AnsweredCall(call.kind); })) {
    return correlation.Refuse("single_value_aggregate", "whose aggregate is a single value");
  }
  values = EmptyValues(*aggregate, spine, OutputIds(*correlation.join.right));
  return arrow::Status::OK();
}

// ---- the correlated filter's rule (decision 17's first row) ----

// Each conjunct of the correlated filter, as its Compute defines it, in filter order; a conjunct
// that is no kIsTrue over a computed column is refused.
arrow::Result<std::vector<const ExprPtr*>> ConjunctsOf(const Correlation& correlation,
                                                       const Spine& spine) {
  std::vector<const ExprPtr*> conjuncts;
  if (spine.filter == nullptr) {
    return conjuncts;
  }
  for (const Predicate& predicate : spine.filter->predicates) {
    const ExprPtr* defined =
        predicate.kind == Predicate::Kind::kIsTrue && predicate.column.has_value()
            ? DefinedBy(*spine.computed, predicate.column->id)
            : nullptr;
    if (defined == nullptr) {
      return correlation.Refuse("unknown_conjunct",
                                "whose correlated conjunct the pass does not recognize");
    }
    conjuncts.push_back(defined);
  }
  return conjuncts;
}

// Lift mode's join (ADR 0023's Path 1; the formalization's Lemma 4.8 then Lemma 3.1): the steps are
// dropped, since the join reads none of their columns, and the conjuncts of the correlated filter
// move into the join, which becomes a semi join (EXISTS) or a plain anti join (NOT EXISTS, which
// has no NULL case, unlike NOT IN). Every outer reference moves with them, so substitution has
// nothing left to replace. Its build side is chosen by the estimates where the kind may build on
// its left.
//
//   DependentJoin SEMI                     Join SEMI  keys o.k = t.k  residual t.x < o.x
//     <outer>                                <outer>
//     Project ...                            Filter t.z = 1
//       Filter <correlated conjuncts>          Scan t
//         Compute <their expressions>
//           Filter t.z = 1
//             Scan t
ExprPtr ColumnValue(const BoundColumn& column) {
  return std::make_shared<const Expr>(
      Expr{.node = ColumnExpr{.id = column.id}, .type = column.type, .name = column.name});
}

ExprPtr IsNullValue(const ExprPtr& value) {
  const BoundColumn operand{.name = value->name, .type = value->type};
  return std::make_shared<const Expr>(Expr{
      .node =
          PredicateExpr{.predicate = Predicate{.kind = Predicate::Kind::kIsNull, .column = operand},
                        .operands = {value}},
      .type = LogicalType::kBoolean,
      .name = "IS NULL"});
}

ExprPtr IsNullValue(const BoundColumn& column) { return IsNullValue(ColumnValue(column)); }

ExprPtr MembershipMatch(const JoinKey& pair, bool nulls_match, ExprPtr item = nullptr) {
  if (item == nullptr) {
    item = ColumnValue(pair.right);
  }
  BoundColumn left = pair.left;
  left.index = 0;
  left.id = kNoColumnId;
  BoundColumn right = pair.right;
  right.index = 1;
  right.id = kNoColumnId;
  ExprPtr equality = std::make_shared<const Expr>(
      Expr{.node = PredicateExpr{.predicate = Predicate{.kind = Predicate::Kind::kCompareColumns,
                                                        .column = left,
                                                        .other = right,
                                                        .op = CompareOp::kEq},
                                 .operands = {ColumnValue(pair.left), item}},
           .type = LogicalType::kBoolean,
           .name = "IN"});
  if (!nulls_match) {
    return equality;
  }
  return std::make_shared<const Expr>(Expr{
      .node = BoolExpr{.op = BoolOp::kOr,
                       .args = {std::move(equality), IsNullValue(pair.left), IsNullValue(item)}},
      .type = LogicalType::kBoolean,
      .name = "NOT IN match"});
}

bool MembershipUsesHashKey(JoinKind kind, std::span<const JoinKey> correlation_keys,
                           std::span<const ExprPtr> residual, const ExprPtr& deferred_item,
                           const LogicalNodePtr& left, const LogicalNodePtr& right) {
  // Keep the existing keyed path. Without a correlation key, hashing the selected item can
  // skip correlation predicates for rows with unequal items. Do that only for safe predicates.
  if (kind != JoinKind::kSemi || deferred_item != nullptr) {
    return false;
  }
  if (!correlation_keys.empty()) {
    return true;
  }
  const auto candidates = Make(JoinNode{.kind = JoinKind::kInner, .left = left, .right = right});
  return std::ranges::all_of(residual, [&](const ExprPtr& expr) {
    return IsDeterministic(expr) && CanEvaluateOnUnmatchedRow(*expr, candidates);
  });
}

void AddMembership(const Correlation& correlation, JoinNode& rewritten,
                   const ExprPtr& deferred_item) {
  const auto& join = correlation.join;
  if (!join.membership.has_value()) {
    return;
  }
  if (MembershipUsesHashKey(join.kind, rewritten.keys, rewritten.residual, deferred_item,
                            rewritten.left, rewritten.right)) {
    correlation.Record("membership_key", TraceOutcome::kApplied,
                       rewritten.keys.empty() ? "safe_residuals" : "correlation_key");
    rewritten.keys.push_back(*join.membership);
  } else {
    const auto* reason = join.kind == JoinKind::kSemi ? "unsafe_residual" : "null_semantics";
    correlation.Record("membership_key", TraceOutcome::kRejected,
                       deferred_item != nullptr ? "deferred_item" : reason);
    rewritten.residual.push_back(
        MembershipMatch(*join.membership, join.kind == JoinKind::kAnti, deferred_item));
  }
}

// A second consumer needs its own column definitions. Only output ids can cross the cloned
// input's boundary; matching them by output position also handles Projects that rename columns.
struct ClonedInput {
  LogicalNodePtr node;
  std::map<ColumnId, ColumnId> ids;

  BoundColumn Rename(BoundColumn column) const {
    column.id = ids.at(column.id);
    return column;
  }
};

ClonedInput CloneInput(const LogicalNodePtr& input, ColumnId& last_id) {
  ClonedInput out{.node = CloneWithFreshIds(input, last_id), .ids = {}};
  const std::vector<ColumnId> before = OutputIds(*input);
  const std::vector<ColumnId> after = OutputIds(*out.node);
  for (std::size_t i = 0; i < before.size(); ++i) {
    out.ids.emplace(before[i], after.at(i));
  }
  return out;
}

// A rule's rewrite: the node that stands where the dependent join stood, and the right input of the
// join it makes, which Lemma 3.1's check reads. Lift mode's node is that join; value mode's may be
// the maps over a LEFT join back.
struct Rewritten {
  LogicalNodePtr node;
  LogicalNodePtr right;
  // Only this join's deferred membership comparison runs after its correlation matched.
  ExprPtr deferred_match = nullptr;
  // Decide whether to split this membership after the nested joins have been rewritten.
  std::optional<JoinKey> pending_lookups = std::nullopt;
  LogicalNodePtr pending_outer_safety = nullptr;
  bool pending_keyless_set_safety = false;
  bool pending_nested_scalar_safety = false;
  std::vector<ColumnId> exact_nested_values;
};

LogicalNodePtr FinishMembershipMark(JoinNode join, ColumnId null_mark, ColumnId& last_id) {
  const ColumnId output = join.mark;
  const ColumnId match{std::to_underlying(last_id) + 1};
  last_id = match;
  join.kind = JoinKind::kMark;
  join.mark = match;
  const auto flag = [](ColumnId id, std::string name) {
    return ColumnValue(
        BoundColumn{.id = id, .name = std::move(name), .type = LogicalType::kBoolean});
  };
  const auto found = flag(match, "membership_match");
  const auto unknown = std::make_shared<const Expr>(Expr{
      .node = ConstantExpr{.value = {.type = LogicalType::kBoolean, .value = std::monostate{}}},
      .type = LogicalType::kBoolean,
      .name = "NULL"});
  const auto value = std::make_shared<const Expr>(
      Expr{.node = CaseExpr{.whens = {found, flag(null_mark, "membership_unknown")},
                            .thens = {found, unknown},
                            .otherwise = found},
           .type = LogicalType::kBoolean,
           .name = "membership"});
  const SourceSpan span = join.span;
  return Make(
      ComputeNode{.input = Make(std::move(join)), .exprs = {value}, .ids = {output}, .span = span});
}

ExprPtr CorrelationGate(std::span<const ExprPtr> predicates) {
  ANTB1_CHECK(!predicates.empty());
  if (predicates.size() == 1) {
    return predicates.front();
  }
  return std::make_shared<const Expr>(
      Expr{.node = BoolExpr{.op = BoolOp::kAnd, .args = {predicates.begin(), predicates.end()}},
           .type = LogicalType::kBoolean,
           .name = "correlation"});
}

// A disabled outer binding sees an empty set even when its probe is NULL.
LogicalNodePtr GateMembershipMark(LogicalNodePtr input, ExprPtr match, ColumnId output,
                                  ExprPtr gate, SourceSpan span) {
  const auto empty = IsNullValue(std::make_shared<const Expr>(
      Expr{.node = ConstantExpr{.value = {.type = LogicalType::kInteger, .value = Int128{1}}},
           .type = LogicalType::kInteger,
           .name = "1"}));
  const auto value = std::make_shared<const Expr>(Expr{
      .node = CaseExpr{.whens = {std::move(gate)}, .thens = {std::move(match)}, .otherwise = empty},
      .type = LogicalType::kBoolean,
      .name = "membership"});
  return Make(
      ComputeNode{.input = std::move(input), .exprs = {value}, .ids = {output}, .span = span});
}

// Follow maps and operators that preserve the proof. Joins and grouping sets can pad
// a required column with NULL, so stop at them.
bool MembershipValueIsNonNull(const LogicalNodePtr& node, ColumnId id) {
  if (const auto* scan = std::get_if<ScanNode>(node.get())) {
    const auto at = std::ranges::find(scan->ids, id);
    if (at == scan->ids.end()) {
      return false;
    }
    const int field = scan->fields.at(Narrow<std::size_t>(at - scan->ids.begin()));
    for (int64_t part = 0; part < scan->table->num_parts(); ++part) {
      const auto stats = scan->table->part_stats(part, field);
      if (!stats.has_value() || stats->null_count != 0) {
        return false;
      }
    }
    return true;
  }
  if (const auto* project = std::get_if<ProjectNode>(node.get())) {
    const auto at = std::ranges::find(project->ids, id);
    if (at == project->ids.end()) {
      return false;
    }
    const auto index = Narrow<std::size_t>(at - project->ids.begin());
    if (!project->constants.empty()) {
      if (const auto& constant = project->constants.at(index); constant.has_value()) {
        return !std::holds_alternative<std::monostate>(constant->value);
      }
    }
    return MembershipValueIsNonNull(project->input, project->columns[index].id);
  }
  if (const auto* compute = std::get_if<ComputeNode>(node.get())) {
    if (const ExprPtr* expr = DefinedBy(*compute, id)) {
      const Expr* value = BeforeExactWidening(expr->get());
      if (const auto* constant = std::get_if<ConstantExpr>(&value->node)) {
        return !std::holds_alternative<std::monostate>(constant->value.value);
      }
      const auto* column = std::get_if<ColumnExpr>(&value->node);
      return column != nullptr && MembershipValueIsNonNull(compute->input, column->id);
    }
    return MembershipValueIsNonNull(compute->input, id);
  }
  if (const auto* filter = std::get_if<FilterNode>(node.get())) {
    return std::ranges::any_of(filter->predicates,
                               [id](const Predicate& predicate) {
                                 return predicate.kind == Predicate::Kind::kIsNotNull &&
                                        predicate.column.has_value() && predicate.column->id == id;
                               }) ||
           MembershipValueIsNonNull(filter->input, id);
  }
  if (const auto* group = std::get_if<GroupAggregateNode>(node.get())) {
    const auto key = std::ranges::find(group->key_ids, id);
    if (key != group->key_ids.end()) {
      const auto index = Narrow<std::size_t>(key - group->key_ids.begin());
      return MembershipValueIsNonNull(group->input, group->keys.at(index).id);
    }
    const auto call = std::ranges::find(group->aggregates, id, &AggregateCall::id);
    if (call == group->aggregates.end()) {
      return false;
    }
    if (call->kind == AggKind::kCountStar || call->kind == AggKind::kCount ||
        call->kind == AggKind::kCountDistinct) {
      return true;
    }
    // Each ordinary group with a key has at least one input row.
    return !group->keys.empty() && (call->kind == AggKind::kMin || call->kind == AggKind::kMax) &&
           call->arg.has_value() && MembershipValueIsNonNull(group->input, call->arg->id);
  }
  if (std::holds_alternative<SortNode>(*node) || std::holds_alternative<LimitNode>(*node)) {
    return MembershipValueIsNonNull(InputsOf(*node).front(), id);
  }
  return false;
}

bool DeferredMembershipItemIsNonNull(const Expr& expr, const LogicalNodePtr& left,
                                     const LogicalNodePtr& right) {
  const Expr& value = *BeforeExactWidening(&expr);
  if (const auto* column = std::get_if<ColumnExpr>(&value.node)) {
    return (right != nullptr && MembershipValueIsNonNull(right, column->id)) ||
           (left != nullptr && MembershipValueIsNonNull(left, column->id));
  }
  if (const auto* constant = std::get_if<ConstantExpr>(&value.node)) {
    return !std::holds_alternative<std::monostate>(constant->value.value);
  }
  const auto* arms = std::get_if<CaseExpr>(&value.node);
  if (arms == nullptr ||
      !std::ranges::all_of(arms->whens, [](const ExprPtr& when) { return when == nullptr; })) {
    return false;
  }
  // COALESCE tests each value for NULL before accepting it.
  const auto non_null = [&](const ExprPtr& arm) {
    return arm != nullptr && DeferredMembershipItemIsNonNull(*arm, left, right);
  };
  return std::ranges::any_of(arms->thens, non_null) || non_null(arms->otherwise);
}

// Once the safety proof covers the whole item, a required first COALESCE value
// makes every later arm redundant.
ExprPtr SimplifyMembershipItem(const ExprPtr& item, const LogicalNodePtr& left,
                               const LogicalNodePtr& right) {
  const auto* arms = std::get_if<CaseExpr>(&item->node);
  if (arms == nullptr || arms->whens.empty() || arms->whens.front() != nullptr) {
    return item;
  }
  const ExprPtr& value = arms->thens.front();
  if (value != nullptr && value->type == item->type &&
      DeferredMembershipItemIsNonNull(*value, left, right)) {
    return value;
  }
  return item;
}

// An ordinary equality skips a probe with a NULL key before enumerating candidates.
void MatchOnlyNullProbes(JoinNode& join, const BoundColumn& probe, ColumnId& last_id) {
  const auto one = std::make_shared<const Expr>(
      Expr{.node = ConstantExpr{.value = {.type = LogicalType::kInteger, .value = Int128{1}}},
           .type = LogicalType::kInteger,
           .name = "1"});
  const auto gate = std::make_shared<const Expr>(
      Expr{.node = CaseExpr{.whens = {IsNullValue(probe)}, .thens = {one}},
           .type = LogicalType::kInteger,
           .name = "NULL probe key"});
  const BoundColumn left{
      .id = ColumnId{std::to_underlying(last_id) + 1}, .name = gate->name, .type = gate->type};
  const BoundColumn right{
      .id = ColumnId{std::to_underlying(left.id) + 1}, .name = one->name, .type = one->type};
  last_id = right.id;
  join.left =
      Make(ComputeNode{.input = join.left, .exprs = {gate}, .ids = {left.id}, .span = join.span});
  join.right =
      Make(ComputeNode{.input = join.right, .exprs = {one}, .ids = {right.id}, .span = join.span});
  join.keys.push_back({.left = left, .right = right});
}

LogicalNodePtr KeepNullMembershipItems(LogicalNodePtr input, const BoundColumn& item,
                                       SourceSpan span) {
  return Make(FilterNode{.input = std::move(input),
                         .predicates = {{.kind = Predicate::Kind::kIsNull, .column = item}},
                         .span = span});
}

// For a non-NULL probe, a two-column COALESCE contributes UNKNOWN only when both
// columns are NULL. Apply those restrictions before visiting candidate pairs.
bool RestrictCoalesceNullPairs(JoinNode& join, const ExprPtr& item, const ClonedInput& build,
                               ColumnId& last_id, PlannerTrace* trace) {
  const auto* arms =
      item == nullptr ? nullptr : std::get_if<CaseExpr>(&BeforeExactWidening(item.get())->node);
  if (arms == nullptr || arms->whens.size() != 1 || arms->thens.size() != 1 ||
      arms->whens.front() != nullptr || arms->thens.front() == nullptr ||
      arms->otherwise == nullptr) {
    return false;
  }
  const Expr* outer = BeforeExactWidening(arms->thens.front().get());
  const Expr* inner = BeforeExactWidening(arms->otherwise.get());
  if (const auto id = WidenedColumn(*outer); id.has_value() && build.ids.contains(*id)) {
    std::swap(outer, inner);
  }
  const auto outer_id = WidenedColumn(*outer);
  const auto inner_id = WidenedColumn(*inner);
  if (!outer_id.has_value() || !inner_id.has_value() || build.ids.contains(*outer_id) ||
      !build.ids.contains(*inner_id)) {
    return false;
  }
  if (join.keys.empty()) {
    // A constant hash key adds build state. Keep the keyless lookup when the
    // build is larger than the probe or the planner cannot compare their sizes.
    const auto probe_rows = EstimateRows(*join.left, trace);
    const auto build_rows = EstimateRows(*join.right, trace);
    if (!probe_rows.has_value() || !build_rows.has_value() || *build_rows > *probe_rows) {
      return false;
    }
  }
  join.right = KeepNullMembershipItems(
      join.right,
      BoundColumn{.id = build.ids.at(*inner_id), .name = inner->name, .type = inner->type},
      join.span);
  MatchOnlyNullProbes(join, BoundColumn{.id = *outer_id, .name = outer->name, .type = outer->type},
                      last_id);
  return true;
}

// A residual needs the actual probe row to decide which candidates belong to its binding.
// Hash a materialized item for the match lookup. Both lookups apply the correlation before
// evaluating a deferred item, using the build's own column IDs.
LogicalNodePtr CandidateMembershipMarks(JoinNode join, const JoinKey& membership,
                                        bool probe_non_null, bool item_non_null, ColumnId& last_id,
                                        PlannerTrace* trace,
                                        const ExprPtr& deferred_item = nullptr) {
  const bool needs_null_mark = !probe_non_null || !item_non_null;
  join.kind = JoinKind::kMark;
  JoinNode unknown = needs_null_mark ? join : JoinNode{};
  if (deferred_item == nullptr) {
    join.keys.push_back(membership);
  } else {
    join.residual.push_back(MembershipMatch(membership, /*nulls_match=*/false, deferred_item));
  }
  if (!needs_null_mark) {
    return Make(std::move(join));
  }
  const ClonedInput input = CloneInput(unknown.right, last_id);
  unknown.right = input.node;
  for (JoinKey& key : unknown.keys) {
    key.right = input.Rename(key.right);
  }
  const auto rename = [&input](ColumnExpr column) {
    if (const auto found = input.ids.find(column.id); found != input.ids.end()) {
      column.id = found->second;
    }
    return column;
  };
  for (ExprPtr& expr : unknown.residual) {
    expr = MapColumns(expr, rename);
  }
  if (probe_non_null && deferred_item == nullptr) {
    unknown.right =
        KeepNullMembershipItems(unknown.right, input.Rename(membership.right), join.span);
  } else if (item_non_null) {
    MatchOnlyNullProbes(unknown, membership.left, last_id);
  } else if (!probe_non_null ||
             !RestrictCoalesceNullPairs(unknown, deferred_item, input, last_id, trace)) {
    const auto item = deferred_item == nullptr ? ColumnValue(input.Rename(membership.right))
                                               : MapColumns(deferred_item, rename);
    auto null_item = IsNullValue(item);
    unknown.residual.push_back(
        probe_non_null ? std::move(null_item)
                       : std::make_shared<const Expr>(Expr{
                             .node = BoolExpr{.op = BoolOp::kOr,
                                              .args = {IsNullValue(membership.left), null_item}},
                             .type = LogicalType::kBoolean,
                             .name = "NULL membership"}));
  }
  const ColumnId null_mark{std::to_underlying(last_id) + 1};
  last_id = null_mark;
  unknown.mark = null_mark;
  join.left = Make(std::move(unknown));
  return FinishMembershipMark(std::move(join), null_mark, last_id);
}

// The inner expression in a projection-only COALESCE forms an independent membership
// set. If it comes first, a NULL inner row contributes the fallback once per probe.
// If the outer value comes first, any build row supplies that value when it is non-NULL.
LogicalNodePtr ProjectionOnlyCoalesceMark(const JoinNode& mark, const JoinKey& membership,
                                          const Expr& item, const std::set<ColumnId>& outer,
                                          ColumnId& last_id) {
  const auto* arms = std::get_if<CaseExpr>(&BeforeExactWidening(&item)->node);
  if (arms == nullptr || arms->whens.size() != 1 || arms->whens.front() != nullptr ||
      arms->thens.front() == nullptr || arms->otherwise == nullptr) {
    return nullptr;
  }
  const bool outer_first = SidesOf(*arms->thens.front(), outer).outer_only();
  const ExprPtr& inner_arm = outer_first ? arms->otherwise : arms->thens.front();
  const ExprPtr& outer_arm = outer_first ? arms->thens.front() : arms->otherwise;
  const LogicalType type = membership.right.type;
  if (SidesOf(*inner_arm, outer).outer || !SidesOf(*outer_arm, outer).outer_only() ||
      !IsExactWidening(inner_arm->type, type) || !IsExactWidening(outer_arm->type, type)) {
    return nullptr;
  }
  const auto inner_value = WidenTo(inner_arm, type);
  const auto outer_value = WidenTo(outer_arm, type);
  BoundColumn column{.name = inner_value->name, .type = inner_value->type};
  LogicalNodePtr input = mark.right;
  if (const auto* inner = std::get_if<ColumnExpr>(&inner_value->node)) {
    column.id = inner->id;
  } else {
    last_id = ColumnId{std::to_underlying(last_id) + 1};
    column.id = last_id;
    input = Make(ComputeNode{
        .input = mark.right, .exprs = {inner_value}, .ids = {column.id}, .span = mark.span});
  }
  const auto flag = [&](std::string name) {
    last_id = ColumnId{std::to_underlying(last_id) + 1};
    return BoundColumn{.id = last_id, .name = std::move(name), .type = LogicalType::kBoolean};
  };
  const auto build = CloneInput(input, last_id);
  const auto present = flag("membership_present");
  const auto fallback = flag("membership_fallback");
  const auto found = flag("membership_match");
  const auto witness = Make(LimitNode{
      .input = outer_first ? build.node
                           : KeepNullMembershipItems(build.node, build.Rename(column), mark.span),
      .limit = 1,
      .span = mark.span});
  const auto presence = Make(JoinNode{.kind = JoinKind::kMark,
                                      .left = mark.left,
                                      .right = witness,
                                      .mark = present.id,
                                      .estimate = mark.estimate,
                                      .span = mark.span});
  JoinNode lookup = mark;
  lookup.right = input;
  lookup.left = GateMembershipMark(presence, MembershipMatch(membership, false, outer_value),
                                   fallback.id, ColumnValue(present), mark.span);
  if (!outer_first) {
    lookup.right =
        Make(FilterNode{.input = input,
                        .predicates = {{.kind = Predicate::Kind::kIsNotNull, .column = column}},
                        .span = mark.span});
  }
  lookup.keys.push_back({.left = membership.left, .right = column});
  lookup.mark = found.id;
  Expr value{
      .node = BoolExpr{.op = BoolOp::kOr, .args = {ColumnValue(found), ColumnValue(fallback)}},
      .type = LogicalType::kBoolean,
      .name = "membership"};
  if (outer_first) {
    value.node = CaseExpr{.whens = {IsNullValue(outer_value)},
                          .thens = {ColumnValue(found)},
                          .otherwise = ColumnValue(fallback)};
  }
  return Make(ComputeNode{.input = Make(std::move(lookup)),
                          .exprs = {std::make_shared<const Expr>(std::move(value))},
                          .ids = {mark.mark},
                          .span = mark.span});
}

// Grouping a broad key domain adds count state without substantially shrinking the lookup.
bool GroupedLookupReducesBuild(const JoinNode& join, const Correlation& correlation) {
  std::vector<ColumnId> keys;
  keys.reserve(join.keys.size());
  for (const JoinKey& key : join.keys) {
    keys.push_back(key.right.id);
  }
  const LogicalNode* source = join.right.get();
  // DistinctValues looks up the scan IDs. Map aliases and exact casts before asking it.
  while (true) {
    if (const auto* compute = std::get_if<ComputeNode>(source)) {
      for (ColumnId& key : keys) {
        if (const ExprPtr* expr = DefinedBy(*compute, key)) {
          key = WidenedColumn(**expr).value_or(key);
        }
      }
      source = compute->input.get();
    } else if (const auto* project = std::get_if<ProjectNode>(source)) {
      for (ColumnId& key : keys) {
        const auto at = std::ranges::find(project->ids, key);
        if (at != project->ids.end()) {
          const auto index = Narrow<std::size_t>(at - project->ids.begin());
          if (project->constants.empty() || !project->constants.at(index).has_value()) {
            key = project->columns.at(index).id;
          }
        }
      }
      source = project->input.get();
    } else if (const auto* filter = std::get_if<FilterNode>(source)) {
      source = filter->input.get();
    } else if (const auto* sort = std::get_if<SortNode>(source)) {
      source = sort->input.get();
    } else {
      break;
    }
  }
  const auto groups = DistinctValues(*source, keys, correlation.trace);
  const auto rows = EstimateRows(*join.right, correlation.trace);
  const bool reduces = !groups.has_value() || !rows.has_value() || Int128{*groups} * 2 < *rows;
  if (correlation.trace != nullptr && correlation.trace->WantsDecision("mark_reduction")) {
    const auto* reason = reduces ? "fewer_groups" : "broad_domain";
    correlation.trace->Decision("unnest", "mark_reduction",
                                reduces ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                                !groups || !rows ? "unknown_estimate" : reason,
                                {{"node_id", correlation.trace->NodeId(correlation.origin)},
                                 {"groups", groups.value_or(-1)},
                                 {"rows", rows.value_or(-1)},
                                 {"min_ratio", 2}});
  }
  return reduces;
}

// Keyed NOT IN and membership marks use the membership key and per-binding row/NULL counts.
// The grouped lookup visits at most one pair per outer row. Empty tuples have no group, so
// they are FALSE even for a NULL probe. A mark needs both results because a match wins over NULL.
LogicalNodePtr MembershipLookups(JoinNode join, const JoinKey& membership, ColumnId& last_id) {
  const auto fresh = [&last_id] {
    last_id = ColumnId{std::to_underlying(last_id) + 1};
    return last_id;
  };
  const ClonedInput counted = CloneInput(join.right, last_id);
  const BoundColumn rows{.id = fresh(), .name = "membership_rows", .type = LogicalType::kBigInt};
  const BoundColumn values{
      .id = fresh(), .name = "membership_values", .type = LogicalType::kBigInt};
  GroupAggregateNode groups{.input = counted.node,
                            .keys = {},
                            .key_ids = {},
                            .aggregates = {AggregateCall{.kind = AggKind::kCountStar,
                                                         .type = rows.type,
                                                         .id = rows.id,
                                                         .span = join.span},
                                           AggregateCall{.kind = AggKind::kCount,
                                                         .arg = counted.Rename(membership.right),
                                                         .type = values.type,
                                                         .id = values.id,
                                                         .span = join.span}},
                            .span = join.span};
  std::map<ColumnId, BoundColumn> grouped;
  std::vector<JoinKey> keys = join.keys;
  for (JoinKey& key : keys) {
    auto [found, inserted] = grouped.try_emplace(key.right.id, key.right);
    if (inserted) {
      groups.keys.push_back(counted.Rename(key.right));
      groups.key_ids.push_back(fresh());
      found->second.id = groups.key_ids.back();
    }
    key.right = found->second;
  }
  const ExprPtr has_null = std::make_shared<const Expr>(Expr{
      .node = PredicateExpr{.predicate =
                                Predicate{.kind = Predicate::Kind::kCompareColumns,
                                          .column = BoundColumn{.index = 0, .type = rows.type},
                                          .other = BoundColumn{.index = 1, .type = values.type},
                                          .op = CompareOp::kGt},
                            .operands = {ColumnValue(rows), ColumnValue(values)}},
      .type = LogicalType::kBoolean,
      .name = "membership_has_null"});
  const bool marked = join.kind == JoinKind::kNullAwareMark;
  const ColumnId null_mark = marked ? fresh() : kNoColumnId;
  join.left = Make(JoinNode{
      .kind = marked ? JoinKind::kMark : JoinKind::kAnti,
      .left = join.left,
      .right = Make(std::move(groups)),
      .keys = std::move(keys),
      .residual = {std::make_shared<const Expr>(Expr{
          .node = BoolExpr{.op = BoolOp::kOr, .args = {IsNullValue(membership.left), has_null}},
          .type = LogicalType::kBoolean,
          .name = "NULL membership"})},
      .mark = null_mark,
      .build = BuildSide::kRight,
      .estimate = join.estimate,
      .span = join.span});
  join.keys.push_back(membership);
  // Preserve duplicates on the outer side without enumerating them as build-side candidates.
  join.build = BuildSide::kRight;
  if (!marked) {
    return Make(std::move(join));
  }
  return FinishMembershipMark(std::move(join), null_mark, last_id);
}

// Each hash-based NOT IN reads its set twice. Keep the candidate-pair plan around a nested
// NOT IN so a chain of them does not double the size of the plan at every level.
bool ContainsDependentNotIn(const LogicalNodePtr& node) {
  if (const auto* join = std::get_if<DependentJoinNode>(node.get());
      join != nullptr && join->membership.has_value() && join->kind == JoinKind::kAnti) {
    return true;
  }
  return std::ranges::any_of(InputsOf(*node), ContainsDependentNotIn);
}

// Approximate the correlation-key domain on the set rows that survive a nested EXISTS.
// Stop at a filter: the scan count can substantially overstate the rows it passes.
struct MembershipDomain {
  std::optional<int64_t> values;
  std::optional<Int128> min;
  std::optional<Int128> max;
};

MembershipDomain MembershipKeyDomain(const LogicalNodePtr& input, ColumnId id, int64_t rows,
                                     PlannerTrace* trace, bool count_shifted_remainders = false) {
  if (const auto* scan = std::get_if<ScanNode>(input.get())) {
    const auto at = std::ranges::find(scan->ids, id);
    if (at == scan->ids.end()) {
      return {};
    }
    const int field = scan->fields.at(Narrow<std::size_t>(at - scan->ids.begin()));
    const ColumnRange range = ColumnRangeOf(*scan->table, field, trace);
    return {.values = ColumnDomain(*scan->table, field, range, trace),
            .min = range.min,
            .max = range.max};
  }
  if (const auto* project = std::get_if<ProjectNode>(input.get())) {
    const auto at = std::ranges::find(project->ids, id);
    return at == project->ids.end()
               ? MembershipDomain{}
               : MembershipKeyDomain(
                     project->input,
                     project->columns.at(Narrow<std::size_t>(at - project->ids.begin())).id, rows,
                     trace, count_shifted_remainders);
  }
  if (const auto* compute = std::get_if<ComputeNode>(input.get())) {
    if (const auto* definition = DefinedBy(*compute, id)) {
      if (const auto column = WidenedColumn(**definition)) {
        return MembershipKeyDomain(compute->input, *column, rows, trace, count_shifted_remainders);
      }
      const Expr& expr =
          count_shifted_remainders ? *BeforeExactWidening(definition->get()) : **definition;
      const auto* op = std::get_if<ArithExpr>(&expr.node);
      bool shifted = false;
      if (count_shifted_remainders && IsInteger(expr.type) && op != nullptr &&
          (op->op == ArithOp::kAdd || op->op == ArithOp::kSubtract) &&
          std::holds_alternative<ConstantExpr>(op->right->node)) {
        op = std::get_if<ArithExpr>(&BeforeExactWidening(op->left.get())->node);
        shifted = true;
      }
      if (op != nullptr && op->op == ArithOp::kModulo) {
        const auto* literal = std::get_if<ConstantExpr>(&op->right->node);
        const auto* divisor =
            literal == nullptr ? nullptr : std::get_if<Int128>(&literal->value.value);
        if (divisor != nullptr && *divisor > 0 && *divisor < rows) {
          // A signed remainder can be negative as well as positive.
          const auto values = static_cast<int64_t>(std::min<Int128>(rows, (2 * *divisor) - 1));
          if (shifted) {
            return {.values = values};
          }
          return {.values = values, .min = 1 - *divisor, .max = *divisor - 1};
        }
      }
      return {};
    }
    return MembershipKeyDomain(compute->input, id, rows, trace, count_shifted_remainders);
  }
  if (const auto* join = std::get_if<JoinNode>(input.get());
      join != nullptr && Traits(join->kind).filters_left) {
    return MembershipKeyDomain(join->left, id, rows, trace, count_shifted_remainders);
  }
  return {};
}

// Pair and replication estimates can exceed the signed 64-bit trace field.
// Keep the full estimate for the actual comparison and saturate only the reported count.
int64_t TraceCount(Int128 count) {
  return static_cast<int64_t>(std::min<Int128>(count, std::numeric_limits<int64_t>::max()));
}

constexpr int64_t kNestedLookupPairsPerRow = 32;

// Count probes only across row-preserving maps. A filter, LIMIT or another join could leave a
// single probe; avoid building the nested set a second time on a speculative row count.
bool WorthNestedLookups(const JoinNode& join, std::span<const Ancestor> above, PlannerTrace* trace,
                        const LogicalNodePtr& origin) {
  const auto reject = [&](std::string_view reason, int64_t probes = -1, int64_t rows = -1) {
    if (trace != nullptr && trace->WantsDecision("membership")) {
      trace->Decision("unnest", "membership", TraceOutcome::kRejected, reason,
                      {{"node_id", trace->NodeId(origin)},
                       {"probes", probes},
                       {"build_rows", rows},
                       {"pairs_per_row", kNestedLookupPairsPerRow}});
    }
    return false;
  };
  auto probe = join.left;
  while (std::holds_alternative<ProjectNode>(*probe) ||
         std::holds_alternative<ComputeNode>(*probe)) {
    probe = InputsOf(*probe).front();
  }
  if (!std::holds_alternative<ScanNode>(*probe)) {
    return reject("unbounded_probe_reduction");
  }
  if (std::ranges::any_of(above, [](const Ancestor& step) {
        return std::holds_alternative<LimitNode>(*step.node);
      })) {
    return reject("limiting_ancestor");
  }
  const int64_t probes = EstimateRows(*probe, trace).value_or(-1);
  const int64_t rows = EstimateRows(*join.right, trace).value_or(-1);
  // Two hash builds and a grouped count cost more than a few candidate tests per row.
  if (std::min(rows, probes) <= kNestedLookupPairsPerRow) {
    return reject(probes < 0 || rows < 0 ? "missing_estimate" : "small_nested_input", probes, rows);
  }
  Int128 pairs = Int128{rows} * probes;
  for (const JoinKey& key : join.keys) {
    const auto outer = MembershipKeyDomain(join.left, key.left.id, probes, trace);
    const auto inner = MembershipKeyDomain(join.right, key.right.id, rows, trace);
    if (!outer.values || !inner.values || (outer.min && inner.max && *outer.min > *inner.max) ||
        (inner.min && outer.max && *inner.min > *outer.max)) {
      return reject(!outer.values || !inner.values ? "missing_domain" : "disjoint_domains", probes,
                    rows);
    }
    pairs /= std::max({int64_t{1}, *outer.values, *inner.values});
  }
  const Int128 threshold = kNestedLookupPairsPerRow * (Int128{rows} + probes);
  if (trace != nullptr && trace->WantsDecision("nested_cost")) {
    trace->Decision("unnest", "nested_cost",
                    pairs >= threshold ? TraceOutcome::kApplied : TraceOutcome::kRejected,
                    pairs >= threshold ? "repeat_probes" : "few_candidate_pairs",
                    {{"node_id", trace->NodeId(origin)},
                     {"probes", probes},
                     {"build_rows", rows},
                     {"pairs", TraceCount(pairs)},
                     {"threshold", TraceCount(threshold)}});
  }
  return pairs >= threshold;
}

Rewritten MembershipNode(const Correlation& correlation, JoinNode join,
                         const ExprPtr& deferred_item = nullptr) {
  Rewritten out{.node = nullptr, .right = join.right};
  const auto& membership = correlation.join.membership;
  if (membership && join.kind == JoinKind::kAnti && deferred_item == nullptr &&
      !join.keys.empty() && join.residual.empty()) {
    if (FirstDependentJoin(join.right) != nullptr) {
      if (!ContainsDependentNotIn(join.right)) {
        correlation.Record("membership", TraceOutcome::kSkipped, "pending_lookups");
        out.pending_lookups = membership;
      } else {
        correlation.Record("membership", TraceOutcome::kRejected, "dependent_not_in");
      }
    } else if (!UnsafeToClone(join.right) && FreeVariables(*join.right).empty()) {
      correlation.Record("membership", TraceOutcome::kApplied, "keyed_lookups");
      out.node = MembershipLookups(std::move(join), *membership, correlation.last_id);
      return out;
    } else {
      correlation.Record("membership", TraceOutcome::kRejected, "unreplayable_build");
    }
  }
  AddMembership(correlation, join, deferred_item);
  if (deferred_item != nullptr) {
    out.deferred_match = join.residual.back();
  }
  out.node = Make(std::move(join));
  return out;
}

// Visit each child, including CASE's optional condition and result arms.
template <class E, class F>
void VisitValueChildren(E& expr, const F& visit) {
  std::visit(
      [&visit](auto& node) {
        using Node = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<Node, ArithExpr>) {
          visit(node.left);
          visit(node.right);
        } else if constexpr (std::is_same_v<Node, NegateExpr> || std::is_same_v<Node, CastExpr>) {
          visit(node.operand);
        } else if constexpr (std::is_same_v<Node, FunctionExpr> || std::is_same_v<Node, BoolExpr>) {
          std::ranges::for_each(node.args, visit);
        } else if constexpr (std::is_same_v<Node, PredicateExpr>) {
          std::ranges::for_each(node.operands, visit);
        } else if constexpr (std::is_same_v<Node, CaseExpr>) {
          std::ranges::for_each(node.whens, visit);
          std::ranges::for_each(node.thens, visit);
          visit(node.otherwise);
        } else {
          static_assert(std::is_same_v<Node, ColumnExpr> || std::is_same_v<Node, ConstantExpr>);
        }
      },
      expr.node);
}

bool ReadsOuterDouble(const Expr& expr, const std::set<ColumnId>& outer) {
  if (const auto* column = std::get_if<ColumnExpr>(&expr.node)) {
    return expr.type == LogicalType::kDouble && outer.contains(column->id);
  }
  bool reads = false;
  VisitValueChildren(expr, [&](const ExprPtr& child) {
    reads = reads || (child && ReadsOuterDouble(*child, outer));
  });
  return reads;
}

// A binding can group positive and negative zero together. A quotient can distinguish those
// bindings when its divisor reads the outer row, even though ordinary comparisons cannot.
bool ObservesBindingZeroSign(const Expr& expr, const std::set<ColumnId>& outer) {
  if (const auto* op = std::get_if<ArithExpr>(&expr.node);
      op != nullptr && op->op == ArithOp::kDivide && op->right->type == LogicalType::kDouble &&
      ReadsOuterDouble(*op->right, outer)) {
    return true;
  }
  bool observes = false;
  VisitValueChildren(expr, [&](const ExprPtr& child) {
    observes = observes || (child && ObservesBindingZeroSign(*child, outer));
  });
  return observes;
}

ExprPtr InlineValues(const ExprPtr& expr, const std::map<ColumnId, ExprPtr>& values) {
  if (expr == nullptr) {
    return nullptr;
  }
  if (const auto* column = std::get_if<ColumnExpr>(&expr->node)) {
    const auto found = values.find(column->id);
    return found == values.end() ? expr : found->second;
  }
  Expr out = *expr;
  VisitValueChildren(out, [&](ExprPtr& child) { child = InlineValues(child, values); });
  return std::make_shared<const Expr>(std::move(out));
}

struct MembershipInput {
  LogicalNodePtr right;
  ExprPtr deferred_item;
  bool mixed;
  bool pending_set_safety = false;
};

// This is deliberately a proof of harmless evaluation, not IsStrict: a strict cast can still
// fail. Arithmetic and functions need the actual binding domain even when many inputs are safe.
bool SafeBeforeMembership(const Expr& expr) {
  return std::visit(
      [&expr](const auto& node) {
        using Node = std::decay_t<decltype(node)>;
        const auto safe = [](const ExprPtr& child) { return SafeBeforeMembership(*child); };
        if constexpr (std::is_same_v<Node, ColumnExpr> || std::is_same_v<Node, ConstantExpr>) {
          return true;
        } else if constexpr (std::is_same_v<Node, CastExpr>) {
          return IsExactWidening(node.operand->type, expr.type) && safe(node.operand);
        } else if constexpr (std::is_same_v<Node, PredicateExpr>) {
          return std::ranges::all_of(node.operands, safe);
        } else if constexpr (std::is_same_v<Node, BoolExpr>) {
          return std::ranges::all_of(node.args, safe);
        } else {
          return false;
        }
      },
      expr.node);
}

bool SafeMembershipCorrelation(const Expr& expr, const LogicalNodePtr& input,
                               const std::set<ColumnId>& bindings) {
  if (CanEvaluateOnUnmatchedRow(expr, input)) {
    return true;
  }
  if (const auto* boolean = std::get_if<BoolExpr>(&expr.node)) {
    return std::ranges::all_of(boolean->args, [&](const ExprPtr& arg) {
      return SafeMembershipCorrelation(*arg, input, bindings);
    });
  }
  // Both operands must be plain columns on opposite sides. An integer common
  // type holds both operands exactly, for residual comparisons as well as keys.
  const auto columns = ComparedColumns(expr, bindings);
  return columns && IsInteger(columns->key_type);
}

bool SafeDomainCorrelation(const Expr& expr, const LogicalNodePtr& input,
                           const std::set<ColumnId>& bindings) {
  if (SafeMembershipCorrelation(expr, input, bindings)) {
    return true;
  }
  if (const auto* boolean = std::get_if<BoolExpr>(&expr.node)) {
    return std::ranges::all_of(boolean->args, [&](const ExprPtr& arg) {
      return SafeDomainCorrelation(*arg, input, bindings);
    });
  }
  if (const auto* branches = std::get_if<CaseExpr>(&expr.node)) {
    // A FILTER mask can contain an exact mixed-width comparison that needs
    // the domain's safety proof. CASE still checks each result conversion.
    const auto safe = [&](const ExprPtr& branch) {
      return branch == nullptr || SafeDomainCorrelation(*branch, input, bindings);
    };
    const auto safe_value = [&](const ExprPtr& value) {
      return value == nullptr || (IsExactWidening(value->type, expr.type) && safe(value));
    };
    return std::ranges::all_of(branches->whens, safe) &&
           std::ranges::all_of(branches->thens, safe_value) && safe_value(branches->otherwise);
  }
  const auto* comparison = std::get_if<PredicateExpr>(&expr.node);
  return comparison != nullptr && comparison->predicate.kind == Predicate::Kind::kCompareColumns &&
         std::ranges::all_of(comparison->operands, [&](const ExprPtr& operand) {
           return IsInteger(operand->type) && CanPrecomputeScalarKey(*operand, input);
         });
}

const LogicalNode* FirstUnsafeInnerNode(const LogicalNodePtr& input, bool guarded = false,
                                        const std::set<const LogicalNode*>& existing_inputs = {},
                                        const Expr* deferred_match = nullptr,
                                        const std::set<ColumnId>* widening_bindings = nullptr,
                                        std::span<const ColumnId> exact_scalar_values = {},
                                        bool allow_safe_dependent = false,
                                        bool binding_windows = false);
bool ReadsEmptyScan(const LogicalNodePtr& input, bool recognize_zero_limit = false,
                    const LogicalNode** zero_limit = nullptr, bool through_nonempty_groups = false);
bool HasOrderSensitiveAggregate(const LogicalNodePtr& input);

bool SafeIndependentHavingInput(const LogicalNodePtr& input) {
  return FreeVariables(*input).empty() &&
         FirstUnsafeInnerNode(input, /*guarded=*/true) == nullptr &&
         !HasOrderSensitiveAggregate(input);
}
LogicalNodePtr GuardMembershipItem(const Correlation& correlation, const LogicalNodePtr& left,
                                   const LogicalNodePtr& right, std::span<const JoinKey> keys);

bool SafeEmptyMembershipProbe(const LogicalNodePtr& input, bool* has_zero_limit = nullptr) {
  const LogicalNode* zero_limit = nullptr;
  // A zero limit never requests rows from its input. Check the operators above that boundary.
  if (!ReadsEmptyScan(input, /*recognize_zero_limit=*/true, &zero_limit) ||
      FirstUnsafeInnerNode(input, /*guarded=*/true, {zero_limit}) != nullptr) {
    return false;
  }
  if (has_zero_limit != nullptr) {
    *has_zero_limit = zero_limit != nullptr;
  }
  return true;
}

// Preserve inner maps, with Projects as maps so correlation columns remain available. An
// item that needs the outer row runs in the final residual, after correlation. Only the selected
// value is inlined; aliases reuse their definition.
// A risky inner item also runs after correlation for IN, or for NOT IN with residual correlation;
// plain NOT IN keeps DuckDB's eager evaluation. Safe inner maps retain the hash-key path. All
// qualifying pairs are evaluated, including later items that can fail after an earlier item
// matched.
arrow::Result<MembershipInput> MembershipMaps(const Correlation& correlation, const Spine& spine,
                                              const BoundColumn& item, bool has_residual,
                                              bool keyless = false) {
  LogicalNodePtr input = spine.below;
  std::set<ColumnId> outer = correlation.outer;
  bool mixed = false;
  std::map<ColumnId, ExprPtr> values;
  for (const Step& step : std::ranges::reverse_view(spine.steps)) {
    ComputeNode maps{.input = input, .exprs = {}, .ids = {}, .span = correlation.join.span};
    if (const auto* project = std::get_if<ProjectNode>(step.node.get())) {
      maps.span = project->span;
      for (std::size_t i = 0; i < project->ids.size(); ++i) {
        const std::optional<Constant> constant =
            i < project->constants.size() ? project->constants[i] : std::nullopt;
        if (!constant.has_value() && project->ids[i] == project->columns[i].id) {
          continue;
        }
        maps.ids.push_back(project->ids[i]);
        maps.exprs.push_back(constant.has_value() ? std::make_shared<const Expr>(Expr{
                                                        .node = ConstantExpr{.value = *constant},
                                                        .type = project->columns[i].type,
                                                        .name = project->columns[i].name})
                                                  : ColumnValue(project->columns[i]));
      }
    } else if (const auto* compute = std::get_if<ComputeNode>(step.node.get())) {
      maps = *compute;
      maps.input = input;
    }
    ComputeNode inner{.input = input, .exprs = {}, .ids = {}, .span = maps.span};
    for (std::size_t i = 0; i < maps.exprs.size(); ++i) {
      const Sides sides = SidesOf(*maps.exprs[i], outer);
      mixed |= sides.both();
      std::vector<ColumnId> reads;
      CollectColumnIds(*maps.exprs[i], reads);
      const bool reads_deferred =
          std::ranges::any_of(reads, [&values](ColumnId id) { return values.contains(id); });
      if (sides.outer || reads_deferred ||
          ((has_residual || correlation.join.kind == JoinKind::kSemi ||
            correlation.join.kind == JoinKind::kNullAwareMark) &&
           !SafeBeforeMembership(*maps.exprs[i]))) {
        values.emplace(maps.ids[i], InlineValues(maps.exprs[i], values));
        if (sides.outer) {
          outer.insert(maps.ids[i]);
        }
      } else {
        inner.exprs.push_back(maps.exprs[i]);
        inner.ids.push_back(maps.ids[i]);
      }
    }
    if (!inner.exprs.empty()) {
      input = Make(std::move(inner));
    }
  }
  ExprPtr selected = outer.contains(item.id) || values.contains(item.id)
                         ? InlineValues(ColumnValue(item), values)
                         : nullptr;
  const bool keyless_pairs = keyless && (correlation.join.kind == JoinKind::kAnti || selected);
  const bool marked = correlation.join.kind == JoinKind::kNullAwareMark;
  const bool pending_set_safety =
      keyless_pairs && !mixed && !marked && FirstDependentJoin(spine.below) != nullptr;
  const auto correlation_exprs =
      spine.computed == nullptr ? std::span<const ExprPtr>{} : std::span{spine.computed->exprs};
  const auto safe = [](const ExprPtr& expr) { return CanEvaluateOnUnmatchedRow(*expr, nullptr); };
  if (mixed) {
    // A checked expression can raise on a different set of rows when DuckDB substitutes an
    // equality key. Include hidden sort items, correlation predicates and derived inputs in
    // the proof: a harmless selected column can name a checked expression below the filter.
    for (const Step& step : spine.steps) {
      const auto* compute = std::get_if<ComputeNode>(step.node.get());
      if (compute != nullptr && !std::ranges::all_of(compute->exprs, safe)) {
        return correlation.Refuse("unsafe_mixed_projection",
                                  "with a potentially failing mixed projection or sort item");
      }
    }
  }
  if (mixed || keyless_pairs || marked) {
    if ((selected && ObservesBindingZeroSign(*selected, correlation.outer)) ||
        std::ranges::any_of(correlation_exprs, [&](const ExprPtr& expr) {
          return ObservesBindingZeroSign(*expr, correlation.outer);
        })) {
      return correlation.Refuse(
          "signed_zero",
          mixed ? "with a mixed projection that can observe the sign of a binding's zero"
                : "with a projection or predicate that can observe the sign of a binding's zero");
    }
    if ((mixed && !std::ranges::all_of(correlation_exprs, safe)) ||
        (!pending_set_safety && FirstUnsafeInnerNode(spine.below, true) != nullptr)) {
      return correlation.Refuse(
          "unsafe_set_input", mixed ? "with a mixed projection over a potentially failing set input"
                                    : "with a potentially failing set input");
    }
  }
  if ((keyless_pairs || marked) && std::ranges::any_of(spine.steps, [&](const Step& step) {
        const auto* sort = std::get_if<SortNode>(step.node.get());
        return sort != nullptr && std::ranges::any_of(sort->keys, [&](const SortKey& key) {
                 const auto found = values.find(key.column.id);
                 return found != values.end() && !safe(found->second);
               });
      })) {
    return correlation.Refuse("unsafe_order_by", "with a potentially failing ORDER BY item");
  }
  return MembershipInput{.right = std::move(input),
                         .deferred_item = std::move(selected),
                         .mixed = mixed,
                         .pending_set_safety = pending_set_safety};
}

// Equality can supply every outer value in a mixed item. Compute it once per set row.
void HashMixedMembershipItem(const Correlation& correlation, std::span<const JoinKey> keys,
                             ColumnId output, LogicalNodePtr& right, ExprPtr& item) {
  if (item == nullptr || !SidesOf(*item, correlation.outer).both()) {
    return;
  }
  const auto available = OutputIds(*right);
  std::map<ColumnId, ExprPtr> equivalents;
  for (const JoinKey& key : keys) {
    if (correlation.outer.contains(key.left.id) && std::ranges::contains(available, key.right.id)) {
      equivalents.try_emplace(key.left.id, ColumnValue(key.right));
    }
  }
  ExprPtr local = InlineValues(item, equivalents);
  if (!SidesOf(*local, correlation.outer).outer) {
    right = Make(ComputeNode{.input = std::move(right),
                             .exprs = {std::move(local)},
                             .ids = {output},
                             .span = correlation.join.span});
    item.reset();
  }
}

arrow::Result<Rewritten> LiftJoin(const Correlation& correlation, const Spine& spine) {
  const DependentJoinNode& join = correlation.join;
  ColumnId& last_id = correlation.last_id;
  std::vector<JoinKey> keys;
  std::vector<ExprPtr> residual;
  std::vector<ExprPtr> inner_casts;  // a key's inner side widened to the key type
  std::vector<ColumnId> inner_cast_ids;
  std::vector<ExprPtr> outer_casts;  // and its outer side
  std::vector<ColumnId> outer_cast_ids;
  std::vector<ExprPtr> inner_keys;
  std::vector<ColumnId> inner_key_ids;
  std::vector<ExprPtr> outer_keys;
  std::vector<ColumnId> outer_key_ids;

  ARROW_ASSIGN_OR_RAISE(const std::vector<const ExprPtr*> conjuncts,
                        ConjunctsOf(correlation, spine));
  for (std::size_t i = 0; i < conjuncts.size(); ++i) {
    const auto placed = [&](std::string_view reason) {
      if (correlation.trace != nullptr && correlation.trace->WantsDecision("lift_conjunct")) {
        correlation.trace->Decision(
            "unnest", "lift_conjunct", TraceOutcome::kApplied, reason,
            {{"node_id", correlation.trace->NodeId(correlation.origin)}, {"predicate", i}});
      }
    };
    ExprPtr expr = *conjuncts[i];
    const Sides sides = SidesOf(*expr, correlation.outer);
    if (!sides.outer) {
      // An inner-only conjunct stays where the binder put it; one can only reach the block's top
      // filter when it shares a computed column with a correlated one.
      placed("inner_residual");
      residual.push_back(expr);
      continue;
    }
    if (sides.outer_only()) {
      // ADR 0023: an outer-only conjunct must not become a filter on the outer rows of an anti
      // join -- where it is false or NULL the subquery has no row, so NOT EXISTS keeps the outer
      // row that a filter would drop. A residual gets that right: the pair does not match, and
      // the anti join keeps the row. A mark keeps every outer row, so there a filter would lose
      // the row whose mark is FALSE; the residual marks it so.
      //
      // The ADR puts an EXISTS's outer-only conjunct in a filter below the semi join instead,
      // which is the same answer and drops the rows earlier. A residual is used for both here:
      // the filter would have to compute the conjunct on the probe side, which widens the semi
      // join's output and so breaks Optimize's contract that a plan keeps its output columns,
      // and it would need a Project to undo. Pushing it down is a performance refinement, and
      // the pass is correct without it.
      placed("outer_residual");
      residual.push_back(expr);
      continue;
    }
    // Membership needs a correlation key even when its NOT IN comparison is a residual.
    // Materialize a computed side only for an equality between independent inputs; a mixed
    // expression remains a residual. The ordinary EXISTS/value rules keep their existing scope.
    if (join.membership.has_value()) {
      const auto* predicate = std::get_if<PredicateExpr>(&expr->node);
      if (predicate != nullptr && predicate->operands.size() == 2 &&
          (predicate->predicate.kind == Predicate::Kind::kIsNotDistinct ||
           (predicate->predicate.kind == Predicate::Kind::kCompareColumns &&
            predicate->predicate.op == CompareOp::kEq)) &&
          KeyType(predicate->operands[0]->type, predicate->operands[1]->type).has_value()) {
        const Sides a = SidesOf(*predicate->operands[0], correlation.outer);
        const Sides b = SidesOf(*predicate->operands[1], correlation.outer);
        if ((a.outer_only() && b.inner && !b.outer) || (b.outer_only() && a.inner && !a.outer)) {
          PredicateExpr keyed = *predicate;
          for (ExprPtr& operand : keyed.operands) {
            if (std::holds_alternative<ColumnExpr>(operand->node)) {
              continue;
            }
            const bool outer = SidesOf(*operand, correlation.outer).outer_only();
            last_id = ColumnId{std::to_underlying(last_id) + 1};
            (outer ? outer_keys : inner_keys).push_back(operand);
            (outer ? outer_key_ids : inner_key_ids).push_back(last_id);
            operand = ColumnValue(
                BoundColumn{.id = last_id, .name = operand->name, .type = operand->type});
          }
          Expr changed = *expr;
          changed.node = std::move(keyed);
          expr = std::make_shared<const Expr>(std::move(changed));
        }
      }
    }
    std::set<ColumnId> key_outer = correlation.outer;
    key_outer.insert(outer_key_ids.begin(), outer_key_ids.end());
    if (const std::optional<KeyParts> key = AsKey(*expr, key_outer)) {
      // Both sides cast to the common type, as ADR 0022's keys are, each in a layer of its own on
      // its side of the join: ResolvePositions requires a key's two sides to have one type, and
      // exec compares that type against the column's own.
      const auto side = [&last_id](const ColumnExpr& column, LogicalType from, LogicalType to,
                                   std::vector<ExprPtr>& casts, std::vector<ColumnId>& cast_ids,
                                   std::string name) {
        if (from == to) {
          return BoundColumn{.id = column.id, .name = std::move(name), .type = to};
        }
        casts.push_back(WidenTo(
            std::make_shared<const Expr>(Expr{.node = column, .type = from, .name = name}), to));
        cast_ids.push_back(ColumnId{std::to_underlying(last_id) + 1});
        last_id = cast_ids.back();
        return BoundColumn{.id = cast_ids.back(), .name = casts.back()->name, .type = to};
      };
      placed(key->null_equal ? "null_equal_key" : "equality_key");
      keys.push_back(JoinKey{.left = side(key->outer, key->outer_type, key->key_type, outer_casts,
                                          outer_cast_ids, key->outer_name),
                             .right = side(key->inner, key->inner_type, key->key_type, inner_casts,
                                           inner_cast_ids, key->inner_name),
                             .null_equal = key->null_equal});
      continue;
    }
    placed("mixed_residual");
    residual.push_back(expr);  // reads both sides and is no key: a residual over candidate pairs
  }

  LogicalNodePtr left = join.left;
  LogicalNodePtr right = spine.below;
  ExprPtr deferred_item;
  bool mixed = false;
  bool pending_set_safety = false;
  bool guard_item = false;
  if (join.membership.has_value()) {
    ARROW_ASSIGN_OR_RAISE(auto mapped, MembershipMaps(correlation, spine, join.membership->right,
                                                      !residual.empty(), keys.empty()));
    right = std::move(mapped.right);
    deferred_item = std::move(mapped.deferred_item);
    mixed = mapped.mixed;
    pending_set_safety = mapped.pending_set_safety;
    if (spine.filter == nullptr &&
        (deferred_item == nullptr || !SidesOf(*deferred_item, correlation.outer).outer)) {
      return correlation.RefuseShape("uncorrelated_membership_item");
    }
  } else if (Traits(join.kind).single_match) {
    // PlainScalarMaps proves these maps can run on the build before the residual.
    const auto& item = std::get<ProjectNode>(*join.right).columns.front();
    ARROW_ASSIGN_OR_RAISE(auto mapped, MembershipMaps(correlation, spine, item, false));
    right = std::move(mapped.right);
  }
  if (join.kind == JoinKind::kNullAwareMark) {
    if (!residual.empty() || deferred_item != nullptr) {
      const auto pairs = Make(JoinNode{.kind = JoinKind::kInner, .left = left, .right = right});
      const auto safe = [&](const ExprPtr& expr) {
        return IsDeterministic(expr) && CanEvaluateOnUnmatchedRow(*expr, pairs);
      };
      if (!std::ranges::all_of(residual, [&](const ExprPtr& expr) {
            return IsDeterministic(expr) &&
                   SafeMembershipCorrelation(*expr, pairs, correlation.outer);
          })) {
        return correlation.Refuse("unsafe_correlation_predicate",
                                  "with a potentially failing correlation predicate");
      }
      if (deferred_item != nullptr) {
        guard_item = !safe(deferred_item) && !CanEvaluateBoundedRemainderCast(
                                                 *BeforeExactWidening(deferred_item.get()), pairs);
        if (guard_item) {
          // A computed key must actually depend on arithmetic. DuckDB can
          // collapse identity casts and single-argument COALESCE calls into direct keys.
          const bool arithmetic_binding = std::ranges::any_of(outer_keys, [](const ExprPtr& key) {
            const Expr& expr = *BeforeExactWidening(key.get());
            return IsInteger(expr.type) && std::holds_alternative<ArithExpr>(expr.node);
          });
          if (!arithmetic_binding || keys.empty() || !residual.empty() ||
              SidesOf(*deferred_item, correlation.outer).outer || !IsDeterministic(deferred_item)) {
            return correlation.Refuse("unsafe_membership_projection",
                                      "with a potentially failing membership projection");
          }
        }
        if (HasOrderSensitiveAggregate(right)) {
          return correlation.Refuse("order_sensitive_aggregate",
                                    "with an order-sensitive aggregate in the set input");
        }
        if (!guard_item) {
          deferred_item = SimplifyMembershipItem(deferred_item, left, right);
        }
      }
    }
    if (!std::ranges::all_of(
            outer_keys,
            [&](const ExprPtr& expr) { return CanEvaluateOnUnmatchedRow(*expr, left); }) ||
        !std::ranges::all_of(
            inner_keys,
            [&](const ExprPtr& expr) { return CanEvaluateOnUnmatchedRow(*expr, right); }) ||
        UnsafeToClone(right) || !FreeVariables(*right).empty()) {
      return correlation.Refuse("unsafe_or_dependent_set",
                                "with a potentially failing expression or a dependent set input");
    }
  }
  bool limited_keyless_build = false;
  const bool keyless_existence = keys.empty() && !join.membership.has_value() &&
                                 (join.kind == JoinKind::kSemi || join.kind == JoinKind::kAnti ||
                                  join.kind == JoinKind::kMark);
  const bool keyless_membership =
      keys.empty() && join.membership.has_value() && join.kind != JoinKind::kNullAwareMark;
  if (keyless_existence || keyless_membership) {
    const bool empty_outer =
        ReadsEmptyScan(left, /*recognize_zero_limit=*/true) &&
        (!keyless_membership ||
         !MembershipUsesHashKey(join.kind, keys, residual, deferred_item, left, right)) &&
        FirstUnsafeInnerNode(left, /*guarded=*/true) == nullptr;
    const bool outer_only =
        keyless_existence && std::ranges::all_of(residual, [&](const ExprPtr& predicate) {
          return !SidesOf(*predicate, correlation.outer).inner && IsDeterministic(predicate);
        });
    if ((empty_outer || outer_only) && FirstUnsafeInnerNode(right, /*guarded=*/true) == nullptr) {
      // An empty outer input needs no pairs. Otherwise one inner row proves nonemptiness for
      // every binding whose predicates read only the outer input. Keep potentially failing builds.
      right = Make(
          LimitNode{.input = std::move(right), .limit = empty_outer ? 0 : 1, .span = join.span});
      correlation.Record("lift_build", TraceOutcome::kApplied,
                         empty_outer ? "empty_probe" : "one_witness");
      limited_keyless_build = true;
    }
  }

  if (!outer_keys.empty()) {
    left = Make(ComputeNode{
        .input = std::move(left), .exprs = outer_keys, .ids = outer_key_ids, .span = join.span});
  }
  if (!outer_casts.empty()) {
    left = Make(ComputeNode{
        .input = std::move(left), .exprs = outer_casts, .ids = outer_cast_ids, .span = join.span});
  }
  if (!inner_keys.empty()) {
    right = Make(ComputeNode{
        .input = std::move(right), .exprs = inner_keys, .ids = inner_key_ids, .span = join.span});
  }
  if (!inner_casts.empty()) {
    right = Make(ComputeNode{
        .input = std::move(right), .exprs = inner_casts, .ids = inner_cast_ids, .span = join.span});
  }
  const bool had_deferred_item = deferred_item != nullptr;
  LogicalNodePtr pending_outer_safety;
  if (mixed && join.membership.has_value()) {
    if (FirstDependentJoin(join.left) != nullptr) {
      pending_outer_safety = join.left;
    } else if (FirstUnsafeInnerNode(join.left, true) != nullptr) {
      return correlation.Refuse("unsafe_outer_input",
                                "with a mixed projection over a potentially failing outer input");
    }
    HashMixedMembershipItem(correlation, keys, join.membership->right.id, right, deferred_item);
  }
  // ADR 0026's C2b, C2c and C3: a semi or an anti join may build on its left input, the side it
  // preserves, when the subquery side is decisively larger -- the shape a correlated EXISTS or NOT
  // EXISTS over a large relation has, where ADR 0022's rule built the whole of that relation to
  // probe it with far fewer rows.
  const std::optional<int64_t> left_rows = EstimateRows(*left, correlation.trace);
  if (join.kind == JoinKind::kNullAwareMark && join.membership.has_value()) {
    if (guard_item) {
      // Restrict the build after computing both sides' keys. Evaluate every item in
      // the surviving bindings, including ones a successful lookup would skip.
      auto guarded = GuardMembershipItem(correlation, left, right, keys);
      if (guarded == nullptr) {
        return correlation.Refuse("inexact_membership_bindings",
                                  "with a potentially failing membership projection over an "
                                  "outer input that cannot supply the exact bindings");
      }
      right = std::move(guarded);
    }
    if (deferred_item != nullptr && !SidesOf(*deferred_item, correlation.outer).outer) {
      right = Make(ComputeNode{.input = std::move(right),
                               .exprs = {deferred_item},
                               .ids = {join.membership->right.id},
                               .span = join.span});
      deferred_item.reset();
    }
    bool materialized_non_null = false;
    if (had_deferred_item && deferred_item == nullptr) {
      // One of the two materialization paths just installed the item as a build expression.
      const auto& compute = std::get<ComputeNode>(*right);
      materialized_non_null =
          DeferredMembershipItemIsNonNull(*compute.exprs.front(), compute.input, nullptr);
    }
    if (SafeEmptyMembershipProbe(left)) {
      correlation.Record("suppress_build", TraceOutcome::kApplied, "empty_mark_probe");
      right = Make(LimitNode{.input = std::move(right), .limit = 0, .span = join.span});
    }
    Rewritten rewritten{
        .node = nullptr, .right = right, .pending_outer_safety = std::move(pending_outer_safety)};
    JoinNode mark{.kind = join.kind,
                  .left = std::move(left),
                  .right = std::move(right),
                  .keys = std::move(keys),
                  .residual = std::move(residual),
                  .mark = join.mark,
                  .build = BuildSide::kRight,
                  .estimate = left_rows,
                  .span = join.span};
    const auto record_candidates = [&](bool probe_non_null, bool item_non_null) {
      if (correlation.trace != nullptr && correlation.trace->WantsDecision("mark")) {
        correlation.trace->Decision("unnest", "mark", TraceOutcome::kApplied,
                                    deferred_item ? "deferred_candidates" : "candidate_tests",
                                    {{"node_id", correlation.trace->NodeId(correlation.origin)},
                                     {"probe_non_null", probe_non_null},
                                     {"item_non_null", item_non_null},
                                     {"residuals", mark.residual.size()}});
      }
    };
    if (deferred_item != nullptr) {
      if (SidesOf(*deferred_item, correlation.outer).inner) {
        // A large build can cost less memory as a candidate lookup when few rows probe it.
        if (spine.filter == nullptr &&
            (left_rows.value_or(kNestedLookupPairsPerRow + 1) > kNestedLookupPairsPerRow ||
             ChooseBuildSide(left_rows, EstimateRows(*mark.right, correlation.trace),
                             correlation.build_side_ratio,
                             correlation.trace) == BuildSide::kRight)) {
          if (auto split = ProjectionOnlyCoalesceMark(mark, *join.membership, *deferred_item,
                                                      correlation.outer, last_id)) {
            correlation.Record("mark", TraceOutcome::kApplied, "coalesce_lookups");
            rewritten.node = std::move(split);
            return rewritten;
          }
        }
        const bool probe_non_null = MembershipValueIsNonNull(mark.left, join.membership->left.id);
        const bool item_non_null =
            DeferredMembershipItemIsNonNull(*deferred_item, mark.left, mark.right);
        record_candidates(probe_non_null, item_non_null);
        rewritten.node =
            CandidateMembershipMarks(std::move(mark), *join.membership, probe_non_null,
                                     item_non_null, last_id, correlation.trace, deferred_item);
      } else {
        // Every qualifying row supplies the same item. Only presence needs a join.
        correlation.Record("mark", TraceOutcome::kApplied, "outer_item_presence");
        mark.kind = JoinKind::kMark;
        last_id = ColumnId{std::to_underlying(last_id) + 1};
        mark.mark = last_id;
        const ExprPtr present = ColumnValue(BoundColumn{
            .id = mark.mark, .name = "membership_present", .type = LogicalType::kBoolean});
        if (mark.keys.empty() && std::ranges::none_of(mark.residual, [&](const ExprPtr& expr) {
              return SidesOf(*expr, correlation.outer).inner;
            })) {
          mark.right =
              Make(LimitNode{.input = std::move(mark.right), .limit = 1, .span = join.span});
          rewritten.right = mark.right;
        }
        rewritten.node = GateMembershipMark(Make(std::move(mark)),
                                            MembershipMatch(*join.membership, false, deferred_item),
                                            join.mark, present, join.span);
      }
      return rewritten;
    }
    ExprPtr gate;
    BoundColumn gated_mark;
    if (!mark.residual.empty() && std::ranges::all_of(mark.residual, [&](const ExprPtr& expr) {
          return !SidesOf(*expr, correlation.outer).inner;
        })) {
      gate = CorrelationGate(mark.residual);
      mark.residual.clear();
      last_id = ColumnId{std::to_underlying(last_id) + 1};
      gated_mark = {.id = last_id, .name = "membership_match", .type = LogicalType::kBoolean};
      mark.mark = gated_mark.id;
    }
    if (mark.residual.empty() && mark.keys.empty()) {
      correlation.Record("mark", TraceOutcome::kApplied, "direct_key");
      mark.keys.push_back(*join.membership);
      rewritten.node = Make(std::move(mark));
    } else if (mark.residual.empty() && gate == nullptr &&
               (!materialized_non_null ||
                (!MembershipValueIsNonNull(mark.left, join.membership->left.id) &&
                 GroupedLookupReducesBuild(mark, correlation)))) {
      correlation.Record("mark", TraceOutcome::kApplied, "grouped_counts");
      rewritten.node = MembershipLookups(std::move(mark), *join.membership, last_id);
    } else {
      const bool probe_non_null = MembershipValueIsNonNull(mark.left, join.membership->left.id);
      const bool item_non_null =
          materialized_non_null || MembershipValueIsNonNull(mark.right, join.membership->right.id);
      if (mark.residual.empty() && !probe_non_null && !item_non_null &&
          GroupedLookupReducesBuild(mark, correlation)) {
        correlation.Record("mark", TraceOutcome::kApplied, "grouped_counts");
        rewritten.node = MembershipLookups(std::move(mark), *join.membership, last_id);
      } else {
        record_candidates(probe_non_null, item_non_null);
        rewritten.node = CandidateMembershipMarks(std::move(mark), *join.membership, probe_non_null,
                                                  item_non_null, last_id, correlation.trace);
      }
    }
    if (gate != nullptr) {
      rewritten.node = GateMembershipMark(std::move(rewritten.node), ColumnValue(gated_mark),
                                          join.mark, std::move(gate), join.span);
    }
    return rewritten;
  }
  // EstimateRows looks through LIMIT. The limited build's proven bound is at most one row.
  const bool choose = Traits(join.kind).may_build_left && !limited_keyless_build;
  const auto right_rows = choose ? EstimateRows(*right, correlation.trace) : std::nullopt;
  const BuildSide build = choose ? ChooseBuildSide(left_rows, right_rows,
                                                   correlation.build_side_ratio, correlation.trace)
                                 : BuildSide::kRight;
  if (correlation.trace != nullptr && correlation.trace->WantsDecision("lift_build")) {
    const auto* reason = limited_keyless_build ? "limited_build" : "fixed_orientation";
    correlation.trace->Decision("unnest", "lift_build", TraceOutcome::kApplied,
                                choose ? "estimate_ratio" : reason,
                                {{"node_id", correlation.trace->NodeId(correlation.origin)},
                                 {"build_left", build == BuildSide::kLeft},
                                 {"left_rows", left_rows.value_or(-1)},
                                 {"right_rows", right_rows.value_or(-1)},
                                 {"ratio", correlation.build_side_ratio},
                                 {"keys", keys.size()},
                                 {"residuals", residual.size()}});
  }
  Rewritten rewritten = MembershipNode(
      correlation,
      JoinNode{.kind = join.kind,
               .left = std::move(left),
               .right = std::move(right),
               .keys = std::move(keys),
               .residual = std::move(residual),
               .mark = join.mark,  // the id the binder gave it, which the plan reads above
               .build = build,
               // A semi or an anti join keeps a subset of its left input, and a mark join
               // every row of it, so that is an upper bound: without it every join above
               // this rewrite would read its own left input as unknown.
               .estimate = left_rows,
               .span = join.span},
      deferred_item);
  rewritten.pending_outer_safety = std::move(pending_outer_safety);
  rewritten.pending_keyless_set_safety = pending_set_safety;
  return rewritten;
}

// A simple selected value can be carried directly by the hash build while the keys and
// residuals are tested on the probe. Other maps and grouped blocks need per-binding evaluation.
bool PlainScalarMaps(const Correlation& correlation, const Spine& spine) {
  const auto* output = std::get_if<ProjectNode>(correlation.join.right.get());
  if (output == nullptr || output->columns.size() != 1) {
    return false;
  }
  return std::ranges::all_of(spine.steps, [&](const Step& step) {
    if (step.role == Role::kDropped) {
      return true;
    }
    if (step.role != Role::kMap) {
      return false;
    }
    if (const auto* project = std::get_if<ProjectNode>(step.node.get())) {
      return std::ranges::none_of(project->columns, [&](const BoundColumn& column) {
        return correlation.outer.contains(column.id);
      });
    }
    return std::ranges::all_of(std::get<ComputeNode>(*step.node).exprs, [&](const ExprPtr& expr) {
      return SafeBeforeMembership(*expr) && !SidesOf(*expr, correlation.outer).outer;
    });
  });
}

// The equalities that fed a class, with their two columns: each is dropped where the substitution
// makes it c = c, and kept as an inner condition otherwise.
struct Equality {
  const Expr* expr = nullptr;
  ColumnId a = kNoColumnId;
  ColumnId b = kNoColumnId;
};

// A correlated IS NOT DISTINCT FROM between an outer and an inner column of one type (ADR 0037's
// OJ5b). It feeds no class, since the classes' members are equal values and these also match NULL
// to NULL; an outer column with no equivalent in a class takes its inner column from one instead,
// and its key is then NULL-equal. The substitution stays exact: a NULL is replaced by a NULL, and a
// value by the same value.
struct NullEqualLink {
  const Expr* expr = nullptr;
  ColumnId outer = kNoColumnId;
  ColumnId inner = kNoColumnId;
};

// Value mode's reading of the correlated filter: the classes, and the conjuncts that survive the
// substitution. An equality of two plain columns of one type feeds a class; anything else is a
// conjunct that has to keep reading what it reads.
// Only correlated equalities in the block's top filter feed these classes (ADR 0023).
//
// That is narrower than the ADR and deliberately so. An inner-inner equality can only extend a
// class that already holds an inner member, so it never gives an outer column its first inner
// equivalent: which shapes are accepted is the same either way, and only the choice of
// representative could differ. What it buys is two whole classes of wrong answer that cannot then
// arise: a LEFT JOIN's ON key, which is not enforced on padded rows and would make the group key
// non-NULL exactly where the correlation was NULL, and a conjunct of a nested dependent join,
// which an anti join keeps the rows of where it is false. Both would be silent.
struct Equivalences {
  ColumnClasses classes;
  std::vector<Equality> equalities;
  std::vector<NullEqualLink> links;
  // The name and type of each column a correlated conjunct names: BindBool's column_of stores them
  // in the PredicateExpr's own predicate, positionally, while the ids live in the operands. It is
  // the only place the pass can learn what to call a column; the last conjunct to name one names
  // it.
  std::map<ColumnId, BoundColumn> described;
  std::vector<const Expr*> kept;
};

arrow::Result<Equivalences> EquivalencesOf(const Correlation& correlation, const Spine& spine) {
  Equivalences out;
  ARROW_ASSIGN_OR_RAISE(const std::vector<const ExprPtr*> conjuncts,
                        ConjunctsOf(correlation, spine));
  for (const ExprPtr* defined : conjuncts) {
    const Expr& expr = **defined;
    const auto* compare = std::get_if<PredicateExpr>(&expr.node);
    const ColumnExpr* a = compare == nullptr || compare->operands.size() != 2
                              ? nullptr
                              : std::get_if<ColumnExpr>(&compare->operands[0]->node);
    const ColumnExpr* b =
        a == nullptr ? nullptr : std::get_if<ColumnExpr>(&compare->operands[1]->node);
    const bool equality = b != nullptr &&
                          compare->predicate.kind == Predicate::Kind::kCompareColumns &&
                          compare->predicate.op == CompareOp::kEq;
    const bool not_distinct =
        b != nullptr && compare->predicate.kind == Predicate::Kind::kIsNotDistinct &&
        correlation.outer.contains(a->id) != correlation.outer.contains(b->id);
    // One type on both ends, which KeyType answers for: it is the same question, and it excludes
    // DOUBLE, whose comparison is not exact.
    const bool one_type =
        (equality || not_distinct) && compare->operands[0]->type == compare->operands[1]->type &&
        KeyType(compare->operands[0]->type, compare->operands[1]->type).has_value();
    if (!one_type) {
      out.kept.push_back(&expr);
      continue;
    }
    const auto describe = [&out](ColumnId id, const std::optional<BoundColumn>& from,
                                 LogicalType type) {
      BoundColumn column = from.value_or(BoundColumn{});
      column.id = id;
      column.type = type;
      out.described.insert_or_assign(id, std::move(column));
    };
    describe(a->id, compare->predicate.column, compare->operands[0]->type);
    describe(b->id, compare->predicate.other, compare->operands[1]->type);
    if (not_distinct) {
      const bool a_outer = correlation.outer.contains(a->id);
      out.links.push_back(NullEqualLink{
          .expr = &expr, .outer = a_outer ? a->id : b->id, .inner = a_outer ? b->id : a->id});
      continue;
    }
    out.classes.Merge(a->id, b->id);
    out.equalities.push_back(Equality{.expr = &expr, .a = a->id, .b = b->id});
  }
  return out;
}

// ---- the terminal step: substitution (decision 18) ----

// The representatives of the outer columns: per outer id, the inner column it is replaced by.
struct Representatives {
  std::map<ColumnId, ColumnId> of;  // outer id -> inner column; the map's order is the keys' order
  std::set<ColumnId> null_equal;    // the outer ids whose key is NULL-equal
  std::set<const NullEqualLink*> used_links;
  LogicalNodePtr computed_probe;  // the original outer stream with new domain keys
  std::optional<BoundColumn> independent_count;
};

// A scalar or a mark appends one value per left row. Stacked subqueries over left columns can
// therefore use the same binding source without recursively copying the pending dependent joins.
// Keep filters, computed keys and padded rows: evaluating aggregates for extra bindings can raise
// errors even though the final join would discard them.
LogicalNodePtr ExactBindingSource(LogicalNodePtr node, std::set<ColumnId> bindings) {
  while (const auto* dependent = std::get_if<DependentJoinNode>(node.get())) {
    const JoinKindTraits traits = Traits(dependent->kind);
    if (!traits.one_row && !traits.appends_mark && !traits.single_match) {
      return nullptr;
    }
    node = dependent->left;
  }
  const std::vector<ColumnId> outputs = OutputIds(*node);
  if (!std::ranges::all_of(bindings, [&outputs](ColumnId id) {
        return std::ranges::find(outputs, id) != outputs.end();
      })) {
    return nullptr;
  }
  if (FirstDependentJoin(node) == nullptr) {
    return !FreeVariables(*node).empty() || UnsafeToClone(node) ? nullptr : node;
  }
  // A derived table can project both the binding columns and an earlier subquery's result.
  // Rebuild only the columns the domain reads, keeping the projection's output ids and aliases.
  if (const auto* project = std::get_if<ProjectNode>(node.get())) {
    ProjectNode kept{.span = project->span};
    std::set<ColumnId> reads;
    for (std::size_t i = 0; i < project->ids.size(); ++i) {
      if (bindings.contains(project->ids[i])) {
        kept.ids.push_back(project->ids[i]);
        kept.columns.push_back(project->columns.at(i));
        if (!project->constants.empty()) {
          kept.constants.push_back(project->constants.at(i));
        }
        if (kept.columns.back().id != kNoColumnId) {
          reads.insert(kept.columns.back().id);
        }
      }
    }
    kept.input = ExactBindingSource(project->input, std::move(reads));
    return kept.input == nullptr || kept.ids.empty() ? kept.input : Make(std::move(kept));
  }
  if (const auto* compute = std::get_if<ComputeNode>(node.get())) {
    ComputeNode kept{.span = compute->span};
    std::vector<ColumnId> reads;
    for (std::size_t i = 0; i < compute->ids.size(); ++i) {
      if (bindings.erase(compute->ids[i]) != 0) {
        kept.ids.push_back(compute->ids[i]);
        kept.exprs.push_back(compute->exprs.at(i));
        CollectColumnIds(*kept.exprs.back(), reads);
      }
    }
    bindings.insert(reads.begin(), reads.end());
    kept.input = ExactBindingSource(compute->input, std::move(bindings));
    return kept.input == nullptr || kept.ids.empty() ? kept.input : Make(std::move(kept));
  }
  return nullptr;
}

LogicalNodePtr GuardMembershipItem(const Correlation& correlation, const LogicalNodePtr& left,
                                   const LogicalNodePtr& right, std::span<const JoinKey> keys) {
  // DuckDB may form the mark before filtering the enclosing rows, and a known-empty
  // outer can lead to an eager independent build. Replay only a plain, unfiltered
  // scan whose nonemptiness is known.
  const LogicalNode* base = left.get();
  while (std::holds_alternative<ComputeNode>(*base) || std::holds_alternative<ProjectNode>(*base)) {
    base = InputsOf(*base).front().get();
  }
  const auto* scan = std::get_if<ScanNode>(base);
  const int64_t rows = scan == nullptr ? 0 : scan->table->exact_row_count().value_or(0);
  if (rows == 0 || !SafeForEnclosingMembershipMark(left)) {
    return nullptr;
  }
  if (ReadsEmptyScan(right)) {
    return right;
  }
  const ClonedInput domain = CloneInput(left, correlation.last_id);
  const auto build = ChooseBuildSide(EstimateRows(*right, correlation.trace),
                                     EstimateRows(*left, correlation.trace),
                                     correlation.build_side_ratio, correlation.trace);
  // A separate grouping hash only pays off if the tuple domain is much smaller
  // than the scan. Divide the budget per key to avoid overflowing their product.
  bool group_bindings = build == BuildSide::kRight && rows >= kMinRestrictionRows;
  if (group_bindings) {
    int64_t remaining = rows / 2;
    for (const JoinKey& key : keys) {
      const auto values = MembershipKeyDomain(left, key.left.id, rows, correlation.trace,
                                              /*count_shifted_remainders=*/true)
                              .values;
      if (!values || *values >= remaining) {
        group_bindings = false;
        break;
      }
      remaining /= *values + 1;  // reserve one value for NULL
    }
  }
  GroupAggregateNode distinct{.input = domain.node, .span = correlation.join.span};
  std::map<ColumnId, ColumnId> grouped_ids;
  std::vector<JoinKey> guard_keys;
  guard_keys.reserve(keys.size());
  for (const JoinKey& key : keys) {
    BoundColumn outer = domain.Rename(key.left);
    if (group_bindings) {
      auto [grouped, inserted] = grouped_ids.try_emplace(outer.id, kNoColumnId);
      if (inserted) {
        correlation.last_id = ColumnId{std::to_underlying(correlation.last_id) + 1};
        grouped->second = correlation.last_id;
        distinct.keys.push_back(outer);
        distinct.key_ids.push_back(grouped->second);
      }
      outer.id = grouped->second;
    }
    guard_keys.push_back(
        {.left = key.right, .right = std::move(outer), .null_equal = key.null_equal});
  }
  return Make(JoinNode{.kind = JoinKind::kSemi,
                       .left = right,
                       .right = group_bindings ? Make(std::move(distinct)) : domain.node,
                       .keys = std::move(guard_keys),
                       .residual = {},
                       .build = build,
                       .estimate = EstimateRows(*right, correlation.trace),
                       .span = correlation.join.span});
}

// A computed comparison can divide an integer binding without using the
// DOUBLE result as a grouping or join-back key.
const Expr* IntegerDomainBinding(const Expr& expr) {
  const Expr* operand = &expr;
  if (expr.type == LogicalType::kDouble) {
    const auto* divide = std::get_if<ArithExpr>(&expr.node);
    if (divide == nullptr || divide->op != ArithOp::kDivide || !IsInteger(divide->right->type)) {
      return nullptr;
    }
    const auto* literal = std::get_if<ConstantExpr>(&divide->right->node);
    const auto* divisor = literal == nullptr ? nullptr : std::get_if<Int128>(&literal->value.value);
    if (divisor == nullptr || *divisor <= 0) {
      return nullptr;
    }
    operand = divide->left.get();
  }
  if (!IsInteger(operand->type)) {
    return nullptr;
  }
  const Expr* binding = BeforeExactWidening(operand);
  return std::holds_alternative<ColumnExpr>(binding->node) ? binding : nullptr;
}

// Repeated keys on one side share their computed column.
ExprPtr ScalarKeyColumn(const ExprPtr& value, ComputeNode& keys, ColumnId& last_id) {
  if (std::holds_alternative<ColumnExpr>(value->node)) {
    return value;
  }
  const auto existing =
      std::ranges::find_if(keys.exprs, [&](const ExprPtr& e) { return SameExpr(*e, *value); });
  const auto index = Narrow<std::size_t>(existing - keys.exprs.begin());
  if (existing == keys.exprs.end()) {
    last_id = ColumnId{std::to_underlying(last_id) + 1};
    keys.exprs.push_back(value);
    keys.ids.push_back(last_id);
  }
  return ColumnValue(
      BoundColumn{.id = keys.ids.at(index), .name = value->name, .type = value->type});
}

struct DomainColumns {
  std::map<ColumnId, BoundColumn> bindings;
  std::set<const Expr*> computed_inner;
  std::set<const Expr*> computed_outer;
  bool guarded = false;
};

// A child below an aggregate can depend solely on values of the aggregate's
// enclosing block. Evaluate it once per distinct enclosing binding.
const DependentJoinNode* EnclosingInputSubquery(const Correlation& correlation,
                                                const Spine& spine) {
  if (correlation.mode == Mode::kValue && !spine.independent_having && spine.filter == nullptr &&
      !spine.steps.empty()) {
    return std::get_if<DependentJoinNode>(spine.steps.back().node.get());
  }
  return nullptr;
}

// Only the operands already proved safe are computed before candidate pairs are formed.
ExprPtr ComputeDomainValues(const ExprPtr& expr, const std::set<const Expr*>& computed,
                            ComputeNode& values, ColumnId& last_id) {
  if (computed.contains(expr.get())) {
    return ScalarKeyColumn(expr, values, last_id);
  }
  if (expr->type != LogicalType::kBoolean) {
    return expr;
  }
  Expr out = *expr;
  VisitValueChildren(out, [&](ExprPtr& operand) {
    operand = ComputeDomainValues(operand, computed, values, last_id);
  });
  return std::make_shared<const Expr>(std::move(out));
}

// When the residual and the aggregate only need the computed columns, avoid
// gathering their source columns for every pair in the keyless join.
bool NeedsDomainInnerInput(const Spine& spine, const std::vector<ExprPtr>& residual,
                           std::span<const ColumnId> inner) {
  const auto reads_inner = [inner](const std::vector<ColumnId>& reads) {
    return std::ranges::any_of(reads,
                               [&](ColumnId id) { return std::ranges::contains(inner, id); });
  };
  std::vector<ColumnId> reads;
  for (const ExprPtr& expr : residual) {
    CollectColumnIds(*expr, reads);
  }
  if (reads_inner(reads)) {
    return true;
  }
  return std::ranges::any_of(spine.steps, [&](const Step& step) {
    return (step.role == Role::kArguments || step.role == Role::kStatic) &&
           reads_inner(FreeVariables(*WithInputs(*step.node, {nullptr})));
  });
}

// Creating strings for candidate pairs can dominate the join's memory. A length
// over a raw string can also force the join to gather that string for every pair.
bool NeedsDomainStringProjection(const Expr& expr, bool include_length) {
  if (include_length) {
    const auto* function = std::get_if<FunctionExpr>(&expr.node);
    if (function != nullptr && function->function == Function::kStrlen) {
      return true;
    }
  }
  bool computes = false;
  VisitValueChildren(expr, [&](const ExprPtr& child) {
    if (child != nullptr) {
      computes |=
          expr.type == LogicalType::kVarchar || NeedsDomainStringProjection(*child, include_length);
    }
  });
  return computes;
}

// Keep each original binding as a key. The residual still evaluates the arithmetic
// on the binding's value with the original operand and result types.
bool CollectIntegerDomainBindings(const Expr& expr, const std::set<ColumnId>& outer,
                                  std::map<ColumnId, BoundColumn>& bindings) {
  if (const auto* column = std::get_if<ColumnExpr>(&expr.node)) {
    if (!IsInteger(expr.type) || !outer.contains(column->id)) {
      return false;
    }
    bindings.emplace(column->id,
                     BoundColumn{.id = column->id, .name = expr.name, .type = expr.type});
    return true;
  }
  bool collected = true;
  VisitValueChildren(expr, [&](const ExprPtr& child) {
    collected =
        collected && (child == nullptr || CollectIntegerDomainBindings(*child, outer, bindings));
  });
  return collected;
}

bool CollectComputedDomainComparison(const Expr& expr, const std::set<ColumnId>& outer_ids,
                                     const LogicalNodePtr& input,
                                     const std::vector<ColumnId>& inner_ids,
                                     DomainColumns& columns) {
  const auto* predicate = std::get_if<PredicateExpr>(&expr.node);
  if (predicate == nullptr || predicate->predicate.kind != Predicate::Kind::kCompareColumns ||
      predicate->predicate.op == CompareOp::kEq || predicate->operands.size() != 2) {
    return false;
  }
  const Expr* outer = predicate->operands.front().get();
  const Expr* inner = predicate->operands.back().get();
  if (!SidesOf(*outer, outer_ids).outer_only()) {
    std::swap(outer, inner);
  }
  if (!IsInteger(inner->type) || !CanPrecomputeScalarKey(*inner, input)) {
    return false;
  }
  const Expr* binding = IntegerDomainBinding(*outer);
  const bool computed = binding == nullptr;
  if (computed) {
    if (!IsInteger(outer->type) || !SidesOf(*outer, outer_ids).outer_only()) {
      return false;
    }
    binding = outer;
  }
  std::vector<ColumnId> inner_reads;
  CollectColumnIds(*inner, inner_reads);
  if (inner_reads.empty() ||
      !std::ranges::all_of(inner_reads,
                           [&](ColumnId read) { return std::ranges::contains(inner_ids, read); }) ||
      !CollectIntegerDomainBindings(*binding, outer_ids, columns.bindings)) {
    return false;
  }
  if (computed) {
    columns.computed_outer.insert(binding);
  }
  if (NeedsDomainStringProjection(*inner, /*include_length=*/computed)) {
    columns.computed_inner.insert(inner);
  }
  return true;
}

// Floating comparisons are residuals. Record a plain threshold so the domain
// can group it, and verify its aggregate origin before admitting the rewrite.
bool CollectFloatingDomainComparison(const Expr& expr, const std::set<ColumnId>& outer_ids,
                                     const std::vector<ColumnId>& inner_ids,
                                     DomainColumns& columns) {
  const auto* predicate = std::get_if<PredicateExpr>(&expr.node);
  if (predicate == nullptr || predicate->predicate.kind != Predicate::Kind::kCompareColumns ||
      predicate->predicate.op == CompareOp::kEq || predicate->operands.size() != 2) {
    return false;
  }
  const Expr* outer = predicate->operands.front().get();
  const Expr* inner = predicate->operands.back().get();
  if (!SidesOf(*outer, outer_ids).outer_only()) {
    std::swap(outer, inner);
  }
  const auto* threshold = std::get_if<ColumnExpr>(&outer->node);
  const auto* column = std::get_if<ColumnExpr>(&BeforeExactWidening(inner)->node);
  if (threshold == nullptr || !outer_ids.contains(threshold->id) ||
      outer->type != LogicalType::kDouble || column == nullptr ||
      !std::ranges::contains(inner_ids, column->id)) {
    return false;
  }
  const LogicalType type = inner->type;
  if (type != LogicalType::kDouble && type != LogicalType::kSmallInt &&
      type != LogicalType::kUSmallInt && type != LogicalType::kInteger) {
    return false;
  }
  columns.bindings.emplace(
      threshold->id, BoundColumn{.id = threshold->id, .name = outer->name, .type = outer->type});
  return true;
}

// A grouped average carries its original grouping tuple into the join back.
// Equal or NULL-padded tuples in grouping sets can still require the residual.
std::optional<std::vector<BoundColumn>> IntegerAverageGroup(const LogicalNodePtr& source,
                                                            ColumnId id) {
  return std::visit(
      [&]<typename Node>(const Node& node) -> std::optional<std::vector<BoundColumn>> {
        if constexpr (std::is_same_v<Node, GroupAggregateNode> ||
                      std::is_same_v<Node, GroupingSetsNode> ||
                      std::is_same_v<Node, AggregateNode>) {
          const auto call = std::ranges::find(node.aggregates, id, &AggregateCall::id);
          if (call == node.aggregates.end() || call->kind != AggKind::kAvg || !call->arg ||
              !IsInteger(call->arg->type) || CanFailOnGroup(*call)) {
            return std::nullopt;
          }
          std::vector<BoundColumn> keys;
          if constexpr (!std::is_same_v<Node, AggregateNode>) {
            keys = node.keys;
            for (std::size_t i = 0; i < keys.size(); ++i) {
              if (!KeyType(keys[i].type, keys[i].type)) {
                return std::nullopt;
              }
              keys[i].id = node.key_ids[i];
            }
          }
          return keys;
        } else if constexpr (std::is_same_v<Node, ComputeNode> ||
                             std::is_same_v<Node, FilterNode>) {
          // Column IDs are unique. Neither node can replace an input aggregate's ID.
          return IntegerAverageGroup(node.input, id);
        }
        return std::nullopt;
      },
      *source);
}

// A boolean combination stays one residual: an equality inside OR or NOT cannot key the join.
// Collect every outer column it reads so a NULL in one comparison can still pass another.
bool CollectDomainColumns(const Expr& expr, const std::set<ColumnId>& outer_ids,
                          const LogicalNodePtr& input, const std::vector<ColumnId>& inner_ids,
                          DomainColumns& columns) {
  if (const auto* boolean = std::get_if<BoolExpr>(&expr.node)) {
    return std::ranges::all_of(boolean->args, [&](const ExprPtr& arg) {
      return CollectDomainColumns(*arg, outer_ids, input, inner_ids, columns);
    });
  }
  const auto pair = ComparedColumns(expr, outer_ids);
  if (!pair.has_value()) {
    if (!CollectComputedDomainComparison(expr, outer_ids, input, inner_ids, columns) &&
        !CollectFloatingDomainComparison(expr, outer_ids, inner_ids, columns)) {
      return false;
    }
    columns.guarded = true;
    return true;
  }
  if (!std::ranges::contains(inner_ids, pair->inner.id)) {
    return false;
  }
  if (pair->inner_type != pair->outer_type) {
    // An integer common key type exactly represents both inputs. Keep the
    // residual in its original comparison types.
    if (!IsInteger(pair->key_type)) {
      return false;
    }
    columns.guarded = true;
  }
  columns.bindings.emplace(
      pair->outer.id,
      BoundColumn{.id = pair->outer.id, .name = pair->outer_name, .type = pair->outer_type});
  return true;
}

// A binding still read by a residual or by a step above the filter must keep
// its own key even when another comparison can use a computed threshold.
void RetainDomainBindings(const Spine& spine, const std::vector<ExprPtr>& residual,
                          std::span<const ColumnId> outputs,
                          std::map<ColumnId, BoundColumn>& bindings) {
  LogicalNodePtr above;
  for (const Step& step : std::ranges::reverse_view(spine.steps)) {
    // A select map that reads the outer row is rebuilt above the LEFT join.
    if (step.role == Role::kMap) {
      continue;
    }
    auto children = InputsOf(*step.node);
    children.front() = std::move(above);
    above = WithInputs(*step.node, std::move(children));
  }
  std::vector<ColumnId> reads = FreeVariables(*above);
  reads.insert(reads.end(), outputs.begin(), outputs.end());
  for (const ExprPtr& expr : residual) {
    CollectColumnIds(*expr, reads);
  }
  std::erase_if(bindings,
                [&](const auto& entry) { return !std::ranges::contains(reads, entry.first); });
}

// SQ9's second terminal. D has one row per complete binding. Without an equality anchor
// the existing nested-loop join evaluates the correlation before emitting each passing pair.
arrow::Result<Representatives> ScalarDomain(const Correlation& correlation, const Spine& spine,
                                            Equivalences& equivalences, LogicalNodePtr& input,
                                            const LogicalNodePtr& single_build = nullptr) {
  const auto refuse = [&correlation] {
    return correlation.Refuse("no_inner_equivalent",
                              "with an outer column that has no inner equivalent");
  };
  const std::vector<ColumnId> bindings = FreeVariables(*correlation.join.right);
  const LogicalNodePtr source =
      ExactBindingSource(correlation.join.left, {bindings.begin(), bindings.end()});
  if (source == nullptr || !FreeVariables(*input).empty()) {
    return refuse();
  }
  const std::vector<ColumnId> inner = OutputIds(*input);
  DomainColumns columns;
  const auto* child = EnclosingInputSubquery(correlation, spine);
  if (child != nullptr) {
    LogicalNodePtr declined;
    const Mode mode = Traits(child->kind).one_row ? Mode::kValue : Mode::kLift;
    const auto nested = Descend(mode, child->right, &declined, correlation.outer, correlation.trace,
                                correlation.origin);
    if (!nested || nested->filter == nullptr ||
        FirstUnsafeInnerNode(child->right, /*guarded=*/true, {nested->filter_node}) != nullptr ||
        FirstUnsafeInnerNode(nested->below, /*guarded=*/true) != nullptr ||
        FirstUnsafeInnerNode(source, /*guarded=*/true) != nullptr ||
        FirstUnsafeInnerNode(input, /*guarded=*/true) != nullptr ||
        HasOrderSensitiveAggregate(child->right) || HasOrderSensitiveAggregate(source) ||
        HasOrderSensitiveAggregate(input)) {
      return correlation.Refuse("unsafe_scalar_input",
                                "with a potentially failing or unsupported scalar argument input");
    }
    const auto nested_ids = OutputIds(*nested->below);
    ARROW_ASSIGN_OR_RAISE(const auto predicates, ConjunctsOf(correlation, *nested));
    for (const ExprPtr* predicate : predicates) {
      if (!CollectDomainColumns(**predicate, correlation.outer, nested->below, nested_ids,
                                columns)) {
        return refuse();
      }
    }
    if (!columns.computed_outer.empty() || !columns.computed_inner.empty() ||
        std::ranges::any_of(columns.bindings, [](const auto& entry) {
          return entry.second.type == LogicalType::kVarchar;
        })) {
      return refuse();
    }
  }
  if (const auto* group = BindingGroup(spine, correlation.outer); group != nullptr) {
    if (FirstUnsafeInnerNode(source, /*guarded=*/true) != nullptr ||
        FirstUnsafeInnerNode(input, /*guarded=*/true) != nullptr ||
        HasOrderSensitiveAggregate(source) || HasOrderSensitiveAggregate(input)) {
      return correlation.Refuse("unsafe_grouping",
                                "with a potentially failing or order-sensitive grouping input");
    }
    const auto record = [&](const BoundColumn& column) {
      if (correlation.outer.contains(column.id) && column.type != LogicalType::kVarchar &&
          KeyType(column.type, column.type).has_value()) {
        columns.bindings.emplace(column.id, column);
      }
    };
    std::ranges::for_each(group->keys, record);
    for (const Step& step : spine.steps) {
      if (const auto* project = std::get_if<ProjectNode>(step.node.get())) {
        std::ranges::for_each(project->columns, record);
      }
    }
  }
  std::vector<JoinKey> anchors;
  std::vector<ExprPtr> residual;
  ARROW_ASSIGN_OR_RAISE(const auto conjuncts, ConjunctsOf(correlation, spine));
  for (const ExprPtr* conjunct : conjuncts) {
    if (!CollectDomainColumns(**conjunct, correlation.outer, input, inner, columns)) {
      return refuse();
    }
    if (const auto pair = AsKey(**conjunct, correlation.outer); pair.has_value()) {
      if (pair->inner_type != pair->outer_type) {
        return refuse();  // let the equality-key rule normalize its inputs first
      }
      anchors.push_back(JoinKey{
          .left =
              BoundColumn{.id = pair->inner.id, .name = pair->inner_name, .type = pair->inner_type},
          .right =
              BoundColumn{.id = pair->outer.id, .name = pair->outer_name, .type = pair->outer_type},
          .null_equal = pair->null_equal});
    } else {
      residual.push_back(*conjunct);
    }
  }
  bool carries_arguments = false;
  for (const Step& step : spine.steps) {
    if (step.role != Role::kArguments) {
      continue;
    }
    // Arguments run over the passing pairs, below the grouped aggregate. A
    // binding can be needed there even when no conjunct mentions it.
    const auto arguments = WithInputs(*step.node, {nullptr});
    for (auto column : DescribeFreeVariables(*arguments)) {
      if (!correlation.outer.contains(column.id)) {
        continue;
      }
      carries_arguments = true;
      if (columns.bindings.contains(column.id)) {
        continue;
      }
      if (!KeyType(column.type, column.type)) {
        return refuse();
      }
      columns.bindings.emplace(column.id, std::move(column));
    }
  }
  if (carries_arguments &&
      (FirstUnsafeInnerNode(source, /*guarded=*/true) != nullptr ||
       FirstUnsafeInnerNode(input, /*guarded=*/true) != nullptr ||
       HasOrderSensitiveAggregate(source) || HasOrderSensitiveAggregate(input))) {
    return correlation.Refuse(
        "unsafe_argument_domain",
        "with a potentially failing or order-sensitive input to an argument binding domain");
  }
  if (!columns.computed_outer.empty() &&
      !CanEvaluateScalarDomainArithmetic(columns.computed_outer, source)) {
    return refuse();
  }
  if (columns.guarded) {
    if (correlation.mode != Mode::kValue) {
      return correlation.Refuse(
          "mixed_comparison",
          "with a mixed-width or computed comparison outside a scalar aggregate");
    }
    if (!anchors.empty()) {
      return correlation.Refuse(
          "mixed_comparison_with_anchor",
          "with both an equality anchor and a mixed-width or computed comparison");
    }
    if (FirstUnsafeInnerNode(source, /*guarded=*/true) != nullptr ||
        FirstUnsafeInnerNode(input, /*guarded=*/true) != nullptr) {
      return correlation.Refuse("unsafe_binding_or_inner_input",
                                "with a potentially failing binding source or inner input");
    }
    if (HasOrderSensitiveAggregate(source)) {
      return correlation.Refuse("order_sensitive_binding",
                                "with an order-sensitive aggregate in the binding source");
    }
  }
  if (!std::ranges::all_of(bindings,
                           [&columns](ColumnId id) { return columns.bindings.contains(id); })) {
    return refuse();
  }
  std::vector<BoundColumn> floating_group_keys;
  for (const auto& [id, column] : columns.bindings) {
    if (column.type != LogicalType::kDouble) {
      continue;
    }
    const auto keys = IntegerAverageGroup(source, id);
    if (child != nullptr || !keys || std::ranges::any_of(spine.steps, [&](const Step& step) {
          auto inputs = InputsOf(*step.node);
          inputs.front().reset();
          return std::ranges::contains(FreeVariables(*WithInputs(*step.node, std::move(inputs))),
                                       id);
        })) {
      return refuse();
    }
    floating_group_keys.insert(floating_group_keys.end(), keys->begin(), keys->end());
  }
  LogicalNodePtr domain_source = source;
  Representatives out;
  if (!columns.computed_outer.empty()) {
    ComputeNode values{.input = source, .span = correlation.join.span};
    for (ExprPtr& expr : residual) {
      expr = ComputeDomainValues(expr, columns.computed_outer, values, correlation.last_id);
    }
    RetainDomainBindings(spine, residual, OutputIds(*correlation.join.right), columns.bindings);
    for (std::size_t i = 0; i < values.ids.size(); ++i) {
      const Expr& expr = *values.exprs[i];
      columns.bindings.emplace(
          values.ids[i], BoundColumn{.id = values.ids[i], .name = expr.name, .type = expr.type});
    }
    domain_source = Make(values);
    values.input = correlation.join.left;
    out.computed_probe = Make(std::move(values));
  }
  for (const BoundColumn& key : floating_group_keys) {
    columns.bindings.try_emplace(key.id, key);
  }
  const ClonedInput clone = CloneInput(domain_source, correlation.last_id);
  GroupAggregateNode domain{.input = clone.node, .span = correlation.join.span};
  for (const auto& [id, column] : columns.bindings) {
    domain.keys.push_back(clone.Rename(column));
    const ColumnId fresh{std::to_underlying(correlation.last_id) + 1};
    correlation.last_id = fresh;
    domain.key_ids.push_back(fresh);
    BoundColumn grouped = column;
    grouped.id = fresh;
    equivalences.described.insert_or_assign(id, column);
    equivalences.described.emplace(fresh, std::move(grouped));
    out.of.emplace(id, fresh);
    out.null_equal.insert(id);  // the join back identifies the binding, including NULL
  }
  for (JoinKey& key : anchors) {
    key.right.id = out.of.at(key.right.id);
  }
  equivalences.kept.clear();
  if (!columns.computed_inner.empty()) {
    ComputeNode values{.input = std::move(input), .span = correlation.join.span};
    for (ExprPtr& expr : residual) {
      expr = ComputeDomainValues(expr, columns.computed_inner, values, correlation.last_id);
    }
    if (NeedsDomainInnerInput(spine, residual, inner)) {
      input = Make(std::move(values));
    } else {
      ProjectNode project{.ids = values.ids, .span = values.span};
      project.columns.reserve(values.exprs.size());
      for (std::size_t i = 0; i < values.exprs.size(); ++i) {
        const Expr& expr = *values.exprs[i];
        project.columns.push_back(
            BoundColumn{.id = values.ids[i], .name = expr.name, .type = expr.type});
      }
      project.input = Make(std::move(values));
      input = Make(std::move(project));
    }
  }
  if (anchors.empty()) {
    for (ExprPtr& expr : residual) {
      expr = MapColumns(expr, [&out](ColumnExpr column) {
        if (const auto it = out.of.find(column.id); it != out.of.end()) {
          column.id = it->second;
        }
        return column;
      });
    }
  } else {
    // Preserve the keyed plan: its remaining conjuncts run above the hash join.
    for (const ExprPtr& expr : residual) {
      equivalences.kept.push_back(expr.get());
    }
    residual.clear();
  }
  if (single_build != nullptr) {
    // The build already carries the scalar item. Check cardinality during the probe,
    // once per distinct binding, before the join back repeats its value for outer rows.
    ANTB1_CHECK(anchors.empty());
    input = Make(JoinNode{.kind = JoinKind::kSingle,
                          .left = Make(std::move(domain)),
                          .right = single_build,
                          .residual = std::move(residual),
                          .build = BuildSide::kRight,
                          .span = correlation.join.span});
    return out;
  }
  LogicalNodePtr domain_rows = Make(std::move(domain));
  if (child != nullptr) {
    DependentJoinNode lifted = *child;
    lifted.left = std::move(domain_rows);
    lifted.right = RebindFreeColumns(child->right, out.of);
    domain_rows = Make(std::move(lifted));
    if (Traits(child->kind).filters_left) {
      const auto step = std::ranges::find(spine.steps, Role::kStatic, &Step::role);
      const auto& aggregate = std::get<AggregateNode>(*step->node);
      if (aggregate.aggregates.size() == 1 &&
          aggregate.aggregates.front().kind == AggKind::kCountStar &&
          std::ranges::none_of(spine.steps, [](const Step& entry) {
            return entry.role == Role::kInputFilter || entry.role == Role::kArguments;
          })) {
        // The child's predicate enables the whole independent input for each
        // binding. One count suffices for every enabled binding.
        AggregateCall count = aggregate.aggregates.front();
        count.id = ColumnId{std::to_underlying(correlation.last_id) + 1};
        correlation.last_id = count.id;
        out.independent_count =
            BoundColumn{.id = count.id, .name = "count_star()", .type = count.type};
        input = Make(AggregateNode{
            .input = std::move(input), .aggregates = {count}, .span = aggregate.span});
      }
    }
  }
  // An empty inner build short-circuits the nested loop before it opens the binding domain.
  const BuildSide build = anchors.empty() && EstimateRows(*input, correlation.trace) == 0
                              ? BuildSide::kLeft
                              : BuildSide::kRight;
  input = Make(JoinNode{.kind = JoinKind::kInner,
                        .left = std::move(input),
                        .right = std::move(domain_rows),
                        .keys = std::move(anchors),
                        .residual = std::move(residual),
                        .build = build,
                        .span = correlation.join.span});
  return out;
}

// Every outer column the subquery reads needs a representative among the columns below the
// correlated filter, and gets its OWN key: one key per class would drop a second outer column's
// constraint and keep rows SQL rejects. A scalar aggregate can also obtain its representatives
// from the distinct bindings attached to its input.
arrow::Result<Representatives> RepresentativesOf(const Correlation& correlation, const Spine& spine,
                                                 Equivalences& equivalences,
                                                 LogicalNodePtr* domain_input = nullptr,
                                                 Equivalences* enabled = nullptr) {
  const std::vector<ColumnId> inner_ids = OutputIds(*spine.below);
  const std::set<ColumnId> inner(inner_ids.begin(), inner_ids.end());
  Representatives out;
  for (const ColumnId id : FreeVariables(*correlation.join.right)) {
    ColumnId found = kNoColumnId;
    for (const ColumnId candidate : inner_ids) {
      if (equivalences.classes.Same(id, candidate)) {
        found = candidate;
        break;
      }
    }
    if (found == kNoColumnId) {
      const NullEqualLink* used = nullptr;
      for (const NullEqualLink& link : equivalences.links) {
        if (link.outer == id && inner.contains(link.inner)) {
          used = &link;
          break;
        }
      }
      if (used != nullptr) {
        found = used->inner;
        out.null_equal.insert(id);
        out.used_links.insert(used);
      }
    }
    // The lifted guard still enforces its outer equalities on every row that reads a group.
    // Use that original class only for a surviving reference without a direct representative.
    if (found == kNoColumnId && enabled != nullptr) {
      const auto member = std::ranges::find_if(
          inner_ids, [&](ColumnId candidate) { return enabled->classes.Same(id, candidate); });
      if (member != inner_ids.end()) {
        found = *member;
        equivalences.described.try_emplace(id, enabled->described.at(id));
      }
    }
    if (correlation.trace != nullptr && correlation.trace->WantsDecision("scalar_key")) {
      const bool missing = found == kNoColumnId;
      const auto* reason = out.null_equal.contains(id) ? "null_equal" : "equivalence_class";
      correlation.trace->Decision("unnest", "scalar_key",
                                  missing ? TraceOutcome::kRejected : TraceOutcome::kApplied,
                                  missing ? "missing_representative" : reason,
                                  {{"node_id", correlation.trace->NodeId(correlation.origin)},
                                   {"outer_column", std::to_underlying(id)},
                                   {"inner_column", std::to_underlying(found)}});
    }
    if (found == kNoColumnId) {
      if (domain_input != nullptr) {
        return ScalarDomain(correlation, spine, equivalences, *domain_input);
      }
      return correlation.Refuse("no_inner_equivalent",
                                "with an outer column that has no inner equivalent");
    }
    out.of.emplace(id, found);
  }
  if (out.of.empty()) {
    return correlation.Refuse("no_outer_reference", "that reads no column of its enclosing block");
  }
  // An equality the substitution turns into c = c says no more than the key that replaces it: it is
  // dropped. Any other one is a condition between inner columns -- two inner columns equal to one
  // outer column, of which only the first is its equivalent, must still equal each other -- and is
  // kept, substituted like every kept conjunct.
  //
  // So is one over an outer column whose key is NULL-equal. Dropping c = c is right only where c
  // cannot be NULL in a group an outer row reads (NK15 p. 395), which an `=` key ensures: it never
  // matches a NULL. A NULL-equal key does match the NULL group, so `o.x = o.y` (or `o.x = o.x`)
  // over two outer columns that only IS NOT DISTINCT FROM links to an inner column would let an
  // outer row whose columns are NULL read that group, where the equality is NULL in SQL and the
  // subquery sees no row. Kept, `c = c` leaves the NULL rows out of the aggregation.
  const auto substituted = [&out](ColumnId id) {
    const auto it = out.of.find(id);
    return it == out.of.end() ? id : it->second;
  };
  const auto existing = equivalences.kept.size();
  for (const Equality& equality : equivalences.equalities) {
    if (substituted(equality.a) != substituted(equality.b) || out.null_equal.contains(equality.a) ||
        out.null_equal.contains(equality.b)) {
      equivalences.kept.push_back(equality.expr);
    }
  }
  // A link that gave its outer column the representative says no more than the NULL-equal key that
  // replaces it; any other is a condition between inner columns once substituted, and is kept.
  for (const NullEqualLink& link : equivalences.links) {
    if (!out.used_links.contains(&link)) {
      equivalences.kept.push_back(link.expr);
    }
  }
  if (Traits(correlation.join.kind).single_match) {
    // Surviving equality keys still decide which rows can reach a throwing residual.
    std::ranges::rotate(equivalences.kept,
                        equivalences.kept.begin() + Narrow<std::ptrdiff_t>(existing));
  }
  return out;
}

LogicalNodePtr FilterOnExpression(LogicalNodePtr input, const ExprPtr& condition, ColumnId& last_id,
                                  SourceSpan span) {
  last_id = ColumnId{std::to_underlying(last_id) + 1};
  const BoundColumn tested{.id = last_id, .name = condition->name, .type = LogicalType::kBoolean};
  auto computed = Make(ComputeNode{
      .input = std::move(input), .exprs = {condition}, .ids = {tested.id}, .span = span});
  return Make(FilterNode{.input = std::move(computed),
                         .predicates = {{.kind = Predicate::Kind::kIsTrue, .column = tested}},
                         .span = span});
}

// A few probes can end the nested loop early without paying for a hash table. Estimate one
// simple scan predicate. A computed predicate or a conjunction can be much more selective.
bool HasEnoughMembershipProbes(const LogicalNodePtr& outer, ColumnId probe, PlannerTrace* trace,
                               const LogicalNodePtr& origin) {
  constexpr int64_t kMinProbes = 32;
  const auto reject = [&](std::string_view reason, int64_t rows = -1) {
    if (trace != nullptr && trace->WantsDecision("membership")) {
      trace->Decision(
          "unnest", "membership", TraceOutcome::kRejected, reason,
          {{"node_id", trace->NodeId(origin)}, {"probes", rows}, {"min_probes", kMinProbes}});
    }
    return false;
  };
  const LogicalNode* input = outer.get();
  const Predicate* predicate = nullptr;
  while (true) {
    if (const auto* scan = std::get_if<ScanNode>(input)) {
      const int64_t rows = scan->table->exact_row_count().value_or(-1);
      const auto key = std::ranges::find(scan->ids, probe);
      if (key == scan->ids.end()) {
        return reject("no_probe_column");
      }
      const int key_field = scan->fields.at(Narrow<std::size_t>(key - scan->ids.begin()));
      if (KeyDomain(*scan->table, key_field).value_or(2) < 2) {
        return reject("constant_probe_key", rows);
      }
      if (rows < kMinProbes) {
        return reject(rows < 0 ? "unknown_probes" : "few_probes", rows);
      }
      if (predicate == nullptr) {
        return true;
      }
      if (!predicate->column.has_value()) {
        return reject("unknown_filter_selectivity");
      }
      const auto at = std::ranges::find(scan->ids, predicate->column->id);
      if (at == scan->ids.end()) {
        return reject("unknown_filter_selectivity");
      }
      const int field = scan->fields.at(Narrow<std::size_t>(at - scan->ids.begin()));
      const auto range = ColumnRangeOf(*scan->table, field, trace);
      if (!range.exact) {
        return reject("unknown_filter_selectivity");
      }
      const auto filtered = PredicateRows(rows, *predicate, range,
                                          ColumnDomain(*scan->table, field, range, trace), trace);
      return filtered >= kMinProbes || reject("few_filtered_probes", filtered);
    }
    if (const auto* compute = std::get_if<ComputeNode>(input)) {
      if (const ExprPtr* expr = DefinedBy(*compute, probe)) {
        auto column = WidenedColumn(**expr);
        if (!column.has_value()) {
          // An integer offset preserves the number of distinct probes. Other computed
          // probes can collapse to a constant even when they read an outer column.
          const auto* arith = std::get_if<ArithExpr>(&(*expr)->node);
          if (arith != nullptr && (arith->op == ArithOp::kAdd || arith->op == ArithOp::kSubtract)) {
            const auto* literal = std::get_if<ConstantExpr>(&arith->right->node);
            if (literal != nullptr && std::holds_alternative<Int128>(literal->value.value)) {
              column = WidenedColumn(*arith->left);
            }
          }
        }
        if (!column.has_value()) {
          return reject("computed_probe_key");
        }
        probe = *column;
      }
      input = compute->input.get();
    } else if (const auto* filter = std::get_if<FilterNode>(input)) {
      if (predicate != nullptr || filter->predicates.size() != 1) {
        return reject("multiple_probe_predicates");
      }
      predicate = &filter->predicates.front();
      input = filter->input.get();
    } else if (const auto* limit = std::get_if<LimitNode>(input);
               limit != nullptr && limit->offset == 0 &&
               limit->limit.value_or(kMinProbes) >= kMinProbes) {
      input = limit->input.get();
    } else {
      return reject(limit != nullptr ? "limited_probe" : "unknown_probe_shape");
    }
  }
}

// A total outer-only filter gives each binding either the same independent set or an empty set.
LogicalNodePtr IndependentNotIn(const JoinNode& join, const JoinKey& membership, ColumnId& last_id,
                                PlannerTrace* trace, const LogicalNodePtr& origin) {
  if (join.build != BuildSide::kRight || !join.keys.empty() || join.residual.size() < 2) {
    if (trace != nullptr && trace->WantsDecision("membership")) {
      trace->Decision("unnest", "membership", TraceOutcome::kRejected, "not_independent_shape",
                      {{"node_id", trace->NodeId(origin)},
                       {"keys", join.keys.size()},
                       {"residuals", join.residual.size()},
                       {"build_left", join.build == BuildSide::kLeft}});
    }
    return nullptr;
  }
  if (!HasEnoughMembershipProbes(join.left, membership.left.id, trace, origin)) {
    return nullptr;
  }
  const auto ids = OutputIds(*join.left);
  const std::set<ColumnId> outer(ids.begin(), ids.end());
  const auto predicates = std::span(join.residual).first(join.residual.size() - 1);
  if (!std::ranges::all_of(predicates,
                           [&](const ExprPtr& expr) {
                             return !SidesOf(*expr, outer).inner && IsDeterministic(expr) &&
                                    CanEvaluateOnUnmatchedRow(*expr, join.left);
                           }) ||
      FirstUnsafeInnerNode(join.left, /*guarded=*/true) != nullptr ||
      FirstUnsafeInnerNode(join.right, /*guarded=*/true) != nullptr) {
    if (trace != nullptr && trace->WantsDecision("membership")) {
      trace->Decision("unnest", "membership", TraceOutcome::kRejected, "unsafe_or_dependent_inputs",
                      {{"node_id", trace->NodeId(origin)}});
    }
    return nullptr;
  }

  const BoundColumn mark{.id = ColumnId{std::to_underlying(last_id) + 1},
                         .name = "membership",
                         .type = LogicalType::kBoolean};
  last_id = mark.id;
  JoinNode lookup = join;
  lookup.kind = JoinKind::kNullAwareMark;
  lookup.keys = {membership};
  lookup.residual.clear();
  lookup.mark = mark.id;
  lookup.build = BuildSide::kRight;

  auto gate = CorrelationGate(predicates);
  const auto no_match = std::make_shared<const Expr>(
      Expr{.node = BoolExpr{.op = BoolOp::kNot, .args = {ColumnValue(mark)}},
           .type = LogicalType::kBoolean,
           .name = "NOT IN"});
  const auto empty_set = IsNullValue(std::make_shared<const Expr>(Expr{
      .node = ConstantExpr{.value = {.type = LogicalType::kInteger, .value = std::monostate{}}},
      .type = LogicalType::kInteger,
      .name = "NULL"}));
  const auto keep = std::make_shared<const Expr>(Expr{
      .node = CaseExpr{.whens = {std::move(gate)}, .thens = {no_match}, .otherwise = empty_set},
      .type = LogicalType::kBoolean,
      .name = "correlated NOT IN"});
  return FilterOnExpression(Make(std::move(lookup)), keep, last_id, join.span);
}

// A range wider than its population can contain mostly gaps and one very frequent value.
bool RangeFitsRows(const std::optional<Int128>& min, const std::optional<Int128>& max,
                   int64_t rows) {
  Int128 width = 0;
  return min && max && !__builtin_sub_overflow(*max, *min, &width) && width >= 0 && width < rows;
}

std::optional<int64_t> CompactDomain(const Table& table, int field, const ColumnRange& range,
                                     PlannerTrace* trace) {
  return range.exact && RangeFitsRows(range.min, range.max, range.non_null)
             ? ColumnDomain(table, field, range, trace)
             : ColumnDomain(table, field, ColumnRange{}, trace);
}

// A global range can look dense simply because every part spans the same wide interval.
// Require a dense range within each part as well before speculatively re-reading a large
// outer table. A recorded distinct count can establish the group count directly.
bool ManyScalarGroups(const Table& table, int field, bool speculative, PlannerTrace* trace) {
  if (speculative) {
    for (int64_t part = 0; part < table.num_parts(); ++part) {
      const auto stats = table.part_stats(part, field);
      if (!stats || stats->null_count < 0 ||
          (stats->rows > stats->null_count &&
           !RangeFitsRows(stats->min, stats->max, stats->rows - stats->null_count))) {
        return ColumnDomain(table, field, ColumnRange{}, trace).value_or(0) >= kMinRestrictionRows;
      }
    }
  }
  return CompactDomain(table, field, ColumnRangeOf(table, field, trace), trace).value_or(0) >=
         kMinRestrictionRows;
}

// Estimate a simple guard on the outer scan using the join planner's footer statistics.
// For AND, each conjunct bounds the result on its own; do not assume they are independent.
int64_t EnabledScanRows(const Expr& condition, const ScanNode& scan, int64_t rows,
                        PlannerTrace* trace) {
  if (const auto* both = std::get_if<BoolExpr>(&condition.node);
      both != nullptr && both->op == BoolOp::kAnd) {
    int64_t kept = rows;
    for (const ExprPtr& arg : both->args) {
      kept = std::min(kept, EnabledScanRows(*arg, scan, rows, trace));
    }
    return kept;
  }
  const auto* test = std::get_if<PredicateExpr>(&condition.node);
  if (test == nullptr || test->operands.size() != 1) {
    return rows;
  }
  const auto* column = std::get_if<ColumnExpr>(&test->operands.front()->node);
  if (column == nullptr) {
    return rows;
  }
  const auto at = std::ranges::find(scan.ids, column->id);
  if (at == scan.ids.end()) {
    return rows;
  }
  const int field = scan.fields.at(Narrow<std::size_t>(at - scan.ids.begin()));
  const ColumnRange range = ColumnRangeOf(*scan.table, field, trace);
  if (test->predicate.kind == Predicate::Kind::kIsNull ||
      test->predicate.kind == Predicate::Kind::kIsNotNull) {
    return range.exact ? PredicateRows(rows, test->predicate, range, std::nullopt, trace) : rows;
  }
  const auto domain = CompactDomain(*scan.table, field, range, trace);
  return domain.has_value() ? PredicateRows(rows, test->predicate, range, domain, trace) : rows;
}

// Limit the speculative read and the membership table to a few hundred bindings. This
// prefilter only earns its extra scan when the guard is expected to fit in that set.
constexpr int64_t kMaxPrefilterRows = 512;

// LEFT must preserve disabled rows, but their keys need no aggregate. Re-read a plain scan
// only when it is no larger than the input and the expected enabled rows are few relative
// to the groups. An enabled row can request at most one group, even with duplicate keys.
bool RestrictSelectiveBindings(const LogicalNodePtr& outer, const Expr& condition,
                               const LogicalNodePtr& inner, std::span<const ColumnId> keys,
                               PlannerTrace* trace) {
  const auto* scan = std::get_if<ScanNode>(outer.get());
  const auto* grouped_scan = std::get_if<ScanNode>(inner.get());
  if (scan == nullptr || grouped_scan == nullptr || keys.size() != 1) {
    return false;
  }
  const auto rows = scan->table->exact_row_count();
  const int64_t inner_rows = EstimateRows(*inner, trace).value_or(0);
  if (!rows.has_value() || *rows <= 0 || *rows > inner_rows || inner_rows < kMinRestrictionRows) {
    return false;
  }
  const int64_t enabled = EnabledScanRows(condition, *scan, *rows, trace);
  if (enabled >= *rows || enabled > kMaxPrefilterRows) {
    return false;
  }
  const auto key = std::ranges::find(grouped_scan->ids, keys.front());
  if (key == grouped_scan->ids.end()) {
    return false;
  }
  const int field = grouped_scan->fields.at(Narrow<std::size_t>(key - grouped_scan->ids.begin()));
  return ManyScalarGroups(*grouped_scan->table, field, *rows > kMaxPrefilterRows, trace);
}

// A bounded set is enough for an optional prefilter. Above the limit a NULL in the
// membership set makes every nonmatch UNKNOWN, so the probe keeps every row. Exclude real NULL
// keys from the set and retain the NULL group separately for a NULL-equal correlation. The
// outer join and guard still decide the answer.
// A checked aggregate must never use this prefilter: it needs the exact set of enabled keys.
LogicalNodePtr PrefilterScalarGroups(const Correlation& correlation, const LogicalNodePtr& input,
                                     const LogicalNodePtr& domain, JoinKey key) {
  const auto fresh = [&correlation] {
    correlation.last_id = ColumnId{std::to_underlying(correlation.last_id) + 1};
    return correlation.last_id;
  };
  const SourceSpan span = correlation.join.span;
  auto non_null =
      Make(FilterNode{.input = domain,
                      .predicates = {{.kind = Predicate::Kind::kIsNotNull, .column = key.right}},
                      .span = span});
  auto limited =
      Make(LimitNode{.input = std::move(non_null), .limit = kMaxPrefilterRows + 1, .span = span});
  const BoundColumn rows{.id = fresh(), .name = "enabled_rows", .type = LogicalType::kBigInt};
  auto counted = Make(WindowNode{.input = std::move(limited),
                                 .calls = {WindowCall{.frame = WindowCall::Frame::kWholePartition,
                                                      .name = rows.name,
                                                      .id = rows.id,
                                                      .span = span,
                                                      .over_span = span}},
                                 .span = span});
  const auto small = std::make_shared<const Expr>(Expr{
      .node =
          PredicateExpr{
              .predicate = Predicate{.kind = Predicate::Kind::kCompare,
                                     .column = BoundColumn{.name = rows.name, .type = rows.type},
                                     .op = CompareOp::kLe,
                                     .constant = Constant{.type = rows.type,
                                                          .value = Int128{kMaxPrefilterRows}}},
              .operands = {ColumnValue(rows)}},
      .type = LogicalType::kBoolean,
      .name = "small enabled set"});
  auto bounded = std::make_shared<const Expr>(Expr{
      .node = CaseExpr{.whens = {small}, .thens = {ColumnValue(key.right)}, .otherwise = nullptr},
      .type = key.right.type,
      .name = "enabled key"});
  const auto null_group = key.null_equal ? IsNullValue(key.left) : nullptr;
  key.right.id = fresh();
  key.null_equal = false;
  auto build = Make(ComputeNode{.input = std::move(counted),
                                .exprs = {std::move(bounded)},
                                .ids = {key.right.id},
                                .span = span});
  const BoundColumn mark{
      .id = fresh(), .name = "enabled key membership", .type = LogicalType::kBoolean};
  auto marked = Make(JoinNode{.kind = JoinKind::kNullAwareMark,
                              .left = input,
                              .right = std::move(build),
                              .keys = {std::move(key)},
                              .mark = mark.id,
                              .span = span});
  std::vector<ExprPtr> possible{ColumnValue(mark), IsNullValue(mark)};
  if (null_group != nullptr) {
    possible.push_back(null_group);
  }
  auto keep = std::make_shared<const Expr>(
      Expr{.node = BoolExpr{.op = BoolOp::kOr, .args = std::move(possible)},
           .type = LogicalType::kBoolean,
           .name = "possibly enabled"});
  return FilterOnExpression(std::move(marked), keep, correlation.last_id, span);
}

// Evaluate error-prone maps only for actual bindings.
arrow::Result<LogicalNodePtr> RestrictBindingInput(const Correlation& correlation,
                                                   const LogicalNodePtr& input,
                                                   const std::map<ColumnId, BoundColumn>& carried,
                                                   const Representatives& representatives,
                                                   const Equivalences& equivalences,
                                                   const ExprPtr& condition = nullptr,
                                                   bool prefilter_only = false) {
  LogicalNodePtr outer = correlation.join.left;
  if (Traits(correlation.join.kind).single_match || correlation.mode == Mode::kValue) {
    std::set<ColumnId> bindings;
    for (const auto& [id, inner] : carried) {
      bindings.insert(id);
    }
    if (condition != nullptr) {
      std::vector<ColumnId> reads;
      CollectColumnIds(*condition, reads);
      bindings.insert(reads.begin(), reads.end());
    }
    outer = ExactBindingSource(outer, std::move(bindings));
  }
  if (outer == nullptr || FirstDependentJoin(outer) != nullptr || !FreeVariables(*outer).empty() ||
      UnsafeToClone(outer)) {
    return correlation.Refuse(
        "exact_outer_domain_required",
        "whose selected or grouped expression needs an exact outer domain over subqueries or "
        "LIMIT");
  }
  if (condition != nullptr) {
    outer =
        FilterOnExpression(std::move(outer), condition, correlation.last_id, correlation.join.span);
  }
  const ClonedInput domain = CloneInput(outer, correlation.last_id);
  std::vector<JoinKey> keys;
  keys.reserve(carried.size());
  for (const auto& [id, inner] : carried) {
    keys.push_back(JoinKey{.left = inner,
                           .right = domain.Rename(equivalences.described.at(id)),
                           .null_equal = representatives.null_equal.contains(id)});
  }
  if (prefilter_only) {
    return PrefilterScalarGroups(correlation, input, domain.node, keys.front());
  }
  const auto estimate = EstimateRows(*input, correlation.trace);
  return Make(JoinNode{.kind = JoinKind::kSemi,
                       .left = input,
                       .right = domain.node,
                       .keys = std::move(keys),
                       .build = BuildSide::kRight,
                       .estimate = estimate,
                       .span = correlation.join.span});
}

// These unary operators cannot emit a row from an empty scan. Join estimates are
// deliberately excluded: zero estimated rows is not a proof that a LEFT join may drop rows.
LogicalNodePtr FindEmptyScan(const LogicalNodePtr& input, bool recognize_zero_limit,
                             const LogicalNode** zero_limit, bool through_membership_marks,
                             bool through_nonempty_groups = false) {
  if (const auto* scan = std::get_if<ScanNode>(input.get())) {
    return scan->table->exact_row_count() == 0 ? input : nullptr;
  }
  if (const auto* limit = std::get_if<LimitNode>(input.get())) {
    if (recognize_zero_limit && limit->limit == 0) {
      if (zero_limit != nullptr) {
        *zero_limit = input.get();
      }
      return input;
    }
    return FindEmptyScan(limit->input, recognize_zero_limit, zero_limit, through_membership_marks,
                         through_nonempty_groups);
  }
  if (std::holds_alternative<ProjectNode>(*input) || std::holds_alternative<ComputeNode>(*input) ||
      std::holds_alternative<FilterNode>(*input) || std::holds_alternative<SortNode>(*input)) {
    return FindEmptyScan(InputsOf(*input).front(), recognize_zero_limit, zero_limit,
                         through_membership_marks, through_nonempty_groups);
  }
  if (through_nonempty_groups) {
    if (const auto* group = std::get_if<GroupAggregateNode>(input.get());
        group != nullptr && !group->keys.empty()) {
      return FindEmptyScan(group->input, recognize_zero_limit, zero_limit, through_membership_marks,
                           through_nonempty_groups);
    }
    if (const auto* sets = std::get_if<GroupingSetsNode>(input.get());
        sets != nullptr &&
        std::ranges::none_of(sets->sets, [](const auto& set) { return set.empty(); })) {
      return FindEmptyScan(sets->input, recognize_zero_limit, zero_limit, through_membership_marks,
                           through_nonempty_groups);
    }
  }
  // A NULL-aware mark emits exactly one row per probe row. Its build still needs
  // a separate evaluation-safety proof when the caller discards the join.
  if (const auto* join = std::get_if<JoinNode>(input.get());
      through_membership_marks && join != nullptr && join->kind == JoinKind::kNullAwareMark) {
    return FindEmptyScan(join->left, recognize_zero_limit, zero_limit, through_membership_marks,
                         through_nonempty_groups);
  }
  return nullptr;
}

bool ReadsEmptyScan(const LogicalNodePtr& input, bool recognize_zero_limit,
                    const LogicalNode** zero_limit, bool through_nonempty_groups) {
  return FindEmptyScan(input, recognize_zero_limit, zero_limit,
                       /*through_membership_marks=*/false, through_nonempty_groups) != nullptr;
}

bool OrderSensitiveAggregate(const AggregateCall& call) {
  if (call.type != LogicalType::kDouble || call.kind == AggKind::kMin ||
      call.kind == AggKind::kMax) {
    return false;
  }
  // Integer and fixed-point AVG round an exact sum only after merging the groups.
  return call.kind != AggKind::kAvg || !call.arg.has_value() ||
         call.arg->type == LogicalType::kDouble;
}

bool SafeBindingWindow(const WindowCall& call) {
  if (call.kind != WindowCall::Kind::kAggregate) {
    return !call.frame.has_value();
  }
  if (!call.frame.has_value()) {
    return false;
  }
  const AggregateCall aggregate{
      .kind = call.aggregate,
      .arg = call.arguments.empty() ? std::nullopt : std::optional{call.arguments.front()},
      .type = call.type};
  // The domain join may reorder rows or evaluate partitions an outer consumer skips.
  // Window extrema can also keep the first of two floating-point zeros.
  return !CanFailOnGroup(aggregate) &&
         (call.type != LogicalType::kDouble ||
          (call.aggregate == AggKind::kAvg && !OrderSensitiveAggregate(aggregate)));
}

enum class InnerCheck { kProjection, kGuarded, kExtraGroups };

// Extra groups can carry actual values outside a DECIMAL's declared precision.
// Prove that even a widening conversion can evaluate those values.
bool SafeInnerExpression(const ExprPtr& expr, const LogicalNodePtr& input, JoinExpression site,
                         InnerCheck check) {
  if (check == InnerCheck::kExtraGroups) {
    return CheckJoinExpression(expr, input, site, nullptr) == ReorderProof::kTotal;
  }
  return CanEvaluateOnUnmatchedRow(*expr, site == JoinExpression::kResidual ? nullptr : input);
}

// A derived table may hide a checked expression behind an ordinary column reference.
const LogicalNode* FirstUnsafeInnerNode(const LogicalNodePtr& input, InnerCheck check,
                                        const std::set<const LogicalNode*>& existing_inputs = {},
                                        const Expr* deferred_match = nullptr,
                                        const std::set<ColumnId>* widening_bindings = nullptr,
                                        std::span<const ColumnId> exact_scalar_values = {},
                                        bool allow_safe_dependent = false,
                                        bool binding_windows = false) {
  if (existing_inputs.contains(input.get())) {
    return nullptr;
  }
  for (const auto& child : InputsOf(*input)) {
    if (const auto* unsafe =
            FirstUnsafeInnerNode(child, check, existing_inputs, nullptr, widening_bindings,
                                 exact_scalar_values, allow_safe_dependent, binding_windows)) {
      return unsafe;
    }
  }
  const bool guarded = check != InnerCheck::kProjection;
  const bool safe = std::visit(
      [&input, check, guarded, deferred_match, widening_bindings, exact_scalar_values,
       allow_safe_dependent, binding_windows](const auto& node) {
        using Node = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<Node, ComputeNode>) {
          return std::ranges::all_of(node.exprs, [&](const ExprPtr& expr) {
            if (!guarded) {
              return CanEvaluateUnboundProjection(*expr, node.input);
            }
            if (widening_bindings == nullptr) {
              return SafeInnerExpression(expr, node.input, JoinExpression::kCompute, check);
            }
            return allow_safe_dependent
                       ? SafeDomainCorrelation(*expr, node.input, *widening_bindings)
                       : SafeMembershipCorrelation(*expr, node.input, *widening_bindings);
          });
        } else if constexpr (std::is_same_v<Node, FilterNode>) {
          return !guarded || std::ranges::all_of(node.predicates, CanSkipPredicate);
        } else if constexpr (std::is_same_v<Node, AggregateNode> ||
                             std::is_same_v<Node, GroupAggregateNode> ||
                             std::is_same_v<Node, GroupingSetsNode>) {
          return std::ranges::none_of(node.aggregates, [](const AggregateCall& call) {
            return call.kind == AggKind::kSingleValue || CanFailOnGroup(call);
          });
        } else if constexpr (std::is_same_v<Node, JoinNode>) {
          const auto traits = Traits(node.kind);
          const bool exact_scalar = !exact_scalar_values.empty() && traits.single_match &&
                                    std::ranges::any_of(OutputIds(*node.right), [&](ColumnId id) {
                                      return std::ranges::contains(exact_scalar_values, id);
                                    });
          return (!traits.single_match || exact_scalar) &&
                 std::ranges::all_of(node.residual, [&](const ExprPtr& expr) {
                   return expr.get() == deferred_match ||
                          (guarded
                               ? SafeInnerExpression(expr, input, JoinExpression::kResidual, check)
                               : SafeBeforeMembership(*expr));
                 });
        } else if constexpr (std::is_same_v<Node, DependentJoinNode>) {
          // A single join may expose a cardinality error on a binding that
          // another conjunct would have rejected.
          return (!guarded || allow_safe_dependent) && !Traits(node.kind).single_match;
        } else if constexpr (std::is_same_v<Node, WindowNode>) {
          return binding_windows && !node.calls.empty() &&
                 std::ranges::all_of(node.calls, SafeBindingWindow);
        } else {
          return guarded
                     ? (std::is_same_v<Node, ScanNode> || std::is_same_v<Node, ProjectNode> ||
                        std::is_same_v<Node, LimitNode> || std::is_same_v<Node, SortNode> ||
                        std::is_same_v<Node, RowCountNode> || std::is_same_v<Node, UnionAllNode> ||
                        std::is_same_v<Node, SetOperationNode>)
                     : true;
        }
      },
      *input);
  return safe ? nullptr : input.get();
}

const LogicalNode* FirstUnsafeInnerNode(const LogicalNodePtr& input, bool guarded,
                                        const std::set<const LogicalNode*>& existing_inputs,
                                        const Expr* deferred_match,
                                        const std::set<ColumnId>* widening_bindings,
                                        std::span<const ColumnId> exact_scalar_values,
                                        bool allow_safe_dependent, bool binding_windows) {
  return FirstUnsafeInnerNode(input, guarded ? InnerCheck::kGuarded : InnerCheck::kProjection,
                              existing_inputs, deferred_match, widening_bindings,
                              exact_scalar_values, allow_safe_dependent, binding_windows);
}

bool ConsumesAllBindings(std::span<const Ancestor> above, std::span<const ColumnId> values = {}) {
  return std::ranges::all_of(above, [values](const Ancestor& step) {
    const auto& ancestor = *step.node;
    // A filter on the scalar itself must read its value before it can discard any row.
    if (const auto* filter = std::get_if<FilterNode>(&ancestor);
        filter != nullptr && !values.empty()) {
      return std::ranges::all_of(filter->predicates, [values](const Predicate& p) {
        return CanSkipPredicate(p) && p.column && std::ranges::contains(values, p.column->id);
      });
    }
    return std::holds_alternative<ProjectNode>(ancestor) ||
           std::holds_alternative<ComputeNode>(ancestor) ||
           std::holds_alternative<SortNode>(ancestor) ||
           std::holds_alternative<AggregateNode>(ancestor) ||
           std::holds_alternative<GroupAggregateNode>(ancestor) ||
           std::holds_alternative<GroupingSetsNode>(ancestor);
  });
}

// Place the exact binding restriction below the deepest checked derived projection. A
// key must already exist there, and all original correlation conditions must be enforced
// by the restriction before the checked expression can run.
arrow::Result<LogicalNodePtr> GuardDerivedProjection(const Correlation& correlation,
                                                     const LogicalNodePtr& input,
                                                     const LogicalNode* unsafe,
                                                     const Representatives& representatives,
                                                     const Equivalences& equivalences) {
  std::map<ColumnId, BoundColumn> carried;
  for (const auto& [outer, inner] : representatives.of) {
    carried.emplace(outer, equivalences.described.at(inner));
  }
  std::vector<LogicalNodePtr> path;
  LogicalNodePtr node = input;
  while (node != nullptr) {
    path.push_back(node);
    if (const auto* project = std::get_if<ProjectNode>(node.get())) {
      for (auto& [outer, key] : carried) {
        const auto at = std::ranges::find(project->ids, key.id);
        if (at == project->ids.end()) {
          return correlation.Refuse("missing_correlation_key",
                                    "whose derived projection cannot carry its correlation key");
        }
        key = project->columns.at(Narrow<std::size_t>(at - project->ids.begin()));
      }
      node = project->input;
      continue;
    }
    const auto* compute = std::get_if<ComputeNode>(node.get());
    if (compute == nullptr) {
      break;
    }
    const auto ids = OutputIds(*compute->input);
    if (!std::ranges::all_of(carried, [&](const auto& binding) {
          return std::ranges::contains(ids, binding.second.id);
        })) {
      break;
    }
    if (node.get() == unsafe) {
      ARROW_ASSIGN_OR_RAISE(node, RestrictBindingInput(correlation, compute->input, carried,
                                                       representatives, equivalences));
      for (const auto& layer : path | std::views::reverse) {
        node = WithInputs(*layer, {std::move(node)});
      }
      return node;
    }
    node = compute->input;
  }
  return correlation.Refuse("unsafe_derived_input", "with a potentially failing derived input");
}

ExprPtr SubstituteBindings(const ExprPtr& expr, const std::map<ColumnId, BoundColumn>& carried) {
  return MapColumns(expr, [&carried](ColumnExpr column) {
    if (const auto found = carried.find(column.id); found != carried.end()) {
      column.id = found->second.id;
    }
    return column;
  });
}

arrow::Result<LogicalNodePtr> FilterBindingRows(const Correlation& correlation, const Spine& spine,
                                                const Representatives& representatives,
                                                const Equivalences& equivalences,
                                                const std::map<ColumnId, BoundColumn>& carried,
                                                LogicalNodePtr right, bool& restricted) {
  for (const Expr* expr : equivalences.kept) {
    if (Traits(correlation.join.kind).single_match && !restricted && !SafeBeforeMembership(*expr)) {
      ARROW_ASSIGN_OR_RAISE(
          right, RestrictBindingInput(correlation, right, carried, representatives, equivalences));
      restricted = true;
    }
    const ColumnId id{std::to_underlying(correlation.last_id) + 1};
    correlation.last_id = id;
    right = Make(
        ComputeNode{.input = std::move(right),
                    .exprs = {SubstituteBindings(std::make_shared<const Expr>(*expr), carried)},
                    .ids = {id},
                    .span = spine.computed->span});
    right = Make(FilterNode{
        .input = std::move(right),
        .predicates = {Predicate{
            .kind = Predicate::Kind::kIsTrue,
            .column = BoundColumn{.id = id, .name = expr->name, .type = LogicalType::kBoolean}}},
        .span = spine.filter->span});
  }
  return right;
}

// A HAVING conjunct as a BOOLEAN expression over the columns the filter read, as the binder builds
// a condition inside an expression: a computed condition is its column, any other predicate reads
// its columns as operands. A folded FALSE reads none, so it reads `any`: false or NULL, it takes
// no CASE branch either way.
ExprPtr ConditionOf(const Predicate& predicate, const BoundColumn& any) {
  if (predicate.kind == Predicate::Kind::kIsTrue && predicate.column.has_value()) {
    return std::make_shared<const Expr>(
        Expr{.node = ColumnExpr{.index = 0, .id = predicate.column->id},
             .type = LogicalType::kBoolean,
             .name = predicate.column->name});
  }
  Predicate local = predicate;
  std::vector<ExprPtr> operands;
  const auto operand = [&operands](BoundColumn& column) {
    operands.push_back(
        std::make_shared<const Expr>(Expr{.node = ColumnExpr{.index = 0, .id = column.id},
                                          .type = column.type,
                                          .name = column.name}));
    column.index = Narrow<int>(operands.size() - 1);
    column.id = kNoColumnId;
  };
  if (!local.column.has_value()) {
    local.column = any;
  }
  operand(*local.column);
  if (local.other.has_value()) {
    operand(*local.other);
  }
  std::string name = local.column->name;
  return std::make_shared<const Expr>(
      Expr{.node = PredicateExpr{.predicate = std::move(local), .operands = std::move(operands)},
           .type = LogicalType::kBoolean,
           .name = std::move(name)});
}

// The name a reader of the call's column gives it: the select list's, else the call as EXPLAIN
// shows one.
std::string NameOfCall(const AggregateCall& call, const Spine& spine) {
  for (const Step& step : spine.steps) {
    if (const auto* project = std::get_if<ProjectNode>(step.node.get())) {
      for (const BoundColumn& column : project->columns) {
        if (column.id == call.id) {
          return column.name;
        }
      }
    }
  }
  if (!call.arg.has_value()) {
    return "count_star()";
  }
  return std::format("{}({}{})", ToString(call.kind),
                     call.kind == AggKind::kCountDistinct ? "DISTINCT " : "", call.arg->name);
}

arrow::Result<Rewritten> ValueJoin(const Correlation& correlation, const Spine& spine,
                                   bool computed_keys = false,
                                   const ExprPtr& outer_condition = nullptr,
                                   Equivalences* enabled = nullptr);

// Identify a side by every column it reads. A constant, a mixed expression or a reference
// to a different query block cannot supply an independent key.
ComputeNode* ScalarKeyInput(const Expr& expr, const std::set<ColumnId>& outer_ids,
                            const std::vector<ColumnId>& inner_ids, ComputeNode& outer,
                            ComputeNode& inner) {
  std::vector<ColumnId> reads;
  CollectColumnIds(expr, reads);
  if (!reads.empty()) {
    if (std::ranges::all_of(reads, [&](ColumnId id) { return outer_ids.contains(id); })) {
      return &outer;
    }
    if (std::ranges::all_of(reads,
                            [&](ColumnId id) { return std::ranges::contains(inner_ids, id); })) {
      return &inner;
    }
  }
  return nullptr;
}

// Try a single predicate without changing either input until both operands are safe.
ExprPtr NormalizeEqualityKey(const ExprPtr& expr, bool computed_pass,
                             const std::set<ColumnId>& outer_ids,
                             const std::vector<ColumnId>& inner_ids, ComputeNode& left,
                             ComputeNode& right, ColumnId& last_id) {
  if (!IsEquality(*expr)) {
    return expr;
  }
  const auto& ops = std::get<PredicateExpr>(expr->node).operands;
  if (ops.size() != 2) {
    return expr;
  }
  const bool computed = !std::holds_alternative<ColumnExpr>(ops[0]->node) ||
                        !std::holds_alternative<ColumnExpr>(ops[1]->node);
  if (computed != computed_pass || (!computed && ops[0]->type == ops[1]->type)) {
    return expr;
  }
  const auto type = KeyType(ops[0]->type, ops[1]->type);
  if (!type || !IsExactWidening(ops[0]->type, *type) || !IsExactWidening(ops[1]->type, *type)) {
    return expr;
  }
  auto* a = ScalarKeyInput(*ops[0], outer_ids, inner_ids, left, right);
  auto* b = ScalarKeyInput(*ops[1], outer_ids, inner_ids, left, right);
  if (a == nullptr || b == nullptr || a == b) {
    return expr;
  }
  const ExprPtr first = WidenTo(RewriteArithmetic(ops[0]), *type);
  const ExprPtr second = WidenTo(RewriteArithmetic(ops[1]), *type);
  if (!CanPrecomputeScalarKey(*first, a->input) || !CanPrecomputeScalarKey(*second, b->input)) {
    return expr;
  }
  Expr changed = *expr;
  auto& keyed = std::get<PredicateExpr>(changed.node);
  const auto replace = [&](std::size_t index, const ExprPtr& value, ComputeNode& keys) {
    if (value == ops[index] && std::holds_alternative<ColumnExpr>(value->node)) {
      return;
    }
    keyed.operands[index] = ScalarKeyColumn(value, keys, last_id);
    auto& column = index == 0 ? keyed.predicate.column : keyed.predicate.other;
    column = BoundColumn{.index = Narrow<int>(index), .name = value->name, .type = *type};
  };
  replace(0, first, *a);
  replace(1, second, *b);
  return std::make_shared<const Expr>(std::move(changed));
}

// SQ10: normalize an equality of two side-local expressions to columns of its exact common
// type. Once key normalization is exhausted, lift safe outer-only conjuncts and retry substitution.
arrow::Result<Rewritten> NormalizeScalarCorrelation(const Correlation& correlation, Spine spine,
                                                    const arrow::Status& missing_representative,
                                                    Equivalences& equivalences,
                                                    bool computed_keys) {
  const auto inner_ids = OutputIds(*spine.below);
  DependentJoinNode join = correlation.join;
  ComputeNode left{.input = join.left, .span = join.span};
  ComputeNode right{.input = spine.below, .span = join.span};
  ComputeNode predicates = *spine.computed;
  const auto slot = [&spine](const ExprPtr* definition) {
    return Narrow<std::size_t>(definition - spine.computed->exprs.data());
  };
  bool changed_key = false;
  ARROW_ASSIGN_OR_RAISE(const auto conjuncts, ConjunctsOf(correlation, spine));
  // Keep plans that plain mixed-width keys already answer. On a retry only computed
  // operands remain, so their original outer columns cannot get an accidental representative.
  for (const bool computed_pass : {false, true}) {
    for (const ExprPtr* defined : conjuncts) {
      const ExprPtr key = NormalizeEqualityKey(*defined, computed_pass, correlation.outer,
                                               inner_ids, left, right, correlation.last_id);
      if (key != *defined) {
        if (correlation.trace != nullptr && correlation.trace->WantsDecision("scalar_key")) {
          correlation.trace->Decision("unnest", "scalar_key", TraceOutcome::kApplied,
                                      computed_pass ? "computed_equality" : "exact_widening",
                                      {{"node_id", correlation.trace->NodeId(correlation.origin)},
                                       {"expression", slot(defined)},
                                       {"left_keys", left.ids.size()},
                                       {"right_keys", right.ids.size()}});
        }
        predicates.exprs.at(slot(defined)) = key;
        changed_key = true;
      }
    }
    if (changed_key) {
      computed_keys |= computed_pass;
      break;
    }
  }
  FilterNode filter = *spine.filter;
  ExprPtr outer_condition;
  if (!changed_key) {
    // Only retry after the existing substitutions and domain rules have declined. Removing
    // the lifted definitions lets FreeVariables find exactly the keys still needed inside.
    std::vector<ExprPtr> conditions;
    std::set<ColumnId> lifted;
    filter.predicates.clear();
    for (std::size_t i = 0; i < conjuncts.size(); ++i) {
      const ExprPtr& expr = *conjuncts[i];
      if (SidesOf(*expr, correlation.outer).outer_only() &&
          CanEvaluateOnUnmatchedRow(*expr, join.left)) {
        conditions.push_back(expr);
        lifted.insert(predicates.ids.at(slot(conjuncts[i])));
      } else {
        filter.predicates.push_back(spine.filter->predicates[i]);
      }
    }
    if (conditions.empty() || filter.predicates.empty()) {
      correlation.Record("scalar_key", TraceOutcome::kRejected,
                         conditions.empty() ? "no_safe_outer_guard" : "no_remaining_predicate");
      return missing_representative;
    }
    correlation.Record("scalar_key", TraceOutcome::kApplied, "lift_outer_guard");
    ComputeNode kept{.input = predicates.input, .span = predicates.span};
    for (std::size_t i = 0; i < predicates.ids.size(); ++i) {
      if (!lifted.contains(predicates.ids[i])) {
        kept.ids.push_back(predicates.ids[i]);
        kept.exprs.push_back(predicates.exprs[i]);
      }
    }
    predicates = std::move(kept);
    outer_condition = conditions.size() == 1
                          ? conditions.front()
                          : std::make_shared<const Expr>(Expr{
                                .node = BoolExpr{.op = BoolOp::kAnd, .args = std::move(conditions)},
                                .type = LogicalType::kBoolean,
                                .name = "outer WHERE"});
  }
  if (!left.ids.empty()) {
    join.left = Make(std::move(left));
  }
  if (!right.ids.empty()) {
    spine.below = Make(std::move(right));
  }
  predicates.input = spine.below;
  filter.input = Make(std::move(predicates));
  spine.computed = &std::get<ComputeNode>(*filter.input);
  join.right = Make(std::move(filter));
  spine.filter = &std::get<FilterNode>(*join.right);
  for (Step& step : std::ranges::reverse_view(spine.steps)) {
    auto inputs = InputsOf(*step.node);
    inputs.front() = join.right;
    step.node = WithInputs(*step.node, std::move(inputs));
    join.right = step.node;
  }
  const auto outer = OutputIds(*join.left);
  const Correlation widened{.join = join,
                            .mode = Mode::kValue,
                            .outer = {outer.begin(), outer.end()},
                            .last_id = correlation.last_id,
                            .build_side_ratio = correlation.build_side_ratio,
                            .above = correlation.above,
                            .report = correlation.report,
                            .trace = correlation.trace,
                            .origin = correlation.origin,
                            .in_nested_scalar_build = correlation.in_nested_scalar_build};
  // Each retry either normalizes an equality or removes the outer conditions in one pass.
  return ValueJoin(widened, spine, computed_keys, outer_condition,
                   outer_condition != nullptr ? &equivalences : nullptr);
}

// Even a NULL select item can have an operand that raises on the empty aggregate values.
bool CanSkipScalarItem(const Step& step, InnerCheck check) {
  if (step.role == Role::kMap) {
    if (const auto* compute = std::get_if<ComputeNode>(step.node.get())) {
      return std::ranges::all_of(compute->exprs, [&](const ExprPtr& expr) {
        return SafeInnerExpression(expr, compute->input, JoinExpression::kCompute, check);
      });
    }
  }
  if (step.role == Role::kHaving) {
    return std::ranges::all_of(std::get<FilterNode>(*step.node).predicates, CanSkipPredicate);
  }
  return step.role != Role::kJoin;
}

// Unmatched groups can change the probe windows of the join back to the outer rows.
// A checked expression below LIMIT could then run on a row beyond the last match.
bool CanRebatchGroups(std::span<const Ancestor> above) {
  const auto total_filter = [](const Predicate& predicate) {
    if (CanSkipPredicate(predicate)) {
      return true;
    }
    // Comparing a decimal column with an average in DOUBLE converts the decimal
    // directly to DOUBLE. Every stored value converts without a checked rescale.
    if (predicate.kind != Predicate::Kind::kCompareColumns || !predicate.column ||
        !predicate.other) {
      return false;
    }
    const auto left = predicate.column->type;
    const auto right = predicate.other->type;
    return (left == LogicalType::kDecimal && right == LogicalType::kDouble) ||
           (left == LogicalType::kDouble && right == LogicalType::kDecimal);
  };
  GroupFilterContext context;
  for (const auto& parent : above) {
    if (const auto* filter = std::get_if<FilterNode>(parent.node);
        filter != nullptr && std::ranges::all_of(filter->predicates, total_filter)) {
      continue;
    }
    context = context.ForInput(*parent.node);
  }
  return context.CanMove();
}

// An empty membership build can skip its probe. A nonempty superset can
// expose a checked argument or nested expression on that probe. Without
// a retry, keep both keys and per-group state fixed width.
bool CanAdmitExtraGroups(const GroupAggregateNode& group, const LogicalNodePtr& probe,
                         const Spine& spine, std::span<const Ancestor> above) {
  const auto variable_key = [](const BoundColumn& key) {
    return key.type == LogicalType::kVarchar;
  };
  const auto unsafe = [](const AggregateCall& call) {
    return CanFailOnGroup(call) || OrderSensitiveAggregate(call) ||
           call.kind == AggKind::kSingleValue || call.kind == AggKind::kCountDistinct ||
           call.type == LogicalType::kVarchar;
  };
  return std::ranges::none_of(group.keys, variable_key) &&
         std::ranges::none_of(group.aggregates, unsafe) && CanRebatchGroups(above) &&
         std::ranges::all_of(
             spine.steps,
             [](const Step& step) { return CanSkipScalarItem(step, InnerCheck::kExtraGroups); }) &&
         FirstUnsafeInnerNode(probe, InnerCheck::kExtraGroups) == nullptr;
}

bool CanCloneGroupedProbe(const LogicalNodePtr& probe) {
  const auto* group = std::get_if<GroupAggregateNode>(probe.get());
  if (group == nullptr) {
    return false;
  }
  auto input = group->input;
  while (std::holds_alternative<FilterNode>(*input) ||
         std::holds_alternative<ComputeNode>(*input) ||
         std::holds_alternative<ProjectNode>(*input)) {
    input = InputsOf(*input).front();
  }
  return std::holds_alternative<ScanNode>(*input);
}

// If the child reads the middle group key that was already restricted, reuse the small
// binding source. Cloning the middle group instead repeats all the earlier reductions.
LogicalNodePtr RestrictNestedGroupInput(const Correlation& correlation, LogicalNodePtr input,
                                        const Representatives& representatives,
                                        const Equivalences& equivalences) {
  const auto* group = std::get_if<GroupAggregateNode>(correlation.join.left.get());
  const auto* semi = group == nullptr ? nullptr : std::get_if<JoinNode>(group->input.get());
  if (semi == nullptr || semi->kind != JoinKind::kSemi || semi->keys.size() != 1) {
    return input;
  }
  const JoinKey& binding = semi->keys.front();
  const auto key = std::ranges::find(group->keys, binding.left.id, &BoundColumn::id);
  if (key == group->keys.end()) {
    return input;
  }
  const ColumnId grouped_id = group->key_ids.at(Narrow<std::size_t>(key - group->keys.begin()));
  const auto inner = representatives.of.find(grouped_id);
  if (inner == representatives.of.end()) {
    return input;
  }
  auto described = equivalences.described;
  described.insert_or_assign(binding.right.id, binding.right);
  std::set<ColumnId> null_equal;
  if (binding.null_equal && representatives.null_equal.contains(grouped_id)) {
    null_equal.insert(binding.right.id);
  }
  DependentJoinNode child = correlation.join;
  child.left = semi->right;
  return RestrictToTheOuterKeys(std::move(input), child, {{binding.right.id, inner->second}},
                                null_equal, described, JoinBack::kLeft, correlation.last_id,
                                correlation.build_side_ratio, correlation.trace,
                                correlation.origin);
}

// Value mode's rewrite (ADR 0023's Path 2; the formalization's Lemmas 4.14 and 4.2): each outer
// column is replaced by its representative, so the correlated conjuncts read inner columns only and
// stay below the aggregation; an equality that became c = c is dropped. The static aggregate groups
// by the representatives, and the one-row dependent join becomes a join with one key per outer
// column the subquery reads. Decision 20's proof picks the join back (decision 21): INNER where the
// comparison over the value rejects its empty value, the maps rebuilt above the group; LEFT
// otherwise, the maps rebuilt above the join so that an outer row with no group computes them over
// the empty values, and a count read there through COALESCE(c, 0).
//
//   Filter o.v <= s                      Filter o.v <= s
//     DependentJoin one-row                Join inner  keys o.k = <key of t.k>
//       Scan o                               Scan o
//       Aggregate m := max(t.x)              GroupAggregate keys t.k  m := max(t.x)
//         Filter t.k = o.k                     Scan t
//           Scan t
//
//   Filter n = 0                         Filter n = 0
//     DependentJoin one-row                Compute n := COALESCE(n', 0)
//       Scan o                               Join LEFT build=right  keys o.k = <key of t.k>
//       Aggregate n := count(*)                Scan o
//         Filter t.k = o.k                     GroupAggregate keys t.k  n' := count(*)
//           Scan t                               Scan t
arrow::Result<Rewritten> ValueJoin(const Correlation& correlation, const Spine& spine,
                                   bool computed_keys, const ExprPtr& outer_condition,
                                   Equivalences* enabled) {
  const DependentJoinNode& join = correlation.join;
  ColumnId& last_id = correlation.last_id;
  std::map<ColumnId, EmptyValue> values;
  ARROW_RETURN_NOT_OK(CheckStatic(correlation, spine, values));
  ARROW_ASSIGN_OR_RAISE(Equivalences equivalences, EquivalencesOf(correlation, spine));
  LogicalNodePtr right = spine.below;
  const bool try_domain = correlation.mode == Mode::kValue && outer_condition == nullptr;
  auto resolved = spine.independent_having
                      ? arrow::Result<Representatives>(Representatives{})
                      : RepresentativesOf(correlation, spine, equivalences,
                                          try_domain ? &right : nullptr, enabled);
  if (!resolved.ok() && try_domain && spine.filter != nullptr) {
    correlation.Record("rollback", TraceOutcome::kRejected, "normalize_scalar_keys");
    return NormalizeScalarCorrelation(correlation, spine, resolved.status(), equivalences,
                                      computed_keys);
  }
  ARROW_ASSIGN_OR_RAISE(const Representatives representatives, std::move(resolved));
  const bool has_domain = right != spine.below;
  // Decision 20's proof, over the values the subquery appends: INNER only where the reader of each
  // value rejects its empty value, LEFT otherwise (decision 21).
  const bool outer_maps = std::ranges::any_of(spine.steps, [&](const Step& step) {
    if (step.role != Role::kMap) {
      return false;
    }
    if (const auto* project = std::get_if<ProjectNode>(step.node.get())) {
      return std::ranges::any_of(project->columns, [&](const BoundColumn& column) {
        return correlation.outer.contains(column.id);
      });
    }
    return std::ranges::any_of(std::get<ComputeNode>(*step.node).exprs, [&](const ExprPtr& expr) {
      return SidesOf(*expr, correlation.outer).outer;
    });
  });
  std::map<ColumnId, EmptyValue> appended;
  for (const ColumnId id : OutputIds(*join.right)) {
    const auto it = values.find(id);
    appended.insert_or_assign(id, it == values.end() ? EmptyValue() : it->second);
  }
  // An empty outer relation needs no padding. Build that side so the grouped input never opens.
  const bool guarded = outer_condition != nullptr;
  const bool empty_outer = (computed_keys || guarded) && ReadsEmptyScan(join.left);
  auto* trace = correlation.trace;
  const auto proof_id = !empty_outer && trace != nullptr && trace->WantsDecision("empty_proof")
                            ? trace->NodeId(correlation.origin)
                            : 0;
  const JoinBack proof =
      empty_outer ? JoinBack::kInner : ProveJoinBack(correlation.above, appended, trace, proof_id);
  JoinBack join_back = proof;
  if ((outer_maps || spine.independent_having) && !empty_outer) {
    // The selected expression needs the actual outer row, including for an empty group.
    join_back = JoinBack::kLeft;
  }
  if (!empty_outer && guarded && join_back == JoinBack::kInner &&
      !std::ranges::all_of(spine.steps, [](const Step& step) {
        return CanSkipScalarItem(step, InnerCheck::kGuarded);
      })) {
    join_back = JoinBack::kLeft;
  }
  // Grouping can visit keys that no outer row reads. A checked aggregate requires an
  // exact restriction to enabled keys before its argument or state is evaluated.
  bool needs_enabled_keys = false;
  if (computed_keys || guarded) {
    for (const Step& step : spine.steps) {
      const auto* compute = std::get_if<ComputeNode>(step.node.get());
      const auto* aggregate = std::get_if<AggregateNode>(step.node.get());
      const bool checked_input =
          compute != nullptr &&
          (step.role == Role::kArguments || (!guarded && join_back == JoinBack::kInner)) &&
          std::ranges::any_of(compute->exprs, [&](const ExprPtr& expr) {
            return guarded ? !CanEvaluateOnUnmatchedRow(*expr, compute->input)
                           : !CanPrecomputeScalarKey(*expr, compute->input);
          });
      if (checked_input ||
          (aggregate != nullptr && std::ranges::any_of(aggregate->aggregates, CanFailOnGroup))) {
        if (!guarded) {
          return correlation.Refuse(
              "checked_aggregate_computed_key",
              "with a computed key and a potentially failing aggregate expression");
        }
        needs_enabled_keys = true;
      }
    }
    if (std::ranges::any_of(equivalences.kept, [&](const Expr* expr) {
          return guarded ? !CanEvaluateOnUnmatchedRow(*expr, right) : !SafeBeforeMembership(*expr);
        })) {
      return correlation.Refuse("unsafe_scalar_predicate",
                                "with a potentially failing scalar correlation predicate");
    }
  }
  if (correlation.trace != nullptr && correlation.trace->WantsDecision("join_back")) {
    std::string_view reason =
        proof == JoinBack::kInner ? "rejects_empty_value" : "preserve_empty_value";
    if (empty_outer) {
      reason = "empty_outer";
    } else if (outer_maps || spine.independent_having) {
      reason = "needs_outer_row";
    } else if (join_back != proof) {
      reason = "unsafe_empty_scalar";
    }
    correlation.trace->Decision("unnest", "join_back", TraceOutcome::kApplied, reason,
                                {{"node_id", correlation.trace->NodeId(correlation.origin)},
                                 {"inner", join_back == JoinBack::kInner},
                                 {"domain", has_domain},
                                 {"enabled_keys", needs_enabled_keys},
                                 {"values", appended.size()}});
  }
  if (correlation.report != nullptr) {
    correlation.report->join_backs.push_back({.span = join.span, .join_back = join_back});
  }
  const std::map<ColumnId, ColumnId>& equivalent = representatives.of;
  const std::map<ColumnId, BoundColumn>& described = equivalences.described;

  // The static aggregate's keys, allocated first: the representatives, distinct, in the map's
  // order, each output as a new column that the join's key then reads.
  const AggregateNode* aggregate = nullptr;
  for (const Step& step : spine.steps) {
    if (step.role == Role::kStatic) {
      aggregate = &std::get<AggregateNode>(*step.node);
    }
  }
  ANTB1_CHECK(aggregate != nullptr);
  std::vector<ColumnId> group;
  for (const auto& [id, equiv] : equivalent) {
    if (std::ranges::find(group, equiv) == group.end()) {
      group.push_back(equiv);
    }
  }
  GroupAggregateNode grouped{.input = nullptr,
                             .keys = {},
                             .key_ids = {},
                             .aggregates = aggregate->aggregates,
                             .span = aggregate->span};
  std::map<ColumnId, ColumnId> key_of;  // the inner column -> the GroupAggregate's output for it
  for (const ColumnId id : group) {
    const auto column = described.find(id);
    if (column == described.end()) {
      return correlation.Refuse("unknown_correlation_key",
                                "whose correlated key the pass cannot name");
    }
    grouped.keys.push_back(column->second);
    grouped.key_ids.push_back(ColumnId{std::to_underlying(last_id) + 1});
    last_id = grouped.key_ids.back();
    key_of.emplace(id, grouped.key_ids.back());
  }
  // Under a HAVING the subquery's value is CASE WHEN having THEN item END, which needs a column of
  // its own wherever the value the join appends is defined below the HAVING -- by the aggregate, as
  // `SELECT COUNT(*) ... HAVING ...` appends its call, or passed through the select list. Such an
  // id is renamed: whatever defined it defines a fresh one, which everything below reads, and the
  // id the join appends becomes the CASE over the fresh one, above the HAVING.
  const bool having =
      std::ranges::any_of(spine.steps, [](const Step& step) { return step.role == Role::kHaving; });
  std::map<ColumnId, ColumnId> renamed;
  std::map<ColumnId, std::pair<LogicalType, std::string>> typed;  // each renamed id's type, name
  if (const std::optional<std::set<ColumnId>> above = IdsAboveHaving(spine); above.has_value()) {
    for (const AggregateCall& call : aggregate->aggregates) {
      typed.insert_or_assign(call.id, std::pair{call.type, NameOfCall(call, spine)});
    }
    for (const Step& step : spine.steps) {
      if (const auto* compute = std::get_if<ComputeNode>(step.node.get());
          compute != nullptr && step.role == Role::kMap) {
        for (std::size_t i = 0; i < compute->ids.size(); ++i) {
          typed.insert_or_assign(compute->ids[i],
                                 std::pair{compute->exprs[i]->type, compute->exprs[i]->name});
        }
      }
    }
    for (const ColumnId id : OutputIds(*join.right)) {
      if (!above->contains(id) && typed.contains(id)) {
        renamed.emplace(id, ColumnId{std::to_underlying(last_id) + 1});
        last_id = renamed.at(id);
      }
    }
  }
  const auto rename = [&renamed](ColumnId id) {
    const auto it = renamed.find(id);
    return it == renamed.end() ? id : it->second;
  };
  for (AggregateCall& call : grouped.aggregates) {
    call.id = rename(call.id);
  }
  // An absent group needs its empty aggregate value. A disabled binding needs that same
  // value even if another outer row with the same key enabled the group.
  std::vector<std::pair<AggregateCall, ColumnId>> empty_defaults;
  if (join_back == JoinBack::kLeft && !spine.independent_having) {
    for (AggregateCall& call : grouped.aggregates) {
      if (const EmptyValue empty = EmptyValueOf(call);
          guarded || (empty.has_value() && !IsNull(empty))) {
        empty_defaults.emplace_back(call, ColumnId{std::to_underlying(last_id) + 1});
        last_id = empty_defaults.back().second;
        call.id = last_id;
      }
    }
  }

  // The substitution: every outer id an expression reads becomes its representative's. MapColumns
  // keeps each expression's name, so the outer names stay printed.
  const auto substitute = [&equivalent](const ExprPtr& expr) {
    return MapColumns(expr, [&equivalent](ColumnExpr column) {
      const auto it = equivalent.find(column.id);
      if (it != equivalent.end()) {
        column.id = it->second;
      }
      return column;
    });
  };
  // Bottom-up: the kept conjuncts over the terminal, then the steps.
  bool restricted = has_domain;
  if (const auto* unsafe =
          (computed_keys || guarded) ? FirstUnsafeInnerNode(spine.below, guarded) : nullptr) {
    if (guarded || empty_outer || has_domain || !equivalences.kept.empty() ||
        !ConsumesAllBindings(correlation.above)) {
      return correlation.Refuse("unsafe_derived_input", "with a potentially failing derived input");
    }
    ARROW_ASSIGN_OR_RAISE(
        right, GuardDerivedProjection(correlation, right, unsafe, representatives, equivalences));
    restricted = true;
  }
  const bool prefilter =
      !needs_enabled_keys && guarded && join_back == JoinBack::kLeft &&
      RestrictSelectiveBindings(join.left, *outer_condition, right, group, correlation.trace);
  if (needs_enabled_keys || prefilter) {
    if (needs_enabled_keys && !ConsumesAllBindings(correlation.above, OutputIds(*join.right))) {
      return correlation.Refuse("missing_enabled_binding",
                                "whose checked aggregate needs every enabled binding");
    }
    std::map<ColumnId, BoundColumn> carried;
    for (const auto& [outer, inner] : equivalent) {
      carried.emplace(outer, described.at(inner));
    }
    ARROW_ASSIGN_OR_RAISE(right, RestrictBindingInput(correlation, right, carried, representatives,
                                                      equivalences, outer_condition, prefilter));
    restricted |= needs_enabled_keys;
  }
  if (Traits(join.kind).single_match &&
      std::ranges::any_of(equivalences.kept,
                          [](const Expr* expr) { return !SafeBeforeMembership(*expr); })) {
    std::map<ColumnId, BoundColumn> carried;
    for (const auto& [outer, inner] : equivalent) {
      carried.emplace(outer, described.at(inner));
    }
    ARROW_ASSIGN_OR_RAISE(right, FilterBindingRows(correlation, spine, representatives,
                                                   equivalences, carried, right, restricted));
  } else if (!equivalences.kept.empty()) {
    std::vector<ExprPtr> exprs;
    std::vector<ColumnId> ids;
    std::vector<Predicate> predicates;
    for (const Expr* expr : equivalences.kept) {
      exprs.push_back(substitute(std::make_shared<const Expr>(*expr)));
      ids.push_back(ColumnId{std::to_underlying(last_id) + 1});
      last_id = ids.back();
      predicates.push_back(Predicate{.kind = Predicate::Kind::kIsTrue,
                                     .column = BoundColumn{.id = ids.back(),
                                                           .name = exprs.back()->name,
                                                           .type = LogicalType::kBoolean},
                                     .span = spine.filter->span});
    }
    right = Make(ComputeNode{
        .input = std::move(right), .exprs = exprs, .ids = ids, .span = spine.computed->span});
    right = Make(FilterNode{
        .input = std::move(right), .predicates = predicates, .span = spine.filter->span});
  }
  // The keys as the join will name them, taken before `grouped` is moved into its node.
  const std::vector<BoundColumn> group_keys = grouped.keys;
  // The steps above the static aggregate, bottom-up, where they are rebuilt rather than re-made
  // over the group: above a LEFT join back, and wherever a HAVING is a CASE over them.
  const bool rebuilt =
      guarded || outer_maps || join_back == JoinBack::kLeft || having ||
      std::ranges::any_of(spine.steps, [](const Step& step) { return step.role == Role::kJoin; });
  std::vector<const Step*> maps;
  for (const Step& step : std::ranges::reverse_view(spine.steps)) {
    switch (step.role) {
      case Role::kArguments: {
        ComputeNode args = std::get<ComputeNode>(*step.node);
        for (ExprPtr& expr : args.exprs) {
          expr = substitute(expr);
        }
        args.input = std::move(right);
        right = Make(std::move(args));
        break;
      }
      case Role::kInputFilter:
        right = WithInputs(*step.node, {std::move(right)});
        break;
      case Role::kStatic: {
        if (spine.independent_having) {
          right = Make(AggregateNode{
              .input = std::move(right), .aggregates = grouped.aggregates, .span = grouped.span});
          break;
        }
        GroupAggregateNode node = grouped;  // the one static step
        if (representatives.independent_count) {
          auto& call = node.aggregates.front();
          call.kind = AggKind::kMax;
          call.arg = representatives.independent_count;
        }
        if (!restricted && !prefilter) {
          // A group over one scan and its local filters and maps has no earlier reduction to copy.
          if (!correlation.in_nested_scalar_build || CanCloneGroupedProbe(join.left)) {
            const bool allow_extra_groups =
                join_back == JoinBack::kInner && !guarded && !having && !outer_maps &&
                CanAdmitExtraGroups(node, right, spine, correlation.above);
            right = RestrictToTheOuterKeys(std::move(right), join, equivalent,
                                           representatives.null_equal, described, join_back,
                                           last_id, correlation.build_side_ratio, correlation.trace,
                                           correlation.origin, allow_extra_groups);
          } else {
            correlation.Record("key_restriction", TraceOutcome::kSkipped,
                               "avoid_nested_probe_clone");
            right = RestrictNestedGroupInput(correlation, std::move(right), representatives,
                                             equivalences);
          }
        }
        node.input = std::move(right);
        right = Make(std::move(node));
        break;
      }
      case Role::kHaving:
      case Role::kJoin:
        ANTB1_CHECK(rebuilt);
        maps.push_back(&step);
        break;
      case Role::kMap: {
        if (rebuilt) {
          maps.push_back(&step);
          break;
        }
        // A Compute passes its input's columns through, but a Project outputs only its own, so the
        // group's key columns are added to it: the join above reads them, and without them its key
        // would name a column its input does not output, which ResolvePositions turns into an
        // abort.
        const auto* project = std::get_if<ProjectNode>(step.node.get());
        if (project == nullptr) {
          right = WithInputs(*step.node, {std::move(right)});
          break;
        }
        ProjectNode out = *project;
        out.input = std::move(right);
        for (const ColumnId id : group) {
          BoundColumn column =
              group_keys[Narrow<std::size_t>(std::ranges::find(group, id) - group.begin())];
          column.id = key_of.at(id);
          out.ids.push_back(column.id);
          out.columns.push_back(std::move(column));
          if (!out.constants.empty()) {
            out.constants.emplace_back(std::nullopt);
          }
        }
        right = Make(std::move(out));
        break;
      }
      case Role::kNestedScalar:
        if (spine.independent_having) {
          maps.push_back(&step);
          break;
        }
        if (has_domain && EnclosingInputSubquery(correlation, spine) != nullptr) {
          break;
        }
        return correlation.RefuseShape("nested_scalar_without_domain");
      case Role::kDropped:
      case Role::kGroup:
      case Role::kSets:
      case Role::kLimit:
        ANTB1_CHECK(false);  // lift mode's only
        break;
    }
  }

  // One key per outer column, the outer column equal to the group's output for its representative.
  std::vector<JoinKey> keys;
  std::vector<ExprPtr> binding_residual;
  for (const auto& [id, equiv] : equivalent) {
    const auto outer_column = described.find(id);
    if (outer_column == described.end()) {
      return correlation.Refuse("unknown_correlation_key",
                                "whose correlated key the pass cannot name");
    }
    BoundColumn key = outer_column->second;
    BoundColumn group_key =
        group_keys[Narrow<std::size_t>(std::ranges::find(group, equiv) - group.begin())];
    group_key.id = key_of.at(equiv);
    if (key.type != group_key.type) {
      return correlation.Refuse("conflicting_key_types", "whose correlated key has two types");
    }
    if (key.type == LogicalType::kDouble) {
      const BoundColumn left_operand{.index = 0, .name = key.name, .type = key.type};
      const BoundColumn right_operand{.index = 1, .name = group_key.name, .type = group_key.type};
      binding_residual.push_back(std::make_shared<const Expr>(
          Expr{.node = PredicateExpr{.predicate = {.kind = Predicate::Kind::kIsNotDistinct,
                                                   .column = left_operand,
                                                   .other = right_operand},
                                     .operands = {ColumnValue(key), ColumnValue(group_key)}},
               .type = LogicalType::kBoolean,
               .name = "IS NOT DISTINCT FROM"}));
      continue;
    }
    keys.push_back(JoinKey{.left = std::move(key),
                           .right = std::move(group_key),
                           .null_equal = representatives.null_equal.contains(id)});
  }
  // The join's estimate is its left input's rows: the keys above are exactly the aggregate's group
  // keys, which a group by makes unique, so each outer row matches at most one group and the join
  // cannot multiply its left input (nor, LEFT, drop one). That is an upper bound rather than a
  // count of the groups, which nothing estimates -- but leaving it unknown left every join above
  // this rewrite reading its own left input as unknown, which is what kept a lopsided join building
  // on the wrong side (ADR 0026).
  // The steps above the static aggregate over `top`, bottom-up: a Compute as it was, a HAVING as a
  // Compute of its condition, which the maps above it then read as CASE WHEN condition THEN value
  // END, and the select list's Project as a Compute that defines its ids, since the join reads
  // columns past it. A constant item keeps its value, COALESCE(SUM(x), 0) its default.
  // A column for a HAVING folded to FALSE to read: NULL or not, a CASE takes it as not true.
  BoundColumn any_key;
  if (spine.independent_having) {
    const auto& call = grouped.aggregates.front();
    any_key = BoundColumn{.id = call.id, .name = NameOfCall(call, spine), .type = call.type};
  } else {
    any_key = group_keys.front();
    any_key.id = key_of.at(group.front());
  }
  const auto rename_reads = [&rename, &renamed](const ExprPtr& expr) {
    if (renamed.empty()) {
      return expr;
    }
    return MapColumns(expr, [&rename](ColumnExpr column) {
      column.id = rename(column.id);
      return column;
    });
  };
  const auto rebuild = [&maps, &last_id, &any_key, &rename, &rename_reads, &renamed,
                        &typed](LogicalNodePtr top) {
    std::optional<BoundColumn> guard;  // the HAVING clauses below, once there is one
    std::set<ColumnId> defined;        // the renamed ids the select list defines
    const auto apply_having = [&guard](ExprPtr expr) -> ExprPtr {
      if (!guard.has_value()) {
        return expr;
      }
      const LogicalType type = expr->type;
      std::string name = expr->name;
      return std::make_shared<const Expr>(
          Expr{.node = CaseExpr{.whens = {std::make_shared<const Expr>(
                                    Expr{.node = ColumnExpr{.index = 0, .id = guard->id},
                                         .type = LogicalType::kBoolean,
                                         .name = guard->name})},
                                .thens = {std::move(expr)},
                                .otherwise = nullptr},
               .type = type,
               .name = std::move(name)});
    };
    for (const Step* step : maps) {
      if (step->role == Role::kNestedScalar) {
        DependentJoinNode out = std::get<DependentJoinNode>(*step->node);
        out.left = std::move(top);
        top = Make(std::move(out));
        continue;
      }
      if (step->role == Role::kJoin) {
        JoinNode out = std::get<JoinNode>(*step->node);
        out.left = std::move(top);
        // A HAVING mark can probe a selected aggregate under its fresh, ungated ID.
        for (JoinKey& key : out.keys) {
          key.left.id = rename(key.left.id);
        }
        for (ExprPtr& expr : out.residual) {
          expr = rename_reads(expr);
        }
        top = Make(std::move(out));
        continue;
      }
      if (step->role == Role::kHaving) {
        const auto& filter = std::get<FilterNode>(*step->node);
        std::vector<ExprPtr> conditions;
        if (guard.has_value()) {
          conditions.push_back(
              std::make_shared<const Expr>(Expr{.node = ColumnExpr{.index = 0, .id = guard->id},
                                                .type = LogicalType::kBoolean,
                                                .name = guard->name}));
        }
        for (Predicate predicate : filter.predicates) {
          for (std::optional<BoundColumn>* column : {&predicate.column, &predicate.other}) {
            if (column->has_value()) {
              (*column)->id = rename((*column)->id);
            }
          }
          conditions.push_back(ConditionOf(predicate, any_key));
        }
        Expr condition =
            conditions.size() == 1
                ? *conditions.front()
                : Expr{.node = BoolExpr{.op = BoolOp::kAnd, .args = std::move(conditions)},
                       .type = LogicalType::kBoolean,
                       .name = ""};
        condition.name = "HAVING";  // EXPLAIN's name for the condition's column
        guard = BoundColumn{.id = ColumnId{std::to_underlying(last_id) + 1},
                            .name = condition.name,
                            .type = LogicalType::kBoolean};
        last_id = guard->id;
        top = Make(ComputeNode{.input = std::move(top),
                               .exprs = {std::make_shared<const Expr>(std::move(condition))},
                               .ids = {guard->id},
                               .span = filter.span});
        continue;
      }
      if (const auto* compute = std::get_if<ComputeNode>(step->node.get())) {
        ComputeNode out = *compute;
        out.input = std::move(top);
        for (ExprPtr& expr : out.exprs) {
          expr = apply_having(rename_reads(expr));
        }
        for (ColumnId& id : out.ids) {
          id = rename(id);
        }
        top = Make(std::move(out));
        continue;
      }
      const auto& project = std::get<ProjectNode>(*step->node);
      ComputeNode items{.input = std::move(top), .exprs = {}, .ids = {}, .span = project.span};
      for (std::size_t i = 0; i < project.ids.size() && i < project.columns.size(); ++i) {
        const std::optional<Constant>* constant =
            i < project.constants.size() && project.constants[i].has_value() ? &project.constants[i]
                                                                             : nullptr;
        const BoundColumn& column = project.columns[i];
        if (constant == nullptr && rename(column.id) == project.ids[i]) {
          continue;  // passed through, and no HAVING guards it: defined below already
        }
        items.exprs.push_back(apply_having(std::make_shared<const Expr>(
            constant != nullptr
                ? Expr{.node = ConstantExpr{.value = **constant},
                       .type = (*constant)->type,
                       .name = column.name.empty() ? ToString(**constant) : column.name}
                : Expr{.node = ColumnExpr{.index = 0, .id = rename(column.id)},
                       .type = column.type,
                       .name = column.name})));
        items.ids.push_back(project.ids[i]);
        defined.insert(project.ids[i]);
      }
      top = items.exprs.empty() ? std::move(items.input) : Make(std::move(items));
    }
    // A value the join appends that no select list defines: the CASE over its fresh id, over the
    // last HAVING.
    ComputeNode guarded_values{.input = std::move(top), .exprs = {}, .ids = {}, .span = {}};
    for (const auto& [id, fresh] : renamed) {
      if (defined.contains(id)) {
        continue;
      }
      const auto& [type, name] = typed.at(id);
      guarded_values.exprs.push_back(apply_having(std::make_shared<const Expr>(
          Expr{.node = ColumnExpr{.index = 0, .id = fresh}, .type = type, .name = name})));
      guarded_values.ids.push_back(id);
    }
    return guarded_values.exprs.empty() ? std::move(guarded_values.input)
                                        : Make(std::move(guarded_values));
  };

  const LogicalNodePtr& probe =
      representatives.computed_probe == nullptr ? join.left : representatives.computed_probe;
  const std::optional<int64_t> left_rows = EstimateRows(*probe, correlation.trace);
  if (join_back == JoinBack::kInner) {
    if (rebuilt && !guarded && !outer_maps) {
      // Over the group: a HAVING's CASE reads it as it is, and a one-row join moves up with the
      // maps, which a Project's single input cannot carry.
      right = rebuild(std::move(right));
    }
    // An inner join, so either side may build: the aggregate it puts on the right is often far
    // larger than the outer rows that probe it (ADR 0026).
    const std::optional<int64_t> right_rows = EstimateRows(*right, correlation.trace);
    LogicalNodePtr out = Make(JoinNode{
        .kind = JoinKind::kInner,
        .left = guarded ? FilterOnExpression(probe, outer_condition, last_id, join.span) : probe,
        .right = right,
        .keys = std::move(keys),
        .residual = std::move(binding_residual),
        .build = empty_outer ? BuildSide::kLeft
                             : ChooseBuildSide(left_rows, right_rows, correlation.build_side_ratio,
                                               correlation.trace),
        .estimate = left_rows,
        .span = join.span});
    if (guarded || outer_maps) {
      out = rebuild(std::move(out));
    }
    return Rewritten{.node = std::move(out), .right = std::move(right)};
  }
  // Start with a right build. A grouped COUNT can later share an exact outer build
  // once the optimizer has saved this direction for a memory retry.
  LogicalNodePtr top =
      Make(JoinNode{.kind = spine.independent_having ? JoinKind::kOneRow : JoinKind::kLeft,
                    .left = probe,
                    .right = right,
                    .keys = std::move(keys),
                    .residual = std::move(binding_residual),
                    .build = BuildSide::kRight,
                    .estimate = left_rows,
                    .span = join.span});
  if (!empty_defaults.empty()) {
    ComputeNode defaults{.input = std::move(top), .exprs = {}, .ids = {}, .span = aggregate->span};
    for (const auto& [call, fresh] : empty_defaults) {
      const Constant empty =
          EmptyValueOf(call).value_or(Constant{.type = call.type, .value = std::monostate{}});
      const ExprPtr fallback = std::make_shared<const Expr>(
          Expr{.node = ConstantExpr{.value = empty}, .type = call.type, .name = ToString(empty)});
      ExprPtr value =
          ColumnValue(BoundColumn{.id = fresh, .name = NameOfCall(call, spine), .type = call.type});
      if (!std::holds_alternative<std::monostate>(empty.value)) {
        value = std::make_shared<const Expr>(
            Expr{.node = CaseExpr{.whens = {nullptr}, .thens = {value}, .otherwise = fallback},
                 .type = call.type,
                 .name = std::format("COALESCE({}, {})", value->name, fallback->name)});
      }
      if (guarded) {
        value = std::make_shared<const Expr>(Expr{
            .node = CaseExpr{.whens = {outer_condition}, .thens = {value}, .otherwise = fallback},
            .type = call.type,
            .name = std::format("CASE WHEN {} THEN {} ELSE {} END", outer_condition->name,
                                value->name, fallback->name)});
      }
      defaults.exprs.push_back(std::move(value));
      defaults.ids.push_back(call.id);
    }
    top = Make(std::move(defaults));
  }
  return Rewritten{.node = rebuild(std::move(top)), .right = std::move(right)};
}

// Append a mark or filter on the same value. EXISTS is two-valued, whereas membership
// of the one row of a static aggregate can be UNKNOWN. A rejected HAVING row is absent.
LogicalNodePtr ExistenceValue(const Correlation& correlation, LogicalNodePtr input, ExprPtr value) {
  const DependentJoinNode& join = correlation.join;
  if (join.kind == JoinKind::kAnti) {
    value = std::make_shared<const Expr>(
        Expr{.node = BoolExpr{.op = BoolOp::kNot, .args = {std::move(value)}},
             .type = LogicalType::kBoolean,
             .name = "NOT EXISTS"});
  }
  const ColumnId id =
      join.mark != kNoColumnId ? join.mark : ColumnId{std::to_underlying(correlation.last_id) + 1};
  if (join.mark == kNoColumnId) {
    correlation.last_id = id;
  }
  LogicalNodePtr out = Make(ComputeNode{
      .input = std::move(input), .exprs = {std::move(value)}, .ids = {id}, .span = join.span});
  if (join.mark == kNoColumnId) {
    out = Make(FilterNode{
        .input = std::move(out),
        .predicates = {Predicate{
            .kind = Predicate::Kind::kIsTrue,
            .column = BoundColumn{.id = id, .name = "EXISTS", .type = LogicalType::kBoolean}}},
        .span = join.span});
  }
  return out;
}

LogicalNodePtr FixedExistence(const Correlation& correlation, bool exists) {
  const BoundColumn column{.name = "1", .type = LogicalType::kInteger};
  const ExprPtr one = std::make_shared<const Expr>(Expr{
      .node = ConstantExpr{.value = Constant{.type = LogicalType::kInteger, .value = Int128{1}}},
      .type = LogicalType::kInteger,
      .name = "1"});
  const ExprPtr value = std::make_shared<const Expr>(
      Expr{.node = PredicateExpr{.predicate = Predicate{.kind = exists ? Predicate::Kind::kIsNotNull
                                                                       : Predicate::Kind::kIsNull,
                                                        .column = column},
                                 .operands = {one}},
           .type = LogicalType::kBoolean,
           .name = "EXISTS"});
  return ExistenceValue(correlation, correlation.join.left, value);
}

LogicalNodePtr EmptyExistence(const Correlation& correlation) {
  return FixedExistence(correlation, false);
}

// Normalize the operators above a block's static aggregate. DISTINCT and
// ORDER BY cannot change its one row per binding, including after GROUP BY ().
// A static aggregate has a row even over empty input. Its HAVING's IN/NOT IN must
// therefore be decided after the empty-value join back, as a mark followed by a
// HAVING condition, rather than filtering away an outer row before EXISTS reads it.
LogicalNodePtr StaticBlockInput(const LogicalNodePtr& node, ColumnId* having_mark_id = nullptr) {
  if (std::holds_alternative<AggregateNode>(*node)) {
    return node;
  }
  std::vector<LogicalNodePtr> inputs = InputsOf(*node);
  if (inputs.empty()) {
    return node;
  }
  inputs.front() = StaticBlockInput(inputs.front(), having_mark_id);
  LogicalNodePtr rewritten = WithInputs(*node, std::move(inputs));
  if (const auto* sort = std::get_if<SortNode>(rewritten.get())) {
    return sort->input;
  }
  if (const auto* group = std::get_if<GroupAggregateNode>(rewritten.get());
      group != nullptr && group->aggregates.empty()) {
    return Make(ProjectNode{.input = group->input,
                            .columns = group->keys,
                            .constants = {},
                            .ids = group->key_ids,
                            .span = group->span});
  }
  if (having_mark_id == nullptr) {
    return rewritten;
  }
  ColumnId& last_id = *having_mark_id;
  const auto* join = std::get_if<JoinNode>(rewritten.get());
  if (join == nullptr || !Traits(join->kind).filters_left || !FreeVariables(*join->right).empty()) {
    return rewritten;
  }
  JoinNode marked = *join;
  marked.kind = join->kind == JoinKind::kNullAwareAnti ? JoinKind::kNullAwareMark : JoinKind::kMark;
  marked.mark = ColumnId{std::to_underlying(last_id) + 1};
  last_id = marked.mark;
  marked.build = BuildSide::kRight;
  BoundColumn condition{.id = marked.mark, .name = "HAVING", .type = LogicalType::kBoolean};
  LogicalNodePtr top = Make(std::move(marked));
  if (!Traits(join->kind).drops_unmatched_left) {
    const ExprPtr mark = std::make_shared<const Expr>(Expr{
        .node = ColumnExpr{.id = condition.id}, .type = condition.type, .name = condition.name});
    condition.id = ColumnId{std::to_underlying(last_id) + 1};
    last_id = condition.id;
    top = Make(ComputeNode{.input = std::move(top),
                           .exprs = {std::make_shared<const Expr>(
                               Expr{.node = BoolExpr{.op = BoolOp::kNot, .args = {mark}},
                                    .type = condition.type,
                                    .name = condition.name})},
                           .ids = {condition.id},
                           .span = join->span});
  }
  return Make(
      FilterNode{.input = std::move(top),
                 .predicates = {Predicate{.kind = Predicate::Kind::kIsTrue, .column = condition}},
                 .span = join->span});
}

// SQ8b's static aggregate uses the existing empty-value rule. Append a constant 1 instead of
// reading an aggregate result: HAVING changes it to NULL exactly when it rejects the aggregate's
// row. A NULL aggregate value itself says nothing about whether that row exists.
arrow::Result<Rewritten> StaticExistence(const Correlation& correlation,
                                         const LogicalNodePtr& input) {
  ColumnId& last_id = correlation.last_id;
  const ColumnId present{std::to_underlying(last_id) + 1};
  last_id = present;
  const BoundColumn column{.id = present, .name = "exists_row", .type = LogicalType::kInteger};
  DependentJoinNode scalar = correlation.join;
  scalar.kind = JoinKind::kOneRow;
  scalar.mark = kNoColumnId;
  scalar.membership.reset();
  std::vector<BoundColumn> columns;
  std::vector<std::optional<Constant>> constants;
  std::vector<ColumnId> ids;
  if (correlation.join.membership.has_value()) {
    columns.push_back(correlation.join.membership->right);
    constants.emplace_back(std::nullopt);
    ids.push_back(columns.back().id);
  }
  columns.push_back(BoundColumn{.index = -1, .name = column.name, .type = column.type});
  constants.emplace_back(Constant{.type = column.type, .value = Int128{1}});
  ids.push_back(present);
  scalar.right = Make(ProjectNode{.input = StaticBlockInput(input, &last_id),
                                  .columns = std::move(columns),
                                  .constants = std::move(constants),
                                  .ids = std::move(ids),
                                  .span = scalar.span});
  LogicalNodePtr declined;
  const std::optional<Spine> spine =
      Descend(Mode::kValue, scalar.right, &declined, correlation.outer, correlation.trace,
              correlation.origin, true);
  if (!spine.has_value()) {
    return correlation.RefuseShape("static_exists_descent_blocked");
  }
  const Correlation value{.join = scalar,
                          .mode = Mode::kLift,
                          .outer = correlation.outer,
                          .last_id = last_id,
                          .build_side_ratio = correlation.build_side_ratio,
                          .above = {},
                          .report = correlation.report,
                          .trace = correlation.trace,
                          .origin = correlation.origin,
                          .in_nested_scalar_build = correlation.in_nested_scalar_build};
  Spine bounded = *spine;
  const bool risky_arguments = std::ranges::any_of(spine->steps, [](const Step& step) {
    const auto* compute = std::get_if<ComputeNode>(step.node.get());
    return step.role == Role::kArguments && compute != nullptr &&
           std::ranges::any_of(compute->exprs,
                               [](const ExprPtr& expr) { return !SafeBeforeMembership(*expr); });
  });
  if (correlation.join.membership.has_value() && risky_arguments) {
    ARROW_ASSIGN_OR_RAISE(Equivalences equivalences, EquivalencesOf(value, bounded));
    ARROW_ASSIGN_OR_RAISE(const Representatives representatives,
                          RepresentativesOf(value, bounded, equivalences));
    std::map<ColumnId, BoundColumn> carried;
    for (const auto& [outer, inner] : representatives.of) {
      carried.emplace(outer, equivalences.described.at(inner));
    }
    ARROW_ASSIGN_OR_RAISE(bounded.below, RestrictBindingInput(correlation, bounded.below, carried,
                                                              representatives, equivalences));
  }
  ARROW_ASSIGN_OR_RAISE(Rewritten out, ValueJoin(value, bounded));
  const ExprPtr missing = std::make_shared<const Expr>(Expr{
      .node =
          PredicateExpr{
              .predicate = Predicate{.kind = Predicate::Kind::kIsNull, .column = column},
              .operands = {std::make_shared<const Expr>(Expr{
                  .node = ColumnExpr{.id = present}, .type = column.type, .name = column.name})}},
      .type = LogicalType::kBoolean,
      .name = "EXISTS"});
  ExprPtr exists =
      std::make_shared<const Expr>(Expr{.node = BoolExpr{.op = BoolOp::kNot, .args = {missing}},
                                        .type = LogicalType::kBoolean,
                                        .name = "EXISTS"});
  if (correlation.join.membership.has_value()) {
    exists = std::make_shared<const Expr>(
        Expr{.node = BoolExpr{.op = BoolOp::kAnd,
                              .args = {std::move(exists),
                                       MembershipMatch(*correlation.join.membership,
                                                       correlation.join.kind == JoinKind::kAnti)}},
             .type = LogicalType::kBoolean,
             .name = "IN row match"});
  }
  out.node = ExistenceValue(correlation, std::move(out.node), exists);
  return out;
}

// A partitioned build can evaluate extra groups, so a nested loop over two
// independent inputs can multiply work even for one outer binding.
bool HasKeylessPairJoin(const LogicalNodePtr& node) {
  if (const auto* join = std::get_if<JoinNode>(node.get());
      join != nullptr && join->keys.empty() && Traits(join->kind).nested_loop) {
    return true;
  }
  return std::ranges::any_of(InputsOf(*node), HasKeylessPairJoin);
}

// Group keys and aggregate arguments remain live without a sort. Trace the
// sort's own columns through the maps above grouping to keep checked expressions.
bool BindingSortNeedsEvaluation(const SortNode& sort, std::span<const BoundColumn> projected) {
  std::vector<ColumnId> reads;
  for (const SortKey& key : sort.keys) {
    if (std::ranges::find(projected, key.column.id, &BoundColumn::id) == projected.end()) {
      reads.push_back(key.column.id);
    }
  }
  auto input = sort.input;
  while (!reads.empty()) {
    if (const auto* compute = std::get_if<ComputeNode>(input.get())) {
      for (std::size_t i = 0; i < compute->ids.size(); ++i) {
        if (!std::ranges::contains(reads, compute->ids[i])) {
          continue;
        }
        const Expr& expr = *compute->exprs[i];
        if (!CanEvaluateOnUnmatchedRow(expr, compute->input)) {
          return true;
        }
        CollectColumnIds(expr, reads);
      }
      input = compute->input;
    } else if (const auto* filter = std::get_if<FilterNode>(input.get())) {
      input = filter->input;
    } else {
      return !std::holds_alternative<GroupAggregateNode>(*input);
    }
  }
  return false;
}

LogicalNodePtr EmptyScalarValue(const LogicalNodePtr& probe, const ProjectNode& project) {
  ComputeNode empty{.input = probe, .ids = project.ids, .span = project.span};
  for (const auto& column : project.columns) {
    empty.exprs.push_back(std::make_shared<const Expr>(
        Expr{.node = ConstantExpr{.value = {.type = column.type, .value = std::monostate{}}},
             .type = column.type,
             .name = column.name}));
  }
  return Make(std::move(empty));
}

struct OrderedScalarSlice {
  const LimitNode& limit;
  const SortNode& sort;

  bool IsUnbounded() const {
    return limit.offset == 0 && limit.limit == std::numeric_limits<int64_t>::max();
  }
};

LogicalNodePtr NumberAndSliceBindings(LogicalNodePtr input, const LimitNode& limit,
                                      std::vector<BoundColumn> partition_by,
                                      std::vector<SortKey> order_by, SourceSpan order_span,
                                      ColumnId id) {
  if (limit.limit == 0 || limit.offset == std::numeric_limits<int64_t>::max()) {
    return Make(LimitNode{.input = std::move(input), .limit = 0, .span = limit.span});
  }
  if (limit.offset == 0 && limit.limit == std::numeric_limits<int64_t>::max()) {
    return input;
  }
  const BoundColumn ordinal{.id = id, .name = "binding_row_number", .type = LogicalType::kBigInt};
  WindowCall call{.kind = WindowCall::Kind::kRowNumber,
                  .partition_by = std::move(partition_by),
                  .order_by = std::move(order_by),
                  .name = ordinal.name,
                  .id = id,
                  .span = limit.span,
                  .over_span = order_span};
  FilterNode filter{.input = Make(WindowNode{
                        .input = std::move(input), .calls = {std::move(call)}, .span = order_span}),
                    .span = limit.span};
  const auto add_bound = [&](CompareOp op, Int128 value) {
    filter.predicates.push_back({.kind = Predicate::Kind::kCompare,
                                 .column = ordinal,
                                 .op = op,
                                 .constant = {.type = ordinal.type, .value = value}});
  };
  if (limit.offset > 0) {
    add_bound(CompareOp::kGt, Int128{limit.offset});
  }
  if (limit.limit) {
    const Int128 upper = Int128{limit.offset} + *limit.limit;
    if (upper < std::numeric_limits<int64_t>::max()) {
      add_bound(CompareOp::kLe, upper);
    }
  }
  return Make(std::move(filter));
}

LogicalNodePtr NumberAndSliceBindings(LogicalNodePtr input, const OrderedScalarSlice& slice,
                                      const std::map<ColumnId, BoundColumn>& bindings,
                                      ColumnId id) {
  std::vector<BoundColumn> partition_by;
  for (const auto& [outer, column] : bindings) {
    if (!std::ranges::contains(partition_by, column.id, &BoundColumn::id)) {
      partition_by.push_back(column);
    }
  }
  auto order_by = slice.sort.keys;
  for (auto& key : order_by) {
    if (const auto representative = bindings.find(key.column.id);
        representative != bindings.end()) {
      key.column = representative->second;
    }
  }
  return NumberAndSliceBindings(std::move(input), slice.limit, std::move(partition_by),
                                std::move(order_by), slice.sort.span, id);
}

LogicalNodePtr RestrictSliceToBindingRange(const LogicalNodePtr& input,
                                           const Correlation& correlation,
                                           const std::map<ColumnId, BoundColumn>& bindings,
                                           const Representatives& representatives,
                                           int64_t inner_rows) {
  if (bindings.size() != 1) {
    return input;
  }
  const auto& [outer, column] = *bindings.begin();
  if (representatives.null_equal.contains(outer) || !IsInteger(column.type)) {
    return input;
  }
  const auto& probe = correlation.join.left;
  const auto domain = MembershipKeyDomain(
      probe, outer, EstimateRows(*probe, correlation.trace).value_or(0), correlation.trace);
  const auto inner = MembershipKeyDomain(input, column.id, inner_rows, correlation.trace);
  if (!domain.min || !domain.max || !RestrictionIsWorth(domain.values, inner.values)) {
    return input;
  }
  const auto type_range = RangeOf(column.type);
  const Int128 lower = std::clamp(*domain.min, type_range.min, type_range.max);
  const Int128 upper = std::clamp(*domain.max, type_range.min, type_range.max);
  // Exact key bounds remove whole partitions without replaying a probe whose rows
  // may repeat the same few bindings.
  return Make(FilterNode{.input = input,
                         .predicates = {{.kind = Predicate::Kind::kCompare,
                                         .column = column,
                                         .op = CompareOp::kGe,
                                         .constant = {.type = column.type, .value = lower}},
                                        {.kind = Predicate::Kind::kCompare,
                                         .column = column,
                                         .op = CompareOp::kLe,
                                         .constant = {.type = column.type, .value = upper}}},
                         .span = correlation.join.span});
}

// A grouped EXISTS (or an OFFSET) keeps its rows partitioned by the representatives, through
// every Project and aggregation. The correlation filter is substituted below them, so HAVING
// and DISTINCT operate on the same rows as a separately evaluated block for each outer binding.
arrow::Result<Rewritten> PartitionedBlock(const Correlation& correlation, const Spine& spine,
                                          const OrderedScalarSlice* slice = nullptr) {
  ColumnId& last_id = correlation.last_id;
  const auto fresh = [&last_id] {
    last_id = ColumnId{std::to_underlying(last_id) + 1};
    return last_id;
  };
  ARROW_ASSIGN_OR_RAISE(Equivalences equivalences, EquivalencesOf(correlation, spine));
  const bool single = Traits(correlation.join.kind).single_match;
  const auto* binding_group = BindingGroup(spine, correlation.outer);
  const bool grouped_on_bindings = binding_group != nullptr;
  LogicalNodePtr right = spine.below;
  ColumnId counted_inner = kNoColumnId;
  if (grouped_on_bindings && spine.filter == nullptr && binding_group->input == right &&
      binding_group->aggregates.size() == 1 &&
      binding_group->aggregates.front().kind == AggKind::kCountStar) {
    // COUNT(*) has the same value for every binding. Carry one row with that
    // count instead of joining every inner row to every distinct binding.
    AggregateCall count = binding_group->aggregates.front();
    count.id = fresh();
    counted_inner = count.id;
    right = Make(FilterNode{
        .input = Make(
            AggregateNode{.input = std::move(right), .aggregates = {count}, .span = count.span}),
        .predicates = {Predicate{
            .kind = Predicate::Kind::kCompare,
            .column = BoundColumn{.id = counted_inner, .name = "count_star()", .type = count.type},
            .op = CompareOp::kGt,
            .constant = Constant{.type = count.type, .value = Int128{0}}}},
        .span = count.span});
  }
  ARROW_ASSIGN_OR_RAISE(const Representatives representatives,
                        RepresentativesOf(correlation, spine, equivalences,
                                          single || grouped_on_bindings ? &right : nullptr));
  bool restricted = right != spine.below;   // ScalarDomain already selected the exact bindings.
  std::map<ColumnId, BoundColumn> carried;  // outer id -> its representative at this step
  for (const auto& [outer, inner] : representatives.of) {
    const auto found = equivalences.described.find(inner);
    if (found == equivalences.described.end()) {
      return correlation.Refuse("unknown_correlation_key",
                                "whose correlated key the pass cannot name");
    }
    carried.emplace(outer, found->second);
  }
  if (slice != nullptr) {
    if (std::ranges::any_of(
            carried,
            [](const auto& entry) { return entry.second.type == LogicalType::kBoolean; }) ||
        std::ranges::any_of(slice->sort.keys, [](const SortKey& key) {
          return key.column.type == LogicalType::kBoolean;
        })) {
      return correlation.Refuse("boolean_partition_key",
                                "with a BOOLEAN per-binding ordering or partition key");
    }
    if (slice->limit.offset == std::numeric_limits<int64_t>::max()) {
      // The row number is BIGINT, so no binding can reach this offset.
      const auto& project = std::get<ProjectNode>(*slice->limit.input);
      return Rewritten{.node = EmptyScalarValue(correlation.join.left, project), .right = nullptr};
    }
  }
  ARROW_ASSIGN_OR_RAISE(right, FilterBindingRows(correlation, spine, representatives, equivalences,
                                                 carried, right, restricted));
  const bool has_nested_scalar = std::ranges::any_of(
      spine.steps, [](const Step& step) { return step.role == Role::kNestedScalar; });
  const auto& outer_input = correlation.join.left;
  const bool rank_bindings = slice != nullptr && !slice->IsUnbounded();
  const bool needs_partition_work = has_nested_scalar || rank_bindings;
  const auto inner_rows =
      needs_partition_work ? EstimateRows(*right, correlation.trace) : std::nullopt;
  const bool enough_inner_rows = inner_rows.value_or(0) >= kMinRestrictionRows;
  const auto outer_rows =
      enough_inner_rows ? EstimateRows(*outer_input, correlation.trace) : std::nullopt;
  const bool few_rows = RestrictionIsWorth(outer_rows, inner_rows);
  const bool exact_nested = has_nested_scalar && correlation.exact_nested_bindings;
  if (exact_nested) {
    if (!ConsumesAllBindings(correlation.above, OutputIds(*correlation.join.right)) ||
        FirstUnsafeInnerNode(outer_input, /*guarded=*/true) != nullptr ||
        HasOrderSensitiveAggregate(outer_input) || HasKeylessPairJoin(outer_input)) {
      return correlation.Refuse("exact_outer_domain_required",
                                "whose nested evaluation needs an exact outer binding domain");
    }
    if (!restricted) {
      ARROW_ASSIGN_OR_RAISE(
          right, RestrictBindingInput(correlation, right, carried, representatives, equivalences));
      restricted = true;
    }
  } else if (has_nested_scalar && !restricted && correlation.in_nested_scalar_build) {
    right = RestrictNestedGroupInput(correlation, std::move(right), representatives, equivalences);
  } else if (!restricted && !carried.empty() && enough_inner_rows && few_rows &&
             FreeVariables(*outer_input).empty() && !UnsafeToClone(outer_input) &&
             FirstUnsafeInnerNode(outer_input, /*guarded=*/true) == nullptr &&
             !HasOrderSensitiveAggregate(outer_input) && !HasKeylessPairJoin(outer_input)) {
    // Restrict the input before building groups or sorting for the scalar. A LEFT
    // join back cannot publish a probe key filter to this build.
    auto selected =
        RestrictBindingInput(correlation, right, carried, representatives, equivalences);
    const auto detail = GetSqlError(selected.status());
    if (slice == nullptr || !detail || detail->kind() != SqlErrorDetail::Kind::kUnsupported) {
      ARROW_ASSIGN_OR_RAISE(right, std::move(selected));
      restricted = true;
    }
  } else if (!restricted && rank_bindings && enough_inner_rows) {
    right = RestrictSliceToBindingRange(right, correlation, carried, representatives, *inner_rows);
  }
  const auto group_keys = [&](auto& node) {
    for (auto& [outer, column] : carried) {
      const auto at = std::ranges::find(node.keys, column.id, &BoundColumn::id);
      if (at == node.keys.end()) {
        node.keys.push_back(column);
        node.key_ids.push_back(fresh());
        column.id = node.key_ids.back();
      } else {
        column.id = node.key_ids.at(Narrow<std::size_t>(at - node.keys.begin()));
      }
    }
  };
  // DuckDB retains eager inner-map evaluation for NOT IN over DISTINCT alone. Aggregated
  // sets and IN need the actual bindings; adding DISTINCT above an aggregate changes neither.
  const bool aggregate_set = std::ranges::any_of(spine.steps, [](const Step& step) {
    if (const auto* group = std::get_if<GroupAggregateNode>(step.node.get())) {
      return !group->aggregates.empty();
    }
    return step.role == Role::kSets;
  });
  bool at_most_one = false;
  bool grouped = false;
  std::vector<ColumnId> exact_nested_values;
  const bool needs_bindings =
      single || (correlation.join.membership.has_value() &&
                 (correlation.join.kind != JoinKind::kAnti || aggregate_set));
  for (const Step& step : std::ranges::reverse_view(spine.steps)) {
    switch (step.role) {
      case Role::kDropped:
        if (slice != nullptr && std::get_if<SortNode>(step.node.get()) == &slice->sort) {
          right = NumberAndSliceBindings(std::move(right), *slice, carried, fresh());
        } else if (single && grouped_on_bindings) {
          const auto* project = std::get_if<ProjectNode>(correlation.join.right.get());
          const auto projected =
              project == nullptr ? std::span<const BoundColumn>{} : std::span{project->columns};
          if (const auto* sort = std::get_if<SortNode>(step.node.get());
              sort != nullptr && BindingSortNeedsEvaluation(*sort, projected)) {
            // The order of one row per binding is immaterial, but computing an
            // ORDER BY item can still fail after that binding's HAVING.
            SortNode out = *sort;
            out.input = std::move(right);
            for (SortKey& key : out.keys) {
              if (const auto found = carried.find(key.column.id); found != carried.end()) {
                key.column.id = found->second.id;
              }
            }
            right = Make(std::move(out));
          }
        }
        break;
      case Role::kMap:
        if (const auto* project = std::get_if<ProjectNode>(step.node.get())) {
          ProjectNode out = *project;
          out.input = std::move(right);
          for (BoundColumn& column : out.columns) {
            if (const auto found = carried.find(column.id); found != carried.end()) {
              column.id = found->second.id;
            }
          }
          for (const auto& [outer, column] : carried) {
            if (std::ranges::contains(out.ids, column.id)) {
              continue;
            }
            out.columns.push_back(column);
            out.ids.push_back(column.id);
            if (!out.constants.empty()) {
              out.constants.emplace_back(std::nullopt);
            }
          }
          right = Make(std::move(out));
        } else {
          ComputeNode out = std::get<ComputeNode>(*step.node);
          const bool grouped_membership = grouped && correlation.join.membership.has_value();
          const auto safe_binding_argument = [&](const ExprPtr& expr) {
            return binding_group != nullptr &&
                   std::ranges::any_of(binding_group->aggregates,
                                       [&](const AggregateCall& call) {
                                         const auto* arg =
                                             call.arg ? DefinedBy(out, call.arg->id) : nullptr;
                                         return arg != nullptr && *arg == expr;
                                       }) &&
                   CanEvaluateOnUnmatchedRow(*expr, nullptr);
          };
          if (single && !grouped && std::ranges::any_of(out.exprs, [&](const ExprPtr& expr) {
                return SidesOf(*expr, correlation.outer).outer && !SafeBeforeMembership(*expr) &&
                       !safe_binding_argument(expr);
              })) {
            return correlation.Refuse("unsafe_outer_projection",
                                      "with a potentially failing outer-dependent projection");
          }
          if ((grouped_membership || single) &&
              std::ranges::any_of(out.exprs, [&](const ExprPtr& expr) {
                return ObservesBindingZeroSign(*expr, correlation.outer);
              })) {
            return correlation.Refuse(
                "signed_zero",
                "with a grouped projection that can observe the sign of a binding's zero");
          }
          // An outer-dependent map must not see a representative for an unbound group.
          if (!restricted && (needs_bindings || grouped_membership || grouped_on_bindings) &&
              std::ranges::any_of(out.exprs, [&](const ExprPtr& expr) {
                return !SafeBeforeMembership(*expr) &&
                       (needs_bindings || grouped_on_bindings ||
                        (grouped_membership && SidesOf(*expr, correlation.outer).outer));
              })) {
            ARROW_ASSIGN_OR_RAISE(right, RestrictBindingInput(correlation, right, carried,
                                                              representatives, equivalences));
            restricted = true;
          }
          out.input = std::move(right);
          for (ExprPtr& expr : out.exprs) {
            expr = SubstituteBindings(expr, carried);
          }
          right = Make(std::move(out));
        }
        break;
      case Role::kHaving: {
        FilterNode out = std::get<FilterNode>(*step.node);
        out.input = std::move(right);
        for (Predicate& predicate : out.predicates) {
          for (auto* operand : {&predicate.column, &predicate.other}) {
            if (operand->has_value()) {
              if (const auto found = carried.find((*operand)->id); found != carried.end()) {
                (*operand)->id = found->second.id;
              }
            }
          }
        }
        right = Make(std::move(out));
        break;
      }
      case Role::kJoin: {
        at_most_one = false;
        JoinNode out = std::get<JoinNode>(*step.node);
        out.left = std::move(right);
        for (JoinKey& key : out.keys) {
          if (const auto found = carried.find(key.left.id); found != carried.end()) {
            key.left.id = found->second.id;
          }
        }
        for (ExprPtr& expr : out.residual) {
          expr = SubstituteBindings(expr, carried);
        }
        right = Make(std::move(out));
        break;
      }
      case Role::kNestedScalar: {
        if (!grouped) {
          return correlation.RefuseShape("nested_scalar_before_group");
        }
        // The child's right reads only the original group outputs. Their IDs survive
        // partitioning, so the walker can unnest the scalar or mark against the extended group.
        DependentJoinNode child = std::get<DependentJoinNode>(*step.node);
        if (exact_nested && Traits(child.kind).single_match) {
          std::ranges::copy(OutputIds(*child.right), std::back_inserter(exact_nested_values));
        }
        child.left = std::move(right);
        right = Make(std::move(child));
        break;
      }
      case Role::kGroup: {
        GroupAggregateNode out = std::get<GroupAggregateNode>(*step.node);
        if (grouped_on_bindings && !restricted &&
            std::ranges::any_of(out.aggregates, CanFailOnGroup)) {
          ARROW_ASSIGN_OR_RAISE(right, RestrictBindingInput(correlation, right, carried,
                                                            representatives, equivalences));
          restricted = true;
        }
        out.input = std::move(right);
        if (binding_group == std::get_if<GroupAggregateNode>(step.node.get()) &&
            counted_inner != kNoColumnId) {
          auto& count = out.aggregates.front();
          count.kind = AggKind::kMax;
          count.arg = BoundColumn{.id = counted_inner, .name = "count_star()", .type = count.type};
        }
        for (auto& key : out.keys) {
          if (const auto value = carried.find(key.id); value != carried.end()) {
            key.id = value->second.id;
          }
        }
        for (auto& aggregate : out.aggregates) {
          if (aggregate.arg) {
            if (const auto value = carried.find(aggregate.arg->id); value != carried.end()) {
              aggregate.arg->id = value->second.id;
            }
          }
        }
        // Once grouped, each binding has at most one row if its representatives
        // determine every written key. HAVING and projections preserve that bound.
        at_most_one = std::ranges::all_of(out.keys, [&](const BoundColumn& key) {
          return std::ranges::any_of(carried,
                                     [&](const auto& entry) { return entry.second.id == key.id; });
        });
        group_keys(out);
        right = Make(std::move(out));
        grouped = true;
        break;
      }
      case Role::kSets: {
        at_most_one = false;
        GroupingSetsNode out = std::get<GroupingSetsNode>(*step.node);
        // A set may pad the written key. Carry a separate copy that every set groups by, so
        // neither the written key's NULL padding nor GROUPING() changes.
        ComputeNode copies{.input = std::move(right), .exprs = {}, .ids = {}, .span = out.span};
        std::map<ColumnId, ColumnId> copied;
        for (auto& [outer, column] : carried) {
          auto [at, inserted] = copied.try_emplace(column.id, kNoColumnId);
          if (inserted) {
            at->second = fresh();
            copies.exprs.push_back(std::make_shared<const Expr>(Expr{
                .node = ColumnExpr{.id = column.id}, .type = column.type, .name = column.name}));
            copies.ids.push_back(at->second);
          }
          column.id = at->second;
        }
        out.input = Make(std::move(copies));
        const std::size_t first = out.keys.size();
        group_keys(out);
        for (auto& set : out.sets) {
          for (std::size_t i = first; i < out.keys.size(); ++i) {
            set.push_back(i);
          }
        }
        right = Make(std::move(out));
        grouped = true;
        break;
      }
      case Role::kLimit: {
        const auto& limit = std::get<LimitNode>(*step.node);
        if (slice != nullptr && &limit == &slice->limit) {
          // The window and its filter run before the Project, where hidden order keys survive.
          at_most_one = limit.limit == 1;
          break;
        }
        if (limit.offset == 0) {
          break;
        }
        const BoundColumn count{
            .id = fresh(), .name = "exists_count", .type = LogicalType::kBigInt};
        GroupAggregateNode out{.input = std::move(right),
                               .keys = {},
                               .key_ids = {},
                               .aggregates = {AggregateCall{.kind = AggKind::kCountStar,
                                                            .arg = std::nullopt,
                                                            .type = count.type,
                                                            .id = count.id,
                                                            .span = limit.span}},
                               .span = limit.span};
        group_keys(out);
        right = Make(std::move(out));
        right = Make(FilterNode{
            .input = std::move(right),
            .predicates = {Predicate{
                .kind = Predicate::Kind::kCompare,
                .column = count,
                .op = CompareOp::kGt,
                .constant = Constant{.type = LogicalType::kBigInt, .value = Int128{limit.offset}}}},
            .span = limit.span});
        break;
      }
      case Role::kStatic:
      case Role::kArguments:
      case Role::kInputFilter:
        return correlation.RefuseShape("unsupported_partition_step");
    }
  }
  std::vector<JoinKey> keys;
  keys.reserve(carried.size());
  for (const auto& [outer, inner] : carried) {
    keys.push_back(JoinKey{.left = equivalences.described.at(outer),
                           .right = inner,
                           .null_equal = representatives.null_equal.contains(outer)});
  }
  JoinNode join{.kind = single && at_most_one ? JoinKind::kLeft : correlation.join.kind,
                .left = correlation.join.left,
                .right = std::move(right),
                .keys = std::move(keys),
                .residual = {},
                .mark = correlation.join.mark,
                .build = BuildSide::kRight,
                .estimate = EstimateRows(*correlation.join.left, correlation.trace),
                .span = correlation.join.span};
  if (join.kind == JoinKind::kNullAwareMark) {
    Rewritten out{.node = nullptr, .right = join.right};
    const JoinKey& membership = *correlation.join.membership;
    if (MembershipValueIsNonNull(join.left, membership.left.id) &&
        MembershipValueIsNonNull(join.right, membership.right.id)) {
      out.node = CandidateMembershipMarks(std::move(join), membership, /*probe_non_null=*/true,
                                          /*item_non_null=*/true, last_id, correlation.trace);
    } else if (at_most_one && membership.right.type != LogicalType::kVarchar) {
      // A LEFT join copies its item for each probe. Wide strings stay in the hash lookup.
      last_id = ColumnId{std::to_underlying(last_id) + 1};
      const BoundColumn present{
          .id = last_id, .name = "membership_row", .type = LogicalType::kInteger};
      const auto one = std::make_shared<const Expr>(
          Expr{.node = ConstantExpr{.value = {.type = present.type, .value = Int128{1}}},
               .type = present.type,
               .name = "1"});
      join.right = Make(
          ComputeNode{.input = join.right, .exprs = {one}, .ids = {present.id}, .span = join.span});
      join.kind = JoinKind::kLeft;
      join.mark = kNoColumnId;
      const auto exists = std::make_shared<const Expr>(
          Expr{.node = BoolExpr{.op = BoolOp::kNot, .args = {IsNullValue(present)}},
               .type = LogicalType::kBoolean,
               .name = present.name});
      const auto value = std::make_shared<const Expr>(Expr{
          .node =
              BoolExpr{.op = BoolOp::kAnd, .args = {exists, MembershipMatch(membership, false)}},
          .type = LogicalType::kBoolean,
          .name = "membership"});
      out.node = ExistenceValue(correlation, Make(std::move(join)), value);
    } else {
      out.node = MembershipLookups(std::move(join), membership, last_id);
    }
    return out;
  }
  auto out = MembershipNode(correlation, std::move(join));
  out.pending_nested_scalar_safety = has_nested_scalar;
  out.exact_nested_values = std::move(exact_nested_values);
  return out;
}

// GROUP BY () is a static aggregate. Grouping sets that mix () with other sets
// use SQ16's binding domain.
LogicalNodePtr StaticGrouping(const LogicalNodePtr& node) {
  if (const auto* sets = std::get_if<GroupingSetsNode>(node.get());
      sets != nullptr && sets->sets.size() == 1 && sets->sets.front().empty() &&
      sets->keys.empty() && sets->grouping.empty()) {
    return Make(
        AggregateNode{.input = sets->input, .aggregates = sets->aggregates, .span = sets->span});
  }
  if (std::holds_alternative<AggregateNode>(*node)) {
    return node;
  }
  std::vector<LogicalNodePtr> inputs = InputsOf(*node);
  if (inputs.empty()) {
    return node;
  }
  const LogicalNodePtr input = StaticGrouping(inputs.front());
  if (input == inputs.front()) {
    return node;
  }
  inputs.front() = input;
  return WithInputs(*node, std::move(inputs));
}

struct JoinedBinding {
  BoundColumn outer;
  BoundColumn inner;
  bool needs_non_null = false;
};

using JoinedBindings = std::map<ColumnId, JoinedBinding>;

// Remove an arm's correlated equalities, retaining their inner columns as representatives.
// Ordinary equality excludes NULLs on that arm before any padding or matching can happen.
arrow::Result<LogicalNodePtr> CarryJoinedBindings(const Correlation& correlation,
                                                  const LogicalNodePtr& input,
                                                  JoinedBindings& bindings) {
  const auto refuse = [&] {
    return correlation.Refuse("different_binding_keys",
                              "whose two join inputs need the same plain binding keys");
  };
  LogicalNodePtr declined;
  const auto spine = Descend(Mode::kLift, input, &declined, correlation.outer, correlation.trace,
                             correlation.origin);
  if (!spine || !FreeVariables(*spine->below).empty() ||
      FirstUnsafeInnerNode(spine->below, true) != nullptr) {
    return refuse();
  }
  const auto available = OutputIds(*spine->below);
  ARROW_ASSIGN_OR_RAISE(const auto conjuncts, ConjunctsOf(correlation, *spine));
  for (const ExprPtr* conjunct : conjuncts) {
    const auto key = AsKey(**conjunct, correlation.outer);
    if (!key || key->inner_type != key->outer_type ||
        !std::ranges::contains(available, key->inner.id)) {
      return refuse();
    }
    JoinedBinding binding{
        .outer = {.id = key->outer.id, .name = key->outer_name, .type = key->outer_type},
        .inner = {.id = key->inner.id, .name = key->inner_name, .type = key->inner_type},
        .needs_non_null = !key->null_equal};
    auto [existing, inserted] = bindings.try_emplace(key->outer.id, binding);
    if (!inserted && existing->second.inner.id != binding.inner.id) {
      return refuse();
    }
    existing->second.needs_non_null |= binding.needs_non_null;
  }
  std::vector<Predicate> filters;
  for (const auto& [outer, binding] : bindings) {
    if (binding.needs_non_null) {
      filters.push_back({.kind = Predicate::Kind::kIsNotNull, .column = binding.inner});
    }
  }
  LogicalNodePtr arm = spine->below;
  if (!filters.empty()) {
    arm = Make(FilterNode{
        .input = std::move(arm), .predicates = std::move(filters), .span = spine->filter->span});
  }
  for (const Step& step : std::ranges::reverse_view(spine->steps)) {
    if (const auto* project = std::get_if<ProjectNode>(step.node.get())) {
      ProjectNode out = *project;
      out.input = std::move(arm);
      for (const auto& [outer, binding] : bindings) {
        if (!std::ranges::contains(out.ids, binding.inner.id)) {
          out.ids.push_back(binding.inner.id);
          out.columns.push_back(binding.inner);
        }
      }
      if (!out.constants.empty()) {
        out.constants.resize(out.ids.size());
      }
      arm = Make(std::move(out));
    } else if (const auto* compute = std::get_if<ComputeNode>(step.node.get());
               compute != nullptr && std::ranges::all_of(compute->exprs, [](const ExprPtr& expr) {
                 return CanEvaluateOnUnmatchedRow(*expr, nullptr);
               })) {
      arm = WithInputs(*step.node, {std::move(arm)});
    } else {
      return refuse();
    }
  }
  if (!FreeVariables(*arm).empty()) {
    return refuse();
  }
  return arm;
}

// EXISTS and membership ignore multiplicity. When only one arm supplies the projected value,
// the other arm only has to witness a match.
void UseJoinedExistence(JoinNode& join, JoinedBindings& left, JoinedBindings& right,
                        std::span<const ColumnId> reads, int64_t build_side_ratio,
                        PlannerTrace* trace) {
  if (join.kind != JoinKind::kInner) {
    return;
  }
  const auto supplies_value = [&](const LogicalNodePtr& input) {
    const auto ids = OutputIds(*input);
    return std::ranges::any_of(reads, [&](ColumnId id) { return std::ranges::contains(ids, id); });
  };
  if (supplies_value(join.right)) {
    if (supplies_value(join.left)) {
      return;
    }
    std::swap(join.left, join.right);
    left.swap(right);
    for (JoinKey& key : join.keys) {
      std::swap(key.left, key.right);
    }
  }
  join.kind = JoinKind::kSemi;
  join.estimate = EstimateRows(*join.left, trace);
  join.build =
      ChooseBuildSide(join.estimate, EstimateRows(*join.right, trace), build_side_ratio, trace);
}

// SQ10's two-input join rule. Equal binding tuples partition the inputs before the original ON
// compares their rows. A FULL join can produce rows from either side, so use the surviving
// representative on a padded row. Pass the resulting correlation to the ordinary lift rule.
arrow::Result<LogicalNodePtr> LiftJoinedBindings(const Correlation& correlation,
                                                 const LogicalNodePtr& input,
                                                 std::vector<ColumnId> reads = {}) {
  const auto* project = std::get_if<ProjectNode>(input.get());
  const auto* compute = std::get_if<ComputeNode>(input.get());
  if (project != nullptr || compute != nullptr) {
    if (correlation.join.membership.has_value()) {
      // MembershipMaps retains the projection layers. Count every value that they read.
      if (project != nullptr) {
        for (const BoundColumn& column : project->columns) {
          reads.push_back(column.id);
        }
      } else {
        for (const ExprPtr& expr : compute->exprs) {
          CollectColumnIds(*expr, reads);
        }
      }
    }
    const auto child = InputsOf(*input).front();
    ARROW_ASSIGN_OR_RAISE(auto rewritten, LiftJoinedBindings(correlation, child, std::move(reads)));
    return child == rewritten ? input : WithInputs(*input, {std::move(rewritten)});
  }
  if (const auto* filter = std::get_if<FilterNode>(input.get())) {
    ARROW_ASSIGN_OR_RAISE(const auto child,
                          LiftJoinedBindings(correlation, filter->input, std::move(reads)));
    if (child != filter->input) {
      return correlation.Refuse("filter_above_correlated_join",
                                "with an additional filter above its two correlated join inputs");
    }
    return input;
  }
  const auto* join = std::get_if<JoinNode>(input.get());
  if (join == nullptr ||
      (join->kind != JoinKind::kInner && join->kind != JoinKind::kLeft &&
       join->kind != JoinKind::kFull) ||
      FreeVariables(*join->left).empty() || FreeVariables(*join->right).empty()) {
    return input;
  }
  if (!std::ranges::all_of(join->residual, [](const ExprPtr& expr) {
        return CanEvaluateOnUnmatchedRow(*expr, nullptr);
      })) {
    return correlation.Refuse("unsafe_correlated_on",
                              "with a potentially failing ON over two correlated join inputs");
  }
  JoinedBindings left;
  JoinedBindings right;
  JoinNode out = *join;
  ARROW_ASSIGN_OR_RAISE(out.left, CarryJoinedBindings(correlation, join->left, left));
  ARROW_ASSIGN_OR_RAISE(out.right, CarryJoinedBindings(correlation, join->right, right));
  if (left.size() != right.size() || !std::ranges::all_of(left, [&](const auto& binding) {
        return right.contains(binding.first);
      })) {
    return correlation.Refuse("different_binding_keys",
                              "whose two join inputs need the same plain binding keys");
  }
  UseJoinedExistence(out, left, right, reads, correlation.build_side_ratio, correlation.trace);
  if (correlation.trace != nullptr && correlation.trace->WantsDecision("joined_bindings")) {
    correlation.trace->Decision(
        "unnest", "joined_bindings", TraceOutcome::kApplied,
        out.kind == JoinKind::kSemi ? "one_side_witness" : "retain_both_inputs",
        {{"node_id", correlation.trace->NodeId(correlation.origin)},
         {"bindings", left.size()},
         {"original_kind", std::to_underlying(join->kind)},
         {"build_left", out.build == BuildSide::kLeft}});
  }
  const auto fresh = [&] {
    correlation.last_id = ColumnId{std::to_underlying(correlation.last_id) + 1};
    return correlation.last_id;
  };
  ComputeNode full_keys{.span = join->span};
  ComputeNode conditions{.span = join->span};
  FilterNode filter{.span = join->span};
  for (const auto& [id, binding] : left) {
    BoundColumn key = binding.inner;
    const BoundColumn& other = right.at(id).inner;
    out.keys.push_back({.left = key, .right = other, .null_equal = true});
    if (join->kind == JoinKind::kFull) {
      full_keys.exprs.push_back(
          std::make_shared<const Expr>(Expr{.node = CaseExpr{.whens = {nullptr},
                                                             .thens = {ColumnValue(key)},
                                                             .otherwise = ColumnValue(other)},
                                            .type = key.type,
                                            .name = key.name}));
      key.id = fresh();
      full_keys.ids.push_back(key.id);
    }
    conditions.exprs.push_back(ConditionOf(
        Predicate{.kind = Predicate::Kind::kIsNotDistinct, .column = key, .other = binding.outer},
        key));
    const ColumnId condition = fresh();
    conditions.ids.push_back(condition);
    filter.predicates.push_back(
        {.kind = Predicate::Kind::kIsTrue,
         .column = BoundColumn{.id = condition, .type = LogicalType::kBoolean}});
  }
  conditions.input = Make(std::move(out));
  if (!FreeVariables(*conditions.input).empty()) {
    return correlation.Refuse("enclosing_on_reference",
                              "whose two join inputs have an enclosing reference in ON");
  }
  if (!full_keys.ids.empty()) {
    full_keys.input = std::move(conditions.input);
    conditions.input = Make(std::move(full_keys));
  }
  filter.input = Make(std::move(conditions));
  return Make(std::move(filter));
}

arrow::Result<Rewritten> ExistsJoin(const Correlation& correlation) {
  ARROW_ASSIGN_OR_RAISE(auto input,
                        LiftJoinedBindings(correlation, StaticGrouping(correlation.join.right)));
  const auto* limit = std::get_if<LimitNode>(input.get());
  const int64_t offset = limit == nullptr ? 0 : limit->offset;
  if (limit != nullptr && limit->limit == 0) {
    correlation.Record("exists", TraceOutcome::kApplied, "empty_limit");
    return Rewritten{.node = EmptyExistence(correlation), .right = nullptr};
  }
  // A positive LIMIT without OFFSET is transparent even with residual correlations that have
  // no representative; retain the existing candidate-pair algorithm for that plain shape.
  if (limit != nullptr && limit->offset == 0) {
    correlation.Record("exists", TraceOutcome::kApplied, "remove_limit");
    input = limit->input;
  }
  LogicalNodePtr declined;
  if (const auto plain = Descend(Mode::kLift, input, &declined, correlation.outer,
                                 correlation.trace, correlation.origin)) {
    correlation.Record("exists", TraceOutcome::kApplied, "lift_predicates");
    return LiftJoin(correlation, *plain);
  }
  const auto spine = Descend(Mode::kPartitioned, input, &declined, correlation.outer,
                             correlation.trace, correlation.origin);
  if (!spine.has_value()) {
    return correlation.RefuseShape("exists_descent_blocked");
  }
  const auto* group = BindingGroup(*spine, correlation.outer);
  if (group != nullptr && offset == 0 && spine->filter == nullptr && group->aggregates.empty() &&
      group->input == spine->below &&
      std::ranges::all_of(spine->steps,
                          [](const Step& step) {
                            return step.role == Role::kGroup ||
                                   std::holds_alternative<ProjectNode>(*step.node);
                          }) &&
      FirstUnsafeInnerNode(spine->below, /*guarded=*/true) == nullptr &&
      FirstUnsafeInnerNode(correlation.join.left, /*guarded=*/true) == nullptr &&
      !HasOrderSensitiveAggregate(spine->below)) {
    // Every binding has a group exactly when the same independent input has a
    // row. The plain existence join can stop reading after its first row.
    correlation.Record("exists", TraceOutcome::kApplied, "independent_witness");
    return LiftJoin(correlation, Spine{.below = spine->below});
  }
  if (std::ranges::any_of(spine->steps,
                          [](const Step& step) { return step.role == Role::kStatic; })) {
    if (offset > 0) {
      correlation.Record("exists", TraceOutcome::kApplied, "offset_exhausts_aggregate");
      return Rewritten{.node = EmptyExistence(correlation), .right = nullptr};
    }
    correlation.Record("exists", TraceOutcome::kApplied, "static_aggregate");
    return StaticExistence(correlation, input);
  }
  correlation.Record("exists", TraceOutcome::kApplied,
                     offset > 0 ? "partitioned_offset" : "partitioned_group");
  return PartitionedBlock(correlation, *spine);
}

bool HasOrderSensitiveAggregate(const LogicalNodePtr& input) {
  const auto calls = []<typename Node>(const Node& node) {
    if constexpr (std::is_same_v<Node, AggregateNode> || std::is_same_v<Node, GroupAggregateNode> ||
                  std::is_same_v<Node, GroupingSetsNode>) {
      return std::ranges::any_of(node.aggregates, OrderSensitiveAggregate);
    }
    return false;
  };
  return std::visit(calls, *input) ||
         std::ranges::any_of(InputsOf(*input), HasOrderSensitiveAggregate);
}

// Only the selected value may depend on the outer row. Retain the plain set's
// independent FROM and WHERE as the build, and give LiftJoin no correlation predicates.
std::optional<Spine> ProjectionOnlyMembershipSpine(const LogicalNodePtr& input) {
  Spine spine{.below = input};
  while (std::holds_alternative<ProjectNode>(*spine.below) ||
         std::holds_alternative<ComputeNode>(*spine.below) ||
         std::holds_alternative<SortNode>(*spine.below)) {
    spine.steps.push_back({.node = spine.below, .role = Role::kDropped});
    spine.below = InputsOf(*spine.below).front();
  }
  if (!FreeVariables(*spine.below).empty()) {
    return std::nullopt;
  }
  return spine;
}

arrow::Result<Rewritten> MembershipJoin(const Correlation& correlation) {
  ARROW_ASSIGN_OR_RAISE(auto input,
                        LiftJoinedBindings(correlation, StaticGrouping(correlation.join.right)));
  LogicalNodePtr declined;
  if (const auto plain = Descend(Mode::kLift, input, &declined, correlation.outer,
                                 correlation.trace, correlation.origin)) {
    return LiftJoin(correlation, *plain);
  }
  const auto spine = Descend(Mode::kPartitioned, input, &declined, correlation.outer,
                             correlation.trace, correlation.origin);
  if (!spine.has_value()) {
    if (correlation.join.kind == JoinKind::kNullAwareMark) {
      if (const auto* limit = std::get_if<LimitNode>(input.get());
          limit != nullptr && limit->limit == 0) {
        return Rewritten{.node = EmptyExistence(correlation), .right = nullptr};
      }
      if (const auto projection = ProjectionOnlyMembershipSpine(input)) {
        return LiftJoin(correlation, *projection);
      }
    }
    return correlation.RefuseShape("membership_descent_blocked");
  }
  for (const Step& step : spine->steps) {
    if (step.role == Role::kLimit) {
      if (std::get<LimitNode>(*step.node).limit == 0) {
        return Rewritten{.node = EmptyExistence(correlation), .right = nullptr};
      }
      return correlation.Refuse("row_slice", "with LIMIT or OFFSET");
    }
  }
  const bool static_set = std::ranges::any_of(
      spine->steps, [](const Step& step) { return step.role == Role::kStatic; });
  const bool marked = correlation.join.kind == JoinKind::kNullAwareMark;
  if (marked) {
    if (!static_set && std::ranges::none_of(spine->steps, [](const Step& step) {
          return step.role == Role::kGroup || step.role == Role::kSets;
        })) {
      return correlation.Refuse("set_shape",
                                "over a set other than a plain or grouped query block");
    }
    bool zero_limit = false;
    const bool empty_probe = SafeEmptyMembershipProbe(correlation.join.left, &zero_limit);
    // DuckDB can evaluate a grouped set eagerly when only the outer scan is empty.
    if (!zero_limit && (FirstUnsafeInnerNode(input, /*guarded=*/true) != nullptr ||
                        UnsafeToClone(input) || HasOrderSensitiveAggregate(input))) {
      return correlation.Refuse(
          "unsafe_grouped_set",
          "over a grouped set with potentially failing or order-sensitive evaluation");
    }
    if (empty_probe) {
      return Rewritten{.node = EmptyExistence(correlation), .right = nullptr};
    }
  }
  return static_set ? StaticExistence(correlation, input) : PartitionedBlock(correlation, *spine);
}

// Same-type keys in this block's own correlated filter may replace an enclosing probe below
// that filter. A nested join's keys or a padded join's ON would not establish that equivalence.
std::vector<KeyParts> MembershipEquivalents(const LogicalNodePtr& right,
                                            const std::set<ColumnId>& outer, PlannerTrace* trace,
                                            const LogicalNodePtr& origin) {
  LogicalNodePtr declined;
  const std::optional<Spine> spine =
      Descend(Mode::kPartitioned, right, &declined, outer, trace, origin);
  std::vector<KeyParts> keys;
  if (!spine.has_value() || spine->filter == nullptr) {
    return keys;
  }
  for (const Predicate& predicate : spine->filter->predicates) {
    const ExprPtr* expr =
        predicate.column.has_value() ? DefinedBy(*spine->computed, predicate.column->id) : nullptr;
    if (expr != nullptr) {
      if (const auto key = AsKey(**expr, outer);
          key.has_value() && key->inner_type == key->outer_type) {
        keys.push_back(*key);
      }
    }
  }
  return keys;
}

// Keep an enclosing probe's mark in this block when a same-type key represents its column;
// grouping and OFFSET then consume the ordinary inner mark. Otherwise compute the three-valued
// mark on the enclosing rows, and let the correlated filter consume it. Moving a semi/anti filter
// instead would incorrectly remove outer rows of NOT EXISTS.
LogicalNodePtr RewriteOuterMembership(const LogicalNodePtr& node, LogicalNodePtr& outer,
                                      std::span<const KeyParts> equivalents, PlannerTrace* trace) {
  if (std::holds_alternative<WindowNode>(*node)) {
    return node;
  }
  std::vector<LogicalNodePtr> inputs = InputsOf(*node);
  if (inputs.empty() || std::holds_alternative<UnionAllNode>(*node) ||
      std::holds_alternative<SetOperationNode>(*node)) {
    return node;
  }
  if (const auto* join = std::get_if<JoinNode>(node.get());
      join != nullptr && Traits(join->kind).pads_left) {
    return node;
  }
  const LogicalNodePtr rewritten =
      RewriteOuterMembership(inputs.front(), outer, equivalents, trace);
  LogicalNodePtr current = node;
  if (rewritten != inputs.front()) {
    inputs.front() = rewritten;
    current = WithInputs(*node, std::move(inputs));
  }
  const auto* join = std::get_if<JoinNode>(current.get());
  if (join == nullptr || join->kind != JoinKind::kNullAwareMark || join->keys.size() != 1 ||
      !join->residual.empty() || !FreeVariables(*join->right).empty()) {
    return current;
  }
  const ColumnId probe = join->keys.front().left.id;
  std::vector<ColumnId> available = OutputIds(*outer);
  const std::set<ColumnId> outer_ids(available.begin(), available.end());
  LogicalNodePtr inner = join->left;
  const auto* compute = std::get_if<ComputeNode>(inner.get());
  const ExprPtr* defined = compute == nullptr ? nullptr : DefinedBy(*compute, probe);
  ExprPtr expr;
  if (outer_ids.contains(probe)) {
    expr = ColumnValue(join->keys.front().left);
  } else if (defined != nullptr) {
    expr = *defined;
  }
  if (expr == nullptr || !SidesOf(*expr, outer_ids).outer_only()) {
    return current;
  }
  if (const std::optional<ColumnId> column = WidenedColumn(*expr)) {
    const std::vector<ColumnId> inner_ids =
        OutputIds(*(defined == nullptr ? inner : compute->input));
    const auto equivalent = std::ranges::find_if(equivalents, [&](const KeyParts& key) {
      return key.outer.id == *column &&
             std::ranges::find(inner_ids, key.inner.id) != inner_ids.end();
    });
    if (equivalent != equivalents.end()) {
      JoinNode kept = *join;
      if (defined == nullptr) {
        kept.keys.front().left.id = equivalent->inner.id;
      } else {
        ComputeNode mapped = *compute;
        const auto at = std::ranges::find(mapped.ids, probe);
        mapped.exprs.at(Narrow<std::size_t>(at - mapped.ids.begin())) =
            MapColumns(expr, [&](ColumnExpr read) {
              if (read.id == *column) {
                read.id = equivalent->inner.id;
              }
              return read;
            });
        kept.left = Make(std::move(mapped));
      }
      return Make(std::move(kept));
    }
  }
  // InKeys emits one Compute for a cast or expression probe. Move only the definition read by
  // this mark; other definitions in that layer keep their own input and evaluation place.
  if (!outer_ids.contains(probe)) {
    ComputeNode kept = *compute;
    const auto at = std::ranges::find(kept.ids, probe);
    const auto index = at - kept.ids.begin();
    kept.ids.erase(at);
    kept.exprs.erase(kept.exprs.begin() + index);
    outer = Make(ComputeNode{
        .input = std::move(outer), .exprs = {expr}, .ids = {probe}, .span = compute->span});
    inner = kept.exprs.empty() ? kept.input : Make(std::move(kept));
  }
  JoinNode lifted = *join;
  lifted.left = std::move(outer);
  lifted.estimate = EstimateRows(*lifted.left, trace);
  lifted.needed_above.clear();
  outer = Make(std::move(lifted));
  return inner;
}

// A plain scalar uses the same partitioning fast path with or without sort keys.
LogicalNodePtr WithScalarSliceOrder(LogicalNodePtr input) {
  const auto* limit = std::get_if<LimitNode>(input.get());
  const auto* project = limit == nullptr ? nullptr : std::get_if<ProjectNode>(limit->input.get());
  if (project == nullptr || std::holds_alternative<SortNode>(*project->input)) {
    return input;
  }
  return WithInputs(*input,
                    {WithInputs(LogicalNode{*project},
                                {Make(SortNode{.input = project->input, .span = limit->span})})});
}

// The scalar's one empty grouping set has the static aggregate's empty value (COUNT gives
// zero). A nonempty grouping set or a plain select has no row for a missing binding.
arrow::Result<Rewritten> SingleJoin(const Correlation& correlation) {
  const auto input = WithScalarSliceOrder(StaticGrouping(correlation.join.right));
  LogicalNodePtr declined;
  const auto spine = Descend(Mode::kPartitioned, input, &declined, correlation.outer,
                             correlation.trace, correlation.origin,
                             /*exists_value=*/false, /*allow_nested_scalar=*/true);
  if (!spine.has_value()) {
    return correlation.RefuseShape("scalar_descent_blocked");
  }
  const auto limits = std::ranges::count(spine->steps, Role::kLimit, &Step::role);
  if (limits != 0) {
    const auto* limit = std::get_if<LimitNode>(input.get());
    const auto* project = limit == nullptr ? nullptr : std::get_if<ProjectNode>(limit->input.get());
    const auto* sort = project == nullptr ? nullptr : std::get_if<SortNode>(project->input.get());
    if (limits == 1 && sort != nullptr && limit->limit != 0 &&
        std::ranges::any_of(spine->steps,
                            [sort](const Step& step) {
                              return step.role == Role::kDropped &&
                                     std::get_if<SortNode>(step.node.get()) == sort;
                            }) &&
        std::ranges::none_of(spine->steps, [](const Step& step) {
          return step.role == Role::kStatic || step.role == Role::kGroup ||
                 step.role == Role::kSets;
        })) {
      // Ranking can move expression evaluation across the binding restriction.
      // Admit only an inner block whose expressions are safe on every input row.
      if (FirstUnsafeInnerNode(input, /*guarded=*/true, {}, nullptr, &correlation.outer) !=
          nullptr) {
        return correlation.Refuse("unsafe_slice_input",
                                  "with a potentially failing per-binding LIMIT or OFFSET input");
      }
      correlation.Record("scalar", TraceOutcome::kApplied, "rank_per_binding");
      const OrderedScalarSlice slice{.limit = *limit, .sort = *sort};
      return PartitionedBlock(correlation, *spine, &slice);
    }
    return correlation.Refuse("row_slice", "with LIMIT or OFFSET");
  }
  if (std::ranges::any_of(spine->steps,
                          [](const Step& step) { return step.role == Role::kStatic; })) {
    auto value = correlation;
    value.mode = Mode::kValue;
    const auto normalized = StaticBlockInput(input);
    if (const auto aggregate =
            Descend(value.mode, normalized, &declined, value.outer, value.trace, value.origin)) {
      correlation.Record("scalar", TraceOutcome::kApplied, "static_aggregate");
      return ValueJoin(value, *aggregate);
    }
    return correlation.RefuseShape("scalar_aggregate_descent_blocked");
  }
  if (PlainScalarMaps(correlation, *spine)) {
    ARROW_ASSIGN_OR_RAISE(auto out, LiftJoin(correlation, *spine));
    const auto& single = std::get<JoinNode>(*out.node);
    // A LIMIT can stop between input batches. A filter or join above the scalar may
    // also move below it. Only check bindings eagerly when every outer row is consumed.
    const bool all_bindings = ConsumesAllBindings(correlation.above);
    if (!single.keys.empty() || EstimateRows(*single.right, correlation.trace) == 0 ||
        !all_bindings) {
      if (correlation.trace != nullptr && correlation.trace->WantsDecision("scalar")) {
        correlation.trace->Decision("unnest", "scalar", TraceOutcome::kApplied, "lift_single",
                                    {{"node_id", correlation.trace->NodeId(correlation.origin)},
                                     {"keys", single.keys.size()},
                                     {"all_bindings", all_bindings}});
      }
      return out;
    }
    correlation.Record("scalar", TraceOutcome::kApplied, "eager_binding_domain");
    LogicalNodePtr values = spine->below;
    Equivalences equivalences;
    ARROW_ASSIGN_OR_RAISE(const auto bindings,
                          ScalarDomain(correlation, *spine, equivalences, values, single.right));
    ANTB1_CHECK(bindings.computed_probe == nullptr);
    std::vector<JoinKey> keys;
    keys.reserve(bindings.of.size());
    for (const auto& [outer, binding] : bindings.of) {
      keys.push_back(JoinKey{.left = equivalences.described.at(outer),
                             .right = equivalences.described.at(binding),
                             .null_equal = true});
    }
    return Rewritten{.node = Make(JoinNode{.kind = JoinKind::kLeft,
                                           .left = single.left,
                                           .right = values,
                                           .keys = std::move(keys),
                                           .build = BuildSide::kRight,
                                           .estimate = single.estimate,
                                           .span = single.span}),
                     .right = values};
  }
  correlation.Record("scalar", TraceOutcome::kApplied, "partitioned_maps");
  return PartitionedBlock(correlation, *spine);
}

bool IsUnionFormula(const SetOperationNode& node) {
  return std::ranges::all_of(node.formula, [](const SetTerm& term) {
    return term.kind == SetTermKind::kInput || term.kind == SetTermKind::kUnion;
  });
}

bool IsSetOperationRooted(const LogicalNode& node) {
  if (const auto* compute = std::get_if<ComputeNode>(&node)) {
    return IsSetOperationRooted(*compute->input);
  }
  return std::holds_alternative<UnionAllNode>(node) ||
         std::holds_alternative<SetOperationNode>(node);
}

bool CarriesLeftBinding(JoinKind kind) {
  const auto traits = Traits(kind);
  return traits.filters_left || traits.appends_mark || traits.one_row;
}

const LogicalNode* MixedGroupingBlock(const LogicalNode& node) {
  if (const auto* sets = std::get_if<GroupingSetsNode>(&node)) {
    const auto empty =
        std::ranges::count_if(sets->sets, [](const auto& set) { return set.empty(); });
    return empty > 0 && empty < std::ssize(sets->sets) ? &node : nullptr;
  }
  if (const auto* limit = std::get_if<LimitNode>(&node)) {
    return limit->limit != 0 ? MixedGroupingBlock(*limit->input) : nullptr;
  }
  if (std::holds_alternative<ComputeNode>(node) || std::holds_alternative<ProjectNode>(node) ||
      std::holds_alternative<SortNode>(node) || std::holds_alternative<GroupAggregateNode>(node) ||
      std::holds_alternative<FilterNode>(node)) {
    return MixedGroupingBlock(*InputsOf(node).front());
  }
  if (const auto* join = std::get_if<JoinNode>(&node)) {
    return CarriesLeftBinding(join->kind) && FreeVariables(*join->right).empty()
               ? MixedGroupingBlock(*join->left)
               : nullptr;
  }
  if (const auto* join = std::get_if<DependentJoinNode>(&node)) {
    return CarriesLeftBinding(join->kind) ? MixedGroupingBlock(*join->left) : nullptr;
  }
  return nullptr;
}

bool HasCorrelatedMixedGrouping(const LogicalNodePtr& node) {
  if (std::holds_alternative<GroupingSetsNode>(*node)) {
    return MixedGroupingBlock(*node) != nullptr && !FreeVariables(*node).empty();
  }
  return std::ranges::any_of(InputsOf(*node), HasCorrelatedMixedGrouping);
}

// Every written empty set emits a row. A DISTINCT above the grouping can
// collapse these witnesses, and HAVING may reject them all.
int64_t GuaranteedGroupingRows(const LogicalNode& node) {
  if (const auto* sets = std::get_if<GroupingSetsNode>(&node)) {
    return Narrow<int64_t>(
        std::ranges::count_if(sets->sets, [](const auto& set) { return set.empty(); }));
  }
  if (const auto* limit = std::get_if<LimitNode>(&node)) {
    return std::min(std::max(int64_t{0}, GuaranteedGroupingRows(*limit->input) - limit->offset),
                    limit->limit.value_or(std::numeric_limits<int64_t>::max()));
  }
  if (const auto* distinct = std::get_if<GroupAggregateNode>(&node)) {
    return std::min(int64_t{1}, GuaranteedGroupingRows(*distinct->input));
  }
  if (const auto* all = std::get_if<UnionAllNode>(&node)) {
    int64_t rows = 0;
    for (const auto& arm : all->inputs) {
      rows = std::max(rows, GuaranteedGroupingRows(*arm));
    }
    return rows;
  }
  if (std::holds_alternative<ComputeNode>(node) || std::holds_alternative<ProjectNode>(node) ||
      std::holds_alternative<SortNode>(node)) {
    return GuaranteedGroupingRows(*InputsOf(node).front());
  }
  return 0;
}

bool SkippableExistenceValues(const LogicalNode& node, bool binding_windows) {
  return std::holds_alternative<ProjectNode>(node) || std::holds_alternative<ComputeNode>(node) ||
         (binding_windows &&
          (std::holds_alternative<SortNode>(node) || std::holds_alternative<WindowNode>(node)));
}

// Evaluate each correlated operation for the complete binding tuple.
class DomainBindings {
 public:
  struct Rows {
    LogicalNodePtr node;
    std::vector<BoundColumn> bindings;
  };

  DomainBindings(const Correlation& correlation, LogicalNodePtr source,
                 std::vector<BoundColumn> bindings, bool carry_through_joins, bool mixed_grouping,
                 bool slices, bool binding_windows)
      : correlation_(correlation),
        source_(std::move(source)),
        bindings_(std::move(bindings)),
        carry_through_joins_(carry_through_joins),
        mixed_grouping_(mixed_grouping),
        slices_(slices),
        binding_windows_(binding_windows) {}

  arrow::Result<Rows> Apply(const LogicalNodePtr& node, int64_t witness_limit = 0,
                            bool preserve_payload = false) {
    const bool existence = witness_limit == 1;
    if ((mixed_grouping_ || slices_ || binding_windows_) && existence && !preserve_payload &&
        SkippableExistenceValues(*node, binding_windows_)) {
      if (std::holds_alternative<WindowNode>(*node)) {
        correlation_.Record("window", TraceOutcome::kApplied, "unused_exists_window");
      }
      // These stages preserve the existence of a witness. DISTINCT and
      // set operations still request their payload, and OFFSET counts rows.
      return Apply(InputsOf(*node).front(), witness_limit);
    }
    if (FreeVariables(*node).empty()) {
      if (witness_limit != 0) {
        correlation_.Record("domain_operation", TraceOutcome::kApplied,
                            existence ? "one_witness" : "scalar_cardinality_witnesses");
        // Select the witnesses after the complete independent arm has run.
        return Attach(
            Make(LimitNode{.input = node, .limit = witness_limit, .span = correlation_.join.span}),
            {});
      }
      return Attach(node, {});
    }
    if (const auto* window = std::get_if<WindowNode>(node.get());
        binding_windows_ && window != nullptr) {
      correlation_.Record("window", TraceOutcome::kApplied, "partition_by_binding");
      // Every call runs on the complete input of one binding. A witness
      // limit must stay above this cardinality-preserving stage.
      ARROW_ASSIGN_OR_RAISE(auto rows, Apply(window->input));
      const auto rebound =
          RebindFreeColumns(WithInputs(*node, {nullptr}), Replacements(rows.bindings));
      auto bound = std::get<WindowNode>(*rebound);
      for (auto& call : bound.calls) {
        call.partition_by.insert(call.partition_by.end(), rows.bindings.begin(),
                                 rows.bindings.end());
      }
      bound.input = std::move(rows.node);
      rows.node = Make(std::move(bound));
      return rows;
    }
    if (const auto* all = std::get_if<UnionAllNode>(node.get())) {
      return Combine(*all, witness_limit);
    }
    if (const auto* set = std::get_if<SetOperationNode>(node.get())) {
      return CombineSet(*set, existence);
    }
    if (slices_) {
      if (const auto* limit = std::get_if<LimitNode>(node.get())) {
        return Slice(*limit, existence && !preserve_payload);
      }
    }
    if (mixed_grouping_ && existence && !preserve_payload) {
      if (const auto* limit = std::get_if<LimitNode>(node.get())) {
        ARROW_ASSIGN_OR_RAISE(auto rows, Apply(limit->input, limit->offset == 0 ? 1 : 0));
        if (limit->offset != 0) {
          rows = ExistenceOffset(std::move(rows), *limit);
        }
        return rows;
      }
    }
    if (const auto* sort = std::get_if<SortNode>(node.get());
        !slices_ && mixed_grouping_ && sort != nullptr &&
        MixedGroupingBlock(*sort->input) != nullptr) {
      // These consumers do not observe row order. EXISTS counts past OFFSET.
      // Row-changing LIMIT or OFFSET in a scalar or membership block needs SQ14.
      return Apply(sort->input, witness_limit, preserve_payload);
    }
    if (carry_through_joins_) {
      if (const auto* dependent = std::get_if<DependentJoinNode>(node.get())) {
        correlation_.Record("domain_operation", TraceOutcome::kApplied, "dependent_probe");
        ARROW_ASSIGN_OR_RAISE(auto left, Apply(dependent->left));
        left.node = RebindFreeColumns(WithInputs(*node, {left.node, dependent->right}),
                                      Replacements(left.bindings));
        return left;
      }
      if (const auto* join = std::get_if<JoinNode>(node.get())) {
        if (mixed_grouping_ && CarriesLeftBinding(join->kind) &&
            FreeVariables(*join->right).empty()) {
          correlation_.Record("domain_operation", TraceOutcome::kApplied, "independent_right");
          ARROW_ASSIGN_OR_RAISE(auto left, Apply(join->left));
          left.node = RebindFreeColumns(WithInputs(*node, {left.node, join->right}),
                                        Replacements(left.bindings));
          return left;
        }
        return ApplyJoin(*join);
      }
    }
    if (const auto* filter = std::get_if<FilterNode>(node.get())) {
      if (carry_through_joins_) {
        if (auto restricted = FilterBeforeDependent(*filter)) {
          correlation_.Record("domain_operation", TraceOutcome::kApplied,
                              "filter_before_dependent");
          return Apply(restricted);
        }
      }
      if (const auto* compute = std::get_if<ComputeNode>(filter->input.get());
          compute != nullptr && FreeVariables(*compute->input).empty()) {
        std::vector<ExprPtr> predicates;
        auto remaining = *filter;
        std::erase_if(remaining.predicates, [&](const Predicate& predicate) {
          const auto* expr = predicate.kind == Predicate::Kind::kIsTrue && predicate.column
                                 ? DefinedBy(*compute, predicate.column->id)
                                 : nullptr;
          if (expr == nullptr) {
            return false;
          }
          predicates.push_back(*expr);
          return true;
        });
        if (!predicates.empty()) {
          auto input = compute->input;
          if (witness_limit != 0 && remaining.predicates.empty() &&
              std::ranges::all_of(predicates, [&](const ExprPtr& expr) {
                std::vector<ColumnId> reads;
                CollectColumnIds(*expr, reads);
                return std::ranges::all_of(
                    reads, [&](ColumnId id) { return correlation_.outer.contains(id); });
              })) {
            correlation_.Record("domain_operation", TraceOutcome::kApplied, "outer_only_witnesses");
            input = Make(
                LimitNode{.input = std::move(input), .limit = witness_limit, .span = filter->span});
          }
          Rows rows = Attach(input, predicates);
          remaining.input = WithInputs(*filter->input, {rows.node});
          auto kept = remaining.predicates.empty() ? remaining.input : Make(std::move(remaining));
          rows.node = RebindFreeColumns(kept, Replacements(rows.bindings));
          return rows;
        }
      }
    }
    if (!std::holds_alternative<FilterNode>(*node) && !std::holds_alternative<ComputeNode>(*node) &&
        !std::holds_alternative<ProjectNode>(*node) && !std::holds_alternative<SortNode>(*node) &&
        !std::holds_alternative<AggregateNode>(*node) &&
        !std::holds_alternative<GroupAggregateNode>(*node) &&
        !((mixed_grouping_ || slices_) && std::holds_alternative<GroupingSetsNode>(*node))) {
      return carry_through_joins_
                 ? correlation_.Refuse("unsupported_domain_input",
                                       "with an unsupported input to the binding domain")
                 : correlation_.Refuse("unsupported_set_arm",
                                       "with an unsupported correlated set-operation arm");
    }
    const bool preserve_witness = std::holds_alternative<ProjectNode>(*node) ||
                                  std::holds_alternative<ComputeNode>(*node) ||
                                  std::holds_alternative<SortNode>(*node);
    ARROW_ASSIGN_OR_RAISE(Rows rows, Apply(InputsOf(*node).front(),
                                           preserve_witness ? witness_limit : 0, preserve_payload));
    auto rebound = RebindFreeColumns(WithInputs(*node, {nullptr}), Replacements(rows.bindings));
    if (const auto* aggregate = std::get_if<AggregateNode>(rebound.get())) {
      return Aggregate(*aggregate, std::move(rows));
    }
    if (const auto* sets = std::get_if<GroupingSetsNode>(rebound.get())) {
      return GroupingSets(*sets, std::move(rows));
    }
    if (const auto* group = std::get_if<GroupAggregateNode>(rebound.get())) {
      auto grouped = *group;
      AddGroupKeys(grouped, rows.bindings);
      grouped.input = std::move(rows.node);
      rows.node = Make(std::move(grouped));
    } else if (const auto* project = std::get_if<ProjectNode>(rebound.get())) {
      rows.node = Project(*project, rows);
    } else {
      rows.node = WithInputs(*rebound, {std::move(rows.node)});
    }
    return rows;
  }

  arrow::Result<Rewritten> BindingMembershipMark(JoinNode join, const JoinKey& membership) const {
    const auto original_probe = join.left;
    // Binder::InKeyType has already checked that both operands share a supported hash type.
    auto probes = bindings_;
    if (!std::ranges::contains(probes, membership.left.id, &BoundColumn::id)) {
      probes.push_back(membership.left);
    }
    std::set<ColumnId> ids;
    for (const auto& probe : probes) {
      ids.insert(probe.id);
    }
    const auto source = ExactBindingSource(original_probe, std::move(ids));
    if (source == nullptr || FirstUnsafeInnerNode(source, /*guarded=*/true) != nullptr ||
        HasOrderSensitiveAggregate(source)) {
      return correlation_.Refuse("inexact_probe",
                                 "without an exact, replayable probe for per-binding membership");
    }
    // Reduce one stream of selected candidates. Independent lookups could
    // disagree on a tied window result or pick different rows under LIMIT.
    auto distinct = Domain(source, probes);
    join.left = distinct.node;
    join.kind = JoinKind::kInner;
    join.mark = kNoColumnId;
    join.estimate.reset();
    for (std::size_t i = 0; i < join.keys.size(); ++i) {
      join.keys[i].left = distinct.bindings[i];
    }
    JoinKey pair = membership;
    const auto probe = std::ranges::find(probes, membership.left.id, &BoundColumn::id);
    pair.left = distinct.bindings.at(Narrow<std::size_t>(probe - probes.begin()));
    const auto flag = [](Int128 code) {
      return std::make_shared<const Expr>(
          Expr{.node = ConstantExpr{.value = {.type = LogicalType::kInteger, .value = code}},
               .type = LogicalType::kInteger});
    };
    const auto match = MembershipMatch(pair, /*nulls_match=*/false);
    const auto candidate =
        std::make_shared<const Expr>(Expr{.node = CaseExpr{.whens = {match, IsNullValue(match)},
                                                           .thens = {flag(2), flag(1)},
                                                           .otherwise = flag(0)},
                                          .type = LogicalType::kInteger,
                                          .name = "membership_candidate"});
    const BoundColumn code{.id = Fresh(), .name = candidate->name, .type = candidate->type};
    const BoundColumn best{.id = Fresh(), .name = "membership_best", .type = code.type};
    const auto span = join.span;
    const auto selected = join.right;
    GroupAggregateNode group{
        .input = Make(ComputeNode{
            .input = Make(std::move(join)), .exprs = {candidate}, .ids = {code.id}, .span = span}),
        .aggregates =
            {{.kind = AggKind::kMax, .arg = code, .type = best.type, .id = best.id, .span = span}},
        .span = span};
    AddGroupKeys(group, distinct.bindings);
    JoinNode result{.kind = JoinKind::kLeft,
                    .left = original_probe,
                    .right = Make(std::move(group)),
                    .build = BuildSide::kRight,
                    .span = span};
    for (std::size_t i = 0; i < probes.size(); ++i) {
      result.keys.push_back({.left = probes[i], .right = distinct.bindings[i], .null_equal = true});
    }
    const auto equals = [&](Int128 value) {
      return std::make_shared<const Expr>(Expr{
          .node =
              PredicateExpr{.predicate = Predicate{.kind = Predicate::Kind::kCompare,
                                                   .column = BoundColumn{.type = best.type},
                                                   .op = CompareOp::kEq,
                                                   .constant = {.type = best.type, .value = value}},
                            .operands = {ColumnValue(best)}},
          .type = LogicalType::kBoolean});
    };
    const auto unknown = std::make_shared<const Expr>(Expr{
        .node = ConstantExpr{.value = {.type = LogicalType::kBoolean, .value = std::monostate{}}},
        .type = LogicalType::kBoolean,
        .name = "NULL"});
    const auto value =
        std::make_shared<const Expr>(Expr{.node = CaseExpr{.whens = {equals(1), IsNullValue(best)},
                                                           .thens = {unknown, IsNullValue(flag(0))},
                                                           .otherwise = equals(2)},
                                          .type = LogicalType::kBoolean,
                                          .name = "membership_mark"});
    return Rewritten{.node = Make(ComputeNode{.input = Make(std::move(result)),
                                              .exprs = {value},
                                              .ids = {correlation_.join.mark},
                                              .span = span}),
                     .right = selected};
  }

 private:
  static LogicalNodePtr Project(ProjectNode project, const Rows& rows) {
    for (const BoundColumn& binding : rows.bindings) {
      project.columns.push_back(binding);
      project.ids.push_back(binding.id);
      if (!project.constants.empty()) {
        project.constants.emplace_back();
      }
    }
    project.input = rows.node;
    return Make(std::move(project));
  }

  arrow::Result<Rows> Slice(const LimitNode& limit, bool existence) {
    const bool empty = limit.limit == 0 || limit.offset == std::numeric_limits<int64_t>::max();
    if (existence && !empty) {
      auto input = limit.input;
      // The order and selected values cannot affect the number of witnesses.
      while (SkippableExistenceValues(*input, binding_windows_) ||
             std::holds_alternative<SortNode>(*input)) {
        input = InputsOf(*input).front();
      }
      ARROW_ASSIGN_OR_RAISE(auto rows, Apply(input, limit.offset == 0 ? 1 : 0));
      return limit.offset == 0 ? std::move(rows) : ExistenceOffset(std::move(rows), limit);
    }
    const auto* project = std::get_if<ProjectNode>(limit.input.get());
    const auto* sort =
        std::get_if<SortNode>((project == nullptr ? limit.input : project->input).get());
    const auto& input = sort == nullptr ? limit.input : sort->input;
    // A witness cap here would change the slice. Also keep payload through set
    // operations, even when the ultimate consumer only tests existence.
    ARROW_ASSIGN_OR_RAISE(auto rows, Apply(input, 0, /*preserve_payload=*/true));
    std::vector<SortKey> order;
    if (sort != nullptr && !empty) {
      if (std::ranges::any_of(sort->keys, [](const SortKey& key) {
            return key.column.type == LogicalType::kBoolean;
          })) {
        return correlation_.Refuse("boolean_order_key", "with a BOOLEAN per-binding ordering key");
      }
      const auto rebound =
          RebindFreeColumns(WithInputs(LogicalNode{*sort}, {nullptr}), Replacements(rows.bindings));
      order = std::get<SortNode>(*rebound).keys;
    }
    rows.node = NumberAndSliceBindings(std::move(rows.node), limit, rows.bindings, std::move(order),
                                       sort == nullptr ? limit.span : sort->span, Fresh());
    if (sort != nullptr && project != nullptr) {
      const auto rebound = RebindFreeColumns(WithInputs(LogicalNode{*project}, {nullptr}),
                                             Replacements(rows.bindings));
      rows.node = Project(std::get<ProjectNode>(*rebound), rows);
    }
    return rows;
  }

  LogicalNodePtr FilterBeforeDependent(const FilterNode& filter) const {
    const auto* compute = std::get_if<ComputeNode>(filter.input.get());
    if (compute == nullptr) {
      return nullptr;
    }
    std::vector<LogicalNodePtr> intervening;
    auto input = compute->input;
    while (input != nullptr && (std::holds_alternative<FilterNode>(*input) ||
                                std::holds_alternative<ComputeNode>(*input))) {
      intervening.push_back(input);
      input = InputsOf(*input).front();
    }
    const auto* dependent = std::get_if<DependentJoinNode>(input.get());
    if (dependent == nullptr) {
      return nullptr;
    }
    ComputeNode early_compute{.input = dependent->left, .span = compute->span};
    ComputeNode late_compute{.span = compute->span};
    auto available = OutputIds(*dependent->left);
    const auto available_before = [&](ColumnId id) {
      return correlation_.outer.contains(id) || std::ranges::contains(available, id);
    };
    for (std::size_t i = 0; i < compute->ids.size(); ++i) {
      std::vector<ColumnId> reads;
      CollectColumnIds(*compute->exprs[i], reads);
      auto& target = std::ranges::all_of(reads, available_before) ? early_compute : late_compute;
      target.ids.push_back(compute->ids[i]);
      target.exprs.push_back(compute->exprs[i]);
    }
    available.insert(available.end(), early_compute.ids.begin(), early_compute.ids.end());
    FilterNode early_filter{.span = filter.span};
    FilterNode late_filter{.span = filter.span};
    for (const Predicate& predicate : filter.predicates) {
      const auto available_operand = [&](const std::optional<BoundColumn>& operand) {
        return !operand || available_before(operand->id);
      };
      auto& target = available_operand(predicate.column) && available_operand(predicate.other)
                         ? early_filter
                         : late_filter;
      target.predicates.push_back(predicate);
    }
    if (early_filter.predicates.empty()) {
      return nullptr;
    }
    // The domain's safety check proved these expressions total. Apply the
    // independent conjuncts before the subquery reads the middle rows.
    early_filter.input = dependent->left;
    if (!early_compute.ids.empty()) {
      early_filter.input = Make(std::move(early_compute));
    }
    auto out = *dependent;
    out.left = Make(std::move(early_filter));
    late_compute.input = Make(std::move(out));
    for (const auto& step : std::ranges::reverse_view(intervening)) {
      late_compute.input = WithInputs(*step, {std::move(late_compute.input)});
    }
    if (late_compute.ids.empty()) {
      late_filter.input = std::move(late_compute.input);
    } else {
      late_filter.input = Make(std::move(late_compute));
    }
    if (late_filter.predicates.empty()) {
      return late_filter.input;
    }
    return Make(std::move(late_filter));
  }

  arrow::Result<Rows> ApplyJoin(JoinNode join) {
    if (join.kind != JoinKind::kInner && join.kind != JoinKind::kLeft &&
        join.kind != JoinKind::kFull) {
      return correlation_.Refuse("unsupported_domain_join",
                                 "with an unsupported join in the binding domain");
    }
    const bool left_reads = !FreeVariables(*join.left).empty();
    const bool right_reads = !FreeVariables(*join.right).empty();
    // A side that can emit an unmatched row must carry the binding, even
    // when it is independent. For an inner join, one bound side suffices.
    const bool bind_left = left_reads || join.kind != JoinKind::kInner || !right_reads;
    const bool bind_right = right_reads || join.kind == JoinKind::kFull;
    if (correlation_.trace != nullptr && correlation_.trace->WantsDecision("domain_operation")) {
      const auto* side = bind_left ? "bind_left" : "bind_right";
      correlation_.trace->Decision("unnest", "domain_operation", TraceOutcome::kApplied,
                                   bind_left && bind_right ? "bind_both" : side,
                                   {{"node_id", correlation_.trace->NodeId(correlation_.origin)},
                                    {"kind", std::to_underlying(join.kind)},
                                    {"left_correlated", left_reads},
                                    {"right_correlated", right_reads},
                                    {"bindings", bindings_.size()}});
    }
    Rows left{.node = join.left, .bindings = {}};
    Rows right{.node = join.right, .bindings = {}};
    if (bind_left) {
      ARROW_ASSIGN_OR_RAISE(left, Apply(join.left));
    }
    if (bind_right) {
      ARROW_ASSIGN_OR_RAISE(right, Apply(join.right));
    }
    if (bind_left && bind_right) {
      for (std::size_t i = 0; i < bindings_.size(); ++i) {
        join.keys.push_back(
            {.left = left.bindings[i], .right = right.bindings[i], .null_equal = true});
      }
    }
    join.left = std::move(left.node);
    join.right = std::move(right.node);
    auto replacements = Replacements(bind_left ? left.bindings : right.bindings);
    auto joined = RebindFreeColumns(Make(join), std::move(replacements));
    if (join.kind != JoinKind::kFull) {
      return Rows{.node = std::move(joined),
                  .bindings = bind_left ? std::move(left.bindings) : std::move(right.bindings)};
    }
    // Both inputs of a FULL join can be padded. Recover the binding from the
    // row's surviving side, including when its value is itself NULL.
    ComputeNode binding{.input = std::move(joined), .span = join.span};
    for (std::size_t i = 0; i < left.bindings.size(); ++i) {
      auto& key = left.bindings[i];
      binding.exprs.push_back(std::make_shared<const Expr>(
          Expr{.node = CaseExpr{.whens = {nullptr},
                                .thens = {ColumnValue(key)},
                                .otherwise = ColumnValue(right.bindings[i])},
               .type = key.type,
               .name = key.name}));
      key.id = Fresh();
      binding.ids.push_back(key.id);
    }
    return Rows{.node = Make(std::move(binding)), .bindings = std::move(left.bindings)};
  }

  ColumnId Fresh() const {
    auto& id = correlation_.last_id;
    id = ColumnId{std::to_underlying(id) + 1};
    return id;
  }

  Rows Domain(const LogicalNodePtr& source, std::vector<BoundColumn> columns) const {
    const auto clone = CloneInput(source, correlation_.last_id);
    GroupAggregateNode distinct{.input = clone.node, .span = correlation_.join.span};
    for (auto& column : columns) {
      distinct.keys.push_back(clone.Rename(column));
      column.id = Fresh();
      distinct.key_ids.push_back(column.id);
    }
    return {.node = Make(std::move(distinct)), .bindings = std::move(columns)};
  }

  std::map<ColumnId, ColumnId> Replacements(std::span<const BoundColumn> columns) const {
    std::map<ColumnId, ColumnId> ids;
    for (std::size_t i = 0; i < columns.size(); ++i) {
      ids.emplace(bindings_[i].id, columns[i].id);
    }
    return ids;
  }

  Rows Attach(const LogicalNodePtr& input, std::span<const ExprPtr> predicates) const {
    Rows domain = Domain(source_, bindings_);
    const auto bindings = Replacements(domain.bindings);
    ComputeNode outer_keys{.input = domain.node, .span = correlation_.join.span};
    ComputeNode inner_keys{.input = input, .span = correlation_.join.span};
    JoinNode join{.kind = JoinKind::kInner,
                  .left = domain.node,
                  .right = input,
                  .build = ChooseBuildSide(EstimateRows(*domain.node, correlation_.trace),
                                           EstimateRows(*input, correlation_.trace),
                                           correlation_.build_side_ratio, correlation_.trace),
                  .span = correlation_.join.span};
    for (const ExprPtr& expr : predicates) {
      const auto key = AsKey(*expr, correlation_.outer);
      if (key && IsExactWidening(key->outer_type, key->key_type) &&
          IsExactWidening(key->inner_type, key->key_type)) {
        const auto key_column = [&](BoundColumn column, ComputeNode& compute) {
          const auto value = ScalarKeyColumn(WidenTo(ColumnValue(column), key->key_type), compute,
                                             correlation_.last_id);
          column.id = std::get<ColumnExpr>(value->node).id;
          column.type = value->type;
          column.name = value->name;
          return column;
        };
        join.keys.push_back(JoinKey{
            .left = key_column({.id = bindings.at(key->outer.id),
                                .name = key->outer_name,
                                .type = key->outer_type},
                               outer_keys),
            .right =
                key_column({.id = key->inner.id, .name = key->inner_name, .type = key->inner_type},
                           inner_keys),
            .null_equal = key->null_equal});
      } else {
        const auto rebound = MapColumns(expr, [&](ColumnExpr column) {
          if (const auto at = bindings.find(column.id); at != bindings.end()) {
            column.id = at->second;
          }
          return column;
        });
        if (mixed_grouping_ && IsEquality(*rebound) &&
            AddComputedBindingKey(rebound, domain.bindings, outer_keys, inner_keys, join)) {
          continue;
        }
        join.residual.push_back(rebound);
      }
    }
    if (!outer_keys.ids.empty()) {
      join.left = Make(std::move(outer_keys));
    }
    if (!inner_keys.ids.empty()) {
      join.right = Make(std::move(inner_keys));
    }
    if (correlation_.trace != nullptr && correlation_.trace->WantsDecision("domain_operation")) {
      correlation_.trace->Decision("unnest", "domain_operation", TraceOutcome::kApplied,
                                   "attach_bindings",
                                   {{"node_id", correlation_.trace->NodeId(correlation_.origin)},
                                    {"input_id", correlation_.trace->NodeId(input)},
                                    {"bindings", bindings_.size()},
                                    {"keys", join.keys.size()},
                                    {"residuals", join.residual.size()},
                                    {"build_left", join.build == BuildSide::kLeft}});
    }
    domain.node = Make(std::move(join));
    return domain;
  }

  bool AddComputedBindingKey(const ExprPtr& expr, std::span<const BoundColumn> bindings,
                             ComputeNode& outer, ComputeNode& inner, JoinNode& join) const {
    std::set<ColumnId> outer_ids;
    for (const auto& binding : bindings) {
      outer_ids.insert(binding.id);
    }
    const auto normalized =
        NormalizeEqualityKey(expr, /*computed_pass=*/true, outer_ids, OutputIds(*inner.input),
                             outer, inner, correlation_.last_id);
    if (normalized == expr) {
      return false;
    }
    outer_ids.insert(outer.ids.begin(), outer.ids.end());
    const auto key = AsKey(*normalized, outer_ids);
    ANTB1_CHECK(key.has_value());
    join.keys.push_back(
        {.left = {.id = key->outer.id, .name = key->outer_name, .type = key->key_type},
         .right = {.id = key->inner.id, .name = key->inner_name, .type = key->key_type},
         .null_equal = key->null_equal});
    return true;
  }

  static JoinNode PadBindings(const Rows& domain, Rows input, SourceSpan span) {
    JoinNode padded{.kind = JoinKind::kLeft,
                    .left = domain.node,
                    .right = std::move(input.node),
                    .build = BuildSide::kRight,
                    .span = span};
    for (std::size_t i = 0; i < domain.bindings.size(); ++i) {
      padded.keys.push_back(
          {.left = domain.bindings[i], .right = input.bindings[i], .null_equal = true});
    }
    return padded;
  }

  BoundColumn MarkAggregateInput(JoinNode& padded, std::vector<AggregateCall>& calls,
                                 std::string_view name) const {
    const BoundColumn present{
        .id = Fresh(), .name = std::string(name), .type = LogicalType::kInteger};
    padded.right = Make(
        ComputeNode{.input = std::move(padded.right),
                    .exprs = {std::make_shared<const Expr>(Expr{
                        .node = ConstantExpr{.value = {.type = present.type, .value = Int128{1}}},
                        .type = present.type,
                        .name = "1"})},
                    .ids = {present.id},
                    .span = padded.span});
    for (auto& call : calls) {
      if (call.kind == AggKind::kCountStar) {
        call.kind = AggKind::kCount;
        call.arg = present;
      }
    }
    return present;
  }

  Rows Aggregate(const AggregateNode& aggregate, Rows input) const {
    GroupAggregateNode group{.aggregates = aggregate.aggregates, .span = aggregate.span};
    // Pad after computing arguments so COUNT(COALESCE(x, 0)) sees no input value.
    Rows domain = Domain(source_, bindings_);
    auto padded = PadBindings(domain, std::move(input), aggregate.span);
    if (std::ranges::any_of(group.aggregates, [](const AggregateCall& call) {
          return call.kind == AggKind::kCountStar;
        })) {
      MarkAggregateInput(padded, group.aggregates, "union_input_row");
    }
    group.input = Make(std::move(padded));
    AddGroupKeys(group, domain.bindings);
    domain.node = Make(std::move(group));
    return domain;
  }

  Rows GroupingSets(GroupingSetsNode group, Rows input) const {
    Rows domain = Domain(source_, bindings_);
    auto padded = PadBindings(domain, std::move(input), group.span);
    auto present = MarkAggregateInput(padded, group.aggregates, "grouping_input_row");
    const std::size_t marker = group.keys.size();
    group.keys.push_back(present);
    present.id = Fresh();
    group.key_ids.push_back(present.id);
    const BoundColumn rolled_up{
        .id = Fresh(), .name = "grouping_input_rolled_up", .type = LogicalType::kBigInt};
    group.grouping.push_back({.args = {marker}, .id = rolled_up.id, .span = group.span});
    // Only the original empty sets roll up the marker. Detail sets must have
    // a real input row, including those whose written keys are all NULL.
    for (auto& set : group.sets) {
      if (!set.empty()) {
        set.push_back(marker);
      }
    }
    for (auto& binding : domain.bindings) {
      const auto key = group.keys.size();
      group.keys.push_back(binding);
      binding.id = Fresh();
      group.key_ids.push_back(binding.id);
      for (auto& set : group.sets) {
        set.push_back(key);
      }
    }
    group.input = Make(std::move(padded));
    const auto real_row =
        ConditionOf(Predicate{.kind = Predicate::Kind::kIsNotNull, .column = present}, present);
    const auto empty_set =
        ConditionOf(Predicate{.kind = Predicate::Kind::kCompare,
                              .column = rolled_up,
                              .op = CompareOp::kEq,
                              .constant = Constant{.type = rolled_up.type, .value = Int128{1}}},
                    rolled_up);
    const auto keep = std::make_shared<const Expr>(
        Expr{.node = BoolExpr{.op = BoolOp::kOr, .args = {real_row, empty_set}},
             .type = LogicalType::kBoolean,
             .name = "real_grouping_set_row"});
    const auto span = group.span;
    domain.node = FilterOnExpression(Make(std::move(group)), keep, correlation_.last_id, span);
    return domain;
  }

  Rows ExistenceOffset(Rows rows, const LimitNode& limit) const {
    const BoundColumn count{.id = Fresh(), .name = "exists_count", .type = LogicalType::kBigInt};
    GroupAggregateNode group{.input = std::move(rows.node),
                             .aggregates = {{.kind = AggKind::kCountStar,
                                             .type = count.type,
                                             .id = count.id,
                                             .span = limit.span}},
                             .span = limit.span};
    AddGroupKeys(group, rows.bindings);
    rows.node = Make(FilterNode{
        .input = Make(std::move(group)),
        .predicates = {{.kind = Predicate::Kind::kCompare,
                        .column = count,
                        .op = CompareOp::kGt,
                        .constant = {.type = count.type, .value = Int128{limit.offset}}}},
        .span = limit.span});
    return rows;
  }

  void AddGroupKeys(GroupAggregateNode& group, std::vector<BoundColumn>& columns) const {
    for (auto& column : columns) {
      if (const auto key = std::ranges::find(group.keys, column.id, &BoundColumn::id);
          key != group.keys.end()) {
        column.id = group.key_ids.at(Narrow<std::size_t>(key - group.keys.begin()));
        continue;
      }
      group.keys.push_back(column);
      column.id = Fresh();
      group.key_ids.push_back(column.id);
    }
  }

  // Ordinals distinguish copies only within a payload and binding. Comparing
  // them with an independent arm's grouped counts implements bag subtraction
  // or intersection. Renumber after each subtraction in a flattened chain.
  LogicalNodePtr ApplyRightCount(JoinNode join, std::span<const BoundColumn> bindings) const {
    const BoundColumn ordinal{.id = Fresh(), .name = "set_ordinal", .type = LogicalType::kBigInt};
    const BoundColumn count{.id = Fresh(), .name = "set_count", .type = LogicalType::kBigInt};
    WindowCall prefix{.partition_by = {bindings.begin(), bindings.end()},
                      .frame = WindowCall::Frame::kRowsPrefix,
                      .frame_omitted = false,
                      .name = ordinal.name,
                      .id = ordinal.id,
                      .span = join.span,
                      .over_span = join.span};
    GroupAggregateNode counts{.input = std::move(join.right),
                              .aggregates = {{.kind = AggKind::kCountStar,
                                              .type = count.type,
                                              .id = count.id,
                                              .span = join.span}},
                              .span = join.span};
    for (auto& key : join.keys) {
      if (!std::ranges::contains(prefix.partition_by, key.left.id, &BoundColumn::id)) {
        prefix.partition_by.push_back(key.left);
      }
      const auto grouped = std::ranges::find(counts.keys, key.right.id, &BoundColumn::id);
      if (grouped == counts.keys.end()) {
        counts.keys.push_back(key.right);
        counts.key_ids.push_back(Fresh());
        key.right.id = counts.key_ids.back();
      } else {
        key.right.id = counts.key_ids.at(Narrow<std::size_t>(grouped - counts.keys.begin()));
      }
    }
    join.left = Make(
        WindowNode{.input = std::move(join.left), .calls = {std::move(prefix)}, .span = join.span});
    join.right = Make(std::move(counts));
    join.residual.push_back(std::make_shared<const Expr>(Expr{
        .node = PredicateExpr{.predicate =
                                  Predicate{.kind = Predicate::Kind::kCompareColumns,
                                            .column = BoundColumn{.index = 0, .type = ordinal.type},
                                            .other = BoundColumn{.index = 1, .type = count.type},
                                            .op = CompareOp::kLe},
                              .operands = {ColumnValue(ordinal), ColumnValue(count)}},
        .type = LogicalType::kBoolean,
        .name = "set_ordinal <= set_count"}));
    return Make(std::move(join));
  }

  Rows IndependentRights(SetOperationNode node, Rows left, bool count_copies) const {
    const auto kind = node.formula.back().kind;
    const bool subtract = kind == SetTermKind::kExcept || kind == SetTermKind::kExceptAll;
    for (std::size_t i = 1; i < node.inputs.size(); ++i) {
      JoinNode filter{.kind = subtract ? JoinKind::kAnti : JoinKind::kSemi,
                      .left = std::move(left.node),
                      .right = node.inputs[i],
                      .span = node.span};
      filter.estimate = EstimateRows(*filter.left, correlation_.trace);
      filter.build =
          ChooseBuildSide(filter.estimate, EstimateRows(*filter.right, correlation_.trace),
                          correlation_.build_side_ratio, correlation_.trace);
      for (std::size_t j = 0; j < node.columns.front().size(); ++j) {
        filter.keys.push_back(
            {.left = node.columns.front()[j], .right = node.columns[i].at(j), .null_equal = true});
      }
      left.node = count_copies ? ApplyRightCount(std::move(filter), left.bindings)
                               : Make(std::move(filter));
    }
    auto payload = std::move(node.columns.front());
    payload.insert(payload.end(), left.bindings.begin(), left.bindings.end());
    if (count_copies) {
      return WithOutputBindings(ProjectNode{.input = std::move(left.node),
                                            .columns = std::move(payload),
                                            .ids = std::move(node.ids),
                                            .span = node.span});
    }
    node.inputs = {std::move(left.node)};
    node.columns = {std::move(payload)};
    node.formula = {{.kind = SetTermKind::kInput}, {.kind = SetTermKind::kUnion, .operands = 1}};
    return WithOutputBindings(std::move(node));
  }

  static bool WorthCountingIndependentRights(const SetOperationNode& node, PlannerTrace* trace) {
    // The native set operator streams its inputs. Keep it when numbering the
    // left arm would materialize many rows just to avoid a small lookup.
    constexpr int64_t kMaxEstimatedLeftRows = 65'536;
    constexpr int64_t kLeftToRightRatio = 4;
    const auto left = EstimateRows(*node.inputs.front(), trace);
    if (!left || *left > kMaxEstimatedLeftRows) {
      return false;
    }
    return std::ranges::all_of(std::span(node.inputs).subspan(1), [&](const auto& input) {
      const auto right = EstimateRows(*input, trace);
      return right && Int128{*left} <= Int128{*right} * kLeftToRightRatio;
    });
  }

  static std::optional<Int128> EstimateRankRows(const LogicalNode& node, PlannerTrace* trace) {
    if (const auto rows = EstimateRows(node, trace)) {
      return *rows;
    }
    if (const auto* join = std::get_if<JoinNode>(&node)) {
      const auto left = EstimateRows(*join->left, trace);
      const auto right = EstimateRows(*join->right, trace);
      if (!left || !right) {
        return std::nullopt;
      }
      std::vector<ColumnId> keys;
      keys.reserve(join->keys.size());
      for (const auto& key : join->keys) {
        keys.push_back(key.right.id);
      }
      const auto distinct = keys.empty() ? std::nullopt : DistinctValues(*join->right, keys, trace);
      return Int128{*left} * *right / std::max<int64_t>(1, distinct.value_or(1));
    }
    const auto inputs = InputsOf(node);
    return inputs.size() == 1 ? EstimateRankRows(*inputs.front(), trace) : std::nullopt;
  }

  arrow::Result<Rows> CombineSet(SetOperationNode node, bool existence) {
    if (node.inputs.empty() || node.inputs.size() != node.columns.size() || node.formula.empty()) {
      return correlation_.RefuseShape("invalid_set_formula");
    }
    const auto root = node.formula.back().kind;
    // INTERSECT ALL can discard its counts when the enclosing consumer only
    // observes existence. EXCEPT ALL always needs both sides' counts.
    const bool count_copies =
        root == SetTermKind::kExceptAll || (root == SetTermKind::kIntersectAll && !existence);
    const bool test_presence = root == SetTermKind::kExcept || root == SetTermKind::kIntersect ||
                               (existence && root == SetTermKind::kIntersectAll);
    const auto& join = correlation_.join;
    const bool can_rank = !correlation_.in_nested_scalar_build && !join.guard_membership &&
                          join.middle_key != DependentJoinNode::MiddleKey::kSubstituted;
    if ((test_presence ||
         (count_copies && can_rank && WorthCountingIndependentRights(node, correlation_.trace))) &&
        node.formula.size() - 1 == node.inputs.size() &&
        std::ranges::all_of(
            std::span(node.inputs).subspan(1),
            [](const LogicalNodePtr& input) { return FreeVariables(*input).empty(); }) &&
        std::ranges::all_of(node.columns.front(), [](const BoundColumn& column) {
          return KeyType(column.type, column.type).has_value();
        })) {
      const ColumnId before = correlation_.last_id;
      ARROW_ASSIGN_OR_RAISE(auto left, Apply(node.inputs.front()));
      // Check the bound arm as well as the original input. Attaching D can
      // duplicate even a small scan when the correlation only projects a value.
      constexpr int64_t kMaxEstimatedRankRows = 65'536;
      const auto rows =
          count_copies ? EstimateRankRows(*left.node, correlation_.trace) : std::nullopt;
      if (!count_copies || (rows && *rows <= kMaxEstimatedRankRows)) {
        correlation_.Record("domain_operation", TraceOutcome::kApplied,
                            count_copies ? "independent_counts" : "independent_presence");
        return IndependentRights(std::move(node), std::move(left), count_copies);
      }
      if (correlation_.trace != nullptr && correlation_.trace->WantsDecision("domain_operation")) {
        correlation_.trace->Decision("unnest", "domain_operation", TraceOutcome::kRejected,
                                     rows ? "rank_too_large" : "unknown_rank_rows",
                                     {{"node_id", correlation_.trace->NodeId(correlation_.origin)},
                                      {"rows", TraceCount(rows.value_or(-1))},
                                      {"max_rows", kMaxEstimatedRankRows}});
      }
      correlation_.last_id = before;
    }
    // A mixed formula needs the actual result of each operand, even for EXISTS.
    const bool witnesses = existence && IsUnionFormula(node);
    return Combine(std::move(node), witnesses ? 1 : 0);
  }

  template <class Set>
  arrow::Result<Rows> Combine(Set node, int64_t witness_limit) {
    if (node.inputs.empty() || node.inputs.size() != node.columns.size()) {
      return correlation_.RefuseShape("invalid_set_arms");
    }
    for (std::size_t i = 0; i < node.inputs.size(); ++i) {
      if (correlation_.trace != nullptr && correlation_.trace->WantsDecision("domain_operation")) {
        correlation_.trace->Decision("unnest", "domain_operation", TraceOutcome::kApplied,
                                     "bind_set_arm",
                                     {{"node_id", correlation_.trace->NodeId(correlation_.origin)},
                                      {"input_id", correlation_.trace->NodeId(node.inputs[i])},
                                      {"arm", i},
                                      {"witness_limit", witness_limit},
                                      {"bindings", bindings_.size()}});
      }
      // The set operation reads its arms' payload columns even in witness mode.
      ARROW_ASSIGN_OR_RAISE(auto input,
                            Apply(node.inputs[i], witness_limit, /*preserve_payload=*/true));
      node.inputs[i] = std::move(input.node);
      node.columns[i].insert(node.columns[i].end(), input.bindings.begin(), input.bindings.end());
    }
    return WithOutputBindings(std::move(node));
  }

  template <class Set>
  Rows WithOutputBindings(Set node) const {
    auto columns = bindings_;
    for (auto& column : columns) {
      column.id = Fresh();
      node.ids.push_back(column.id);
    }
    return Rows{.node = Make(std::move(node)), .bindings = std::move(columns)};
  }

  const Correlation& correlation_;
  LogicalNodePtr source_;
  std::vector<BoundColumn> bindings_;
  bool carry_through_joins_;
  bool mixed_grouping_;
  bool slices_;
  bool binding_windows_;
};

struct MembershipArms {
  LogicalNodePtr independent;
  LogicalNodePtr correlated;
};

// A DISTINCT set node stores its whole expression in postfix. Recover the
// root UNION's operands and keep non-UNION subexpressions intact.
UnionAllNode MembershipUnion(const SetOperationNode& node, ColumnId& last_id) {
  UnionAllNode out{.ids = node.ids, .span = node.span};
  std::vector<std::size_t> starts;
  const auto formula = std::span(node.formula);
  for (std::size_t i = 0; i + 1 < formula.size(); ++i) {
    const auto& term = formula[i];
    if (term.kind == SetTermKind::kInput) {
      starts.push_back(i);
    } else {
      starts.resize(starts.size() - term.operands + 1);
    }
  }
  starts.push_back(formula.size() - 1);
  for (std::size_t i = 0; i + 1 < starts.size(); ++i) {
    const auto terms = formula.subspan(starts[i], starts[i + 1] - starts[i]);
    const auto first = terms.front().input;
    if (terms.size() == 1) {
      out.inputs.push_back(node.inputs.at(first));
      out.columns.push_back(node.columns.at(first));
      continue;
    }
    const auto count =
        Narrow<std::size_t>(std::ranges::count(terms, SetTermKind::kInput, &SetTerm::kind));
    const auto inputs = std::span(node.inputs).subspan(first, count);
    const auto columns = std::span(node.columns).subspan(first, count);
    SetOperationNode part{.inputs = {inputs.begin(), inputs.end()},
                          .columns = {columns.begin(), columns.end()},
                          .formula = {terms.begin(), terms.end()},
                          .span = node.span};
    for (auto& term : part.formula) {
      if (term.kind == SetTermKind::kInput) {
        term.input -= first;
      }
    }
    auto output = columns.front();
    for (auto& column : output) {
      last_id = ColumnId{std::to_underlying(last_id) + 1};
      column.id = last_id;
      part.ids.push_back(last_id);
    }
    out.inputs.push_back(Make(std::move(part)));
    out.columns.push_back(std::move(output));
  }
  return out;
}

// For membership, duplicates cannot affect a match or the presence of NULL.
// Both halves can therefore use UNION ALL even when the original removes duplicates.
std::optional<MembershipArms> SplitMembershipArms(const LogicalNode& node, ColumnId& last_id) {
  if (const auto* compute = std::get_if<ComputeNode>(&node)) {
    auto split = SplitMembershipArms(*compute->input, last_id);
    if (split) {
      split->independent = WithInputs(node, {std::move(split->independent)});
      split->correlated = WithInputs(node, {std::move(split->correlated)});
    }
    return split;
  }
  const auto split = [&last_id](const auto& operation) -> std::optional<MembershipArms> {
    UnionAllNode independent{.ids = operation.ids, .span = operation.span};
    UnionAllNode correlated{.ids = operation.ids, .span = operation.span};
    for (std::size_t i = 0; i < operation.inputs.size(); ++i) {
      const auto& input = operation.inputs[i];
      const auto append = [&](UnionAllNode& part, LogicalNodePtr arm) {
        part.inputs.push_back(std::move(arm));
        part.columns.push_back(operation.columns.at(i));
      };
      if (FreeVariables(*input).empty()) {
        append(independent, input);
      } else if (auto inner = SplitMembershipArms(*input, last_id)) {
        append(independent, std::move(inner->independent));
        append(correlated, std::move(inner->correlated));
      } else {
        append(correlated, input);
      }
    }
    if (independent.inputs.empty() || correlated.inputs.empty()) {
      return std::nullopt;
    }
    return MembershipArms{.independent = Make(std::move(independent)),
                          .correlated = Make(std::move(correlated))};
  };
  if (const auto* all = std::get_if<UnionAllNode>(&node)) {
    return split(*all);
  }
  if (const auto* set = std::get_if<SetOperationNode>(&node);
      set != nullptr && !set->formula.empty() && set->formula.back().kind == SetTermKind::kUnion) {
    return IsUnionFormula(*set) ? split(*set) : split(MembershipUnion(*set, last_id));
  }
  return std::nullopt;
}

Rewritten CombineMembershipArms(const Correlation& correlation, JoinNode join,
                                const LogicalNodePtr& independent, const JoinKey& membership) {
  const auto& dependent = correlation.join;
  const auto fresh_mark = [&] {
    auto& id = correlation.last_id;
    id = ColumnId{std::to_underlying(id) + 1};
    return BoundColumn{.id = id, .name = "union_membership", .type = LogicalType::kBoolean};
  };
  const auto standalone = CloneInput(independent, correlation.last_id);
  const BoundColumn left_mark = fresh_mark();
  const BoundColumn right_mark = fresh_mark();
  // A WHERE IN accepts TRUE only. Ordinary marks avoid counting NULLs and
  // replaying the correlated arm for a condition that cannot observe UNKNOWN.
  const bool positive_filter = dependent.kind == JoinKind::kSemi;
  const auto mark_kind = positive_filter ? JoinKind::kMark : JoinKind::kNullAwareMark;
  join.left = Make(
      JoinNode{.kind = mark_kind,
               .left = std::move(join.left),
               .right = standalone.node,
               .keys = {{.left = membership.left, .right = standalone.Rename(membership.right)}},
               .mark = left_mark.id,
               .build = BuildSide::kRight,
               .span = join.span});
  join.kind = mark_kind;
  join.mark = right_mark.id;
  const auto right = join.right;
  if (positive_filter) {
    join.keys.push_back(membership);
  }
  auto marked = positive_filter
                    ? Make(std::move(join))
                    : MembershipLookups(std::move(join), membership, correlation.last_id);
  ExprPtr value = std::make_shared<const Expr>(Expr{
      .node =
          BoolExpr{.op = BoolOp::kOr, .args = {ColumnValue(left_mark), ColumnValue(right_mark)}},
      .type = LogicalType::kBoolean,
      .name = "union_membership"});
  if (dependent.kind == JoinKind::kNullAwareMark) {
    return {.node = Make(ComputeNode{.input = std::move(marked),
                                     .exprs = {std::move(value)},
                                     .ids = {dependent.mark},
                                     .span = dependent.span}),
            .right = right};
  }
  if (dependent.kind == JoinKind::kAnti) {
    value = std::make_shared<const Expr>(
        Expr{.node = BoolExpr{.op = BoolOp::kNot, .args = {std::move(value)}},
             .type = LogicalType::kBoolean,
             .name = "not_in_union"});
  }
  return {.node = FilterOnExpression(std::move(marked), value, correlation.last_id, dependent.span),
          .right = right};
}

LogicalNodePtr IndependentLeftExistence(const LogicalNodePtr& input) {
  auto node = input;
  while (std::holds_alternative<ProjectNode>(*node) || std::holds_alternative<ComputeNode>(*node) ||
         std::holds_alternative<SortNode>(*node)) {
    node = InputsOf(*node).front();
  }
  const auto* join = std::get_if<JoinNode>(node.get());
  if (join == nullptr || join->kind != JoinKind::kLeft || !FreeVariables(*join->left).empty()) {
    return nullptr;
  }
  return join->left;
}

// A zero GROUPING mask can only admit nonempty sets. If a written set
// contains all its arguments, it supplies a witness whenever the input has a row.
// For IN, a selected mask key supplies the same values before and after grouping.
LogicalNodePtr DetailGroupingInput(LogicalNodePtr node, const BoundColumn* item) {
  ColumnId selected = item == nullptr ? kNoColumnId : item->id;
  while (std::holds_alternative<ProjectNode>(*node) || std::holds_alternative<ComputeNode>(*node) ||
         std::holds_alternative<SortNode>(*node)) {
    if (item != nullptr) {
      if (const auto* project = std::get_if<ProjectNode>(node.get())) {
        const auto output = std::ranges::find(project->ids, selected);
        if (output == project->ids.end()) {
          return nullptr;
        }
        const auto index = Narrow<std::size_t>(output - project->ids.begin());
        if (!project->constants.empty() && project->constants.at(index)) {
          return nullptr;
        }
        selected = project->columns.at(index).id;
      } else if (const auto* compute = std::get_if<ComputeNode>(node.get());
                 compute != nullptr && DefinedBy(*compute, selected) != nullptr) {
        return nullptr;
      }
    }
    node = InputsOf(*node).front();
  }
  const auto* filter = std::get_if<FilterNode>(node.get());
  if (filter == nullptr || filter->predicates.size() != 1) {
    return nullptr;
  }
  const auto* sets = std::get_if<GroupingSetsNode>(filter->input.get());
  const auto& predicate = filter->predicates.front();
  const auto* mask = std::get_if<Int128>(&predicate.constant.value);
  if (sets == nullptr || predicate.kind != Predicate::Kind::kCompare ||
      predicate.op != CompareOp::kEq || !predicate.column || mask == nullptr || *mask != 0) {
    return nullptr;
  }
  const auto grouping = std::ranges::find(sets->grouping, predicate.column->id, &GroupingCall::id);
  if (grouping == sets->grouping.end() || !std::ranges::any_of(sets->sets, [&](const auto& set) {
        return std::ranges::all_of(grouping->args,
                                   [&](auto arg) { return std::ranges::contains(set, arg); });
      })) {
    return nullptr;
  }
  if (item == nullptr) {
    return sets->input;
  }
  const auto key = std::ranges::find_if(grouping->args, [&](std::size_t index) {
    return sets->key_ids.at(index) == selected && sets->keys.at(index).type == item->type;
  });
  if (key == grouping->args.end()) {
    return nullptr;
  }
  return Make(ProjectNode{.input = sets->input,
                          .columns = {sets->keys.at(*key)},
                          .ids = {item->id},
                          .span = sets->span});
}

bool KeepRepeatedDetailBindings(const Correlation& correlation, const LogicalNode& source,
                                std::span<const BoundColumn> columns,
                                std::span<const ExprPtr* const> conjuncts) {
  const auto kind = correlation.join.kind;
  if ((kind != JoinKind::kAnti && kind != JoinKind::kNullAwareMark) ||
      !correlation.join.membership || std::ranges::any_of(conjuncts, [&](const ExprPtr* expr) {
        return AsKey(**expr, correlation.outer).has_value();
      })) {
    return false;
  }
  // A keyless lookup can revisit the same candidate rows for every probe.
  // Keep the domain when its estimated binding count is much smaller.
  const auto ids =
      columns | std::views::transform(&BoundColumn::id) | std::ranges::to<std::vector<ColumnId>>();
  return RestrictionIsWorth(DistinctValues(source, ids, correlation.trace),
                            EstimateRows(source, correlation.trace));
}

// A binding-only condition can share one binding for FALSE and UNKNOWN where
// both produce the same result.
struct BindingFilter {
  LogicalNodePtr node;
  ExprPtr condition;
};

std::optional<BindingFilter> UseWindowFilterFlag(const WindowNode& window,
                                                 const std::set<ColumnId>& outer,
                                                 const BoundColumn& flag) {
  const auto* compute = std::get_if<ComputeNode>(window.input.get());
  if (compute == nullptr || window.calls.size() != 1 ||
      window.calls.front().arguments.size() != 1) {
    return std::nullopt;
  }
  const auto argument_id = window.calls.front().arguments.front().id;
  const auto at = std::ranges::find(compute->ids, argument_id);
  if (at == compute->ids.end()) {
    return std::nullopt;
  }
  const auto index = Narrow<std::size_t>(at - compute->ids.begin());
  const auto& argument = compute->exprs[index];
  const auto* mask = std::get_if<CaseExpr>(&argument->node);
  if (mask == nullptr || mask->whens.size() != 1 || mask->whens.front() == nullptr ||
      mask->otherwise != nullptr) {
    return std::nullopt;
  }
  auto condition = mask->whens.front();
  std::vector<ColumnId> reads;
  CollectColumnIds(*condition, reads);
  auto input = compute->input;
  if (const auto* leaves = std::get_if<ComputeNode>(compute->input.get());
      leaves != nullptr && compute->exprs.size() == 1 &&
      std::holds_alternative<BoolExpr>(condition->node) &&
      std::ranges::all_of(leaves->ids,
                          [&](ColumnId leaf) { return std::ranges::contains(reads, leaf); })) {
    // The domain safety check proved these eager predicate leaves total.
    // Any other use of a removed id prevents the caller from adopting this rewrite.
    std::map<ColumnId, ExprPtr> values;
    for (std::size_t i = 0; i < leaves->ids.size(); ++i) {
      values.emplace(leaves->ids[i], leaves->exprs[i]);
    }
    condition = InlineValues(condition, values);
    input = leaves->input;
    reads.clear();
    CollectColumnIds(*condition, reads);
  }
  if (reads.empty() || !IsDeterministic(condition) ||
      !std::ranges::all_of(reads, [&](ColumnId id) { return outer.contains(id); })) {
    return std::nullopt;
  }
  // The CASE selects its argument only when the condition is true, so FALSE
  // and UNKNOWN can share one binding even though the window retains their rows.
  auto selected = *mask;
  selected.whens.front() = std::make_shared<const Expr>(
      Expr{.node = PredicateExpr{.predicate = {.kind = Predicate::Kind::kCompare,
                                               .column = flag,
                                               .op = CompareOp::kEq,
                                               .constant = {.type = flag.type, .value = Int128{1}}},
                                 .operands = {ColumnValue(flag)}},
           .type = LogicalType::kBoolean});
  auto value = *argument;
  value.node = std::move(selected);
  auto mapped = *compute;
  mapped.input = std::move(input);
  mapped.exprs[index] = std::make_shared<const Expr>(std::move(value));
  auto bound = window;
  bound.input = Make(std::move(mapped));
  return BindingFilter{.node = Make(std::move(bound)), .condition = std::move(condition)};
}

std::optional<BindingFilter> UseBindingFilterFlag(const LogicalNodePtr& node,
                                                  const std::set<ColumnId>& outer,
                                                  const BoundColumn& flag, bool window_filter) {
  if (const auto* window = std::get_if<WindowNode>(node.get());
      window_filter && window != nullptr) {
    return UseWindowFilterFlag(*window, outer, flag);
  }
  if (const auto* filter = std::get_if<FilterNode>(node.get());
      !window_filter && filter != nullptr) {
    const auto* compute = std::get_if<ComputeNode>(filter->input.get());
    if (compute != nullptr && compute->ids.size() == filter->predicates.size() &&
        !filter->predicates.empty() && FreeVariables(*compute->input).empty()) {
      std::vector<ExprPtr> conjuncts;
      for (const auto& predicate : filter->predicates) {
        const auto* expr = predicate.kind == Predicate::Kind::kIsTrue && predicate.column
                               ? DefinedBy(*compute, predicate.column->id)
                               : nullptr;
        if (expr == nullptr) {
          break;
        }
        std::vector<ColumnId> reads;
        CollectColumnIds(**expr, reads);
        if (!std::ranges::all_of(reads, [&](ColumnId id) { return outer.contains(id); })) {
          break;
        }
        conjuncts.push_back(*expr);
      }
      if (conjuncts.size() == filter->predicates.size()) {
        const auto condition =
            conjuncts.size() == 1
                ? conjuncts.front()
                : std::make_shared<const Expr>(
                      Expr{.node = BoolExpr{.op = BoolOp::kAnd, .args = std::move(conjuncts)},
                           .type = LogicalType::kBoolean,
                           .name = "grouping_input_filter"});
        return BindingFilter{
            .node = Make(
                FilterNode{.input = compute->input,
                           .predicates = {{.kind = Predicate::Kind::kCompare,
                                           .column = flag,
                                           .op = CompareOp::kEq,
                                           .constant = {.type = flag.type, .value = Int128{1}}}},
                           .span = filter->span}),
            .condition = condition};
      }
    }
  }
  const auto inputs = InputsOf(*node);
  if (inputs.size() != 1) {
    return std::nullopt;
  }
  auto rewritten = UseBindingFilterFlag(inputs.front(), outer, flag, window_filter);
  if (rewritten) {
    rewritten->node = WithInputs(*node, {rewritten->node});
  }
  return rewritten;
}

// Match the single window result before testing the argument or its FILTER.
const WindowNode* ProjectedWholeWindow(const ProjectNode* project) {
  if (project == nullptr || project->columns.size() != 1 ||
      std::ranges::any_of(project->constants, &std::optional<Constant>::has_value)) {
    return nullptr;
  }
  const auto* window = std::get_if<WindowNode>(project->input.get());
  if (window == nullptr || window->calls.size() != 1) {
    return nullptr;
  }
  const auto& call = window->calls.front();
  return call.kind == WindowCall::Kind::kAggregate &&
                 call.frame == WindowCall::Frame::kWholePartition && call.partition_by.empty() &&
                 call.order_by.empty() && project->columns.front().id == call.id
             ? window
             : nullptr;
}

bool WindowDistinctOffsetIsEmpty(const LogicalNodePtr& input) {
  const auto* limit = std::get_if<LimitNode>(input.get());
  if (limit == nullptr || limit->offset == 0) {
    return false;
  }
  const auto* sort = std::get_if<SortNode>(limit->input.get());
  const auto* distinct =
      std::get_if<GroupAggregateNode>((sort == nullptr ? limit->input : sort->input).get());
  if (distinct == nullptr || distinct->keys.size() != 1 || !distinct->aggregates.empty()) {
    return false;
  }
  const auto* project = std::get_if<ProjectNode>(distinct->input.get());
  // The OFFSET excludes the sole distinct result, even if the partition was empty.
  return ProjectedWholeWindow(project) != nullptr &&
         distinct->keys.front().id == project->ids.front();
}

// DISTINCT and set membership can collapse repeated results from one partition.
LogicalNodePtr ReduceWindowAggregate(const LogicalNodePtr& input, const Correlation& correlation,
                                     const LogicalNode& binding_source, bool membership) {
  const auto& outer = correlation.outer;
  const auto refuse = [&](std::string_view reason) -> LogicalNodePtr {
    correlation.Record("window", TraceOutcome::kRejected, reason);
    return nullptr;
  };
  const auto* distinct = std::get_if<GroupAggregateNode>(input.get());
  if (distinct == nullptr ? !membership
                          : distinct->keys.size() != 1 || !distinct->aggregates.empty()) {
    return refuse("distinct_shape");
  }
  const auto* project =
      std::get_if<ProjectNode>((distinct == nullptr ? input : distinct->input).get());
  const auto* window = ProjectedWholeWindow(project);
  if (window == nullptr ||
      (distinct != nullptr && distinct->keys.front().id != project->ids.front())) {
    return refuse("projected_window");
  }
  const auto& call = window->calls.front();
  if (call.arguments.size() != 1) {
    return refuse("window_arity");
  }
  const auto* compute = std::get_if<ComputeNode>(window->input.get());
  if (compute == nullptr || compute->exprs.size() != 1 ||
      compute->ids.front() != call.arguments.front().id) {
    return refuse("argument_mapping");
  }
  const auto* scan = std::get_if<ScanNode>(compute->input.get());
  const auto* mask = std::get_if<CaseExpr>(&compute->exprs.front()->node);
  if (scan == nullptr || mask == nullptr || mask->whens.size() != 1 ||
      mask->whens.front() == nullptr || mask->otherwise != nullptr ||
      mask->thens.front() == nullptr) {
    return refuse("filter_mask");
  }
  const auto& condition = mask->whens.front();
  if (!std::holds_alternative<PredicateExpr>(condition->node) ||
      !SidesOf(*condition, outer).both()) {
    return refuse("uncorrelated_mask");
  }
  const auto inner_rows = scan->table->exact_row_count();
  // Membership distinguishes an empty set from a singleton containing NULL.
  if (membership && inner_rows.value_or(0) <= 0) {
    return refuse("membership_may_be_empty");
  }
  AggregateCall aggregate{
      .kind = call.aggregate,
      .type = call.type,
      .id = distinct == nullptr ? project->ids.front() : distinct->key_ids.front(),
      .span = call.span};
  const auto& argument = *mask->thens.front();
  if (call.aggregate == AggKind::kCount) {
    // An empty window produces no row, whereas a scalar COUNT would emit zero.
    const auto* counted = std::get_if<ConstantExpr>(&argument.node);
    if (inner_rows.value_or(0) <= 0 || counted == nullptr ||
        std::holds_alternative<std::monostate>(counted->value.value)) {
      return refuse("count_requires_nonempty_constant");
    }
    aggregate.kind = AggKind::kCountStar;
  } else {
    // An empty filtered input and an empty window both give the scalar NULL.
    // A scanned argument needs no computation before applying the filter.
    const auto* column = std::get_if<ColumnExpr>(&argument.node);
    if (column == nullptr || !std::ranges::contains(scan->ids, column->id)) {
      return refuse("non_scan_argument");
    }
    aggregate.arg = BoundColumn{.id = column->id, .name = argument.name, .type = argument.type};
  }
  if (!AsKey(*condition, outer)) {
    // For a small product, the window avoids a grouped aggregate and its join back.
    const auto rows = EstimateRows(binding_source, correlation.trace);
    if (rows && inner_rows && Int128{*rows} * *inner_rows < kMinRestrictionRows) {
      return refuse("small_product");
    }
  }
  const auto pred_id = compute->ids.front();
  const auto compared = Make(ComputeNode{
      .input = compute->input, .exprs = {condition}, .ids = {pred_id}, .span = compute->span});
  const auto matched = Make(FilterNode{
      .input = compared,
      .predicates = {{.kind = Predicate::Kind::kIsTrue,
                      .column = BoundColumn{.id = pred_id, .type = LogicalType::kBoolean}}},
      .span = call.span});
  return Make(AggregateNode{.input = matched,
                            .aggregates = {std::move(aggregate)},
                            .span = distinct == nullptr ? project->span : distinct->span});
}

arrow::Result<Rewritten> CorrelatedDomainJoin(const Correlation& correlation,
                                              bool carry_through_joins, bool mixed_grouping = false,
                                              bool slices = false, bool binding_windows = false) {
  if (correlation.trace != nullptr) {
    std::string_view strategy = mixed_grouping ? "grouping_domain" : "binding_domain";
    if (binding_windows || slices) {
      strategy = binding_windows ? "window_domain" : "slice_domain";
    }
    correlation.Record("unnest_strategy", TraceOutcome::kApplied, strategy);
  }
  const auto& dependent = correlation.join;
  if (slices && dependent.membership) {
    auto input = dependent.right;
    while (const auto* compute = std::get_if<ComputeNode>(input.get())) {
      input = compute->input;
    }
    const auto* limit = std::get_if<LimitNode>(input.get());
    if (limit != nullptr && limit->offset == std::numeric_limits<int64_t>::max() &&
        FirstUnsafeInnerNode(dependent.right, /*guarded=*/true, {}, nullptr, &correlation.outer, {},
                             carry_through_joins) == nullptr &&
        FirstUnsafeInnerNode(dependent.left, /*guarded=*/true, {}, nullptr, nullptr, {},
                             /*allow_safe_dependent=*/true) == nullptr &&
        !HasOrderSensitiveAggregate(dependent.right)) {
      // No binding can produce a row past this offset. The inner safety
      // proof lets an empty membership mark avoid replaying the probe.
      correlation.Record("domain", TraceOutcome::kApplied, "unreachable_offset");
      return Rewritten{.node = EmptyExistence(correlation), .right = nullptr};
    }
  }
  auto columns = DescribeFreeVariables(*dependent.right);
  if (columns.empty()) {
    return correlation.Refuse("no_binding_tuple", "with no binding tuple");
  }
  std::set<ColumnId> ids;
  for (const auto& column : columns) {
    if (!correlation.outer.contains(column.id) || !KeyType(column.type, column.type)) {
      return correlation.Refuse("unsupported_binding", "with an unsupported binding type or scope");
    }
    ids.insert(column.id);
  }
  auto source = ExactBindingSource(dependent.left, std::move(ids));
  if (source == nullptr) {
    return correlation.Refuse("inexact_binding_source",
                              "without an exact, replayable binding source");
  }
  if (correlation.trace != nullptr && correlation.trace->WantsDecision("domain")) {
    correlation.trace->Decision("unnest", "domain", TraceOutcome::kApplied,
                                source == dependent.left ? "outer_input" : "reduced_outer_input",
                                {{"node_id", correlation.trace->NodeId(correlation.origin)},
                                 {"source_id", correlation.trace->NodeId(source)},
                                 {"bindings", columns.size()},
                                 {"carry_through_joins", carry_through_joins}});
  }
  if (FirstUnsafeInnerNode(source, /*guarded=*/true) != nullptr ||
      HasOrderSensitiveAggregate(source) ||
      FirstUnsafeInnerNode(dependent.right, /*guarded=*/true, {}, nullptr, &correlation.outer, {},
                           carry_through_joins, binding_windows) != nullptr ||
      HasOrderSensitiveAggregate(dependent.right)) {
    if (binding_windows) {
      return correlation.Refuse(
          "unsafe_window",
          "with an unsafe or unsupported window in its binding domain (W11g/SQ17)");
    }
    return carry_through_joins
               ? correlation.Refuse("unsafe_binding_input",
                                    "with a potentially failing or order-sensitive binding input")
               : correlation.Refuse(
                     "unsafe_set_input",
                     "with a potentially failing or order-sensitive set-operation input");
  }
  if (binding_windows && Traits(dependent.kind).single_match) {
    if (auto aggregate = ReduceWindowAggregate(dependent.right, correlation, *source,
                                               /*membership=*/false)) {
      auto scalar = dependent;
      scalar.kind = JoinKind::kOneRow;
      scalar.right = std::move(aggregate);
      const Correlation value_correlation{
          .join = scalar,
          .mode = Mode::kValue,
          .outer = correlation.outer,
          .last_id = correlation.last_id,
          .build_side_ratio = correlation.build_side_ratio,
          .above = correlation.above,
          .report = correlation.report,
          .trace = correlation.trace,
          .origin = correlation.origin,
          .in_nested_scalar_build = correlation.in_nested_scalar_build,
          .exact_nested_bindings = correlation.exact_nested_bindings};
      LogicalNodePtr declined;
      if (const auto spine =
              Descend(value_correlation.mode, scalar.right, &declined, value_correlation.outer,
                      value_correlation.trace, value_correlation.origin)) {
        const auto last_id = correlation.last_id;
        const auto reports =
            correlation.report == nullptr ? 0 : correlation.report->join_backs.size();
        auto value = ValueJoin(value_correlation, *spine);
        const bool unresolved =
            value.ok() && value->right != nullptr && !FreeVariables(*value->right).empty();
        const auto detail = GetSqlError(value.status());
        if (!unresolved && (!detail || detail->kind() != SqlErrorDetail::Kind::kUnsupported)) {
          correlation.Record("window", value.ok() ? TraceOutcome::kApplied : TraceOutcome::kFailed,
                             "scalar_aggregate");
          return value;
        }
        correlation.Record("rollback", TraceOutcome::kRejected, "window_aggregate");
        correlation.last_id = last_id;
        if (correlation.report != nullptr) {
          correlation.report->join_backs.resize(reports);
        }
      }
    }
  }
  const bool existence = correlation.mode == Mode::kLift && !dependent.membership;
  if (binding_windows && existence && WindowDistinctOffsetIsEmpty(dependent.right)) {
    correlation.Record("window", TraceOutcome::kApplied, "offset_exhausts_distinct");
    return Rewritten{.node = EmptyExistence(correlation), .right = nullptr};
  }
  if (binding_windows && existence && !slices) {
    auto input = dependent.right;
    while (SkippableExistenceValues(*input, /*binding_windows=*/true)) {
      input = InputsOf(*input).front();
    }
    // The full safety proof above covers the discarded expressions. Prefer a
    // direct existence join when the remaining input has a liftable shape.
    LogicalNodePtr declined;
    if (input != dependent.right) {
      if (const auto spine = Descend(Mode::kLift, input, &declined, correlation.outer,
                                     correlation.trace, correlation.origin)) {
        const auto last_id = correlation.last_id;
        auto lifted = LiftJoin(correlation, *spine);
        const auto error = GetSqlError(lifted.status());
        const bool unresolved =
            lifted.ok() && lifted->right != nullptr && !FreeVariables(*lifted->right).empty();
        if (!unresolved && (!error || error->kind() != SqlErrorDetail::Kind::kUnsupported)) {
          correlation.Record("window", lifted.ok() ? TraceOutcome::kApplied : TraceOutcome::kFailed,
                             "lift_exists");
          return lifted;
        }
        correlation.Record("rollback", TraceOutcome::kRejected, "window_exists");
        correlation.last_id = last_id;
      }
    }
  }
  if (mixed_grouping && existence && GuaranteedGroupingRows(*dependent.right) > 0) {
    correlation.Record("domain", TraceOutcome::kApplied, "guaranteed_group");
    return Rewritten{.node = FixedExistence(correlation, true), .right = nullptr};
  }
  const BoundColumn* detail_item = dependent.membership ? &dependent.membership->right : nullptr;
  if (!slices && mixed_grouping && (existence || detail_item != nullptr)) {
    if (const auto detail = DetailGroupingInput(dependent.right, detail_item)) {
      LogicalNodePtr declined;
      if (const auto spine = Descend(Mode::kLift, detail, &declined, correlation.outer,
                                     correlation.trace, correlation.origin)) {
        ARROW_ASSIGN_OR_RAISE(const auto conjuncts, ConjunctsOf(correlation, *spine));
        // Keep the domain's computed-key normalization when the lifted join
        // would leave an equality as a residual.
        if (!KeepRepeatedDetailBindings(correlation, *source, columns, conjuncts) &&
            std::ranges::none_of(conjuncts, [&](const ExprPtr* expr) {
              return IsEquality(**expr) && !AsKey(**expr, correlation.outer);
            })) {
          const auto last_id = correlation.last_id;
          auto lifted = LiftJoin(correlation, *spine);
          const auto error = GetSqlError(lifted.status());
          const bool unresolved =
              lifted.ok() && lifted->right != nullptr && !FreeVariables(*lifted->right).empty();
          if (!unresolved && (!error || error->kind() != SqlErrorDetail::Kind::kUnsupported)) {
            correlation.Record("domain",
                               lifted.ok() ? TraceOutcome::kApplied : TraceOutcome::kFailed,
                               "lift_group_detail");
            return lifted;
          }
          correlation.Record("rollback", TraceOutcome::kRejected, "group_detail");
          correlation.last_id = last_id;
        }
      }
    }
  }
  LogicalNodePtr probe = dependent.left;
  LogicalNodePtr input = dependent.right;
  if (binding_windows && dependent.membership && !slices) {
    if (auto aggregate = ReduceWindowAggregate(input, correlation, *source,
                                               /*membership=*/true)) {
      correlation.Record("window", TraceOutcome::kApplied, "membership_aggregate");
      input = std::move(aggregate);
    }
  }
  Correlation domain_correlation = correlation;
  if ((mixed_grouping && !slices) || binding_windows) {
    const BoundColumn flag{
        .id = ColumnId{std::to_underlying(correlation.last_id) + 1},
        .name = binding_windows ? "window_filter_enabled" : "grouping_input_enabled",
        .type = LogicalType::kInteger};
    auto rewritten = UseBindingFilterFlag(input, correlation.outer, flag, binding_windows);
    if (rewritten && FreeVariables(*rewritten->node) == std::vector{flag.id}) {
      correlation.last_id = flag.id;
      const auto integer = [&](Int128 value) {
        return std::make_shared<const Expr>(Expr{
            .node = ConstantExpr{.value = {.type = flag.type, .value = value}}, .type = flag.type});
      };
      ComputeNode enabled{.input = probe,
                          .exprs = {std::make_shared<const Expr>(
                              Expr{.node = CaseExpr{.whens = {rewritten->condition},
                                                    .thens = {integer(1)},
                                                    .otherwise = integer(0)},
                                   .type = flag.type,
                                   .name = flag.name})},
                          .ids = {flag.id},
                          .span = dependent.span};
      probe = Make(enabled);
      enabled.input = std::move(source);
      source = Make(std::move(enabled));
      correlation.Record("domain", TraceOutcome::kApplied, "filter_flag");
      columns = {flag};
      domain_correlation.outer.insert(flag.id);
      input = std::move(rewritten->node);
    }
  }
  DomainBindings domain(domain_correlation, std::move(source), columns, carry_through_joins,
                        mixed_grouping, slices, binding_windows);
  int64_t witness_limit = Traits(dependent.kind).single_match ? 2 : 0;
  if (existence) {
    if (carry_through_joins && !slices) {
      if (auto left = IndependentLeftExistence(dependent.right)) {
        // The safety proof above covers both inputs and the ON predicate.
        // A padded join always emits a witness for each preserved input row.
        correlation.Record("domain", TraceOutcome::kApplied, "preserved_side_witness");
        return MembershipNode(
            correlation,
            JoinNode{.kind = dependent.kind,
                     .left = dependent.left,
                     .right = Make(
                         LimitNode{.input = std::move(left), .limit = 1, .span = dependent.span}),
                     .mark = dependent.mark,
                     .build = BuildSide::kRight,
                     .span = dependent.span});
      }
    }
    witness_limit = 1;
  }
  auto next_id = correlation.last_id;
  auto split = dependent.membership && !slices && !binding_windows
                   ? SplitMembershipArms(*dependent.right, next_id)
                   : std::nullopt;
  if (split && dependent.kind != JoinKind::kSemi && UnsafeToClone(split->correlated)) {
    correlation.Record("domain_operation", TraceOutcome::kRejected, "unreplayable_split");
    split.reset();
  }
  if (split) {
    correlation.Record("domain_operation", TraceOutcome::kApplied, "split_membership_arms");
    correlation.last_id = next_id;
  }
  ARROW_ASSIGN_OR_RAISE(auto rows, domain.Apply(split ? split->correlated : input, witness_limit));
  JoinNode join{.kind = Traits(dependent.kind).one_row ? JoinKind::kLeft : dependent.kind,
                .left = std::move(probe),
                .right = rows.node,
                .mark = dependent.mark,
                .build = BuildSide::kRight,
                .estimate = EstimateRows(*dependent.left, correlation.trace),
                .span = dependent.span};
  for (std::size_t i = 0; i < columns.size(); ++i) {
    join.keys.push_back({.left = columns[i], .right = rows.bindings[i], .null_equal = true});
  }
  if (const auto& membership = dependent.membership; membership) {
    const bool repeatable_window = binding_windows && !slices && CanReplayWindowMembership(input);
    if ((slices || (binding_windows && !repeatable_window)) &&
        dependent.kind == JoinKind::kNullAwareMark) {
      correlation.Record("mark", TraceOutcome::kApplied,
                         slices ? "single_slice_stream" : "single_window_stream");
      return domain.BindingMembershipMark(std::move(join), *membership);
    }
    if (split) {
      return CombineMembershipArms(correlation, std::move(join), split->independent, *membership);
    }
    const bool replayable = binding_windows ? repeatable_window : !UnsafeToClone(dependent.right);
    // Duplicate ordinals can choose any representative of equal payloads,
    // so the generated windows replay the same multiset.
    if (dependent.kind == JoinKind::kNullAwareMark ||
        (dependent.kind == JoinKind::kAnti && replayable)) {
      if (!replayable) {
        return correlation.Refuse("non_replayable_set", "whose membership set cannot be replayed");
      }
      correlation.Record("membership", TraceOutcome::kApplied, "replayable_domain");
      return Rewritten{.node = MembershipLookups(std::move(join), *membership, correlation.last_id),
                       .right = rows.node};
    }
  }
  return MembershipNode(correlation, std::move(join));
}

// A sibling still evaluates its own independent inputs as before (D23). Only operations
// that acquire extra middle bindings need the SQ10 check. Match an unchanged input by identity.
void CollectIndependentInputs(const LogicalNodePtr& node, std::set<const LogicalNode*>& inputs) {
  if (FreeVariables(*node).empty()) {
    inputs.insert(node.get());
    return;
  }
  for (const auto& child : InputsOf(*node)) {
    CollectIndependentInputs(child, inputs);
  }
}

// A child with a free variable from this dependent join's left input
// needs that binding in its own probe before the walker reaches it.
bool ReadsThroughMiddle(const LogicalNode& node, const std::set<ColumnId>& outer) {
  if (const auto* child = std::get_if<DependentJoinNode>(&node)) {
    const auto middle = OutputIds(*child->left);
    if (std::ranges::any_of(FreeVariables(*child->right), [&](ColumnId id) {
          return outer.contains(id) && !std::ranges::contains(middle, id);
        })) {
      return true;
    }
  }
  return std::ranges::any_of(InputsOf(node), [&](const LogicalNodePtr& child) {
    return ReadsThroughMiddle(*child, outer);
  });
}

bool HasCorrelatedJoinInput(const LogicalNode& node) {
  if (const auto* join = std::get_if<JoinNode>(&node);
      join != nullptr &&
      (join->kind == JoinKind::kInner || join->kind == JoinKind::kLeft ||
       join->kind == JoinKind::kFull) &&
      FreeVariables(*join->left) != FreeVariables(*join->right)) {
    return true;
  }
  return std::ranges::any_of(
      InputsOf(node), [](const LogicalNodePtr& input) { return HasCorrelatedJoinInput(*input); });
}

// For MIN/MAX of a binding column every passing row supplies the same value.
// An independent filter needs only one witness that the input is nonempty.
std::optional<Rewritten> IndependentFilteredExtreme(const Correlation& correlation,
                                                    const AggregateCall& call,
                                                    const LogicalNodePtr& input,
                                                    const ExprPtr& enabled, const ExprPtr& value) {
  const auto* column = std::get_if<ColumnExpr>(&value->node);
  if ((call.kind != AggKind::kMin && call.kind != AggKind::kMax) || column == nullptr ||
      !IsInteger(value->type) || value->type != call.type ||
      !correlation.outer.contains(column->id) || SidesOf(*enabled, correlation.outer).outer ||
      !FreeVariables(*input).empty() || !CanEvaluateOnUnmatchedRow(*enabled, input) ||
      FirstUnsafeInnerNode(input, /*guarded=*/true) != nullptr ||
      HasOrderSensitiveAggregate(input)) {
    return std::nullopt;
  }
  const auto& join = correlation.join;
  auto filtered = FilterOnExpression(input, enabled, correlation.last_id, join.span);
  const auto witness = Make(LimitNode{.input = std::move(filtered), .limit = 1, .span = join.span});
  const BoundColumn present{.id = ColumnId{std::to_underlying(correlation.last_id) + 1},
                            .name = "filtered input present",
                            .type = LogicalType::kBoolean};
  correlation.last_id = present.id;
  auto marked = Make(JoinNode{.kind = JoinKind::kMark,
                              .left = join.left,
                              .right = witness,
                              .mark = present.id,
                              .estimate = EstimateRows(*join.left, correlation.trace),
                              .span = join.span});
  const auto result = std::make_shared<const Expr>(
      Expr{.node = CaseExpr{.whens = {ColumnValue(present)}, .thens = {value}},
           .type = call.type,
           .name = value->name});
  return Rewritten{
      .node = Make(ComputeNode{
          .input = std::move(marked), .exprs = {result}, .ids = {call.id}, .span = join.span}),
      .right = witness};
}

// A binding-only mask enables every independent inner row or disables all of
// them. Aggregate the input once and select that result or the empty value.
std::optional<Rewritten> IndependentFilteredAggregate(const Correlation& correlation) {
  const auto& join = correlation.join;
  const auto* aggregate = std::get_if<AggregateNode>(join.right.get());
  if (join.kind != JoinKind::kOneRow || aggregate == nullptr || aggregate->aggregates.size() != 1) {
    return std::nullopt;
  }
  AggregateCall call = aggregate->aggregates.front();
  const auto* compute = std::get_if<ComputeNode>(aggregate->input.get());
  if (compute == nullptr || compute->exprs.size() != 1 || !call.arg || !AnsweredCall(call.kind)) {
    return std::nullopt;
  }
  const auto* argument = DefinedBy(*compute, call.arg->id);
  const auto* mask = argument != nullptr ? std::get_if<CaseExpr>(&(*argument)->node) : nullptr;
  if (mask == nullptr || mask->otherwise || mask->whens.size() != 1 || mask->thens.size() != 1 ||
      !mask->whens.front() || !mask->thens.front()) {
    return std::nullopt;
  }
  const auto& enabled = mask->whens.front();
  const auto& value = *mask->thens.front();
  if (const auto* column = std::get_if<ColumnExpr>(&value.node);
      column != nullptr && correlation.outer.contains(column->id)) {
    return IndependentFilteredExtreme(correlation, call, compute->input, enabled,
                                      mask->thens.front());
  }
  auto left = join.left;
  auto input = compute->input;
  auto outer = correlation.outer;
  if (std::holds_alternative<BoolExpr>(enabled->node) && SidesOf(*enabled, outer).inner) {
    // The binder can materialize Boolean leaves and the unmasked argument
    // together. Keep independent argument expressions on the inner input.
    const auto* eager = std::get_if<ComputeNode>(input.get());
    if (eager == nullptr) {
      return std::nullopt;
    }
    ComputeNode outer_leaves{.input = left, .span = eager->span};
    ComputeNode inner_values{.input = eager->input, .span = eager->span};
    for (std::size_t i = 0; i < eager->exprs.size(); ++i) {
      const auto& expr = eager->exprs[i];
      const auto sides = SidesOf(*expr, correlation.outer);
      if (!sides.outer && (sides.inner || expr->type != LogicalType::kBoolean)) {
        inner_values.exprs.push_back(expr);
        inner_values.ids.push_back(eager->ids[i]);
        continue;
      }
      if (sides.inner || expr->type != LogicalType::kBoolean ||
          !CanEvaluateOnUnmatchedRow(*expr, left) ||
          ObservesBindingZeroSign(*expr, correlation.outer)) {
        return std::nullopt;
      }
      outer_leaves.exprs.push_back(expr);
      outer_leaves.ids.push_back(eager->ids[i]);
    }
    if (!outer_leaves.ids.empty()) {
      outer.insert(outer_leaves.ids.begin(), outer_leaves.ids.end());
      left = Make(std::move(outer_leaves));
    }
    input = eager->input;
    if (!inner_values.ids.empty()) {
      input = Make(std::move(inner_values));
    }
  }
  if (!SidesOf(*enabled, outer).outer_only() || !CanEvaluateOnUnmatchedRow(*enabled, left) ||
      ObservesBindingZeroSign(*enabled, outer) || value.type != (*argument)->type ||
      !FreeVariables(*input).empty()) {
    return std::nullopt;
  }
  const auto* column = std::get_if<ColumnExpr>(&value.node);
  if (column == nullptr || !std::ranges::contains(OutputIds(*input), column->id)) {
    return std::nullopt;
  }

  call.arg = BoundColumn{.id = column->id, .name = value.name, .type = value.type};
  const ColumnId result_id = call.id;
  const Constant empty =
      EmptyValueOf(call).value_or(Constant{.type = call.type, .value = std::monostate{}});
  call.id = ColumnId{std::to_underlying(correlation.last_id) + 1};
  const auto right =
      Make(AggregateNode{.input = std::move(input), .aggregates = {call}, .span = aggregate->span});
  if (FirstUnsafeInnerNode(right, /*guarded=*/true) != nullptr ||
      HasOrderSensitiveAggregate(right)) {
    return std::nullopt;
  }
  correlation.last_id = call.id;
  const auto selected =
      ColumnValue(BoundColumn{.id = call.id, .name = value.name, .type = call.type});
  const auto fallback = std::make_shared<const Expr>(
      Expr{.node = ConstantExpr{.value = empty}, .type = call.type, .name = ToString(empty)});
  const auto result = std::make_shared<const Expr>(
      Expr{.node = CaseExpr{.whens = {enabled}, .thens = {selected}, .otherwise = fallback},
           .type = call.type,
           .name = (*argument)->name});
  auto combined = Make(JoinNode{.kind = JoinKind::kOneRow,
                                .left = std::move(left),
                                .right = right,
                                .build = BuildSide::kRight,
                                .estimate = EstimateRows(*join.left, correlation.trace),
                                .span = join.span});
  return Rewritten{
      .node = Make(ComputeNode{
          .input = std::move(combined), .exprs = {result}, .ids = {result_id}, .span = join.span}),
      .right = right};
}

arrow::Result<Rewritten> UnnestWithoutMixedGrouping(const Correlation& correlation) {
  const auto& join = correlation.join;
  if (join.membership.has_value()) {
    correlation.Record("unnest_strategy", TraceOutcome::kApplied, "membership");
    return MembershipJoin(correlation);
  }
  if (Traits(join.kind).single_match) {
    correlation.Record("unnest_strategy", TraceOutcome::kApplied, "single_match");
    return SingleJoin(correlation);
  }
  if (correlation.mode == Mode::kLift) {
    correlation.Record("unnest_strategy", TraceOutcome::kApplied, "lift_exists");
    return ExistsJoin(correlation);
  }
  if (const auto independent = IndependentFilteredAggregate(correlation)) {
    correlation.Record("unnest_strategy", TraceOutcome::kApplied, "independent_filtered_aggregate");
    return *independent;
  }
  LogicalNodePtr declined;
  const auto spine = Descend(correlation.mode, join.right, &declined, correlation.outer,
                             correlation.trace, correlation.origin);
  if (spine.has_value()) {
    correlation.Record("unnest_strategy", TraceOutcome::kApplied, "scalar_value");
    return ValueJoin(correlation, *spine);
  }
  const auto* filter = declined == nullptr ? nullptr : std::get_if<JoinNode>(declined.get());
  if (filter != nullptr && Traits(filter->kind).filters_left) {
    return correlation.Refuse("having_membership", "whose HAVING holds an IN subquery");
  }
  return correlation.RefuseShape("value_descent_blocked");
}

arrow::Result<Rewritten> UnnestOrdinary(const Correlation& correlation) {
  const auto& input = correlation.join.right;
  if (IsSetOperationRooted(*input)) {
    const bool mixed_grouping = HasCorrelatedMixedGrouping(input);
    correlation.Record("grouping", TraceOutcome::kApplied,
                       mixed_grouping ? "mixed_set_domain" : "set_domain");
    return CorrelatedDomainJoin(correlation, /*carry_through_joins=*/mixed_grouping,
                                mixed_grouping);
  }
  const auto* sets = MixedGroupingBlock(*input);
  if (sets == nullptr) {
    return UnnestWithoutMixedGrouping(correlation);
  }
  if (FreeVariables(*sets).empty()) {
    // Keep an ordinary join when correlation only wraps an independent aggregate.
    correlation.Record("grouping", TraceOutcome::kApplied, "independent_grouping");
    const auto last_id = correlation.last_id;
    const auto reported = correlation.report == nullptr ? 0 : correlation.report->join_backs.size();
    auto ordinary = UnnestWithoutMixedGrouping(correlation);
    const auto detail = GetSqlError(ordinary.status());
    const bool unresolved =
        ordinary.ok() && ordinary->right != nullptr && !FreeVariables(*ordinary->right).empty();
    if (!unresolved && (!detail || detail->kind() != SqlErrorDetail::Kind::kUnsupported)) {
      return ordinary;
    }
    correlation.Record("rollback", TraceOutcome::kRejected, "mixed_grouping");
    correlation.last_id = last_id;
    if (correlation.report != nullptr) {
      correlation.report->join_backs.resize(reported);
    }
  } else {
    correlation.Record("grouping", TraceOutcome::kApplied, "correlated_grouping_sets");
  }
  return CorrelatedDomainJoin(correlation, /*carry_through_joins=*/true, /*mixed_grouping=*/true);
}

bool HasCorrelatedSlice(const LogicalNodePtr& input) {
  return (std::holds_alternative<LimitNode>(*input) && !FreeVariables(*input).empty()) ||
         std::ranges::any_of(InputsOf(*input), HasCorrelatedSlice);
}

// The dependent join's rule: its mode, the descent, the mode's rewrite, then Lemma 3.1's check.
arrow::Result<Rewritten> UnnestJoin(DependentJoinNode join, ColumnId& last_id,
                                    int64_t build_side_ratio, std::span<const Ancestor> above,
                                    UnnestReport* report, bool in_nested_scalar_build,
                                    bool exact_nested_bindings, PlannerTrace* trace,
                                    const LogicalNodePtr& origin) {
  const auto holds_window = [](this const auto& self, const LogicalNodePtr& node) -> bool {
    return std::holds_alternative<WindowNode>(*node) || std::ranges::any_of(InputsOf(*node), self);
  };
  const bool binding_windows = holds_window(join.right);
  const std::optional<Mode> mode = ModeOf(join.kind);
  if (!mode.has_value() ||
      (join.kind == JoinKind::kNullAwareMark && !join.membership.has_value())) {
    if (trace != nullptr && trace->WantsDecision("unnest_refusal")) {
      trace->Decision(
          "unnest", "unnest_refusal", TraceOutcome::kRejected,
          !mode ? "unsupported_kind" : "missing_membership",
          {{"node_id", trace->NodeId(origin)}, {"kind", std::to_underlying(join.kind)}});
    }
    return UnsupportedError("a correlated subquery is not supported", join.span);
  }
  if ((join.mark != kNoColumnId) != Traits(join.kind).appends_mark) {
    if (trace != nullptr && trace->WantsDecision("unnest_proof")) {
      trace->Decision(
          "unnest", "unnest_proof", TraceOutcome::kFailed, "inconsistent_mark",
          {{"node_id", trace->NodeId(origin)}, {"kind", std::to_underlying(join.kind)}});
    }
    // A binder bug: ResolvePositions would abort the process over it rather than fail the query.
    return arrow::Status::NotImplemented(
        std::format("the unnesting pass met a {} dependent join {} a mark", ToString(join.kind),
                    join.mark == kNoColumnId ? "without" : "with"));
  }
  const std::vector<ColumnId> initial_ids = OutputIds(*join.left);
  const std::vector<KeyParts> equivalents = MembershipEquivalents(
      join.right, std::set<ColumnId>(initial_ids.begin(), initial_ids.end()), trace, origin);
  std::set<const LogicalNode*> sibling_inputs;
  if (join.middle_key == DependentJoinNode::MiddleKey::kSibling) {
    sibling_inputs.insert(join.left.get());
    CollectIndependentInputs(join.right, sibling_inputs);
  }
  const LogicalNodePtr original_left = join.left;
  const LogicalNodePtr original_right = join.right;
  join.right = RewriteOuterMembership(join.right, join.left, equivalents, trace);
  // An existence test over an empty middle scan never reads the mark, whether
  // it was lifted or remapped. Check the original right input, including the build.
  LogicalNodePtr empty_scan;
  if (join.right != original_right && *mode == Mode::kLift && !join.membership.has_value()) {
    empty_scan = FindEmptyScan(join.right, /*recognize_zero_limit=*/false,
                               /*zero_limit=*/nullptr, /*through_membership_marks=*/true);
  }
  const bool empty_marked_exists =
      empty_scan != nullptr && SafeForEnclosingMembershipMark(original_right);
  if (empty_marked_exists) {
    join.left = original_left;
  }
  const std::vector<ColumnId> outer_ids = OutputIds(*join.left);
  const Correlation correlation{.join = join,
                                .mode = *mode,
                                .outer = std::set<ColumnId>(outer_ids.begin(), outer_ids.end()),
                                .last_id = last_id,
                                .build_side_ratio = build_side_ratio,
                                .above = above,
                                .report = report,
                                .trace = trace,
                                .origin = origin,
                                .in_nested_scalar_build = in_nested_scalar_build,
                                .exact_nested_bindings = exact_nested_bindings};
  Rewritten out;
  if (empty_marked_exists) {
    correlation.Record("unnest_strategy", TraceOutcome::kApplied, "empty_marked_exists");
  }
  if (empty_marked_exists && join.kind == JoinKind::kSemi) {
    // Keep a semi join so its empty build can skip opening the outer input.
    out = Rewritten{.node = Make(JoinNode{.kind = JoinKind::kSemi,
                                          .left = join.left,
                                          .right = empty_scan,
                                          .build = BuildSide::kRight,
                                          .estimate = 0,
                                          .span = join.span}),
                    .right = empty_scan};
  } else if (empty_marked_exists) {
    out = Rewritten{.node = EmptyExistence(correlation), .right = nullptr};
  } else if (binding_windows) {
    // Keep windows intact on the ordinary descent. The domain path either
    // proves an aggregate replacement or preserves each window's input for every binding.
    const bool slices = HasCorrelatedSlice(join.right);
    const bool mixed_grouping = HasCorrelatedMixedGrouping(join.right);
    ARROW_ASSIGN_OR_RAISE(
        out, CorrelatedDomainJoin(correlation, /*carry_through_joins=*/true, mixed_grouping, slices,
                                  /*binding_windows=*/true));
  } else {
    const ColumnId before = last_id;
    const auto reported = report == nullptr ? 0 : report->join_backs.size();
    auto ordinary = UnnestOrdinary(correlation);
    const bool unresolved =
        ordinary.ok() && ordinary->right != nullptr && !FreeVariables(*ordinary->right).empty();
    if (!ordinary.ok() || unresolved) {
      const auto detail = GetSqlError(ordinary.status());
      const bool slices = HasCorrelatedSlice(join.right);
      if ((unresolved || (detail && detail->kind() == SqlErrorDetail::Kind::kUnsupported)) &&
          (slices || ReadsThroughMiddle(*join.right, correlation.outer) ||
           HasCorrelatedJoinInput(*join.right))) {
        correlation.Record("rollback", TraceOutcome::kRejected,
                           unresolved ? "unresolved_correlation" : "ordinary_refusal");
        last_id = before;
        if (report != nullptr) {
          report->join_backs.resize(reported);
        }
        auto domain =
            CorrelatedDomainJoin(correlation, /*carry_through_joins=*/true,
                                 slices && HasCorrelatedMixedGrouping(join.right), slices);
        const auto domain_error = GetSqlError(domain.status());
        if (slices || unresolved || !domain_error ||
            domain_error->kind() != SqlErrorDetail::Kind::kUnsupported) {
          if (domain.ok()) {
            correlation.Record("retry", TraceOutcome::kApplied, "domain_succeeded");
          } else {
            const auto* reason = unresolved ? "ordinary_not_closed" : "domain_error";
            correlation.Record("retry", TraceOutcome::kFailed,
                               slices ? "slice_requires_domain" : reason);
          }
          ordinary = std::move(domain);
        } else {
          correlation.Record("retry", TraceOutcome::kRejected, "prefer_ordinary_refusal");
        }
      } else {
        correlation.Record(
            "retry", TraceOutcome::kSkipped,
            unresolved || (detail && detail->kind() == SqlErrorDetail::Kind::kUnsupported)
                ? "no_domain_candidate"
                : "ordinary_error");
      }
    }
    ARROW_ASSIGN_OR_RAISE(out, std::move(ordinary));
  }
  // Lemma 3.1: the rewrite is legal only when the new join's right input has no free variables
  // left, and when what it put above the join reads none the dependent join did not. A bug in a
  // rule is the only way this fails, and it must not reach ResolvePositions, which would abort the
  // process rather than fail the query.
  const std::vector<ColumnId> free_before = FreeVariables(LogicalNode{join});
  const std::vector<ColumnId> free_after = FreeVariables(*out.node);
  const bool open_right = out.right != nullptr && !FreeVariables(*out.right).empty();
  if (open_right || !std::ranges::all_of(free_after, [&free_before](ColumnId id) {
        return std::ranges::find(free_before, id) != free_before.end();
      })) {
    correlation.Record("unnest_proof", TraceOutcome::kFailed,
                       open_right ? "open_right_input" : "new_free_variable");
    return arrow::Status::NotImplemented(
        "the unnesting pass left a free variable in a rewritten join's right input");
  }
  // Nor may the rewrite lose a column the dependent join output, a mark included: the nodes above
  // read them.
  const std::vector<ColumnId> outputs = OutputIds(*out.node);
  for (const ColumnId id : OutputIds(LogicalNode{join})) {
    if (std::ranges::find(outputs, id) == outputs.end()) {
      if (trace != nullptr && trace->WantsDecision("unnest_proof")) {
        trace->Decision(
            "unnest", "unnest_proof", TraceOutcome::kFailed, "lost_output",
            {{"node_id", trace->NodeId(origin)}, {"column_id", std::to_underlying(id)}});
      }
      return arrow::Status::NotImplemented("the unnesting pass lost an output of a rewritten join");
    }
  }
  if (!sibling_inputs.empty() &&
      FirstUnsafeInnerNode(out.node, /*guarded=*/true, sibling_inputs) != nullptr) {
    return correlation.Refuse(
        "unsafe_middle_sibling",
        "with a potentially failing sibling expression under a middle-block key");
  }
  correlation.Record("unnest_proof", TraceOutcome::kApplied, "closed_input_and_preserved_outputs");
  return out;
}

// The walk, outermost first as the top-down algorithm goes: a dependent join is rewritten before
// anything inside it, and the rewrite's own inputs are then walked, so a dependent join nested in
// a correlated block is rewritten too (or refused at its own span, which is more useful than a
// blanket refusal at the outer one). An unchanged subtree keeps its node. The walk keeps the nodes
// above the one it is at, root first, for the consumer proof: a rewritten join stands where its
// dependent join stood, under the same nodes.
class Walker {
 public:
  Walker(ColumnId& last_id, int64_t build_side_ratio, UnnestReport* report, PlannerTrace* trace)
      : last_id_(last_id), build_side_ratio_(build_side_ratio), report_(report), trace_(trace) {}

  arrow::Result<LogicalNodePtr> Walk(const LogicalNodePtr& node) {
    if (tracked_inputs_.empty()) {
      return WalkNode(node);
    }
    ARROW_ASSIGN_OR_RAISE(LogicalNodePtr result, WalkNode(node));
    if (node != result) {
      for (auto& input : tracked_inputs_) {
        if (input == node) {
          input = result;
        }
      }
    }
    return result;
  }

 private:
  arrow::Result<LogicalNodePtr> WalkSubstituted(const Rewritten& rewritten,
                                                const DependentJoinNode& dependent) {
    // Follow the existing middle input through sibling rewrites. Check work on extra middle
    // rows, including eager projections. The final deferred item only runs on matched pairs.
    tracked_inputs_.push_back(dependent.left);
    auto result = Walk(rewritten.node);
    LogicalNodePtr middle = std::move(tracked_inputs_.back());
    tracked_inputs_.pop_back();
    if (result.ok() && FirstUnsafeInnerNode(*result, /*guarded=*/true, {middle.get()},
                                            rewritten.deferred_match.get()) != nullptr) {
      if (dependent.membership.has_value()) {
        return UnsupportedError(
            "membership with a middle-block key and a potentially failing "
            "set expression is not supported",
            dependent.span);
      }
      return UnsupportedError(
          "nested EXISTS with a middle-block key and a potentially failing "
          "inner expression is not supported",
          dependent.span);
    }
    return result;
  }

  arrow::Result<LogicalNodePtr> WalkDependent(const DependentJoinNode* dependent,
                                              const LogicalNodePtr& origin,
                                              bool exact_nested_bindings = false) {
    const ColumnId before = last_id_;
    const std::size_t reports = report_ == nullptr ? 0 : report_->join_backs.size();
    auto attempt = UnnestJoin(*dependent, last_id_, build_side_ratio_, above_, report_,
                              in_nested_scalar_build_, exact_nested_bindings, trace_, origin);
    if (!attempt.ok()) {
      const auto detail = GetSqlError(attempt.status());
      if (!replaying_probe_ && !dependent->membership.has_value() && detail &&
          detail->kind() == SqlErrorDetail::Kind::kUnsupported &&
          FirstDependentJoin(dependent->left) != nullptr &&
          FreeVariables(*dependent->left).empty()) {
        // A pending filter or an appended value can determine the exact
        // binding source. Finish the probe first and retry before cloning it.
        if (trace_ != nullptr && trace_->WantsDecision("rollback")) {
          trace_->Decision("unnest", "rollback", TraceOutcome::kRejected, "pending_probe",
                           {{"node_id", trace_->NodeId(origin)}});
        }
        last_id_ = before;
        if (report_ != nullptr) {
          report_->join_backs.resize(reports);
        }
        // Do not nest retries: each retry can clone the completed probe.
        const LogicalNode barrier{*dependent};
        above_.push_back(Ancestor{.node = &barrier, .input = 0});
        replaying_probe_ = true;
        auto left = Walk(dependent->left);
        replaying_probe_ = false;
        above_.pop_back();
        if (left.ok() && FirstUnsafeInnerNode(*left, /*guarded=*/true) == nullptr &&
            !HasOrderSensitiveAggregate(*left)) {
          auto retry = *dependent;
          retry.left = *std::move(left);
          return WalkDependent(&retry, origin, exact_nested_bindings);
        }
      }
    }
    ARROW_ASSIGN_OR_RAISE(const Rewritten rewritten, std::move(attempt));
    if (dependent->middle_key == DependentJoinNode::MiddleKey::kUnsafeConsumer) {
      if (trace_ != nullptr && trace_->WantsDecision("unnest_refusal")) {
        trace_->Decision("unnest", "unnest_refusal", TraceOutcome::kRejected,
                         "unsafe_middle_sibling", {{"node_id", trace_->NodeId(origin)}});
      }
      return UnsupportedError(
          "nested EXISTS with a middle-block key and a potentially failing sibling expression is "
          "not supported",
          dependent->span);
    }
    const bool guarded = dependent->guard_membership ||
                         dependent->middle_key == DependentJoinNode::MiddleKey::kSubstituted;
    if (rewritten.pending_outer_safety != nullptr) {
      tracked_inputs_.push_back(rewritten.pending_outer_safety);
    }
    const LogicalNode* const enclosing_nested_join = nested_scalar_join_;
    if (rewritten.pending_nested_scalar_safety) {
      nested_scalar_join_ = rewritten.node.get();
    }
    const auto tracked_before =
        rewritten.pending_nested_scalar_safety ? tracked_inputs_ : std::vector<LogicalNodePtr>{};
    auto walked = guarded ? WalkSubstituted(rewritten, *dependent) : Walk(rewritten.node);
    nested_scalar_join_ = enclosing_nested_join;
    if (rewritten.pending_outer_safety != nullptr) {
      LogicalNodePtr outer = std::move(tracked_inputs_.back());
      tracked_inputs_.pop_back();
      if (walked.ok() && FirstUnsafeInnerNode(outer, true) != nullptr) {
        if (trace_ != nullptr && trace_->WantsDecision("unnest_refusal")) {
          trace_->Decision("unnest", "unnest_refusal", TraceOutcome::kRejected,
                           "unsafe_outer_input", {{"node_id", trace_->NodeId(origin)}});
        }
        return UnsupportedError(
            std::format("a correlated {} with a mixed projection over a potentially failing "
                        "outer input is not supported",
                        dependent->kind == JoinKind::kAnti ? "NOT IN" : "IN"),
            dependent->span);
      }
    }
    ARROW_ASSIGN_OR_RAISE(auto result, std::move(walked));
    if (rewritten.pending_nested_scalar_safety) {
      const auto& join = std::get<JoinNode>(*result);
      // A grouped build can visit groups that no outer row reads. Check the completed
      // plan so that an already-proved at-most-one scalar counts as an ordinary LEFT join.
      const bool unsafe = FirstUnsafeInnerNode(join.right, /*guarded=*/true, {}, nullptr, nullptr,
                                               rewritten.exact_nested_values) != nullptr ||
                          HasOrderSensitiveAggregate(join.right);
      const bool keyless = !exact_nested_bindings && HasKeylessPairJoin(join.right);
      if (unsafe || keyless) {
        if (!exact_nested_bindings) {
          // Keep the existing substitution plan when it is safe. Retry with an exact
          // restriction only when extra groups could cause errors or keyless work.
          last_id_ = before;
          if (report_ != nullptr) {
            report_->join_backs.resize(reports);
          }
          tracked_inputs_ = tracked_before;
          if (trace_ != nullptr && trace_->WantsDecision("rollback")) {
            trace_->Decision("unnest", "rollback", TraceOutcome::kRejected,
                             unsafe ? "unsafe_extra_groups" : "keyless_nested_join",
                             {{"node_id", trace_->NodeId(origin)}});
          }
          return WalkDependent(dependent, origin, /*exact_nested_bindings=*/true);
        }
        if (trace_ != nullptr && trace_->WantsDecision("unnest_refusal")) {
          trace_->Decision("unnest", "unnest_refusal", TraceOutcome::kRejected,
                           "unsafe_nested_evaluation", {{"node_id", trace_->NodeId(origin)}});
        }
        return UnsupportedError(
            "a correlated grouped scalar subquery with potentially failing or "
            "order-sensitive nested evaluation is not supported",
            dependent->span);
      }
      // Keep the build's schema without opening its grouped inputs if the probe has no rows.
      if (ReadsEmptyScan(join.left, /*recognize_zero_limit=*/true, /*zero_limit=*/nullptr,
                         /*through_nonempty_groups=*/true)) {
        if (trace_ != nullptr && trace_->WantsDecision("suppress_build")) {
          trace_->Decision("unnest", "suppress_build", TraceOutcome::kApplied, "empty_probe",
                           {{"node_id", trace_->NodeId(origin)}});
        }
        JoinNode empty = join;
        empty.right = Make(LimitNode{.input = join.right, .limit = 0, .span = join.span});
        return Make(std::move(empty));
      }
    }
    if (rewritten.pending_keyless_set_safety) {
      const auto& join = std::get<JoinNode>(*result);
      if (FirstUnsafeInnerNode(join.right, /*guarded=*/true) != nullptr) {
        if (trace_ != nullptr && trace_->WantsDecision("unnest_refusal")) {
          trace_->Decision("unnest", "unnest_refusal", TraceOutcome::kRejected, "unsafe_set_input",
                           {{"node_id", trace_->NodeId(origin)}});
        }
        return UnsupportedError(
            std::format("a correlated {} with a potentially failing set input is not supported",
                        dependent->kind == JoinKind::kAnti ? "NOT IN" : "IN"),
            dependent->span);
      }
      // This proof was blocked by the dependent join in the set. Revisit it after unnesting.
      if (ReadsEmptyScan(join.left, /*recognize_zero_limit=*/true) &&
          FirstUnsafeInnerNode(join.left, /*guarded=*/true) == nullptr) {
        if (trace_ != nullptr && trace_->WantsDecision("suppress_build")) {
          trace_->Decision("unnest", "suppress_build", TraceOutcome::kApplied, "empty_probe",
                           {{"node_id", trace_->NodeId(origin)}});
        }
        JoinNode empty = join;
        empty.right = Make(LimitNode{.input = join.right, .limit = 0, .span = join.span});
        empty.build = BuildSide::kRight;
        return Make(std::move(empty));
      }
    }
    if (!guarded && dependent->kind == JoinKind::kAnti && dependent->membership.has_value() &&
        rewritten.deferred_match == nullptr) {
      if (const auto* join = std::get_if<JoinNode>(result.get());
          join != nullptr && join->kind == JoinKind::kAnti) {
        if (auto independent =
                IndependentNotIn(*join, *dependent->membership, last_id_, trace_, origin)) {
          if (trace_ != nullptr && trace_->WantsDecision("membership")) {
            trace_->Decision("unnest", "membership", TraceOutcome::kApplied, "independent_not_in",
                             {{"node_id", trace_->NodeId(origin)}});
          }
          return independent;
        }
      }
    }
    if (rewritten.pending_lookups.has_value()) {
      const auto& join = std::get<JoinNode>(*result);
      if (!WorthNestedLookups(join, above_, trace_, origin)) {
        return result;
      }
      if (!UnsafeToClone(join.right) && FreeVariables(*join.right).empty()) {
        if (trace_ != nullptr && trace_->WantsDecision("membership")) {
          trace_->Decision("unnest", "membership", TraceOutcome::kApplied, "nested_lookups",
                           {{"node_id", trace_->NodeId(origin)}});
        }
        JoinNode keyed = join;
        keyed.residual.clear();  // The sole residual was the provisional NOT IN comparison.
        return MembershipLookups(std::move(keyed), *rewritten.pending_lookups, last_id_);
      }
      if (trace_ != nullptr && trace_->WantsDecision("membership")) {
        trace_->Decision("unnest", "membership", TraceOutcome::kRejected, "unreplayable_build",
                         {{"node_id", trace_->NodeId(origin)}});
      }
    }
    return result;
  }

  arrow::Result<LogicalNodePtr> WalkNode(const LogicalNodePtr& node) {
    if (node == nullptr) {
      return node;
    }
    if (const auto* dependent = std::get_if<DependentJoinNode>(node.get())) {
      auto result = WalkDependent(dependent, node);
      if (trace_ == nullptr || !trace_->WantsDecision("dependent_join")) {
        return result;
      }
      const auto source = trace_->NodeId(node);
      if (result.ok()) {
        trace_->Decision("unnest", "dependent_join", TraceOutcome::kApplied, "decorrelated",
                         {{"node_id", source},
                          {"result_id", trace_->NodeId(*result)},
                          {"kind", std::to_underlying(dependent->kind)}});
      } else {
        const auto detail = GetSqlError(result.status());
        trace_->Decision("unnest", "dependent_join", TraceOutcome::kFailed,
                         detail && detail->kind() == SqlErrorDetail::Kind::kUnsupported
                             ? "unsupported"
                             : "invariant_failed",
                         {{"node_id", source}, {"kind", std::to_underlying(dependent->kind)}});
      }
      return result;
    }
    std::vector<LogicalNodePtr> inputs = InputsOf(*node);
    bool changed = false;
    above_.push_back(Ancestor{.node = node.get(), .input = 0});
    for (std::size_t i = 0; i < inputs.size(); ++i) {
      LogicalNodePtr& input = inputs[i];
      if (input == nullptr) {
        continue;
      }
      above_.back().input = i;  // which input of this node the proof below comes up from
      const bool was_in_nested_scalar_build = in_nested_scalar_build_;
      in_nested_scalar_build_ |= i == 1 && node.get() == nested_scalar_join_;
      arrow::Result<LogicalNodePtr> rewritten = Walk(input);
      in_nested_scalar_build_ = was_in_nested_scalar_build;
      if (!rewritten.ok()) {
        above_.pop_back();
        return rewritten.status();
      }
      if (*rewritten != input) {
        input = *std::move(rewritten);
        changed = true;
      }
    }
    above_.pop_back();
    return changed ? WithInputs(*node, std::move(inputs)) : node;
  }

  std::vector<LogicalNodePtr> tracked_inputs_;
  ColumnId& last_id_;
  int64_t build_side_ratio_;
  UnnestReport* report_;
  PlannerTrace* trace_;
  std::vector<Ancestor> above_;
  const LogicalNode* nested_scalar_join_ = nullptr;
  bool in_nested_scalar_build_ = false;
  bool replaying_probe_ = false;
};
}  // namespace

LogicalNodePtr CheaperKeyRestriction(const JoinNode& semi, PlannerTrace* trace,
                                     std::span<const LogicalNodePtr> shared_readers) {
  const bool guarded =
      semi.outer_key_restriction == JoinNode::Restriction::kGuarded && !shared_readers.empty();
  if ((!guarded && semi.outer_key_restriction != JoinNode::Restriction::kSafe) ||
      semi.kind != JoinKind::kSemi || semi.build != BuildSide::kRight || semi.keys.empty() ||
      !semi.residual.empty() || std::ranges::any_of(semi.keys, &JoinKey::null_equal)) {
    return nullptr;
  }
  const auto rows = EstimateRows(*semi.right);
  if (!rows || *rows <= 0) {
    return nullptr;
  }
  RestrictionSource source{.shared_readers = shared_readers,
                           .probe_rows = semi.estimate,
                           .outer_rows = *rows,
                           .groups = *rows};
  if (!source.Visit(semi.right, semi.keys, false) || !source.input) {
    return nullptr;
  }
  if (trace != nullptr && trace->WantsDecision("key_restriction")) {
    const PlannerTrace::Facts facts{{"node_id", trace->NodeId(semi.right)},
                                    {"keys", semi.keys.size()},
                                    {"outer_rows", *rows},
                                    {"lookup_rows", source.rows},
                                    {"lookup_groups", source.groups}};
    if (!shared_readers.empty()) {
      trace->Decision("physical", "key_restriction", TraceOutcome::kApplied, "cheaper_domain",
                      facts);
    } else {
      trace->Decision("rewrite", "key_restriction", TraceOutcome::kApplied, "cheaper_domain",
                      facts);
    }
  }
  auto filtered = semi;
  filtered.right = std::move(source.input);
  filtered.keys = std::move(source.keys);
  filtered.outer_key_restriction = JoinNode::Restriction::kNone;
  return Make(std::move(filtered));
}

EmptyValue EmptyValueOf(const AggregateCall& call) {
  switch (call.kind) {
    case AggKind::kCountStar:
    case AggKind::kCount:
    case AggKind::kCountDistinct:
    case AggKind::kSumCounts:
      return Constant{.type = call.type, .value = Int128{0}};
    case AggKind::kSum:
    case AggKind::kAvg:
    case AggKind::kMin:
    case AggKind::kMax:
    case AggKind::kStddevSamp:
    case AggKind::kStddevPop:
    case AggKind::kVarSamp:
    case AggKind::kVarPop:
    case AggKind::kSingleValue:
      return Constant{.type = call.type, .value = std::monostate{}};
  }
  return std::nullopt;
}

JoinBack ProveJoinBack(std::span<const Ancestor> above,
                       const std::map<ColumnId, EmptyValue>& values, PlannerTrace* trace,
                       uint64_t source_id) {
  std::map<ColumnId, EmptyValue> tracked = values;
  const auto value_of = [&tracked](const std::optional<BoundColumn>& column) -> EmptyValue {
    if (!column.has_value()) {
      return std::nullopt;
    }
    const auto it = tracked.find(column->id);
    return it == tracked.end() ? std::nullopt : it->second;
  };
  const auto reads = [&tracked](const std::optional<BoundColumn>& column) {
    return column.has_value() && tracked.contains(column->id);
  };
  for (const Ancestor& step : std::ranges::reverse_view(above)) {
    const LogicalNode* node = step.node;
    if (const auto* compute = std::get_if<ComputeNode>(node)) {
      for (std::size_t i = 0; i < compute->exprs.size() && i < compute->ids.size(); ++i) {
        std::vector<ColumnId> ids;
        CollectColumnIds(*compute->exprs[i], ids);
        if (!std::ranges::any_of(ids, [&tracked](ColumnId id) { return tracked.contains(id); })) {
          continue;
        }
        const bool null =
            IsStrict(*compute->exprs[i]) && std::ranges::any_of(ids, [&](ColumnId id) {
              const auto it = tracked.find(id);
              return it != tracked.end() && IsNull(it->second);
            });
        if (trace != nullptr) {
          trace->Decision("unnest", "empty_proof",
                          null ? TraceOutcome::kApplied : TraceOutcome::kUnchanged,
                          null ? "strict_null" : "unknown_expression",
                          {{"node_id", source_id},
                           {"column_id", std::to_underlying(compute->ids[i])},
                           {"expression", i}});
        }
        tracked.insert_or_assign(
            compute->ids[i],
            null ? EmptyValue(Constant{.type = compute->exprs[i]->type, .value = std::monostate{}})
                 : EmptyValue());
      }
      continue;
    }
    if (const auto* filter = std::get_if<FilterNode>(node)) {
      for (const Predicate& predicate : filter->predicates) {
        if ((reads(predicate.column) || reads(predicate.other)) &&
            TruthOver(predicate, value_of(predicate.column), value_of(predicate.other)) ==
                BranchTruth::kNever) {
          if (trace != nullptr) {
            trace->Decision("unnest", "empty_proof", TraceOutcome::kApplied, "rejecting_predicate",
                            {{"node_id", source_id},
                             {"predicate", &predicate - filter->predicates.data()},
                             {"predicate_kind", std::to_underlying(predicate.kind)},
                             {"depth", &step - above.data()}});
          }
          return JoinBack::kInner;  // every row whose value is empty fails this conjunct
        }
      }
      continue;  // it only drops rows: each row it keeps meets the nodes above, its columns as they
                 // were
    }
    // A join reached from its left input that pads no left row (inner, LEFT, semi, anti, one-row,
    // mark) decides each left row by that row and its right input alone, and outputs the row's
    // columns as they are. A FULL join, or a join reached from its right input, does not.
    if (const auto* join = std::get_if<JoinNode>(node);
        join != nullptr && step.input == 0 && !Traits(join->kind).pads_left) {
      continue;
    }
    if (trace != nullptr) {
      trace->Decision("unnest", "empty_proof", TraceOutcome::kRejected, "ancestor_barrier",
                      {{"node_id", source_id},
                       {"operator_kind", node->index()},
                       {"input", step.input},
                       {"depth", &step - above.data()}});
    }
    return JoinBack::kLeft;  // a node whose rows depend on other rows, or that hides the value
  }
  if (trace != nullptr) {
    trace->Decision("unnest", "empty_proof", TraceOutcome::kRejected, "no_rejecting_filter",
                    {{"node_id", source_id}});
  }
  return JoinBack::kLeft;  // nothing rejects the value: an INNER join would drop outer rows
}

// The outermost dependent join of the plan, nullptr when it has none. Pre-order, so the first one
// found is the one whose span names the whole correlated subquery.
const DependentJoinNode* FirstDependentJoin(const LogicalNodePtr& node) {
  if (node == nullptr) {
    return nullptr;
  }
  if (const auto* dependent = std::get_if<DependentJoinNode>(node.get())) {
    return dependent;
  }
  for (const LogicalNodePtr& input : InputsOf(*node)) {
    if (const DependentJoinNode* found = FirstDependentJoin(input)) {
      return found;
    }
  }
  return nullptr;
}

bool SafeForEnclosingMembershipMark(const LogicalNodePtr& input, bool allow_integer_widening) {
  std::set<ColumnId> bindings;
  if (allow_integer_widening) {
    const auto free = FreeVariables(*input);
    bindings.insert(free.begin(), free.end());
  }
  return FirstUnsafeInnerNode(input, /*guarded=*/true, {}, nullptr,
                              allow_integer_widening ? &bindings : nullptr) == nullptr &&
         !HasOrderSensitiveAggregate(input);
}

arrow::Result<LogicalNodePtr> Unnest(const LogicalNodePtr& root, int64_t build_side_ratio,
                                     UnnestReport* report, PlannerTrace* trace) {
  if (FirstDependentJoin(root) == nullptr) {
    if (trace != nullptr) {
      trace->Decision("unnest", "dependent_join", TraceOutcome::kSkipped, "no_dependency");
    }
    return root;
  }
  ColumnId last_id = MaxColumnId(*root);
  return Walker(last_id, build_side_ratio, report,
                trace != nullptr && trace->WantsDecisions() ? trace : nullptr)
      .Walk(root);
}

}  // namespace antb1::plan
