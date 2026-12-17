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
| bind | 9 | 13 | 25 |
| unnest | 4 | 9 | 10 |
| rewrite | 4 | 14 | 9 |
| place | 2 | 8 | 3 |
| share | 0 | 0 | 27 |
| order | 4 | 0 | 6 |
| cost | 0 | 0 | 15 |
| search | 9 | 9 | 17 |
| physical | 2 | 13 | 16 |
| run | 2 | 7 | 26 |
| io | 0 | 0 | 9 |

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
| 9 | exchange_aggregates | place.price place.exchange share.protect |
| 10 | rewrite_arithmetic | rewrite.arithmetic |
| 11 | prune | rewrite.scan rewrite.compute rewrite.anti |
| 12 | push_group_filters | rewrite.group_filter rewrite.key_transfer share.protect |
| 13 | prune | rewrite.scan rewrite.demand |
| 14 | check_dependencies | - |
| 15 | search_join_regions | search.entry search.region_result search.barrier share.protect |
| 16 | prune | rewrite.scan rewrite.demand |
| 17 | check_search | search.region_result place.defer bind.fallback |
| 18 | exchange_aggregates | place.price place.exchange share.protect |
| 19 | prune | rewrite.scan rewrite.demand |
| 20 | rewrite_union_aggregates | place.union place.split place.pre_sum |
| 21 | prefer_grouped_build | rewrite.group_build |
| 22 | exchange_aggregates | place.lookup place.exchange |
| 23 | aggregate_window | rewrite.window |
| 24 | remove_self_membership | rewrite.membership |
| 25 | reassociate_null_rejected_left | rewrite.guarded rewrite.output |
| 26 | reassociate_anti | rewrite.preserved |
| 27 | scalar_on_build | rewrite.scalar rewrite.output |
| 28 | prune | rewrite.fallback rewrite.scan rewrite.demand |
| 29 | resolve_positions | - |

## Statement and query block binding

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| bind.support | plan/binder.cc#BindAndOptimize | binding.check_supported | partial | The statement summary reports support or refusal. It omits the failing clause and the capability check that stopped binding. |
| bind.reachability | plan/relation_count.cc#ReachableBlocks | - | silent | The trace omits which CTE bodies are reachable, which go unused and when expansion would exceed the relation limit. |
| bind.policy | plan/binder.cc#BindAndOptimize | binding.order_policy | covered | Distinguishes greedy, DPccp, post-unnesting search and direct binding behind a row limit. |
| bind.discarded_order | plan/binder.cc#MayDiscardOrder | - | silent | No reason identifies a subquery or a UNION ALL arm whose removal could invalidate the initial order under a row limit. |
| bind.fallback | plan/binder.cc#BindAndOptimize | binding.rebind_dpccp | partial | Records a full rebind and the number of discarded changes. Without detailed diagnostics the reason can be the generic unproved_order. |
| bind.block | plan/binder.cc#BindBlock | binding.bind_block | covered | Identifies the enclosing block, projection or aggregate shape, set operations and output node on success. Distinguishes unsupported forms from other binding failures. |
| bind.implicit_global | plan/binder.cc#BindBlockContents | binding.rebind_block | covered | Reports when the binder repeats a block as an implicit global aggregate. |
| bind.group_keys | plan/binder.cc#BindGroupBy | - | silent | No event explains whether a key uses a column, alias, select position or computed expression, or which keys grouping sets repeat or pad. |
| bind.aggregate_owner | plan/binder.cc#OuterAggregateOwner | - | silent | The trace omits which enclosing block owns an aggregate and whether its use permits forwarding. |
| bind.aggregate_filter | plan/binder.cc#FilteredArgument | - | silent | No event identifies a filtered aggregate converted to a masked argument or operands that must still evaluate eagerly. |
| bind.sum_rewrite | plan/binder.cc#RewritableSum | - | silent | No event shows when SUM of an integer plus a constant becomes SUM plus a scaled COUNT, or why grouping, correlation, DISTINCT or FILTER prevents it. |
| bind.filtered_count | plan/binder.cc#UseExistenceJoinForBindingConstantCount | - | silent | The trace omits conversion of a single filtered COUNT to a semi or anti join when EXISTS reads only farther enclosing bindings. |
| bind.window | plan/binder.cc#BindWindow | - | silent | No event explains reuse of identical windows, omission of constant sort keys or folding a filtered window count to zero while preserving error checks. |
| bind.order | plan/binder.cc#BindOrderBy | - | silent | No event explains reuse of a select expression, an extra sort expression or omission of a sort over a single aggregate row. |
| bind.set_operation | plan/binder.cc#SetOperationBinder | - | silent | The trace omits where UNION ALL stays separate from other set operators and which leaves require exact widening to a common type. |

## Literals, arithmetic and predicate simplification

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| bind.date_cast | plan/binder.cc#FoldDateCasts | binding.fold_date_cast | covered | Reports conversion of a string cast to a date literal before the statement support check. |
| bind.number | plan/literal.cc#ClassifyNumber | - | silent | No event identifies exact, approximate or oversized numeric literals and the resulting precision choice. |
| bind.common_type | plan/type_fold.cc#CommonValueType | - | silent | The trace omits type promotion across numeric, temporal and NULL operands, including reductions in decimal scale. |
| bind.integer_range | plan/literal.cc#FoldIntegerComparison | - | silent | No event shows rounding of fractional bounds or reduction of an impossible or unconditional comparison to FALSE or IS NOT NULL. |
| bind.constant_operand | plan/binder.cc#BindConditionOf | binding.fold_constant | partial | Reports constant expressions folded in comparisons and IN lists. It omits failures and exceptions for padded grouping keys. |
| bind.constant_cast | plan/binder.cc#BindCast | binding.fold_cast | partial | Distinguishes constant conversion, invalid constants, preserved arithmetic and runtime evaluation. It omits why a cast cannot run at all. |
| bind.move_constants | plan/binder.cc#BindConditionOf | binding.move_constants | partial | Shows simplification, FALSE, a non-null test or failure to move exactly. It omits which arithmetic or cast guard stopped the move. |
| bind.constant_order | plan/arithmetic_rewrite.cc#OrderConstants | - | silent | The trace omits reordering of constants in integer addition and multiplication chains and the depth limit that can prevent it. |
| bind.arithmetic_fold | plan/arithmetic_rewrite.cc#FoldConstant | - | silent | No event separates successful integer folding from an expression left for execution because evaluation failed. |
| bind.identity | plan/arithmetic_rewrite.cc#Simplify | - | silent | No event distinguishes removal of a neutral operand, insertion of a widening cast or multiplication by zero that preserves NULL and evaluates the other operand. |
| bind.factor_or | plan/binder.cc#BindElement | binding.factor_or | partial | Reports the conjunct count when factoring creates expressions. It omits branches bound only to preserve errors and can label a derived IN list as a shared conjunct. |
| bind.implied_list | plan/or_factoring.cc#DeriveImpliedInLists | - | silent | No event explains which expression every OR arm constrains, or whether a missing bound, mixed literal kinds or an existing predicate blocks an implied IN list. |
| bind.domain_bound | plan/predicate_domain.cc#PredicateTupleBound | - | silent | The trace omits how restrictions on individual keys and entire OR arms bound the number of tuples, including exhaustion of the analysis budget. |

