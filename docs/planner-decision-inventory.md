# Planner decision inventory

Use this audit with the [tracing guide](planner-tracing.md) and [pipeline](optimizer-pipeline.md).
It tracks what a caller can learn from the most detailed single-query trace in
[ADR 0045](adr/0045-planner-tracing.md). A plan snapshot can show that a join moved. To explain why,
look for the gate that permitted the move and the evidence it used.

## Coverage by area

A site is a named choice or closely related set of checks with one purpose. It counts once even when many
nodes, trials or queries visit it. Identifiers remain stable as code moves. The audit covers decisions about
plan shape, cost, legality, implementation, sharing and recovery. It excludes mechanical traversal, ordinary
input validation and individual row operations.

- **Covered** means the trace distinguishes the listed outcomes and gives the reason or comparison.
- **Partial** means the event omits a meaningful outcome, input to the decision or rejection reason.
- **Silent** means there is no event for this choice. A surrounding pass or later outcome may still be visible.

These are reviewed classifications. A site with several tests can still be partial. A trace from one query
can miss a covered site because its inputs never reached that decision.

| Area | Covered | Partial | Silent |
| --- | ---: | ---: | ---: |
| bind | 47 | 0 | 0 |
| unnest | 23 | 0 | 0 |
| rewrite | 28 | 0 | 0 |
| place | 13 | 0 | 0 |
| share | 27 | 0 | 0 |
| order | 10 | 0 | 0 |
| cost | 15 | 0 | 0 |
| search | 35 | 0 | 0 |
| physical | 31 | 0 | 0 |
| run | 40 | 0 | 0 |
| io | 9 | 0 | 0 |

### Coverage roadmap

These stages followed the automated consistency, analysis and viewer tests in O20.
The [O27 audit](planner-trace-audit.md) distinguishes source coverage from observed decisions,
measures tracing overhead and shows when a trace can omit an entire phase.

| Stage | Scope |
| --- | --- |
| O21 | Discover equivalent shared producers, map consumers and explain selection |
| O22 | Explain sharing protection and rollback, consumer filter routing and deferred dimensions |
| O23 | Identify DPhyp region boundaries, eligibility checks and legality proofs |
| O24 | Explain DPhyp enumeration, pruning and remaining initial order and DPccp decisions |
| O25 | Complete aggregate placement evidence |
| O26 | Explain storage and I/O decisions |
| O27 | Audit the inventory and measure tracing overhead with tracing off and on |

### How to read an entry

Source paths start under `src/`. The identifier after `#` names a function or type to search for.
Rules use `phase.rule` from JSONL. For `--trace-rule`, pass only the part after the dot. Several sites can
share one rule. For example, `dphyp.memo` describes both inner and directed search. A hit for that rule
alone does not prove which implementation ran. Use the region and enumerator events for context.

### Maintaining the inventory

1. When a planner change introduces or removes a choice, update the row for that gate or assign a new
   `area.name`. Record a silent choice even if the change adds no events. Keep the site ID when a helper moves.
2. Record the source containing the emission or the silent gate. For a wrapper, use the file that forwards
   the event. List each applicable phase and rule separated by spaces. Give silent sites a dash.
3. Before marking a choice covered, check its success and refusal paths on synthetic inputs. Update the
   area counts, step links and focused regression tests in the same change.
