# 31. Runtime knobs: a decision switchable without a rebuild, globally and per operator

Date: 2026-10-19

## Status

Proposed

## Context

The maintainer wants to measure a decision on one binary, leave the defaults everywhere except one
operator, or disable a feature globally and restore the usual policy at one operator.
[ADR 0026](0026-join-performance.md)'s C12 needed four builds to compare changes. A rebuild also makes
it hard to ask what an earlier optimization contributes once a later one ships.

The CLI already carries global controls such as `--join-order` and `--build-side-ratio` into
`plan::BindOptions`. It stores the ratio multiplier in hundredths. `--batch-size`, `--threads` and
`--memory-limit` can also affect costing. A local control needs both a name for the decision and a
way to find the same input again. `ColumnId` identifies a column within a plan.
[ADR 0045](0045-planner-tracing.md)'s numeric `node_id` links events to snapshots within one try.
Neither identifies a subtree across binds.

`exec::BuildPhysicalPlan` accepts a logical plan, profile and optional trace.
It rewrites inputs and can build operators lazily in per-part factories on worker threads. A decision
can outlive the original pointer or occur several times. The engine may also abandon a whole execution
and select a different tree. A non-fatal diagnostics channel is needed to tell a caller which settings
actually reached the result.

**Update (2026-12-19).** The original proposal used readable operator and relation names, refused
ambiguous matches and offered a positional tiebreaker. It limited local settings to execution. The
maintainer now wants structural IDs in traces for later planner decisions as well. Two filters over one
relation can differ by one literal. An unrelated edit can move a tiebreaker. We trade hand-typed names
for copyable selectors that include parameters and input dependencies. Resolving at a rule's input
lets the rule change its output without invalidating its own target. This proposal still needs
maintainer review under [ADR 0001](0001-record-architecture-decisions.md).

## Decision

This is a design proposal. K1 and K2 expose identities and lookup. K3 and K4 introduce settings.

### Rule 1. Register each decision and prove it affects work without changing answers

Keep a closed registry of names, types, domains, defaults, phase, decision site and allowed scope in
`common`. The registry is plain data. Parsing returns `std::expected`. The engine reports diagnostics
independently of profiling or tracing. A decision site identifies the rule and, for repeated planner
passes, the specific invocation in the pipeline.

Enumerate the registry in tests. For every knob require byte-identical answers with and without the
setting and at least one fixture where a profile metric changes. Also prove that a local setting leaves
its own **input** selector valid. For execution settings compare the entire selected logical tree.
For a planner setting compare the pass entry before the rule reads it. A changed output is allowed.
Check a disabled site, an untouched sibling and a retry. A knob that nobody reads fails these tests.

### Rule 2. Keep the existing safety gates

A switch accepts `auto` (the normal policy) or `off`. A local `auto` can restore the normal gate under a
global `off`. It cannot force acceptance. Numeric controls can tighten resource limits only. Validate
values before arithmetic. Keep resource and correctness checks even on a unique ID match.

| Candidate | Phase and scope | Constraint |
| --- | --- | --- |
| Join order and build-side ratio | Planner, global today | Changing search inputs may change shape |
| `metadata_count` in `CountStarToRowCount` | Planner, global or one Aggregate | Step 5 consults the setting only for a sole global COUNT(*) directly above a scan with an exact count |
| `shared_subplans` at physical materialization | Execution, global only | Keep the planner's cost and safety checks. Defer local control until a group identity is defined |
| Probe row-filter attachment in `KeyScanOf` in `src/exec/physical_planner.cc` | Execution, candidate for a single owning logical join | Disable only this attachment. Preserve the independent part-pruning path |
| Group filter attachment, key publication, direct layout | Execution candidates | Prove each separately. Never loosen the memory gates |
| `kFilterBuildShare` | Execution, currently a divisor | A share must be at least one. Use the switch for disabling |

[ADR 0029](0029-dynamic-join-filters.md) separates filtering rows from skipping parts.
[ADR 0030](0030-shared-sub-plans.md)'s sharing can commit a query to the materialization limit.
Forcing direct layout can defeat `Affordable`. Keep `GroupTable::kPartitions` permanently excluded.
It affects top-N tie selection and must be a power of two. Violating the latter check can abort.

### Rule 3. Resolve at the decision input and carry the binding