## Predicate placement, input estimates and initial joins

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| bind.outer_blocks | plan/binder.cc#BuildBlocks | - | silent | The trace omits where a LEFT or FULL join divides the FROM list into separately ordered inputs. |
| bind.outer_condition | plan/binder.cc#BindUnitConjunct | binding.route_outer_on | covered | Reports whether an outer join condition goes to the right input, becomes a key or remains a residual and which inputs the residual reads. |
| bind.local_condition | plan/binder.cc#BindOnOneRelation | binding.route_predicate | covered | Distinguishes a scan predicate from a compound condition, a computed filter or a filter above an input that can contain padded rows. |
| bind.join_condition | plan/binder.cc#BindAcrossRelations | binding.route_predicate | partial | Reports key creation, merging of equivalent keys and residual placement. The residual event omits the failed key test. |
| bind.key_type | plan/key_type.cc#KeyType | - | silent | No event explains selection of an exact common key type or refusal due to floating point, Boolean or excessive decimal precision. |
| bind.equivalent_keys | plan/binder.cc#BindWhere | binding.infer_join_edges | partial | Reports counts of written and inferred edges. It omits the equivalence classes and the endpoints of each inferred edge. |
| bind.key_domain | plan/binder.cc#KeyDomainOf | statistics.key_domain | partial | Reports the domain estimate from a footer range, a distinct count hint or unknown statistics. Expressions that cannot map to a table column have no reason. |
| bind.predicate_rows | plan/binder.cc#FilteredRelationRows | statistics.predicate_rows | partial | Shows rows before and after a scan predicate, range precision and domain size. Constant FALSE and predicates without local column statistics bypass this event. |
| bind.input_rows | plan/binder.cc#OrderBlock | statistics.input_rows | covered | Reports each local input estimate and distinguishes table rows, filtered rows, derived inputs, outer joins and unknown counts. |
| bind.disconnected | plan/binder.cc#OrderBlock | binding.disconnected_inputs | partial | Reports how many inputs enter the core and how many join separately as single rows. It omits the proof for each separated input. |
| bind.residual_cost | plan/binder.cc#OrderConnectedBlock | - | silent | No event shows whether the initial DPccp search received comparison and column width costs or why the block was ineligible. |
| bind.overlap | plan/binder.cc#RefineBuildSides | statistics.key_overlap binding.refine_build | partial | Reports a bounded overlap estimate, deferral or failure, then the refined build choice and row estimates. Earlier shape and selectivity checks have no reasons. |
| bind.outer_build | plan/binder.cc#UnitNode | binding.outer_build | covered | Shows the chosen build side, both input estimates and whether the preserved side ratio or a fixed choice governs it. |
| bind.join_step | plan/binder.cc#CoreTree | binding.join_step | covered | Records keyed joins and cross products, both child IDs, row estimates, build orientation and the resulting node. |
| bind.semi_pushdown | plan/binder.cc#PushSemiJoinsDown | binding.push_semi_join | partial | Reports movement to one input. It omits rejection for multiple inputs, missing estimates or an input larger than the joined result. |

## Subquery binding and unnesting

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| bind.subquery_shape | plan/binder.cc#BindSubqueryBlock | - | silent | No event identifies free variables that require a dependent join, a one-row proof for a scalar, or conversion of independent EXISTS to COUNT over LIMIT 1. |
| bind.subquery_kind | plan/binder.cc#JoinSubquery | - | silent | The trace omits selection of semi, anti and null-aware joins, including when a grouped membership test must keep a mark and filter. |
| bind.subquery_reuse | plan/binder.cc#SubqueryValue | - | silent | The trace omits reuse of a previous scalar value and rechecks needed when visible input bindings change. |
| bind.subquery_build | plan/binder.cc#SubqueryJoinNode | - | silent | No event reports the row estimates and build side used for a direct subquery join. |
| unnest.walk | plan/unnesting.cc#WalkNode | unnest.dependent_join | covered | Links the original dependent join to its rewritten result, or reports an unsupported shape or invariant failure after walking the replacement. |
| unnest.skip | plan/unnesting.cc#Unnest | unnest.dependent_join | covered | Reports a skipped pass when the tree contains no dependent join. |
| unnest.strategy | plan/unnesting.cc#UnnestWithoutMixedGrouping | unnest.unnest_strategy | covered | Distinguishes membership, single-match scalar, lifted EXISTS, an independent filtered aggregate and scalar aggregation. |
| unnest.descent | plan/unnesting.cc#Descend | - | silent | The trace omits which maps and sorts the chosen mode discards or carries, and the operator that stops descent to the correlated filter. |
| unnest.refusal | plan/unnesting.cc#Refuse | unnest.unnest_refusal | partial | Reports the rejected candidate, join kind and depth, including unsafe inputs, unsupported keys and order-sensitive evaluation. Generic shape refusals omit the failed condition. |
| unnest.exists | plan/unnesting.cc#ExistsJoin | - | silent | No event distinguishes an empty existence test, removal of a redundant LIMIT, a direct join or evaluation per binding after grouping or OFFSET. |
| unnest.lift | plan/unnesting.cc#LiftJoin | - | silent | The trace omits which correlated conjuncts become keys, stay as residuals or remain on the inner input, and how the lifted join chooses its build side. |
| unnest.joined_bindings | plan/unnesting.cc#LiftJoinedBindings | - | silent | No event explains when both join inputs carry the same bindings or when existence alone lets one input filter the other. |
| unnest.membership_key | plan/unnesting.cc#MembershipUsesHashKey | - | silent | No event explains when a semi join hashes the membership key or keeps a residual to preserve evaluation of a deferred item or unsafe condition. |
| unnest.mark | plan/unnesting.cc#LiftJoin | - | silent | The trace omits the choice between a direct mark, grouped row and NULL counts, or separate candidate tests based on nullability and expected reduction. |
| unnest.membership | plan/unnesting.cc#WalkDependent | unnest.membership | partial | Reports conversion to independent NOT IN or nested lookups. It omits rejections for low probe counts, a limiting ancestor, costly key domains or unsafe copying. |
| unnest.scalar | plan/unnesting.cc#SingleJoin | - | silent | The trace omits the choice between a lifted scalar, ranking per binding and an aggregate join, including whether every binding must be consumed. |
| unnest.scalar_keys | plan/unnesting.cc#ValueJoin | unnest.rollback | partial | Reports a retry with normalized scalar keys. It omits which outer columns lacked inner representatives and how computed equalities supplied them. |
| unnest.join_back | plan/unnesting.cc#ValueJoin | unnest.join_back | covered | Reports INNER or LEFT, treatment of empty values, an empty outer input, dependence on the outer row and the need for enabled keys. |
| unnest.empty_proof | plan/unnesting.cc#ProveJoinBack | - | silent | The trace omits the strict expression or rejecting predicate that proves empty values cannot survive, or the ancestor that blocks the proof. |
| unnest.key_restriction | plan/unnesting.cc#RestrictToTheOuterKeys | - | silent | No event shows whether restricting aggregation to outer keys pays for a second build, including the fourfold row estimate test and guards on copying the input. |
| unnest.domain | plan/unnesting.cc#CorrelatedDomainJoin | unnest.unnest_strategy unnest.unnest_refusal | partial | Reports a binding, grouping, slice or window domain and refusals for unsupported keys or unsafe replay. It omits the chosen binding source and reductions to a single existence witness. |
| unnest.domain_operations | plan/unnesting.cc#DomainBindings | - | silent | No event identifies where binding columns enter each set arm or join, or when an independent input avoids duplication across bindings. |
| unnest.window | plan/unnesting.cc#CorrelatedDomainJoin | unnest.rollback | partial | Reports abandonment of a scalar window reduction. It omits successful reduction to an aggregate and elimination of unused windows in EXISTS. |
| unnest.grouping | plan/unnesting.cc#UnnestOrdinary | unnest.rollback | partial | Reports rollback to a binding domain after ordinary unnesting fails for mixed grouping sets. It omits why a block starts directly with a domain. |
| unnest.retry | plan/unnesting.cc#UnnestJoin | unnest.unnest_strategy unnest.rollback | partial | Reports empty marked EXISTS and retries after ordinary refusal or unresolved correlation. It omits why one failed alternative takes precedence over another. |
| unnest.proof | plan/unnesting.cc#UnnestJoin | unnest.unnest_proof | partial | Confirms closure of the right input and preservation of output columns. Failures do not distinguish a remaining free variable from a lost output. |
| unnest.nested_retry | plan/unnesting.cc#WalkDependent | unnest.rollback unnest.unnest_refusal | partial | Reports finishing a pending probe, retrying with exact bindings, and rejection of unsafe siblings, scalar groups or set inputs. It omits when an empty probe suppresses the build. |

