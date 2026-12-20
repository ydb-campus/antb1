# 47. Interactive SQL workspace for Parquet exploration

Date: 2026-12-20

## Status

Proposed

## Context

Exploring a local data set often starts with a look at the schema. A user then runs a query, checks the plan,
edits a predicate and measures the effect. Today each step starts a new process. The user must repeat table
registrations and execution settings and keep track of which output belongs to which SQL.

The [existing CLI](../sql-subset.md) also serves scripts. A missing SQL argument in a pipeline must never
leave the caller waiting for a key press. A missing table option alone tells us little about a query because
SQL can name Parquet paths directly.

## Decision

Add a full-screen terminal workspace to the CLI. Keep one engine session for the lifetime of the workspace.
The design below describes the completed feature. The [delivery sequence](#delivery-sequence) introduces
explicit entry first and enables automatic entry last.

### Entry and compatibility

Automatic entry requires both standard input and standard output to be terminals and a usable terminal type
(`TERM` is set, nonempty and different from `dumb`). Apply the following rules after validating arguments.

| Invocation | Initial workspace |
| --- | --- |
| `antb1` or `antb1 tui` | Empty editor with Results selected |
| `antb1 tui -f query.sql` or `antb1 tui -c "…"` | Editor populated with the supplied SQL |
| `antb1 query` without SQL | Editor with Results selected |
| `antb1 explain` without SQL | Editor with Explain selected |
| `antb1 explain --physical` without SQL | Editor with Physical selected |
| `antb1 explain --analyze` without SQL | Editor with Analyze selected |
| `antb1 schema` without tables | Schema browser with the registration form open |

Opening the workspace never executes SQL. For automatic entry, missing SQL means that neither `-c` nor `-f`
appeared. Preserve one-shot execution for supplied SQL, including `-c -` and queries without `--table`.
Reserve stdin for keystrokes in explicit `tui` mode and reject `tui -c -`. Keep `schema` with tables, `bench`,
`version` and help on their existing paths.

When automatic entry is unavailable, preserve the current output and exit codes, including the empty schema
case. An explicit `tui` request without a usable terminal returns a usage error. Unknown options, missing
option values, conflicting sources and invalid settings still fail before terminal setup.

Share the existing session options, defaults and validators for table specifications, type overrides, threads,
batch size, memory limit, join planning and knobs. Use query defaults when entering from bare `antb1` or
`schema`. Honor `--addresses` on logical plans only. Keep explicit output formats, timing flags and trace
options on one-shot commands. Reject these options on interactive entry before creating any trace file.

### Workspace and navigation

The editor stays visible above the output so the user can compare a plan with the SQL that produced it.

```text
 antb1                                         8 threads   4 GiB
┌─ Schema ──────────┬─ SQL ──────────────────────────────────────┐
│ ▾ sales          │  1  SELECT category, SUM(amount) AS total  │
│   id       INT64 │  2  FROM sales                             │
│   category TEXT  │  3  GROUP BY category                      │
│   amount   INT64 │  4  ORDER BY total DESC;                   │
│                  │  5  ▏                                      │
│ ▸ products       ├─ Results ── Explain ── Physical ── Analyze ─┤
│                  │       category                 total       │
│                  │  ──────────────────────────────────────    │
│                  │  1    Books                     1240       │
│                  │  2    Clothing                   983       │
│                  │  3    Electronics                752       │
│                  │                                            │
│ + Add table      │  3 rows · 2 columns · 12.4 ms              │
└──────────────────┴────────────────────────────────────────────┘
 F1 Help   F2 Tables   F5 Run   F6 Explain   F7 Analyze   ^Q Quit
```

Give the schema browser about a quarter of the width and split the remaining area vertically. Collapse the
browser on narrow displays. Reflow on resize without losing the cursor, selection or scroll positions.
Mark focus and stale output with text or borders even in monochrome mode. Honor `NO_COLOR`.

| Key | Action |
| --- | --- |
| F1 / Ctrl+P | Show help / open the searchable command palette with all actions |
| F2 / F3 | Toggle the schema browser / register a table |
| F4 | Maximize or restore the focused pane |
| F5 | Execute the SQL and show Results |
| F6 | Show the logical plan |
| F7 | Execute the SQL with profiling and show Analyze |
| F8 | Show the physical plan without executing the query |
| F9 | Recall a submission from history |
| Tab / Shift+Tab | Move focus forward / backward |
| Ctrl+Left / Ctrl+Right | Switch output tabs without submitting SQL |
| Esc | Close a dialog or return to the editor |
| Ctrl+Q / Ctrl+C | Quit normally / interrupt and exit with code 130 |

Accept `NAME=PATH[,PATH|GLOB...]` in the registration form using the same rules as `--table`. Keep failed
input editable. List successfully registered names and expand each using the session catalog to show column
names and logical types. Enter inserts the selected identifier into SQL with appropriate quoting.

Support multiline editing, indentation, cursor movement, selection, undo and redo, bracketed paste and
highlighting of keywords, literals and comments. Enter inserts a newline. Submit the selection if present,
otherwise the whole buffer, using the engine's existing single-statement rules. Keep the last 100 distinct
submissions in memory. Recall loads text without running it. Show errors beside the editor and translate
SQL error spans back to the buffer, including the offset of a selection.

### Results and plans

| Tab | Engine call | Display |
| --- | --- | --- |
| Results | `Session::Execute` | Scrollable grid, row count, timings and peak memory |
| Explain | `Session::Explain` | Logical operator tree |
| Physical | `Session::ExplainPhysical` | Physical operator tree before execution |
| Analyze | `Session::ExplainAnalyze` and `engine::FormatProfile` | Profiled tree with rows, times, peak memory and operator metrics |

Each tab records the submitted SQL and its own scroll position. Show which SQL produced the output and mark
it stale after edits or changes to registered tables. Changing tabs only reads cached output. An empty tab
shows the action that fills it. Let users scroll plans in both directions, search text and highlight matches.

Keep headers visible while paging through results. Show row numbers, right-align numbers, distinguish nulls
from the string `NULL` and open the full cell value on Enter. Locate the Arrow chunk for each visible cell
and use `engine::FormatValue` with the chunk-local row index. Avoid formatting the entire result as a string.

Retain the owning `QueryResult` while the grid uses its buffers. Before Run or Analyze, release the grid's
references and the previous result so its buffers do not count against the new execution's memory limit.
Clear Results even if execution fails. Analyze discards rows, so explain how to repopulate Results with F5.
Logical and physical plan inspection can leave the grid in place.

### Implementation boundaries

Keep the feature inside `cli` with the existing module dependencies. Share parsing, session construction,
registration and error reporting with one-shot commands. Keep `RunCli` usable with injected streams and add
injectable terminal capabilities for tests. Separate three responsibilities.

- A POSIX terminal adapter owns input decoding, terminal modes, alternate screen, cursor, bracketed paste,
  resize events and restoration. Restore terminal state on normal exit, errors, exceptions and interruption.
  Handle interruption during engine work without relying on a later iteration of the UI loop. Keep signal
  handling async-signal-safe.
- A controller owns the session, registered names, editor, focus, history, dialogs and outputs. Render a busy
  screen before each synchronous operation. Return recoverable registration, SQL, I/O and memory errors to
  the workspace. Ctrl+C exits the process, including during execution.
- A renderer computes visible cells from state and terminal dimensions. Clip by display width, preserve UTF-8
  boundaries and escape invalid bytes and terminal control sequences in SQL, filenames, values and diagnostics.
  Only the terminal adapter emits ANSI control sequences.

### Delivery sequence

Each row is one independently reviewed PR, in order. Include tests and documentation for the behavior each
code PR introduces. Until PR 8, users opt in with `antb1 tui`. Expose actions as they become available.

| PR | Change | Acceptance criteria |
| --- | --- | --- |
| 1 | Record this design | Only this Proposed ADR and its index entry change. No runtime or build changes. |
| 2 | Add terminal input and rendering primitives | Simulated input and screen tests cover keys, paste, resize, clipping, unsafe bytes and restoration on exit or error. |
| 3 | Add the explicit workspace and SQL editor | `tui` opens, loads SQL without executing it, supports editing, help, focus and resizing, and rejects unsuitable terminals. |
| 4 | Add Parquet registration and schema browsing | Command-line and manual registrations share validation. Test globs, duplicate names, retries, types and quoted insertion. |
| 5 | Run SQL in the workspace | Show results using the existing table formatter initially. Test repeated execution, selection offsets, history, diagnostics, memory release and interruption. |
| 6 | Add the interactive result grid | Replace whole-table formatting with visible-cell rendering. Test chunk boundaries, empty and wide results, large values, nulls and navigation. |
| 7 | Add the three plan views | Compare each view with its engine output. Verify search, stale markers, grid lifetime and that tab changes never execute SQL. |
| 8 | Enable automatic entry and complete navigation | Test the full launch matrix, redirected streams and invalid options. Finish the palette, CLI help, README, architecture and SQL usage documentation. |

Run `pixi run check` before each PR and `pixi run check-full` on Linux for changes covered by the repository's
full-check rule, including CMake changes. Use generated fixtures and deterministic terminal tests. Keep current
one-shot golden tests. Before enabling automatic entry, verify standalone builds with `pixi run static` and
`pixi run static-check`. On Linux and macOS, manually check resizing and shell restoration after both normal
exit and Ctrl+C during a long query.

## Consequences

The split view lets users inspect results and plans alongside editable SQL. A scrolling prompt with a pager
would require leaving the output to edit the query. A terminal library would reduce input and layout work but
add a dependency to both development and standalone builds. Using POSIX and ANSI keeps the builds unchanged
at the cost of maintaining keyboard decoding, display width handling and terminal cleanup ourselves.

One session reuses registrations and follows the engine's serial execution model. The interface waits during
execution. Interrupting loses the session and its history. Rendering visible cells bounds formatting work,
but the engine still materializes the full result. A new execution can evict a previous result even on failure.

Persistent history, completion, file browsing, export and cancellation that preserves the session are deferred.