A **stable ID** describes one logical subtree. A **selector** is the address of one occurrence in a
particular tree. A **binding** is a run-local handle to a resolved setting. The lookups below work
without a trace. Use the registry's decision site plus the occurrence's absolute input path in the
chosen root to allocate a handle. Keep the root and its path index alive through resolution.

1. **Planner.** Resolve all selectors for this site once on entry, before changing any node in this pass.
   To obtain the selector, record `--trace decisions --trace-plans all --trace-full --trace-out private.jsonl`.
   Inspect the **before** tree of the intended pass, attempt and trial. Use the initial bound tree for step 1.
   Final EXPLAIN can lack that node, especially after unnesting or pruning. An earlier rule can remove a later target.
2. **Execution.** Resolve on the optimized logical tree selected at each session run boundary, before
   `BuildPhysicalPlan`. Re-resolve on a conservative retry even with the same root, a saved pre-search
   tree or a fresh bind. Use the final logical `explain --addresses` for the usual plan and the
   `execution.mode` root for a retry.
3. **Physical rewrites.** Carry immutable handles alongside input occurrences. When a physical rewrite
   rebuilds a node with `WithInputs`, transfer the handle only with an explicit one-to-one mapping for
   that decision. `PreparePhysicalJoins` can change build side while preserving the logical owner.
   `Substituted`, `RewriteRankNeighbors` and sharing replacements must identify the surviving owner
   explicitly. Drop a binding when its site disappears, ownership is unclear or occurrences are fused.
   A synthetic scan or combined producer inherits no binding by name or by default.
4. **Within a run.** Copy the handle and validated values into operators, lazy part factories and
   local fallback closures. Reuse that binding on an operator retry, even without a trace. Never hash
   or re-resolve on a worker. If one occurrence cannot be isolated, decline its override.

A sweep is valid for comparison when the SQL, registered schema, statistics, planner version and
planner-relevant settings are controlled. Record those inputs, including join policy, thread count,
batch size and memory limit. Varying one is supported, but a different chosen shape can legitimately
lose a target. Resolve again and inspect the outcome. These inputs are not a query-wide salt.

### Rule 4. Freeze the v1 structural encoding

Compute IDs bottom-up. Print `Kind:v1:<32 lowercase hex digits>`. Hash the domain `antb1:plan:v1`,
frozen kind name, ordered count and canonical child digests, then the node parameters. Use the full
canonical XXH3-128 output with the default seed. Freeze the kind names and numeric tags independently
of EXPLAIN, enum ordinals and iteration order. Use one-byte enum tags and presence flags,
little-endian fixed-width scalars and unsigned 64-bit counts for lists and byte strings. Encode
expression kinds, literal alternatives and reference origins as length-prefixed byte strings.
Thus adjacent strings, absent values, empty lists and typed NULLs have distinct encodings.
An encoding or identity change requires a new version. True digest collisions are possible and
cannot be detected by checking the digest again. An ID is never evidence that a semantic or safety check can be skipped.

| Logical fields | Included in v1 | Excluded or unavailable |
| --- | --- | --- |
| All nodes | Frozen kind and children in logical input order, including repeated edges | Pointers, source spans, output and allocator IDs, aliases, display text |
| Scan | ASCII-lowercased registered name and projected fields in order by exact schema name and SQL type | File paths, physical indices, table objects and statistics. Missing, duplicate or unsupported projected fields make the scan unavailable |
| RowCount | Registered name | File location, row count and output ID |
| Reads and predicates | Typed input reference, predicate kind, comparison, operands and literal lists | Resolved physical indices, names and qualifiers |
| Compute and Project | Ordered expression trees, result types, column or constant alternatives | Labels and output ID numbers |
| Expressions | Operator, function, typed operands in order, CASE arms and optional ELSE, casts and Boolean operations | Derived names and spans |
| Filter | Ordered predicates | `needed_above`, including unknown vs empty, is parent demand |
| Join | Kind, ordered left and right keys, `null_equal` per key and residual expressions | Mark ID, `build`, `order_source`, `estimate`, `left_input_estimate`, `right_input_estimate`, `needed_above` |
| Join implementation hints | No additional fields | `verify_dimension_business_field`, `prepare_probe_build_first`, `shared_group_prefilter`, `routes_periods`, `build_row_limit` and `probe_row_filter` are guards, routing, resource or execution choices |
| DependentJoin | Kind and optional membership pair, correlation through the right subtree | Mark ID, `middle_key` and `guard_membership`. The last two constrain legal rewrites and must still be checked |
| Aggregate, GroupAggregate, GroupingSets | Ordered keys, calls with kind, argument and result type, grouping sets and GROUPING argument indices | Generated key and result IDs |
| Sort and Limit | Ordered keys, direction, NULL placement, optional limit and offset | Derived costs |
| Window | Kind, aggregate, result type, arguments, partitions, order, frame and whether omitted | Generated result IDs |
| UnionAll and SetOperation | Ordered per-branch reads and postfix set formula with input index or operand count | Output IDs |
| Output metadata | Bound types and resulting expression values where consumed | `stored_as_float` and `null_item` are binding metadata. Their effects on folded values and types are included |