## Logical rewrites and pruning

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| rewrite.preserved | plan/optimizer.cc#ReassociatePreservedJoins | rewrite.reassociate_left rewrite.reassociate_anti | partial | Compares probe counts and reports missing estimates. Preserved key, input safety and orientation checks can return earlier. |
| rewrite.padding | plan/optimizer.cc#SimplifyFilteredLeftJoins | rewrite.left_to_inner | partial | Reports NULL rejection or a refusal. The trace omits the predicate that proves rejection and the effect on the new build side. |
| rewrite.push_union | plan/union_branches.cc#Movable | - | silent | Compatibility of predicates and projected keys determines whether any arm can receive a filter. |
| rewrite.arm | plan/union_branches.cc#IntoBranches | rewrite.union_branch | covered | Distinguishes a discarded arm, an unconditional arm and an arm retaining residual filters by input ordinal. |
| rewrite.empty_union | plan/union_branches.cc#IntoBranches | - | silent | When all arms are impossible, a false filter over the first arm preserves the output schema. The per-arm verdicts omit this choice. |
| rewrite.arm_proof | plan/union_branches.cc#TruthInBranch | - | silent | Constant propagation through projections and widening casts can prove a predicate. The proof source is absent. |
| rewrite.truth | plan/branch_truth.cc#TruthOver | - | silent | No trace distinguishes incompatible domains, NULLs, comparisons and membership tests when deriving branch truth. |
| rewrite.count | plan/optimizer.cc#CountStarToRowCount | rewrite.metadata_count | covered | A sole global count uses an exact row count or reports an indirect scan or unknown count. |
| rewrite.dependency | plan/optimizer.cc#DependentKeys | rewrite.dependent_keys | partial | Reports early stopping, a safe dependency or no proof. Omitted details include which expression failed the input or DOUBLE check. |
| rewrite.limit | plan/optimizer.cc#LimitBelowProject | rewrite.limit_below_project | partial | Reports crossing a projection or computation. The first operator stopping movement has no separate event. |
| rewrite.arithmetic | plan/optimizer.cc#RewriteArithmeticIn | rewrite.arithmetic | partial | Reports normalization or retention per expression. The event alone cannot distinguish multiple expressions at one node. |
| rewrite.scan | plan/optimizer.cc#Pruner | rewrite.scan_columns | covered | Reports required and incoming column counts on each scan visit, including unchanged demand. |
| rewrite.compute | plan/optimizer.cc#Pruner | - | silent | No decision identifies a discarded expression or removal of the final computation. |
| rewrite.demand | plan/optimizer.cc#Pruner | - | silent | The trace omits how keys, predicates, residuals and set or window barriers determine the columns needed below a node. |
| rewrite.anti | plan/optimizer.cc#Pruner | rewrite.anti_join | partial | Reports conversion to ANTI. Required columns or an insufficient unmatched-row proof can prevent conversion without an event. |
| rewrite.group_filter | plan/optimizer.cc#PushGroupFilters | rewrite.group_filter | partial | Gives predicate count and whether the filter moved. It omits per-predicate barriers and partially retained conditions. |
| rewrite.key_transfer | plan/optimizer.cc#PushGroupFilters | rewrite.propagate_key | partial | Gives the direction and result of an attempted transfer. No reason explains a transfer suppressed by join semantics. |
| rewrite.key_safety | plan/optimizer.cc#PushKeyFilter | - | silent | No local verdict identifies a projection, unsafe computation, protected aggregate or incompatible key that stops pushdown. |
| rewrite.domain | plan/optimizer.cc#ComputeSafety | - | silent | Range and error proofs gate movement past a checked computation. Their availability and outcomes lack events. |
| rewrite.determinism | plan/optimizer.cc#CanReorderJoinExpression | - | silent | No direct event reports whether a site permits reordering an expression that could fail or change on re-evaluation. |
| rewrite.group_build | plan/optimizer.cc#PreferGroupedBuild | rewrite.prefer_grouped_build | partial | Reports a range refusal, build ratio refusal or unique group keys. Width, pushed key and equality proofs can exit earlier. |
| rewrite.window | plan/optimizer.cc#RewriteAggregateWindow | rewrite.aggregate_window | partial | Gives the summary side or a generic failure. Source identity, row bounds, exact arguments and residual safety lack separate verdicts. |
| rewrite.membership | plan/optimizer.cc#RemoveRepeatedSelfJoinMembership | rewrite.remove_self_membership | partial | Gives the membership proof result. Earlier key, type and build shape mismatches are silent. |
| rewrite.guarded | plan/optimizer.cc#ReassociateNullRejectedLeftJoin | rewrite.reassociate_null_rejected_left | partial | Reports reduction, guard limit and estimate failures. Missing padding and totality proofs can stop it earlier. |
| rewrite.scalar | plan/optimizer.cc#PlaceScalarEqualityOnBuild | rewrite.scalar_on_build | partial | Gives build extraction, probe key or scalar preservation outcomes. Scalar arity, comparison type and input safety failures are silent. |
| rewrite.output | plan/optimizer.cc#OptimizeBoundPlan | rewrite.preserve_output | partial | Output order mismatch discards a candidate at steps 2, 25 or 27. The discarded root has no snapshot link. |
| rewrite.fallback | plan/optimizer.cc#OptimizeBoundPlan | rewrite.memory_fallback | covered | Distinguishes a saved tree for a memory limit or guarded build from a missing retry slot or limit. |

