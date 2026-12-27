# Optimizer pipeline

The default planner binds nested queries recursively, unnests the resulting logical tree, then searches
for a join order **after** predicate pushdown. This lets joins from different SQL blocks compete in the
same search. Unnesting finishes before DPhyp starts.

To follow these steps on one statement, see [Tracing planner decisions](planner-tracing.md).

This diagram follows the default path through [`Session`](../src/engine/session.cc) and
[`BindAndOptimize`](../src/plan/binder.cc). The numbers refer to the [logical pass order](#logical-pass-order).

```mermaid
flowchart TD
  sql["SQL"] --> parse["Parse the statement"]
  parse --> bind["Bind all query blocks and choose initial orders"]
  bind --> early["1–7 · Unnest and simplify the tree"]
  early --> prep["8–14 · Normalize, prune and push filters"]
  prep --> search["15–17 · Search eligible join regions with DPhyp"]
  search --> place["18–19 · Place partial aggregates"]
  place --> late["20–29 · Apply late rewrites and resolve column positions"]
  late --> physical["Build the physical operator tree"]
  physical --> run["Execute"]
```

## Why search after unnesting?

Consider this [CLI test](../src/cli/tests/cli_test.cc) (`DPhypCanMoveAnUnnestedSemiBeforeFanout`).
Table `t` has three rows, all with the same date.

```sql
SELECT a.EventDate
FROM t a JOIN t b ON a.EventDate = b.EventDate
WHERE EXISTS (SELECT 1 FROM t c WHERE c.EventDate = a.EventDate)
```

The binder sees an inner join of `a` and `b` and a dependency on `a` inside the subquery.
Unnesting turns the existence test into a semi join. Its probe needs only `a`, so DPhyp can put
it below the inner join. Read these simplified trees from the leaves up.

```text
Final plan with DPccp              Final plan with DPhyp

        SEMI                               INNER
       /    \                             /     \
    INNER    c                         SEMI      b
    /   \                              /  \
   a     b                            a    c
```

Both plans return nine rows. The left plan performs nine existence probes. The right plan performs
three, before the inner join multiplies the rows. The optimizer can make this choice even though
the outer SQL block contains only two tables.

## Binding and initial order

The session calls `sql::Parse`, then passes the syntax tree to `plan::BindAndOptimize`. This entry
point retains the statement for a possible [rebind](#planning-fallback-and-execution-retry).
It runs `FoldDateCasts`, checks for an outer row limit or offset on the DPhyp path, checks supported
syntax, and calls `BindFolded`. After binding it checks window support and calls `OptimizeBoundPlan`.
Binding and optimization share a statement-local `RowEstimates` cache.

Within a query block, [`Binder::Bind`](../src/plan/binder.cc) calls these methods in order.
The grouping and aggregate checks depend on the block's shape.

```text
GateCorrelatedExists → BuildBlocks → BindSelectList → BindWhere
  → BindGroupBy → CheckGrouped → CheckSliceBounds → BindSelectExpressions
  → BindHaving → BindOrderBy → OrderRelations → Assemble
```

Derived tables, CTE references and subqueries have their own scopes. The binder assigns column IDs,
routes single-relation predicates to their inputs and identifies join keys and residual conditions.
A correlated subquery can leave a `DependentJoin` in the assembled plan.

| `--join-order` | Initial order in the binder | General search after unnesting |
| --- | --- | --- |
| `cost` (default), `dphyp` | Greedy provisional order for connected components of 3–12 inputs | DPhyp where eligible |
| `dpccp` | Dynamic programming over connected subsets of each block, up to 12 inputs | None |
| `greedy` | Choose one join at a time | None |

On the ordinary DPhyp path, [`OrderJoins`](../src/plan/join_order.cc) marks the provisional
components with `kDeferred`. A pair keeps the binary orientation DPccp would use. Components
above the 12-input bound use greedy ordering. The binder still chooses initial build sides.
An outermost `LIMIT` or positive `OFFSET` can select DPccp on the first bind.

## Logical pass order

[`OptimizeBoundPlan`](../src/plan/optimizer.cc) runs a fixed sequence of passes. Individual rules
can revisit a subtree. The numbers below follow the source, including conditional calls and checks.
[`optimizer.h`](../src/plan/include/antb1/plan/optimizer.h) numbers rules 0–9 by purpose. For example,
rule 5 (aggregate placement) appears at steps 9, 18 and 22, and rule 7 (pruning) at steps 11, 13, 16, 19 and 28.

### Unnest and simplify

| Step | Operation | Effect |
| ---: | --- | --- |
| 1 | [`Unnest`](../src/plan/unnesting.cc) | Replace dependent joins outermost first. If a pending dependency obscures the binding source, the walker can finish the probe first and retry the enclosing dependent join. |
| 2 | `ReassociateLeftJoins` | Move selective inner joins onto the preserved input when safe and beneficial, then reconsider the build side using the reduced estimate. |
| 3 | `SimplifyFilteredLeftJoins` | Convert eligible LEFT joins to INNER when a filter rejects the NULL-padded rows. |
| 4 | [`FilterIntoUnionBranches`](../src/plan/union_branches.cc) | Translate filters into each UNION ALL arm and discard impossible branches. |
| 5 | `CountStarToRowCount` | Replace a sole global `COUNT(*)` directly over a scan with an exact metadata count when available. [`metadata_count`](sql-subset.md#metadata-counts) can disable this choice globally or per input Aggregate. |
| 6 | `DependentKeys` | Compute eligible grouping keys from other keys once per group. |
| 7 | `LimitBelowProject` | Move a limit below projections and computations so it can sit next to a sort. |

### Prepare the search

| Step | Operation | Effect |
| ---: | --- | --- |
| 8 | Slice and `NeedsOriginalPlacement` checks | Decide whether to defer partial aggregation, retain the original phases or request a rebind. A provisional slice can postpone the placement check until step 17. |
| 9 | [`ExchangeAggregates`](../src/plan/aggregate_placement.cc) | Consider early partial aggregation when placement is **not** deferred. |
| 10 | `RewriteArithmeticIn` | Normalize integer arithmetic in computations and join residuals. |
| 11 | `Prune` | Propagate required columns and remove unused computations and scan fields. |
| 12 | `PushGroupFilters` | Move eligible predicates below grouping and direct projections. Propagate restrictions across compatible keys, only from the preserved side for LEFT. |
| 13 | `Prune` | Refresh column demand after moving filters. |
| 14 | `FirstDependentJoin` | A remaining dependency is an internal error. |

The default defers partial aggregation so that a partial aggregate does not split a join region
before search. Moving aggregation can also change which rows evaluate a failing expression.
The [D25 overflow example](dphyp-comparison.md#j20-preserving-aggregate-placement-errors) explains
why the planner sometimes needs the original placement decision.

### Search and place aggregates

Steps 15–19 run only when `cost` or `dphyp` defers placement. Explicit DPccp and greedy use
step 9 instead. So do statements where step 8 chooses the original phases with a final order
and records `limit_barrier` or `aggregate_placement` in `direct_reason`.

| Step | Operation | Effect |
| ---: | --- | --- |
| 15 | [`SearchJoinRegions`](../src/plan/post_unnesting_search.cc) | Search the eligible regions of the post-pushdown tree. |
| 16 | `Prune` | Refresh demand when a search trial changes the tree. |
| 17 | `NeedsLegacyPlan` and pending placement check | Request fallback for an unproved order, an exhausted budget or a missing complete plan. Otherwise check any placement decision postponed by a slice. |
| 18 | `ExchangeAggregates` | Recheck partial aggregation on the chosen tree using normalized expressions and fresh column IDs. |
| 19 | `Prune` | Refresh demand if placement changed the tree. |

### Finish the logical plan

| Step | Operation | Effect |
| ---: | --- | --- |
| 20 | [`RewriteUnionAggregates`](../src/plan/union_aggregate.cc) | Cost alternatives for aggregation over UNION ALL. |
| 21 | `PreferGroupedBuild` | Reconsider the build side if step 12 changed the tree by pushing group keys and step 20 left it unchanged. |
| 22 | `ExchangeAggregates` for filtered lookups | If step 12 changed the tree by pushing group keys, revisit affected placements on the early-placement path. |
| 23 | `RewriteAggregateWindow` | Replace an eligible join to a grouped average with a window computation. |
| 24 | `RemoveRepeatedSelfJoinMembership`, `PreferCountMembershipBuild` | Remove redundant membership work and share the preserved build for eligible correlated counts. |
| 25 | `ReassociateNullRejectedLeftJoin` | Try a guarded reassociation when the caller can retain a fallback. |
| 26 | `ReassociatePreservedJoins` for ANTI | Reconsider selective inner joins on the preserved side using updated estimates. |
| 27 | `PlaceScalarEqualityOnBuild` | Move eligible scalar equality evaluation to the build side. |
| 28 | `Prune` | Refresh column demand if the candidate differs from the tree after step 14. |
| 29 | `ResolvePositions` | Translate column IDs into positions in the chosen inputs. |

DPhyp chooses join trees within a region. The later rules can change that tree again. The search
does not jointly enumerate aggregate placement, sharing, window rewrites and physical operators.

## How DPhyp searches nested queries

A **region** is a connected group of joins the planner can consider together. It can span former
query blocks. Conversely, two branches of a single statement can have independent regions.

1. **Find a region, top-down.** [`RegionSearch::Visit`](../src/plan/post_unnesting_search.cc)
   tries the largest candidate through direct projections. If a candidate is ineligible, the walk
   can visit independent children where safe. A limit, a window or a potentially failing expression
   can stop descent. A single INNER keeps its binder build side.
2. **Build a hypergraph for that region.** [Region extraction](../src/plan/join_region.cc)
   identifies input occurrences. Two aliases of one table are distinct vertices. A hyperedge
   can require several inputs on one side before a join becomes legal.
   [Conflict rules](../src/plan/join_conflicts.cc) constrain movement across directed joins.
   For example, MARK, null-aware and scalar lookups can exchange places only with an independent
   INNER on the probe side. Reassociation across FULL joins requires two strict FULL joins
   with ordinary equality keys and no residuals.
3. **Solve connected splits, bottom-up.** [DPhyp](../src/plan/dphyp.cc) groups candidate splits by
   increasing size of their union. Both children must have plans. The [inner](../src/plan/inner_join_search.cc)
   and [directed](../src/plan/directed_join_search.cc) searches check the applicable operators and orientations.
   DPhyp does not introduce Cartesian products to complete a plan. It considers estimated cardinalities,
   intermediate work and build costs. With a memory limit, a plan whose overlapping builds and
   probe windows fit the budget wins over one estimated to exceed it. When both fit or both exceed
   the budget, only lower cost can replace the incoming tree. If `AllFit` proves that every
   inner join order fits, memory no longer affects the ranking.
4. **Reconstruct from the winning split.** Restore the required output columns. Within a trial, a completed
   search owns the whole region, even on a tie. A budget stop also ends that attempt.

The default limits per region are [12 inputs](../src/plan/join_graph.h),
[1,000,000 work units and 65,536 memo entries](../src/plan/dphyp.h). Statement counters include
discarded trials. `PreserveSharedAggregates` can retry a rewrite or search from its original input
with shared producers protected if the first trial loses a consumer.

## Where constants and predicates move

The direction of a tree walk can differ from the direction a predicate moves.

- **Before and during binding**, the binder folds eligible date casts and constant expressions,
  converts literals to column types and normalizes arithmetic before moving constants in eligible
  comparisons and sums.
- **At step 4**, a filter such as `tag = 1` over a UNION ALL can drop an arm that always projects
  `2 AS tag`. The surviving inputs affect the row estimates seen by later passes.
- **At step 10**, [integer rewriting](../src/plan/arithmetic_rewrite.h) works bottom-up. For example,
  `x + 1 + -1` can become `x`. Folding leaves an overflowing constant for evaluation at runtime.
  Multiplication by zero must still preserve NULLs and errors in the other operand.
- **At steps 11–13**, pruning sends column demand down from consumers. `PushGroupFilters` visits
  children first, then moves eligible filters down and can invoke the UNION rule again.
- **During physical planning and execution**, scan predicates and runtime join filters can skip
  parts or row groups. See the [query lifecycle](architecture.md#query-lifecycle).

## Planning fallback and execution retry

**Planning.** An ineligible region alone does not force a rebind. When `NeedsLegacyPlan()` is true
at step 17, the result depends on the entry point.

- **`BindAndOptimize`** discards all search choices and rebinds the whole statement once with DPccp,
  using fresh IDs and the same estimates. A deferred key-overlap read, an unnesting refusal whose
  reported location could change or an aggregate placement safety check can also trigger this path.
- **`Optimize`** has only the bound tree. If that tree contains a provisional order, it returns
  `Invalid`. Otherwise it resolves positions on the tree from step 14 and returns immediately,
  skipping steps 18–28 and saving no execution fallback. The full statement planner checks the
  search status even when this intermediate result succeeded.

**Execution.** [`BuildPhysicalPlan`](../src/exec/physical_planner.cc) turns the logical plan into
operators. When available, the saved fallback is the tree after step 14. A guarded build rejection
or an out-of-memory error can trigger **one alternate logical plan**. With a finite limit and a
provisional order still present, the session can instead build a DPccp replacement on demand after
an out-of-memory error. For either logical plan, [`RunWithMemoryFallback`](../src/engine/memory_fallback.h)
can also retry that same plan without speculative allocations if they were used before a memory failure.

## Inspect a decision

Compare `explain` with `explain --join-order dpccp` for the same statement. Use `explain --physical`
to inspect operators and `explain --analyze` to run them. For
[per-region decisions](benchmarks.md#diagnosing-join-search), use
`bench --plan-stats --join-search-details` separately from timing runs.

| Observation | Meaning |
| --- | --- |
| `completed` | Number of finished region searches, including those that kept their input order. |
| `changed` | Number of replacements retained relative to the incoming tree. The result can still match DPccp. |
| `legacy_fallback` | Planning discarded an attempt and rebound the statement with DPccp. A direct DPccp choice does not set this flag. |
| `retried` | Execution used an alternate logical plan. |

See [ADR 0044](adr/0044-dphyp-join-order.md) for legality and rollout decisions and
[the J21 comparison](dphyp-comparison.md#j21-making-dphyp-the-default) for measured coverage and cost.