Preserve the distinction between named and direct sources in the plan schema. Only a name binding
sets `registered_source` on `ScanNode`. Preserve it through rebuilds and copy it to `RowCountNode` in
`CountStarToRowCount`. A quoted registered name can spell a path. Deriving origin from its spelling
would confuse it with a direct path or glob. Synthetic scans such as `shared` and `rank-neighbors`
lack registration. An unavailable input prevents addressing its dependents. Independent branches
remain addressable.

A type includes its v1 tag, precision and scale. Encode integer and date values and unscaled decimals
as 16-byte two's-complement integers. Preserve all IEEE binary64 bits, including signed zero and NaN
payloads. Use exact string bytes and an explicit typed NULL tag. Unsupported source types have no
portable encoding. Never use Arrow's internal type fingerprint as an ID component.

Resolve each column ID to the logical input number and that input's output slot. Operand-local predicate
indices refer to the expression's own operand list. For a free read, walk enclosing dependent joins
from their right sides to the supplying left input. Include the number of such scopes crossed, that
left digest and its output slot. Reject a missing or conflicting binding, including a subtree used
under different outer owners in one graph. The ordinary optimizer works on trees. The API also handles
shared immutable inputs and trace snapshots that form a DAG. Count every path to a shared node.

Keep exhaustive visitors and enum switches, a compile-time check for new node fields and synthetic
reference vectors for every node kind. Require explicit field classification when the schema changes.

### Rule 5. Select exactly one occurrence and report the outcome

```text
version  = "v" positive-decimal
id       = Kind ":" version ":" 32-lowercase-hex-digits
selector = id [ "~" id "/" index { "/" index } ]
setting  = name [ "@" selector ] "=" value
```

`Kind` is the frozen case-sensitive operator tag. The only supported version is `v1`. An index is
unsigned decimal and zero-based. Decimal components have no leading zeros except the index `0`.
Names and values come from the registry. A bare ID must occur once.
For a duplicate, print the nearest unique addressable ancestor ID and relative input path after
`~`. Verify both anchor uniqueness and the destination ID. Never fall back to another occurrence.
Print `unavailable` if no safe selector exists. A changed anchor can invalidate a qualification.

A valid local setting takes precedence over the global setting within the safety envelope. Reject
duplicate settings for a knob at the same scope as usage errors, even when two selectors first turn
out to identify the same occurrence during resolution. Collect all matches before applying any.
Unknown names, malformed syntax and invalid values are usage errors. Well-formed selectors with an
unsupported version fail resolution.

| Outcome | Meaning for the selected decision |
| --- | --- |
| Applied | Exactly one target resolved and the retained site read the setting |
| Unresolved | No eligible occurrence, missing binding, stale path or unsupported version |
| Ambiguous | The target or anchor has multiple occurrences without a valid qualification |
| Resolved but unread | The selected occurrence never consulted the knob |

Record the knob, site, attempt, trial, run, outcome and disposition for each evaluation. The session
thread combines per-part read flags by logical OR, after workers join. Exclude abandoned part retries,
schema samples and discarded trials. Workers never hold a trace sink. Preserve failed, superseded and
discarded evaluations as history. Only the surviving planning lineage and final successful execution
determine the verdict. A read in a failed speculative run remains a discarded read. A conservative
retry that skips the site records its own unread outcome. In the reverse case only the retry's read
counts. A retained decline after a read still counts as a read.