## Aggregate placement and UNION alternatives

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| place.defer | plan/aggregate_placement.cc#NeedsOriginalPlacement | placement.defer_partial | partial | Reports checked arguments that may expose errors. The event omits the affected call and the exact safety test. |
| place.walk | plan/aggregate_placement.cc#EachBelowAggregate | placement.partial_path | partial | Guarded joins, filters and projections have reasons. Other boundaries can end the walk without one. |
| place.legality | plan/aggregate_placement.cc#PlacementAt | placement.partial_legality | partial | Distinguishes illegal paths, keys, sides and argument forms. The specific failing argument or key is absent. |
| place.enumeration | plan/aggregate_placement.cc#AdmittedPlacements | placement.partial_legality | partial | Reports a refusal before costing placements. No separate event explains the resulting order of admitted candidates. |
| place.lookup | plan/aggregate_placement.cc#EstimateLookupSlice | - | silent | A filtered lookup can change the row estimates. The trace omits which statistics or safety condition made the estimate usable. |
| place.price | plan/aggregate_placement.cc#PlacementAt | placement.partial_cost | covered | Records input, join, depth, side, row and group estimates, thresholds, costs and the gate verdict before construction. |
| place.width | plan/aggregate_placement.cc#GroupingCostOf | - | silent | Group costs are visible as totals. The contribution of each key type is absent. |
| place.construct | plan/aggregate_placement.cc#Exchange | placement.exchange_aggregates | partial | Distinguishes AVG state, padding, demand, unsafe arguments and path failures. A refusal lacks the exact offending expression. |
| place.exchange | plan/aggregate_placement.cc#ExchangeAggregates | placement.exchange_aggregates | covered | Reports protected members and filtered lookup skips, and identifies the constructed result, chosen join and depth. |
| place.union | plan/union_aggregate.cc#RewriteUnionAggregates | placement.union_candidate | partial | Gives eligibility. Mergeability, key provenance, input shape, domain estimates and part sizes can all collapse to the same reason. |
| place.split | plan/union_aggregate.cc#WorthSplitting | placement.union_split | partial | Gives thread, group and budget gates and comparative costs. Per-arm lanes, largest-part skew and early termination of the cost sum are absent. |
| place.pre_sum | plan/union_aggregate.cc#PreSum | placement.union_pre_sum | partial | Gives per-arm domain or state failures and the reduction test. Conditional shapes and SUM arguments can fail silently. |
| place.states | plan/union_aggregate.cc#FitsStates | - | silent | No separate comparison of required state bytes with available memory accompanies a budget refusal. |

## Sharing and deferred work

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| share.equivalence | plan/shared_sub_plans.cc#NodeKey | - | silent | No event explains whether canonical origins, expressions and column mappings make two producers interchangeable. |
| share.windows | plan/shared_sub_plans.cc#ShareableWindow | - | silent | Eligibility of a window for sharing depends on its call, frame and input. Only later materialization is visible. |
| share.collect | plan/shared_sub_plans.cc#FindSharedSubPlans | - | silent | Streaming limits, overlapping candidates and already selected consumers affect traversal and selection without local reasons. |
| share.group | plan/shared_sub_plans.cc#GroupOf | - | silent | The choice of widest compatible member and mapping of consumers into one group have no direct events. |
| share.result | plan/shared_sub_plans.cc#WorthSharingResult | - | silent | The minimum input size depends on avoided executions. The threshold and the fixed result byte cap lack events. |
| share.bounds | plan/shared_sub_plans.cc#FitsSharedResult | - | silent | No reason distinguishes a direct fit from admission using filtered group bounds or a required unique join build. |
| share.compound | plan/shared_sub_plans.cc#WorthSharingCompound | - | silent | Multiplicity and row bounds can exclude a compound producer without a reason. |
| share.join | plan/shared_sub_plans.cc#FitsSharedJoin | - | silent | The shared join width and row budget checks do not expose their operands or outcome. |
| share.topn | plan/shared_sub_plans.cc#SharedTopNBuild | - | silent | No event explains when INNER and SEMI joins can share a selective build after its aggregate was chosen. |
| share.partition_order | plan/shared_sub_plans.cc#SharedPartitionTopN | - | silent | A positive limit, zero offset and supported projected sort keys enable boundary tie verification. The failed prerequisite is absent. |
| share.pruning | plan/shared_sub_plans.cc#PrunesScanParts | - | silent | A consumer that would skip input parts can affect sharing. The decision lacks an event. |
| share.partitions | plan/shared_sub_plans.cc#WorthSharingPartitions | - | silent | The trace omits the per-scan domain bounds used to test a widened producer against the result byte cap. |
| share.readers | plan/shared_sub_plans.cc#HasReaderParts | - | silent | No event distinguishes possible overlap within one part from the requirement that every lookup value has a possible part. |
| share.states | plan/shared_sub_plans.cc#CanSeparateStates | - | silent | The trace omits whether splitting aggregate states across reader partitions is safe. |
| share.exact | plan/shared_sub_plans.cc#CanCombineExactPartitions | - | silent | No event explains whether exact partitions can be combined without changing aggregate behavior. |
| share.rollup | plan/shared_sub_plans.cc#CanDiscoverBelowRollup | - | silent | No reason explains why discovery below a rollup is safe or blocked. |
| share.order | plan/shared_sub_plans.cc#FitsSharedOrderedOutput | - | silent | Bound and width checks for materializing ordered output lack a local verdict. |
| share.protect | plan/optimizer.cc#PreserveSharedAggregates | - | silent | A lost trial is visible. Which consumer disappeared and whether protection grew or the original tree was restored are silent. |
| share.key_union | plan/shared_sub_plans.cc#GroupKeyProducer | - | silent | No proof shows how bounded reader keys are combined into a restriction before grouping. |
| share.common_filter | plan/shared_sub_plans.cc#Producer | - | silent | Only integer comparisons shared by all eligible readers can filter the grouped output. Matching and rejection reasons are absent. |
| share.push | plan/optimizer.cc#PushGroupKey | - | silent | No event explains which consumer restrictions can also filter the shared producer. |
| share.fact | plan/optimizer.cc#FilterSharedFact | - | silent | No local event shows whether the fact to lookup ratio warrants a producer filter. |
| share.period | plan/optimizer.cc#JoinPeriodLookup | - | silent | No proof links reader periods, fixed keys and lookup compatibility to the routed producer. |
| share.deferred | plan/deferred_dimension_join.cc#FindDeferredDimensionJoin | - | silent | No local event explains a failed match before creation of a guarded dimension join candidate. |
| share.surrogate | plan/deferred_dimension_join.cc#Group | - | silent | The trace omits checks for a common dimension and a single group per surrogate after fixing the other keys. |
| share.dimension_join | plan/deferred_dimension_join.cc#Join | - | silent | Matching VARCHAR fields across branches and residuals using removed fields can determine surrogate substitution without a local event. |
| share.dimension | plan/deferred_dimension_join.cc#KeepsPartial | - | silent | Whether aggregate states survive deferring a dimension lookup has no direct decision record. |

