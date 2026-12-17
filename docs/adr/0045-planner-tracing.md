# 45. Trace planner decisions and plan history

Date: 2026-12-17

## Status

Proposed

## Context

The [optimizer pipeline](../optimizer-pipeline.md) has 29 logical steps. A snapshot after each step can show
where a semi join moved below an inner join. It cannot tell us whether the old order lost on cost, failed a
memory check or was never legal. Two identical final trees can also hide very different amounts of planning work.

Today EXPLAIN shows a final tree, [profiles](0015-query-profiles.md) measure physical operators and
[join diagnostics](0044-dphyp-join-order.md) describe regions and fallback. A sharing retry can discard an
entire trial. A DPccp rebind can replace the tree and start column numbering again. Execution can retry the same
plan with speculative allocations disabled, or run a different plan. A final profile alone loses that history.

We want to answer three questions from a single run. Which alternatives did the engine consider? What evidence
determined the outcome? Which choices reached the result or failure the caller saw?

## Decision

Provide an opt-in, statement-scoped stream of structured events from binding through execution. Capture a decision
where it happens, using the facts the algorithm already computed. Keep snapshots as optional evidence. Expose one
typed C++ callback in `plan`, which both `engine` and `exec` can use. The CLI owns text and versioned JSON Lines.
Analysis and visualization read the exported file offline.

```mermaid
flowchart LR
  bind[Bind] --> logical[Unnest and rewrite] --> search[Join search] --> late[Late rewrites]
  late --> physical[Physical planning] --> runtime[Run and retry]
  bind & logical & search & late & physical & runtime -. events .-> sink[Query trace]
  sink --> timeline[Terminal]
  sink --> file[JSON Lines]
  file --> sql[DuckDB analysis]
  file --> viewer[Local viewer]
```

### What to collect

| Level | Record | Question |
| --- | --- | --- |
| Off, the default | No events | What does normal execution cost? |
| `summary` | Boundaries, passes, timings, skips, attempt outcomes and counts | Where did we spend time? |
| `decisions` | Also choices, refusal reasons and supporting facts | Why did the planner keep this order? |
| `search` | Also graph structure, legality, oriented candidates and memo decisions | Where did this alternative lose? |

Select a query, rule or region to limit detail. Keep enclosing context and final disposition. Snapshot policy is
independent. `none` collects only events. `changed` records the initial tree and changes, with a final reference.
`all` associates every pass with its tree, reusing unchanged snapshots. The same pass can occur more than once.
Emit explicit skips for conditional steps. Stop at a failure and record why the attempt ended.

### Event and identity contract

Use schema version 1. Event and scope ordinals start at one. Zero denotes an absent ID.
Each JSON line is an independently readable object. Consumers can ignore new fields and
unfamiliar reason codes. Changing the meaning or units of a field requires a new version. Use stable machine names
for phases, rules and reasons. Keep formatting, JSON and files outside the optimizer.

| Identity or field | Meaning |
| --- | --- |
| `version` | Required on every line, including snapshot and terminal records. Initially 1 |
| `query_id`, `try_id` | Statement ordinal and repetition in an export, independent of SQL text |
| `attempt_id`, `trial_id`, `run_id` | Logical bind, speculative rewrite or search, and physical run respectively |
| `event_id`, `parent_id` | Monotonic event number within a try and its enclosing operation when present |
| `phase`, `rule`, `step` | Decision site and optional pipeline number, distinguishing repeated pruning passes |
| `node_id`, `region_id` | Plan occurrence or search region within an attempt, with local vertex masks scoped to the region |
| `outcome`, `reason` | Applied, rejected, skipped, unchanged or failed, with a stable explanation |
| `evidence` | Named facts such as row estimates, thresholds, work, costs, bytes and proof results |
| `before`, `after`, `duration_ns` | Optional snapshot references and elapsed time in nanoseconds |

For example, a placement event might carry this decision payload for a synthetic query.

```json
{"phase":"logical","rule":"exchange_aggregates","outcome":"rejected","reason":"no_reduction","evidence":{"rows":80,"groups":80}}
```

Stream facts in order. Record retention or abandonment when known, referencing the trial, attempt or run. A local
winner is provisional until its containing scopes survive. Distinguish an initial direct DPccp choice, a discarded
DPhyp attempt, a retry of the same tree and a switch to a saved tree. Keep failure boundaries even when the
benchmark clears an unsuccessful query's plan statistics. A missing terminal event indicates an incomplete trace.

Represent trees with node IDs, operator kinds, ordered child IDs, output column IDs and available properties and
estimates. Track unchanged nodes across rewrites, represent replacements through before and after roots and explicit
links where available. Assign a monotonic ordinal to each immutable node in a try. A bounded map keyed by
`weak_ptr` ownership keeps the control block distinguishable after a node dies, even if its address is reused.
Never export addresses or hold a strong reference for tracing. A rebuilt node gets a fresh ID even if its shape
matches the old one. A root replacement alone says nothing about semantic equivalence. For cross-run comparison use
structural signatures, input occurrences and traversal order. Report ambiguous matches. For estimated versus actual
rows use explicit physical-to-logical mappings and report unavailable measurements as missing.

Use `JoinRegionStats::id` for `region_id`. Each search visit gets an ordinal within the logical attempt,
including a repeat at the same child path in a later trial. Reuse the existing region records and
`JoinSearchReasonName` as the source for outcomes, costs and budget stops. Preserve the existing benchmark
statistics independently of tracing. Trace trial numbers cover all sharing trials, including those outside search.
The full key is query, try, attempt, trial and region. A bare `--trace-region 3` matches ordinal 3 in each selected
attempt. Add `--trace-attempt` and `--trace-trial` to narrow it and `--trace-query` and `--trace-try` for workloads.

