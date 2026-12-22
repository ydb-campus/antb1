# 15. Query profiles and `explain --analyze`

Date: 2026-09-30

## Status

Proposed

## Context

- **Performance work needs per-operator numbers.** The comparison with DuckDB and fixes 1-5 (ADR 0013, 0014) were
  measured with timers patched into operators by hand, rebuilt and thrown away.
  - That is slow, and it misled us once: the ORDER BY LIMIT above Q32's GROUP BY was taken for most of its remaining
    time; measured, it was a fifth of it.
- **`antb1 explain` shows only the optimized logical plan.** The physical planner's choices do not show at all: part
  pipelines, statistics pruning, the #49 COUNT(DISTINCT) rewrite, two-level aggregation, top-N.
- **Operators have no names, no stats and no accessors to their inputs.** A part pipeline is built again for every
  part and runs on worker threads, so its operators are not reachable from the root.
- **The hermetic tests forbid wall-clock assertions** (AGENTS.md, ADR 0013), so anything tested must be counts.

## Decision

- **Surface: `antb1 explain --analyze`** (with `--threads`, `--memory-limit`, `--format text|json`).
  - It runs the query, drops its rows and prints every physical operator with its numbers.
  - Without `--analyze` or `--physical`, `explain` is unchanged.
  - The SQL `EXPLAIN [ANALYZE]` statement is deferred (maintainer's choice, 2026-09-30). It would change the parser,
    the AST, the unparser round-trip and the fuzzer.
- **`antb1 explain --physical`: the same tree, unrun** (added 2026-10-23, excludes `--analyze`). The plan-time build
  already names every node and writes its detail, so a profile root filled by `BuildPhysicalPlan` alone is a
  complete physical plan; `engine::FormatPhysicalPlan` prints it without the brackets.
  - It cannot drift from `--analyze`, because it *is* the planner's output rather than a second model of it: a
    session test strips the counters off the profiled text and expects the two to be equal line for line.
  - What it must not do is state a decision it cannot know. ADR 0029's key filter depends on three run-time facts
    (the build really published a filter, it stayed under the share gate, a part's statistics exclude its keys), so
    the scan line says `key filter candidate on <column>` -- or `part skip candidate` where only that mechanism
    could apply -- and the facts stay in `--analyze`'s metrics.
  - The converse matters as much: every condition a plan *can* settle has to be settled here, or the report claims
    what no run could do. The key's type is one, and it was the one defect of the first draft, because it used to
    ride in on the build's null filter rather than being tested (`exec::CanPublishKeyFilter` now names it).
- **The profile is a tree of `exec::ProfileNode`, one per physical operator** (`src/exec/include/antb1/exec/profile.h`).
  - Each node holds a name, the logical node's EXPLAIN text (`plan::ExplainNode`), whether it runs per part, and its
    inputs.
  - Its counters are atomic: rows, batches, time and runs.
  - It also holds named metrics (counts, durations, bytes) under a small mutex.
- **Zero cost when off.** Profiling happens only when the plan is built with a profile root
  (`BuildPhysicalPlan(plan, root)`).
  - The Builder then wraps each operator in `ProfiledOperator`, which times Open, Next and Close and counts rows and
    batches.
  - It hands the node to the operator (`Operator::set_profile`), so the operator can add its own metrics.
  - Without a root nothing is wrapped. Operators check one pointer at phase boundaries, never per row.
- **Per-part aggregation.** A part pipeline's nodes are created by its first build (the schema sample, at planning
  time). Every part's operators point at the same nodes and add into them from any thread.
  - Counts (rows, batches, runs, parts, groups) are exact and do not depend on the number of threads when every
    part is read once. Two cases break that: a LIMIT stops parts, some already started (how many depends on the
    threads), and a part that ran out of memory next to others runs again alone.
  - Times are wall time on each thread, summed over the parts, and are never compared in tests.
- **Time semantics.**
  - An operator's time includes the inputs that run inside its calls on the same thread. Its self time subtracts
    them.
  - A part operator's per-part inputs run on other threads. Their summed time is shown separately, and not subtracted.
- **Operator metrics (named, in a fixed display order):**
  - part operators:
    - `parts` read and `skipped` by statistics;
    - `part_time` (summed time of their part tasks);
    - `wait` (the consumer waiting for parts).
  - `PartGroupAggregate` and `PartTwoLevelAggregate`: `lanes_tail`, the merges after the last part, and `groups`.
    - `PartGroupAggregate` also reports `build`, the row building.
    - `PartTwoLevelAggregate` also reports `sample_parts`, `heavy_keys`, `outer` and `heavy_groups`.
  - `PartAggregate` and `PartTopN`: `merge`.
  - `TopN` and `Sort`: `sort`.
  - The query: its time, result rows, threads and peak memory (`MemoryBudget::ResetPeak` before the run).
  - Update (2026-11-01, ADR 0037's HC3): `Session::Execute` restarts the peak the same way and returns it as
    `QueryResult::peak_memory`, so a query run without a profile reports its peak too.
  - Update (2026-10-09, J1b): a hash join shows its probe, `HashJoin` (per part in a part pipeline), with `find`,
    `gather`, `residual` and, on the 1:1 path, `window_rows` (the probe rows it gathered the build's columns for,
    against the rows it returns); and its build, `HashBuild`, under the operator that prepares it, with the rows its
    table holds, `parts`, `skipped` (a build from a part pipeline), `part_time`, `wait`, `lanes_tail`, `finish`,
    `null_keys`, `unique` and `direct`. The display order lists them where they come as a query runs.
  - Update (2026-11-28): the text form draws each input with `├─` or `└─`, and a vertical bar plus a space under an
    earlier input. A
    `HashBuild` is drawn under its `HashJoin`, before the probe when the join builds on the left and after it
    when the join builds on the right, so the left input is first. At that time the JSON profile still
    listed the `HashBuild` under the operator that prepared it.
  - Update (2026-12-22, [EXPLAIN formats](../sql-subset.md#explain-formats)). Physical plans and analyzed
    profiles now place each `HashBuild` in its join's `inputs` in left-to-right order. Both JSON and text
    use that tree. A pipeline consumer can still prepare the build. The engine computes `self_time_ns`
    and `has_timed_inputs` from the calls that ran inside each operator.
  - Update (2026-11-28, shared sub-plans): a shared producer is profiled and drawn under the first consumer in
    that printed order. Later consumers stay scans of the retained result, marked `source=shared#N` with
    the same `N` as the scan that shows the producer, and with their own metrics and no subtree.
    JSON adds the producer as an input of that same first consumer. If sharing is dropped while the query runs,
    both forms show the original plan in place of that shared plan, including when it sits under another
    operator, and keep `shared` and `shared_fallbacks` on the replacement.
  - Update (2026-10-09, E2a): semi, anti, null-aware anti and one-row joins show the same two lines and metrics. A
    probe has `find` only when it looks keys up: not a one-row join's, nor one that keeps every row or none without
    looking (an anti join over a build without rows, a null-aware anti join over an empty build input or one with a
    NULL key); `gather` only for an inner join's columns (the build columns it gathers, and on its 1:N path the probe
    rows it takes) and a one-row join's values, which its build makes once, within its `finish`; `window_rows` only on
    an inner join's 1:1 path. No metric is new.
  - Update (2026-10-09, E2b): a left join shows the same two lines; its probe always has `find` and `gather` (the
    build columns it gathers, and the probe rows it takes on its other path than 1:1), and `window_rows` on its 1:1
    path (without residuals). A semi, anti or left join with residuals adds `gather` for the columns of the candidate
    pairs that its residuals read, and `residual`. No metric is new.
  - Update (2026-11-02, ADR 0037's PF9): a semi, anti or left join with residuals adds `pairs`, the candidate pairs
    its residuals met. For a semi or anti join whose residuals read no build column but its keys, ADR 0022's E2c
    brings that down to one pair per probe row with candidates, and `pairs` shows it without a timing. The fixed order
    does not name it, so it follows the named metrics, by name, as `window_matched` does.
- **Output.**
  - Text: the `Output:` line, a `Total:` line, then one line per operator indented as EXPLAIN, with the numbers in
    brackets.
  - JSON: one object, times in nanoseconds and memory in bytes, for scripts and bench tooling.

## Consequences

- **Measurements come from the product,** reproducibly, without patching code. They matched the hand-made timers of
  the Q32 investigation: the lane tail at 1.1 s, row building at 0.4 s and the top-N at 1.0 s.
- **Adding an operator means naming it in the physical planner.** Where it has phases worth seeing, it adds metrics
  through `profile()` with `ProfileTimer` (architecture.md, "Where to add things").
- **Overhead when on:** one clock read pair per batch and per operator, plus a mutex per metric update at phase
  boundaries. It is small next to the batches of 64Ki rows. Off, there is no wrapper and no clock.
- **Tests:** exact counts in unit tests (on 1 and 4 threads), and regexes for times and bytes in CLI goldens.
- **Not in this ADR:**
  - per-operator memory peaks;
  - profiles in `antb1 bench` JSON;
  - the SQL `EXPLAIN` statement.

## Alternatives considered

- **Virtual `name()`/`children()` on every operator, with the profile built from the operator tree:** part pipelines
  are rebuilt per part and never reachable from the root, so their stats would need merging anyway. The planner
  already knows the tree.
- **Counters inside every operator instead of a wrapper:** every operator would repeat the same timing code, and the
  cost would be there when profiling is off.
- **Sampling profilers (perf):** they show functions, not operators or phases. They need symbols and root-like
  access, and cannot tell part work from merges. They remain useful for hot loops.