## Initial join order

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| order.relation_limit | plan/relation_count.cc#Top | - | silent | Checks expanded reference counts against the relation limit and computes the widest reachable FROM list. Neither limiting block is identified. |
| order.infer_keys | plan/join_order.cc#InferJoinEdges | - | silent | Infers equalities between representatives and strengthens null matching when an ordinary equality rejects nulls. The proof chain is absent. |
| order.independent_keys | plan/join_graph.h#IndependentKeys | - | silent | Removes redundant equality keys separately for each null matching mode. Dropped keys are absent. |
| order.components | plan/join_order.cc#OrderJoins | - | silent | Renumbers disconnected components and combines them with the largest probe first. The original positions, component estimates and ties are absent. |
| order.strategy | plan/join_order.cc#Order | binding.initial_order | covered | Reports binary orientation, deferred search, DPccp, greedy ordering or fallback with input and edge counts, the vertex limit and build ratio. |
| order.greedy_start | plan/join_order.cc#Greedy | binding.greedy_probe | covered | Identifies the starting input and whether its row count is largest or unknown. |
| order.greedy_step | plan/join_order.cc#Greedy | binding.greedy_candidate | covered | Reports disconnected inputs and each comparison against the smallest output estimate so far, grouped by step. |
| order.dpccp_pairs | plan/join_order.cc#Solve | - | silent | Enumerates connected splits in a stable order. Excluded neighbors and the ordering that breaks ties are absent. |
| order.dpccp_memo | plan/join_order.cc#Consider | binding.dpccp_candidate | covered | Reports the split masks, candidate and incumbent costs, first insertions, improvements, ties and losses. |
| order.dpccp_orientation | plan/join_order.cc#Emit | - | silent | Normalizes operand order, moves an unknown input to the probe side and applies the build ratio. No link explains changes from the costed split. |

## Cardinality, cost and memory

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| cost.overlap_scan | plan/join_statistics.cc#ReserveOverlapScan | - | silent | Checks the part and statement row budgets before allowing or deferring an overlap scan. Remaining capacity and refusals are absent. |
| cost.domain | plan/join_statistics.cc#ColumnDomain | - | silent | Uses valid part bounds to cap an integer span by non-null rows or falls back to distinct counts. Missing hints and invalid ranges are absent. |
| cost.predicate | plan/join_statistics.cc#PredicateRows | - | silent | Estimates comparisons and IN lists from bounds and domains or applies predicate-specific defaults. The selected formula and discarded values are absent. |
| cost.filter | plan/join_statistics.cc#FilteredScanRows | - | silent | Uses the strongest filter or combines discrete restrictions on distinct domains. No record explains which estimates were treated as correlated. |
| cost.operator_rows | plan/join_statistics.cc#RowsOf | - | silent | Derives output counts from scans, stored join estimates, children or set operation bounds. The derivation and propagation of unknown counts are absent. |
| cost.group_rows | plan/join_statistics.cc#GroupedRows | - | silent | Caps products of group domains by input rows, accounts for nulls and avoids double counting aliases. Missing or inexact source bounds are absent. |
| cost.subset_rows | plan/join_cost.cc#SubsetRows | - | silent | Combines the strongest divisors per pair in fixed relation order and handles unknown inputs and empty domains. The contributing keys and intermediate counts are absent. |
| cost.join_rows | plan/join_cost.cc#JoinRowsOf | - | silent | Uses the strongest crossing divisor to estimate an executable join. The winning key and lower bound on nonempty estimates are absent. |
| cost.build_side | plan/join_cost.cc#ChooseBuildSide | - | silent | Switches to a left build only above the configured ratio. No local record distinguishes ties, unknown estimates or the threshold comparison. |
| cost.work | plan/join_cost.cc#StepCost | - | silent | Prices the build, live fields, output and gathering. Individual charges and the comparison discount are absent. |
| cost.build_memory | plan/join_memory.h#JoinBuildBytes | - | silent | Estimates stored rows, keyed or unkeyed overhead and match tracking. The breakdown and treatment of unknown rows are absent. |
| cost.peak_memory | plan/join_memory.h#CombineJoinMemory | - | silent | Combines the probe window, overlapping child builds and retained memory. The individual charges and the stage that sets the peak are absent. |
| cost.memory_dominance | plan/join_memory.h#DominatesJoinOrder | - | silent | Tests whether memory can be ignored or both peak and retained bytes must improve or tie. The active comparison is absent. |
| cost.preference | plan/join_memory.h#BetterJoinOrder | - | silent | Prefers a plan that fits, then strictly lower work, keeping the incumbent on ties. Individual comparisons are absent here. |

