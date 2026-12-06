# 37. A roadmap to the 99 queries derived from TPC-DS

Date: 2026-10-31

## Status

Proposed (2026-10-31). A design ADR the maintainer asked for ahead of the code (the ADR README's exception). It records
the target, the order of the work and the ids of the Plan. Each feature's own design is decided in the PR that builds
it, in the ADR that deferred it or in a new one, and this ADR is accepted when the Plan is done (CL2).

## Context

- **The target.** [ADR 0006](0006-test-strategy-and-data-policy.md)'s amendment of 2026-10-30 made the 99 queries
  derived from TPC-DS the third workload, with a ratchet like TPC-H's (`tests/data/tpcds_status.json`). All 22 queries
  derived from TPC-H pass; 50 of the 99 do.
- **A survey of the other 49 (2026-10-31).** Their texts were read from the pinned package and are quoted nowhere
  (ADR 0006). It lists every construct each query uses that antb1 does not answer, not only the first one antb1
  refuses. It found the table of [sql-subset.md](../sql-subset.md#queries-derived-from-tpc-ds) wrong or incomplete
  in many rows, among them:
  - only Q70 and Q86 call GROUPING(), and seven queries the table credited with it need ROLLUP alone;
  - Q87's first refusal is its parenthesized set-operation branches, and only Q87 parenthesizes one, not the four
    queries [ADR 0036](0036-union-all.md)'s context names;
  - Q6, Q21, Q44, Q54 and Q77 need constructs the table did not list: a correlated aggregate inside arithmetic, the
    folding of a quotient of literals, scalar subqueries inside a condition and not over an aggregate, and a cross
    product of multi-row relations.
- **What the 49 need, by area** (queries per construct; a query may need several):
  - NULL as a value: NULL literals as CASE values (2) and as set-operation items (2), IS [NOT] NULL (7), COALESCE (8).
  - Casts and constants: identity casts (2), numbers to DECIMAL(p,s) (6), DOUBLE to an integer type (1), a folded
    quotient of literals (1), DATE plus an integer (1).
  - Scalar functions: round (3), abs (5), upper (1), lower (1), concat (3).
  - Aggregation: stddev_samp (2), SELECT DISTINCT (5), ROLLUP (9), GROUPING() (2).
  - Set operations: UNION (3), INTERSECT (3), EXCEPT (1), parenthesized branches (1).
  - Join kinds: FULL OUTER JOIN (2), a cross product of multi-row relations (1).
  - Subqueries beyond [ADR 0022](0022-joins-and-query-blocks.md)'s and [ADR 0023](0023-unnesting.md)'s top-level
    conjuncts: one-row subqueries as values in select lists and conditions (4), subqueries that are not aggregates
    (4), correlated aggregates inside arithmetic (1), a correlated COUNT (1), IN and EXISTS under OR (3).
  - Window functions (15): aggregates over whole partitions (8), rank() (8), one running frame (1), all but four over
    a grouped block's aggregates.
- **Scale factor 1 is the budget.** Each of its eight shards has a 900-second ctest timeout (870 seconds inside), and
  each query a 2 GiB memory limit. The shard that holds Q4 took 79% of its timeout under AddressSanitizer, which is
  why that run moved to a nightly job (ADR 0006's update, ADR 0036's consequences). Each newly answered heavy query adds
  to its shard: Q9, Q14, Q22, Q39, Q72, Q75 and Q78 are the likeliest to press on its time, and Q78, Q67, Q72, Q39,
  Q38, Q87 and Q14 on the 2 GiB limit.
- **The harness keeps window functions as its permanent pending canary** (`kWindowFunctions`,
  `tests/slt/supported_features.h`): a feature no PR may answer, so the pending checks always have one to check.

## Decision

1. **All 99, none skipped or special-cased.** The ratchet only grows. No query is answered by a rule written for it,
   none goes on a skip list, and no limit is raised or gate weakened to let one pass.
2. **Generic engine parts.** Each feature is built as the general SQL feature, with DuckDB's grammar and semantics
   for any query, so it serves queries beyond the 99. A PR may answer a slice of a feature and refuse the rest with
   exit code 4, but the slice is a category of SQL (casts to DECIMAL targets, round of a DOUBLE), never a shape chosen
   because a query uses it.
3. **Layers in a fixed order, one after another.** Phase 0 readies the harness, phase 1 lays performance groundwork,
   and phases 2 to 8 follow the layers of the engine: NULL as a value, casts and constants, scalar functions,
   aggregation, set operations, join kinds and subqueries. Each layer reuses the rules of the ones before it: NULL
   typing before COALESCE, ROLLUP's NULL keys and FULL JOIN padding; one cast framework before every feature that
   casts. Phases 0 to 8 are completed before window functions start; no phase runs in parallel with another.
4. **Window functions come last** (phase 9). Their scope and design are decided then, in an ADR of their own, which
   also replaces `kWindowFunctions` as the permanent canary. Until then they stay out of scope. Update (2026-11-10,
   phase 8): last among the phases that complete queries. Phase 10, full decorrelation
   ([ADR 0041](0041-subqueries-and-decorrelation.md)), follows them and completes none of the 99 (the phase 8 update
   below).
   Update (2026-11-18, phase 9): [ADR 0043](0043-window-functions.md) separates W1-W4, which complete the 99,
   from W5-W13, its explicit backlog for Standard SQL windows and their prerequisites. ADR 0043 must merge before
   window implementation starts. W1 replaces the pending canary with recursive CTEs before any window is answered;
   W2-W4 complete the queries. The broader backlog does not gate phase 10 as a whole: SQ14 needs W5's ROW_NUMBER,
   and SQ17 needs the window core and W10b, with its integration recorded by W11g. The phase 9 update below
   records the scope and dependencies.
5. **Every PR of the Plan** builds one feature, with:
   - `.slt` records completed from DuckDB, with result type names where a type is decided (HC2). Update
     (2026-11-01, HC2): every query record carries the type names of its result, so any change of a result type
     shows in the diff of `slt-complete`;
   - a `Feature` the random generator writes from a random stream of its own, or a place in `kGeneratorPending` with
     the PR that will write it named;
   - metamorphic relations where a relation holds;
   - docs/sql-subset.md (grammar, semantics, exit-code examples) and the ADR the feature updates;
   - the ratchet and its table, where it completes queries, with each completed query's SF 1 seconds and peak memory
     (HC3) in the PR description. Update (2026-11-01, HC3): the numbers come from the "Costs of the queries derived
     from TPC-H and TPC-DS" job summary of the PR's `gcc-compat` run; the description names that leg and carries the
     disclaimer.
6. **An SF 1 budget gate.** A completed query must peak below about 1.5 GiB, and every shard must stay below about
   60% of its inner timeout in each leg that runs it. A PR that misses either waits for the performance guard (PF)
   that fixes its cause, pulled in front of it. Update (2026-11-01, HC3):
   - `tools/ci/tpc_costs.py` warns once for a shard that misses either, or that did not finish, in every leg that
     runs it, and never fails the job.
   - On every PR, `gcc-compat` and `clang-coverage-fuzz` run scale factor 1. The numbers under AddressSanitizer
     come from the nightly `asan-tpc-sf1`. Before merging a PR that completes a heavy query, run
     `pixi run asan-tpc-sf1` on a Linux host. Dispatching the nightly workflow on the branch also works, but it runs
     every nightly job.

   Update (2026-11-01, HC5): DuckDB, the oracle, may use 1 GiB in each run, beyond which it spills to the run's temp
   dir, so the shards that ctest runs at once cannot each take most of a runner's memory for it. The cap leaves DuckDB
   room on all 99 queries at SF 1, measured locally; a query that outgrows it fails its shard with an
   `Out of Memory Error`, which is when to revisit it.

   Update (2026-11-01, HC4): the shards run the queries of `tests/tpcds/sf1_shards.json`, split by measured cost.
   From one run of all 99 in the ASan build (`build/ci-asan`) on a developer's Apple silicon Mac (test-build
   diagnostics, not performance numbers), Q4 has a shard to itself, and the other seven are within 2% of each other. A
   query that does not pass yet counts as the median passing one, so the queries still to come spread over those seven.
   When a shard misses the budget, `tools/ci/tpc_costs.py --shard-map 8` proposes the map again.
7. **The Plan's ids** name the roadmap's PRs in `pending` guards and docs: HC, PF, NL, CT, FN, AG, RU, OJ, SQ and CL;
   X4a-X4d, ADR 0036's X4 but for `BY NAME` and non-SELECT branches, which no query of the 99 needs and which stay on
   X4 with their `pending X4` guards; X7a and PF5, ADR 0036's X7 in two parts; and W1 onward, which the window ADR
   numbers. None collides with an earlier ADR's ids. A `pending` line takes one upper-case letter today; HC8 makes it
   take two before any PR writes such a guard. Update (2026-11-01, HC8): it does, so `pending NL2` and the like parse.
   Update (2026-11-06, phase 6): X4s and X4p join the X4 ids; X4s is an item of phase 6, and X4p and PF12 to PF15
   are guards ([ADR 0039](0039-set-operations.md)).
   Update (2026-11-10, phase 8): SQ3 goes, absorbed into SQ4a; SQ4 becomes SQ4a in phase 8 and SQ4b in phase 10; SQ0
   is new; SQ9 to SQ17 name phase 10's items; and PF16 is a guard
   ([ADR 0041](0041-subqueries-and-decorrelation.md)).
   Update (2026-11-18, phase 9): W1-W4 name the query-completing phase; W5-W13 and their subdivisions name the
   broader backlog in [ADR 0043](0043-window-functions.md), with no additional query completions.

## Consequences

- The ratchet climbs to 84 through phases 2 to 8 and to 99 with the windows of phase 9. The order takes shared
  semantics first rather than the most queries first, so phase 2 completes three queries and phase 8 nine.
- Each feature lands as a general capability, so a PR is larger than what its queries alone need, and other queries
  benefit.
- The 15 window queries wait for the last phase, Q12, Q20 and Q98 included, which need nothing else. Update
  (2026-11-10, phase 8): they wait for phase 9, the last phase that completes queries; phase 10 follows it (decision
  4's update).
- docs/sql-subset.md's table now lists every construct each failing query needs and the Plan id that completes it.
- The designs the survey suggested are inputs for their PRs, not decisions of this ADR: ROLLUP as one grouping-sets
  operator with a hidden set id, set operations as UNION ALL plus a grouped marker (ADR 0036's X4), and mark joins for
  subqueries under OR.
- OJ5 is the maintainer's addition, not the survey's: NULL-equal join keys and IS [NOT] DISTINCT FROM as a general
  capability, the keys ADR 0023 deferred for its general domain join. It completes none of the 99 by itself. The survey
  rejected computing whole-partition window aggregates as an aggregation joined back to its input only because antb1's
  hash joins have no such keys; with OJ5 that design, which the maintainer prefers, is an option for phase 9's window
  ADR to weigh against a window operator.

## Plan

Queries are those a PR completes when the PRs merge in this order.

| Id | Item | Completes | Status |
| --- | --- | --- | --- |
| **Phase 0** | **The harness** | | |
| HC1 | This ADR; the TPC-DS table of docs/sql-subset.md rewritten from the survey; ADR 0036's context corrected | | Built |
| HC2 | Result type names in `.slt` records: a line `slt-complete` writes from DuckDB's types, matched exactly by both engines | | Built |
| HC3 | Each SF 1 query's seconds and peak memory in the shard logs of every leg, and a local report of each refusal | | Built |
| HC4 | SF 1 shards by measured cost: a committed map of queries to shards instead of every eighth query | | Built |
| HC5 | A memory limit for the DuckDB oracle of the TPC ratchets, spilling to its temp directory | | Built |
| HC6 | Ordered comparison with ORDER BY positions after a star (the star's width from the oracle's answer) | | Built |
| HC7 | Optional: seeded differential queries over the tables derived from TPC-DS at SF 0.1, redacted like `diff.tpch`; built at SF 0.01 (the HC7 update below) | | Built |
| HC8 | `pending` guards take the Plan's ids: `IsRoadmapId` accepts one or two upper-case letters, digits and an optional lower-case letter | | Built |
| **Phase 1** | **Performance groundwork** | | |
| X7a | ADR 0036's X7, first part: conjuncts and dynamic key filters into UNION ALL branches, constant branches pruned; the key filters stay on X7, unscheduled (the X7a updates below) | | Built |
| PF1 | The join order of a many-to-many pair of facts closed by a cycle, pinned on our own fixtures (the PF1 update below) | | Built |
| **Phase 2** | **NULL as a value** | | |
| NL1 | One DuckDB type fold, with the NULL type as its identity, for CASE values and UNION ALL; no answer changes (the NL1 update below) | | Built |
| NL2 | NULL literals as CASE values (THEN and ELSE), typed by NL1's fold; a NULL anywhere else still exits 4 (the NL2 update below) | | Built |
| NL3 | NULL items of set-operation branches: the fold accepts a NULL column, cast below the union (the NL3 update below) | 27 | Built |
| NL4 | IS NULL and IS NOT NULL (the NL4 update below) | 76, 93 | Built |
| NL5 | COALESCE (the NL5 update below) | | Built |
| **Phase 3** | **Casts, constants and DATE arithmetic** | | |
| CT1 | A general cast expression: identity casts, exact widenings and constants that fit (the CT1 update below) | 40 | Built |
| CT2 | Checked casts to DECIMAL(p,s) (the CT2 update below) | 61, 90 | Built |
| CT3 | DOUBLE and DECIMAL to integer types, and DuckDB's names of the integer types (the CT3 update below) | | Built |
| CT4 | Quotients of numeric literals folded into DOUBLE constants (the CT4 update below) | 21 | Built |
| CT5 | DATE plus or minus an integer (the CT5 update below) | 72 | Built |
| **Phase 4** | **Scalar functions** | | |
| FN1 | Typed overloads for scalar functions (ADR 0012's FN1 update) | | Built |
| FN2 | round (the FN2 update below) | 2, 78 | Built |
| FN3 | abs (the FN3 update below) | | Built |
| FN4 | upper and lower (the FN4 update below) | 24, 99 | Built |
| FN5 | concat (the FN5 update below) | 84 | Built |
| **Phase 5** | **Aggregation and grouping sets** | | |
| AG1 | Integer AVG finalized as DuckDB finalizes it (the AG1 update below) | | Built |
| AG2 | stddev_samp, with the rest of DuckDB's variance family (the AG2 update below) | 17, 39 | Built |
| AG3 | SELECT DISTINCT (the AG3 update below) | | Built |
| RU1 | Grouping sets in the grammar: ROLLUP, CUBE and GROUPING SETS in every form DuckDB accepts, GROUPING() and GROUPING_ID(); refused by the binder with exit code 4 naming the item that answers each form, and the forms DuckDB does not parse made syntax errors; with the ADR for grouping sets (the phase 5 and RU1 updates below; ADR 0038) | | Built |
| RU2 | A grouping-sets plan node and its operator, in two levels: each set that no other set contains aggregated once from the input, every other set merged from the groups of a set that contains it; one table per set fed from the input for calls that do not merge exactly (the phase 5 update below) | | Built |
| RU3 | GROUP BY ROLLUP, in every form, duplicate sets kept, with DuckDB's limit of 65535 sets | 5, 18, 22, 80 | Built |
| RU4 | GROUPING() and GROUPING_ID() | | Built |
| RU5 | GROUP BY GROUPING SETS and GROUP BY () | | Built |
| RU6 | GROUP BY CUBE, its sets merged in batches that fit the memory budget | | Built |
| **Phase 6** | **Set operations ([ADR 0039](0039-set-operations.md); ADR 0036's X4 without `BY NAME` and non-SELECT branches)** | | |
| X4a | UNION, INTERSECT and EXCEPT, with ALL or DISTINCT, in the grammar: an operator on each branch of the flat list, `sql::SetOperationTree`, parenthesized branches with or without their own WITH or tail, answered for UNION ALL and typed by ADR 0039's Types rule; the other operators refused with exit code 4 naming X4b, X4c or X4d (the phase 6 and X4a updates below) | | Built |
| X4s | The set-operation plan node and its serial operator: one hash table keyed on every column, the inputs that start a row inserting and the others looking up, a formula over a bit or a count per input; no SQL (the phase 6 and X4s updates below) | | Built |
| X4b | UNION [DISTINCT], with DuckDB's tree fold of types (the X4b update below) | 75 | Built |
| X4c | INTERSECT and INTERSECT ALL, also in trees with UNION and UNION ALL (the X4c update below) | 8, 38 | Built |
| X4d | EXCEPT and EXCEPT ALL, after which every tree of the operators is answered (the X4d update below) | 87 | Built |
| **Phase 7** | **Join kinds** | | |
| OJ1 | One table of join-kind properties, read by every rule that tells kinds apart (the OJ1 update below) | | Built |
| OJ2 | A FULL join kind and its operator (the OJ2 update below) | | Built |
| OJ3 | FULL OUTER JOIN (the OJ3 update below) | 97 | Built |
| OJ4a | Nested-loop joins in the executor: keyless inner, LEFT and FULL joins, no SQL ([ADR 0040](0040-nested-loop-joins.md); its OJ4a update) | | Built |
| OJ4b | Cross products and joins without an equality key in the binder: keyed parts first, crossed left-deep (ADR 0040; its OJ4b update) | 77 | Built |
| OJ4c | LEFT and FULL JOINs without an equality key (ADR 0040; its OJ4c update) | | Built |
| OJ5a | NULL-equal join keys in the executor, no SQL (ADR 0022's OJ5a update) | | Built |
| OJ5b | IS [NOT] DISTINCT FROM, and NULL-equal keys from it, correlated ones included (the OJ5b update below) | | Built |
| **Phase 8** | **Subqueries ([ADR 0041](0041-subqueries-and-decorrelation.md); the phase 8 update below)** | | |
| SQ4a | Uncorrelated scalar subqueries of any shape as direct comparison operands, through a single-value aggregate under the exact one-row join (NULL over no row, DuckDB's row error over two or more); uncorrelated EXISTS as a conjunct, COUNT(*) over `LIMIT 1`; a BETWEEN whose bounds are subqueries split into two comparisons; a set operation as the query of a scalar subquery or an EXISTS (ADR 0036's X6); the column count checked first, and the one-row join's own check at exit code 70. It absorbs SQ3 | 14, 54, 58 | Built |
| SQ1 | Uncorrelated subqueries as values in conditions: WHERE, an inner ON (inside a FULL JOIN's left input too) and HAVING, under AND, OR, NOT and CASE; each block's slots for their joins, and each subquery bound once | | Built (SQ1a: WHERE and an inner ON; SQ1b: HAVING) |
| SQ2 | Uncorrelated subqueries as values in the select list (CASE included), ORDER BY, GROUP BY keys and aggregate arguments | 9 | Built (SQ2a: blocks that do not aggregate; SQ2b: blocks that aggregate) |
| SQ7 | Uncorrelated IN, NOT IN, `= ANY` and `<> ALL` in any condition, through a null-aware mark join under OR, NOT or CASE, and IN over a set operation (ADR 0036's X6) | 45 | Built (SQ7a: the mark under OR, NOT and CASE; SQ7b: the IN forms) |
| SQ0 | One rule table for the unnesting in place of ADR 0023's Path 1 and Path 2, substitution its only terminal step, and the consumer proof; no answer and no plan of a shape answered today changes | | Built |
| SQ6 | Correlated static aggregates of any kind, COUNT included, with any select item, a HAVING and an uncorrelated value inside, joined back LEFT with their empty values where the consumer proof fails; lands before SQ5, whose correlated aggregates of any kind need its LEFT join back | 41 | Built |
| SQ5a | Correlated aggregates as values in any expression of a condition of WHERE or an inner ON, under the consumer proof, whose walk passes the conditions and joins between | 6 | Built |
| SQ5b | Correlated aggregates as values in select items, ORDER BY, GROUP BY keys and aggregate arguments, planted in the slot's tail | | Built |
| SQ8 | Correlated EXISTS in any condition, through a mark join under OR, NOT or CASE, and over any block; correlated IN and NOT IN as conjuncts | 10, 35 | Built (SQ8a: EXISTS marks under OR, NOT and CASE; SQ8b: grouping, HAVING, DISTINCT, static aggregates and LIMIT/OFFSET inside EXISTS; SQ8c: correlated IN/NOT IN conjuncts and nested correlated predicates) |
| **Phase 9** | **Window functions: the query-completing phase ([ADR 0043](0043-window-functions.md); implementation starts after that ADR merges)** | | |
| W1 | Replace `kWindowFunctions` with the recursive-CTE pending canary; window syntax, AST and binding stages, with unsupported execution slices named by their W items; no window is answered yet | | Built |
| W2 | Existing non-DISTINCT aggregates over unordered whole partitions, including windows over a grouped block's aggregates; ratchet 90 | 12, 20, 53, 63, 89, 98 | Built |
| W3 | RANK with partition and ordering expressions, including grouped aggregates and GROUPING(); ratchet 98 | 36, 44, 47, 49, 57, 67, 70, 86 | Built |
| W4 | Running aggregates with ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW; ratchet 99 | 51 | Built |
| **Phase 10** | **Full decorrelation builds on phase 8. Items are in build order. Benchmark every existing query whose plan changes at any step ([ADR 0041](0041-subqueries-and-decorrelation.md#phase-10-build-order-and-benchmarks)).** | | |
| SQ9 | The domain D, the unnesting's second terminal step, for correlations that substitution cannot express: relational division (a double NOT EXISTS, or NOT EXISTS over an EXCEPT whose left arm is uncorrelated), non-equality and OR correlations below an aggregate, outer columns inside an aggregate's argument, references two blocks out that the middle block does not equate, and the input that reads no outer column of a join that must be unnested on both inputs (needs SQ0) | | Partial (keyed and keyless scalar aggregate predicates built in #417 and #420; general domain rules pending) |
| SQ4b | The single join, `kSingle`: correlated scalar subqueries that are not aggregates, grouped ones included, checked per probe row (needs SQ0 and SQ8) | | Built (#422, with follow-up #424) |
| SQ10 | Correlation forms that need no D: keys over computed expressions; widened keys of two types; an outer-only conjunct of a scalar aggregate, lifted out under the consumer proof and otherwise kept as a CASE above the join; substitution through a middle block's classes; a correlation inside a derived table or CTE body nested in the subquery; a join whose two inputs both read outer columns, unnested on both by substitution with their representatives equated NULL-equal; maps in select items; SQL's rule that an aggregate whose arguments are only outer columns is the outer block's, with DuckDB's bind error for one in a subquery's select list where the subquery stands in the enclosing WHERE, ON or GROUP BY (needs SQ0 and SQ6) | | Built through #443 ([implemented scope](0041-subqueries-and-decorrelation.md#implementation-status-after-sq10)) |
| SQ11 | Keyless semi, anti and mark joins, amending [ADR 0040](0040-nested-loop-joins.md)'s decision 3: correlated EXISTS, NOT EXISTS, IN and NOT IN whose correlation has no equality (needs SQ8) | | Next |
| SQ12 | Correlated marks: correlated IN, NOT IN, `= ANY` and `<> ALL` under OR, NOT or CASE, three-valued, with per-binding NULL and empty flags (needs SQ8) | | Planned |
| SQ13 | Correlation above an aggregation: free variables remapped to the GROUP BY or grouping-sets output, NULL where rolled up; correlated subqueries in HAVING and in a grouped block's select list; an aggregate of the enclosing block inside a subquery that stands in the enclosing HAVING or select list; DuckDB's bind error for one in a subquery's HAVING where the subquery stands in the enclosing WHERE, ON or GROUP BY (needs SQ0 and SQ5) | | Planned |
| SQ15 | Set operations with correlated arms: an uncorrelated right arm of EXCEPT or INTERSECT without D, a UNION arm through D or a decomposition (needs SQ9) | | Planned |
| SQ16 | Grouping sets that mix `()` with other sets inside a correlated block, with GROUPING()'s empty value (needs SQ4b and SQ6) | | Planned |
| SQ14 | Per-binding LIMIT and OFFSET, a ROW_NUMBER partitioned by the representatives (needs W5 of [ADR 0043](0043-window-functions.md), and SQ9 for an ORDER BY over an outer column without an equivalent) | | Planned |
| SQ17 | Correlated values in an aggregate's FILTER clause and in window arguments (needs the window core and W10b of [ADR 0043](0043-window-functions.md); W11g records the integration obligations) | | Planned |
| **Guards** | **Pulled in front of the PR they protect when the budget gate or their own trigger (the updates below) fires** | | |
| PF2 | Filters into derived tables and CTE references: through their Projects, GROUP BY keys and inner joins to the scan of the relation that defines the column | | Conditional |
| PF3 | LEFT JOIN as INNER or anti join where WHERE rejects the padded rows | | Conditional |
| PF4 | One aggregation for one-row subqueries over the same rows, measured in SQ2 on Q9 (ADR 0041) | | Conditional |
| PF5 | ADR 0036's X7, its sharing part: a shared result past `MaterializedTable`'s cap first falls back to recomputation, then CTE references topped by a union or set operation are shared; the fallback lands before the first PR that makes such a result shareable, which no X4 item does (the X7a update below and its phase 6 note) | | Conditional |
| PF6 | A partial aggregate below the join under a grouping-sets node: grouped by its join keys and every column of its side that any set groups by (ADR 0032's condition 3 over the union of the sets), with AVG as a (SUM, COUNT) partial (the phase 5 update below) | | Conditional |
| PF7 | One-row, single and mark joins on the branch of the relation they read: ADR 0029's D0 rule generalized to marks, never into a padded input (ADR 0041) | | Conditional |
| PF8 | Hash-set membership for long IN lists | | Conditional |
| PF9 | One candidate per probe row for semi and anti residuals that read no build column but its keys (ADR 0022's E2c) | | Built |
| PF10 | A derived table's or CTE reference's row estimate after its conditions, without the union branches they rule out, for the join order and the build sides | | Conditional |
| PF11 | Grouping sets merged inside the finest set's partitions: the finest set partitioned by a key prefix that most sets share, so that those sets need no second exchange (the phase 5 update below) | | Conditional |
| X4p | The set-operation operator over parallel inputs: each part of a starter deduplicated, with a count where its count is read, and merged into per-partition lanes; the other inputs routed by key hash and looked up per lane (ADR 0039) | | Conditional |
| PF12 | A set-operation input's own DISTINCT dropped where only its presence is read and no LIMIT or OFFSET of the input sits above it, so that its rows feed X4p's lanes (ADR 0039) | | Conditional |
| PF13 | The smallest input as the starter of a region of INTERSECT and INTERSECT ALL alone, with no DOUBLE or FLOAT column under a DISTINCT root (ADR 0039) | | Conditional |
| PF14 | Set-operation inputs that a constant column makes pairwise disjoint, each deduplicated on its own and freed before the next (ADR 0039) | | Conditional |
| PF15 | Conditions above a set operation moved into every input, an input they rule out dropped and the formula simplified (ADR 0039) | | Conditional |
| PF16 | One-row values as run-time constants of the probe pipeline: late materialization and top-N part pruning kept under a one-row join, and a comparison of a scan column with the value as a dynamic scan filter; measured in SQ1 and SQ2 (ADR 0041) | | Conditional |
| **Closing** | **Whether CL1 and CL2 wait for phase 10 is open (the phase 8 update below)** | | |
| CL1 | SF 1 shards rebalanced with all 99 passing | | Planned |
| CL2 | This ADR and the feature ADRs accepted | | Planned |

Update (2026-11-01, HC6): the ORDER BY positions of Q47, Q57 and Q89 name columns inside a lone star, not after one. So
the comparison reads a position's key from the answer's own column, wherever stars stand, and the answer's width is
the only width it needs.

Update (2026-11-02, PF9): pulled in front of HC7. HC7's differential test over the tables derived from TPC-DS
generated a correlated `EXISTS` whose residual compares the join's key columns again. The semi join met every row of a
probe row's key, one pair at a time, and the test under ASan would have outrun its timeout. PF9 lets such a join meet
one candidate per row, with E2b's answers and errors ([ADR 0022](0022-joins-and-query-blocks.md)'s E2c).

Update (2026-11-02, HC7): built as `diff.tpcds` and `parallel.diff.tpcds` at SF 0.01, not 0.1, with 200 queries
where `diff.tpch` runs 300. Both choices keep the runs within the default timeout under ASan on a CI runner:

- at SF 0.1, the same 200 queries took 5.8 times as long in a Debug build (test-build diagnostics, on a developer's
  Mac);
- 300 queries at SF 0.01 would bring the parallel run near its timeout on a slow runner.

The tables file declares the schema's 107 foreign keys (`ref=`, table and column names only), along which the
generator joins. The run must print that the generator can follow all of them, since it drops one it cannot follow
without an error. The seed's first 300 queries leave DuckDB clean under LeakSanitizer, against the leak of a string
MIN or MAX that `tests/tpch/CMakeLists.txt` describes.

Update (2026-11-02, X7a's design, agreed with the maintainer before its PR): four changes to the Plan.

- **X7a defers the dynamic key filters into branches.** No passing query would gain much from them. The CTE
  references that Q4, Q11 and Q74 join to each other meet on a string key, and a build publishes a key filter for one
  integer or DATE key only (`exec::CanPublishKeyFilter`, for [ADR 0029](0029-dynamic-join-filters.md)'s filters).
  Q71, the one passing query that joins a union on such a key, would gain little. The key filters stay on
  [ADR 0036](0036-union-all.md)'s X7, unscheduled, until a profile, or the SF 1 budget, shows a join above a union
  whose key filter would cut a measured share of a passing query's time (Q2, Q5 or Q54 may be one once they pass).
  Until then ADR 0036's planning rule stands, and no filter a join offers travels into a branch.

  X7a keeps the conjuncts into the branches and the pruning of the branches a constant rules out, as an Optimize pass
  that puts each conjunct on top of each branch. A union that pruning leaves with one branch stays a union of one
  input, and one it leaves with none keeps one branch under a filter that is never true. Either way nothing under it
  becomes shareable before PF5's fallback: ADR 0036 keeps branches out of sharing because an aggregate-topped branch
  held alone can pass the cap, and the two references of each channel in Q4, Q11 and Q74 would otherwise hold the
  same branch outside any union.
- **PF2 goes through Projects, GROUP BY keys and inner joins.** Today a condition on a derived table or a CTE
  reference stops above its Project, so its scan gets no pushed predicate and no part pruning
  ([ADR 0020](0020-filter-pushdown.md)), as a plain table's scan does. The rule that carries a condition to the scan
  of the relation that defines its column serves every derived table. In a block that reads more than one relation,
  the condition has to pass its inner joins as well: each branch of Q4, Q11 and Q74 joins three relations under its
  GROUP BY, and nothing routes a condition past a join today except the binder's classification of WHERE. The same
  rule carries X7a's conditions from a branch's top down to its scan. Its PR decides how a condition is folded into a
  narrower type below the union's widening cast, and records the changed error order below a Project's computations.
- **PF10 is new.** The binder chooses the join order and the build sides before Optimize runs. Its estimates count
  every branch of a union and leave out the conditions on a derived table or a CTE reference
  (`FilteredRelationRows`), so X7a's pruning never reaches those choices. An estimate that is too high costs a larger
  build than needed, never a build larger than the planner expected. The trigger is a profile, or the SF 1 budget,
  showing a join order or build side chosen badly from such an estimate. The fix shares X7a's pruning check with the
  estimate rather than moving the rewrite into the binder.
- **PF5's first half gets a second trigger.** Its fallback to recomputation past `MaterializedTable`'s cap lands
  before the first PR that makes a result topped by a union or a set operation shareable, not only when the SF 1
  budget fires. The cap can fail a query only above SF 1, since sharing needs 10 million scanned rows, and no CI leg
  runs there. X7a is not such a PR, since its unions of one input stay out of sharing. X4b is the latest: it compiles
  UNION to a GROUP BY over a UNION ALL, which ADR 0030's sharing collects, so a CTE whose body is a UNION, referenced
  more than once, would hold the union's distinct rows. None of the 99 has a CTE whose body is a UNION, INTERSECT or
  EXCEPT referenced more than once, so this trigger guards SQL beyond them. Update (2026-11-06, phase 6): X4b no
  longer compiles UNION to a GROUP BY over a UNION ALL. [ADR 0039](0039-set-operations.md)'s set-operation node is
  keyed and refused at the top, and nothing below it is collected, so no X4 item makes a result topped by a union or
  a set operation shareable, and the trigger waits for the first PR that does.

Update (2026-11-03, X7a): built as the Optimize pass the note above describes (`src/plan/union_branches.h`).

- Queries 4, 11 and 74 run 6 of 18, 4 of 8 and 4 of 8 branches. At scale factor 1, in the release build on a
  developer's Apple silicon Mac, they take 0.35, 0.51 and 0.52 of their time at 14 threads and 0.33, 0.50 and 0.50 at
  one thread (ADR 0036's consequences give the seconds). Under AddressSanitizer there, query 4 took 24.0 seconds at
  one thread instead of 74.8 (test-build diagnostics), so the shard that holds it alone (HC4) has room to spare. The
  plans of the other 47 passing queries do not change.
- The pass decides only what exec's filters decide the same way: a comparison or an IN list whose constants have the
  column's own type (numbers at any scale, DATE, TIMESTAMP, VARCHAR by unsigned bytes), never a DOUBLE or a LIKE.
  DuckDB rules out more, so divergence D27 records the errors of the blocks antb1 still runs. PF2 narrows it.
- NL3 must teach the evaluator NULL constants before a NULL item reaches a union, since a NULL makes a comparison
  neither true nor false. A `static_assert` in `src/plan/branch_truth.cc` stops a new alternative of a constant's
  value until the evaluator decides it.

Update (2026-11-03, PF1): built as pins only, with no estimate changed. The default cost search ([ADR
0026](0026-join-performance.md)'s C5) already orders the pair of facts the way Q72 needs. Checked locally on Q72 at
scale factors 0.1 and 1, its unsupported parts replaced, the plan had no large intermediate and stayed far below the
memory limit.

- **The shape.** The sales-like fact is first reduced through its filtered dimensions and the year of its first
  calendar role. The second calendar role joins it through the week equality, the only key of that join. That side
  is built, and the snapshot streams as the probe of the facts' join, on two keys: the product, and the snapshot's day
  against the second role's.
- **The literal form loses.** That form takes the product and the week as the facts' two keys. The search does not
  choose it while the week columns' domains are known: it would carry the snapshot through one more join.
- **Where it is pinned.** On our own fixtures, a second pair of facts in the star schema: `bookings` and the weekly
  snapshot `fleet` on `models`, closed through two roles of the calendar `days` (`tools/fixturegen/star.h`). The CLI
  goldens `explain_join_fact_pair` (the search) and `explain_join_fact_pair_greedy` (the control) pin the order.
  `plan.BinderTest.AFactPairClosedByACycleMeetsOnTwoKeysAfterTheSalesSideShrinks` and its greedy control assert the
  same structure over FakeTables at a larger scale, and `tests/slt/cases/joins/fact_pair.slt` the answers. That file's
  last records wait on NL4 and CT5.
- **Hazards** that would lose the shape, each a trigger for a guard of its own:
  - **A sparse key.** A key's domain is its integer range capped at its rows, so a product key sparse within its
    range reads as unique, and the facts join on it alone. `harness.StarSchema` pins that the fixtures' model key
    stays dense.
  - **Unknown LEFT JOIN units.** A LEFT JOIN unit's estimate is always unknown, against ADR 0022's rule 3, and it
    already changes the plan of the comma spelling in `fact_pair.slt` (with the same answer). This needs a fix of its
    own. Update (2026-11-03): fixed. A unit's blocks of one relation now carry that relation's estimate
    (`Binder::BlockEstimate`), which every reader of a join's estimate now sees: the join order, a derived
    table's or CTE's `EstimateRows`, the build-side choice and ADR 0032's gate (its dated update). No plan of the
    passing queries derived from TPC-H or TPC-DS changes; `explain_join_left_unit_built` and
    `explain_join_left_unit_derived_built` pin units that are now built.
  - **The greedy rule.** It replaces the search beyond 12 relations and probes from the snapshot, building the whole
    sales fact.
  - **The calendar's width.** A calendar much wider than the facts' days under-estimates the reduced sales side; it is
    harmless here.
  - **A cycle equality that is no key** becomes a residual, and the facts meet on the product alone. That happens to
    a side that reads both roles, such as a difference of the two weeks compared with 0, or to sides with no exact
    common key type. A computed equality whose sides each read one role stays a key, but without a domain; with both
    sides computed, the search takes the literal form above.
  - **Filters the estimate cannot see** (an OR, a NOT) leave the sales side looking large.
- **Speed, not PF1.** A join on two keys publishes no dynamic key filter (ADR 0029), so the snapshot is read whole.

Update (2026-11-03, NL1): built as `plan::CommonValueType` (`src/plan/include/antb1/plan/type_fold.h`), the type DuckDB
gives two values together, with the NULL type (`std::nullopt`) as its identity. It is commutative but not associative,
as DuckDB's fold is not: a UNION ALL column folds left in written order. `UnionAllType` and `CaseCommon` now take
their type from it. No answer changes and no refusal message changes.

- **Where CASE and the union differ.** DuckDB's CASE and UNION ALL agree on every pair of numbers, on BOOLEAN with an
  integer (the integer) and on DATE with TIMESTAMP. The union types every other mix too:
  - VARCHAR with another type gives VARCHAR;
  - BOOLEAN with a DECIMAL or a DOUBLE gives the number;
  - a number or BOOLEAN with a DATE or TIMESTAMP gives the date, whose cast then fails as the query runs.

  DuckDB's CASE refuses those mixes, and `plan::DuckDbCaseMixes` says which. antb1 still accepts less than either:
  in a union, only integers and DECIMALs, which it widens exactly (ADR 0036); in CASE, numbers only.
- **The NULL type is not a `LogicalType` yet.** NL2 and NL3 type a NULL value through the fold. A CASE or a column
  whose values are all NULL keeps DuckDB's NULL type, which no result column holds yet; it stays exit 4 until a PR
  needs it.
- **Pinned** by `plan.TypeFoldTest` and by `TypeFoldOracle`, which checks the fold against the DuckDB library over
  every pair of the engine's types and NULL, for UNION ALL and for CASE.

Update (2026-11-03, NL2): `THEN NULL` is built. It covers a whole value before `WHEN`, `ELSE` or `END`, the only shape
the queries write besides `ELSE NULL END`, which was already a `CASE` without `ELSE`.

- **Parsing.** The parser makes it a `sql::Literal` of kind `kNull`, which NL3 and NL5 can reuse. Any other NULL stays
  the parser's unsupported literal, `THEN (NULL)` and `THEN NULL + 1` included.
- **Binding and execution.** The binder binds it as a null `thens` entry of the plan's `CaseExpr`, as a missing ELSE
  is a null `otherwise`. The executor leaves its rows NULL.
- **Typing.**
  - Without a DECIMAL value, it is the identity of the fold.
  - DuckDB also makes a literal next to it its own type (`THEN NULL THEN s16 ELSE 7` is INTEGER). That is divergence
    D20's existing rule for the missing ELSE, whose row now names `THEN NULL` too.
  - With a DECIMAL value, `DecimalCaseType` folds it as DuckDB does.
- **All NULL.** A `CASE` whose values are all NULL keeps exit 4.
- **What it unlocks.** Two of the 99 queries get past this refusal and now stop later: one at `stddev_samp`, one at a
  cast to DECIMAL. The ratchet does not change.

Update (2026-11-03, NL3): built for UNION ALL. NULL items of INTERSECT and EXCEPT wait for X4c and X4d, which reuse it.
Correction (2026-11-06, [ADR 0039](0039-set-operations.md)'s review): UNION's NULL items wait for X4b too. Of the
99, only query 36 writes NULL items under a set operation other than UNION ALL, and that operation is a UNION. It
is the one other query the ratchet bullet below means, and it also needs window functions.

- **Parsing.** `NULL` or `NULL AS name` as a whole select item parses to NL2's `kNull` literal. A query that is no
  compound refuses it once its block and tail are parsed, so a later parse error in that block now comes first. An
  implicit alias (`NULL x`) and NULL in an expression stay unsupported.
- **The fold.** The binder binds the item as a NULL of INTEGER flagged `OutputColumn::null_item`. `BindUnionAll`
  folds over the other blocks, with NULL as the identity, and computes a NULL of the column's type below the union in
  each block that writes one. A column that is NULL in every block keeps exit 4.
- **NULL constants.** `plan::Constant` holds a NULL as `std::monostate`, and `ToArrowScalar` makes Arrow's NULL of
  the type. `TruthOver` decides it first: no predicate that reads a NULL is true. So a WHERE above the union rules
  out a branch whose column is NULL, through `ConstantColumn`, which now reads a constant of a `ComputeNode`.
- **The ratchet.** Query 27 passes: 51 of the 99. The other queries with NULL items need INTERSECT, EXCEPT or UNION,
  or a later item.

Update (2026-11-04, NL4): built. Queries 76 and 93 pass: 53 of the 99.

- **Parsing.** `operand IS [NOT] NULL` is a new AST node, `sql::IsNullExpr`, at the comparisons' level as in DuckDB,
  and like them it does not chain (`a = b IS NULL` is unsupported). Every other `IS` stays unsupported, `IS DISTINCT
  FROM` until OJ5.
- **Binding.** `IS NULL` binds as a new two-valued predicate, `Predicate::Kind::kIsNull`, never NULL. `IS NOT NULL`
  as a `WHERE` or `HAVING` conjunct binds as the existing folded `kIsNotNull`, which a filter evaluates the same way,
  so the scan, part pruning and the estimates keep reading it. Inside an expression it is `NOT (IS NULL)`: false for
  NULL, where the folded kind would be NULL.
- **Execution.** `kIsNull` never goes into a scan's per-column filter, whose fast paths drop NULL rows: a filter
  above the scan applies it.
- **The other passes.** Branch truth decides it for a constant (always for NULL, never for any other value). The
  join order estimates it from the null count.
- **Outer joins.** A `WHERE` predicate on the null-supplying side can accept padded rows. Above the join,
  `IS NULL` keeps them, which is the anti-join shape. PF3 may plan it as an anti join. As of 2026-12-06, a filter
  that proves padding is rejected can instead turn a left equijoin into an inner join under the safety conditions
  in [ADR 0022](0022-joins-and-query-blocks.md).

Update (2026-11-04, NL5): built, and phase 2 is complete. No query passes from it alone: the eight that need
`COALESCE` now stop at a later construct.

- **Binding.** `COALESCE(a, ..., z)` binds as a plan `CaseExpr` whose branches have no condition: a null `when`
  takes the rows where the branch's value is not NULL, and `z` is the ELSE. Each argument is in the plan once and is
  computed once, only for the rows the earlier ones left NULL, as in DuckDB. A nested COALESCE therefore stays linear;
  binding `a` both as an `IS NOT NULL` condition and as a value doubled the tree at every level.
- **Typing.** It shares the CASE value typing, now one function, `ValuesType`, with DuckDB's fold from the first
  argument in written order (the first kept as it is, like an ELSE value). The refusals name COALESCE.
- **NULL arguments.** A NULL argument stays an unsupported NULL literal.

Update (2026-11-04, CT1): built. Query 40 passes: 54 of the 99.

- **Binding.** `CAST(x AS T)` binds for every T that antb1 has a type for, under DuckDB's aliases (`INT`, `INT4`,
  `NUMERIC`, `FLOAT8`, `TEXT`, ...). It answers three kinds of cast: an identity, which keeps the value; an exact
  widening, which is the executor's `CastExpr`; and a constant that T holds exactly, folded into a constant of T. The
  result is named as DuckDB names a cast.
- **Refusals.** A cast to a type antb1 has none for stays CheckSupported's refusal, before any name is resolved.
  Every other cast is unsupported at bind time, naming the two types. An identity is computed (a `CastExpr` of
  a type to itself), so a `GROUP BY` of it groups by the cast, as in DuckDB, and not by the bare column.
- **What answers more later.** CT2 answers checked casts to DECIMAL (two queries reach that refusal now), and CT3 the
  integer casts of DOUBLE and DECIMAL.

Update (2026-11-04, CT2): built. Queries 61 and 90 pass: 56 of the 99.

- **What it answers.** An integer or a DECIMAL cast to any DECIMAL is the executor's `CastExpr`, which
  `plan::IsExecutableCast` admits beside the exact widenings. It runs `CastToDecimal`, the conversion CASE values
  already used, so it rescales as DuckDB casts: rounded half away from zero where the scale shrinks, and failing with
  DuckDB's conversion error, naming the source column, on a value the DECIMAL cannot hold. A decimal literal folds
  into a constant with the same rounding.
- **What it does not.** A DOUBLE to DECIMAL stays unsupported: DuckDB's binary-to-decimal rounding is not
  reproduced. So does a constant that does not fit, which DuckDB fails to convert on any row (exit 4 here).
- **Join keys.** A key whose side is such a cast is no longer taken to have its column's domain, since rounding can
  merge values; only an exact widening is.
- **Shared sub-plans.** An expression's key now holds its full type, a DECIMAL's width and scale included, so two
  sub-plans that cast one column to different DECIMALs are no longer computed once. They were grouped since CT1,
  for exact widenings to different scales.

Update (2026-11-04, CT3): built, for integer sources too. No query passes from it alone: query 54, the one that
casts to an integer, also needs constructs of a later phase.

- **The casts.** `plan::IsExecutableCast` admits an integer type, a DECIMAL or a DOUBLE cast to any integer type.
  The new `exec::CastToInteger` runs it as DuckDB casts: an integer kept, a DECIMAL rounded half away from zero, a
  DOUBLE half to even. A decimal literal folds with the DECIMAL rounding.
- **Errors.** A value the type cannot hold fails with DuckDB's conversion error, which names the integer types by
  their physical names (INT16, INT32, INT64, INT128, UINT16) and a DOUBLE as DuckDB prints it
  (`exec::DuckDbDoubleText`).
- **Range of a DOUBLE.** A DOUBLE is checked against `[min, max + 1)` before rounding, as DuckDB checks it. A value
  that then rounds past the maximum fails, where DuckDB's answer depends on the platform (divergence D28).
- **Not covered.** DOUBLE to HUGEINT stays unsupported: DuckDB's HUGEINT reaches 2^127, antb1's 38 digits.

Update (2026-11-04, CT4): built. Query 21 passes: 57 of the 99.

- **Where it folds.** A quotient of two numbers, in a comparison, a `BETWEEN` bound or an `IN` list, folds where a
  constant integer expression already folded (`IsFoldableConstant`, `FoldConstant`). A number here is an integer or
  decimal literal, negated or not, or a constant integer expression.
- **The value.** It is the DOUBLE DuckDB computes: each side converted to a double by `plan::DuckDbDoubleOf`, then
  divided. It is written as a literal with an exponent, so that it reads back as that DOUBLE and is compared as one.
- **What stays refused.** A zero divisor, which DuckDB divides into an infinity. A quotient inside other arithmetic.

Update (2026-11-04, CT5): built, and phase 3 is complete. Query 72 passes: 58 of the 99.

- **Typing.** A DATE plus or minus days, or days plus a DATE, is a DATE (`ArithType`). The days are a SMALLINT,
  USMALLINT or INTEGER, as DuckDB's `+(DATE, INTEGER)` takes them; another number, or days minus a DATE, is DuckDB's
  bind error.
- **Execution.** The executor adds the days in 64 bits (`DateArith`). An infinite DATE stays itself, and a result
  that leaves INTEGER or lands on one of DuckDB's infinities fails with its `Date out of range`, as DuckDB adds them.
- **What stays unsupported.** A DATE minus a DATE, which DuckDB answers as a BIGINT of days, and TIMESTAMP arithmetic
  wait for a query that needs them. The `pending CT5` guard in `tests/slt/cases/joins/fact_pair.slt` is removed.

Update (2026-11-04, FN2): built as two rows of FN1's table, `round(DOUBLE)` and `round(DOUBLE, precision)`. Queries
2 and 78 pass: 60 of the 99. At scale factor 1, query 78 peaks at 665 MiB in the Debug build, under the 2 GiB limit.

- **The value.** It is computed as DuckDB's `RoundOperator` and `RoundOperatorPrecision` compute it: `std::round`,
  and at p digits `std::round(x * std::pow(10, p)) / std::pow(10, p)`. The value itself is kept where that result is
  not finite.
- **The precision.** It is a constant integer expression of at least 0.
- **What stays unsupported.** DuckDB's DECIMAL and integer overloads, a FLOAT column (D11) and a negative or
  computed precision. A new row field, `other_numbers_unsupported`, makes a number that no row of a function takes
  unsupported rather than a bind error.

Update (2026-11-04, FN3): built as one row of FN1's table that keeps its value's type. A new argument kind,
`kNumber`, takes any number. No query passes from it alone: the five that call abs need windows (phase 9).

- **The value.** It is computed as DuckDB's abs: `fabs` for a DOUBLE; the magnitude for an integer type, with
  DuckDB's `Overflow on abs(<min>)` at the type's minimum; the magnitude for a DECIMAL or HUGEINT, whose ranges are
  symmetric.
- **What stays unsupported.** A FLOAT column (D11).

Update (2026-11-04, FN4): built as four rows of FN1's table, `upper` and `lower` and DuckDB's aliases `ucase` and
`lcase`. Queries 24 and 99 pass.

- **The mapping.** DuckDB maps each codepoint to one codepoint by the simple case mapping of its bundled utf8proc.
  Arrow's `utf8_upper` and `utf8_lower` use the utf8proc that Arrow links, whose Unicode version differs: it maps 110
  codepoints differently, and the conda and static builds link different versions. So antb1 carries DuckDB's own
  table, `src/exec/unicode_case.inc`, written from the DuckDB CLI by `tools/unicode/case_tables.py`. A harness test
  compares every codepoint with the DuckDB library the tests link, so a DuckDB upgrade that changes a mapping fails
  it.
- **Bytes that are not UTF-8.** DuckDB cannot read them as VARCHAR. antb1 returns such a value unchanged, which
  extends divergence D15.

Update (2026-11-04, FN5): built as one row of FN1's table, which gains variadic rows: every argument of such a row is
a value of its first kind, from `min_args` on. Query 84 passes.

- **The value.** DuckDB's concat: the values in order, a NULL one skipped, so the result is never NULL.
- **What stays unsupported.** A value of a type other than VARCHAR, which DuckDB casts to VARCHAR (a new row field,
  `other_types_unsupported`, makes it unsupported rather than a bind error), and the `||` operator.

Update (2026-11-05, phase 5): the maintainer's decision. Phase 5 answers every form of grouping sets, not ROLLUP
alone: RU1, RU3 and RU4 widen, RU5 and RU6 are new, and RU2 takes the maintainer's design direction. RU1's ADR decides
the design in full and records the measurements below; RU2 measures its operator (the RU1 update below).

- **The forms.** ROLLUP, CUBE and GROUPING SETS as DuckDB accepts them: nested sets, composite elements such as
  `ROLLUP((a, b), c)`, plain keys and several clauses combined (the cross product of their set lists), the empty set
  `()` as a GROUP BY item or a GROUPING SETS element, and expressions, positions, aliases and constants as keys.
  - Duplicate sets stay, as in DuckDB: `ROLLUP(a, a)` emits the groups of `(a)` twice. RU3 meets them first, and with
    them DuckDB's limit of 65535 sets.
  - Where DuckDB raises an error the binder raises it too: more than 65535 sets, 64 or more GROUPING arguments, a
    GROUPING argument that is not a key, and GROUPING in WHERE or inside an aggregate.
  - The forms DuckDB does not parse, such as `ROLLUP ()`, `ROLLUP (a, ())` and `GROUP BY ALL, ROLLUP (a)`, become
    syntax errors (exit code 1) in RU1; today they exit 4.
- **Two levels (RU2).** Each set that no other set contains is aggregated once from the input, as a GROUP BY is today:
  each part's rows into a partial table, then the parts merged partition by partition. For ROLLUP and CUBE that is the
  finest set alone, the union of every set's keys. Every other set is merged from the merged groups of a set that
  contains it, all of them in one pass over those groups with one barrier, not as a chain of sets that each wait for
  the one before.
  - A GROUPING SETS list builds no table for a union of its keys that it does not list: `GROUPING SETS ((a), (b))`
    aggregates both of its sets from the input.
  - Sets merge where every call merges exactly: COUNT(*) and COUNT(x), integer and DECIMAL SUM and AVG (a 128-bit sum
    and a count), and MIN and MAX of types other than DOUBLE, with no DOUBLE key. The aggregates of the nine queries
    that use ROLLUP all merge exactly.
  - Otherwise each set is aggregated from the input rows into a table of its own, as DuckDB does: COUNT(DISTINCT)
    does not merge from finer groups, and a DOUBLE sum, the sign of a zero and the first spelling of a DOUBLE key
    depend on the order of the merge.
  - The parts' partial groups are no source for the other sets: a part of 128Ki rows barely reduces fine keys, so each
    set would then merge about as many partial groups as there are input rows.
- **Measured** on synthetic data: 20 million rows, ROLLUP of 4 and 8 keys over five key profiles, from a finest set of
  10 thousand groups to one nearly as large as the input. Each figure is the time against the finest set alone.
  - A local prototype on the engine's GroupAggregateOperator, one thread:

    | Every other set ... | Time |
    | --- | --- |
    | merged from the finest set's groups, each from the next finer set | 0.99 to 1.77 times |
    | merged from the finest set's groups, each from the finest set | 1.00 to 2.61 times |
    | aggregated from the input rows, one table per set | 1.25 to 4.01 times |
    | merged from each part's partial groups | 1.08 to 4.14 times |
    | from the input rows copied once per set with a set id (the survey's "hidden set id"; rejected) | 1.81 to 6.47 times |

  - DuckDB 1.5.6 in SQL, each set re-aggregated by a parallel aggregation of its own over a materialized set, against
    DuckDB's one-pass operator:
    - At one thread, each set from the next finer set took 1.00 to 2.13 times, each from the finest set 1.02 to 3.31,
      and the operator 1.35 to 3.18.
    - At 14 threads, where the finest set reduces the input, each set from the finest set took 1.07 and 1.11 times
      against the operator's 2.32 and 1.45.
    - Where the finest set barely reduces the input, each set from the finest set took 1.35, 2.24 and 4.36 times
      against the operator's 1.34, 2.03 and 4.34. Merging a set from about as many groups as there are input rows is
      about as much work as aggregating it from the rows; only a smaller source saves. The chain, each set from the
      next finer one, took 1.65, 2.63 and 3.62: it lost on two of the three and won on the eight-key profile.
- **PF11.** The finest set's merged groups are partitioned by the hash of all its keys, so one group of a coarser set
  lies in many partitions and its merge needs a second exchange. PF11 partitions the finest set by a key prefix that
  most sets share instead, such as a ROLLUP's leading keys with enough distinct values. The sets that contain the
  prefix then merge inside each partition, in a chain with nothing between its steps; the rest, at least `()`, merge
  each partition's few rows once every partition finishes. It is pulled in front of a grouping-sets PR when the budget
  gate fires on it or a profile shows the exchange.
- **CUBE (RU6).** One pass fills every merged set's table at once, and CUBE has 2^n - 1 of them. RU6 merges its sets
  from the finest set in batches that fit the memory budget, one pass and one barrier per batch, each batch emitted
  before the next. The fallback, one table per set fed from the input, holds them all, up to the memory limit.
- **PF6** now names any grouping-sets node, groups by ADR 0032's condition 3 over the union of the sets, and takes AVG
  as a (SUM, COUNT) partial. As written it could not help RU3, whose queries 18 and 22 average only.
- **docs/sql-subset.md** no longer says that queries 5 and 80 need concat, which FN5 built, and it lists how the
  parser refuses grouping sets today: `GROUP BY a, GROUPING SETS (...)` is a syntax error (exit code 1), which RU1
  makes exit code 4.

Update (2026-11-05, AG1): built. An integer AVG divides its exact 128-bit sum by the count as DuckDB does, so it is
DuckDB's to the bit on each platform. No query passes from it alone.

- **The division** (`DuckDbIntegerAverage`, DuckDB's DECIMAL average at scale 0): a SMALLINT's sum as an int64,
  divided in double; any other integer's sum as a long double from its two 64-bit halves, divided by the count in long
  double, then rounded to DOUBLE. DuckDB averages a USMALLINT as a BIGINT. Before, antb1 divided the exact quotient
  and remainder separately, within about one ulp of the mean, which differs past 2^53: three BIGINT values of 2^53 + 1
  now average to 2^53 + 2 in both engines on Apple silicon, where long double is double; an 80-bit long double gives
  2^53.
- **The generator** now compares an integer AVG in correlated blocks, where ADR 0023 allowed only a DECIMAL one. A
  DOUBLE AVG stays out: each engine adds its values in its own order.

Update (2026-11-05, AG2): built as DuckDB's variance family, not `stddev_samp` alone: `stddev_samp`, `stddev_pop`,
`var_samp` and `var_pop`, and the aliases `stddev` and `variance`. Queries 17 and 39 pass: 65 of the 99.

- **The value.** DuckDB's STDDevBaseOperation, operation for operation: each value cast to DOUBLE as DuckDB casts it,
  a running count, mean and sum of squared deviations (Welford's update), partial states combined by Chan's formula,
  and DuckDB's finalization: NULL over no values, and over one for the sample forms; 0 over one for the population
  forms; DuckDB's out-of-range error for a result that is not finite.
- **Order.** The result depends on the order of the additions, as a DOUBLE SUM's does. antb1 merges in part order
  and never routes a part's rows unaggregated, so its result is the same for any number of threads. The oracle
  compares it with the DOUBLE tolerance, since DuckDB's parallel merge order differs.
- **Names.** Each spelling is a kind of its own in the parser, so a result is named as written (`stddev(x)`), and an
  alias binds to its target.
- **What stays unsupported.** `DISTINCT`, as for every aggregate but COUNT. The generator writes the family as select
  items over integer and DECIMAL columns, from a stream of its own, and two metamorphic relations hold for it.

Update (2026-11-05, AG3): built. No query passes from it alone: the five that use it need later items too, and
docs/sql-subset.md's table no longer lists it for them (nor, for query 54, the DOUBLE-to-integer cast and round that
CT3 and FN2 built).

- **The plan.** A GroupAggregate of every select-list column, without calls, between the block's Project and its
  Sort, so it removes repeated rows of the select list after HAVING and before ORDER BY and LIMIT, in any block.
  Every item is a key of its own, so a repeated item keeps its column; over a global aggregate's one row it is left
  out. Being an ordinary GROUP BY, it compares as one and runs on the parallel operators already built.
- **ORDER BY.** It takes a select item: a position, an alias, or an item written again. DuckDB orders by any other
  value through `first()` of each distinct row, which depends on the order of the rows, so antb1 refuses it with exit
  code 4. `DISTINCT ON (...)` is unsupported too.
- **Tests.** The generator writes DISTINCT on the outer block from a stream of its own, ordering only by aliases and
  positions then, and three metamorphic relations hold for it.

Update (2026-11-05, RU1): built, with [ADR 0038](0038-grouping-sets.md), which decides the grouping sets' semantics,
plan node and two-level execution and records the measurements of the phase 5 update. The measurement on the engine's
parallel operator comes with RU2, as an update of ADR 0038, not in RU1, which builds no operator.

- **The grammar.** Every form DuckDB parses, kept whole in `SelectStatement::grouping`, refused by the binder at its
  keyword or parenthesis with exit code 4 naming RU3, RU5 or RU6; GROUPING() and GROUPING_ID() name RU4. DuckDB's
  syntax errors are antb1's: `ROLLUP ()`, `()` inside ROLLUP or CUBE, `GROUPING SETS ()`, a list after
  `GROUP BY ALL`. `rollup` and `cube` stay names before anything but `(`, which repairs the round trip of
  `GROUP BY (cube)`; a later `GROUPING SETS` item is no longer a syntax error.
- **Tests.** `.slt` records under `pending RU3` to `pending RU6`, and the generator's four new Features wait in
  `kGeneratorPending` for those items.

Update (2026-11-05, RU2): built. `GroupingSetsNode` is in every pass that walks a plan. `GroupingSetsOperator` and
`PartGroupingSetsOperator` run it in ADR 0038's two levels, with one table per set for calls that do not merge
exactly. No SQL binds to the node before RU3, so no query passes from it alone.

- **The second level** merges each set either from per-partition tables or straight from the root's, chosen per set
  by how much the root's largest partition reduces. ADR 0038's RU2 update has the measurements: at 20 million rows
  on 14 threads, two levels cost 1.08 to 1.20 times the finest set alone where it reduces the input, against 1.42 to
  2.37 for one table per set, and the two are within 5 % where it does not.
- **Tests.** Plan-level tests cover the node in every visitor. Exec tests check both operators against every set's
  GROUP BY (ROLLUP, CUBE, duplicates, two roots, the empty set over no input, the fallback), at 1 and 4 threads,
  with every set's errors raised before the first row.

Update (2026-11-05, RU3): built. `GROUP BY ROLLUP` binds to ADR 0038's `GroupingSetsNode` in every form: keys and
composites, several clauses (their cross product, the earlier clause varying slowest), duplicate sets kept, and DuckDB's
limit of 65535 sets. Queries 5, 18, 22 and 80 pass; 69 of the 99 do.

- **Refused:** a constant in a ROLLUP, which DuckDB groups by and shows NULL where rolled up (exit code 4).
- **A divergence, kept out of the generator:** DuckDB keeps two spellings of one column in a grouping list as two
  grouping expressions, each NULL in its own sets, so its HAVING can read a different one than its select list; antb1
  groups by one key, as its plain GROUP BY does (docs/sql-subset.md).
- **Tests.** `.slt` records over the star schema, the binder's sets and errors, the generator's ROLLUP stream (a salted
  stream of its own, so no other query of a seed changes), and three metamorphic relations: ROLLUP is the union of
  its sets' GROUP BYs, its empty set over no rows is the ungrouped aggregate, and its rows do not depend on the batch
  size or the split.
- **The harness** pairs the rows of a rowsort block with R columns within the tolerance when their text order separates
  them (a last-digit difference of a DOUBLE ahead of the other cells), and the generator keeps the variance family out
  of a SELECT DISTINCT's list (two values a last digit apart are two rows in one engine and one in the other): both
  failed rare seeds of the variance family before RU3, which made them more frequent.

Update (2026-11-05, RU4): built. `GROUPING()` and `GROUPING_ID()` are columns of ADR 0038's `GroupingSetsNode`
(a GROUPING call per distinct argument list; over a plain GROUP BY the node has one set of every key), in the select
list, HAVING, ORDER BY and expressions there, with DuckDB's errors (no GROUP BY, an argument that is no key as an
expression, WHERE, inside an aggregate, 64 or more arguments). No query passes from it alone: 70 and 86, which call it,
also need window functions. The generator selects GROUPING() of a grouped query's keys from the ROLLUP's stream, and two
metamorphic relations check it: HAVING on its value picks one set's own GROUP BY, and it is 0 over a plain GROUP BY.

Update (2026-11-05, RU5): built. GROUPING SETS (its elements' sets one after another, a nested ROLLUP's in place,
nested lists included), a composite `(a, b)` as a GROUP BY item and the empty set `()` bind as DuckDB expands them;
clauses still combine as a cross product, duplicates stay, and the 65535-set limit holds. A single set of every key is a
plain GroupAggregate, as DuckDB plans it; `GROUP BY ()` alone keeps the GroupingSets node, whose empty set has its row
even over no input. A constant anywhere in grouping-set syntax is refused (exit code 4). No query derived from TPC-DS
uses these forms. The generator writes GROUPING SETS from the grouping-set stream (the set of every key first, each key
spelled the same everywhere), and four metamorphic relations check them: written-out ROLLUP sets are the ROLLUP, a list
of sets is the union of their GROUP BYs, and `()` is the ungrouped aggregate over rows and over none.

Update (2026-11-05, RU6): built, and with it phase 5. GROUP BY CUBE binds as DuckDB expands it (every subset of its
elements, depth first; a composite one element; duplicates kept; 16 elements past the 65535 sets), nested and in a cross
product like the other forms. The parallel operator merges the sets other than the roots in batches that fit half of
the memory budget's free bytes by the probe's estimate of their groups, each batch emitted before the next is built
(ADR 0038's RU6 update); without a limit it is one batch, as before. No query derived from TPC-DS uses CUBE. The
generator writes CUBE from the grouping-set stream, and two metamorphic relations check it: CUBE is its GROUPING SETS
written out, and CUBE of one key is its ROLLUP.

Update (2026-11-06, phase 6): the maintainer's decisions, with [ADR 0039](0039-set-operations.md), which decides the
set operations' semantics, plan node and operator ahead of the code and replaces ADR 0036's X4 sketch.

- **One node.** Each maximal tree of UNION [DISTINCT], INTERSECT [ALL] and EXCEPT [ALL] is one n-ary plan node,
  answered with one hash table keyed on every column. The inputs that can start a row insert, the others look up, and
  a formula over a bit or a count per input picks the rows. No join is involved, so the phase needs no OJ5, and no
  GroupAggregate, so no rule written for one applies to it.
- **UNION ALL stays ADR 0036's,** a pass-through node and operator of its own. It is not fused into the new node, an
  option ADR 0039 recommends against, and no plan holds a UnionAll that the query does not write.
- **The items.**
  - X4a widens to the full grammar and parenthesized branches, which X4a itself answers for UNION ALL.
  - X4s is new: the node and a serial operator, with no SQL, as ADR 0036's X1 and RU2 were.
  - X4c and X4d also answer INTERSECT ALL and EXCEPT ALL, which the operator counts from X4s on.
  - X4p and PF12 to PF15 are new guards.
  - The queries each item completes do not change: the ratchet reaches 73 with X4d.
- **PF5 no longer comes before X4b.** The node is keyed and refused at the top, and nothing below it is collected, so
  no X4 item makes a result topped by a union or a set operation shareable (the X7a update's phase 6 note).
- **X5 narrows** to the tail of an outermost compound and a second tail after a parenthesized query that has its own:
  X4a answers a parenthesized branch's own WITH or tail.

Update (2026-11-06, X4a): built. UNION, INTERSECT and EXCEPT, with ALL or DISTINCT, parse into the flat list, each
branch with its operator, and `sql::SetOperationTree` gives DuckDB's tree (checked against its parser on synthetic
SQL). UNION ALL answers parenthesized branches; the binder refuses the other operators with exit code 4 naming X4b,
X4c or X4d. The maintainer narrowed the item at its start: a compound's own tail stays X5 at any depth, so X4a answers
a parenthesized branch's own WITH list and a parenthesized block's own tail, not a parenthesized compound's (ADR
0039's X4a update). No query passes from it alone: Q87 now stops at EXCEPT.

Update (2026-11-06, X4s): built. `plan::SetOperationNode` and the serial `exec::SetOperationOperator`, reached only
through hand-built plans, as X1 and RU2 were; no query's plan or answer changes, and the ratchet stays at 69. ADR
0039's X4s update records the details and the micro benchmark against ADR 0036's sketch.

Update (2026-11-06, X4b): built. UNION [DISTINCT] binds alone or next to UNION ALL in any nesting, each maximal region
of UNION as one `SetOperation` node, its types folded along DuckDB's tree. Q75 passes, so the ratchet is at 70. The
parser now counts each change of operator in a compound against the depth limit, since the tree nests there (ADR
0039's X4b update). Q36 and Q49 now need only phase 9's window functions.

Update (2026-11-07, X4c): built. INTERSECT and INTERSECT ALL bind tighter than UNION, in the same regions, a run of
INTERSECT typed as DuckDB's binary nodes. Q8 and Q38 pass, so the ratchet is at 72. Both stay far inside the SF 1
budget (ADR 0039's X4c update), so PF12 and PF13 stay guards. Q14 now needs only SQ3, and Q87 only X4d.

Update (2026-11-07, X4d): built, and with it phase 6. EXCEPT and EXCEPT ALL answer at UNION's level, so every tree of
UNION, INTERSECT and EXCEPT, ALL or not, is answered, and no set operator is refused. Q87 passes, so the ratchet is at
73, as phase 6 planned. X4p and PF12 to PF15 stay guards: no query of the phase misses the SF 1 budget (ADR 0039's
X4c and X4d updates). ADR 0036's X4 keeps `BY NAME` and non-SELECT branches, and X5 and X6 stay as they were.

Update (2026-11-07, OJ1): built, and with it phase 7 begins. `plan::JoinKindTraits` (`join_kind.h`) gives each join kind
one row of properties: the columns it outputs, the rows it pads, filters or drops, its keys and residuals, the side it
may build on. `Traits(JoinKind)` is an exhaustive switch, so OJ2's FULL kind does not compile without its row. The rules
that told kinds apart by listing them now read the table: the binder's LEFT JOIN unit (where a WHERE or an ON conjunct
may move, and its row floor, which never named the join kind), the optimizer's build side, aggregate placement, the
physical planner's dynamic filters and the hash join. The switches that dispatch a per-kind algorithm (the operator's
output paths, unnesting) stay switches, which the compiler checks. No plan or answer changes; a property test of the
operator holds each kind to its row.

Update (2026-11-07, OJ2): built. `JoinKind::kFull` and its operator: the probe runs as a left join's and marks the
build rows it matches, and the build rows no mark selects come out after the probe, padded on the left. Over a part
pipeline they come from ADR 0026's sink, after the parts' rows in part order; over a serial probe, from the probe
itself. ADR 0022's OJ2 update records the design. No SQL reaches the kind before OJ3, so no query changes and the
ratchet stays at 73. OJ1's table took the kind as one row: the dynamic filters, aggregate placement and the
empty-build shortcut refuse it through their traits. What needed code: the operator, its sink, the planner's serial
fallback, the estimates, the kind's name, and the refusals of a left build and of a FULL dependent join.

Update (2026-11-07, OJ3): built. `FULL [OUTER] JOIN ... ON` binds to OJ2's kind as a LEFT JOIN binds to its own: one
fixed unit of its block, whose kind's row in OJ1's table decides where a condition goes. So every ON conjunct over one
input stays a residual, and every WHERE conjunct over either input stays above the join. One rule needed code: the ON of
an inner join before the unit in FROM order is a condition of a join inside the unit's left input, so it binds there
although the FULL JOIN pads that input, and a conjunct of it that would bind above every join of the block (a subquery,
an outer reference, a comma sibling) exits 4. Q97 passes, so the ratchet is at 74. At SF 1, Q97 takes 1.5 s in the Debug
build and 4.5 s under ASan, and peaks at 56 MiB; its ASan shard (8 of 8) takes 71 s. Q51 now needs only phase 9's
windows. RIGHT JOIN stays exit code 4, since no query of the 99 needs it.
A subquery condition in an inner ON inside a FULL JOIN's left input exits 4 although DuckDB answers it; it is a
candidate for phase 8, which would place its semi join inside that input. The other two refusals match DuckDB's.

Update (2026-11-07, OJ4): [ADR 0040](0040-nested-loop-joins.md) designs it. The maintainer widened OJ4 from Q77's cross
product to every join without an equality key, inner, LEFT and FULL, run as a nested loop whose conditions are
residuals. The join-order cost search places cross products. OJ4 splits into OJ4a (the executor), OJ4b (inner joins
in the binder and the join order; Q77) and OJ4c (LEFT and FULL JOINs).

Update (2026-11-08, OJ4b): built. A join graph no key connects is answered: each key-connected part is ordered as before,
keyed joins only, and the parts are crossed left-deep, each cross step an inner join without keys (OJ4a's nested loop),
its residuals the conditions between the parts. Q77 passes, so the ratchet is at 75. At SF 1 it takes 0.83 s in the
Debug build and 2.2 s under ASan, peaks at 5.1 MiB, and its ASan shard (3 of 8) takes 37 s. Crossing inside the cost
search, as ADR 0040 first had it, made Q74 run out of memory at SF 1, because the estimates of its CTE references
cannot tell a keyed join from a cross. ADR 0040's OJ4b update records the rule that replaced it, and two estimate
items outside OJ4: filters on GROUP BY keys pushed below the grouping, and a domain for a sub-plan's GROUP BY keys.

Update (2026-11-08, OJ4c): built, and with it OJ4: a LEFT or FULL JOIN without an equality key is a nested loop of its
unit (ADR 0040's OJ4c update). No query of the 99 changes, so the ratchet stays at 75. OJ5 (NULL-equal keys, IS [NOT]
DISTINCT FROM) is phase 7's last item.

Update (2026-11-08, OJ5): the maintainer split OJ5 in two and scoped it. OJ5a puts NULL-equal keys in the executor, with
no SQL. OJ5b adds `IS [NOT] DISTINCT FROM` and the keys it makes: inner, LEFT and FULL joins, and correlated
subqueries through ADR 0023's Path 1 and Path 2. DOUBLE and BOOLEAN keys stay out: such a comparison is a predicate,
and between two relations a residual. No ADR of its own: the design is recorded in dated updates of ADR 0022 and, with
OJ5b, ADR 0023.

Update (2026-11-08, OJ5a): built (ADR 0022's OJ5a update). No SQL reaches the keys yet, so no query changes and the
ratchet stays at 75.

Update (2026-11-08, OJ5b): built, and with it OJ5 and phase 7. `x IS [NOT] DISTINCT FROM y` parses at the comparisons'
level, either side an expression or `NULL`, and is never NULL; NaN is not distinct from NaN, as in DuckDB. A constant
side lowers to `IS [NOT] NULL` or to `=` or `<>` with an `IS NULL`; two values bind as two new predicate kinds, which
the filter evaluates. Between two relations `IS NOT DISTINCT FROM` is a NULL-equal key (ADR 0022's OJ5b update), and a
correlation through it decorrelates in both of ADR 0023's paths (its OJ5b update). No query of the 99 changes, so the
ratchet stays at 75. Phase 9's window ADR may now weigh whole-partition aggregates joined back on NULL-equal keys.

Update (2026-11-10, phase 8): the maintainer's decisions, with [ADR 0041](0041-subqueries-and-decorrelation.md), which
designs the subqueries ahead of the code, extends ADR 0022 and ADR 0023, and adds a phase 10 after the window
functions. Phase 8's rows are planned again, and the ids change:

- **The order.** SQ4a, SQ1, SQ2, SQ7, SQ0, SQ5 and SQ6, then SQ8. The uncorrelated items come first: they are
  independent, carry little risk and complete five queries before the riskiest change. SQ7's mark needs neither
  correlation nor the unnesting framework, and its audit of the join-kind traits then serves SQ8. SQ0 comes before any
  correlated widening, so that its consumer proof exists before a correlated value reaches a new placement.
- **The ids.**
  - SQ3 goes, absorbed into SQ4a: its one-row proof through CTE and derived-table references would have answered Q14
    only, and Q58's subqueries are not aggregates. Q14, which the X4c update left needing only SQ3, waits for SQ4a.
  - SQ4 splits. SQ4a answers uncorrelated scalar subqueries that are not aggregates through a single-value aggregate
    under the one-row join, not through a single join; the single join, for correlated ones, is phase 10's SQ4b.
  - SQ0 is new: a refactor of ADR 0023's unnesting into one rule table, which changes no answer and no plan of a
    shape answered today.
  - SQ1 and SQ2 widen to every clause in which DuckDB answers an uncorrelated value, conditions in SQ1 and values in
    SQ2, except a LEFT or FULL JOIN's ON and a grouping-set element (ADR 0041's decision 8). LIMIT and OFFSET given
    by a subquery, and a subquery as the whole of an aggregate's argument, wait for general features that no item
    plans yet (ADR 0041's open decisions). SQ1 takes the OJ3 update's candidate, a subquery condition in an inner ON
    inside a FULL JOIN's left input.
  - SQ5 and SQ6 may be one PR or two. If they split, SQ6 lands first, since SQ5's correlated aggregates of any kind
    with any select item need its LEFT join back.
- **The queries.** SQ4a completes Q58, Q14 and Q54, and the ratchet goes from 75 to 78; Q54 because the bounds of its
  BETWEEN are the subqueries themselves, which SQ4a's split of a BETWEEN answers. SQ1 completes none. SQ2 completes Q9
  (79), SQ7 Q45 (80), SQ0 none, SQ5 and SQ6 Q6 and Q41 (82), and SQ8 Q10 and Q35 (84), the figure the Consequences
  give for the end of phase 8. None of the nine needs a single join, the domain D or a keyless join (ADR 0041's
  context).
- **Phase 10, full decorrelation.** Neumann's top-down unnesting is built in full, as a phase of its own after phase 9.
  Every phase 8 item is designed as a subset of it, with the same rule table, join kinds, traits and empty values, so
  that phase 10 adds rules, kinds and a second terminal step, the domain D, and reworks nothing. Its ids are SQ4b and
  SQ9 to SQ17. They name items, not a build order, which is set when phase 10 is planned. It completes none of the
  99: its measure is DuckDB's answers to general SQL, and the windows stay the last phase that completes queries
  (decision 4's update).
- **Full DuckDB coverage follows phase 10.** Its items have no ids until they are planned, and their shapes exit 4
  until then: subqueries in the ON of a LEFT or FULL JOIN, the quantified comparisons other than `= ANY`, `= SOME`
  and `<> ALL`, LATERAL, BOOLEAN values (IN and EXISTS as select items included), a deparser in DuckDB's style for
  the names of subquery items, DOUBLE join keys with a rule for NaN, row values, LIST types and recursive CTEs inside
  subqueries.
- **The guards** (ADR 0041's decision 26).
  - PF16 is new. Today a one-row join switches off late materialization and top-N part pruning in its probe
    pipeline. Its value is known before the probe starts, since builds come first, so a constant would keep both and
    could become a dynamic scan filter. SQ1 and SQ2 put values into every condition and select list, so they measure
    it.
  - PF4 is measured in SQ2 on Q9 and pulled in only if the budget gate fires.
  - PF7 now covers mark joins: ADR 0029's D0 rule generalizes to them, since a mark acts on each left row alone, but
    never into a padded input.
  - PF3 stays a guard: SQ0's consumer proof is its analysis restricted to the joins the unnesting makes, so
    user-written LEFT JOINs keep their plans.
- **The budget.** Each PR that completes a query gives its SF 1 numbers (decision 5), and `pixi run asan-tpc-sf1` runs
  before SQ4a (Q14) and SQ2 (Q9) merge, the two of the nine likeliest to press on the budget.
- **Open** (ADR 0041's open decisions): phase 10's build order, and whether the closing items CL1 and CL2, and with
  CL2 this ADR's acceptance, wait for phase 10.

Update (2026-11-10, SQ4a): built, and with it phase 8 begins (ADR 0041's SQ4a update). Uncorrelated scalar subqueries of
any shape are values through the single-value aggregate, an uncorrelated EXISTS is COUNT(*) over `LIMIT 1` of its block,
a BETWEEN with a subquery bound is its two comparisons, and a set operation is the query of either; correlated
subqueries are answered as before. Q14, Q54 and Q58 pass, so the ratchet is at 78. They stay far inside the SF 1
budget, so PF7 and PF16 stay guards. On Apple silicon, antb1 answers them at SF 1 in 7.0 s, 0.58 s and 0.67 s in the
Debug build and in 20.8 s, 1.4 s and 1.8 s under AddressSanitizer, and they peak at 10.2, 3.9 and 7.8 MiB. Their shards
(2, 5 and 6 of 8) take 94 s, 58 s and 45 s under AddressSanitizer here, against an inner timeout of 870 s. At the ratio
of the latest nightly `asan-tpc-sf1` run to the local times of its shards (about 3.9x), shard 2 comes to about 370 s,
43% of the timeout. At the slowest ratio seen (5.9x, a PR leg that ran eight jobs on four cores), it would be 557 s,
above the gate's 60% (522 s): shard 2 is the one to watch, and CL1's rebalancing is the remedy if a nightly run crosses
the gate. `pixi run asan-tpc-sf1` stops at test discovery on macOS, so the shards ran from its build tree directly
here, and the task's first run is the nightly's. That run (2026-11-10) took 376 s for shard 2, 43% of the timeout,
and 93 s for Q14 itself.

Update (2026-11-10, SQ1a): SQ1 is two PRs at the maintainer's request (ADR 0041's SQ1a update), after a fix that makes
HAVING filter before the select list is computed (#345). SQ1a, built, answers uncorrelated values anywhere in the
conditions of WHERE and of an inner ON, and with them the OJ3 update's candidate: uncorrelated IN, NOT IN and EXISTS
conditions and values in an inner ON inside a FULL JOIN's left input, which filter that input in a slot of its own.
No query completes, and the ratchet stays at 78; of the queries that wait on phase 8, Q6 now exits 4 at its correlated
value inside arithmetic (SQ5), and Q10 and Q35 at their correlated EXISTS under OR (SQ8). One passing query's plan
changes, Q54's, whose BETWEEN bounds now both join before their two comparisons filter. PF16 stays a guard: SQ4a's
shapes keep their counters. SQ1b, values in HAVING with decision 23's outer aggregates, follows.

Update (2026-11-10, SQ1b): SQ1b, built, answers uncorrelated values anywhere in a HAVING condition and makes decision
23's SQ1 row (ADR 0041's SQ1b update), which completes SQ1. No query completes, the ratchet stays at 78, and no TPC-H
or TPC-DS plan changes. SQ2, values in the select list (Q9), is next.

Update (2026-11-11, SQ2a): SQ2 is two PRs at the maintainer's request (ADR 0041's SQ2a update). SQ2a, built, answers
uncorrelated values in the select items and ORDER BY of a block that neither groups nor aggregates, and completes Q9:
the ratchet is at 79. No other TPC-H or TPC-DS plan changes. On Apple silicon antb1 answers Q9 at SF 1 in 3.4 s in the
release build, 4.8 s in the Debug build and 9.5 s under AddressSanitizer, and it peaks at 9.8 MiB, far inside the
budget, so PF4 stays conditional although Q9's values are fifteen scans of one table. Shard 8 of 8, which holds Q9,
took 87 s under AddressSanitizer here: about 340 s at the 3.9x ratio of the nightly run to local times, 39% of the
870-second inner timeout, and 513 s at the slowest ratio seen (5.9x), below the gate's 522 s. PF16 stays a guard (ADR
0041's SQ2a update). SQ2b, values in the blocks that aggregate with decision 23's select-list half, follows.

Update (2026-11-11, SQ2b): SQ2b, built, answers uncorrelated values in the blocks that aggregate and makes decision 23's
select-list half (ADR 0041's SQ2b update), which completes SQ2. No query completes, the ratchet stays at 79, and no
TPC-H or TPC-DS plan changes. SQ7, IN in any condition (Q45), is next.

Update (2026-11-12, SQ7a): SQ7 is two PRs at the maintainer's request (ADR 0041's SQ7a update). SQ7a, built, answers
uncorrelated IN and NOT IN under OR, NOT and CASE through a null-aware mark join, and completes Q45: the ratchet is at
80. No other TPC-H or TPC-DS plan changes. On Apple silicon antb1 answers Q45 at SF 1 in 0.10 s in the release
build (26 ms inside the engine on 14 threads) and 0.16 s in the Debug build, and it peaks at 8.1 MB; shard 6 of 8,
which holds it, takes 43 s under AddressSanitizer here. SQ7b, the IN forms, follows.

Update (2026-11-13, SQ7b): SQ7b, built, answers `= ANY`, `= SOME` and `<> ALL`, NOTs over an IN conjunct, constant and
value probes and IN over a set operation, and makes decision 23's SQ7 row DuckDB's bind error (ADR 0041's SQ7b
update), which completes SQ7. No query completes, the ratchet stays at 80, and no TPC-H or TPC-DS plan changes. SQ0,
the unnesting framework, is next.

Update (2026-11-13, SQ0): SQ0, built, replaces ADR 0023's Path 1 and Path 2 with one rule table and lands the consumer
proof, deciding nothing yet (ADR 0041's SQ0 update). No answer, plan or refusal message changes, no query completes,
the ratchet stays at 80, and no TPC-H or TPC-DS plan changes. SQ5 and SQ6, correlated values and the LEFT join back,
follow.

Update (2026-11-13, SQ6): SQ5 and SQ6 split, SQ6 first, as the plan above allows. SQ6, built, joins a correlated static
aggregate of any kind back LEFT with its empty values where the consumer proof fails (ADR 0041's SQ6 update); it
completes Q41, and the ratchet goes from 80 to 81. Q41 is the only TPC-H or TPC-DS plan that changes. SQ5 is next.

Update (2026-11-13, SQ5a): SQ5 splits again, at the maintainer's request: SQ5a answers correlated values in conditions
and completes Q6, and the ratchet goes from 81 to 82; SQ5b answers them in select items, ORDER BY, GROUP BY keys and
aggregate arguments and completes no query (ADR 0041's SQ5a update). Q6 is the only TPC-H or TPC-DS plan that changes.

Update (2026-11-14, SQ5b): SQ5b, built, answers correlated values in select items, ORDER BY, GROUP BY keys and
aggregate arguments (ADR 0041's SQ5b update). As planned, it completes no query: the ratchet stays at 82, and no TPC-H
or TPC-DS plan changes.

Update (2026-11-17, SQ8a and SQ8b): SQ8a, built in #374, answers keyed correlated EXISTS under OR, NOT and CASE
through a two-valued mark, in the placements already open to correlated values. It completes Q10 and Q35, bringing
the ratchet to 84. SQ8b, built in #378, extends those EXISTS blocks with GROUP BY, HAVING, DISTINCT, static aggregates,
LIMIT and OFFSET. Grouping carries the correlation representatives, OFFSET counts surviving rows per binding, and
static aggregates retain their empty-input row unless HAVING rejects it. A single empty grouping set, GROUP BY (),
uses the static rule; grouping sets that mix it with other sets remain SQ16. SQ8b completes no additional query, so
the ratchet stays at 84.

Update (2026-11-18, SQ8c): two changes complete SQ8. The first adds keyed correlated IN/NOT IN conjuncts,
including NULL and empty-set behavior, grouping, HAVING and static aggregates. The second admits nested
correlated predicates whose containing conjunct also reads its enclosing block, and independent membership
sets whose conjunct probe reads only that enclosing block. No additional query is completed, so the ratchet
stays at 84. Keyless correlations, correlation above the enclosing aggregation, and other
phase 10 shapes retain their existing roadmap items.

Update (2026-11-18, phase 9): [ADR 0043](0043-window-functions.md), requested ahead of implementation, replaces
the phase 9 placeholder with W1-W4. Phase 8 is complete after SQ8c's membership and nested-predicate changes; the
ratchet remains at 84. The new ADR is a separate documentation commit and must merge before W1 implementation.

- **Query completion.** W1 changes the canary and prepares the frontend, completing no query. W2 answers unordered
  whole-partition windows and completes six queries, bringing the ratchet to 90. W3 adds RANK and completes eight,
  bringing it to 98. W4 adds the running ROWS frame and completes Q51, bringing it to 99. Each count is a future
  ratchet step, conditional on the existing oracle and SF 1 budget gates; this design changes no pass status.
- **The canary.** W1 replaces `kWindowFunctions` with `kRecursiveCte`, using genuinely recursive, bounded queries
  over synthetic fixtures in every pending-canary path. The marker remains unsupported and never generated.
  The current canary stays in place until that implementation.
- **Beyond the 99.** ADR 0043 contains the complete W5-W13 backlog, including general features needed by Standard
  SQL windows, advanced standard features whose designs are deferred, and separately identified optional dialect
  extensions. Those items complete no additional query of this workload. They are not a second prerequisite for
  phase 10 as a whole; SQ14 specifically waits for W5's ROW_NUMBER, and SQ17 for the window core and W10b's FILTER.
  W11g records SQ17's integration obligations rather than adding another prerequisite to it. Their detailed
  dependencies and completion criteria stay in ADR 0043.
- **Existing decisions.** The ordered phase boundary, data policy, ratchet, budget gates and open decision about
  CL1/CL2 remain. No existing ADR changes status.

Update (2026-11-26, phase 10). With W1-W4 built and the ratchet at 99, the table now gives the implementation
order. SQ9 starts with a keyed domain and then covers the keyless case. SQ4b follows as an independent change.
The two items with window prerequisites come last. At every step, including each part of SQ9, compare existing
query plans before and after the change. Benchmark every query whose logical or physical plan changes and fix
confirmed regressions before merge. The rationale and benchmark procedure are in
[ADR 0041](0041-subqueries-and-decorrelation.md#phase-10-build-order-and-benchmarks).

Update (2026-11-29, phase 10 progress). SQ4b and the planned SQ10 slices are built. SQ9 covers scalar
aggregate predicates with keyed and keyless domains. The general domain work stays open. SQ11 is next, followed
by SQ12 and SQ13. The [implementation record](0041-subqueries-and-decorrelation.md#implementation-status-after-sq10)
lists the merged SQ10 slices and the scope of the next step.

## Alternatives considered

- **The features that complete the most queries first.** Rejected by the maintainer: the aim is all 99, and a layer
  whose rules others reuse (NULL typing, casts) comes first however few queries it completes.
- **Window functions in parallel with phases 2 to 8**, since they are the longest chain. Rejected by the maintainer:
  windows are designed as a generic engine part once the layers they rest on exist, and their scope is decided then.
- **One ADR per phase.** Rejected: the ids need one home, while each feature's design belongs to the ADR that
  deferred it (0004, 0012, 0021, 0022, 0023, 0036) or to a new one for grouping sets and for windows. Update
  (2026-11-06, phase 6): set operations other than UNION ALL got a new one too, [ADR 0039](0039-set-operations.md).
  Update (2026-11-10, phase 8): so did subqueries, [ADR 0041](0041-subqueries-and-decorrelation.md), which extends
  ADR 0022 and ADR 0023 and also plans phase 10.

This workload is derived from the TPC-DS Benchmark and is not comparable to published TPC-DS Benchmark results, as
this implementation does not comply with all requirements of the TPC-DS Benchmark.