Return diagnostics even with tracing off. Optional trace evidence uses fixed labels and numeric
ordinals, never selector or value strings. Keep the knob verdict separate from `TraceOutcome`, which
describes the planner action. Without strict mode, warn on unused or unresolved settings and return
the normal result. In JSON mode collect warnings into one structured diagnostics object on stderr.
With `--knobs-strict`, evaluate after completion, withhold normal stdout and report a query error
(exit 1) if any requested setting lacks an applied verdict. Parse and duplicate errors use exit 2.
An actual query failure retains its original exit code. Preserve the single error object in JSON mode
under [ADR 0005](0005-error-boundary.md).

## Consequences

- Keep the implementation in `plan`. Use the header-only XXH3 implementation in
  `<arrow/vendored/xxhash.h>` from the pinned Arrow dependency, with inline linkage confined to
  `stable_id.cc`. This introduces a dependency on a private Arrow header within the existing
  `Arrow::arrow_*` allowance. There is no separate system library, module edge or runtime download.
  Check header availability, reference vectors, source inclusion and licence coverage on Arrow upgrades
  and static builds under [ADR 0033](0033-standalone-static-binary.md) and
  [ADR 0034](0034-licence-and-static-sources.md). A missing header requires an explicit replacement decision.
- Default EXPLAIN and query output stay unchanged. Logical `explain --addresses` prints private
  selectors. Only `--trace-full` with snapshots includes `node.stable_id`, with JSON null for an
  unavailable ID. Anonymous and workload exports omit it. No ID computation on the ordinary path.
- IDs reveal equality across queries and can expose a guessed literal. Never commit, paste, publish or
  upload IDs, selectors, traces or commands containing them from ClickBench or TPC-derived workloads.
  Use synthetic examples, goldens and test vectors under [ADR 0006](0006-test-strategy-and-data-policy.md).
- K3 adds a diagnostics channel and passes execution bindings to the physical planner. Settings
  can appear in process arguments, so treat command histories as private too.

## Plan

- **K0** records this design while the ADR remains Proposed.
- **K1** implements structural IDs and selector resolution. Test fresh binds, local edits, ordered
  inputs, build-side ratio, duplicates, DAGs, correlated reads, source provenance and stale selectors.
- **K2** exposes IDs in private snapshots, logical EXPLAIN, the viewer and offline analysis. Test old
  recordings, privacy, retries and round trips across binds.
- **K3** adds the registry, diagnostics, `--set` and strict mode. The global layer can ship independently.
  We prioritize K1 and K2 because the immediate request is to locate planner decisions in traces. Start
  with the ordinary probe row filter at a single join, gated on the safety tests and a profile witness.
- **K4** adds the first proven planner override. Resolve before rewriting and test earlier target
  removal and superseded attempts.
- **K5** perturbs eligible settings per seed in `diff-random` and compares answers.
- **K6-A** builds the paired benchmark driver and measures the ordinary probe row filter from
  ADR 0029 globally and at individual joins (K6.1 and K6.2).
- **K6-B** adds a global sharing switch for ADR 0030 and measures the two decisions together
  on one binary (K6.3 through K6.5). Balance run order across the four combinations, then present
  the evidence for a maintainer decision on status.

### K3 implementation

