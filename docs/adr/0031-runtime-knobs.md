# 31. Runtime knobs: a decision switchable without a rebuild, globally and per operator

Date: 2026-10-19

## Status

Proposed

## Context

- **The problem, stated by the maintainer.** Decisions are activated unconditionally or by a heuristic; a few can be
  overridden from the command line, and those are global. The ask is for knobs adjustable **without patching source
  or rebuilding**, so a feature can be switched off and its profit measured *even once later optimizations land* --
  and for the same control **per operator**: leave the defaults everywhere and change one operator, or switch a
  feature off globally and enable it for one operator.
- **Why this is not a convenience.** [ADR 0026](0026-join-performance.md)'s C12 needed four builds of four trees to
  answer "what was this worth", and could only do it for work already in `git`. Three findings of that entry exist
  because a rebuild was the only way to get them: D2 earns 0.2% because D1 had already taken its prize, C6's gain
  was credited to the wrong ADR until its commit was located, and C2c's named beneficiary turned out not to move.
  **Every one of those is a question a knob answers in one run.** It is also the only way to keep an off-path honest
  as the engine changes: a measurement taken once decays, and today nothing re-takes it.
- **The engine already has this pattern, for exactly this reason.** `plan::BindOptions`
  (`src/plan/include/antb1/plan/plan_options.h:30`) carries `build_side_ratio` and `join_order`, reaching the CLI
  as `--build-side-ratio` and `--join-order` (`src/cli/cli.cc:116`). The header's own words about `join_order`:
  it "is kept so that a plan can be compared against it and so that a query whose order the search gets wrong has
  somewhere to go". That is this ADR's motivation, already written down for one decision. **So the global layer is
  not a new mechanism; it is one existing pattern applied to the decisions that never got it.** Two details of that
  pattern are binding: `--build-side-ratio` is converted to **integer hundredths** at `src/cli/cli.cc:224` so that a
  plan depends only on metadata and is identical on every host, and `engine::SessionOptions::batch_size`
  (`src/engine/include/antb1/engine/session.h:31`) exists with no CLI flag at all -- a knob need not ship a flag.
- **What does not exist.** There is no `SET`, no `PRAGMA`, no settings statement (`sql::Parse` returns one
  `SelectStatement`), no configuration file, and **no environment variable that production code reads for engine
  behaviour**: the only `getenv` in `src/` is `src/cli/allocator.cc`, for third-party allocator setup under
  [ADR 0017](0017-allocator-keeps-memory.md). Every `ANTB1_*` variable belongs to a script or a test. There is
  also **no warning channel**: `plan` and above return `arrow::Status`, which is a failure or nothing, and a knob
  system needs to say
  "I could not apply what you asked" without failing the query.
- **Original design context.** `plan::LogicalPlan`'s nodes are a `variant` behind `shared_ptr` with no id;
  `ColumnId` identifies columns, not nodes. `exec::BuildPhysicalPlan`
  (`src/exec/include/antb1/exec/physical_planner.h:29`) originally took a plan and a profile, and
  one logical node becomes one physical operator *per part*, through a `PartPipeline` factory that is called
  concurrently and captures everything by value. So a per-operator layer needs both a name for a node and a new
  parameter to carry the names in.