## Region traversal and join legality

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| search.entry | plan/post_unnesting_search.cc#TryRegion | dphyp.region | partial | Reports protected inputs, oversized regions, single inner joins and eligibility failures. The protected descendant or first failing input is missing. |
| search.region_result | plan/post_unnesting_search.cc#End | dphyp.region | covered | Reports the local choice or fallback, graph size, work, pairs and memo entries with original and best cost and peak estimates when available. |
| search.skipped_regions | plan/post_unnesting_search.cc#Inventory | dphyp.region | partial | Marks a region skipped due to an ancestor barrier or earlier fallback. The event lacks a link to the blocking node or region. |
| search.barrier | plan/post_unnesting_search.cc#Stop | dphyp.barrier | covered | Identifies the stopping node, barrier reason and whether a deferred order requires fallback. |
| search.traversal_safety | plan/post_unnesting_search.cc#TraversalBarrier | - | silent | Checks volatile or unsafe expressions, aggregate semantics, preserved builds and order-sensitive operators. The failing expression or aggregate is absent. |
| search.keep_parent | plan/post_unnesting_search.cc#CanKeepParent | - | silent | Allows a deferred child below a fixed keyed inner join only when both sides are safe. The individual safety checks are absent. |
| search.descent | plan/post_unnesting_search.cc#Visit | - | silent | Skips retries after fallback and subsets of completed regions. No separate event explains curtailed traversal or removal of a pure permutation below an aggregate. |
| search.join_shape | plan/join_region.cc#JoinRegionRejection | - | silent | Tests guarded and cross joins, null-aware key and build constraints, FULL equality requirements and scalar shape. The exact failed condition is absent. |
| search.extraction | plan/join_region.cc#Visit | - | silent | Follows direct aliases and eligible scalar copies while collecting vertices. No event names the projection boundary or input beyond the limit. |
| search.mark_dependencies | plan/join_region.cc#Join | - | silent | Rejects mark keys and anchors each residual mark consumer to its producer’s full matching input. The precise dependency is absent. |
| search.input_safety | plan/inner_join_inputs.cc#Input | - | silent | Accepts safe filters and deterministic computations while rejecting opaque inputs. No local record identifies the expression that blocks reordering. |
| search.input_domains | plan/inner_join_inputs.cc#SetDomains | - | silent | Propagates domains through supported sources and drops null-equal estimates without a non-null proof. The specific proof or discarded domain is absent. |
| search.scalar_proof | plan/inner_join_inputs.cc#Scalar | - | silent | Checks one-row sources, grouping key coverage and supported total aggregates. No event identifies the missing key or unsupported call. |
| search.rotations | plan/join_conflicts.cc#BlocksBothRotations | - | silent | Tests which joins may rotate past FULL, mark, null-aware or scalar operators. The operator pair and failed law are absent. |
| search.eligibility | plan/join_conflicts.cc#Eligibility | - | silent | Checks associativity including null rejection for LEFT joins, closes dependencies and removes implications satisfied by endpoints. Proofs and absorbed conflicts are absent. |
| search.one_row_anchors | plan/join_conflicts.cc#OneRowAnchors | - | silent | Finds alternative probe anchors through independent inner joins up to the first consumer or other join. Rejected anchors are absent. |
| search.orientation | plan/join_conflicts.cc#Applies | - | silent | Checks fixed right inputs, left anchors and outstanding implications. The particular constraint that rejects an orientation is absent. |

## DPhyp enumeration, memo and reconstruction

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| search.strategy | plan/dphyp_trace.h#TraceDPhypInputs | dphyp.enumerator | covered | Reports the chosen strategy with work, entry, vertex and memory limits, batch size and build ratio. |
| search.vertices | plan/dphyp_trace.h#TraceDPhypInputs | dphyp.vertex | covered | Maps each region mask to the input node and row estimate after renumbering, including unknown estimates. |
| search.missing_child | plan/dphyp_trace.h#TraceMissingChild | dphyp.split | partial | Reports the two masks of a split without a legal child plan. It does not identify which child is missing. |
| search.discovery | plan/dphyp.cc#Grow | - | silent | Uses minimal reachable far endpoints and charges subset expansion against the work budget. Redundant neighbors and the exact operation at exhaustion are absent. |
| search.work_memo | plan/dphyp.cc#Retain | dphyp.memo | covered | Reports oriented splits, candidate and incumbent costs, insertions, improvements, ties, higher costs and entry limit failures. |
| search.work_winner | plan/dphyp.cc#Solve | dphyp.winner | covered | Reports the final full-set split and winning work estimate. |
| search.inner_graph | plan/inner_join_search.cc#TraceEdges | dphyp.hyperedge | partial | Reports written and inferred keys, domains, null matching and residual endpoints. The derivation of each inferred equality is absent. |
| search.residuals | plan/inner_join_search.cc#Collect | - | silent | Rejects unsafe residuals and anchors constants or single-input predicates at the original split. The reason for each anchor is absent. |
| search.inner_strategy | plan/inner_join_search.cc#SearchInnerRegion | - | silent | Checks whether every order fits and whether constant rows allow a fixed build. The bounds and the unlimited search shortcut that skips reconstruction are absent. |
| search.inner_memo | plan/inner_join_search.cc#Retain | dphyp.memo dphyp.evict | covered | Reports insertions, dominance, evictions and capacity failures with candidate links, build choice, rows, work, peak and retained bytes. |
| search.inner_winner | plan/inner_join_search.cc#Solve | dphyp.winner | partial | Reports the chosen candidate, cost and peak. The comparison against each other complete plan is absent. |
| search.inner_build | plan/inner_join_search.cc#Build | dphyp.reconstruct | partial | Reports the executable split, build, rows and repricing. Reasons for omitting redundant keys or assigning residuals to this step are absent. |
| search.directed_graph | plan/directed_join_search.cc#TraceEdges | dphyp.hyperedge dphyp.conflict | covered | Reports operator endpoints, reads, fixed right inputs, key count, residual presence and outstanding trigger and required masks. |
| search.directed_proofs | plan/directed_join_search.cc#Prepare | - | silent | Suppresses domains across null padding and checks witness statistics, residual safety and connectivity. The specific missing proof is absent. |
| cost.witness_rows | plan/directed_join_search.cc#Survivors | - | silent | Derives SEMI and ANTI counts from witness coverage and accounts for null-aware rejection. The controlling key and null evidence are absent. |
| search.directed_split | plan/directed_join_search.cc#Combine | dphyp.split | partial | Reports consumed operators, missing inputs, illegal orientations and split or live witnesses. The exact failing implication or live consumer is absent. |
| search.directed_memo | plan/directed_join_search.cc#Retain | dphyp.memo dphyp.evict | covered | Links retained, rejected and evicted candidates to their children with operator use, visibility, orientation, streaming state, rows, work and memory. |
| search.directed_winner | plan/directed_join_search.cc#Solve | dphyp.winner | partial | Reports the winning candidate, work and peak. The fit and work comparisons against other complete candidates are absent. |
| search.directed_build | plan/directed_join_search.cc#Build | dphyp.reconstruct | partial | Reports operator, reversal, executable build, rows, cost and peak. The physical restriction or ratio threshold that forced the build side is absent. |