[Runtime knobs](../sql-subset.md#runtime-knobs) describes the CLI and session interface.
The first execution switch, `probe_row_filter`, applies to the ordinary choice in `KeyScanOf`.
Resolution builds an execution copy of the selected tree. Only joins with settings and their
ancestors need copies. A qualified selector can split two visits to one shared node. Annotations
preserve logical trace IDs and never participate in the structural digest. Build-side changes retain
the join owner. Fusion and producer sharing drop occurrence-specific overrides and use the global
policy if present.

Choose the ordinary row filter and independent pruning and additional filter candidates first.
Leave an existing filter in place if disabling it could expose an error in the probe pipeline.
For an eligible scan, `off` clears the ordinary attachment without admitting another candidate into
its slot. Opening the reader records a read even if sampling later declines the filter. A schema
sample or a pruned part records none. Stage reads with the task and publish only accepted work.
Each drain starts with fresh read flags. Strict checks run after a successful statement and ignore
the history of abandoned runs.

### K4 implementation

The first planner switch targets [step 5](../optimizer-pipeline.md#unnest-and-simplify).
It has one invocation per optimizer attempt, before the planner starts trials and before it
saves an execution fallback. Disabling the rewrite keeps the original aggregate and its column IDs.
The ordinary aggregate counts the rows of the scan with no projected fields after pruning.
This gives a direct profile comparison against the metadata lookup. Both plans return the same
integer, including zero on empty input.

Use the same resolver for both phases. Collect evaluations and check aliases against the whole
input tree before applying any setting for that site. Pass each occurrence its path through this
tree during the rewrite. Replacing an earlier sibling cannot invalidate another match.
An earlier pass may already have removed the target, in which case resolution fails at step 5.

Planner evaluations use run 0. A DPccp rebind or fresh memory replan receives a separate attempt.
A failed replan leaves its evaluations discarded and restores the saved plan's attempt. Duplicate
settings discovered on the new input still fail as usage errors. Execution run numbers continue
across a replan. Strict mode considers only the selected planning attempt and the accepted drain,
or the selected attempt alone for a non-executing EXPLAIN. The
[usage guide](../sql-subset.md#runtime-knobs) describes selectors, diagnostics and examples.

### K5 implementation

[`pixi run diff-random`](../testing.md#random-differential-tests) keeps the unmodified antb1
answer and checks it against DuckDB first. Each passing case runs once more with one global
switch disabled or all eligible switches disabled together. The registry supplies the switches
that default to `auto` and accept `off`. A separate random stream uses the seed and original
case index so a shard and a single-case replay choose the same settings without changing the SQL.
The sessions use the same tables, join search, batch size and thread settings.

The two antb1 answers must agree exactly on types, NULLs and canonical values in output order.
The extra comparison ignores timings and memory. Even an unread setting must preserve the answer.
Count an application once per case only when the retained diagnostics show a read. Report the first
such case for each switch so a maintainer can replay it. Per-operator selector and retry coverage
stays in the engine tests, where fixtures can guarantee a particular owner and decision site.

### K6-A implementation

The [paired measurements](../probe-filter-comparison.md) use the same setting scope for both
`auto` and `off`. This includes the cost of resolving a local selector on both sides. A separate
run without settings supplies the reference answer. Measure the global policy directly because
disabling one filter can change the work left for other filters.

Discover addresses on the selected logical tree. Time a target only if the retained execution
consults its setting. Check actual scan work in separate profiles because sampling may still
decline a filter. The comparison leaves part pruning, group filters and other independent
choices under their existing policies.

### K6-B implementation

`shared_subplans` controls admission of [ADR 0030](0030-shared-sub-plans.md) producers.
The physical planner makes that decision when building an execution, after the logical plan
has been selected. Changing the logical cost threshold would also change which inputs survive
optimization. Keep it fixed so both arms see the same logical tree and structural IDs.

Bind a single setting to the execution copy of the whole plan. Record a read when the search
returns a nonempty set of materializable groups. With `off`, build independent readers before
installing any sharing guard or deferred window. Keep the deferred dimension proof and pass
the policy to both its candidate and its fallback. A schema-only build cannot mark the setting
as read. Each new drain receives a fresh read flag under rule 5. There is no per-reader selector.

The [sharing comparison](../sharing-comparison.md) measures the two global switches together.
It complements the [individual join measurements](../probe-filter-comparison.md). Both use
the same answer checks and retained diagnostics. See the [usage guide](../sql-subset.md#shared-subplans)
for command scope and profile counters.

**Recommendation for maintainer review.** Accept the interface with the current `auto`
defaults. K6-A showed that a global filter change can hide opposite effects at individual
joins. K6-B showed that sharing can reduce execution time while increasing peak memory.
The two measurements together support retaining scope, read diagnostics and separate work
counters. Keep the thresholds and group identity question separate from the status decision.

## Alternatives considered

- **Readable relation names with a tiebreaker.** Convenient to type, but fragile under repeated aliases,
  different predicates and unrelated insertions. The original survey of `pg_hint_plan`, SQL Server plan
  guides and Oracle baselines informed the global controls. Query-text keys cannot select a
  subtree that survives a query edit.
- **Sharing keys.** ADR 0030 can ignore scan projections and decline entire operator families. Its
  equivalence rules are deliberately different.
- **Sequential IDs or paths alone.** Binding order and root-relative paths can shift. A qualified
  selector anchors its path in a verified subtree.
- **`std::hash`, per-process salts or shortened digests.** Replay needs fixed output across processes
  and hosts. A local filename breaks portability. Truncation increases collision risk.
- **SQL settings and environment variables.** The current parser accepts a single SELECT statement.
  Explicit CLI and session options keep settings separate from SQL and make experiments reproducible.