4. Run `pixi run lint`. The [inventory check](../tools/planner_trace/inventory.py) verifies site IDs,
   source files and identifier anchors, the event names per file, the pass sequence and the area counts.
   The [offline report](planner-tracing.md#check-decision-coverage) also counts observed rules in a local export.

This source check recognizes the existing recorder APIs and wrappers. It cannot infer a new silent guard,
prove that a call is reachable, distinguish identical labels in one file or evaluate a reason's quality.
Review changes to the decision itself even when the check passes.

### Recorder events

The recorder emits these boundaries in `plan/planner_trace.cc`. Their purpose is to link choices across
the lifetime of a statement. The coverage counts exclude the boundaries and the per-pass timeline.

| Recorder | Rules | Meaning |
| --- | --- | --- |
| Start | statement.start | Options in effect for the try |
| Finish | statement.finish | Final status, scope counts and dropped records |
| BeginAttempt | planning.attempt | New or superseded logical attempt |
| BeginTrial | sharing.trial | Trial start and disposition, including loss of a consumer |
| BeginRun | execution.run | Start of physical execution within an attempt |
| BeginStep | logical.initial | Bound root before unnesting |
| Snapshot | snapshot.node | Immutable node definition when capture is enabled |

### Logical pass index

The second column names the `logical` event at each step. The last column gives starting points in the audit.
A dash marks a pipeline check or position resolution with no separate local choice listed here.
Pass events report a root change, skip, check or failure. They do not establish that a speculative choice
survived. In particular, check `sharing.trial` and `planning.attempt` before assigning a win.

| Step | Logical rule | Related sites |
| ---: | --- | --- |
| 1 | unnest | unnest.walk unnest.strategy unnest.proof |
| 2 | reassociate_left | rewrite.preserved rewrite.output |
| 3 | simplify_filtered_left | rewrite.padding |
| 4 | filter_union | rewrite.push_union rewrite.arm rewrite.arm_proof |
| 5 | metadata_count | rewrite.count |
| 6 | dependent_keys | rewrite.dependency |
| 7 | limit_below_project | rewrite.limit |
| 8 | placement_policy | bind.policy place.defer |
| 9 | exchange_aggregates | place.walk place.legality place.lookup place.price place.width place.enumeration place.construct place.exchange cost.group_rows share.collect share.equivalence share.group share.result share.bounds share.protect |
| 10 | rewrite_arithmetic | rewrite.arithmetic |
| 11 | prune | rewrite.scan rewrite.compute rewrite.anti |
| 12 | push_group_filters | rewrite.group_filter rewrite.key_transfer share.collect share.equivalence share.group share.result share.bounds share.protect |
| 13 | prune | rewrite.scan rewrite.demand |
| 14 | check_dependencies | - |
| 15 | search_join_regions | search.entry search.skipped_regions search.traversal_safety search.keep_parent search.descent search.join_shape search.extraction search.mark_dependencies search.input_safety search.scalar_proof search.rotations search.eligibility search.one_row_anchors search.orientation search.inner_graph search.inner_strategy search.discovery search.missing_child search.directed_split search.inner_memo cost.subset_rows cost.work cost.peak_memory cost.preference search.region_result search.barrier share.collect share.equivalence share.group share.result share.bounds share.protect |
| 16 | prune | rewrite.scan rewrite.demand |
| 17 | check_search | search.region_result place.defer bind.fallback |
| 18 | exchange_aggregates | place.walk place.legality place.lookup place.price place.width place.enumeration place.construct place.exchange cost.group_rows share.collect share.equivalence share.group share.result share.bounds share.protect |
| 19 | prune | rewrite.scan rewrite.demand |
| 20 | rewrite_union_aggregates | place.union place.states place.split place.pre_sum share.collect share.equivalence share.group share.result share.bounds share.protect |
| 21 | prefer_grouped_build | rewrite.group_build |
| 22 | exchange_aggregates | place.walk place.legality place.lookup place.price place.width place.enumeration place.construct place.exchange cost.group_rows share.collect share.equivalence share.group share.result share.bounds share.protect |
| 23 | aggregate_window | rewrite.window share.collect share.equivalence share.group |
| 24 | remove_self_membership | rewrite.membership rewrite.count_build |
| 25 | reassociate_null_rejected_left | rewrite.guarded rewrite.output |
| 26 | reassociate_anti | rewrite.preserved |
| 27 | scalar_on_build | rewrite.scalar rewrite.output |
| 28 | prune | rewrite.fallback rewrite.scan rewrite.demand |
| 29 | resolve_positions | - |

## Statement and query block binding

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| bind.support | plan/binder.cc#BindAndOptimize | binding.check_supported binding.check_block binding.window_execution | covered | Reports support and the first failing clause for reachable blocks by index. The post-bind syntax check also reports named or deferred windows in unused CTEs. |
| bind.reachability | plan/relation_count.cc#ReachableBlocks | binding.relation_limit binding.relation_expansion binding.from_width binding.cte_reachability | covered | Links the preflight relation count to each reachable block, its widest FROM list and its referenced and unused CTEs by declaration index. |
| bind.policy | plan/binder.cc#BindAndOptimize | binding.order_policy | covered | Distinguishes greedy, DPccp, post-unnesting search and direct binding behind a row limit. |
| bind.discarded_order | plan/binder.cc#MayDiscardOrder | binding.discard_order | covered | Shows which subqueries or UNION ALL arms with literal outputs can lose their order under a row limit and which blocks are safe. |
| bind.fallback | plan/binder.cc#BindAndOptimize | binding.rebind_dpccp binding.discard_attempt | covered | Reports the triggering stage and reason, discarded changes, trials and search limits. Summary traces can omit the detailed cause. |
| bind.block | plan/binder.cc#BindBlock | binding.bind_block | covered | Identifies the enclosing block, projection or aggregate shape, set operations and output node on success. Distinguishes unsupported forms from other binding failures. |
| bind.implicit_global | plan/binder.cc#BindBlockContents | binding.rebind_block | covered | Reports when the binder repeats a block as an implicit global aggregate. |
| bind.group_keys | plan/binder.cc#BindGroupBy | binding.group_key binding.grouping_sets | covered | Distinguishes columns, aliases, positions and computed keys, including reused slots and counts of sets that pad each key. |
| bind.aggregate_owner | plan/binder.cc#OuterAggregateOwner | binding.aggregate_owner binding.forward_aggregate | covered | Identifies the nearest owner by scope distance, local grouping exceptions and the scope checks that permit or block forwarding. |
| bind.aggregate_filter | plan/binder.cc#FilteredArgument | binding.aggregate_filter | covered | Distinguishes masking an argument from masking COUNT(*) and reports eager evaluation of Boolean operands for ordinary and window aggregates. |
| bind.sum_rewrite | plan/binder.cc#RewritableSum | binding.rewrite_sum | covered | Reports conversion to SUM plus a scaled COUNT and refusals for grouping keys, DISTINCT, FILTER, correlation or an ineligible argument. |
| bind.filtered_count | plan/binder.cc#UseExistenceJoinForBindingConstantCount | binding.filtered_count_join | covered | Reports semi and anti join replacements for filtered COUNT and the first failed check for a safe enclosing reference. |
| bind.window | plan/binder.cc#BindWindow | binding.window | covered | Reports reused windows, independent scalar ordering keys and when filtered COUNT folds to zero or retains partition evaluation. |
| bind.order | plan/binder.cc#BindOrderBy | binding.order_key | covered | Reports select item reuse, extra expressions, repeated keys, skipped single-row sorts and refusals outside a DISTINCT list. |
| bind.set_operation | plan/binder.cc#SetOperationBinder | binding.set_operation binding.set_column | covered | Distinguishes UNION ALL inputs from other set regions and identifies leaf columns that need widening, NULL typing or refusal. |

## Literals, arithmetic and predicate simplification

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| bind.date_cast | plan/binder.cc#FoldDateCasts | binding.fold_date_cast | covered | Reports conversion of a string cast to a date literal before the statement support check. |
| bind.number | plan/literal.cc#ClassifyNumber | binding.number_kind | covered | Identifies exact decimal, integer precision, approximate, oversized and invalid numeric inputs to comparison coercion. |
| bind.common_type | plan/type_fold.cc#CommonValueType | binding.common_type | covered | Reports operand and result type IDs, width and scale, NULL identities and decimal scale reduction. |
| bind.integer_range | plan/literal.cc#FoldIntegerComparison | binding.integer_range | covered | Distinguishes floor, ceiling, an exact comparison and reduction to FALSE or IS NOT NULL, with fractional and out-of-range flags. |
| bind.constant_operand | plan/binder.cc#BindConditionOf | binding.fold_constant | covered | Identifies folded comparisons and IN items, arithmetic overflow and expressions preserved for padded grouping keys. |
| bind.constant_cast | plan/binder.cc#BindCast | binding.fold_cast | covered | Distinguishes folded and invalid constants, runtime evaluation, preserved arithmetic, malformed decimal types and unsupported conversions. |
| bind.move_constants | plan/binder.cc#BindConditionOf | binding.move_constants binding.move_guard | covered | Reports simplification, FALSE and non-null tests, plus the literal, arithmetic or cast guard that stopped further moves. |
| bind.constant_order | plan/arithmetic_rewrite.cc#OrderConstants | arithmetic.constant_order | covered | Reports operands, constants, expression level and whether order, count or depth prevents regrouping. |
| bind.arithmetic_fold | plan/arithmetic_rewrite.cc#FoldConstant | arithmetic.arithmetic_fold | covered | Separates an evaluated integer constant from a column dependency and a constant left for execution. |
| bind.identity | plan/arithmetic_rewrite.cc#Simplify | arithmetic.identity | covered | Identifies the constant side, neutral operand, exact widening, refusal or zero preserving NULL and evaluation. |
| bind.factor_or | plan/binder.cc#BindElement | binding.factor_or | covered | Separates shared conjuncts from implied IN lists and records branches bound only to preserve errors, including failed checks. |
| bind.implied_list | plan/or_factoring.cc#DeriveImpliedInLists | binding.implied_list | covered | Tracks candidate ordinal and branch count. Distinguishes missing bounds, mixed kinds, singletons, existing predicates and a new list. |
| bind.domain_bound | plan/predicate_domain.cc#PredicateTupleBound | statistics.domain_bound statistics.domain_key statistics.domain_combine | covered | Shows key reductions, intersection or union of arms, which bound wins, and remaining work or exhaustion. Bounds themselves stay private. |

## Predicate placement, input estimates and initial joins

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| bind.outer_blocks | plan/binder.cc#BuildBlocks | binding.outer_blocks | covered | Identifies each LEFT or FULL join by FROM position, its left and right join blocks and the relation the enclosing block orders. |
| bind.outer_condition | plan/binder.cc#BindUnitConjunct | binding.route_outer_on | covered | Reports right input filtering, key creation, residual inputs and rejection of references outside the outer join. |
| bind.local_condition | plan/binder.cc#BindOnOneRelation | binding.route_predicate | covered | Distinguishes a scan predicate from a compound condition, a computed filter or a filter above an input that can contain padded rows. |
| bind.join_condition | plan/binder.cc#BindAcrossRelations | binding.route_predicate binding.join_key | covered | Reports new and merged keys. For residuals, distinguishes predicate shape, invalid input sets, missing key types and inexact widening. |
| bind.key_type | plan/key_type.cc#KeyType | binding.key_type | covered | Reports input types, decimal widths and scales, and the common key type or the reason exact comparison is unavailable. |
| bind.equivalent_keys | plan/binder.cc#BindWhere | binding.infer_join_edges | covered | Reports written and inferred edge counts per join block. Match the block to order.infer_keys for each equality class and its endpoints. |
| bind.key_domain | plan/binder.cc#KeyDomainOf | statistics.key_domain | covered | Distinguishes footer ranges, distinct count hints, missing statistics, expressions, unsupported casts and columns outside a base table. |
| bind.predicate_rows | plan/binder.cc#FilteredRelationRows | statistics.predicate_rows | covered | Reports scan predicate estimates and constant FALSE, and explains skipped estimates for unknown row counts, derived inputs and nonlocal columns. |
| bind.input_rows | plan/binder.cc#OrderBlock | statistics.input_rows | covered | Reports each local input estimate and distinguishes table rows, filtered rows, derived inputs, outer joins and unknown counts. |
| bind.disconnected | plan/binder.cc#OrderBlock | binding.disconnected_inputs binding.one_row_input | covered | Shows which inputs qualify as unfiltered one-row aggregates and why others stay in the core. Identifies the seed and both counts. |
| bind.residual_cost | plan/binder.cc#OrderConnectedBlock | binding.residual_cost | covered | Reports the comparison and payload column counts passed to DPccp or the ordering policy, block shape or predicate test that rules out this cost model. |
| bind.overlap | plan/binder.cc#RefineBuildSides | statistics.key_overlap binding.refine_build | covered | Explains shape, selectivity and scan limits, unavailable statistics and failed reads. Reports the overlap estimate and build choice against the required margin. |
| bind.outer_build | plan/binder.cc#UnitNode | binding.outer_build | covered | Shows the chosen build side, both input estimates and whether the preserved side ratio or a fixed choice governs it. |
| bind.join_step | plan/binder.cc#CoreTree | binding.join_step | covered | Records keyed joins and cross products, both child IDs, row estimates, build orientation and the resulting node. |
| bind.semi_pushdown | plan/binder.cc#PushSemiJoinsDown | binding.push_semi_join | covered | Reports the chosen relation or a blocking join shape, probe, missing estimate or unfavorable input and result row counts. |

## Subquery binding and unnesting

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| bind.subquery_shape | plan/binder.cc#BindSubqueryBlock | binding.subquery_shape binding.subquery_binding | covered | Links each free column to its subplan and distinguishes dependent joins, one-row proofs, scalar cardinality checks, EXISTS over LIMIT 1 and shape refusals. |
| bind.subquery_kind | plan/binder.cc#JoinSubquery | binding.subquery_kind binding.replace_mark | covered | Reports the join kind for scalar, existence and membership tests. Shows whether a mark can become a semi or anti join or must remain for safety or another consumer. |
| bind.subquery_reuse | plan/binder.cc#SubqueryValue | binding.subquery_reuse | covered | Links scalar values and membership marks by column ID. Reports fresh bindings, immediate reuse and reuse after visibility, alias or probe checks. |
| bind.subquery_build | plan/binder.cc#SubqueryJoinNode | binding.subquery_build | covered | Reports the estimates used to choose the build side, fixed right builds and deferred choices for dependent joins. |
| unnest.walk | plan/unnesting.cc#WalkNode | unnest.dependent_join | covered | Links the original dependent join to its rewritten result, or reports an unsupported shape or invariant failure after walking the replacement. |
| unnest.skip | plan/unnesting.cc#Unnest | unnest.dependent_join | covered | Reports a skipped pass when the tree contains no dependent join. |
| unnest.strategy | plan/unnesting.cc#UnnestWithoutMixedGrouping | unnest.unnest_strategy | covered | Distinguishes membership, single-match scalar, lifted EXISTS, an independent filtered aggregate and scalar aggregation. |
| unnest.descent | plan/unnesting.cc#Descend | unnest.descent | covered | Identifies the operator, mode and depth when maps or sorts are dropped, operations are carried, the correlation is found or descent stops. |
| unnest.refusal | plan/unnesting.cc#Refuse | unnest.unnest_refusal unnest.descent | covered | Distinguishes blocked descent by strategy, missing correlations, unsafe inputs, unsupported keys and order-sensitive evaluation for each rejected attempt. |
| unnest.exists | plan/unnesting.cc#ExistsJoin | unnest.exists | covered | Distinguishes empty and redundant limits, a lifted join, a single witness, static aggregation and grouping or OFFSET per binding. |
| unnest.lift | plan/unnesting.cc#LiftJoin | unnest.lift_conjunct unnest.lift_build | covered | Classifies conjuncts by ordinal as equality keys, NULL-equal keys or residuals reading one or both inputs. Reports build orientation, estimates, ratio and witness limits. |
| unnest.joined_bindings | plan/unnesting.cc#LiftJoinedBindings | unnest.joined_bindings unnest.unnest_refusal | covered | Reports matching tuple width, join kind, build side and whether one input only supplies a witness. Identifies mismatched keys and unsafe join conditions. |
| unnest.membership_key | plan/unnesting.cc#MembershipUsesHashKey | unnest.membership_key | covered | Reports a correlation key or safe residuals permitting hashing, or the deferred item, unsafe residual or NULL semantics requiring a comparison. |
| unnest.mark | plan/unnesting.cc#LiftJoin | unnest.mark unnest.mark_reduction | covered | Distinguishes a direct key, presence test, grouped counts and candidate tests. Gives nullability proofs and estimated groups and rows when they affect the choice. |
| unnest.membership | plan/unnesting.cc#WalkDependent | unnest.membership unnest.nested_cost | covered | Reports independent NOT IN and nested lookups, probe and domain barriers, replay safety, and the estimated candidate pairs compared with the cost threshold. |
| unnest.scalar | plan/unnesting.cc#SingleJoin | unnest.scalar unnest.unnest_refusal | covered | Distinguishes a lifted single match, ranking per binding, a scalar aggregate and partitioned evaluation. Reports whether all bindings must be consumed and why a slice is refused. |
| unnest.scalar_keys | plan/unnesting.cc#ValueJoin | unnest.scalar_key unnest.rollback | covered | Identifies missing and selected representatives by column ID, computed or widened equalities by expression slot, lifted guards and retries with normalized keys. |
| unnest.join_back | plan/unnesting.cc#ValueJoin | unnest.join_back | covered | Reports INNER or LEFT, treatment of empty values, an empty outer input, dependence on the outer row and the need for enabled keys. |
| unnest.empty_proof | plan/unnesting.cc#ProveJoinBack | unnest.empty_proof | covered | Identifies strict expressions that propagate NULL, the rejecting predicate by ordinal and ancestor depth, a blocking operator or the absence of a rejecting filter. |
| unnest.key_restriction | plan/unnesting.cc#RestrictToTheOuterKeys | unnest.key_restriction rewrite.key_restriction physical.key_restriction | covered | Reports the scan filter shortcut, cloning, key barriers and the fourfold row test. A cheaper membership source selected after pushdown or the parallel reader proof reports the previous and filtered build estimates. |
| unnest.domain | plan/unnesting.cc#CorrelatedDomainJoin | unnest.unnest_strategy unnest.unnest_refusal unnest.domain unnest.rollback | covered | Identifies the domain type, exact binding source, replay failures and reductions to a flag, a grouping detail or a single witness. |
| unnest.domain_operations | plan/unnesting.cc#DomainBindings | unnest.domain_operation unnest.unnest_refusal | covered | Shows which join inputs and set arms carry bindings, which independent inputs can run once, and where predicates or witness limits apply. |
| unnest.window | plan/unnesting.cc#CorrelatedDomainJoin | unnest.window unnest.rollback | covered | Distinguishes scalar or membership reduction, a rejected reduction, per-binding partitioning, elimination for EXISTS and rollback of a failed lift. |
| unnest.grouping | plan/unnesting.cc#UnnestOrdinary | unnest.grouping unnest.rollback | covered | Distinguishes direct set and correlated grouping domains from an ordinary attempt for independent grouping sets and its possible rollback. |
| unnest.retry | plan/unnesting.cc#UnnestJoin | unnest.unnest_strategy unnest.rollback unnest.retry | covered | Reports empty marked EXISTS, retry eligibility and whether a slice, unresolved reference or domain error determines the final result. |
| unnest.proof | plan/unnesting.cc#UnnestJoin | unnest.unnest_proof | covered | Confirms closure and preserved columns or distinguishes an open right input, a new free variable and a lost output column. |
| unnest.nested_retry | plan/unnesting.cc#WalkDependent | unnest.rollback unnest.unnest_refusal unnest.suppress_build | covered | Reports pending probe completion, retries with exact bindings, unsafe siblings, scalar groups or set inputs and suppression of the build for an empty probe. |

## Logical rewrites and pruning

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| rewrite.preserved | plan/optimizer.cc#ReassociatePreservedJoins | rewrite.reassociate_left rewrite.reassociate_anti | covered | Reports orientation, join conditions, preserved-key and input safety failures, missing estimates and probe comparisons. |
| rewrite.padding | plan/optimizer.cc#SimplifyFilteredLeftJoins | rewrite.left_to_inner rewrite.padding_proof | covered | Links the rejecting predicate ordinal and kind to the join, or reports why it stays outer. A conversion gives moved predicate count and old and new builds. |
| rewrite.push_union | plan/union_branches.cc#Movable | rewrite.push_union | covered | Checks the union mapping, predicate columns and constant barriers before moving the filter. |
| rewrite.arm | plan/union_branches.cc#IntoBranches | rewrite.union_branch | covered | Distinguishes a discarded arm, an unconditional arm and an arm retaining residual filters by input ordinal. |
| rewrite.empty_union | plan/union_branches.cc#IntoBranches | rewrite.empty_union | covered | Reports surviving arm count or retention of the first arm under FALSE to preserve the output schema. |
| rewrite.arm_proof | plan/union_branches.cc#TruthInBranch | rewrite.arm_proof | covered | Traces constant sources through projections, computations and exact casts, including failed proofs and type mismatches. |
| rewrite.truth | plan/branch_truth.cc#TruthOver | rewrite.branch_truth | covered | Distinguishes NULLs, membership, comparisons, incompatible domains and missing operands with always and never verdicts. |
| rewrite.count | plan/optimizer.cc#CountStarToRowCount | rewrite.metadata_count | covered | A sole global count uses an exact row count or reports an indirect scan, an unknown count or a disabled rewrite. |
| rewrite.dependency | plan/optimizer.cc#DependentKeys | rewrite.dependent_keys rewrite.dependency_proof | covered | Reports early stops and identifies each computed key, its inputs and whether a non-key or DOUBLE blocks the proof. |
| rewrite.limit | plan/optimizer.cc#LimitBelowProject | rewrite.limit_below_project rewrite.limit_barrier | covered | Reports each projection or computation crossed, then the node and operator stopping movement. |
| rewrite.arithmetic | plan/optimizer.cc#RewriteArithmeticIn | rewrite.arithmetic | covered | Reports normalization or retention by node and expression ordinal. The arithmetic phase reports individual rule choices. |
| rewrite.scan | plan/optimizer.cc#Pruner | rewrite.scan_columns | covered | Reports required and incoming column counts on each scan visit, including unchanged demand. |
| rewrite.compute | plan/optimizer.cc#Pruner | rewrite.prune_compute | covered | Identifies each discarded expression and output column, then whether the compute node survives. |
| rewrite.demand | plan/optimizer.cc#Pruner | rewrite.column_demand | covered | Reports the size of the propagated ID set after predicates, keys, residuals and set or window barriers. This set can include IDs belonging to sibling inputs. |
| rewrite.anti | plan/optimizer.cc#Pruner | rewrite.anti_join | covered | Reports conversion to ANTI or the failed build, predicate, unmatched-row or unused-output proof. |
| rewrite.group_filter | plan/optimizer.cc#PushGroupFilters | rewrite.group_filter rewrite.group_predicate | covered | Records grouped probe and safety gates, per-predicate retention or key movement, and the final filter disposition. |
| rewrite.key_transfer | plan/optimizer.cc#PushGroupFilters | rewrite.propagate_key | covered | Reports direction, failure to prove safety, incompatible keys and restrictions on transfers from a nullable input. |
| rewrite.key_safety | plan/optimizer.cc#PushKeyFilter | rewrite.key_safety | covered | Identifies protected producers, projections, aggregate keys, computations and join barriers along the pushdown path. |
| rewrite.domain | plan/optimizer.cc#ComputeSafety | rewrite.compute_domain | covered | Records the arithmetic proof used and whether it succeeded, including missing bounds, checked ranges and decimal precision. |
| rewrite.determinism | plan/optimizer.cc#CheckJoinExpression | rewrite.join_expression | covered | Reports compute, residual and partial aggregate proofs, distinguishing volatility from a possible evaluation failure. |
| rewrite.group_build | plan/optimizer.cc#PreferGroupedBuild | rewrite.prefer_grouped_build | covered | Distinguishes build shape, pushed keys, width, equality and key type, provenance, range and ratio failures. Reports a final residual lookup selected using the overlap estimate. Separately reports prefix precomputation or its refusal due to residual shape, unsafe expressions, probe dependencies, payload requirements, column ID exhaustion or disjoint key ranges. |
| rewrite.window | plan/optimizer.cc#RewriteAggregateWindow | rewrite.aggregate_window rewrite.window_proof | covered | Identifies grouped averages and scalar totals derived from subtotals. Reports mismatched inputs, missing row bounds, insufficient grouping reduction on scans, unsafe arguments, wide products and residuals. |
| rewrite.membership | plan/optimizer.cc#RemoveRepeatedSelfJoinMembership | rewrite.remove_self_membership | covered | Reports semi and inner join shape, key, build scan, type and membership proof outcomes. |
| rewrite.count_build | plan/optimizer.cc#PreferCountMembershipBuild | rewrite.membership_build | covered | Reports a preserved build for correlated COUNT, blocking consumers, unsafe expressions, unsuitable joins, missing exact builds and unbounded payloads. Compares estimated outer and grouped payloads and checks build bytes against the memory limit. |
| rewrite.guarded | plan/optimizer.cc#ReassociateNullRejectedLeftJoin | rewrite.reassociate_null_rejected_left | covered | Distinguishes padding, outer conditions, unsafe inputs, missing estimates, reduction and guard limits. |
| rewrite.scalar | plan/optimizer.cc#PlaceScalarEqualityOnBuild | rewrite.scalar_on_build | covered | Identifies predicate count, column equality, type, safety, scalar arity, build extraction and probe key decisions. |
| rewrite.output | plan/optimizer.cc#OptimizeBoundPlan | rewrite.preserve_output | covered | Reports discarded candidates at steps 2, 25 and 27. With snapshots enabled, candidate_id links to the discarded tree. |
| rewrite.fallback | plan/optimizer.cc#OptimizeBoundPlan | rewrite.memory_fallback | covered | Distinguishes a saved tree for a memory limit or guarded build from a missing retry slot or limit. |

## Aggregate placement and UNION alternatives

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| place.defer | plan/aggregate_placement.cc#NeedsOriginalPlacement | placement.defer_partial | covered | Names calls that prevent movement or whose accumulator may fail. Links the first unsafe normalized expression to its compute, input column, call or grouping key and the join that can expose it. |
| place.walk | plan/aggregate_placement.cc#EachBelowAggregate | placement.partial_path | covered | Reports descent through computes, projections and either join input, and identifies the aggregate, stopping operator, depth and search phase. |
| place.legality | plan/aggregate_placement.cc#PlacementAt | placement.partial_legality | covered | Reports the offending call or key, column and input sides, the first padding ancestor or the checked accumulator or DOUBLE that blocks a delayed partial. |
| place.enumeration | plan/aggregate_placement.cc#AdmittedPlacements | placement.partial_legality placement.partial_candidate | covered | Gives the rank, count, join, side and depth of every admitted candidate before construction starts, including untried alternatives. |
| place.lookup | plan/aggregate_placement.cc#EstimateLookupSlice | placement.lookup_slice | covered | Explains the safety and statistics checks for a filtered lookup and the resulting row estimates. |
| place.price | plan/aggregate_placement.cc#PlacementAt | placement.partial_cost | covered | Records input, join, depth, side, row and group estimates, thresholds, costs and the gate verdict before construction. |
| place.width | plan/aggregate_placement.cc#GroupingCostOf | placement.grouping_width | covered | Reports the type and contribution of each grouping key to the cost. |
| place.construct | plan/aggregate_placement.cc#Exchange | placement.exchange_aggregates | covered | Identifies the call, key, expression, column or path node that prevented construction, including safety, null padding and demand above the partial. |
| place.exchange | plan/aggregate_placement.cc#ExchangeAggregates | placement.exchange_aggregates | covered | Reports protected members and filtered lookup skips, and identifies the constructed result, chosen join and depth. |
| place.union | plan/union_aggregate.cc#RewriteUnionAggregates | placement.union_candidate placement.union_eligibility | covered | Distinguishes shape, build key provenance, row and domain estimates, arm and part sizes, and the first call that cannot merge at the join bound. |
| place.split | plan/union_aggregate.cc#WorthSplitting | placement.union_split placement.union_arm_cost | covered | Reports the thread, group and budget gates, lanes and skew per arm, running cost and early termination. |
| place.pre_sum | plan/union_aggregate.cc#PreSum | placement.union_measure placement.union_pre_sum | covered | Names the failing call, CASE shape, operand or column. Links each supported call to a new or reused measure and reports per-arm domain and state checks and the required reduction. |
| place.states | plan/union_aggregate.cc#FitsStates | placement.union_states | covered | Compares the required state bytes with available memory and distinguishes an unlimited budget. |

## Sharing and deferred work

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| share.equivalence | plan/shared_sub_plans.cc#NodeKey | sharing.equivalence sharing.collect | covered | Describes which content and origins enter a key, identifies an ineligible child and links matching occurrences by the first node seen. The key stays private. |
| share.windows | plan/shared_sub_plans.cc#ShareableWindow | sharing.window_eligibility | covered | Checks the call, frame, partition and ordering requirements and distinguishes safe inputs from disabled or unsupported windows. |
| share.collect | plan/shared_sub_plans.cc#FindSharedSubPlans | sharing.discovery sharing.collect sharing.select_producer | covered | Identifies the traversal, equivalent occurrences, compound and streaming boundaries, overlap, accepted members and selected or deferred producers. |
| share.group | plan/shared_sub_plans.cc#GroupOf | sharing.group_mapping | covered | Identifies the widest member, each reader and remapped slots. Reports the output that could not be matched by origin and path. |
| share.result | plan/shared_sub_plans.cc#WorthSharingResult | sharing.result | covered | Compares input rows with the threshold for this number of readers. Distinguishes unknown or insufficient input, window results and the result size test. |
| share.bounds | plan/shared_sub_plans.cc#FitsSharedResult | sharing.bounds | covered | Reports the group bound, byte cap, estimation allowance, refined row cap and direct, filtered or conditional unique-build admission. |
| share.compound | plan/shared_sub_plans.cc#WorthSharingCompound | sharing.compound | covered | Compares input work, output rows and fixed result width against the reduction and size requirements for a compound producer. |
| share.join | plan/shared_sub_plans.cc#FitsSharedJoin | sharing.join | covered | Reports the reduction threshold, widths, incompatible reader and row limit for a shared join. |
| share.topn | plan/shared_sub_plans.cc#SharedTopNBuild | sharing.topn_build | covered | Checks the ordered inner and semi join builds, membership equivalence and dependency on a selected aggregate. Identifies the chosen dependency and parallel eligibility. |
| share.partition_order | plan/shared_sub_plans.cc#SharedPartitionTopN | sharing.partition_order | covered | Checks a positive bounded limit, offset, sort shape and projected keys. Counts keys verified before a refusal. |
| share.pruning | plan/shared_sub_plans.cc#PrunesScanParts | sharing.partition_pruning | covered | Reports whether a partition restriction can prune a direct scan or sits above an indirect or joined input. |
| share.partitions | plan/shared_sub_plans.cc#WorthSharingPartitions | sharing.partition_candidate sharing.partition_scan sharing.partition_budget | covered | Reports candidate readers and observed value counts, the remaining group allowance before and after each scan, and the final budget verdict. |
| share.readers | plan/shared_sub_plans.cc#HasReaderParts | sharing.reader_parts | covered | Distinguishes possible overlap on a direct scan from requiring a possible part for every lookup reader. |
| share.states | plan/shared_sub_plans.cc#CanSeparateStates | sharing.separate_states | covered | Reports which aggregate state and argument checks permit independent per-reader accumulation. |
| share.exact | plan/shared_sub_plans.cc#CanCombineExactPartitions | sharing.exact_partitions | covered | Reports whether the group shape, aggregate states, join and lookup filter permit combining exact partitions. |
| share.rollup | plan/shared_sub_plans.cc#CanDiscoverBelowRollup | sharing.rollup | covered | Reports whether floating keys, incompatible states or overflow risk stop discovery below a rollup. |
| share.order | plan/shared_sub_plans.cc#FitsSharedOrderedOutput | sharing.ordered_output | covered | Compares output width and a limit or capped row bound with the buffer budget. Identifies an unbounded variable-width result. |
| share.protect | plan/optimizer.cc#PreserveSharedAggregates | sharing.hold_estimate sharing.protect_consumer sharing.protect | covered | Distinguishes direct, refined and cached estimates. Links lost consumers to the original producer and explains retention, a retry with a larger protected set or restoration of the original tree. |
| share.key_union | plan/shared_sub_plans.cc#GroupKeyProducer | sharing.group_key_union | covered | Shows mapped key slots, per-reader bounds, distinct value counts and the size cap. Records when a reader leaves a key unrestricted or the union cannot move below grouping. |
| share.common_filter | plan/shared_sub_plans.cc#Producer | sharing.common_filter | covered | Maps reader comparisons to producer slots, rejects incompatible or unmatched predicates and counts those retained above the group. Identifies equalities already pushed. |
| share.push | plan/optimizer.cc#PushGroupKey | sharing.reader_filter sharing.push_group_key rewrite.key_safety rewrite.compute_domain | covered | Explains reader barriers, discarded predicates and materialized selections. Links a combined restriction to the safety checks and resulting producer. |
| share.fact | plan/optimizer.cc#FilterSharedFact | sharing.lookup_keys sharing.fact_filter | covered | Maps each filtered lookup to a common grouping key, including a guarded reader's reduced membership lookup. Compares the total lookup rows with the fact scan before adding a semi join on the union of keys. |
| share.period | plan/optimizer.cc#JoinPeriodLookup | sharing.compact_periods sharing.period_lookup | covered | Checks disjoint periods, matching partials, lookup compatibility and the probe size. Reports whether a single period can restore fixed keys or the producer must carry lookup columns. |
| share.deferred | plan/deferred_dimension_join.cc#FindDeferredDimensionJoin | sharing.deferred_dimension | covered | Identifies the first failed branch or output guard, or links the ordered plan to its deferred lookup candidate. |
| share.surrogate | plan/deferred_dimension_join.cc#Group | sharing.surrogate | covered | Checks the common dimension, surrogate grouping, fixed extra keys and compatible fields. Reports which slot prevents a single group per surrogate. |
| share.dimension_join | plan/deferred_dimension_join.cc#Join | sharing.dimension_join | covered | Checks that both branches use the same business field and that residuals survive surrogate substitution. Identifies a conflicting residual. |
| share.dimension | plan/deferred_dimension_join.cc#KeepsPartial | sharing.keeps_partial | covered | Compares partial and final aggregate kinds and types and identifies the proof or refusal for carrying a state across the deferred lookup. |

## Initial join order

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| order.relation_limit | plan/relation_count.cc#Top | binding.relation_limit binding.relation_expansion binding.from_width | covered | Identifies the enclosing item whose contribution exceeded the limit, including repeated CTE charges. Links nested bodies to their counts and widest reachable FROM lists. |
| order.infer_keys | plan/join_order.cc#InferJoinEdges | binding.equivalent_key | covered | Links written and inferred column pairs by equality class and join block. Identifies null-safe keys strengthened by ordinary equality. |
| order.independent_keys | plan/join_order.cc#OrderJoins | binding.independent_key | covered | Shows each retained or implied equality in the chosen order with its join block, component, step, edge, column pair and null matching mode. |
| order.components | plan/join_order.cc#OrderJoins | binding.component_input binding.component_order | covered | Maps original inputs to local component positions and reports estimates, probe choice and ties. |
| order.strategy | plan/join_order.cc#Order | binding.initial_order | covered | Reports binary orientation, deferred search, DPccp, greedy ordering or fallback with input and edge counts, the vertex limit and build ratio. |
| order.greedy_start | plan/join_order.cc#Greedy | binding.greedy_probe | covered | Identifies the starting input and whether its row count is largest or unknown. |
| order.greedy_step | plan/join_order.cc#Greedy | binding.greedy_candidate | covered | Reports disconnected inputs and each comparison against the smallest output estimate so far, grouped by step. |
| order.dpccp_pairs | plan/join_order.cc#Solve | binding.dpccp_neighbors binding.dpccp_pair | covered | Reports available and excluded neighbors and the order in which connected splits are discovered by component. Match the masks to dpccp_candidate for consideration order. |
| order.dpccp_memo | plan/join_order.cc#Consider | binding.dpccp_candidate | covered | Reports consideration order, candidate and incumbent masks and costs, first insertions, improvements, ties and losses. |
| order.dpccp_orientation | plan/join_order.cc#Emit | binding.dpccp_orientation | covered | Links the costed split to operand normalization, unknown probe handling and the executable build choice. |

## Cardinality, cost and memory

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| cost.overlap_scan | plan/join_statistics.cc#ReserveOverlapScan | statistics.overlap_scan | covered | Reports requested rows and parts, available budgets and the reason a scan proceeds or is deferred. |
| cost.domain | plan/join_statistics.cc#ColumnDomain | statistics.column_range statistics.column_domain | covered | Reports range validity, the first failing part, non-null counts, capped spans and distinct-count fallbacks without exposing extrema. |
| cost.predicate | plan/join_statistics.cc#PredicateRows | statistics.selectivity | covered | Identifies the comparison or list formula, defaults, eligible values and estimated rows without exposing literals. |
| cost.filter | plan/join_statistics.cc#FilteredScanRows | statistics.filter_factor statistics.filter_rows | covered | Shows the strongest restriction, correlated domains, the factors multiplied across distinct domains and the final cap. |
| cost.operator_rows | plan/join_statistics.cc#RowsOf | statistics.operator_rows statistics.set_rows | covered | Reports scan, join and child estimates, set operation bounds and where counts become unknown. |
| cost.group_rows | plan/join_statistics.cc#GroupedRows | statistics.group_key statistics.group_rows | covered | Shows the source of each domain, alias reuse, null allowance, missing bounds and the cap by input rows. |
| cost.subset_rows | plan/join_cost.cc#SubsetRows | cost.subset_key cost.subset_input cost.subset_rows | covered | Identifies the strongest divisor per relation pair and shows the running estimate in input order, including empty and unknown inputs. |
| cost.join_rows | plan/join_cost.cc#JoinRowsOf | cost.join_rows | covered | Reports the crossing divisor and controlling key, product, nonempty floor or empty result. Marks use of a representative uniform key. |
| cost.build_side | plan/join_cost.cc#ChooseBuildSide | cost.build_side | covered | Compares row estimates against the strict build threshold with the configured ratio in hundredths. Distinguishes unknown estimates and ties. |
| cost.work | plan/join_cost.cc#StepCost | cost.work | covered | Breaks down the step cost into build, output, live field and gathering charges with any comparison discount. |
| cost.build_memory | plan/join_memory.h#JoinBuildBytes | cost.build_memory | covered | Shows stored rows and width, row references, hash state, match tracking and the treatment of unknown rows. |
| cost.peak_memory | plan/join_memory.h#CombineJoinMemory | cost.probe_memory cost.peak_memory | covered | Reports window and match storage, retained child state and overlapping builds. Identifies the stage that sets the peak. |
| cost.memory_dominance | plan/join_memory.h#DominatesJoinOrder | cost.memory_dominance | covered | Compares work, peak and retained bytes for a pair of alternatives and explains when memory can be ignored. |
| cost.preference | plan/join_memory.h#BetterJoinOrder | cost.preference | covered | Reports both costs, peaks, the limit and fit decisions. A tie keeps the incumbent. |

## Region traversal and join legality

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| search.entry | plan/post_unnesting_search.cc#TryRegion | dphyp.region_entry dphyp.region | covered | Identifies the first protected descendant, a lone inner join or the selected search strategy. Follow extraction, input_safety and scalar_proof in the same region to the failing node. |
| search.region_result | plan/post_unnesting_search.cc#End | dphyp.region | covered | Reports the local choice or fallback, graph size, work, pairs and memo entries with original and best cost and peak estimates when available. |
| search.skipped_regions | plan/post_unnesting_search.cc#Inventory | dphyp.region | covered | Links a skipped region to the ancestor or earlier fallback with blocker_node and, for a failed region, blocker_region. |
| search.barrier | plan/post_unnesting_search.cc#Stop | dphyp.barrier | covered | Identifies the stopping node, barrier reason and whether a deferred order requires fallback. |
| search.traversal_safety | plan/post_unnesting_search.cc#TraversalBarrier | dphyp.traversal_safety | covered | Reports safe boundaries and the first failing group key, aggregate, filter, computation or residual by node and slot. Also identifies preserved builds, guarded joins, scalar checks and order barriers. |
| search.keep_parent | plan/post_unnesting_search.cc#CanKeepParent | dphyp.keep_parent | covered | Distinguishes parent shape and order checks, both safe inputs and the first unsafe descendant on the left or right, including non-inner and keyless joins. |
| search.descent | plan/post_unnesting_search.cc#Visit | dphyp.descent | covered | Explains when to try smaller regions, stop at a completed region, drop a permutation below an aggregate, or skip a sibling or sharing retry after fallback. |
| search.join_shape | plan/join_region.cc#CheckShape | dphyp.join_shape | covered | Identifies guarded and cross joins, null-aware key and build checks, strict FULL equality and scalar candidates. A rejected child can remain an opaque input. |
| search.extraction | plan/join_region.cc#Visit | dphyp.extraction | covered | Maps input occurrences and original join splits, follows direct projections and scalar copies, and identifies opaque boundaries, unresolved or dependent plans and the first excess vertex. |
| search.mark_dependencies | plan/join_region.cc#Join | dphyp.mark_dependency | covered | Identifies a mark used as a rejected key or links a residual consumer to the mark producer and its required matching input mask. |
| search.input_safety | plan/inner_join_inputs.cc#Input | dphyp.input_safety | covered | Identifies each input, safe and rejected filters and computations, scan and column failures and opaque operators by node, slot and column where applicable. |
| search.input_domains | plan/inner_join_inputs.cc#SetDomains | statistics.input_domain statistics.key_domains | covered | Reports domain sources through scans, grouping and copied columns, plus non-null evidence for null-equal keys. |
| search.scalar_proof | plan/inner_join_inputs.cc#Scalar | dphyp.scalar_proof | covered | Explains cardinality from exact counts, global aggregates or complete grouping keys. Identifies unsafe aggregate calls, missing keys, multiple build inputs and rejected subtrees. |
| search.rotations | plan/join_conflicts.cc#BlocksBothRotations | dphyp.rotation | covered | Names both operators, the rotation law and the side being tested. Distinguishes strict FULL pairs, restricted lookups and exchanges requiring INNER joins. |
| search.eligibility | plan/join_conflicts.cc#Eligibility | dphyp.rotation dphyp.eligibility | covered | Reports associativity and the predicate proving LEFT null rejection, generated implications, endpoint expansion, absorbed and outstanding conflicts, and fixed right inputs. |
| search.one_row_anchors | plan/join_conflicts.cc#OneRowAnchors | dphyp.one_row_anchor | covered | Follows the original probe into independent inner joins, explains which subtrees split and where a scalar consumer or another join kind prevents movement. |
| search.orientation | plan/join_conflicts.cc#Applies | dphyp.orientation | covered | Reports each tested orientation, the matching anchor or failed endpoint, fixed right input or unsatisfied implication with trigger and required masks. Requires search detail. |

## DPhyp enumeration, memo and reconstruction

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| search.strategy | plan/dphyp_trace.h#TraceDPhypInputs | dphyp.enumerator | covered | Reports the chosen strategy with work, entry, vertex and memory limits, batch size and build ratio. |
| search.vertices | plan/dphyp_trace.h#TraceDPhypInputs | dphyp.vertex | covered | Maps each region mask to the input node and row estimate after renumbering, including unknown estimates. |
| search.missing_child | plan/dphyp_trace.h#TraceMissingChild | dphyp.split | covered | Identifies the left and right masks and which children lack a legal plan in the work-only, memory-aware and directed searches. |
| search.discovery | plan/dphyp.cc#Grow | dphyp.destination dphyp.neighbor dphyp.grow dphyp.pair dphyp.work_limit | covered | Explains far endpoint reduction, seed exclusions, subset growth charges and the position of each complete split in its size bucket. Identifies the first visit or orientation beyond the work budget. |
| search.work_memo | plan/dphyp.cc#Retain | dphyp.memo | covered | Reports oriented splits, candidate and incumbent costs, insertions, improvements, ties, higher costs and entry limit failures. |
| search.work_winner | plan/dphyp.cc#Solve | dphyp.winner | covered | Reports the final full-set split and winning work estimate. |
| search.inner_graph | plan/inner_join_search.cc#TraceEdges | dphyp.input_order dphyp.hyperedge | covered | Maps extracted inputs to search ordinals before eligibility, then reports keys, null matching, domains and residual endpoints. Match column pairs with binding.equivalent_key to follow equality inference. |
| search.residuals | plan/inner_join_search.cc#Collect | dphyp.residual_anchor | covered | Explains unsafe residuals and why constants or single-input predicates stay at their original split. |
| search.inner_strategy | plan/inner_join_search.cc#SearchInnerRegion | cost.memory_bound cost.fixed_build cost.reprice | covered | Reports the bound for all orders, the proof for a fixed build and when work alone can rule out reconstruction. |
| search.inner_memo | plan/inner_join_search.cc#Retain | dphyp.memo dphyp.evict dphyp.crossing_key dphyp.work_limit | covered | Reports crossing key independence and uniform domains, work exhaustion, insertions, dominance, evictions and capacity failures with candidate links, build choice, rows, work and memory. |
| search.inner_winner | plan/inner_join_search.cc#Solve | dphyp.winner | covered | Identifies the best memo entry with cost and peak. Follow cost.preference for comparisons between complete alternatives. |
| search.inner_build | plan/inner_join_search.cc#Build | dphyp.reconstruct dphyp.reconstruct_key dphyp.reconstruct_residual cost.inner_step | covered | Reports key independence, placement at the first split covering each residual, executable build and repriced steps. |
| search.directed_graph | plan/directed_join_search.cc#TraceEdges | dphyp.hyperedge dphyp.conflict | covered | Reports operator endpoints, reads, fixed right inputs, key count, residual presence and outstanding trigger and required masks. |
| search.directed_proofs | plan/directed_join_search.cc#Prepare | cost.directed_proof | covered | Reports suppression across null padding, missing witness statistics, residual safety and connectivity. |
| cost.witness_rows | plan/directed_join_search.cc#Survivors | cost.witness_rows cost.directed_rows cost.directed_work cost.broadcast_memory | covered | Shows the controlling witness key, coverage and null evidence, survivor and padded row estimates, work charges and broadcast storage. |
| search.directed_split | plan/directed_join_search.cc#Combine | dphyp.split dphyp.work_limit | covered | Reports exhausted orientations, consumed operators, missing inputs, witness masks and the first live consumer or output. Match masks and operator with dphyp.orientation for failed implications. |
| search.directed_memo | plan/directed_join_search.cc#Retain | dphyp.memo dphyp.evict | covered | Links retained, rejected and evicted candidates to their children with operator use, visibility, orientation, streaming state, rows, work and memory. |
| search.directed_winner | plan/directed_join_search.cc#Solve | dphyp.winner | covered | Identifies the best memo entry with work and peak. Follow cost.preference for fit and work comparisons by candidate. |
| search.directed_build | plan/directed_join_search.cc#Build | dphyp.reconstruct cost.directed_build | covered | Reports input build overrides before pricing, reversal, build restrictions and ratio decisions alongside the reconstructed operator, rows, cost and peak. |

## Physical planning and operator selection

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| physical.parse | engine/session.cc#ParseAndBind | parse.statement | covered | Reports parse success or failure before binding, including a reparse for a memory retry. |
| physical.build | engine/session.cc#PreparePhysical | physical.build | covered | Reports success or failure with root and status code. The partial profile can identify the rejected operator through build_failure. |
| physical.guard_candidate | exec/physical_planner.cc#BuildPhysicalPlan | physical.guard_candidate physical.guard_refusal physical.build_failure | covered | Reports the first admitted guard, earlier refusals and which guarded construction was attempted. |
| physical.guard_refusal | engine/operator_trace.h#Choice | physical.guard | covered | Reports the last planning refusal first, followed by earlier refusals buffered in order by the guard. |
| physical.reverse | exec/physical_planner.cc#PreparePhysicalJoins | physical.build_right physical.keep_build | covered | Reports retained or reversed builds and the streaming, key and early stop checks, including guarded construction. |
| physical.grouped_probe | exec/physical_planner.cc#PreparePhysicalJoins | physical.filter_grouped_probe | covered | Reports whether the grouped probe filter moved and the failed condition when movement was blocked. |
| physical.sharing | exec/physical_planner.cc#BuildUnconditionalPlan | physical.materialize | covered | Reports eligible groups skipped by the global switch, producer and reader counts, guarded materialization and rediscovery after a partition split is declined. |
| physical.shared_window | exec/physical_planner.cc#SharedWindowInput | physical.shared_window | covered | Reports whether the window readers share one materialized input, with width and boundary failures. |
| physical.rank_neighbors | exec/physical_planner.cc#RewriteRankNeighbors | physical.rank_neighbors | covered | Explains adjacency, rank, reader and output checks when replacing a self join with a neighbor scan. |
| physical.operator | engine/operator_trace.h#Choice | physical.operator | covered | Links an original or rebuilt operator to its parent and available logical owner. The individual rules below explain alternatives. |
| physical.shared_reader | engine/operator_trace.h#Visit | physical.shared_reader | covered | Each shared reader references its producer and the trace visits the producer only once per traversal. |
| physical.pipeline | engine/operator_trace.h#Choice | physical.pipeline | covered | Counts parts kept and skipped. Match part_predicate to the operator for the failing predicate and statistics check. |
| physical.pipeline_boundary | exec/physical_planner.cc#PipelineScan | physical.pipeline_boundary | covered | Identifies the scan or the operator, build row emission or grouped partition that stops a probe pipeline. |
| physical.build_order | exec/physical_planner.cc#PipelineBuildsOf | physical.build_order | covered | Distinguishes reused, hoisted and dependent builds in the probe pipeline. |
| physical.join_build | engine/operator_trace.h#Choice | physical.join_build | covered | Reports executable side and key and residual counts. See build_payload, build_input and join_layout for payload and lookup choices. |
| physical.build_payload | exec/physical_planner.cc#MakeJoinBuild | physical.build_payload physical.build_input | covered | Reports key and payload demand, residual fields, discarded columns, null matching and the source of the build input. |
| physical.fusion | exec/physical_planner.cc#FuseSemiAnti | physical.fusion physical.candidate_chain runtime.shared_retention | covered | Reports existence predicates, key and probe equivalence and why a candidate was rejected. |
| physical.candidate_sharing | engine/operator_trace.h#Choice | physical.share_candidates | covered | Compares saved inserts with extra work. See candidate_chain for the rejected phase or unavailable estimate. |
| physical.quantity_filter | exec/physical_planner.cc#BuildQuantityFilteredInput | physical.quantity_filter physical.quantity_group | covered | Reports candidate joins, proof of grouped quantities, payload checks and the decision to keep or move filtering. |
| physical.full_counts | exec/physical_planner.cc#FindFullJoinCounts | physical.full_counts physical.full_count_groups | covered | Reports key presence, matching and group checks for counting FULL join rows directly. |
| physical.scan_filters | engine/operator_trace.h#Choice | physical.scan_filters | covered | Reports predicate and candidate counts. See scan_predicate, scan_candidate and filter_placement for residuals and filtering stages. |
| physical.filter_only | exec/physical_planner.cc#FilterOnlyFields | physical.filter_only physical.scan_predicate physical.scan_candidate physical.filter_placement physical.compute_layout physical.group_filter | covered | Links scan field demand to filter-only reads, candidate pruning, residual evaluation, key filtering and parallel computation. |
| physical.aggregate | exec/physical_planner.cc#OnlyDistinctColumn | physical.distinct_argument physical.aggregate_path | covered | Explains the common distinct argument test and the choice among scalar, grouped and part aggregation. |
| physical.group_layout | engine/operator_trace.h#Choice | physical.group_layout | covered | Names the layout, dictionary count and partition limit. See group_strategy and grouping_bound for thresholds and refusals. |
| physical.dictionary_keys | exec/physical_planner.cc#FindDictionaryGroupKeys | physical.dictionary_key physical.dictionary_group physical.grouped_lookup physical.group_strategy physical.grouping_bound | covered | Explains label and tuple encoding, lookup and pipeline constraints, table sizes and local grouping choices. |
| physical.conditional_sums | exec/physical_planner.cc#PreaggregateConditionalSums | physical.conditional_sums physical.subtotal_limit physical.subtotal_domains | covered | Reports whether conditional subtotals can move below a producer and which domain, row or expression gate refused them. |
| physical.routed_sums | exec/physical_planner.cc#FindRoutedSums | physical.routed_sums | covered | Reports whether calls share an argument and allow routing updates to disjoint buckets. |
| physical.grouping_sets | exec/grouping_sets_shape.cc#PlanGroupingSets | physical.decimal_input physical.merge_exact physical.grouping_source physical.grouping_rollup | covered | Reports decimal precision, row bounds, exact merging, rollup nesting and derivation from roots or input rows. |
| physical.set_dictionary | exec/physical_planner.cc#SharedSetLookupKeys | physical.set_dictionary physical.set_layout | covered | Reports compatibility of lookup tuples, cache and multiplicity restrictions and fallback to original columns. |
| physical.top_n | exec/physical_planner.cc#Builder | physical.top_n physical.partition_limit physical.late_gate | covered | Reports sort and limit fusion, local caps, partition offers and narrow scan gates. |
| physical.late_columns | engine/operator_trace.h#Choice | physical.late_materialization | covered | Reports narrow or wide scans and why. See late_gate for the row cap, part share and threshold comparisons. |

## Execution, adaptive choices and retries

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| run.mode | engine/memory_fallback.h#RunWithMemoryFallback | execution.mode execution.run | covered | Identifies the logical root and speculative or conservative mode for each run. Distinguishes completion, memory failure, join rejection and other errors. |
| run.retry | exec/profiled_operator.cc#ProfiledOperator | runtime.operator_failure | covered | Reports the failing operator, operation and status. Match execution.speculation in that run to the optional allocations that enabled execution.retry. Concurrent failures do not establish which allocation caused memory pressure. |
| run.replan | engine/memory_fallback.h#RunWithMemoryFallback | execution.replan execution.retry | covered | Identifies retries that disable speculation, drop lookup prefix precomputation, use the saved plan or run a replacement. Distinguishes ineligible, failed and successful replacements. See execution.replan_policy for the failed prerequisite. |
| run.replan_policy | engine/session.cc#RunStatement | execution.replan_policy execution.replan_tree execution.speculation | covered | Explains the budget, policy and deferred order tests, selection of an original or rewritten replacement and speculative features used by the run. |
| run.drain | engine/session.cc#ExecutePhysical | runtime.drain | covered | Reports elapsed nanoseconds and outcome for each drain, including abandoned runs. |
| run.part_retry | engine/session.cc#ExecutePhysical | runtime.part_retry | covered | Counts retries for a run. See retry_task for the operator, task, discarded submissions and scheduling window. |
| run.rows | engine/operator_trace.h#Observed | runtime.cardinality | covered | Reports output rows, whole join estimates, failures, exhausted instances and whether the operator finished its input on a successful run. |
| run.verification | engine/operator_trace.h#Observed | runtime.guard | covered | Reports the final verification. The guard records earlier failed attempts before an independent retry. |
| run.local_retry | engine/operator_trace.h#Visit | runtime.local_retry | covered | Links an operator to its replacement and identifies the triggering fallback. |
| run.adaptive | engine/operator_trace.h#Observed | runtime.adaptive | covered | Reports counters for the chosen strategy. See the operator-specific events below for alternatives, gates and measurements. |
| run.guard_retry | exec/deferred_dimension_join.cc#TryCandidate | physical.guard runtime.guard runtime.guard_retry | covered | Preserves previous refusals and explains retries with independent groups or the original input after verification fails. |
| run.shared_retention | exec/shared_builds.cc#SharedBuildsOperator | runtime.shared_retention | covered | Reports retained producers, window budget refusals, producer errors, empty combined joins and fallback to unshared computation. |
| run.encoded_lookup | exec/group_key_dictionary.h#OpenFallback | runtime.encoded_lookup | covered | Distinguishes disabled speculation from opening or reading an encoded cache that exhausted memory. |
| run.decode_retry | exec/group_key_dictionary.h#DecodeGroupTuple | runtime.decode_retry | covered | Reports encoding and decoding allocation failures and when returning a batch has ruled out replay. |
| run.task_window | exec/part_scheduler.h#PartScheduler | runtime.task_window runtime.retry_task | covered | Reports consumer caps, pressure, recovery and the discarded submissions and task ordinal for an isolated retry. |
| run.merge_backlog | exec/partition_lanes.cc#PartitionLanes | runtime.merge_backlog | covered | Reports inline or queued merges, pending parts, pressure limits and whether the caller waited. |
| run.compute_window | exec/parallel_compute.cc#ParallelComputeOperator | runtime.compute_window | covered | Records pressure and recovery changes or an isolated batch replay with discarded work and the previous window. |
| run.build_guard | exec/hash_join.cc#CheckBuildRows | runtime.build_guard | covered | Compares the intermediate build size with the permitted row bound. |
| run.empty_join | exec/hash_join.cc#PrepareBuilds | runtime.empty_join | covered | Reports the empty build that stops later work and identifies the affected join. |
| run.join_layout | exec/join_table.cc#JoinTable | runtime.join_layout | covered | Reports the direct directory decision, parallel array initialization and key range width. Zero width keeps the hash partitions. |
| run.composite_filter | exec/join_table.cc#UseCompositeFilter | runtime.composite_filter | covered | Reports whether a speculative composite filter was built and how the rejection sample controlled its use. |
| run.component_bitmap | exec/hash_join.cc#PrepareComponentFilter | runtime.composite_filter | covered | Reports the build size and retry gates, attempts on each eligible component and bytes retained for a sparse bitmap. |
| run.key_filter_build | exec/hash_join.cc#BuildTable | runtime.key_filter_build | covered | Records direct_range when a UNION ALL probe obtains index bounds and no_consumer when the serial join publishes nothing. Otherwise distinguishes Bloom, bitmap and range-only publication and reports the build cardinality, exact key limit, direct index eligibility, NULL equality and maximum build size for a row filter. A negative maximum means no size cutoff was supplied. Under a memory limit, execution.speculation records unused_key_filter only if an omitted Bloom filter would have allocated memory. It records range_only_filter for range-only publication and union_range_filter when a branch selects dense decoding. On memory failure disable_union_range_filter retries with plain decoding before restore_unused_key_filter restores omitted filters and before any bitmap or conservative retry. |
| run.key_filter | exec/physical_planner.cc#KeyScanOf | runtime.key_scan runtime.group_filter | covered | Reports the selected key, priority and error barriers, exact or range filtering and skipped parts. For a direct UNION ALL probe, union_probe=1 identifies a branch scan and column gives the remapped key position. Each eligible part reports skip_part, dense_range, unpublished or no_row_filter. A memory retry that disables dense filtering reports memory_retry. |
| run.scan_sample | exec/table_scan.cc#KeySample | runtime.scan_sample | covered | Compares sampled key rejections against the threshold for applying the filter. |
| run.filter_order | exec/scan_filter.cc#Order | runtime.filter_order | covered | Records the rank and estimated rejection per evaluation cost for each pushed filter. |
| run.ready_probes | exec/hash_join.cc#StartReadyProbes | runtime.ready_probes | covered | Reports row thresholds, input readiness, thread and budget gates for probing ahead. |
| run.grouped_lookup | exec/hash_join.cc#ChooseGroupedLookup | runtime.grouped_lookup runtime.quantity_filter | covered | Explains ordinary, grouped or single pass lookup and optional early quantity probes. |
| run.key_table | exec/key_table.cc#MakeKeyTable | runtime.key_table | covered | Reports packed string or Arrow grouping and promotion when a key no longer packs. |
| run.group_tasks | exec/part_operators.cc#CanGroupMultipleParts | runtime.group_tasks | covered | Reports task size, sample reduction and capacity or memory failures that restore per-part grouping. |
| run.group_promotion | exec/group_table_dispatch.cc#CardinalityLocalGroups | runtime.group_promotion | covered | Reports the local cardinality threshold and whether promotion to partitions can transfer the states. |
| run.raw_groups | exec/part_operators.cc#MayRouteRows | runtime.raw_groups | covered | Reports the safety and observed reduction gates for routing raw parts to merge lanes. |
| run.work_split | exec/work_splits.cc#PlanWorkSplits | runtime.work_split | covered | Compares the largest range with its predicted size after splitting and reports active tasks, pressure and available workers. |
| run.rollup_split | exec/part_operators.cc#SplitFirstSubtotal | runtime.rollup_split | covered | Records how many first-subtotal buckets pass the reduction probe and whether memory limits require the original schedule. |
| run.distinct_skew | exec/part_operators.cc#PartTwoLevelAggregateOperator | runtime.distinct_skew | covered | Reports sample size and heavy key classification for distributing distinct work. |
| run.set_strategy | exec/set_operation.cc#SetOperationOperator | runtime.set_strategy | covered | Reports tuple bitmaps, parallel membership, distinct accumulation or counted sets and their prerequisites. |
| run.distinct_lanes | exec/union_distinct.cc#DistinctSet | runtime.distinct_lanes | covered | Reports the serial distinct prefix and the switch to partitioned indexes, including the group threshold and executor restrictions. |
| run.local_distinct | exec/part_operators.cc#DeduplicatePart | runtime.local_distinct | covered | Reports local deduplication eligibility, estimated savings and failed attempts. |
| run.window_order | exec/window.cc#OrderRows | runtime.window_order runtime.window_reuse runtime.rank_split runtime.rank_merge | covered | Reports existing order, local sorting, rank bucket splitting, merge scratch refusal and reuse across window calls. |
| run.top_n_pruning | exec/part_pruning.cc#PartMayBeat | runtime.top_n_pruning | covered | Reports direction, null ordering, tie handling and the bound comparison without exposing key values. |

## Storage and scan decisions

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| io.override | engine/session.cc#TableOptions | storage.override | covered | Reports every matched field and target type, missing fields and absent defaults. Distinguishes registration matches from path reopen requests and failures. |
| io.projection | io/parquet_table.cc#OpenFile | storage.projection | covered | OpenFile and DoScanPartFiltered map output slots to fields and leaf columns, with conversion and type information, predicate-only columns and row-count-only scans. |
| io.range_stats | io/parquet_table.cc#part_stats | storage.range_stats | covered | Explains usable bounds and all-null parts, missing statistics, unsafe decimal storage and invalid or unreadable bounds without exposing extrema. |
| io.distinct_stats | io/parquet_table.cc#part_distinct_count | storage.distinct_stats | covered | Distinguishes available hints from missing, invalid or unusable metadata without emitting distinct values. |
| io.part_pruning | exec/part_pruning.cc#PartMayMatch | physical.part_predicate | covered | Identifies the part, predicate and field, missing statistics or the first condition that rules out the part without exposing extrema. |
| io.filtered_reader | io/parquet_table.cc#supports_scan_filter | storage.filtered_reader | covered | Identifies supported projections or the first incompatible field, leaf, nesting, type or physical encoding. |
| io.dictionary | io/filtered_scan.cc#EveryDataPageIsDictionary | storage.dictionary | covered | Distinguishes an Arrow-exposed dictionary, a metadata proof, plain fallback and inapplicable fixed-width columns. |
| io.read_strategy | io/filtered_scan.cc#ReadBatch | storage.read_strategy | covered | Explains predicate-first batches, skipped payloads, position emission and mapped output. |
| io.validation | io/parquet_table.cc#OpenSegmentFile | storage.validation | covered | Reports initial, independent and final footer checks, version reuse, revalidation after changes, unused files and failures. |