- **The candidate decisions, measured and located.** `kFilterBuildShare = 16`
  (`src/exec/physical_planner.cc:556`, ADR 0029's D1), `kMinSharedRows = 10'000'000`
  (`:1188`, ADR 0030's E2), `KeyFilter::kMaxPublishedKeys`
  (`src/exec/include/antb1/exec/key_filter.h:75`, ADR 0029's D2), `KeyFilter::kMaxBytes` (`:68`, moved once
  already on measurement, which is the profile of a knob), `MaterializedTable::kMaxBytes`
  (`src/exec/materialized_table.h:42`), `GroupTable::kPartitions = 32` (`src/exec/group_table.h:55`), the
  direct-layout gate (`src/exec/join_table.cc:641`), and the attachment sites of D1, D2 and D5 in
  `src/exec/physical_planner.cc`, several of which have no gate at all and would need a knob rather than an exposed
  constant.
- **And the discovery that decides the shape of this ADR: three of those are not answer-neutral, and one is not
  fixable.** A survey-and-critique pass over three independent designs found that the obvious knob set is wrong:
  - **`GroupTable::kPartitions` must never become a knob.** Its own comment (`src/exec/group_table.h:47`) says
    the count is "a constant, never the number of threads, so that the result is the same for any number of
    threads", citing [ADR 0013](0013-parallel-execution.md). The code therefore *documents the result as depending
    on it*. A top-N above a grouped aggregate becomes a `PartitionTopN` whose candidate set is bounded per
    partition, so changing the count changes which rows are candidates and a tie at the limit boundary resolves
    differently. Separately, `src/exec/group_table.cc:149` is
    `ANTB1_CHECK(std::has_single_bit(partitions))`, and `ANTB1_CHECK` calls `std::abort()`
    (`src/common/include/antb1/common/check.h:17`), so a value of 1000 would abort the process -- against this
    ADR's rule that a bad option warns and never aborts.
  - **A knob that admits more work can turn a query that answers into an error.** Enabling a sharing group commits
    the query to `MaterializedTable::kMaxBytes`, which fails it at `src/exec/materialized_table.cc:64` with a
    comment that sharing "cannot be abandoned here"; forcing the direct layout reaches `Affordable`
    (`src/exec/join_table.cc:131`), the memory-failure guard.
  - **`kFilterBuildShare` is a divisor**, at `src/exec/physical_planner.cc:646` and `:784`. A share of `0`, which
    reads naturally as "never attach", is integer division by zero.
  The lesson generalises and is the spine of the Decision: **a knob is not safe because it looks like a performance
  constant.** Safety has to be proved per knob and enforced by a test, and the direction a knob may move matters as
  much as its range.

## Decision

Draft. What follows is the shape to build and measure, not a decision taken.

### A knob is a named value from a closed registry, and the registry is a test input

One enumerator per knob in `antb1::common`, with its kind, range, default, the decision it gates and its **class**.
`common` is the only module below both `plan` and `exec`; a knob set is plain data, so it needs no Arrow and the
module edges of `cmake/Antb1Modules.cmake` are untouched. Parsing returns `std::expected`, as `common` does, and the
`plan` boundary converts through `sql_status.h`.

The registry being closed and enumerable is what makes the next rule enforceable rather than aspirational.

### Rule 1: a knob may never change an answer, and that is proved by two tests, not by inspection

For every knob in the registry, a test asserts over a fixture set that the off arm and the on arm produce
**byte-identical answers**. That test alone is not enough, and the reason is the sharpest finding of the design
pass: **a knob that is never read produces two identical arms and passes vacuously.** So each knob additionally
owes an **observable-difference witness**: on some fixture it must change a *profile metric* while the answer stays
identical. Wired and neutral then becomes a tested conjunction, and a knob cannot enter the registry without both.

This is what ADR 0029's D3 made possible: every mechanism already reports what it pruned, so the witness has
something to read.

### Rule 2: polarity -- a knob may only lower resource use, never raise it

A knob may say "do not bother" where the engine would have acted. It may **not** say "act where the engine's cost
gate said no", because every such gate guards a resource, and relaxing one can turn a query that answers into an
error -- which Rule 1 does not catch, since an error is not a wrong answer. So `share-sub-plan` and `direct-layout`
are **off-only** knobs, and a value knob that feeds a memory bound may only move in the safe direction.

A value substituted into arithmetic gets a validated range that excludes the degenerate value, not a range that
merely looks generous: `join-filter-share` has a floor of `1`, and "never attach" is the separate boolean, because
the share is a divisor.

### Rule 3: resolve against the input to the decision

A numeric trace node ID identifies one immutable node in one recording. It is still the right link between
events and snapshots in [ADR 0045](0045-planner-tracing.md). A knob needs a second identifier that can be
computed again by a different invocation, without loading a trace or enabling profiling.

- **Plan-phase** options such as join ordering stay global unless the registry explicitly supports a local
  decision. A local rule resolves its targets in the tree entering its pass, before rewriting any node.
  The registry identifies the pass and rule. Repeated passes need distinct sites. A rewrite can change its
  output's ID without losing its own target. An earlier rewrite may remove a later target.
- **Exec-phase** knobs resolve in the optimized logical tree selected for the run, before constructing
  physical operators. A saved fallback or a rebind gets a fresh resolution. Bind the result independently
  of profiling and pass it to the relevant operators and part factories. Do not count a schema sample,
  discarded trial or abandoned run as the successful application of a knob.

Only decisions with a well-defined logical input and a proof under rules 1 and 2 can accept local controls.
A synthetic physical operator without an explicit logical owner has no inferred target.

### Rule 4: a stable ID describes the node and its dependencies

Compute a versioned structural ID bottom-up. Its printed form is `Kind:v1:<32 lowercase hex digits>`.
The digest is the full canonical XXH3-128 output with the default seed over a domain-separated, typed,
length-delimited encoding of the operator, its parameters and its ordered child IDs. Keep this format
independent of EXPLAIN prose, the trace schema version, process addresses, native byte order, enum
ordinals and container iteration order. Changes to the encoding or identity rules require a new version.
Use fixed test vectors. A digest is a lookup key with a finite collision risk, never a proof of semantic
equivalence or a basis for relaxing a correctness check.

A scan uses its case-normalized registered relation and ordered projected fields and types. Registering the
same logical name on another machine need not use the same local filename. Direct paths and globs have no
portable source identity. Mark affected nodes and their dependents unavailable rather than equating files
by basename. Use a named registration to address those scans. Preserve this distinction when a scan
becomes a metadata row count.

Include exact typed literals, expression structure, predicates, join kind, keys, NULL semantics, residuals,
aggregate calls, grouping sets, sort order, window semantics, set formulas and limits. Translate each read
to its input and that input's output position using the logical column IDs, even before position resolution.
A correlated read also depends on the enclosing left input that supplies it. Do not invent a reference
for a detached subtree whose binding is missing.

Ignore allocator IDs, aliases, source spans, cost estimates, build side, execution settings and physical
choices. A change to a filter's literal changes that filter and its ancestors. Its scan and a sibling
subtree retain their IDs if their own parameters and inputs stay unchanged. Pruning a scan field is a
real change. Two different occurrences can have the same ID. Sharing an input does not erase an edge.

Use the same implementation for the resolver, `explain --addresses` and the optional `stable_id` on
full-detail snapshot nodes. Keep short-lived numeric IDs for navigation. A private ID can reveal that
two subtrees are equal and permit guessing a literal. Omit it from anonymous and workload exports.
The ordinary execution path does no addressing work unless requested.

### Rule 5: resolve uniquely and report every outcome

Resolve against one input tree at a time. A bare ID must match exactly one occurrence. To select a
duplicate use `<id>~<ancestor-id>/<input>/...`. The ancestor must be unique and each input is a zero-based
index in logical input order. Check that the selected occurrence still has the requested ID. A changed
anchor can invalidate the qualification. Never fall back to traversal order or to another match.
A shared node reached by two input paths has two occurrences. A knob that cannot isolate one occurrence
must decline that override.

The public trace and EXPLAIN surfaces show addresses independently of whether a knob exists for that node.
The knob diagnostics channel reports the following outcomes to callers and the CLI.

| Outcome | Meaning |
| --- | --- |
| Applied | Exactly one target resolved and the selected execution or retained decision read the setting |
| Unresolved | The target or anchor is missing, unavailable, stale or uses an unsupported version |
| Ambiguous | The ID or anchor matches several occurrences. No override is applied |
| Resolved but unread | The selected occurrence never consulted the knob |

`--knobs-strict` turns any outcome other than applied into a non-zero exit. Global options are defaults
for a knob, and a valid local setting takes precedence within the knob's safety envelope.

## Consequences

- A new public parameter on `exec::BuildPhysicalPlan`, a new header in `common`, a new CLI surface and a new
  diagnostics channel. No new module edge.
- `explain --addresses` is a new output; the existing 28 explain goldens do not move, and the new output gets its
  own golden.
- Three of the eight decisions that look like knobs do not become knobs, and the ADR says so with the reason at
  `file:line`. `GroupTable::kPartitions` is excluded **permanently**, not deferred.
- The knob off-path becomes a tested configuration, which is the durable form of what C12 had to rebuild for. It is
  also a cost: every knob is two tests and a registry entry forever, and a knob whose feature is later deleted must
  be deleted with it.
- The differential test gains a dimension: `diff-random` can perturb knobs per seed, so answer-neutrality is
  re-checked as the engine changes rather than asserted once.

## Plan

- **K0** records this contract while the ADR remains Proposed.
- **K1** implements the plan-side ID computation and resolver. Test cross-run stability, local invalidation,
  repeated branches, shared nodes, correlated references and fail-closed resolution.
- **K2** exposes addresses in logical EXPLAIN, private JSONL, the offline viewer and trace analysis.
  Test privacy, old recordings, ambiguous matches and an address round trip across independent binds.
- **K3** adds a closed registry, diagnostics, `--set name=value`, `--set name@address=value` and
  `--knobs-strict`. Prove the first execution override with answer equality and a profile witness.
- **K4** adds the first proven planner override. Resolve before the rewrite, exercise an earlier rule
  changing or removing the target, and test that a failed or superseded attempt cannot claim success.

Subsequent knobs need the same safety and measurement evidence. Extend random differential testing as
the registry grows and revisit the ADR status after measuring the on and off paths on one binary.

## Alternatives considered

- **Relation names plus an occurrence ordinal.** Two filters on the same table can have entirely
  different parameters. Inserting a third can silently retarget an ordinal. Keep names for display.
- **Reuse ADR 0030's sharing key.** Sharing can ignore scan projections and decline whole operator
  families. Its internal equivalence rules and origin ordinals can evolve independently of addresses.
- **Salted or shortened digests.** A process-specific salt breaks replay. Truncation increases collision
  risk. Use a versioned, reproducible full digest and reject ambiguous matches.
- **Minted sequential node ids**, in the spirit of `ColumnId`. Cheap, exactly reproducible and collision-free
  within a query. Rejected because an id a user holds must survive a rebuild and an unrelated edit, and a mint
  ordinal moves when any earlier node is added; the critique also found that the optimizer rebuilds nodes with
  designated initializers at a dozen sites (`src/plan/optimizer.cc`), several of which would silently drop an id
  field. Keep ordinals local to a trace.
- **A `SET` statement in SQL.** The natural interface, and what every surveyed engine offers. Rejected for now:
  `sql::Parse` returns one `SelectStatement`, so a settings statement is a parser and binder change of its own, and
  it would put knobs in the SQL the differential tests generate. A CLI surface reaches the same measurements
  without touching the language.
- **Environment variables.** Rejected: no production code reads one today, the repo's convention is that `ANTB1_*`
  belongs to harnesses, and `std::getenv` is not thread-safe -- the codebase walks `main`'s `envp` instead
  (`tests/slt/runner/main.cc:148`). A flag is explicit and shows up in the command a PR quotes.
- **Leave it to `git` and a rebuild**, which is the status quo and what C12 did. Rejected on that entry's own
  evidence: it cost four builds, it cannot measure a feature against *future* optimizations, and it produced two
  attributions that had to be corrected after the fact.
- **A knob per decision with no registry and no answer test.** Rejected because the design pass found three
  answer-unsafe knobs in a set of eight chosen by people reading the same code. Without the registry there is
  nothing for a test to enumerate, and the one failure mode nobody notices -- a knob that resolves and is never
  read -- is invisible by construction.

This workload is derived from the TPC-H Benchmark and is not comparable to published TPC-H Benchmark results, as
this implementation does not comply with all requirements of the TPC-H Benchmark.