## Physical planning and operator selection

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| physical.parse | engine/session.cc#ParseAndBind | parse.statement | covered | Reports parse success or failure before binding, including a reparse for a memory retry. |
| physical.build | engine/session.cc#PreparePhysical | physical.build | partial | Reports whether physical construction succeeded. A failure gives no rejected operator or cause. |
| physical.guard_candidate | exec/physical_planner.cc#BuildPhysicalPlan | physical.guard_candidate | partial | Names the first eligible guard for deferred dimension lookup, grouped partitions or shared join input. Earlier refusals are missing. |
| physical.guard_refusal | engine/operator_trace.h#Choice | physical.guard | partial | Reports a recorded refusal such as unavailable boundary rows, unproved order or failed construction. Multiple refusals on one guard can overwrite one another. |
| physical.reverse | exec/physical_planner.cc#PreparePhysicalJoins | physical.build_right | partial | Links a reversed build to its old node and distinguishes keyless LEFT, early stop and absent probe pipeline. Retained sides and guarded rebuilds lack reasons. |
| physical.grouped_probe | exec/physical_planner.cc#PreparePhysicalJoins | physical.filter_grouped_probe | partial | Links the old and new filter roots on success. A blocked move gives no failed condition. |
| physical.sharing | exec/physical_planner.cc#BuildUnconditionalPlan | physical.materialize | partial | Reports a producer choice and consumer count on the ordinary path. Guarded builds and rediscovery after a declined split lack equivalent detail. |
| physical.shared_window | exec/physical_planner.cc#SharedWindowInput | - | silent | No reason identifies why a window could or could not reuse one materialized input across readers. |
| physical.rank_neighbors | exec/physical_planner.cc#RewriteRankNeighbors | - | silent | A rank neighbor scan can appear in the operator tree. The rank order proof and rejected join patterns are absent. |
| physical.operator | engine/operator_trace.h#Choice | physical.operator | partial | Identifies operator, parent, available logical owner, per-part execution and local rebuilds. It does not explain most operator alternatives. |
| physical.shared_reader | engine/operator_trace.h#Visit | physical.shared_reader | covered | Each shared reader references its producer and the trace visits the producer only once per traversal. |
| physical.pipeline | engine/operator_trace.h#Choice | physical.pipeline | partial | Reports kept and skipped parts on profiled consumers. It omits the predicate or statistics behind each exclusion. |
| physical.pipeline_boundary | exec/physical_planner.cc#PipelineScan | - | silent | No decision names the blocking operator, build row emission or materialized group partition that stops a probe pipeline. |
| physical.build_order | exec/physical_planner.cc#PipelineBuildsOf | - | silent | The trace omits why a build is hoisted, reused or prepared after a dependent probe build. |
| physical.join_build | engine/operator_trace.h#Choice | physical.join_build | partial | Reports actual build side and counts of keys and residuals. It omits the build payload and rejected layouts. |
| physical.build_payload | exec/physical_planner.cc#MakeJoinBuild | - | silent | No choice records which columns must survive, how NULL keys are treated or why a build gathers parts instead of draining an input. |
| physical.fusion | exec/physical_planner.cc#FuseSemiAnti | - | silent | The final operator can show a fused existence test. The key, predicate and probe equivalence checks are absent. |
| physical.candidate_sharing | engine/operator_trace.h#Choice | physical.share_candidates | partial | Compares saved inserts with extra work when both estimates exist. Failed chain recognition and missing input estimates leave no event. |
| physical.quantity_filter | exec/physical_planner.cc#BuildQuantityFilteredInput | - | silent | No event explains the proof for filtering grouped quantities before joins or why the original filter stays. |
| physical.full_counts | exec/physical_planner.cc#FindFullJoinCounts | - | silent | The operator name can reveal FULL join counting. The key presence proof and eligibility for counting groups directly are absent. |
| physical.scan_filters | engine/operator_trace.h#Choice | physical.scan_filters | partial | Reports pushed predicate and candidate key counts. It omits individual residuals and the distinction between part skipping and row filtering. |
| physical.filter_only | exec/physical_planner.cc#FilterOnlyFields | - | silent | No decision records how later column demand limits omission of fields read solely for filtering. |
| physical.aggregate | exec/physical_planner.cc#OnlyDistinctColumn | - | silent | No event explains when a single distinct argument becomes parallel grouping followed by counting. |
| physical.group_layout | engine/operator_trace.h#Choice | physical.group_layout | partial | Reports adaptive, partitioned or single local grouping, dictionary counts and partition top-N. Rejected layouts and thresholds are missing. |
| physical.dictionary_keys | exec/physical_planner.cc#FindDictionaryGroupKeys | - | silent | The proof for replacing one or several grouped labels with lookup IDs and its effect on sort order are absent. |
| physical.conditional_sums | exec/physical_planner.cc#PreaggregateConditionalSums | - | silent | No decision explains key domain and safety checks before reducing the input to a shared producer. |
| physical.routed_sums | exec/physical_planner.cc#FindRoutedSums | - | silent | No event explains when conditional sums can share an argument and route updates by predicate. |
| physical.grouping_sets | exec/grouping_sets_shape.cc#PlanGroupingSets | - | silent | The trace omits exact merge proofs, rollup nesting and decimal safety gates for deriving grouping sets. |
| physical.set_dictionary | exec/physical_planner.cc#SharedSetLookupKeys | - | silent | No reason identifies why set operands can share tuple IDs or must compare their original keys. |
| physical.top_n | exec/physical_planner.cc#Builder | - | silent | Operator names show the selected sort or top-N. Limit fusion, local caps and partition offers have no explicit decision. |
| physical.late_columns | engine/operator_trace.h#Choice | physical.late_materialization | partial | Distinguishes a narrow scan, no late columns, the row cap and the part share gate. The compared counts and thresholds are missing. |

