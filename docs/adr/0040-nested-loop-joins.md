# 40. Nested-loop joins and cross products

Date: 2026-11-07

## Status

Accepted (2026-11-08), by the maintainer, once OJ4c was built. Proposed (2026-11-07) as a design ADR the maintainer
asked for ahead of the code (the ADR README's exception).
Its items are [ADR 0037](0037-tpcds-roadmap.md)'s OJ4, split three ways:

- OJ4a: the executor;
- OJ4b: inner cross products and joins without an equality key, in the binder and the join order;
- OJ4c: LEFT and FULL JOINs without an equality key.

It was to be accepted when OJ4c was built, and it was. Decisions 7 and 8 were replaced on the way (the OJ4b update).

## Context

- **What antb1 answers today.** A join graph that no equality key connects is a cross product, and exits 4
  ([ADR 0022](0022-joins-and-query-blocks.md), "Connected join graphs only": "Cross products have no design yet").
  The one exception is a relation of exactly one row, which joins above the block as a `ONE-ROW` join, a build of
  that single row appended to every probe row.

  A condition between two relations that is not an equality of one key type, such as `a.x < b.y`, `a.x <> b.y`, an
  OR, or a DOUBLE equality, is a residual. Residuals connect nothing, so two relations that only such a condition
  relates are a cross product and exit 4 too. So does a LEFT or FULL JOIN whose ON has no equality key.
- **The queries derived from TPC-DS.** One of the 99, Q77, needs a cross product. It crosses two grouped relations
  that have no condition between them. Every other join of the 99 has an equality key. No query is quoted
  ([ADR 0006](0006-test-strategy-and-data-policy.md)).
- **The maintainer's direction (2026-11-07):**
  - Engine parts are generic, not shaped to the corpus.
  - Joins without an equality key are answered whatever their conditions: inequalities and any other residual.
  - Inner, LEFT and FULL joins are all covered.
  - The join-order cost search places cross products, rather than only putting them above the key-connected
    relations.
  - There is no size guard.
- **DuckDB 1.5.6**, checked on synthetic data:
  - It answers inner, LEFT and FULL joins on `<`, `<>`, OR and no condition at all.
  - It plans them as `CROSS_PRODUCT`, `NESTED_LOOP_JOIN`, `BLOCKWISE_NL_JOIN` (an OR, or `ON true`),
    `PIECEWISE_MERGE_JOIN` (inequalities) or `IE_JOIN` (two inequalities, at some sizes).
  - A condition that is NULL is false, so a LEFT JOIN pads the left rows no pair passes, and a FULL JOIN pads the
    right rows too.
  - It has no output-size guard.
- **The executor already has most of a nested loop.** A keyless `JoinTable` (`JoinBuildSpec::Keyless`) holds any
  number of rows as rows of one key. Each probe row's candidates are a range into the build's rows
  (`JoinMatches{begin, end}`).

  The inner, semi, anti, LEFT and FULL paths walk those ranges in output batches of at most `batch_size` pairs. They
  evaluate the residuals on the pairs, and pad and mark as each kind does. No path holds all m×n pairs.

  What stops a keyless multi-row join today:
  - The plan contract: the trait `keyless` means "exactly one row", and the checks enforce it.
  - The executor's keyless build: `JoinBuildSpec::Keyless` keeps every column of its input, where a keyed build
    keeps only the ones read above. It also never keeps NULL-key rows, which the operator requires of a FULL join
    built on its right input.
  - `Pull` looks every probe row up with `Find`, which is Invalid on a keyless build.

## Decision

### Semantics

1. **A join with no equality key is a nested loop.** Every build row is a candidate of every probe row. The join's
   conditions are its residuals, evaluated on the candidate pairs exactly as a hash join's residuals are: in the
   order written, each on the pairs the earlier ones passed, with NULL as false. With no condition, the join is a
   cross product: every pair passes.
2. **Inner, LEFT and FULL joins may be keyless.**
   - An inner join keeps the passing pairs.
   - A LEFT join also pads each left row that no pair passes, once.
   - A FULL join also pads each right row that no pair passes, once, after the probe, as OJ2's FULL join does.
   - An empty build empties an inner join; a LEFT or FULL join then pads every left row.
3. **Semi, anti and null-aware anti joins stay keyed.** Unnesting still needs a key, so a correlated subquery whose
   correlation has no equality exits 4 as today ([ADR 0023](0023-unnesting.md)).

   Update (2026-11-29, first SQ11 slice). Plain correlated EXISTS and NOT EXISTS can use keyless semi, anti and
   two-valued mark joins. They use the existing nested-loop candidate ranges and bounded residual batches.
   Such a mark is TRUE if at least one pair passes and FALSE for an empty build or if every residual is FALSE
   or NULL. The ordinary semi and anti joins can use either build side, and the mark builds on the right.
   When the correlation reads only outer columns and the inner input is safe to truncate, keep one inner row
   to witness nonemptiness. A proven-empty outer input skips reading a safe inner input. A potentially failing
   inner input keeps its full evaluation. Keyless existence joins use smaller candidate windows under a memory
   limit. When probing the right build for existence, test the first candidate per probe row before expanding the
   remaining pairs. This shortcut requires deterministic residuals that cannot raise a value error.

   Update (2026-11-29, SQ11 membership). Plain correlated IN and NOT IN conjuncts also use the bounded
   candidate windows when there is no usable equality correlation. The join tests the correlation first, then
   the selected item. An IN semi join matches on equality. A NOT IN anti join also treats either membership
   value being NULL as a match, after correlation. An empty binding keeps even a NULL probe. An IN may keep
   its membership hash key when the item and the skipped correlation tests are safe. Correlated membership
   marks belong to SQ12.

   A safe `NOT IN` with only outer correlation predicates can use one null-aware lookup of the independent
   set, with a conditional filter for the empty binding. This requires a materialized set item and a right
   build. Small estimated probe counts and constant probes keep the candidate-pair plan, which can finish
   after a few matches without allocating a hash table. The empty-outer rule also applies when the set's
   safety is established after rewriting a nested subquery.

### The plan

1. **The traits** ([ADR 0037](0037-tpcds-roadmap.md)'s OJ1 table, `join_kind.h`):
   - `keyless` is renamed `one_row`: the right input is exactly one row, with no keys and no residuals.
   - A new trait, `nested_loop`, means that the kind may run with no keys. It is true for inner, LEFT and FULL.
   - A `JoinNode` has at least one key unless its kind is `one_row` or `nested_loop`.
   - A keyless join is still built where its kind may be built: an inner one on either input, LEFT and FULL on the
     right.
2. **EXPLAIN** prints a keyless join as `Join INNER build=… keys=[]`, with its residuals. The profile keeps the
   operator names `HashBuild` and `HashJoin`, and adds `pairs` for the inner path.
3. **The binder no longer refuses a disconnected join graph** (OJ4b). Its relations go to the join order with their
   key edges as today. A residual still joins at the lowest join that has all of its relations, whether that join
   is keyed or a cross. One-row relations keep their `ONE-ROW` join above the block, unchanged.

   A LEFT or FULL JOIN without a key becomes a keyless join of its unit (OJ4c). Every ON conjunct is then a
   residual, except a LEFT JOIN's right-only conjunct, which rule 11 still pushes into the right input.

### The join order

1. **The cost search also considers cross products.** DPccp ([ADR 0026](0026-join-performance.md)'s C5) enumerates
   the connected complement pairs as today, whose two sides are each connected. It then also considers every other
   split of a subset into two sides that both have a plan. Such a split is either of two kinds:
   - **a cross split**, when no edge connects its two sides: a step with no edges, which the binder builds as a
     keyless inner join;
   - **a keyed split with a side that is not connected**, such as a cross of two small relations on one side and a
     large relation that an edge joins to both on the other. It is keyed on every edge between the sides, as `Emit`
     already collects them.

   Every split is costed alike:
   - cost(S) = cost(S1) + cost(S2) + rows(S) + min(rows(S1), rows(S2));
   - rows(S) of a cross split is the product, which is also the pairs its nested loop evaluates. Residuals have no
     selectivity in today's estimates.

   Within one subset, the DPccp pairs are applied first, and any other split replaces the best only when it is
   strictly cheaper. So a plan changes only where a split that reads a cross is estimated to cost less. The typical
   case is two small relations crossed below a large one that joins both on a two-column key.

   Every split of up to 12 relations is about 3^12 / 2 ≈ 2.7·10^5 pairs, which is cheap next to the query.
2. **The greedy order** is used beyond 12 relations, or with `--join-order greedy`. It keeps rules 1 to 5 over the
   connected relations. Only when no connected relation is left does it cross the remaining relation with the
   smallest estimate (an unknown one counts as the largest). It never crosses where a key could join.

### The execution

1. **The operator is the hash join's.** A keyless build takes `JoinBuildSpec::Keyless`, which OJ4a extends:
   - it keeps only the columns read above, as a keyed build does;
   - a FULL join's keyless build is accepted although it keeps no NULL-key rows, since it has no keys.

   `Pull` gains a keyless path: no hash and no `Find`, but each selected probe row's candidates are the whole
   build, and an unselected row's none. Over those ranges, the inner, LEFT and FULL paths run as they do for a hash
   join, with the residuals, the padding, the marks, the part pipelines and the shared build. The probe streams in
   batches, and the build is charged to the memory budget like any build.
2. **A keyless build skips the hash directory and the per-row hashes**, which it never reads, as long as its rows
    stay in (part, row) order (OJ4a). Otherwise this becomes a performance item of its own.

### No size guard

 1. **A cross product is not refused for its size.** The output streams in batches, and running out of memory is an
    error. What is held in memory:
    - **The build.** For an inner join it is the side the cost search or rule 5 chose. A LEFT or FULL unit always
      builds its right input, whatever the sizes, so a keyless LEFT JOIN with a huge right input holds all of it.
    - **A cross below a keyed join.** In the typical case of the cost search, the cross's whole m × n output is the
      build of the keyed join above it: materialised and hashed, not streamed.
    - **A part pipeline that ends in a union.** It buffers each part's whole output until that part is handed on, as
      it does for any fan-out join, and up to 2 × threads parts at once until budget pressure shrinks that window. A
      cross product's output is m × n rows per part, so a single part whose output exceeds the budget fails with
      out-of-memory. An aggregate, top-N or LIMIT above the join consumes its batches as they come.

## Consequences

- **Q77 passes once OJ4b is built.** No other query of the 99 changes its answer.

  Where a split that reads a cross is estimated cheaper, plans of queries that already pass may change. OJ4b compares
  the EXPLAIN of every passing query derived from TPC-H and TPC-DS before and after the change, locally, and times each
  changed plan. A cross that loses is pinned and the cost is fixed before OJ4b lands.
- **The random differential test** gets a cross feature (OJ4b) and keyless LEFT and FULL promotions (OJ4c), each on
  a random stream of its own.
- **The exit-4 cases left, for joins that subqueries make:**
  - a correlated subquery whose correlation has no equality, as an EXISTS or IN (a semi or anti join) and as a
    scalar value ([ADR 0023](0023-unnesting.md)'s path 2);
  - an uncorrelated IN or NOT IN whose two sides have no common key type, such as DOUBLE.
- **An inequality join evaluates every pair.** This is O(m × n), where a piecewise merge join or an IEJoin would
  sort. No query of the 99 needs those, and they stay possible later behind the same plan shape.

  On the inner path, every output column is gathered before the residuals run. OJ4a measures a selective
  inequality join. If the gathers dominate, a performance item follows that evaluates the residuals on their own
  columns first, as the semi, anti, LEFT and FULL paths already do.

## Alternatives considered

- **Cross the key-connected components only at the top of the block**, each ordered on its own, smallest first.
  This is simpler and changes no existing plan. The maintainer chose the cost search instead, which can also cross
  two small relations below a large one.
- **A dedicated nested-loop operator.** Rejected: the hash join's pair paths already do everything a nested loop
  does once every build row is a candidate, including the parallel probe, the residuals, padding, marks and the
  memory budget.
- **An output-size guard, refusing a cross product above an estimate.** Rejected by the maintainer, as in DuckDB and
  PostgreSQL: estimates are often unknown, and any threshold would be arbitrary.
- **Piecewise merge join and IEJoin for inequality joins.** Deferred: they are performance work over the same plan
  shape, and no query of the 99 needs them.

## Updates

- Update (2026-11-08, OJ4a): built. The trait `keyless` is now `one_row`, and `nested_loop` is true for inner, LEFT
  and FULL joins. A plan's join of those kinds may have no keys. `JoinBuildSpec::Keyless` takes the columns to
  retain. A FULL join accepts a keyless build. `JoinTable::FindEvery` gives each selected probe row the whole build
  as its candidates, so the operator's paths run unchanged over them. The inner path reports `pairs` when it has
  residuals.

  A keyless build hashes nothing and builds no directory (decision 10). Its rows go to one partition as they come,
  and a batch whose rows are all selected is kept without a copy. The table lists them in (part, row) order. This
  holds for a one-row join's build too.

  No SQL reaches a nested loop yet: OJ4b's binder does. The measurement of a selective inequality join moves to
  OJ4b, where SQL reaches the operator and `explain --analyze` splits the gather time from the residual time.

- Update (2026-11-08, OJ4b, the maintainer's decision): **decisions 7 and 8 are replaced. A cross product never comes
  inside a part that keys connect.** OJ4b first built decision 7 as written, and the plans it changed were measured
  on the queries derived from TPC-DS at SF 1. Q74 then ran out of its 2 GiB limit, where it had passed. Its four
  references to one grouped CTE join on one key, and the search crossed two of them below a join on both keys. That
  is decision 7's typical case, and the cross's product became that join's build.

  The estimates could not tell the two apart. A sub-plan's output columns have no domain, so every keyed join among
  the references divides by 1 and is estimated at the full product, as a cross is (35,775² for each pair). The
  bushy plan with the cross skips the chain's larger intermediate, so it looked cheaper. In fact each keyed join is
  about 1:1, while the cross is about 10⁹ rows.

  So, like PostgreSQL and DuckDB, antb1 crosses only where no key connects:
  - Each part that the edges connect is ordered on its own, by the cost search or the greedy rule, with keyed joins
    only. The plans of connected blocks are those of main, unchanged.
  - Then the parts are crossed, left-deep. The part with the most rows comes first, as the probe that streams (an
    unknown count counts as the most). The others follow from the fewest rows up, each the right input and the build
    of its cross step.
  - No build is ever a product of parts, so the join order itself never materializes a cross's output. A sort, or a
    union's part buffers, above the join still may (decision 11).
  - A residual between parts joins at the first cross step that has all its relations.

  Of the 99, only Q77 plans a cross step, and it passes.

  Two estimate items follow from Q74, outside OJ4. Each is measured on the TPC suites before it lands:
  - Push a filter on a GROUP BY key below the grouping (Q74's year filter, which stays above its grouping today).
  - Give a sub-plan's GROUP BY keys a domain, the group estimate, so that keyed joins over them estimate near 1:1.

  With both in place, crossing inside a connected part could be considered again. The Alternatives' "Cross the
  key-connected components only at the top of the block" is now the decision, with the left-deep rule added.

  The measurement OJ4a moved here (Consequences): a self-cross of our own star schema's trips, 9,000,000 candidate
  pairs of which an inequality passes 45. In the Debug build on one thread, `explain --analyze` gives the join 749 ms:
  611 ms gathering and 6 ms in the residual. So the inner path's gathering every output column before its residuals
  dominates, and the performance item the Consequences name follows, outside OJ4. It would run the inner join's
  residuals over candidate pairs that carry only their columns, as the semi, anti, LEFT and FULL paths do
  (`PairBatch`), and gather the output for the pairs that pass.

  One cost is known. A correlated subquery's block whose relations only outer columns connect, such as
  `EXISTS (SELECT * FROM a, b WHERE a.x = o.k AND b.y = o.k)`, exited 4 before. It is now a cross product of `a` and
  `b`, keyed on the outer columns only by the semi join (or Path 2's join) above it. That is correct, but quadratic
  in the subquery's tables, where a decorrelation that joins `a` and `b` on the class of `o.k` would not be. That
  rewrite belongs to ADR 0023's unnesting, outside OJ4. The subqueries over a cross product, these included, are in
  `cases/joins/cross.slt`. The reviewer found one with a wrong answer: Path 2 dropped the equality between two inner
  columns equal to one outer column, a bug on main that a keyed join reached too. It is fixed in its own PR before
  OJ4b.

- Update (2026-11-08, OJ4c): built, and with it OJ4. A LEFT or FULL JOIN whose `ON` has no equality key between its two
  inputs is a nested loop of its unit (`keys=[]`), built on its right input. Every `ON` conjunct over both inputs is
  a residual: an inequality, a DOUBLE equality, or a key side that reads two relations of one input. Rule 11 still
  filters a LEFT JOIN's right input by a conjunct over it alone. The unit's estimate is the product, padded as with a
  key (`PaddedJoinRows`). The binder needed only to stop refusing: OJ4a's operator already ran keyless LEFT and FULL
  joins. A semi or anti join without a key stays exit 4 (decision 3). No query of the 99 changes.

- Update (2026-11-10, [ADR 0041](0041-subqueries-and-decorrelation.md)): **decision 3 holds through ADR 0037's phase
  8, and covers its mark joins.** Phase 8 adds two mark kinds, each a join that keeps every left row and appends a
  BOOLEAN: `kNullAwareMark` for an uncorrelated IN, NOT IN, `= ANY` or `<> ALL` under OR, NOT or CASE (SQ7), and
  `kMark` for a correlated EXISTS there (SQ8). Both are keyed, as the semi, anti and null-aware anti joins are, and so
  are SQ8's correlated IN and NOT IN as conjuncts, a semi and an anti join keyed on their correlation.

  Keyless semi, anti and mark joins are planned in ADR 0037's new phase 10, full decorrelation, as SQ11, which amends
  this decision: a correlated EXISTS, NOT EXISTS, IN or NOT IN whose correlation has no equality becomes a keyless
  join, which decision 1 runs as a nested loop, and needs no domain D, since its correlated conjuncts move into the
  join as ADR 0023's Path 1 moves them today.

  The other exit-4 cases of the Consequences have items too: a correlated scalar aggregate whose correlation has no
  equality needs D (SQ9, phase 10); SQ7 makes an uncorrelated IN of VARCHAR against INTEGER or DATE DuckDB's bind
  error (exit code 1); and DOUBLE keys, with a rule for NaN, are among the DuckDB coverage items that follow phase 10.