### Coverage inventory and acceptance cases

Instrument choices that affect planning, execution strategy or fallback. Do not emit per-row events. Each row
below names the site to instrument and the distinguishing case to test.

| Stage | Sites and facts | Verification |
| --- | --- | --- |
| O1 | Design, inventory and compatibility contract | Check the index and pipeline mapping |
| O2 | Sink, identities, limits, lifecycle, JSONL | Disabled path, failed statement, truncation, independent calls |
| O3 | `OptimizeBoundPlan` steps 1–29, snapshots, timeline | Conditional skips, repeated prune, unchanged references and failed pass |
| O4 | Binding, folding, predicate routing, stats provenance, initial join order and build side | Known and unknown estimates, folded and deferred expressions, direct DPccp |
| O5 | `Unnest`, dependency strategy, proofs and rollback | Join-back proof, refusal and discarded work |
| O6 | Simplification, UNION branches, arithmetic, pruning, filter propagation | Eliminated branch, preserved NULLs, columns removed |
| O7 | Region extraction, hyperedges, conflicts, barriers, costs and limits | Directed region, blocked descent, fallback and JSONL parity with per-region diagnostics |
| O8 | Inner and directed DPhyp splits, legality and memo | Losing orientation, memory ranking, tie and budget exhaustion |
| O9 | Sharing trials, actual aggregate placement and late rewrites | Protected producer, unbuildable candidate, early and delayed exchange |
| O10 | Physical builds, scan and filter pushdown, pipelines, implementation choices | Planned and reversed build sides, shared and independent operators |
| O11 | Runtime guards, retries, profile correlation | Part retry, same-plan retry, replacement, failure and actual rows |
| O12 | Workload sidecar, DuckDB analysis, comparison | Failed try, reason counts, first divergence, missing measurements |
| O13 | Coverage audit, performance validation and user guide | Compare tracing off and on for plans, errors, answers and work |
| O14 | Local interactive timeline, before and after trees, evidence | Inspect a recorded retry offline |
| O15 | Region graph and alternatives | Inspect directed edges, winning and rejected splits |

Land the proposal first. Build the first usable timeline through O3, complete and audit the decision sites through
O13, then add the viewer. For a synthetic query, compare the same run's exported
region reasons and work with `JoinSearchDetails`. Count a replacement only after its trial and attempt survive.
Keep this inventory current as new decisions enter the pipeline.

### Interfaces and analysis

Expose `PlannerTraceSink` and `PlannerTraceOptions` to embedders. Pass tracing per call. Serialize callbacks and
finish them within the call. Workers update operator counters and session-owned retry counters. They never hold
the sink. The calling thread reads the counters at operator and run boundaries. A `runtime.part_retry` event
counts parts rerun alone after a parallel memory failure in that run. It does not start a new logical attempt.
The CLI writes a human timeline to stderr or JSON Lines to a new sidecar. Require a sidecar with `bench` and
JSON output so that a machine-readable error remains one JSON object. Never overwrite an existing trace.

```sh
antb1 explain -f query.sql --trace decisions --trace-plans changed
antb1 explain --analyze -f query.sql --trace decisions --trace-plans all --trace-out trace.jsonl
antb1 explain -f query.sql --trace search --trace-region 3 --trace-out region.jsonl
antb1 bench --queries queries.sql --trace decisions --trace-out workload.jsonl --out results.json
```

Use the same trace controls on `query`. Leave existing result formats, EXPLAIN, profiles and benchmark statistics
intact. Analyze traces with DuckDB for rejection counts, expensive unchanged passes, eligibility and fallback
by query and region, estimate errors and discarded trials. Compare matched tries from two builds or join policies
and find their first different decision, excluding timing noise. A local HTML viewer can display the timeline,
before and after trees, selected node details and hypergraph alternatives without executing the query again.

### Privacy, cost and validation

- Follow [ADR 0006](0006-test-strategy-and-data-policy.md). Default to anonymous structure, fixed labels and numeric
  evidence. Exclude SQL, identifiers, paths, literal and result values, free-form errors and statistics values such
  as footer extrema, distinct values and domain bounds. Report provenance and proof outcomes instead. Apply these
  rules on failure too. Permit full plan labels only by explicit opt-in for one local query on the user's own data.
- `bench` allows only summary and decision traces. Keep fixed labels, reasons, scope ordinals, timings, fallback
  flags and recorder metadata. Exclude plan nodes, links, candidates, data-derived cardinalities and costs. Reject
  plan dumps, search detail and full labels. **Never commit, paste, publish or upload any trace of ClickBench or
  TPC-derived queries**, including redacted traces in CI logs and artifacts. ADR 0006 governs reporting timings
  and memory peaks independently.
- Bound event volume and snapshot storage. Reserve space to signal truncation and report dropped events. Do not
  silently present a truncated search as exhaustive. Keep diagnostics separate from the query memory budget.
- With tracing off, avoid extra clock reads, allocations, tree walks and formatting. Never reread statistics, rerun
  a search or execute a query to explain a choice. Measure disabled overhead against the uninstrumented build and
  report enabled overhead separately. Collect performance baselines without tracing.
- Use synthetic fixtures. Compare deterministic plans, results, errors and existing diagnostics with tracing off
  and on. Verify privacy on success, failure and retries, and validate JSONL independently of the text renderer.

## Consequences

One recording supports immediate debugging, regression analysis and later interactive inspection. Capturing
discarded work makes a slow plan with an unchanged final shape explainable. Producers must maintain stable reason
codes, links and tests at each decision site. Detailed search can be large and timed tracing can perturb execution.
Filters and explicit limits make that trade-off visible. Redacted structure can still reveal workload shape and
cardinalities, so treat exported traces as sensitive.
