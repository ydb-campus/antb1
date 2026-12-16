# 44. Cost-based join ordering after unnesting with DPhyp

Date: 2026-12-13

## Status

Proposed. The maintainer requested this design ahead of the code under the
[ADR 0001](0001-record-architecture-decisions.md) exception. The original implementation sequence
covered J1 to J10. J11 adds diagnostics after the [J10 comparison](../dphyp-comparison.md#j10-primary-search).
J12 uses [J11's findings](../dphyp-comparison.md#j11-eligibility-and-fallback-diagnostics) to avoid a
second bind under an outermost LIMIT or OFFSET. The
[J12 comparison](../dphyp-comparison.md#j12-planning-under-an-outermost-limit-or-offset) shows
the effect on planning and execution. [J13](../dphyp-comparison.md#j13-directed-join-costs) prices
the cost of carrying build columns through a join that multiplies rows.
[J14](#j14-overlapping-build-memory) accounts for overlapping builds under a memory limit.
[J15](#j15-filtered-inner-joins-and-aggregate-inputs) revises two decisions behind the
[J14 regressions](../dphyp-comparison.md#remaining-analytical-differences).
[J16](#j16-binding-once-under-an-outer-limit) narrows the exclusions from J12's single bind.
[J17](#j17-sharing-column-statistics) reuses the binder's column statistics during join search.
[J18](#j18-searching-below-a-fixed-inner-join) searches safe children of a fixed INNER.
[J19](#j19-promotion-assessment) checks observable errors and compares the two modes on both hosts.
[J20](#j20-preserving-aggregate-placement-errors) preserves the existing unmatched-row error behavior.
[J21](#j21-making-dphyp-the-default) selects DPhyp for `cost` and keeps explicit `dpccp` for rollback.

## Context

The binder orders joins before it can see all the joins of a query. In
[`Binder::Bind`](../../src/plan/binder.cc), nested queries bind recursively. Each inner block gets a join order
before assembly. A derived table contributes one relation to its parent. An outer join unit's two inputs are
ordered first and the unit contributes one estimate. Correlated references survive in a `DependentJoin`
([ADR 0022](0022-joins-and-query-blocks.md), [ADR 0023](0023-unnesting.md)).

Before J21, `--join-order cost` used DPccp for a connected component of up to 12 relations and greedy ordering
above that limit. The [search](../../src/plan/join_order.cc) can choose bushy trees. Its edges are pairwise
equalities. A residual may affect cost and runs at the first join with its inputs, but cannot connect two
subsets for the search. [ADR 0026](0026-join-performance.md) deferred DPhyp until there were useful hyperedges.

After binding the whole statement, [`Optimize`](../../src/plan/optimizer.cc) unnests outermost dependencies
first. [Decorrelation](0041-subqueries-and-decorrelation.md) creates ordinary joins with keys and residuals.
Subsequent passes simplify outer joins, push filters, place partial aggregates, prune columns and reconsider
particular build sides and join orders. The DPccp path does no general search over the resulting tree.

### A join the binder cannot price

This example uses the repository's synthetic star fixtures. Two occurrences of `trips` play different roles.

```sql
SELECT COUNT(*)
FROM riders a
JOIN zones b ON a.rd_city = b.zn_city
JOIN trips c ON c.tr_rider = a.rd_id
WHERE EXISTS (
    SELECT 1 FROM trips d
    WHERE d.tr_rider = a.rd_id
      AND d.tr_pickup = b.zn_id
      AND d.tr_pickup < 3
)
```

With `--join-order dpccp`, logical `EXPLAIN` on those fixtures gives the join order on the left. Both trees
use the same filtered input D. The alternative on the right becomes visible after unnesting.

```text
       SEMI                         INNER
      /    \                       /     \
   INNER    D                   SEMI      C
   /   \                        /  \
 INNER  B                    INNER  D
 /   \                       /   \
A     C                     A     B
```

The semi join has one directed hyperedge `{A,B} -> {D}`. A single D row must satisfy both equalities.
For a probe pair `(7,2)`, D rows `(7,1)` and `(8,2)` give no match. Splitting the edge into two semi joins
would keep the pair. Two copies of `(7,2)` must still keep the pair only once. C can multiply an A row many
times. Testing existence before that multiplication can save work, but joining A to B first may itself be
expensive. The example establishes an alternative. Which tree wins depends on the data.

## Decision

### 1. Search the decorrelated logical plan

Give the binder responsibility for constructing a legal initial tree. Give the logical optimizer responsibility
for selecting the cheapest legal order it can find after unnesting. Use one search per maximal eligible region,
including joins from different query blocks. A former subquery boundary alone does not divide a region.

```text
Target pipeline for cost
  Parse and bind recursively, building an initial tree
  Unnest the entire plan
  Simplify joins and normalize predicates and expressions
  Push filters and determine required columns
  Extract hypergraphs and derive eligibility and conflicts
  Enumerate legal orders bottom-up, cost them and rebuild the winners
  Place aggregates and apply remaining specialized rewrites
  Refresh column demand and resolve positions
  Plan physical execution
```

Keep the implementation private to `plan`. The search accepts a logical subtree, required output IDs, ancestor
constraints, statement statistics and planning options. It returns a replacement and search diagnostics for
testing and measurement, or the unchanged subtree. There is no new SQL syntax, logical operator or executor
dependency. An unnesting refusal still reports the original SQL error. A search that finds no improvement succeeds.

| Component | Input and responsibility | Output |
| --- | --- | --- |
| `HypergraphBuilder` | Walk the logical tree, trace column definitions and record predicate ownership | `JoinHypergraph` and the input tree to beat |
| `ConflictDetector` | Derive operator constraints from that tree and check each proposed split | Legal oriented operators and their predicates |
| `DPhypEnumerator` | Generate complementary sets and combine solved inputs | Memo entries with child references |
| `JoinCostModel` | Price an eligible operation from statistics and input properties | Estimated rows, work and memory |
| `JoinPlanBuilder` | Follow the winning child references and restore the output contract | A tree of existing logical nodes |

### 2. Build the graph by column identity

Visit the plan with the required columns and evaluation constraints flowing down. Solve independent child
regions first. Within a region assign deterministic local vertex numbers to scan occurrences and indivisible
subplans. Keep a mapping from each `ColumnId` to its producer. Never use a table name, a pointer address or
a pre-rewrite column position as a vertex identity.

- Cross direct projections by recording each alias and its input ID, including duplicate aliases. Restore the
  projection at the boundary. Keep computed keys with the inputs that define them. Only trace a widening cast
  for statistics when it preserves equality and the domain.
- Grouping, set operations, windows, sorts and limits delimit regions. Optimize below them where their consumers
  permit it. An opaque input may still fail when an empty build would have skipped it. Require a separate proof
  that changing whether it runs is safe. Protect reusable producers under [ADR 0030](0030-shared-sub-plans.md).
- Record for each edge two disjoint nonempty endpoint masks, original operator identity, kind, orientation,
  key pairs with their NULL modes, residuals in evaluation order, source span, produced IDs and conflict rules.
  Keep the original child sets for conflict detection. A mark is produced by its join, never by the scan on its
  right. A consumer of the mark must wait for that join.
- For an inner equality the endpoints can be singleton sets. A total residual comparing an expression of A
  and B with a column of C can supply `{A,B} -- {C}`. Use its actual operand dependencies. Preserve its expression
  and evaluation type. When no hash key crosses the split, the executor must support a nested loop there.
  Record other residuals as obligations even where no such decomposition is available.
- Infer equivalent keys only within an inner equality class with compatible types and NULL semantics. Account for
  independent equalities once. Keep a proof for every omitted equality. Never infer through padding, a hidden
  input or a generated mark. Bundle each non-inner join's conditions, including one-sided `ON` terms, with its
  operator. An inner predicate above an outer join cannot silently become part of its `ON`.

Maintain [ADR 0040](0040-nested-loop-joins.md)'s policy for Cartesian products. Use a legal crossing predicate
when one exists. Do not invent a cross product to unlock a hyperedge inside a key-connected component. Retain
the initial cross steps between disconnected parts when required, optimizing each part independently. A
predicate requiring A and B together does not by itself make `A JOIN B` executable.

### 3. Prove a split legal before costing it

Use the CD-C conflict detector of Moerkotte, Fender and Eich (2013, Tables 1–3 and Figures 1, 9 and 11,
linked below) for the relational core. DPhyp supplies candidate partitions. Its undirected connectivity test
alone cannot authorize an operator. In particular, reversing logical inputs is different from building a
hash table on the other side.

For operators `p` and `q`, each predicate follows its operator. The letters in parentheses identify its inputs.
For example, the associativity row requires that `p` can run without C and `q` without A. All three identities
also require the indicated columns to be visible in the new inputs.

| Property | Original | Alternative |
| --- | --- | --- |
| Associativity | `(A p(AB) B) q(BC) C` | `A p(AB) (B q(BC) C)` |
| Left associativity-commutativity | `(A p(AB) B) q(AC) C` | `(A q(AC) C) p(AB) B` |
| Right associativity-commutativity | `A p(AC) (B q(BC) C)` | `B q(BC) (A p(AC) C)` |

The initial compatibility matrix below is deliberately conservative. Let K contain INNER, LEFT, SEMI and
ordinary ANTI. Rejection of NULL padding means that the predicate can never be true when all columns from
the indicated input are NULL. An unknown proof fails. Use ordinary equality keys without residuals for the
first FULL transformations.

| Property | Admitted cases | Additional condition |
| --- | --- | --- |
| Commutation | INNER, FULL | Swap the keys too and restore output order |
| Associativity `(p,q)` | INNER with any K | Both predicates have their inputs |
| Associativity `(p,q)` | LEFT with LEFT | `q` rejects NULL padding of B |
| Left associativity-commutativity | Any K with any K | The second operation is independent of the first one's right input |
| Right associativity-commutativity | INNER with INNER | Both predicates have their inputs |
| All three two-operator properties | FULL with FULL | Both predicates reject NULL padding of the common input (B, A or C respectively) |

Treat every unlisted combination as a conflict. For each operator `q`, start with the vertices its
predicates read, the syntactic eligibility set. Inspect
**every** descendant operator `p` on each side in the initial tree. Call the left and right vertex sets of
`p` X and Y. Let `need(T)` be the vertices in T referenced by `p`, or all of T if none are referenced.
The following rules belong to `q`.

| Location of p | Failed property | Add implication |
| --- | --- | --- |
| Left of q | Associativity (p,q) | `Y -> need(X)` |
| Left of q | Left associativity-commutativity (p,q) | `X -> need(Y)` |
| Right of q | Associativity (q,p) | `X -> need(Y)` |
| Right of q | Right associativity-commutativity (q,p) | `Y -> need(X)` |

For each implication `P -> Q`, an intersection with P requires **all** of Q. Close the eligibility set under
these implications until it stops growing. Intersect this total eligibility set with the two original child
sets to get the edge endpoints. Anchor an otherwise empty endpoint to that entire original side unless a
specific rule below supplies a smaller anchor. Keep the remaining conditional rules for the split test.

```text
Applicable(op, L, R):
    require op has not fired and its left and right endpoints fit L and R respectively
    for P -> Q in op.conflicts:
        if P intersects (L.vertices union R.vertices):
            require Q is a subset of (L.vertices union R.vertices)
    require all input IDs are visible on the required sides, with the required producers
    require op passes the join-kind, evaluation and execution checks
    require no consumed input hides a column still needed outside this result
    return the predicates to enforce here and the resulting output properties
```

For `(A LEFT B) INNER C` on `B.k = C.k`, failed associativity adds `B -> A`. The inner edge becomes
`{A,B} -- {C}`. With A nonempty and B empty, `A LEFT (B INNER C)` would emit A while the original emits
nothing. If instead the inner condition is `A.k = C.k`, the rule leaves `{A} -- {C}` usable and
`(A INNER C) LEFT B` is possible. A prior rewrite that proves a LEFT join is INNER changes the graph
before conflict detection.

### 4. Admit each join kind separately

The following cases define the first implementation's proof obligations. Check the
[join traits](../../src/plan/include/antb1/plan/join_kind.h) and executor input requirements in addition to
the algebra. For a directed join moving through an independent inner join, keep its whole right input intact
and optimize inside it separately. The left input must already supply every required key and residual.
The inner predicate must be independent of any columns the directed join appends or pads.

- **INNER.** Reassociating three total equijoins preserves every matching combination. An edge comparing a
  computation of A and B with C must wait for both producers. Moving a checked computation before the join
  that removes an overflowing row can turn success into an error.
- **LEFT.** The preserved-side move above retains each match and unmatched row. Moving a right-only `ON`
  condition into a filter above the join would discard padded rows.
- **SEMI.** The two-key example admits an earlier existence test because C changes only the number of copies
  of each probe pair. Splitting the test can match different witnesses. An inner join would duplicate probes.
- **ANTI.** An independent inner join can multiply each surviving probe before or after a nonexistence test.
  Keep outer-only `ON` conditions with ANTI. If such a condition is false, ANTI keeps the probe, whereas a
  pushed filter would drop it.
- **FULL.** In `(A FULL B ON A.x = B.x) FULL C ON B.y = C.y`, each B row produces the product of its A
  and C match counts, each floored at one. Rows missing B cannot match through its padding in either
  association. With B empty and A and C each holding one NULL key, replacing only the second equality with
  `IS NOT DISTINCT FROM` can combine two unmatched rows in the original and keep them separate after rotation.
  Reject that rotation. A logical swap still builds on the new right side.

The following are antb1 extensions to the core matrix. Start with only the exchange of
`(A INNER B) op D` with `(A op D) INNER B` in either direction, including its mirror via INNER commutation.
The same reasoning applies when A is itself a joined set. Preserve each operator's identity and right build.
Reject all other exchanges involving these operators until separately proved.

- **MARK.** A two-valued existence mark depending on A and D is identical for every copy of A produced by B.
  Preserve its ID and all consumers. Replacing it by SEMI would lose a row satisfying `other OR mark`
  through `other` alone.
- **NULL-aware MARK.** Membership on A can move with the complete D set. A NULL probe gives false for an
  empty D and unknown for a nonempty D. A nonmatching non-NULL probe gives unknown if D contains NULL.
  Removing NULLs from D to simplify a lookup changes that mark.
- **NULL-aware ANTI.** The same independent placement is valid for a `NOT IN` filter only with D intact.
  An empty D keeps even a NULL probe. A single NULL in D can eliminate every probe. Ordinary ANTI would
  keep nonmatching probes. Both NULL-aware kinds require exactly one ordinary key and no residual.
- **SINGLE.** Allow movement when the right side is structurally unique for every probe, for example when
  equalities cover all ordinary grouping keys through direct aliases. Retain the NULL result for no match.
  A distinct-count estimate cannot prove uniqueness. If B filters out an A key with two D matches, moving
  SINGLE earlier would introduce a scalar cardinality error.
- **ONE-ROW.** An independent total `COUNT(*)` over a scan can attach before or after an inner join.
  Represent alternative nonempty left anchors as placements of the same operator, consumed once. It has no
  keys or residuals. An aggregate that checks for a second scalar row can fail despite producing exactly
  one row on success. Moving it across an empty build could expose or suppress that error.

Across all kinds, preserve observable evaluation. Require total expressions on any newly evaluated or
skipped rows, including residuals and conversions. Respect batch-sensitive filters, early termination under
LIMIT, order-sensitive aggregates and window consumers. Keep the original arrangement where a proof is
missing. Protect nodes carrying build-order, row-limit, dimension-verification, shared-prefilter or period-routing
guards. Recheck [dynamic filter](0029-dynamic-join-filters.md) eligibility for the actual probe side.

### 5. Enumerate complementary sets with DPhyp

Use compact masks local to each region. Follow Moerkotte and Neumann (2008, sections 2 and 3) for connected
subgraph and complement enumeration. Keep the existing separation of pair discovery from bottom-up costing.
Use both directions of an edge for discovery. A representative is a seed for growth. Only the complete
endpoints establish a connection.

```text
Neighbours(S, X):
    destinations = {V for each orientation (U,V) of an edge
                      where U is contained in S and V is disjoint from S union X}
    discard strict supersets of other destinations for this traversal step only
    return {min(V) for V in destinations}

Grow(S, X, visit):
    visit(S)
    N = Neighbours(S, X)
    for each nonempty subset A of N in fixed mask order:
        Grow(S union A, X union N, visit)

Complements(S):
    Y = S union below(min(S))
    M = Neighbours(S, Y)
    for v in M descending:
        Grow({v}, Y union (M intersect below(v)), T =>
            if some complete edge crosses S and T:
                record the unordered split S | T once)

for v in vertices descending:
    seed memo[{v}] with the input
    Grow({v}, below(v), Complements)
```

`below(v)` contains the vertices numbered below v. Exclude lower-numbered complement seeds to avoid enumerating
the same complement twice. Grow even an incomplete seed. With edges A–B, C–D and `{A,B} -- {C,D}`, the
seed C can grow into CD. AB cannot join just C. Without the C–D edge, CD itself has no plan. Retain every
original edge for conflict checks and predicate placement even where a smaller edge supplied its seed.

```text
for each recorded split in increasing size of its union, then stable discovery order:
    for each orientation (L,R) and solved pair of child entries:
        for each distinct operator placement connecting L and R:
            if Applicable(op, L, R) succeeds:
                gather its owned predicates and all newly due inner predicates
                for each permitted physical choice:
                    estimate output, work and peak memory
                    retain the best equivalent entry with child references
winner = best complete entry by budget class and work satisfying the region's output contract
```

Skip an unsolved pair. A mask alone suffices only when it determines the logical result and all properties
used by future decisions. Otherwise distinguish applied operators and predicates, visible IDs, sources of
padding and marks, and any physical properties used in later costs. Merge alternatives only when equivalent.
If their row or memory estimates depend on the split, retain non-dominated alternatives for future costs.
Use stable iteration, never hash iteration or wall time, to break ties. Compare the winner with the input
tree under the same model and keep the input on equal work within the same budget class.

Start with these **provisional per-region limits**. Check the vertex cap before allocating subset tables.
Bound both candidate generation and retained state, including incomplete growth and alternative orientations.

| Limit | Initial value |
| --- | ---: |
| Vertices | 12 |
| Candidate evaluations | 1,000,000 |
| Retained memo entries | 65,536 |

Count growth visits and attempted plan combinations against the work budget. On exhaustion or no complete
legal plan, discard the region's partial search and keep a complete legal order as specified in the rollout.
The statement's existing relation limit is separate. Record the reason for each fallback in the measurement
harness.

### 6. Price work and memory separately

Use the same statistics cache and integer, saturating arithmetic for the incoming tree and its alternatives.
The first cost model extends [the current one](../../src/plan/join_order.h). The enumerator knows neither the
estimation formulas nor the eventual relative cost of gathering, probing and building.

- Refresh input rows from footer counts and filters on physical fields. `RowEstimates::Rows` alone looks through
  a filter. Map IDs to scan fields and use `PredicateRows`. For stacked restrictions on the same field use
  the strongest single reduction. Avoid charging inferred duplicates. Trace grouped keys and aliases back to
  their source where possible. Unknown row counts must never make a build look small.
- Estimate inner matches from the input product and independent key domains. Use the largest known divisor
  for a composite key on the same pair of inputs. Across independent pairs the search can multiply divisors.
  Do not charge a cycle twice. Unknown domains give no reduction. Account for NULL matches separately for
  NULL-equal keys. Zero non-NULL values alone cannot prove there are no matches on such a key.
- Estimate SEMI by the fraction of probe keys covered by the matching input, capped at the probe rows.
  Ordinary ANTI keeps the complement. With unknown coverage, use the probe count as the conservative estimate
  for either. For NULL-aware ANTI consider the empty set and NULLs before using a coverage estimate. Use
  preserved rows as a floor for LEFT and both inputs as individual floors for FULL. Charge unmatched rows
  and their emission. Each mark, SINGLE or ONE-ROW returns one row per probe on success.
- Begin with the existing output-row plus hash-build-row cost for simple inner graphs. When accounting for
  payload, use one consistent byte model throughout the region. Charge each step for the live build, candidate
  columns gathered before residuals, and surviving output columns. Include the probe work for existence and
  scalar lookups, and candidate pairs for keyless nested loops. Apply the existing inequality discount at
  most once per subset. Add child costs once. Scans common to every alternative cancel.
- Estimate peak memory by following build lifetimes. Include a completed build still live while preparing or
  probing its sibling, match flags and required payloads. Compare the estimated peak with the session budget.
  Prefer a fitting plan to one predicted to exceed it. Do not reject a query on estimates alone. Within the
  same budget class rank by work, keeping the incoming tree on ties.
- Use the more conservative single-divisor estimates for emitted join metadata and `ChooseBuildSide`. Respect
  `--build-side-ratio`, the preserved-build threshold for LEFT and `may_build_left`. Price the side the executor
  can build, including the right side for FULL. Keep the existing bounded key-overlap refinement for eligible
  chains, with one statement-wide read budget, never one scan per candidate. Do not use any estimate to prove
  uniqueness, totality or a semantic transformation.

#### J13 directed join costs

The J10 comparison found a case where moving a MARK before an INNER join cut the total rows
emitted by both joins almost in half and doubled execution time. The earlier lookup put a packed
Boolean on the build side. The INNER join then had to gather the flag for every match. Moving
a ONE-ROW join earlier can turn a cheap broadcast into a similar gather.

Use the [same operation](../../src/plan/directed_join_search.cc) to derive output properties and
price each step of the initial tree and the alternatives in a directed region. Count work in
relative units. The estimates are useful for comparing orders within a region. They cannot predict
elapsed time or the number of bytes live at once.

1. Charge one unit per emitted row and per build row. A ONE-ROW join broadcasts slices of a
   prebuilt vector and stops here. A keyless nested loop adds the product of its input counts.
   Keyed existence, mark and SINGLE lookups add one unit per probe. With a residual they also
   assemble and test estimated pairs at two units per pair. The grouping proof caps SINGLE
   candidates at one per probe. LEFT adds one unit per estimated unmatched preserved row.
2. Resolve direct aliases to their source once per region. Group fields by producing input or
   mark and the operators that read them. Include the whole region output because restoring
   its order can introduce a projection that reads it all. A use below the current split is
   finished. The current keys, residuals and later uses still need their fields.
3. For each live field of a visible build, charge for retaining it once per build row and
   gathering it once per estimated read. The executor retains keys even at their last use.
   The base charge includes one word of the build key. Charge the remaining words of wide
   and composite keys like any other field. A hidden witness contributes no output fields.
   SEMI and ANTI building on the preserved side gather the surviving build rows. A right-build
   LEFT reads only matches. FULL counts matches plus its upper bound on unmatched build rows.
   SINGLE uses a nullable gather per probe.

J13 assigns zero extra weight to probe columns. A unique match can pass the probe through
as a slice, but the general pair path can copy probe columns with Arrow `Take` on every match.
The profile groups those copies with build gathers and does not isolate a per-column cost.
This approximation can favor a wide probe when many pairs match. Calibrate that path
separately before assigning it a weight.

| Field | Retain | Gather |
| --- | ---: | ---: |
| Ordinary fixed width | 1 | 1 |
| Boolean, including a mark | 1 | 2 |
| HUGEINT or wide DECIMAL | 2 | 2 |
| VARCHAR | 4 | 4 |

These are heuristics. The Boolean weight reflects unpacking and repacking during a gather.
VARCHAR uses the inner search's 32-byte estimate. Widen products before saturating. Keep the
incoming tree on a tie. Pure inner regions retain their own cost model. This step changes no
eligibility rule, search budget, fallback or default.

#### J14 overlapping build memory

A tie on work can hide a large difference in peak memory. A chain of probes keeps all its
hash tables live while the innermost probe streams. A join inside a build can retire its
own children once the parent table is ready. J14 estimates these lifetimes for both the
incoming tree and the alternatives in an eligible region.

For a join with build child B, probe child P, new table of T bytes and active probe window W,
[carry two quantities](../../src/plan/join_memory.h) in bytes. Start each region input at zero.

```text
retained = T + W + P.retained
peak = max(B.peak, B.retained + T, T + P.peak, retained)
```

The build can overlap its child's steady state while it fills. The table then stays live
during probe preparation and while the probe streams. The probe window starts after setup.
For example, with a 4,000-byte table, a 96-byte window and a probe that peaks at 2,176
bytes during setup but retains 1,840, the peak is 6,176. A different probe that peaks at
and retains 2,064 brings the peak down to 6,160 despite retaining more memory.

- Use the executable build orientation, the configured build ratio and conservative
  single-divisor estimates for the row counts. Charge each build row eight bytes for a
  row reference, another 24 for the slot and bucket on keyed builds, and the live field
  widths. Estimate VARCHAR at 32 bytes. Include keys, required payload and residual reads,
  following aliases. Preserved builds need one match bit per row in 64-bit words.
- Allow one active window per join. Keyed probes use eight bytes of match state per probe
  row. For pair output, charge eight bytes for the reference plus retained build width
  per emitted row. Bound each count by the session batch size. A preserved SEMI or ANTI
  emits its build separately, so only the larger of those two phases counts. ONE-ROW
  prepares a batch of repeated values with the build.
- Widen arithmetic before saturating. An unknown build count costs the largest representable
  estimate. Unknown probe and output counts can fill a batch. A region can still run when
  its estimate exceeds the budget. The session enforces the real limit and keeps its
  existing execution retry.

With a finite session limit, prefer a complete plan whose peak fits, including equality
with the limit. Within either class minimize work, keeping the incoming tree on a tie.
An unlimited session uses work alone. These choices do not establish legality. Keep the
same discovery, sharing checks and bounded fallbacks.

A subset may need several entries. For identical output properties, including the row
estimate, discard an alternative if another has no more work, no higher peak and no more
retained bytes. Once a subtree exceeds the limit, every parent also exceeds it, so any
equivalent entry with no more work can replace it. Keep child references until reconstruction.
Count retained alternatives and attempted combinations against the existing limits.

For pure inner regions, drop memory from the comparison if every order provably fits
under this model. Let M be the largest input estimate, at least one, and D a lower bound
on each crossing divisor. Use D = 1 if a residual can connect a split without a key.
A k-input result has at most M × ceil(M / D)^(k − 1) estimated rows. Bound the fixed
table and window costs using the largest possible child and output. For payloads, the
builds along a probe path are disjoint and exclude at least its final probe input.
At most one of those tables can still be filling from another streaming path. This
second path excludes at least two inputs and the table being filled has no window yet.

Keep distinct executable row estimates even when memory drops out. A subset can have
several independent equalities that drive down its work estimate. The executor uses
only the strongest divisor at each step, so it may build on the opposite side. If every
input and every possible keyed step preserves the same row count and every order fits,
use a single entry per subset with a right build on each tie.

With no session limit, keep the J13 inner search. Rebuild only when the work memo
predicts a strict improvement, then reprice the executable tree and require a strict
improvement again. A candidate rejected at the first comparison has a memo cost but
no estimated peak. With a finite limit, compare the reconstructed tree even on a work
tie because its peak may change the decision.

The estimates describe one region. Actual memory can differ with opaque inputs, overlapping
regions, worker count, materialization, key filters, direct addressing, variable-length values,
scratch buffers and the result. Inferred equalities can conservatively keep a column live
even when reconstruction omits a redundant key. [The comparison](../dphyp-comparison.md#j14-overlapping-build-memory)
checks tracked peaks, retries and final failures at matched limits separately.

#### J15 filtered inner joins and aggregate inputs

For DPhyp regions with at least two joins, all INNER, estimate stacked filters directly
above a scan in two steps. First, keep the strongest individual restriction as an upper
bound on the estimate. Then combine equality to a constant and positive `IN` restrictions
with known, positive domain sizes. Group them by footer minimum, maximum and estimated
domain size. If only a distinct-count hint is available, both bounds are absent.
Keep the smallest row estimate in each group. This counts a repeated predicate or an
alias of the same field only once. It also avoids multiplying reductions on different
fields that look like copies in the available statistics.

Starting with the scan count, multiply by each group's rows and divide by the scan
count in that order, using a 128-bit product. Visit groups in sorted order so integer
rounding is independent of predicate order. Preserve empty inputs and zero estimates.
Round a positive estimate up to at least one row. Use the smaller of this estimate and
the single-restriction bound for the input tree and its alternatives, including build
orientation and memory estimates. Leave directed regions, binary seeds and DPccp alone.

This is an independence assumption across groups. Two independent columns can have
identical statistics. Correlated columns with different ranges can still cause the
search to underestimate a build. The [comparison](../dphyp-comparison.md#j15-filtered-inner-joins-and-aggregate-inputs)
includes both independent columns and copies, and checks memory failures separately.

A second change applies to either search. A global or grouped aggregate consumes
columns by ID and defines its own output order. Carry that property down through
filters, computations and sorts. When a bare join there changes order, discard the
generated whole-input projection if every read keeps its ID and the width is unchanged.
The validated IDs then describe a permutation. Preserve explicit projects, aliases,
subsets and the public result order. Recompute column demand and resolve positions
as usual. This lets unused build columns die before execution. Search still prices
the full region output before it knows whether the parent needs that permutation.

#### J17 sharing column statistics

Profiling the [J15 cases](../dphyp-comparison.md#where-the-sf1-differences-came-from)
found repeated footer reads inside join search. The binder already requests the
domains of equality keys and fields used in scan predicates. Rebuilding the same
estimates from Parquet metadata can cost more than enumerating the region.

Use one `RowEstimates` for binding and join optimization within a call to
`BindAndOptimize`. Pass it to `OptimizeBoundPlan` on the ordinary path, under an
outer slice and on a DPccp rebind. A standalone `Optimize` starts with a fresh
cache. Keep the existing statement budget for bounded key scans. Reusing an
estimate neither reserves a scan nor changes which order can spend the budget.

- Key entries by owning table handle and physical field. A new handle for the
  same path gets a separate entry. Keep the handles alive for the statement.
- Read the range on first use. A range-only request stops there. On the first
  domain request use that range if exact, otherwise consult the distinct-count
  hints. Remember an unknown domain as well as a known zero.
- Share only physical column facts. Resolve IDs, filters, nullable sides, grouping
  and cardinalities separately for each occurrence. Keep the binder's cumulative
  predicate estimates and the search's [J15 rules](#j15-filtered-inner-joins-and-aggregate-inputs).

This cache covers consumers of `RowEstimates`, including the
[J20 placement check](#j20-preserving-aggregate-placement-errors). Other range proofs
for expression safety and estimates for aggregate placement retain their own reads.
Require unchanged orders, search work, diagnostics apart from timers, and memory
retry decisions in the [comparison](../dphyp-comparison.md#j17-sharing-column-statistics).

### 7. Rebuild and integrate

```text
Build(entry):
    if entry is a leaf: return its existing subtree
    left = Build(entry.left)
    right = Build(entry.right)
    orient keys by the input IDs, preserving types and NULL modes
    attach the recorded residuals, mark ID, span, build side and new estimates
    return an ordinary JoinNode over left and right

verify complete predicate and operator coverage before accepting Build(winner)
restore projected names, types, output IDs and order at the region boundary
refresh pruning, then resolve positions at the end of optimization
```

Consume each input occurrence once. Restore reordered columns with a pass-through `Project` only when needed.
Clear stale input estimates and `needed_above` on rebuilt nodes. Validate column provenance before position
resolution, which treats a missing ID as a programming error. A failed eligibility check keeps the original
tree. A broken planner invariant is an internal error. Verify both primary and fallback plans with
`PositionMismatch` in tests.

**J9, opt-in.** Keep DPccp as the binder's order for `dphyp`. Run the new pass after `PushGroupFilters`, the
second `Prune` and the check that unnesting eliminated every dependency. Keep the pre-search root as the
existing memory fallback. Run through `PreserveSharedAggregates` and refresh demand on a changed candidate
before `RewriteUnionAggregates`. Test whether UNION placement changed its own input when deciding whether
to try `PreferGroupedBuild`. A changed join order alone must not suppress that choice. Keep subsequent
guarded, anti and scalar rewrites and the single retry before any rows are exposed.

**J10, primary search.** Construct a cheap legal initial order using the existing greedy path, retaining
binding, correlation slots, predicate placement and output IDs. In this path defer the first
[`ExchangeAggregates`](0032-aggregate-placement.md) until after join search. Recheck its safety on the
normalized expressions, assign fresh IDs and refresh pruning before the remaining alternatives. This keeps
an early partial aggregate from fixing the initial tree. Retain the initial order for ties. For an ineligible
region, keep its existing structure and search eligible children. If a deferred search runs out of budget
or cannot reconstruct a complete plan, fall back to the legacy planning path once for the statement.
Do not recursively invoke DPhyp in that path. Validate that the cheap initial order does not change binding
or unnesting refusals before promotion. Preserve the separate execution retry for memory or a rejected
guarded build.

Extend `JoinOrderSearch` through session options, `query`, `explain`, `bench` and the differential harness.
All entry points must select the same path. No new flag is available from this ADR alone.

| `--join-order` | J9 comparison | J10–J20 | J21 |
| --- | --- | --- | --- |
| `cost` (default) | Binder DPccp with its greedy fallback | Binder DPccp | Post-unnesting DPhyp |
| `dphyp` | DPhyp over the existing plan | Post-unnesting DPhyp over a cheap initial order, subject to the slice and placement checks below | Explicit selection of the new default |
| `dpccp` | Explicit selection of the J9 default | Binder DPccp | Legacy binder search and pipeline |
| `greedy` | Existing greedy path | Existing greedy path | Existing greedy path |

**J11, eligibility and fallback diagnostics.** The J10 comparison left `cost` on DPccp. Many statements
required a second bind, and the statement counters could not identify which decision forced it.
Use [`bench --plan-stats --join-search-details`](../benchmarks.md#diagnosing-join-search) to record
the first cause of fallback and the time spent on each planning attempt. A bounded key scan or an
unnesting refusal can trigger replanning before any region exists. Keep the separate execution retry
out of these counters.

Record each candidate at its child-index path in the input to join search. Distinguish sharing trials
at the same path, the reason for declining a region, search limits, estimated work and peak bytes.
Record whether a proposed replacement survives. Only a barrier above an unverified initial order
requires a new bind. Preserve the actual reason at the decision point, including when a declined
parent depends on the order of its children.

When traversal stops, an optional read-only walk records the first join root in each blocked or
unvisited branch. This inventory makes no claim that reordering there would be safe or beneficial.
Do not run a second search, read additional table statistics or change any planning choice.
Keep detailed records out of ordinary execution and timing comparisons. Publish only redacted
measurements under [ADR 0006](0006-test-strategy-and-data-policy.md).

**J12, plan once under an outermost LIMIT or OFFSET.** In J11 an outer limit could force a second
bind after the first plan had already passed through unnesting and filter pushdown. These attempts
accounted for 85% of discarded planning time in the 99-query comparison on both hosts.

For `dphyp`, use the same test as `ApplyRowSlice` on the folded statement. An outermost LIMIT
(including zero) or positive OFFSET stays above every join through unnesting, even when pushed
through projections and computations. Search stops at this boundary, with or without ORDER BY.
If a provisional join order would require a rebind, the first bind can already use the final
DPccp order. This preserves the choice among tied rows. Validate the whole statement even for LIMIT 0.

J12 used the support check to exclude two cases based on reachable blocks.
[J16](#j16-binding-once-under-an-outer-limit) narrows both exclusions. Ignore unused CTEs.

- A UNION ALL arm can disappear during group-filter pushdown, after the optimizer has chosen
  when to place aggregates. The discarded arm may contain the only provisional join.
- If the statement contains a subquery expression and any nested block with at least three FROM
  inputs, keep the existing path. Binding or unnesting can discard a subquery even though its
  provisional order requested a bounded key scan. The final order may make a different request.
  This conservative test includes nested derived tables and referenced CTEs even if they have
  their own LIMIT. A nested LIMIT alone does not disqualify the outer statement.

Otherwise bind once with DPccp. Mark the root of each connected component with 3 to 12 inputs
before combining components with cross products. A pair has just one split. Above 12 inputs both
modes use the same greedy order. After unnesting, use the DPccp optimization phases if a marked
component remains or binding reserved a bounded key scan. Otherwise retain DPhyp's delayed
aggregate placement and memory retry subject to the [J20 check](#j20-preserving-aggregate-placement-errors).

OFFSET 0 alone leaves no slice. Keep the existing path for a slice inside a derived table, CTE,
set branch or subquery when the outer statement has no slice. Other branches can still be searched,
and a nested slice may disappear. Keep the late checks for those cases and for callers that supply
a provisional plan to `Optimize` directly.

Record `direct_reason = limit_barrier` in the optional details only when the optimizer selects the
DPccp phases. An unnesting refusal precedes this decision and leaves the field at `none`. A direct
decision has no provisional attempt, replan, search trial or region inventory. Measure the saved
work against J11's actual fallbacks with detailed diagnostics off. Confirm the number of input
opens independently of timers.

#### J16 binding once under an outer limit

An outermost LIMIT or positive OFFSET still blocks join search across the statement.
The question for the binder is whether choosing DPccp immediately could change a
decision when a join disappears. J12 excluded every reachable UNION ALL. It also
excluded a multiway join in one derived table if a different part of the statement
contained a subquery expression.

During the existing support walk, record the largest FROM list in each block's subtree.
Take the maximum over derived tables, referenced CTEs, set branches and subquery expressions.
A CTE resolves names at its definition. Visit it once and reuse its maximum at every
reference, even when a later reference is inside a subquery. Keep the existing visit order
so the first error and its source span stay the same.

Keep the provisional path in either of these cases.

- A subquery expression reaches a block with three or more FROM inputs. Even a discarded
  scalar expression can request a bounded key scan in just one order.
- A compound containing UNION ALL reaches such a block and any arm projects a literal.
  Check the first arm too. A filter may remove an arm before the aggregate placement
  decision or during the later group-filter pushdown. Check each compound separately.

A shorter FROM list has no choice of association and cannot trigger the key refinement,
which requires at least two join steps. In an untagged union, a movable predicate cannot
prove an arm empty. `TruthInBranch` needs a visible constant for that proof. The binder
exposes a literal select item as a constant, including a NULL retyped for the union.
A widening cast can carry that constant forward. A projected column does not expose
constants behind its projection. Revisit this test if the binder exposes more constants
or union pruning learns another way to discard arms.

For the remaining statements use J12's single bind and its post-unnesting decision.
The maximum is an upper bound. Only a surviving component marker or a reserved key scan
selects the direct `limit_barrier` path. Preserve validation under LIMIT 0, the nested-slice
rules, retry behavior and `direct_reason` accounting. The
[comparison](../dphyp-comparison.md#j16-binding-once-under-an-outer-limit) checks plans and answers
separately from detailed counters and timing.

#### J18 searching below a fixed inner join

A [declined parent](../dphyp-comparison.md#j11-eligibility-and-fallback-diagnostics) can
hide a multiway region below a group or a UNION ALL. A lone INNER has no alternative
association. Its build side can still depend on provisional child estimates. An empty
build can skip the probe side entirely. Reversing the build can therefore expose a
checked cast even in a sibling with no join of its own.

Keep the parent's build side when all of the following hold.

- Extraction found exactly one INNER, with a fixed order, at least one key and no
  residual. Carry this decision through the direct projections covering the join.
- Both complete inputs pass the traversal checks down to scans. Require keyed INNER
  joins throughout those inputs. Check filters, computed expressions, residuals and
  aggregates on both sides. A nested LIMIT, an order-sensitive aggregate or an
  unproved expression blocks the exception.
- Each child independently passes the usual search and sharing rules. A failed
  proof for a provisional child or an exhausted budget still discards all the
  statement's choices and triggers one DPccp rebind.

For a Compute above or inside a region, allow an integer column through BIGINT
times a DECIMAL literal in either order when multiplication preserves the literal's
scale. The executor multiplies unscaled integers. The binder may cap precision at
18 or 38 digits. Multiply both endpoints of the column's full type range by the
unscaled literal with checked Int128 arithmetic and require both products to fit
the result precision. This covers the whole interval even for a negative factor.
Keep the existing rules for DECIMAL columns, join residuals and other rewrites.

The [comparison](../dphyp-comparison.md#j18-searching-below-a-fixed-inner-join)
separates a completed child search from a change of order or a change of physical
plan. Keep `cost` on DPccp.

#### J19 promotion assessment

Use the [promotion criteria](#verification-and-promotion) to compare the two explicit
modes on the same build. Check the [J18 cases](#j18-searching-below-a-fixed-inner-join)
on Linux too. Separate three questions in the [report](../dphyp-comparison.md#j19-promotion-assessment).

1. Can changing which input runs first change a result or an error?
2. Which statements actually used DPhyp, and which of those chose different orders?
3. At equal budgets, how did execution, planning, peak memory, retries and final failures change?

The first check exposed a missing precondition in the DECIMAL widening rule. An
exact type conversion preserves every value *within* the source precision. A file
can contain an integer outside that interval. For example, 10000 fits in the
physical INT32 of DECIMAL(4,2). Rescaling it to DECIMAL(5,3) produces 100000,
one unit beyond the target's maximum unscaled value. The executor checks this
conversion. A plan with an empty build may skip the offending row entirely.

Before admitting a DECIMAL widening during join search, prove that all non-NULL
source values fit their declared precision. Reuse exact bounds or the existing
literal and arithmetic proofs. Without a proof, retain the barrier. A same-type
copy needs no conversion. Apply the rule to explicit casts and implicit CASE
conversions in computed inputs, expressions above a region and join residuals.
Keep J18's multiplication rule specific to Compute. Preserve the existing
binding and unnesting rules in both modes.

A residual reads both inputs before the join forms its output. Check ranges
on both sides of that join, including the hidden right input of SEMI, ANTI
and MARK. Keep ordinary visibility rules within each input. A range proof
does not relax structural restrictions such as the exclusion of FULL residuals.

**Keep `cost` on DPccp.** The [comparison](../dphyp-comparison.md#j19-promotion-assessment)
met the performance and memory criteria. A separate [error comparison](../dphyp-comparison.md#why-promotion-is-blocked)
failed on both hosts. The existing D25 test expects overflow on an unmatched
row because DPccp moves an aggregate argument below a join. DPhyp checks the
argument after normalization and leaves it above the join. It returns groups
instead. Resolve the error contract for partial aggregation before promotion.
Keep explicit DPccp coverage in both serial and parallel tests after any switch.

#### J20 preserving aggregate placement errors

Preserve [ADR 0032](0032-aggregate-placement.md) and the existing D25 expectation.
When the early optimizer moves a partial aggregate below a join, it also moves the
expressions feeding that partial. An overflow can then occur on an input row with no
match. Omitting the partial can hide that error. Forcing a partial on a different
join order can introduce one. Keep the original placement decision in either case.

Check grouped aggregates after unnesting and UNION branch pruning, before the first
exchange. A group needs an argument to select an input, and every call must support
the exchange. AVG has no partial rewrite here. Follow Compute nodes and candidate
joins, including computations between joins. Check the expression after arithmetic
normalization and the accumulator separately. Reuse physical column ranges from
the statement's `RowEstimates` even when a column lacks statistics. A provisional order can change the
side, keys, residuals and cost verdict. Inspect both branches and leave the final
decision to the existing exchange pass. This conservative check can retain the
original phases for a statement whose exchange ultimately declines.

If a value error is possible, use the same optimizer phases as DPccp for the whole
statement. With no remaining provisional component, keep the bound tree and record
`direct_reason = aggregate_placement`. Otherwise rebind once with DPccp, recording
`fallback_stage = placement` and `fallback_reason = aggregate_placement`. Both decisions
precede region enumeration.

An outer slice takes priority. If it already selected the DPccp phases, keep its
`limit_barrier` reason. If it still covers a provisional component, save the input
to the early exchange. The slice will force a rebind unless group-filter pushdown
removes the last such component. Only in that case check the saved input after
the traversal stops at the slice. This avoids reading argument statistics for
plans the slice discards. A placement fallback after this trial keeps the
traversal diagnostics.

Safe partials retain delayed placement and the existing retry. Recheck each argument
where it would move. A late opportunity such as a projection that restores column
order must also prove DECIMAL widening safe. Keep the additional integer times
DECIMAL proof specific to join search Compute nodes.

Run the unchanged aggregate placement SQL logic file with both planners in serial
and parallel. Compare errors on matched and discarded rows, results when placement
is blocked, retry plans, and the [two-host comparison](../dphyp-comparison.md#j20-preserving-aggregate-placement-errors).
Keep `cost` on DPccp in J20.

#### J21 making DPhyp the default

Select DPhyp for the default `cost` mode. The [J20 comparison](../dphyp-comparison.md#j20-preserving-aggregate-placement-errors)
resolved the error discrepancy, found repeatable gains on selective synthetic joins
and saw no sustained execution regression above both review thresholds. Search
coverage remains limited on the analytical sets. Retain the conservative statement
fallback, the existing work and memory limits and explicit `--join-order dpccp`.
Use that option to restore the previous planner for a query or a session.

Keep the four public mode names. Use one decision in `plan_options.h` for the
initial order, the slice and aggregate placement checks, post-unnesting search and
the on-demand execution retry. Omitting the option and specifying `cost` both
record `cost` in benchmark metadata. Explicit `dphyp` keeps its own name.
The DPccp rebind and retry select `dpccp` explicitly so they cannot reenter DPhyp.
Keep `greedy` unchanged.

Call `BindAndOptimize` to plan a complete statement. A raw `Bind` can now yield
a provisional order by default. A caller that passes just that tree to `Optimize`
cannot recover the original SQL when a rebind is required. In that case the
optimizer returns an error rather than executing an unverified order.

Exercise the default in the ordinary suites and keep the second serial, parallel
and random differential runs on explicit DPccp. Select DPccp in tests of the
binder's exact tree or a rewrite before post-unnesting search. Compare the default
against explicit `cost` and `dphyp` on both hosts, including answers, physical
plans, search decisions and retries. Check both explicit planners against J20
and [measure the default against DPccp](../dphyp-comparison.md#j21-making-dphyp-the-default).

**Memory criterion for review.** The [main sweep](../dphyp-comparison.md#memory-and-retries)
met the matched-budget criterion on both hosts. The repeats did not meet it
for every pair. On Linux with 16 threads and 4 MiB, J18 case 5 failed only
with the default in one of 16 `query` pairs and four of 16 `bench` pairs.
It failed only with DPccp in four and five pairs respectively. All single-threaded
controls passed. Both planners also varied on this case in J20. The criterion
below still applies. Before merging J21, the accountable reviewer must decide
whether to accept this specific exception or keep DPccp as the default until
the parallel failures are resolved.

## Implementation order

Each row is a planned PR with its own tests. J1–J8 can exercise private planning entry points without
changing the default. Keep the existing DPccp implementation available as a control.

| PR | Requires | Change and completion criterion |
| --- | --- | --- |
| J1 | This record | Extract shared statistics and cost interfaces. Define graph and predicate identities. Existing DPccp plans and estimates remain unchanged. |
| J2 | J1 | Add DPhyp traversal and an exhaustive split oracle. Match legal partitions and minimum costs on small graphs, including the simple DPccp case. |
| J3 | J2 | Extract logical regions and rebuild the input tree. Round-trip aliases, self joins, opaque children and repeated projections with identical outputs and valid positions. |
| J4 | J3 | Search inner joins, inferred equalities and multi-relation predicates. Demonstrate a cheaper legal bushy tree and account for every residual exactly once. |
| J5 | J4 | Implement CD-C for LEFT, SEMI and ANTI. Prove the two-key example admits both orders. Exercise selective and unselective inputs and forbidden rotations. |
| J6 | J5 | Add strict FULL cases. Verify both logical orientations, padding and duplicates, including the empty middle input counterexample. |
| J7 | J5 | Admit MARK and both NULL-aware kinds. Check all three truth values, empty sets, complete matching inputs and downstream mark consumers. |
| J8 | J5 | Admit SINGLE and ONE-ROW with structural proofs. Verify duplicate-match errors on surviving probes and their absence on eliminated probes. |
| J9 | J6–J8 | Integrate the opt-in path and comparison modes. Publish redacted correctness, planning, runtime and memory comparisons. Calibrate provisional settings. |
| J10 | J9 | Move the primary search, repeat the comparisons with the cheap initial tree and deferred aggregate placement, then switch the default only if justified. |
| J11 | J10 | Attribute fallbacks by query and region. Account for discarded work and unvisited branches, repeat the comparisons and verify that detailed diagnostics preserve plans, counters, results and errors. |
| J12 | J11 | Avoid replanning under an outermost LIMIT or positive OFFSET when the final order is known. Verify a single bind, preserve nested searches and error spans, and measure planning and execution against J11. |
| J13 | J12 | Price live build columns and gathers in directed regions. Compare work estimates, operator profiles, timings, answers and memory failures against J12 and DPccp on both hosts. |
| J14 | J13 | Estimate concurrent build memory in inner and directed regions. Prefer a fitting order, report peaks, and compare retries, failures and planning overhead at matched limits. |
| J15 | J14 | Combine discrete scan restrictions across distinct domains in multiway inner joins. Remove redundant permutations below aggregates. Check plan choices, build widths, memory failures and timings against J14 and DPccp. |
| J16 | J15 | Narrow the UNION ALL and subquery exclusions for an outermost LIMIT or OFFSET. Check input opens, discarded arms, key reads, plans, answers and planning time. |
| J17 | J16 | Profile join planning and share physical column ranges and domains across binding and search. Check footer reads, missing hints, planning time, plans and memory behavior. |
| J18 | J17 | Search independent children of a fixed INNER after proving both inputs safe. Test empty builds, decimal overflow, child budget failures and eligibility with and without diagnostics. |
| J19 | J18 | Prove DECIMAL widening safe during join search. Check errors with empty and nonempty builds and assess promotion against explicit DPccp on both hosts. |
| J20 | J19 | Preserve D25 errors across join modes. Check early and deferred placement, run the placement suite in both modes and repeat the comparisons. |
| J21 | J20 | Promote DPhyp to the default cost search. Retain explicit DPccp tests and rollback, verify the execution retry and compare both hosts. |

Update the architecture, SQL and CLI documentation with the PR that changes each behavior. A failed
promotion comparison leaves the current default in place. The explicit legacy selection remains a way to
diagnose a regression after promotion.

## Verification and promotion

### Correctness

1. Independently enumerate every subset and split on small graphs. Compare the set and multiplicity of
   connected pairs and the winning cost. Include chains, stars, cycles, cliques, reversed numbering, overlapping
   and subsumed endpoints, a forbidden nonrepresentative vertex and a hyperedge whose far side cannot be built.
   Verify the 12/13 boundary, both work limits, ties, unknown estimates, saturation and disconnected components.
2. Independently generate the closure of tiny operator trees under the admitted local identities. Compare
   against conflict detection without sharing its applicability routine. Include a positive move and the
   corresponding counterexample from section 4 for each join kind. Exercise conditions with NULL-equal keys,
   non-strict expressions, mixed joins, nested subqueries and multiple matches.
3. Check logical and physical plans, output names, types, IDs and order, absence of free variables and
   dependent joins, and stable `EXPLAIN` on repeated optimization. Check sharing, dynamic filters, explicit
   build ratios, guarded builds and the single memory retry. Verify that small budgets cannot expose partial
   results or hide evaluation errors.
4. Compare both search modes with DuckDB on original SQL logic tests and seeded differential cases. Exercise
   the existing serial and parallel suites at their different batch sizes. Compare bags for unordered
   results and specified order where applicable. Compare error kinds and spans between antb1 modes. Generate SQL
   expectations with `pixi run slt-complete` and review any regenerated CLI goldens. Run `pixi run check`
   for each PR and the Linux `pixi run check-full` for changes requiring it, including CMake registrations.

### Performance

Use the [standalone static build](0033-standalone-static-binary.md) and the [benchmark procedure](../benchmarks.md).
Interleave modes on the same inputs and binary with fixed memory, batch size, threads and cache conditions.
Record the median of at least five measured runs per mode. Include synthetic fan-out, selective and
nonselective existence tests, dense graphs and the available redacted analytical suites. Follow
[ADR 0006](0006-test-strategy-and-data-policy.md) for all reports.

Measure bind plus optimization separately from execution using session timings. Instrument the search in
the benchmark harness for planning time, visited pairs, retained states and fallback reasons. Compare
estimated and actual intermediate rows, build sides, tracked peak memory and end-to-end time. Time ordinary
execution separately from profiling. Verify how often DPhyp actually ran so fallback cannot mask a regression.

Require unchanged correctness and error behavior, no new out-of-memory failures at matched budgets, and
repeatable reductions in intermediate work and execution time on representative decorrelated and non-inner
cases. Demonstrate bounded planning on adversarial graphs. Use these **provisional review thresholds** for
the default switch, subject to J9 calibration. Keep the geometric mean of per-query execution-time ratios
at or below 1.03 in each suite. Investigate and resolve individual slowdowns exceeding both 10% and 50 ms.
Report planning overhead and memory separately even when execution improves. These are criteria for the
promotion decision, not timing assertions in hermetic tests.

## Consequences

The search can price joins that were invisible during binding and preserve the predicate dependencies that
made them safe. The graph, conflict rules and richer memo state add planning work and more ways for an
estimate to select an expensive build. Bounds and an executable fallback limit that exposure. Better
estimated cardinality alone does not guarantee better performance. A new order can change dynamic filtering,
hash-table layout, parallel pipelines, shared work and the cost of aggregate placement.

Some legal plans will remain unreachable. The conservative matrix, totality checks and intact right inputs
limit the first search space. Extending it requires a proof, a counterexample to the weaker rule and a
measurement. The paper's completeness result for its core operators does not extend automatically to
antb1's additional operators or its evaluation constraints.

## Alternatives considered

- **Keep binder DPccp.** It handles ordinary inner blocks well but never sees the motivating semi join.
- **Always run both searches.** This supplies a strong comparison tree for J9, but pays for two searches
  and can commit early to an aggregate placement.
- **Reorder only inner joins.** Simpler legality checks leave the motivating directed edge fixed.
- **Enumerate all subsets and splits.** Valuable as an independent test oracle. It spends work on
  disconnected pairs even for sparse graphs.
- **Adopt a Cascades-style optimizer.** Joint search over logical rewrites and physical properties could
  compare more alternatives. It would also require migrating unrelated passes and their safety checks.
  This decision confines enumeration to join order and retains the existing physical planner.

## References

- Guido Moerkotte and Thomas Neumann, [Dynamic Programming Strikes Back][dphyp], SIGMOD 2008.
  Sections 2–3 describe hypergraph neighborhoods and connected pairs.
- Guido Moerkotte, Pit Fender and Marius Eich, [On the Correct and Complete Enumeration of the Core Search
  Space][conflicts], SIGMOD 2013. Sections 3–6 cover operator identities, conflict detection and graph construction.
- [MySQL's DPhyp implementation notes][seeds] discuss the exclusion of earlier complement seeds.

[dphyp]: https://15721.courses.cs.cmu.edu/spring2018/papers/16-optimizer2/p539-moerkotte.pdf
[conflicts]: https://15721.courses.cs.cmu.edu/spring2019/papers/23-optimizer2/p493-moerkotte.pdf
[seeds]: https://dev.mysql.com/doc/dev/mysql-server/9.7.4/subgraph__enumeration_8h_source.html
