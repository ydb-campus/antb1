#pragma once

#include <arrow/result.h>

#include "antb1/plan/logical_plan.h"
#include "antb1/plan/plan_options.h"

namespace antb1::plan {

// Whether the same input column values always give the same result or error.
bool IsDeterministic(const ExprPtr& expr);

// Whether an expression can run on an unmatched row without raising a value error.
bool CanEvaluateOnUnmatchedRow(const Expr& expr, const LogicalNodePtr& input);

// Refresh column demand for a producer whose full logical output will be materialized.
LogicalNodePtr PruneForMaterialization(const LogicalNodePtr& producer);

struct SharedSubPlan;

// For guarded shared readers, replace a decorrelation lookup and refresh the
// build's column demand. The original readers must be available for retry.
LogicalNodePtr PrepareSharedKeyRestriction(const SharedSubPlan& group,
                                           PlannerTrace* trace = nullptr);

// Moving a grouped filter can change which qualifying rows share one join-output batch.
class GroupFilterContext {
 public:
  [[nodiscard]] bool CanMove() const { return !preserve_batches_; }
  [[nodiscard]] GroupFilterContext ForInput(const LogicalNode& parent) const;

 private:
  bool limited_ = false;
  bool preserve_batches_ = false;
};

// Does this tree include a multi-input order from the provisional binder?
bool HasDeferredOrder(const LogicalNodePtr& node);

// On OOM, keep the selected lookup build but evaluate its predicates on matched pairs.
// Returns an empty plan if the optimized plan did not precompute a lookup prefix.
LogicalPlan RetryWithoutLookupPrefix(const LogicalPlan& optimized, const LogicalPlan& saved);

// Rule-based rewrites of a bound plan, applied in this order (docs/architecture.md). The unnesting
// pass runs first. On search exhaustion direct callers keep a nonprovisional tree.
// An unverified provisional order requires the statement for rebinding, otherwise
// Optimize returns Invalid. Use BindAndOptimize for a complete statement.
//  0. Unnesting (ADR 0023): every DependentJoin becomes ordinary joins -- a semi or anti join
//     (Path 1) or a grouped inner join (Path 2) -- or the query is rejected with kUnsupported
//     (exit code 4) at the subquery's span. A dependent join left in the plan afterwards is a bug
//     in the pass, and fails with no SqlErrorDetail (exit code 70), so that it can never pass for a
//     refusal (ADR 0005).
//  1. WHERE conditions into a union's branches (ADR 0036's X7a): the conditions of a Filter
//     directly over a UnionAll go on top of each branch, in that branch's columns. A condition the
//     branch's constants (a literal select item, through the binder's widening casts) make never
//     true rules the branch out, one they make always true is dropped there, and any other filters
//     the branch's rows. A union left with one branch stays a UnionAll of one input; one left with
//     none keeps its first branch under a FALSE filter, which reads nothing.
//  2. COUNT(*) as the only aggregate directly over a Scan (no WHERE) of a table with an exact row
//     count becomes a RowCount node: answered from metadata, no data is read.
//  3. A GROUP BY key computed only from other keys (not DOUBLE ones) is dropped from the
//     GroupAggregate and computed from them once per group, above it
//     (docs/adr/0018-dependent-group-keys.md): the same groups, fewer keys to hash.
//  4. Limit below Project and Compute, so that it sits right above a Sort (top-N).
//  5. Aggregate placement (docs/adr/0032-aggregate-placement.md's G2b): a grouped aggregate is
//     computed on one input of the join it reads, as partials, where the gate admits it.
//     DPhyp defers this rule until after step 8 unless a slice or a possible
//     evaluation error requires the original DPccp phases.
//  6. Integer arithmetic as DuckDB computes it: every expression a Compute or a join's residual
//     computes goes through the three rules of DuckDB's expression rewriter that decide which
//     integer additions and multiplications run (arithmetic_rewrite.h): the constants of a + or *
//     chain first and folded, x + 0, x * 1 and x // 1 as x. Its name, type and values stay; only
//     the rows an overflow fails on change, to DuckDB's.
//  7. Projection pruning: every Scan reads only the fields that the nodes above it reference
//     (possibly none), and Computes keep only the expressions used. A Project and a UnionAll keep
//     every output, so a derived table's or a union's branch computes its columns whether or not
//     anything above reads them.
//  8. Integer/DATE equality conditions on grouped keys move below grouping and direct-column
//     projections; compatible join keys propagate them to matching grouped inputs. A LEFT join
//     only propagates a preserved-side restriction to its nullable side. Limits, windows,
//     grouping sets and potentially failing computations remain barriers. New union filters
//     use rule 1. A conjunction of bound comparisons on completed aggregate results can move
//     from a residual-free INNER join to its grouped probe, above the aggregation. Rule 7 then
//     refreshes the changed join's and filters' column demand.
//     With cost (the default) or explicit DPhyp, search maximal safe regions here. Keep the
//     incoming order for ties. BindAndOptimize replans once with DPccp on a budget stop or
//     an unproved order.
//     Recheck rule 5 on normalized expressions and refresh demand before UNION placement.
//     The unchanged pre-search plan is available for one execution retry (ADR 0044).
//  9. An inner join from grouped detail to its own one-key average can compute that average in a
//     whole-partition window. Require structurally equivalent inputs over the same tables,
//     exact arithmetic with a proven bound, and a total residual. Either side can supply the
//     summary. Respect contexts that need to preserve input batches. Ordinary equality discards
//     NULL grouping keys before the window.
// Rules 5 and 8 preserve materializable aggregates shared across consumers. A shared partial
// aggregate can still serve those consumers after their outer groups specialize.
// Rules 1 to 9 find columns by their ids and ignore the input's indices; last,
// plan::ResolvePositions sets every index from the ids (ADR 0022). A plan it returns has the same
// output columns (and column ids) and the same answer as the input plan, and holds no dependent
// join, so no later pass and no operator meets one.
//
// The unnesting pass and the aggregate placement change NODES' output columns: Path 2's inner join
// exposes the group's key columns that the dependent join did not, and a join over partials
// outputs their columns, of new ids, in place of its aggregated input's. The PLAN's output is
// unchanged all the same, since the binder always puts a Project or an aggregation above a
// subquery's join and the placed aggregate stays above its partials, as their final step; a
// hand-built plan whose root is Path 2's join itself would see the wider output. Rule 1 changes
// the number of a UnionAll's inputs, and no node's output columns.
// A new UNION ALL placement, grouped join build or window can keep extra buffers live. Under a
// finite memory limit callers may request the plan before the change for a single OOM retry.
// With default options, Bind can return a provisional order. Optimize returns Invalid when
// search or aggregate placement needs a DPccp rebind. Use BindAndOptimize for a full statement.
arrow::Result<LogicalPlan> Optimize(const LogicalPlan& plan, const BindOptions& options = {},
                                    LogicalPlan* memory_fallback = nullptr);

}  // namespace antb1::plan
