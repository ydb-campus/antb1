# 48. Interactive optimizer debugger

Date: 2026-12-22

## Status

Proposed

## Context

The [SQL workspace](0047-interactive-sql-workspace.md) shows the optimized logical plan, the physical
plan and a profile. To understand why a join moved or a scan disappeared, a user needs the intermediate
plans and the evidence available when the planner decided. [Planner tracing](0045-planner-tracing.md)
already captures pass outcomes, trials and cost estimates. A recorded trace alone cannot pause planning
before the next decision. Execution settings can also affect the very first physical plan.

## Decision

Add **Debug** as a fifth output tab under the SQL editor. F10 starts planning the editor contents.
Opening a cached tab only displays it. F4 maximizes the focused pane. F5 runs the query, F6 explains it,
F7 runs Analyze and F8 keeps its planner-only physical EXPLAIN behavior. Only F5 and F7 execute SQL.

### Navigation

Start at the bound plan. Show one current tree after each transformation. Use the same tree layout and
operator hierarchy as EXPLAIN, including the build branch under its hash join. Annotate added nodes
with a green `+`, changed attributes with a yellow `~` and moved nodes with a cyan `↕`. Summarize
removed nodes in red in the evidence pane. Retain the markers with color disabled. Rebuilding an
ancestor around a changed child does not by itself change the ancestor.

| Action in Debug | Effect |
| --- | --- |
| `]` or Ctrl+Y | Visit the next saved step or advance the live planner |
| `[` or Ctrl+Z | Show the previous saved plan immediately |
| Home or End | Go to the start or continue to the end |
| A | Toggle between plan changes and every pass, including skips and failed trials |
| E | Expand the evidence for the selected step |
| K | Inspect and edit session settings |
| R | Restart at the beginning, the selected occurrence or the first divergence |
| Esc | Leave the current dialog or return to SQL |

Show the phase, rule, attempt, trial, outcome, reason and planning time. Separate estimated rows and
costs from elapsed time. Show the facts used by the rule, including alternatives when available.
Report missing estimates as unknown. Finer decisions belong in evidence. On narrow screens the plan
and expanded evidence can share the same space. Support keyboard navigation and mouse actions.

### Live planning

Use an opt-in synchronous observer at planning boundaries. Keep the planner's stack alive while the
workspace reads input. Advancing past the last saved step resumes that call. Browsing earlier steps
only moves a cursor. Exclude time spent waiting for input from step durations. Keep the normal path
free of debugger snapshots and keep file tracing and its event budget independent of pause delivery.
Limit retained detail and indicate any truncation while retaining the pass sequence.

Visit all logical passes in order, preserving trial and fallback attempt boundaries. A rejected
candidate must remain identifiable. Continue into the initial physical plan that F5 would build
with the current [runtime knobs](0031-runtime-knobs.md). The physical boundaries are as follows.

| Step | Boundary |
| --- | --- |
| P1 | Bind the execution settings to the selected logical plan |
| P2 | Choose guards and sharing candidates |
| P3 | Prepare shared producers and substitute consumers |
| P4 | Prepare joins and grouped filters |
| P5 | Apply remaining physical rewrites, including rank neighbors |
| P6 | Construct physical operators and pipelines |
| P7 | Finalize the preview and report validation |

Exclude discarded schema probes. Stop before opening or draining any operator. Runtime guards,
execution-only effects and memory retries remain pending. A pending setting cannot count as applied
for strict validation. Measurements remain in Analyze.

The session is single-use while paused. Unwind the active call before changing settings, registering
tables or starting another statement. Keep saved views available and mark outdated ones stale.
While running between stops, use the existing busy screen and Ctrl+C terminal restoration.

### Changing settings

Expose all existing `--set` keys, eligible operator overrides and `--knobs-strict`. Use the engine's
parser and full structural selectors. Retain Aggregate targets from before metadata count replacement
and Join targets from the plan used to bind execution settings. Validate edits atomically. Saving
changes the whole session immediately and preserves the catalog. Keep the selected step visible and
offer a restart. Never run a query automatically.

Replanning starts from SQL. To reach the same step, match the phase, rule and occurrence within
attempts and trials. For first divergence, compare ordered steps, outcomes, structural plan content
and decision evidence, ignoring transient IDs and elapsed times. If the target disappears, explain
where planning ended or diverged. Replace old history on restart, including the old forward steps.

## Delivery sequence

| PR | Scope | Verification |
| --- | --- | --- |
| 1 | This proposed ADR and its index entry only | Documentation checks |
| 2 | Live logical pass boundaries and early exit | Initial tree, skips, trials, retries, timing and stop propagation |
| 3 | Physical boundaries and initial F5 preview | Guards, sharing, join preparation, physical tree parity and no execution |
| 4 | Bounded step history, evidence and structural changes | Replay, truncation, estimates and tree comparisons |
| 5 | Workspace tab, input loop, keyboard and mouse controls | Live stops, focus, resizing, cached results and interruption |
| 6 | Global and per-operator settings editor | Validation, selector eligibility, strict mode and stale views |
| 7 | Restart choices and end-to-end coverage | Divergence, replaced history, ordinary planning overhead and standalone terminal checks |

## Consequences

There is no second optimizer or planning thread. A pause retains the resources of a planning call.
Restarting can repeat expensive optimization, and a later execution can legitimately differ from the
preview. Private SQL, plan labels and settings stay in workspace memory. This feature adds no output
files and changes no one-shot CLI defaults or trace formats.