## Execution, adaptive choices and retries

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| run.mode | engine/memory_fallback.h#RunWithMemoryFallback | execution.mode execution.run | covered | Identifies the logical root and speculative or conservative mode for each run. Distinguishes completion, memory failure, join rejection and other errors. |
| run.retry | engine/memory_fallback.h#RunWithMemoryFallback | execution.retry | partial | Distinguishes disabling speculation, switching to a saved tree and using a DPccp replan. The individual speculative allocation that triggered a retry is unknown. |
| run.replan | engine/memory_fallback.h#RunWithMemoryFallback | execution.replan execution.retry | partial | Reports ineligible, failed and successful replacements. An ineligible retry gives no individual gate. |
| run.replan_policy | engine/session.cc#RunStatement | - | silent | The budget, requested join policy and surviving deferred order tests are absent, as is the choice of the replacement's original or rewritten tree. |
| run.drain | engine/session.cc#ExecutePhysical | runtime.drain | covered | Reports elapsed nanoseconds and outcome for each drain, including abandoned runs. |
| run.part_retry | engine/session.cc#ExecutePhysical | runtime.part_retry | partial | Counts parts retried alone after memory failure. The affected operator, abandoned work and scheduling window are missing. |
| run.rows | engine/operator_trace.h#Observed | runtime.cardinality | partial | Associates emitted rows with operator IDs and available whole-join estimates. Early stop, replay and failure can leave partial counts without a completeness flag. |
| run.verification | engine/operator_trace.h#Observed | runtime.guard | partial | Reports final guard verification, order ties, retention limits and candidate errors. A later verification can replace the earlier refusal. |
| run.local_retry | engine/operator_trace.h#Visit | runtime.local_retry | partial | Links a replaced operator to a new subtree when the profile records a fallback. The link carries no specific trigger. |
| run.adaptive | engine/operator_trace.h#Observed | runtime.adaptive | partial | Exports selected counters for filtering, joins, grouping, shared results, set operations and ranking. Counts omit the competing strategies and their costs. |
| run.guard_retry | exec/deferred_dimension_join.cc#TryCandidate | - | silent | No distinct decision explains why an unverified combined plan retries independent groups before abandoning the deferred lookup. |
| run.shared_retention | exec/shared_builds.cc#SharedBuildsOperator | - | silent | No trigger explains why a producer could not be retained or why the fallback drops deferred windows, all sharing or the combined join. |
| run.encoded_lookup | exec/group_key_dictionary.h#OpenFallback | - | silent | No event identifies whether speculation was disabled or caching the encoded lookup exhausted memory before replay. |
| run.decode_retry | exec/group_key_dictionary.h#DecodeGroupTuple | - | silent | A counter records tuple fallback. The failed input or decoding allocation and whether replay was safe are absent. |
| run.task_window | exec/part_scheduler.h#PartScheduler | - | silent | Memory pressure halves the submission window and recovery grows it. Consumer caps and discarded tasks are absent. |
| run.merge_backlog | exec/partition_lanes.cc#PartitionLanes | - | silent | The decision to run merges inline or queue them with a pressure-sensitive backlog is absent. |
| run.compute_window | exec/parallel_compute.cc#ParallelComputeOperator | - | silent | No event records reducing concurrent computation or replaying one failed batch after releasing other tasks. |
| run.build_guard | exec/hash_join.cc#CheckBuildRows | - | silent | A failed run can identify join rejection. The measured intermediate build size and allowed bound are absent. |
| run.empty_join | exec/hash_join.cc#PrepareBuilds | - | silent | The trace omits why an empty build makes remaining builds and probes unnecessary. |
| run.join_layout | exec/join_table.cc#JoinTable | - | silent | A counter shows direct lookup. Key span, density, NULL equality and affordability tests for the directory are absent. |
| run.composite_filter | exec/join_table.cc#UseCompositeFilter | - | silent | A bypass count omits the sample and rejection threshold that controlled use of the composite filter. |
| run.key_filter | exec/physical_planner.cc#KeyScanOf | - | silent | No event explains prioritizing one join's key filter, checking an exact set or range, skipping a part or refusing to cross an error check. |
| run.scan_sample | exec/table_scan.cc#SampleRejectsKeys | - | silent | Filter application is counted. The measured rejection rate and threshold for accepting a sampled filter are absent. |
| run.filter_order | exec/scan_filter.cc#Order | - | silent | The order of pushed filters and estimated rejection per unit of evaluation cost are absent. |
| run.ready_probes | exec/hash_join.cc#StartReadyProbes | - | silent | A batch count omits task size, ready input and budget tests behind parallel probing. |
| run.grouped_lookup | exec/hash_join.cc#ChooseGroupedLookup | - | silent | Row counts do not explain the choice between ordinary lookup, grouped lookup and a single pass over a small build. |
| run.key_table | exec/key_table.cc#MakeKeyTable | - | silent | No event identifies automatic selection of packed string keys versus Arrow grouping or promotion when packing stops working. |
| run.group_tasks | exec/part_operators.cc#CanGroupMultipleParts | - | silent | The selected task size can appear as a counter. Eligibility, sampled reduction and reasons for returning to single parts are absent. |
| run.group_promotion | exec/group_table_dispatch.cc#CardinalityLocalGroups | - | silent | Promotion counters omit the cardinality threshold and the point at which a local table becomes partitioned. |
| run.raw_groups | exec/part_operators.cc#MayRouteRows | - | silent | A raw part count omits the safety and reduction tests for routing unaggregated rows to merge lanes. |
| run.distinct_skew | exec/part_operators.cc#PartTwoLevelAggregateOperator | - | silent | No event records sample size or the classification of heavy keys that distribute distinct aggregation work. |
| run.set_strategy | exec/set_operation.cc#SetOperationOperator | - | silent | A tuple bitmap count omits why set operations use parallel membership, distinct accumulation or a counted table. |
| run.local_distinct | exec/part_operators.cc#DeduplicatePart | - | silent | The sample and savings test for removing duplicate keys locally before set processing are absent. |
| run.window_order | exec/window.cc#OrderRows | - | silent | Bucket and packed sort counts omit why the operator accepts existing partitions, hashes locally, splits a rank bucket or reuses another call's order. |
| run.top_n_pruning | exec/part_pruning.cc#PartMayBeat | - | silent | Pruned parts are counted. The leading sort key bounds and tie test behind a skip are absent. |

## Storage and scan decisions

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| io.override | engine/session.cc#TableOptions | - | silent | No event identifies whether a default column type override matched the file schema and required reopening the table. |
| io.projection | io/parquet_table.cc#MakeScan | - | silent | No event explains the mapping from requested fields to Parquet leaves and required engine type conversions. |
| io.range_stats | io/parquet_table.cc#part_stats | - | silent | The trace omits why range statistics are trusted, missing or rejected, including decimal storage and invalid bounds. |
| io.distinct_stats | io/parquet_table.cc#part_distinct_count | - | silent | No event distinguishes missing, invalid or unusable distinct counts from an available metadata hint. |
| io.part_pruning | exec/part_pruning.cc#PartMayMatch | - | silent | The aggregate skip count omits the predicate and NULL or range proof that eliminated a row group. |
| io.filtered_reader | io/parquet_table.cc#supports_scan_filter | - | silent | No event identifies the projected type, nesting or physical encoding that prevents filtered decoding. |
| io.dictionary | io/filtered_scan.cc#EveryDataPageIsDictionary | - | silent | A dictionary piece count omits whether Arrow exposed the dictionary, metadata proved it safe or plain decoding was required. |
| io.read_strategy | io/filtered_scan.cc#ReadBatch | - | silent | Predicate-first decoding can skip payload columns, emit positions or map values. The chosen strategy has no event. |
| io.validation | io/parquet_table.cc#OpenSegmentFile | - | silent | No decision distinguishes a fresh footer check, reuse of a validated file version and validation after a version change. |
