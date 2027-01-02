# SQL subset

antb1 accepts a single `SELECT` statement over Parquet tables. The goal of the first slice is a small, exactly
specified subset that behaves like DuckDB, which serves as the test oracle. Everything outside the implemented subset
is rejected cleanly with an error and a source position (normally exit code 4), never answered wrongly.

This page is the contract: a PR that changes SQL behavior updates it in the same PR.

## What works today

All of this runs (the [grammar](#grammar) below accepts more than the binder answers): global and grouped
(`GROUP BY`) aggregates, `COUNT(DISTINCT ...)` included, projections (columns, constants, and `*` and `t.*`
anywhere among the select items), `WHERE`
conditions (comparisons between columns, expressions and literals, `[NOT] LIKE 'pattern'`,
`[NOT] IN (literal, ...)` and `[NOT] BETWEEN low AND high`, combined with `AND`, `OR` and `NOT`, with constant
integer arithmetic folded on a side and in an `IN` list), `GROUP BY` and `ORDER BY` (also by position), `HAVING`
(the same conditions on aggregates and keys), arithmetic (`+ - * / // %` and unary `-`) over integers, DOUBLE and
DECIMAL, the string
functions `strlen`, `regexp_replace` and `substring`, the timestamp functions `toDateTime`, `EXTRACT` and
`date_trunc`, and
`CASE` and `COALESCE` in every clause, dates written as casts or literals (`CAST('2013-07-01' AS DATE)`,
`'2013-07-01'::DATE`,
`DATE '2013-07-01'`), `LIMIT` and `OFFSET`, over one table of Parquet files or several joined by inner or left
outer joins, with uncorrelated `IN` subqueries, scalar and `EXISTS` subqueries correlated or not,
and `UNION ALL`, `UNION`, `INTERSECT` and `EXCEPT`
of two or more blocks. This covers all 43 ClickBench queries (see
[ClickBench status](#clickbench-status)). All 22 queries derived from TPC-H pass
(see [Queries derived from TPC-H](#queries-derived-from-tpc-h)).

```sql
SELECT COUNT(*), COUNT(DISTINCT OS), AVG(ResolutionWidth) AS width FROM hits WHERE OS BETWEEN 2 AND 44
SELECT WatchID, URL FROM hits WHERE URL LIKE 'https://%' AND Title NOT LIKE 'Promo_%' LIMIT 10
SELECT RegionID, COUNT(*) AS n, MAX(strlen(URL)) FROM hits GROUP BY 1 ORDER BY n DESC LIMIT 10 OFFSET 5
SELECT CounterID, COUNT(*) AS n FROM hits GROUP BY CounterID HAVING n > 260 AND MAX(URL) LIKE 'https%'
SELECT * FROM trips WHERE tr_promo IN (1, 2) AND NOT (tr_day > '2026-03-20'::DATE OR tr_rate < 1.25) LIMIT 5
SELECT z.label, SUM(t.tr_fare) FROM trips AS t JOIN zones AS z ON t.tr_pickup = z.zn_id GROUP BY z.label
SELECT AVG(t.tr_fare * f.tf_rate) FROM trips AS t, tariffs AS f WHERE t.tr_tariff = f.tf_code
SELECT CASE WHEN EXTRACT(DAY FROM tr_day) > 15 THEN 'late' ELSE 'early' END, COUNT(*) FROM trips GROUP BY 1
SELECT date_trunc('month', tr_day) AS m, MIN(tr_fare) FROM trips GROUP BY 1 ORDER BY m NULLS FIRST
```

- Each table is registered with `--table NAME=PATH[,PATH|GLOB]` (an identifier or a `"quoted identifier"`, matched
  ASCII case-insensitively), once per table, or given as a string literal with a path or glob, e.g.
  `FROM '/data/hits_*.parquet'`. The examples above read a hits-shaped table and the join fixtures `trips`, `zones`
  and `tariffs` ([Fixtures](testing.md#fixtures)).
- Only the columns a query references are decoded. `COUNT(*)` without `WHERE` is answered from the Parquet footers
  (no data page is read); under `WHERE` it counts the rows the filter selects without copying them.
- Result names and types follow DuckDB ([Binding](#binding)); values follow the [Semantics](#semantics) below.
- `--` line comments, `/* block */` comments and one trailing `;` are allowed.
- SQL outside the grammar (`IS TRUE`, other functions, ...) fails
  with exit code 4 and points at the first unsupported token. A `FROM` list of tables and paths, joined by commas,
  `CROSS JOIN`, `[INNER] JOIN ... ON`, `LEFT [OUTER] JOIN ... ON` or `FULL [OUTER] JOIN ... ON`, with aliases and
  qualified names, is answered. Relations that no join key connects are a cross product
  ([ADR 0040](adr/0040-nested-loop-joins.md)), answered as a nested loop whose conditions between them (an inequality,
  `<>`, OR, or none) decide its pairs; a derived table or a CTE reference of exactly one row (an aggregate without
  `GROUP BY`, `HAVING`, `LIMIT` or `OFFSET`) that no condition reads, but one of the block's slot (a subquery
  conjunct, or one that holds a subquery's value), joins the others as one row. A `LEFT JOIN` or a `FULL JOIN` whose
  `ON` has no equality key between its own two inputs is a nested loop too,
  padding the rows no pair passes (ADR 0040's OJ4c).
  A derived table and a `WITH` list are answered too, each bound as a sub-plan of its own. Of the subquery forms in
  an expression, `x [NOT] IN (query)` -- also written `x = ANY (query)` or `x = SOME (query)`, and `x <> ALL (query)`
  or `x != ALL (query)` for `NOT IN` -- is answered as a top-level `AND` conjunct of `WHERE`, of an inner join's `ON`
  or of `HAVING`, under any number of `NOT`s, where `x` is an operand (a column, an aggregate, a literal, or an
  expression over them or over a subquery's value; a string literal takes a `DATE` or `TIMESTAMP` set's type, as in
  DuckDB) and the query has exactly one column, a set operation of arms that read no enclosing block included (ADR
  0041's SQ7b); an `IN` key needs a type that holds both sides (so no `DOUBLE`, and no `DATE` against a `TIMESTAMP`),
  and a `VARCHAR` against another type, or a `DATE` or a `TIMESTAMP` against a number, is DuckDB's bind error (exit
  code 1). The same `x [NOT] IN (query)` that reads no enclosing block is a condition
  anywhere inside a condition of `WHERE`, of an inner `ON` (one inside a `FULL JOIN`'s left input too) or of `HAVING`
  -- under `OR`, `NOT` and `CASE WHEN` -- and in a
  `CASE WHEN` of a select item, an `ORDER BY` item, a `GROUP BY` key or an aggregate's argument (ADR 0041's SQ7a): a
  null-aware mark join gives each row TRUE where `x` is in the set, FALSE where the set is empty (even for a NULL `x`),
  else NULL where `x` is NULL or the set holds a NULL, else FALSE, and `NOT IN` is `NOT` over it. One probe and set
  written twice in a slot, `IN` and `NOT IN` alike, are one join; an `IN` that every branch of an `OR` shares is a
  semi join (OR factoring makes it a conjunct).
  A scalar subquery that reads no enclosing block is a value anywhere inside a condition of `WHERE`, of an
  inner join's `ON` (one inside a `FULL JOIN`'s left input too) or of `HAVING`: under `AND`, `OR`, `NOT` and `CASE`,
  in arithmetic (over aggregates and `GROUP BY` keys in `HAVING`), functions, `COALESCE` and casts, `IS [NOT] NULL`,
  `IS [NOT] DISTINCT FROM`, an `IN` list, `LIKE`'s operand and `BETWEEN`. It is a value anywhere in the select items
  and the `ORDER BY` of a block too (ADR 0041's SQ2): alone, in arithmetic over columns, `GROUP BY` keys and
  aggregates, functions, `COALESCE`, casts and `CASE`, next to a star, under `SELECT DISTINCT`, in grouped and global
  blocks; in a `GROUP BY` key, which the select list, `HAVING` and `ORDER BY` match by the same expression, its alias
  or its position; in an aggregate's argument that reads a column; and in such a block of an `IN` subquery, of a scalar
  subquery, of a derived table, a CTE or a compound's block. `HAVING` reads the alias of a select item that holds one.
  Its query may have any shape: its value is NULL over no row, the row's over one, and over two or more the query fails
  with DuckDB's error (exit code 1). An `EXISTS` block's select list is dropped, as in DuckDB, so a value there is bound
  for its errors of binding and refusals only, and never computed, unless the block's `ORDER BY` reads its item or the
  list is the block's rows (a `SELECT DISTINCT`'s, a compound's), or it stands in an aggregate's argument, which is
  computed (divergence D32). A correlated scalar subquery is a value in any expression of a condition of `WHERE` or of
  an inner `ON` (ADR 0041's SQ5a), and in the select items, `ORDER BY`, `GROUP BY` keys and aggregate arguments that
  read a column, in any block (SQ5b). Supported inner plans include ungrouped aggregates and grouped or plain
  subqueries with supported correlation. A scalar returns NULL for no row and rejects more than one row.
  SQ14 applies literal `LIMIT` and `OFFSET` within each binding, after grouping, DISTINCT, or set operations.
  Above grouping, a correlated scalar can read the enclosing block's grouped FROM columns in `HAVING`, a select item
  or `ORDER BY` (SQ13). A rolled-up key supplies NULL.
  A correlated reference to an ungrouped column is a bind error. A subquery can also read a supported
  aggregate of its immediate enclosing block (SQ13). Above a global aggregation the subquery can only
  correlate through those aggregate results. A scalar aggregate with no equality key can compare an
  inner integer column with an enclosing integer of another width when both fit exactly in a common
  integer type. An inequality can use integer arithmetic on the inner side when the planner proves
  it safe. The enclosing side can use a single integer addition, subtraction or multiplication
  when the planner proves it fits the result type. Its operand proof handles columns, integer literals,
  exact widening casts, remainders by positive integer literals and COALESCE. For MIN and MAX, the
  planner can use the exact bounds of the aggregate's input
  column. The domain groups by the computed integer threshold and retains any original bindings
  that the subquery also reads. Dividing an integer binding by a positive integer literal compares
  in DOUBLE and keeps the original integer binding as the key. The binding source must be safe to
  replay and order independent. The independent inner input must also be safe to evaluate before
  comparing any rows. An order-independent AVG of enclosing integer inputs can supply a DOUBLE
  inequality threshold. Its domain uses the enclosing hashable grouping keys and a NULL-equal
  threshold comparison to join the results back.
  A grouped block can expose a grouping key through an explicit select alias. A subquery in the
  select list can use an earlier alias, one in `ORDER BY` can use any alias, and one in `HAVING` can use
  an alias named by a bare `GROUP BY` key. The subquery's own columns take precedence. An unqualified
  reference that matches both an enclosing explicit alias
  and a FROM column is a bind error. A qualified reference can read the grouped FROM column.
  Aliases of other select expressions and aliases inside an enclosing aggregate's argument still exit 4.
  A bare name that refers to a whole FROM row also exits 4. If a GROUP BY ordinal precedes the same
  item's named key, the alias reads DuckDB's duplicate grouping key, INTEGER 42, or NULL when a
  grouping set omits that key. The selected item still reads its original grouping key. A written
  INTEGER literal `42` above grouping reads the last synthesized key and follows its NULL padding.
  A function argument that requires a constant, such as ROUND precision, still requires a constant.
  Other unsupported placements exit 4, including an `IN` subquery outside a condition (a BOOLEAN value,
  `SELECT x IN (query)` or `(x IN (query)) IS NULL`), one whose `x` is the `NULL` literal, reads an enclosing
  block or is correlated, every quantified comparison but `= ANY`, `= SOME` and `<> ALL` (or `!= ALL`) over a
  query (`< ANY`, `= ALL`), a value written inside a `ROLLUP`, `CUBE` or `GROUPING SETS` element (a plain key next to
  them, and an alias or a position of a value item inside them, are answered), as an aggregate's whole argument or in
  one of values and literals alone (`SUM((query))`, until constant aggregate arguments), an `IN` over the aggregate of a
  correlated subquery, in `LIMIT` or `OFFSET` and in a `LEFT` or `FULL JOIN`'s `ON` among them; a subquery column count
  other than one is a bind error, as in DuckDB.
  `EXISTS (query)` that reads no enclosing block is a condition anywhere
  inside a condition of `WHERE`, of an inner `ON` or of `HAVING` (under `AND`, `OR`, `NOT` and `CASE WHEN`) and in a
  `CASE WHEN` of such a select item or `ORDER BY` item, though not a value of its own (`SELECT EXISTS (query)`); a
  correlated one anywhere inside a condition of `WHERE` or of an inner `ON`, and in a `CASE WHEN` of a select item, an
  `ORDER BY` item, a `GROUP BY` key or an aggregate's argument that reads a column (ADR 0041's SQ8a, below). Above
  grouping, correlated `EXISTS` can read grouped FROM columns in `HAVING` or in a `CASE WHEN` in a select item or
  `ORDER BY` (SQ13). It retains the scalar slice's restrictions on enclosing aliases and window compositions.
  Above a global aggregation, `EXISTS`, `IN` and `NOT IN` subqueries can correlate through aggregate results
  of the enclosing block. A correlation through a FROM column of that block exits 4.
  `TRY_CAST`, lateral references and more than 256 relations counting every sub-plan and subquery also exit 4.
  A query in parentheses that starts with neither
  `SELECT` nor `WITH` is refused at its first token: in an expression `(FROM t)` and `(TABLE t)` are, since those
  words are reserved, while `(VALUES (1))` and `(PIVOT ...)` are not — `VALUES` and the `PIVOT`, `SHOW`,
  `SUMMARIZE` and `DESCRIBE` family are names there (divergence D21), so `VALUES(1)` is a call and
  `-UNPIVOT(a)` keeps its canonical form. In `FROM`, where none of them is a name, every one of them is refused
  ([ADR 0025](adr/0025-values-table-constructor.md) postpones the constructor itself). A `(` opens a nested
  query only when a reserved query word follows it, so `((a + 1))` is an expression in two pairs of parentheses and the
  inner pair of `((SELECT ...))` is the subquery; `[NOT] IN ((query))` is therefore an `IN` list holding one scalar
  subquery, where DuckDB reads an `IN` subquery and answers it as the single-paren form (divergence D22). antb1 keeps
  its own reading and exits 4 there, at the inner `(`. Malformed SQL (a syntax error) and SQL that is wrong for the
  tables (a bind error) fail with exit code 1.

```bash
pixi run antb1 query -f query.sql --table hits=/data/clickbench/hits_0.parquet --clickbench
pixi run antb1 explain -f query.sql --table hits=/data/clickbench/hits_0.parquet --clickbench
pixi run antb1 explain --analyze -f query.sql --table hits=/data/clickbench/hits_0.parquet --clickbench
pixi run antb1 query -f query.sql --table trips=/data/trips.parquet --table zones=/data/zones.parquet
```

Globs are allowed in the file-name part of a path only (`/data/hits_*.parquet`, not `/data/*/hits.parquet`) and
expand to a sorted file list. All files of a table must have the same schema (divergence D1 below).

## Interactive SQL editor

Run `antb1` in a terminal to start editing SQL. Both stdin and stdout must be terminals and `TERM` must
be set to a nonempty value other than `dumb`. Set `NO_COLOR` to a nonempty value for monochrome display.
**Opening the workspace never runs SQL**, even when the initial tab is Analyze.

| Command in a supported terminal | What opens |
| --- | --- |
| `antb1`, `antb1 tui` or `antb1 query` without SQL | Empty editor with Results selected |
| `antb1 tui -c "SELECT amount FROM sales"` or `antb1 tui -f query.sql` | Editor with the supplied SQL and Results selected |
| `antb1 query -i -f query.sql` | Editor with the file contents and Results selected |
| `antb1 explain` without SQL | Empty editor with Explain selected |
| `antb1 explain --physical` without SQL | Empty editor with Physical selected |
| `antb1 explain --analyze` without SQL | Empty editor with Analyze selected |
| `antb1 explain --interactive --analyze -c "SELECT amount FROM sales"` | Editor with the supplied SQL and Analyze selected |
| `antb1 schema` without tables | Schema browser with the registration form open |

For `query` and `explain`, use `-i` (`--interactive`) to edit SQL from `-c` (`--command`) or `-f` (`--file`)
before submitting it. The initial tab is the same as when you omit both SQL options. An empty SQL file
opens an empty editor. The editor needs stdin for keys, so `-c -` is a usage error with `-i` or `tui`.

Without `-i`, supplying either SQL option keeps the one-shot behavior, even with `-c -` to read stdin
or no `--table` option. An empty SQL file then produces a parse error. An empty argument (`-c ""` or
`-f ""`) is a usage error for `query` and `explain` in either mode.
`schema` with tables, `bench`, `version` and help keep their usual command-line behavior.

With redirected stdin or stdout or an unusable terminal type, `antb1` and `antb1 tui` report usage
errors (exit 2). So do `query` and `explain` without SQL or with `--interactive`. A failed interactive
request never falls back to running the SQL. In that environment, `schema` without tables exits
successfully with empty stdout.

Interactive `tui`, `query` and `explain` sessions share the query settings for `--threads`, `--batch-size`,
`--memory-limit`, `--build-side-ratio`, `--join-order`, `--set` and `--knobs-strict`. Bare `antb1` and
interactive `schema` use the query defaults. With `explain`, execution settings require `--analyze`.
Use `--format`, `--timing` and tracing options such as
`--trace` and `--trace-out` only on one-shot commands. Interactive entry rejects these options before
opening the terminal or creating a trace file. Invalid options, missing values and conflicting SQL sources
also fail before terminal setup.

Press **Ctrl+P** to open the command palette. The list includes actions for the current output and
registered tables. Type part of a command name or shortcut to filter the list
case-insensitively. Select an action with Up or Down and press Enter to perform it. **F1** opens the
shortcut list. Scroll help with Up, Down, Page Up, Page Down, Home and End. Esc closes either view.

### Mouse controls

The workspace enables mouse reporting on entry and disables it on exit, including Ctrl+C. Use
`antb1 --no-mouse` or `antb1 tui --no-mouse` to keep the terminal's own text selection.
Interactive `query`, `explain` and `schema` accept the same flag. One-shot commands reject it.
All keyboard controls remain available, including in terminals without SGR mouse support.

| Mouse action | Effect |
| --- | --- |
| Click inside a pane | Focus the pane. In SQL, place the cursor at the clicked character. |
| Drag in SQL | Select text, including across lines. |
| Drag the vertical divider or the output heading | Resize the sidebar or adjust the split between SQL and output. |
| Scroll the wheel | Scroll the pane under the pointer without changing focus. In a dialog, scroll its content. |
| Click a table name | Collapse or expand the column list. |
| Double-click a column | Insert its quoted name into SQL, replacing any selection. |
| Click a tab, including its function key label | Switch to cached output without running SQL. |
| Click a result cell | Select it. Double-click to inspect the full value. |
| Click a command or history row | Select the entry. Press Enter or click the footer action to confirm. |
| Click a footer shortcut | Perform the displayed action, including Run or Analyze when shown. |

### Working with tables and SQL

Register Parquet tables at startup with `--table sales=sales.parquet` or press F3 and enter
`NAME=PATH[,PATH|GLOB...]`. Press Enter to register or Esc to cancel. If registration fails, correct
the input and retry. After registration, press Esc to return from the schema browser to the editor.
Existing tables stay available. Type overrides from `--column-type` and `--clickbench`
apply to both startup and interactive registrations.

The schema browser shows each table's row count and the combined size of its Parquet files.
Expand a table to see its columns indented below it.

From the editor, press Shift+Tab to focus the visible schema sidebar. Use Up and Down to select a table
or column, Home and End to jump to the first or last item, and Left and Right to collapse and expand tables.
Left on a column selects its table. Enter inserts the selected name as one double-quoted SQL identifier,
replaces any selection and returns to the editor. Ctrl+Z undoes the insertion.

**F5 runs the selection or, with nothing selected, the entire buffer as one statement.** F6, F7, F8 and F10
use the same SQL. While a query runs, wait for the busy screen to close or press Ctrl+C to restore the
terminal and exit the process.

| Key | Tab | What happens |
| --- | --- | --- |
| F5 | Results | Run the query and browse its rows |
| F6 | Explain | Show the logical plan without executing the query. `tui --addresses` and `explain --addresses` add private operator addresses here only |
| F8 | Physical | Show the physical plan without executing the query |
| F7 | Analyze | Execute the query and show the physical plan with row counts, timings, peak memory and operator metrics |
| F10 | Debug | Pause on the bound plan and step through optimization and physical planning without executing SQL |

Use **Ctrl+Left** and **Ctrl+Right** to switch tabs without submitting SQL. Each tab keeps its own
scroll position. Only Results previews the SQL that produced its output. Edits and successful table
registrations mark previous output stale. F6, F8 and F10 preserve the grid. F5 and F7 clear it before
execution, even if the query fails. Analyze discards the rows it produces. Press F5 to populate Results again.

Explain, Physical and Analyze use color to distinguish operators, details and runtime statistics
unless `NO_COLOR` is set to a nonempty value. Analyze shows elapsed time, CPU time, rows, peak memory and
thread count in the pane heading. When they do not all fit, CPU time moves to the summary below the plan.
Both lines stay visible as the plan scrolls and are excluded from search.
When space is tight, `Σ` marks the totals, `r` and `t` label rows and threads, and `Analyze*` marks stale output.

Tab cycles focus from the editor to the active output tab, then to the schema sidebar when visible and
back to the editor. Shift+Tab reverses the order. In a plan, scroll with the arrows, Page Up, Page Down,
Home and End. Press **/**, type a case-sensitive literal and press Enter to highlight matches.
Use **n** and **N** to move to the next or previous match, wrapping at either end. Esc cancels the prompt.
Submit an empty search to clear the highlights. Each tab keeps its own search.

For SQL errors, an exclamation mark labels the line in the editor. The diagnostic uses the original
buffer's line and byte column, even for a selection. The active tab shows setting diagnostics for any
`--set` options evaluated before an error.

In Results, move between cells with the arrows and page through rows
with Page Up and Page Down. Home and End select the first and last row in the current column. Ctrl+Home
and Ctrl+End jump to the first and last cell. F4 expands the focused pane. Column headers stay visible
while scrolling. The grid shows SQL nulls as `<NULL>` and the string `NULL` as `NULL`.

Enter opens the full value of the selected cell. Use Up, Down, Page Up, Page Down, Home and End to read
long values. The viewer reports byte positions and escapes control bytes. Esc returns to the same cell.
If the heading says **D Settings**, press D in Results to read the query's setting diagnostics and D again
to return to the grid.

The Results summary shows row and column counts, elapsed execution time and peak session memory in bytes.
The grid formats visible cells as you scroll. The engine still holds the full result in memory until
the next Run, Analyze or exit. Use `LIMIT` to bound the number of rows.

F9 lists the last 100 distinct nonblank submissions, including failures, newest first. Choose one with the
arrow keys and press Enter to load it without executing it. Ctrl+Z undoes a recall that changed the text.
Recalling identical SQL clears the selection and preserves results and undo history. The editor never writes
back to the file. **Quitting discards all edits and history.**

| Key | Action |
| --- | --- |
| Arrows, Home, End | Move by character or line, or to the start or end of the line |
| Ctrl+Home, Ctrl+End | Move to the start or end of the buffer |
| Shift with movement keys, Ctrl+A | Extend the selection or select all |
| Enter, Ctrl+T | Start a line with the current indentation or insert two spaces |
| Ctrl+Z, Ctrl+Y | Undo or redo. A bracketed paste is one edit |
| F1 | Show scrollable help |
| Ctrl+P | Search and run a command |
| Esc | Close a dialog or return to the editor |
| Tab, Shift+Tab | Cycle pane focus forward or backward |
| F2 | Toggle the schema sidebar or open the full browser on narrow screens |
| F3 | Add a Parquet table |
| F4 | Maximize or restore the focused pane |
| F5 | Run selected SQL or the entire buffer |
| F6, F8 | Inspect the logical or physical plan |
| F7 | Execute with profiling and discard rows |
| Ctrl+Left, Ctrl+Right | Switch to the previous or next output tab |
| /, n, N | Search a plan or diagnostic, then visit the next or previous match |
| F9 | Recall a submission from history |
| F10 | Start the optimizer debugger |
| Ctrl+Q, Ctrl+C | Quit normally or interrupt with exit code 130 |

### Debugging a plan

Press **F10** and then **F4** for a larger view. The tree shows the current plan. A green `+`
marks an addition, a yellow `~` a change and a cyan `↕` a move. The evidence pane lists removed
operators with a red `-`. These markers also work with `NO_COLOR`. Step back to see the previous tree.

| Key in Debug | Action |
| --- | --- |
| `]` or Ctrl+Y | Show the next saved step, continuing live planning when needed |
| `[` or Ctrl+Z | Step back through saved plans |
| Home, End | Return to the first step or finish planning |
| A | Switch between changes only and every pass, including skipped passes |
| E | Expand and scroll the evidence, or return to the plan. On narrow screens this switches the view |
| K | Edit session settings. Up and Down select a row, Left, Right or Space change its value, Enter saves and Esc discards |
| R | Restart at the beginning, the selected pass or the first divergence from saved steps |

Logical steps start with L0. Physical steps P1 through P7 preview F5's initial plan with the saved
execution settings. F8 still evaluates only planner settings. P6 shows the physical operators and
the total physical build time. P7 reports validation. Use A to see steps with no visible change.
Elapsed planning time excludes pauses. Costs and row estimates describe planner decisions. A dash
indicates an unavailable estimate. Only F7 measures execution. Runtime guards and retries may change
the plan that actually runs.

Press **K** in the Debug tab to edit global `--set` values and `--knobs-strict`, even before
starting a plan. The dialog shows the selected setting's phase, scope and decision site.
You can also click a value to cycle through its choices. Enter with no changes or Esc returns
to the current view without ending a live pause.

Local targets appear as planning progresses. L4 captures Aggregate targets before metadata count
replacement and P1 captures Join targets. Press Tab to page through a long selector. An unset
local value inherits the global policy. An explicit local `auto` can override a global `off`.
Saved selectors remain editable even when they are absent from this statement.

Enter validates all edits together and applies them to future statements in this workspace.
The next plan resolves selectors against its operators. Saving marks previous output stale and
keeps the selected step visible. No edit executes SQL.

Press **R** to restart with the saved settings. Pick an option with the arrows or mouse, then
press Enter or click **Enter Restart**. Esc cancels and leaves the current pause intact.

- **Beginning** stops on the bound plan.
- **Selected pass** finds the same occurrence of the rule in the same phase, attempt and trial.
- **First divergence** compares every pass in order, including hidden ones. It stops at a different
  pass, outcome, plan or decision, ignoring elapsed time and temporary IDs. If all saved steps match,
  it pauses at the end of the saved history. If detail was truncated, Debug still reports a
  difference in the pass, outcome, reason or available plan trees. Otherwise it stops and
  reports that the comparison is incomplete.

Restart replaces the whole history, including steps after the cursor. A requested stop stays
visible even if the new pass made no change. If the target disappears, Debug reports where
planning ended. Restart reuses the original SQL range while the buffer is unchanged. After an
edit it uses the current selection or the whole buffer, just like F10.

Switching tabs alone preserves the live pause. Editing SQL, saving settings, submitting another
statement or registering a table ends that planning call. You can still browse the saved steps.
If planning fails after a step, the last step keeps the error in its evidence. F10 starts again
with the current selection or buffer. The debugger limits saved plan and evidence detail to 16 MiB per history
and labels truncated output. It does not write a trace file.

## Grammar

The parser accepts this grammar; the binder checks the subset described below against the tables. Window syntax,
binding and executable support are distinguished below. Keywords are case-insensitive.

```ebnf
statement   = query , [ ";" ] ;
query       = [ "WITH" , cte , { "," , cte } ] , primary ,
              { ( "UNION" | "INTERSECT" | "EXCEPT" ) , [ "ALL" | "DISTINCT" ] , primary } ,
              [ "ORDER" , "BY" , order_item , { "," , order_item } ] ,
              [ limit_offset ] ;
primary     = block | "(" , query , ")" ;
cte         = identifier , [ columns ] , "AS" , "(" , query , ")" ;
block       = "SELECT" , [ "DISTINCT" ] , select_list , "FROM" , from_list , [ "WHERE" , expr ] ,
              [ "GROUP" , "BY" , group_item , { "," , group_item } ] , [ "HAVING" , expr ] ,
              [ "WINDOW" , window_def , { "," , window_def } ] ;
group_item  = expr | grouping ;   (* grouping elements parse, and are refused: see below *)
grouping    = "(" , ")" | "(" , expr , "," , expr , { "," , expr } , ")"
            | ( "ROLLUP" | "CUBE" ) , "(" , rollup_item , { "," , rollup_item } , ")"
            | "GROUPING" , "SETS" , "(" , group_item , { "," , group_item } , ")" ;
rollup_item = expr | "(" , expr , "," , expr , { "," , expr } , ")" ;
limit_offset = "LIMIT" , integer , [ "OFFSET" , integer ] | "OFFSET" , integer , [ "LIMIT" , integer ] ;
select_list = select_item , { "," , select_item } ;
select_item = "*" | identifier , "." , "*" | expr , [ [ "AS" ] , identifier ] | "NULL" , [ "AS" , identifier ] ;
order_item  = expr , [ "ASC" | "DESC" ] , [ "NULLS" , ( "FIRST" | "LAST" ) ] ;
from_list   = from_item , { "," , from_item
                          | "CROSS" , "JOIN" , from_item
                          | [ "INNER" ] , "JOIN" , from_item , "ON" , expr
                          | "LEFT" , [ "OUTER" ] , "JOIN" , from_item , "ON" , expr
                          | "FULL" , [ "OUTER" ] , "JOIN" , from_item , "ON" , expr } ;
from_item   = ( identifier | string_literal ) , [ [ "AS" ] , identifier | "AS" , string_literal ]
            | "(" , query , ")" , [ ( [ "AS" ] , identifier | "AS" , string_literal ) , [ columns ] ] ;
columns     = "(" , identifier , { "," , identifier } , ")" ;
column_ref  = [ identifier , "." ] , identifier ;
expr        = expr , "OR" , expr | expr , "AND" , expr | "NOT" , expr | condition | sum ;
condition   = sum , cmp_op , sum
            | sum , [ "NOT" ] , "LIKE" , sum
            | sum , [ "NOT" ] , "IN" , "(" , expr , { "," , expr } , ")"
            | sum , [ "NOT" ] , "IN" , "(" , query , ")"
            | "EXISTS" , "(" , query , ")"
            | sum , [ "NOT" ] , "BETWEEN" , sum , "AND" , sum
            | sum , "IS" , [ "NOT" ] , "NULL"
            | ( sum | "NULL" ) , "IS" , [ "NOT" ] , "DISTINCT" , "FROM" , ( sum | "NULL" ) ;
sum         = sum , ( "+" | "-" ) , product | product ;
product     = product , ( "*" | "/" | "//" | "%" ) , unary | unary ;
unary       = "-" , unary | postfix ;
postfix     = primary , { "::" , type } ;
primary     = column_ref | literal | "(" , expr , ")" | "(" , query , ")" | agg_call | window_call
            | identifier , "(" , [ expr , { "," , expr } ] , ")"
            | "CASE" , [ expr ] , "WHEN" , expr , "THEN" , ( "NULL" | expr ) ,
              { "WHEN" , expr , "THEN" , ( "NULL" | expr ) } , [ "ELSE" , ( "NULL" | expr ) ] , "END"
            | "EXTRACT" , "(" , identifier , "FROM" , expr , ")"
            | ( "CAST" | "TRY_CAST" ) , "(" , expr , "AS" , type , ")" ;
type        = identifier , [ "(" , integer , { "," , integer } , ")" ] ;
agg_call    = ( "COUNT" , "(" , "*" , ")"
            | "COUNT" , "(" , "DISTINCT" , expr , ")"
            | ( "COUNT" | "SUM" | "AVG" | "MIN" | "MAX" | "STDDEV_SAMP" | "STDDEV" | "STDDEV_POP"
              | "VAR_SAMP" | "VARIANCE" | "VAR_POP" ) , "(" , expr , ")" ) , [ agg_filter ] ;
agg_filter  = "FILTER" , "(" , "WHERE" , ( expr | "TRUE" | "FALSE" | "NULL" ) , ")" ;
cmp_op      = "=" | "<>" | "!=" | "<" | "<=" | ">" | ">=" ;
literal     = [ "-" ] , integer | [ "-" ] , decimal | string_literal | "DATE" , string_literal
            | "TIMESTAMP" , string_literal ;
```

Operators bind from loosest to tightest: `OR`, `AND`, `NOT`, the comparisons with `LIKE`, `IN`, `BETWEEN`, `IS
[NOT] NULL` and `IS [NOT] DISTINCT FROM` (which do not chain: `a = b = c`, `a = b IS NULL`, `a = b IS DISTINCT FROM c`
and `a BETWEEN 1 AND 2 = b` are unsupported; the bounds
of `BETWEEN` bind like the operand of
`+`, so its `AND` is its own and `a BETWEEN 1 AND 2 AND b = 3` is two conjuncts), `+` and `-`, `*`, `/`, `//` and `%`,
unary `-`, `::`; binary operators are left-associative, and parentheses group. An expression may be at most 256 levels
deep, counted along its deepest path through operators and parentheses (the top-level `AND` chain of `ON`, `WHERE` and
`HAVING` does not count, unless an `OR` makes it one tree), else it is unsupported. In a chain such as `a + b + c` each
operator pushes everything before it one level down, so `f(f(...)) + 1 + 1` counts the calls and the operators together.
A `::` and a unary `-` count one level more, as they do in the canonical form `CAST(x AS T)` and `-(x)` (a `-` before a
parenthesized operand does not), and so does a `NOT` that is the right operand of a comparison or of arithmetic, a
`LIKE` pattern or a `BETWEEN` bound (`a = NOT b` is `a = (NOT b)`). A `-` that is part of a number (see the lexical
rules) counts one level, as a parenthesis does, unless it stands directly before the digits: `-1` is as deep as `1`,
`- -1` as `(1)` and `-(1)` as `((1))`. The canonical form writes an `ON`, `WHERE` or `HAVING` predicate with a
top-level `OR` without parentheses, so it reads back as it was parsed. Aggregates are allowed in the select list,
`HAVING` and `ORDER BY`, and cannot be nested; one in `ON`, `WHERE` or `GROUP BY` is a syntax error.
A window aggregate may consume an ordinary aggregate (`SUM(SUM(a)) OVER ()`). The inner aggregate belongs to
the query block; the outer window does not itself make the block aggregate.

For a `HAVING` comparison against a scalar `SUM` over the same filtered input, the planner can derive
the total from the grouped sums with a whole-partition window. All groups contribute before the
comparison, including the NULL key. A literal multiplier on the scalar sum applies to the total.
This requires matching arguments and a bound that proves exact accumulation. Wide DECIMAL products
qualify when exact input ranges prove that each unscaled product fits in BIGINT. DOUBLE sums and
unproven cases keep the independent aggregate. For a single scan, the planner also keeps that
aggregate when it expects too many groups to buffer cheaply. Joined inputs can still benefit from
avoiding the second join. A memory retry can also use the original plan.

### Window syntax, binding and execution (W1–W4)

Parsing, internal binding and executable support are separate contracts:

```ebnf
window_call = identifier , "(" , [ "ALL" | "DISTINCT" ] ,
              [ "*" | expr , { "," , expr } ] , ")" ,
              [ agg_filter ] ,
              [ "FROM" , ( "FIRST" | "LAST" ) ] , [ ( "RESPECT" | "IGNORE" ) , "NULLS" ] ,
              "OVER" , ( identifier | window_spec ) ;
window_def  = identifier , "AS" , window_spec ;
window_spec = "(" , [ identifier ] , [ "PARTITION" , "BY" , expr , { "," , expr } ] ,
              [ "ORDER" , "BY" , order_item , { "," , order_item } ] , [ frame ] , ")" ;
frame       = ( "ROWS" | "RANGE" | "GROUPS" ) ,
              ( bound | "BETWEEN" , bound , "AND" , bound ) ,
              [ "EXCLUDE" , ( "CURRENT ROW" | "GROUP" | "TIES" | "NO OTHERS" ) ] ;
bound       = "CURRENT ROW" | ( "UNBOUNDED" | expr ) , ( "PRECEDING" | "FOLLOWING" ) ;
```

`window_call` is an expression in SELECT and final ORDER BY. Modifier eligibility, argument rules and legal frame
bound combinations further restrict this structure. Window keywords stay contextual, including inherited names
such as `OVER (rows)`.

| Slice | Parsed structure | Internal binding | Execution owner |
| --- | --- | --- | --- |
| W2 | Existing aggregate calls with inline partition expressions and no ordering or frame | Whole-partition WindowNode | Supported |
| W3 | RANK with inline partition/order expressions and omitted frame | BIGINT WindowNode result | Supported |
| W4 | Aggregate with explicit ROWS UNBOUNDED PRECEDING, or BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW | ROWS-prefix WindowNode | Supported |
| W5 (ROW_NUMBER) | ROW_NUMBER with inline partition and order expressions and omitted frame | BIGINT WindowNode result | Supported |
| W5–W7 | Other ranking functions, implicit ordered RANGE, named references/definitions and inheritance | Unsupported with owner | W5–W7 |
| W8a–d | ROWS/RANGE/GROUPS bounds, shorthand/BETWEEN, exclusions | Unsupported with owner | W8a–d |
| W9a–d | Navigation/value calls, RESPECT/IGNORE NULLS, NTH_VALUE FROM FIRST/LAST | Unsupported with owner | W9a–d |
| W10a | Explicit window ALL/DISTINCT | Unsupported with owner | W10a |
| W10b | FILTER (WHERE condition) on ordinary and supported window aggregates | Per-aggregate argument mask | Supported for available aggregate and frame forms |

Window calls retain their function spelling, quoted names, modifiers, named versus inherited specifications,
ordering modifiers, frame bounds and source spans. Omitted frames remain omitted. An ordered aggregate with
an omitted frame belongs to W6 and never becomes a ROWS prefix. Window keys bind as expressions, without final
ORDER BY alias or ordinal interpretation. Named-window resolution and inheritance remain W7.

`ROW_NUMBER()` assigns consecutive BIGINT values starting at one in each partition. Rows with equal
ordering keys receive distinct numbers. Use a unique tie-breaker in the window ORDER BY to determine
which peer gets each number. With no PARTITION BY there is one partition, and with no ORDER BY the
numbers within each partition follow the order in which the window reads its input.

An aggregate's `FILTER (WHERE condition)` includes only rows whose condition is true. False and NULL
exclude the row from that aggregate. The condition uses supported SQL conditions, or a standalone
`TRUE`, `FALSE` or `NULL`. The aggregate argument and both sides of the filter's Boolean operators are
evaluated before masking. CASE inside an argument or condition still evaluates its selected branch.
With no included rows, COUNT returns zero and other supported aggregates return NULL.
A filter changes neither output rows nor frame positions. Ordinary aggregates and whole-partition or
ROWS-prefix window aggregates support FILTER, including a window filter over already grouped values.
Ordinary aggregate filters can read scalar subqueries, EXISTS and membership marks, including
correlated forms that the decorrelator supports. These subqueries bind to the aggregate's input
rows and evaluate before the mask. The decorrelator can also resolve enclosing bindings read by the
subquery. Ordinary aggregate filters can also read columns directly from the immediately enclosing
block. References in the argument and filter determine which block owns the aggregate. A local
reference keeps it in its own block, and references only to enclosing blocks can make it an aggregate
of the closest block it reads. An enclosing reference used as a local grouping key follows the same
rule as in an unfiltered aggregate. If the plan can evaluate a filter, its aggregate argument,
or a nested subquery before the enclosing binding restricts the input, the binder requires a
safety proof for that early evaluation. The planner can refuse predicates that distinguish the
sign of zero in an enclosing floating-point binding.
Window filters can read scalar subqueries, EXISTS and membership marks, including correlated forms
that the decorrelator supports. A select-list alias cannot stand in for an input column in FILTER.
Window DISTINCT combinations, additional frame forms and exclusions depend on their corresponding
window items.

Subqueries in supported window arguments, PARTITION BY, ORDER BY and FILTER evaluate after grouping
and HAVING and before their window. Scalar subqueries, EXISTS and membership in SELECT or final
ORDER BY of a windowed query evaluate after its windows. At either stage, correlated subqueries
can read non-floating bindings from surviving rows or groups of the window's block. Bindings of
nested correlations must also be non-floating because a binding can group signed zeros together
while a subquery distinguishes their signs. The planner requires a safety proof for computations
in these subqueries, including nested ones. A scalar subquery produces NULL over no rows and raises
a cardinality error over multiple rows.

An ordinary aggregate that feeds a window still reads its argument and filter before grouping.
Existing aggregate types and argument rules apply. A scalar subquery as the entire argument to a
window aggregate remains W11a. Bare EXISTS and IN subqueries in a window argument or key are
BOOLEAN operands deferred to W11b.

A scalar subquery can use enclosing bindings with RANK, ROW_NUMBER, and safe window aggregates
over whole partitions or supported ROWS prefixes. Each window partitions by the complete binding
tuple in addition to its written partition keys. WHERE determines the rows in each binding, while
FILTER determines which of those rows the aggregate reads. Ranking peers are compared within each
binding using the written ordering. For ROW_NUMBER and ROWS prefixes, add a unique order key when
the result depends on the order of peers.
The scalar still returns NULL for zero rows and checks for multiple rows after its window and any
per-binding DISTINCT or slice. This path requires a replayable binding source, exact join key types
and non-failing evaluation. Aggregates that can fail on a group or are sensitive to evaluation
order, such as floating-point sums, variance and floating-point extrema over signed zeros, remain
unsupported in this binding domain.
A lone outer-only mask can share bindings by whether it is true. DISTINCT over an unpartitioned
window aggregate on a scan can aggregate matching rows directly for eligible comparisons.
COUNT(*) needs proof that the scan is nonempty. A nullable-result aggregate can use a scanned
column as its argument, even when the planner has no estimate for the scan.
A general window plan without an eligible join key may buffer the full product of distinct
bindings and inner rows. Correlated EXISTS and membership subqueries use the same binding rules
for supported windows. DISTINCT and per-binding LIMIT and OFFSET apply after the window.
Keyed membership lookups can replay a window when its output set is stable. Examples include
RANK, safe whole-partition aggregates, and a projection of ROW_NUMBER alone, which contributes
the same ordinals in each partition even when peers can exchange positions. Membership marks
over slices or tie-sensitive windows derive their match and NULL results from one evaluation.
This path can compare each distinct probe value in a binding with every selected row in that
binding. The planner can reduce an eligible filtered whole-partition window to an aggregate
when the scan is known nonempty. EXISTS can skip a safe window whose values do not affect the
presence of a witness, or fold an offset past the only possible distinct value of a
whole-partition window. Windows remain barriers to optimizer movement.

Malformed grammar, illegal placement (WHERE, ON, GROUP BY or HAVING), ordinary nested windows, windows inside
ordinary aggregates, and invalid core arguments are syntax/bind errors (exit 1). Valid deferred constructs are
Unsupported (exit 4), with their W/WX owner and source span. W12 row-marker/VALUE_OF and W13 pattern constructs
receive targeted refusals; their detailed grammar is deferred. Optional dialect forms retain WX ownership.
Every Session query and EXPLAIN mode checks for deferred window constructs before optimization.
Unused CTE bodies receive the syntax-based capability checks. There is no switch that enables
deferred execution.

W2 answers the existing non-DISTINCT aggregate family over a whole partition: `COUNT(*)`, `COUNT(expr)`, `SUM`,
`AVG`, `MIN`, `MAX`, `STDDEV_SAMP`/`STDDEV`, `STDDEV_POP`, `VAR_SAMP`/`VARIANCE`, and `VAR_POP`, with their ordinary
argument types, result types, NULL rules and overflow checks. `OVER ()` uses all surviving rows; `OVER (PARTITION
BY expr, ...)` groups NULL keys together and uses the same key equality as GROUP BY (including DOUBLE NaNs and
signed zeros). Each input row receives its partition's result. Empty input produces no rows. Windows over grouped
queries see the groups surviving HAVING, including GROUPING() results. Final DISTINCT, ordering and LIMIT consume
the window results. No window order is implied by this execution slice.

W3 answers `RANK()` with an inline specification and no explicit frame. The result is a non-NULL BIGINT:
each partition starts at 1, peers receive the same rank, and the next rank includes all preceding rows, including
ties. Without window ordering every row has rank 1. Partition and ordering expressions can use CASE, ordinary
aggregates and GROUPING() under the existing expression rules. Ordering uses the same types and comparisons as
final ORDER BY: explicit ASC/DESC and NULLS FIRST/LAST, bytewise VARCHAR order, equal DOUBLE NaNs and equal signed
zeros. Peers remain peers across input and output batch boundaries. Window ordering does not set final row order.

W4 answers the same aggregate family as W2 with an explicit `ROWS UNBOUNDED PRECEDING` or
`ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW` frame. Each result includes the current row and all preceding
rows of its partition, in window order; tied rows advance the aggregate separately. Without ordering, traversal
uses input order. SQL does not specify a tie order, so use a unique ordering key when individual prefix results
must be reproducible. NULLs, types and overflow follow the ordinary aggregates. Integer SUM and AVG accumulate
in Int128, and AVG does not require its intermediate sum to fit SUM's 38-digit result type. Empty input emits no
rows. Computed keys, grouped inputs and windows in successive derived-table or CTE blocks work as for W2/W3.
An omitted frame with ordering still requires W6; other explicit frames and exclusions remain W8.

The Window operator consumes its upstream once, retains the pruned input in batches, shares grouping for calls
with the same partition keys, and finalizes each partition once before gathering its results back to the rows.
Evaluation is serial after upstream parallel pipelines have gathered. Its retained rows, aggregate state and
scratch space use the query memory budget; there is no separate materialized-result size cap. RANK calls with
matching partition/order keys share rank results and a stable row permutation with running ROWS calls. Row identity
breaks traversal ties without splitting peers; results are mapped back to input rows so different specifications
and W2 aggregates remain aligned. Running aggregates carry state across batches, reset at partition boundaries,
and finalize through typed batch loops. All results are validated before the first output batch. Permutations,
comparison metadata and results are charged to the same budget and released on failure, cancellation or Close.

The FROM list is flat ([ADR 0022](adr/0022-joins-and-query-blocks.md)): each item after the first records how it joins
the items before it. A `JOIN` binds tighter than a comma and associates to the left, as in DuckDB, so `a, b JOIN c ON
...` joins `b` and `c` first and is not `a CROSS JOIN b JOIN c ON ...`. `JOIN` alone is an inner join; `CROSS JOIN` and
a comma take no `ON`, and the other joins need one (a syntax error otherwise, as in DuckDB). The `ON` condition is split
at its top-level `AND` chain like `WHERE`.

Nested queries: a derived table (a query in parentheses in FROM) and the query of a common table expression (a CTE of a
`WITH` list) are queries of their own. Each may start with a `WITH` list, which stands nowhere else, and its block
places aggregates by the rules above afresh; it has the grammar's known gaps too (see below). A nested query is one
level below the clauses around it, so it counts against the depth limit together with the expressions inside it: 256
derived tables, each in the FROM list of the next, parse, and so do 255 CTEs around `SELECT a FROM t`, whose select item
is the 256th level. A column alias list follows a derived table's alias (`FROM (...) AS s(x, y)`) or a CTE's name
(`WITH c(x, y) AS (...)`), and the parser takes it at any length. Within one `WITH` list the CTE names differ ASCII
case-insensitively, as in DuckDB: a repeated one (`c` and `"C"`, also `'c'`, but not `E'c'` or `$$c$$`, which are
unsupported first) is a syntax error at the repeated name, before its query is parsed, while a nested `WITH` list may
reuse a name. The binder answers both ([ADR 0022](adr/0022-joins-and-query-blocks.md)): each is a sub-plan with its
own scope, and one binding of the block that reads it. DuckDB 2.0 permits a trailing comma before
the SELECT after a WITH list. `RECURSIVE` immediately after WITH is always the recursion keyword;
a CTE named `recursive` in that position must be quoted.

Compounds: `UNION`, `INTERSECT` and `EXCEPT`, each with `ALL` or `DISTINCT` (the default), join two or more primaries
into one query, which stands wherever a query does: as the whole statement, a derived table's query, a CTE's query or
the query of a subquery ([ADR 0036](adr/0036-union-all.md), [ADR 0039](adr/0039-set-operations.md)). A primary is a
block or a query in parentheses, which may have a `WITH` list, a compound and an `ORDER BY`, `LIMIT` and `OFFSET` of its
own; a block in parentheses is the block, and a query that is one parenthesized query is that query (`((q))` is `q`). A
`WITH` list before the first primary belongs to the compound, and so do an `ORDER BY`, `LIMIT` and `OFFSET` after the
last one: they apply to all of its rows, never to the last primary alone. The parser keeps the branches in one flat
list, each with the operator written before it; `INTERSECT` binds tighter than `UNION` and `EXCEPT`, which associate to
the left, as in DuckDB (ADR 0039's tree). Each branch is one level below the compound for the depth limit: a later
branch is parsed a level down, so its depth error is where it passes the limit, and the first one moves down at the
first operator, which is where it is reported when that makes it too deep; each pair of parentheses around a query
counts a level too. The flat list is no flat tree: an operator or quantifier other than the one before it can start a
new run over everything before it, so each such change lifts what was parsed a level (`a UNION b UNION ALL c UNION d`
alternates twice), and a compound that alternates too often passes the depth limit at the operator that does; a run of
`INTERSECT` after a `UNION` or `EXCEPT` is that run's right operand, so its branches after the first are parsed a
further level down. A compound of any number of branches of one operator parses. Unsupported (exit code 4): `UNION [ALL
| DISTINCT] BY NAME` (at `BY`); a primary that is not a `SELECT` block or a parenthesized query, at its first token: a
`VALUES` list, a FROM-first query or `TABLE t`; a set operation after a parenthesized subquery that is the first value
of an `IN` list or of a parenthesized expression, or such a subquery before an `ORDER BY`, `LIMIT` or `OFFSET` (`x IN
((SELECT ...) UNION ALL SELECT ...)`, `x = ((SELECT ...) LIMIT 1)`, at its `(`); an `ORDER BY`, `LIMIT` or `OFFSET`
after a parenthesized query that has another of them of its own (`(q LIMIT 5) ORDER BY 1`), which DuckDB answers; and,
as in any block, `DISTINCT ON` and a `SELECT` without `FROM`. After a later value of an `IN` list or inside a larger
operand (`(SELECT ...) + 1 UNION ALL ...`), a set operation stays a syntax error, as in DuckDB. Syntax errors (exit code
1), as in DuckDB: an operator after an `ORDER BY`, `LIMIT` or `OFFSET` outside parentheses; an operator that no primary
follows (at the end, or before `)`, a second `ALL` or `DISTINCT`, or `WITH`: a query with its own `WITH` list goes in
parentheses); `BY NAME` after `INTERSECT` or `EXCEPT`; a parenthesized query with its own `WITH` list after a `WITH`
list; and an `ORDER BY`, `LIMIT` or `OFFSET` after a parenthesized query that has the same clause. The binder answers a
compound of `UNION`, `INTERSECT` and `EXCEPT`, `ALL` or not, in any nesting and with parenthesized branches, as the
whole statement, a derived table's query and a CTE's query ([Binding](#binding)). A compound's own `ORDER BY`, `LIMIT`
and `OFFSET` are normally unsupported (exit code 4) at the first of them, after any unsupported construct in its
branches. SQ14 allows a correlated compound subquery to have a literal `LIMIT` or `OFFSET` and an accompanying
`ORDER BY` that names an output column by name or position. The slice applies to the result of the entire compound
for that binding. A parenthesized SELECT branch can also have its own slice.
A compound as the query of a scalar or `EXISTS` subquery is answered where no arm reads an enclosing
block (X6, [ADR 0041](adr/0041-subqueries-and-decorrelation.md)'s SQ4a). An uncorrelated membership subquery can
also read a compound (SQ7b). Correlated `UNION`, `EXCEPT`, and `INTERSECT` work in scalar, existence, and
membership subqueries (SQ15), in both ALL and DISTINCT forms and in mixed expressions. Every arm evaluates for the
enclosing binding. DISTINCT operations compare rows within that binding, and ALL operations use each arm's
multiplicity within that binding. A scalar checks cardinality after the whole expression. A static aggregate arm
produces one row on an empty binding unless its HAVING rejects that row (see D40). An empty set and NULL items
follow the usual membership rules.
The binding keys must support hash equality, and both the binding source and the arms must be safe to evaluate
before the join back. A correlated arm can filter, project and aggregate. Membership marks also require a set that
can be replayed safely. An independently limited arm can therefore cause a membership mark to exit 4. Per-binding
limits, correlated joins and grouping sets inside an arm still exit 4. An independent set expression on one side
of `UNION ALL` is supported.
A compound in the FROM list of a subquery's query is answered. A compound in a CTE that nothing references
is never checked or bound, tail included, as no such CTE is.

Lexical rules: an `identifier` is a letter or `_` followed by letters, digits or `_`, or any text in double quotes
(`""` escapes a quote); a `string_literal` is text in single quotes (`''` escapes a quote); an `integer` is a
sequence of digits; a `decimal` is a number with a decimal point, an exponent or both (`1.5`, `.5`, `5.`, `1e3`).
Keywords are not reserved by the lexer. A `-` before a number is part of the literal, through parentheses and other
minuses, as DuckDB's parser folds it: `-1` and `-(1)` are the literal -1, `- -1` and `-(-(1))` the literal 1 and
`-(1.5)` the DECIMAL -1.5, each named and typed as the literal. A cast binds tighter, so a `-` before a number that `::`
follows negates the cast: `-1::INTEGER` and `-(1)::INTEGER` are `-(CAST(1 AS INTEGER))`, as in DuckDB. A `-` over
anything else (`-(1 + 2)`, `-a`) is an operator. The `identifier` of a `type` and the field
of `EXTRACT` are unquoted and case-insensitive (`date` is `DATE`); a type's parameters are integers (`DECIMAL(15, 2)`).
`CAST(x AS T)` and `x::T` are the same expression.

- Reserved words: these 60 words are no unquoted column, table or alias names (an error, with the exceptions below);
  quoted they are names like any other (`"from"`): `ALL`, `AND`, `ANY`, `ARRAY`, `AS`, `ASC`, `BETWEEN`, `BY`,
  `CASE`, `CAST`, `COLLATE`, `CROSS`, `DESC`, `DISTINCT`, `ELSE`, `END`, `EXCEPT`, `EXISTS`, `FALSE`, `FETCH`, `FOR`,
  `FROM`, `FULL`, `GROUP`, `HAVING`, `ILIKE`, `IN`, `INNER`, `INTERSECT`, `INTERVAL`, `INTO`, `IS`, `JOIN`, `LATERAL`,
  `LEFT`, `LIKE`, `LIMIT`, `NATURAL`, `NOT`, `NULL`, `OFFSET`, `ON`, `OR`, `ORDER`, `OUTER`, `OVER`, `QUALIFY`,
  `RIGHT`, `SELECT`, `SIMILAR`, `SOME`, `TABLE`, `THEN`, `TRUE`, `UNION`, `USING`, `WHEN`, `WHERE`, `WINDOW` and
  `WITH`. A select alias that is a reserved word is unsupported (DuckDB accepts any word after `AS` there).
- Qualified names: a `column_ref` has at most one qualifier (`t.x`), and comments and spaces around the dot are
  allowed. Either part may be quoted (`"T"."x y"`), and a reserved word on either side must be: `t.from` and the
  qualifiers `between`, `exists`, `interval` and `over`, which DuckDB accepts, are unsupported, and any other reserved
  word before the dot is an error, as in DuckDB, unless the parser takes the word there for the start of a construct
  that it does not support and reports that (exit code 4, where DuckDB gives a syntax error): `ALL`, `ANY`, `ARRAY`,
  `FALSE`, `NULL`, `SOME` and `TRUE` (`null.a`: NULL literals are not supported).
  `t.*` is a select item of its own (below), with its qualifier written as a column's; inside an expression
  (`1 + t.*`, `(t.*)`, `COUNT(t.*)`) it is unsupported, and so are `a.b.c`, `t.f()` and a qualified name before a
  string (`main.integer '5'`, which DuckDB reads as a typed literal of a qualified type).
- Typed literals: as in DuckDB, a string after a type name makes a typed literal, whether the string is plain, an escape
  or a dollar-quoted one, and the name plain, quoted or qualified (`integer '5'`, `integer E'5'`, `DATE $$2020-01-01$$`,
  `"integer" '5'`, `main.integer '5'`). Only `DATE` and `TIMESTAMP` before a plain string are in the grammar: every
  other typed literal is unsupported, in every clause, `LIMIT` and `OFFSET` included, and so is an escape or a
  dollar-quoted string on its own (`E'\n'`, `$$x$$`). Every unreserved word before a string is taken for a type name,
  also one that DuckDB does not take for one (`coalesce '5'`: exit code 4, where DuckDB gives a syntax error). `E` and a
  string with a space between them are no escape string (`integer E '5'` is a syntax error, as in DuckDB). After the dot
  of a two-part column name and in `LIMIT` and `OFFSET`, `B'1'`, `E'x'` and `X'1F'` are one string constant each, as
  DuckDB lexes them, and no name before a string: `t.E'x'` and `LIMIT main.E'5'` are syntax errors, as in DuckDB.
  Elsewhere an earlier rule can report such a form as unsupported (exit code 4, where DuckDB gives a syntax error), for
  example in a call's arguments (`abs(t.E'x')`), after a name of more than two parts (`a.b.E'x'`), in a cast
  (`a::main.E'x'`) and in FROM (`main.E'x'`).
- Table aliases: after `AS` a name, a quoted identifier or a non-empty string literal (`AS 'a'`, as DuckDB); without
  `AS` a name or a quoted identifier. As in DuckDB, `BETWEEN`, `EXISTS`, `INTERVAL` and `OVER` are table aliases with
  or without `AS`, although they are reserved elsewhere, and these 49 words, which antb1 does not reserve, never are:
  `ANALYSE`, `ANALYZE`, `ANTI`, `ASOF`, `ASYMMETRIC`, `AT`, `AUTHORIZATION`, `BINARY`, `BOTH`, `CHECK`, `COLLATION`,
  `COLUMN`, `CONCURRENTLY`, `CONSTRAINT`, `CREATE`, `DEFAULT`, `DEFERRABLE`, `DESCRIBE`, `DO`, `FOREIGN`, `FREEZE`,
  `GLOB`, `INITIALLY`, `ISNULL`, `LAMBDA`, `LEADING`, `NOTNULL`, `ONLY`, `OVERLAPS`, `PIVOT`, `PIVOT_LONGER`,
  `PIVOT_WIDER`, `PLACING`, `POSITIONAL`, `PRIMARY`, `REFERENCES`, `RETURNING`, `SEMI`, `SHOW`, `SUMMARIZE`,
  `SYMMETRIC`, `TABLESAMPLE`, `TO`, `TRAILING`, `UNIQUE`, `UNPACK`, `UNPIVOT`, `VARIADIC` and `VERBOSE`. After a FROM
  item (a table, a path, a derived table, an alias or a column alias list) such a word is unsupported where DuckDB
  gives it a meaning: `SEMI`, `ANTI` or `POSITIONAL` before `JOIN`, `ASOF` before a join, `AT (` (time travel, after a
  table or a path only), `PIVOT (`, `UNPIVOT` before `(`, `INCLUDE` or `EXCLUDE`, and `TABLESAMPLE` before a number,
  `(` or a name and `(`; after an `ON` condition the joins, `PIVOT` and `UNPIVOT`, and the operators `GLOB`,
  `AT TIME ZONE`, `ISNULL` and `NOTNULL`. Anywhere else after a FROM item it is a syntax error, as in DuckDB
  (`FROM t semi`: a table alias cannot be the keyword SEMI). Read as an alias, `SEMI` and `ANTI` would turn DuckDB's
  semi and anti joins into inner joins. Quoted (`FROM t "semi"`) every word is an alias, and elsewhere the 49 words are
  names (divergence D21).
- CTE names and column aliases follow the rules of a table alias without `AS`: a name, a quoted identifier, `BETWEEN`,
  `EXISTS`, `INTERVAL` or `OVER`, never one of the 49 words (a syntax error, as in DuckDB). DuckDB also takes a string
  literal there, which is unsupported. `RECURSIVE` right after `WITH` is unsupported (`WITH RECURSIVE`), unless `AS`,
  `(` or `USING` follows it: then it names the first CTE, as in DuckDB. A CTE named `BETWEEN`, `EXISTS`, `INTERVAL` or
  `OVER` is read quoted only (`FROM "over"`): unquoted, these words are no table names (divergence D21), so
  `WITH over AS (...) SELECT a FROM over` is a syntax error, which DuckDB answers.
- The canonical form (`sql::ToSql`, [ADR 0008](adr/0008-parser-and-unparser.md)) writes every alias quoted after `AS`
  (`FROM t AS "a"`), `JOIN` as `INNER JOIN`, `LEFT OUTER JOIN` as `LEFT JOIN`, `FULL OUTER JOIN` as `FULL JOIN`, a
  qualifier as written, a nested query in parentheses, CTE names and column aliases quoted (`WITH "c"("x") AS (...)`,
  `FROM (...) AS "s"("x")`), a star where it stands among the select items (`*`, or `t.*` with its qualifier as
  written), and a compound's blocks joined by `UNION ALL` in upper case.

**What the binder answers today.** Of the grammar above, antb1 answers:

- FROM: tables and paths, with an alias or without, joined by commas, `CROSS JOIN`, `[INNER] JOIN ... ON` or `LEFT
  [OUTER] JOIN ... ON`, with qualified column names (`t.x`) anywhere in the query, and derived tables and `WITH` lists,
  each a sub-plan of its own. The binder treats a `LEFT JOIN` as one unit. Its `ON` reads its own two inputs
  only, an `ON` conjunct over the right input alone filters that input, and every other one is a residual of the join —
  including one that reads only the preserved side, since a left row that fails it is padded and not dropped. A `WHERE`
  conjunct over the null-supplying side binds above the join, as does an expression over it that keys a later join
  or a `WHERE` equality. For example, `COALESCE(z.x, 1)` keys a padded row on 1, as in DuckDB. The optimizer can
  replace a left equijoin with an inner join when a filter directly above it rejects padding and the rewrite
  preserves value errors. It then pushes right-only conjuncts into the right input. An equality is a key only when each
  of its sides reads one relation of one input, since a side that is an expression is computed on that relation's own
  branch; a side over two of them is a residual, as in an inner `ON`; `IS NOT DISTINCT FROM` is a key on the same
  terms, a NULL-equal one, on which a NULL matches a NULL ([ADR 0037](adr/0037-tpcds-roadmap.md)'s OJ5b). A
  `LEFT JOIN` with no equality key between its two inputs is a nested loop (ADR 0040's OJ4c): every `ON` conjunct over
  both inputs a residual, and rule 11 as with a key. A `FULL JOIN` (ADR 0037's OJ3) is such a unit too, which pads both
  inputs: an `ON` conjunct over either input alone is a residual, since
  a row of either that fails it is padded and not dropped; a `WHERE` conjunct over either input stays above the join;
  the `ON` of an inner join before it in FROM order still binds inside its left input, which that join is part of, while
  a `WHERE` equality there is no key of that input (`FROM a CROSS JOIN b FULL JOIN c ON ... WHERE a.k = b.k` crosses `a`
  and `b` below the `FULL JOIN`, the equality a filter above it), and a conjunct of that inner `ON` that would bind
  above every join of the block (a correlated subquery conjunct, a column of an enclosing block, a comma sibling
  before the join group) is exit code 4, since it would drop the rows the `FULL JOIN` pads on the left, while an
  uncorrelated subquery's conjunct there filters that input in a slot of its own, below the `FULL JOIN` (ADR 0041's
  SQ1); and the same `ON` rules hold as for a `LEFT JOIN`, without a key too. More than 256 relations, counting a
  derived table, a CTE reference and a subquery in an expression as one plus the relations of their body, is exit code
  4 too, before the per-item checks;
- `UNION ALL` of two or more blocks as the whole statement, a derived table's query and a CTE's query, each block
  answered as any block is, with the first block's names and DuckDB's types where every block widens exactly to them
  ([Binding](#binding)); a branch in parentheses, a block with its own `ORDER BY`, `LIMIT` and `OFFSET` or a query
  with its own `WITH` list (ADR 0039's X4a);
- `UNION` [`DISTINCT`] wherever `UNION ALL` stands, alone or next to it in any nesting: each distinct row of its
  operands, with types folded along DuckDB's tree (ADR 0039's X4b, [Binding](#binding));
- `INTERSECT` [`DISTINCT`] and `INTERSECT ALL`, binding tighter than `UNION`, in the same places (ADR 0039's X4c);
- `EXCEPT` [`DISTINCT`] and `EXCEPT ALL`, at `UNION`'s level and associating to the left (ADR 0039's X4d);
- date casts: `CAST('YYYY-MM-DD' AS DATE)` and `'YYYY-MM-DD'::DATE` are the literal `DATE 'YYYY-MM-DD'`
  wherever it may stand, as in DuckDB (which names all three `CAST('YYYY-MM-DD' AS "DATE")`);
- other casts ([ADR 0037](adr/0037-tpcds-roadmap.md)'s CT1), `CAST(x AS T)` and `x::T` to SMALLINT (`INT2`,
  `SHORT`), INTEGER (`INT`, `INT4`, `SIGNED`), BIGINT (`INT8`, `LONG`), HUGEINT (`INT128`), USMALLINT (`UINT16`),
  `DECIMAL(p,s)` or `NUMERIC(p,s)` (`DECIMAL(p)` is scale 0, a bare `DECIMAL` DECIMAL(18,3); a width outside 1 to 38
  or a scale above it is DuckDB's bind error), DOUBLE (`FLOAT8`), VARCHAR (`TEXT`, `STRING`), DATE, TIMESTAMP
  (`DATETIME`) and BOOLEAN (`BOOL`), where the cast changes no value: a value of type T is itself (a FLOAT column as
  DOUBLE is the DOUBLE antb1 reads); an exact widening (an integer type into a wider one or into a DECIMAL with
  enough integer digits, a DECIMAL into one with at least its integer digits and its scale) converts; and a constant
  that T holds exactly folds into a constant of T: an integer constant in T's range, in a DECIMAL's digits or, up to
  2^53, in a DOUBLE; a decimal literal in a DECIMAL's digits, or in an integer type when it has no fraction; a
  string literal as VARCHAR or TIMESTAMP. An integer or a DECIMAL cast to any DECIMAL (CT2) is checked as DuckDB
  checks it: rescaled, rounded half away from zero where the scale shrinks (`CAST(-1.25 AS DECIMAL(5,1))` is -1.3),
  and failing the query with DuckDB's conversion error on a value the DECIMAL cannot hold (`Could not cast value
  12345 to DECIMAL(3,1) when casting from source column b`, an execution error). An integer, a DECIMAL or a DOUBLE
  cast to any integer type (CT3) is checked the same way: a DECIMAL rounded half away from zero (`CAST(2.5 AS
  INTEGER)` is 3), a DOUBLE half to even (2.5 is 2; not to HUGEINT, whose 38 digits hold less than DuckDB's), and a
  value the type cannot hold, a DOUBLE NaN or infinity or one that rounds past the maximum (divergence D28)
  included, failing with DuckDB's error, which names the integer types by their physical names (`Type INT64 with
  value 70000 can't be cast because the value is out of range for the destination type INT16`, `Failed to cast
  decimal value 40001 to type INT16`). Every other cast is unsupported (exit code 4: `CAST of DOUBLE values to
  DECIMAL(12,2) is not supported`), a conversion between kinds that DuckDB answers or fails at run time (VARCHAR to a
  number, a number to DATE), as is a constant DuckDB fails to convert and a cast to a type antb1 has none for
  (`FLOAT`, `INTERVAL`, `VARCHAR(10)`). The
  name is DuckDB's, the type as DuckDB names it whatever alias was written: `CAST(s AS INTEGER)`, `CAST(f AS
  "DOUBLE")`, `CAST(n AS DECIMAL(12, 2))`;
- value expressions: columns, literals, aggregates, arithmetic (`+ - * / // %`, unary `-`), the functions
  `strlen(varchar)`, `regexp_replace(varchar, 'pattern', 'replacement')`,
  `substring(varchar, start[, length])`, `toDateTime(integer)`,
  `EXTRACT(field FROM timestamp)` and `date_trunc('unit', timestamp)`, `CASE` (both forms, with conditions
  as below) and `COALESCE(value, ...)` of them, in the select list, aggregate arguments (not constant ones),
  `GROUP BY` and `ORDER BY` (literals
  there are positions or constants, see [Binding](#binding));
- conditions (`WHERE`, `HAVING` and `CASE WHEN`): `operand <op> literal` in either order, `operand <op> operand`,
  `operand [NOT] LIKE 'pattern'`, `operand [NOT] IN (literal, ...)`, `operand [NOT] BETWEEN low AND high`
  (`low <= operand AND operand <= high`, each bound a literal or an operand) and `operand IS [NOT] NULL`, where an
  operand is a value
  expression that reads a column (in `HAVING`, and in a `CASE` of an aggregate query, also one over aggregates),
  combined with `AND`, `OR` and `NOT`. Instead of a literal, a comparison, a bound or an `IN` list's value may be
  a constant integer expression: integer literals under unary `-`, `+`, `-` and `*` (`a > 2 * 1000`), folded to its
  value in DuckDB's
  types (each literal `INTEGER` when its magnitude fits, else `BIGINT` or `HUGEINT` by its value, so `-2147483648`
  is a `BIGINT`; each operation in the wider type of its operands); one that overflows `INTEGER` or `BIGINT` is a
  bind error (exit code 1, divergence D17), and a `HUGEINT` value of more than 38 digits is unsupported. A quotient
  of two numbers ([ADR 0037](adr/0037-tpcds-roadmap.md)'s CT4) -- integer or decimal literals, negated or not, or
  constant integer expressions -- is the DOUBLE DuckDB computes for it, each side converted to a double as DuckDB
  converts it (an integer by the type DuckDB gives it, a HUGEINT by its own formula) and then divided (`x BETWEEN
  2.0 / 3.0 AND 3.0 / 2.0` compares with 0.6666666666666666 and 1.5); a
  zero divisor stays unsupported (DuckDB divides it into an infinity). Other constant expressions (`//`, `%`, a
  quotient inside other arithmetic, decimals under `+`, `-` and `*`) are unsupported. DuckDB compares the three
  values of a `BETWEEN` in
  one common type and antb1 each comparison in its own, so when a bound is `DOUBLE` (a `DOUBLE` column, a literal
  with an exponent or of more than 38 digits) and the operand is not, a `BETWEEN` that also has a `BIGINT` or
  `HUGEINT` value (a column, a literal or a folded constant of that type), a `FLOAT` column, a decimal literal and
  an integer value, or a DECIMAL value that antb1 would compare exactly (a DECIMAL operand with a bound that is not
  `DOUBLE`, or a DECIMAL column or expression as a bound: `price BETWEEN 1e0 AND 5`) is unsupported; one that mixes
  a `VARCHAR` value with a `DATE` or `TIMESTAMP` value is a bind error, as in DuckDB. Every unary minus over an
  integer literal is part of it (the lexical rules above), so `-(-9223372036854775808)` is a `HUGEINT`, not an
  overflow, and `-(-(-9223372036854775808))` a `BIGINT`. A plain `BETWEEN` in the `AND` chain of
  `WHERE` or `HAVING` is its two comparisons, each folded and, over a table column, pushed into the scan like any
  comparison; `NOT BETWEEN`, `NOT (a BETWEEN ...)` and `BETWEEN` under `OR` or in `CASE` are compound conditions.
  DuckDB's names apply: `(a BETWEEN 1 AND 2)`, and both negations `(NOT (a BETWEEN 1 AND 2))`;
- uncorrelated subqueries: an `IN` as a top-level `AND` conjunct of `WHERE`, of an inner join's `ON` (which counts as a
  `WHERE` conjunct, and inside a `FULL JOIN`'s left input filters that input) or of `HAVING`, and a scalar subquery's
  and an `EXISTS`'s value inside a condition (above). `IN` in its three spellings `x
  IN (query)`, `x NOT IN (query)` and `NOT (x IN (query))`: `x` is an operand as above, the query is a block of its own
  with one column, and the two share a join key type (an exact widening from each, so never a `DOUBLE`). `IN` is a semi
  join, which keeps a row once when it has a match, so it is exact with NULLs too; `NOT IN` is a null-aware anti join,
  which keeps every row of an empty set, a NULL `x` included, and otherwise only a row whose `x` is not NULL, has no
  match, and faces a set with no NULL in it. A scalar subquery, in a comparison `x <op> (query)` in either order or
  anywhere else in a condition, may have any shape: it becomes a keyless one-row join that appends the query's value,
  which the condition then reads as an operand, following every rule an operand follows — the `DECIMAL` and `DATE`
  pairs a comparison admits, its folding of a literal side and the constants it moves, and its refusal of a `FLOAT`
  column (divergence D11), which the column carries across the block boundary. A query that is an aggregate over
  every row, under projections and computed columns alone (a CTE's too), returns exactly one row and is its own
  value. Any other query is wrapped in a single value (`Aggregate
  SINGLE_VALUE` in `EXPLAIN`; [ADR 0041](adr/0041-subqueries-and-decorrelation.md)'s decision 4). It is NULL over no row
  and the row's value over one, a NULL value counting as a row. Over two or more the query fails with DuckDB's error,
  `More than one row returned by a subquery used as an expression - scalar subqueries can only return a single row`
  (exit code 1), once every row of the subquery is counted. Over no row `SUM`, `AVG`, `MIN` and `MAX` are NULL, which
  the comparison rejects, and `COUNT` is 0, which it compares as usual; both as in DuckDB. A plain `BETWEEN` that
  holds such a subquery is its two comparisons, each a conjunct of its own: one that holds a value filters in the
  block's slot (below), and the other is an ordinary conjunct (pushed into the scan in `WHERE`). All three values are
  typed by the rules of a `BETWEEN` above, a subquery as its column, and both comparisons compare in that type; a `NOT
  BETWEEN` and a `BETWEEN` under `OR` or in a `CASE` are conditions with values like any other. An `IN` list may hold
  values among its literals, each reading no column (`x IN (1, (query))`): it is the `OR` of its equalities, `NOT IN`
  that `OR`'s `NOT`, which are `IN` exactly in three-valued logic; DuckDB compares all of the list's values in one
  type, so a list whose type would be `DOUBLE` next to a `BIGINT`, `HUGEINT`, `FLOAT` or `DECIMAL` value is exit code
  4, as a `BETWEEN` of those is. A value may be `LIKE`'s operand, not its pattern. `EXISTS` and `NOT
  EXISTS` over any block are `COUNT(*)` over `LIMIT 1` of the block under a one-row join, compared with 1 or with 0
  above it, as DuckDB plans them. The block's select list is dropped, so a select item that is no aggregate and that
  nothing else reads is never computed, under a `LIMIT` too, nor is a subquery's value in it planted (ADR 0041's
  SQ2a): it is bound for its errors of binding and refusals only, so one that would fail answers, as in DuckDB, while
  one in an item the block's `ORDER BY` reads, as it binds its names, by position, by alias or inside an expression
  (where a column of the block comes first), is planted and computed;
  its aggregates are computed, grouped or not (divergence D32), and a `DISTINCT`'s list, being its rows, stays. Its
  `ORDER BY` keys are computed, as DuckDB computes them, but in a block that aggregates without `GROUP BY`, whose one
  row antb1 never sorts (D32). A star in it is checked
  by name and against the block's `GROUP BY` and aggregates, a bind error as in DuckDB, and expanded only under a
  `DISTINCT`, whose rows its columns are; a `GROUP BY` or `ORDER BY` position that falls in it exits 4. A compound of
  `UNION`, `INTERSECT` and `EXCEPT` is answered as the query of either form where no arm reads an enclosing block;
  each arm expands its stars, so a column of a type antb1 cannot read exits 4 there. Each block has slots for these
  joins ([ADR 0041](adr/0041-subqueries-and-decorrelation.md)'s decision 9): one above its inner joins (inside a
  `FULL JOIN`'s left input, one above that input's joins, below the `FULL JOIN`), and one for `HAVING` above the
  aggregation and the filter of `HAVING`'s other conjuncts, below the select list's computed columns. A value in a
  select item or an `ORDER BY` item of a block that neither groups nor aggregates (ADR 0041's SQ2a) joins in the slot
  above its inner joins too, below the computed items, the sort, `DISTINCT` and the projection; so does one in a
  `GROUP BY` key or an aggregate's argument (SQ2b), while one over the keys and aggregates joins in `HAVING`'s slot,
  after the aggregation, and a `HAVING` conjunct that reads a value item's alias is a filter of that slot. A `GROUP BY`
  key that holds a value is matched through the value its key bound, which nothing binds again. A subquery's value is
  bound once per slot (decision 10): a subquery written alike twice in `WHERE`, the inner `ON`s, the select list and
  `ORDER BY` is one value, one join, planted where it is first bound. A conjunct that holds a value is a filter of the
  slot after the joins of its values: what it computes, then its predicate, never on one relation's branch. So a
  value is computed before any row is read, whatever an `AND`, `OR` or `CASE` around it decides, and its own error
  (two rows, an overflow in its query) fails the query even where no row needs it, as in DuckDB; an expression over
  the value is computed for the rows that reach it (divergence D16). The joins and filters stand in the order they are
  bound -- except that a `WHERE` semi join whose key reads one relation of the block runs on that relation's own branch,
  below those joins, which answers the same and carries fewer rows through them (ADR 0029's D0). Where a subquery's join
  turns out empty, the order of these joins decides which builds run and which errors are reported (divergence D35).
  An `IN` query may have its own `GROUP BY` and `HAVING`. An aggregate in a subquery's select list whose argument
  reads only enclosing columns belongs to the nearest block it reads. The enclosing `WHERE`, inner `ON` and
  `GROUP BY` reject it as a bind error (exit code 1), at the aggregate call. These clause errors also apply to
  an outer aggregate written in the subquery's `HAVING`. An aggregate owned by the immediate enclosing
  select list, `HAVING` or `ORDER BY` runs in that block (SQ13), including when it is the only aggregate of
  the block and makes that block a global aggregation. A subquery can group entirely by bare columns
  of its immediate enclosing block. An aggregate argument that matches the written key, including
  its qualification, can make the aggregate local to the subquery. If no inner equality supplies the keys,
  the planner attaches distinct outer bindings to the inner input and joins the groups back using
  NULL-equal keys. Empty inner input produces no group, so a scalar over it returns NULL.
  Existing correlated plan and input safety requirements still apply.
  An aggregate in a subquery's `WHERE` or `ON` is a parse error (exit code 1) unless a
  subquery around it stands in `HAVING`, the select list or `ORDER BY`; there it belongs to the nearest block whose
  columns its argument reads (ADR 0041's decision 23). One of an enclosing block whose subquery stands in that block's
  `HAVING`, select list or `ORDER BY` is an outer aggregate. SQ13 evaluates it in the immediate enclosing block.
  A child subquery that reads only an aggregate owned two blocks out can supply a scalar value in
  the middle block's aggregate argument, WHERE or HAVING, or an EXISTS or NOT EXISTS test in its WHERE. Its
  independent inputs must be safe to evaluate once per binding. A middle HAVING over an independent
  static aggregate applies after that aggregate, including its row over empty input.
  When existence enables an entire independent input to COUNT(*), the count is computed once.
  Other aggregates owned by a more distant block still exit 4. One whose subquery stands in the owner's
  `GROUP BY` or an aggregate's argument is DuckDB's bind error, `GROUP
  BY clause cannot contain aggregates!` or `aggregate function calls cannot be nested` (where no subquery of the select
  list, `HAVING` or `ORDER BY` encloses it, it keeps the parse error, exit code 1 as well); any other -- of the
  subquery's own columns, of no column, a mix, or owned through a `WHERE` or `ON` -- is a bind error, `WHERE clause
  cannot contain aggregates!` (DuckDB's text depends on where the subquery stands), a constant argument (`SUM(1)`)
  included. Inside a derived table or a CTE body within a `HAVING`, select-list or `ORDER BY` subquery it is exit code
  4, where DuckDB answers an enclosing block's aggregate and fails the table's own. A column count other than one is a
  bind error. A **correlated** subquery -- one that reads a column of the block enclosing it -- is answered as a
  top-level conjunct of `WHERE` or of an inner `ON`, and a scalar aggregate in any expression of one too, and in a
  select item, `ORDER BY`, a `GROUP BY` key or an aggregate's argument (below): the binder plans it as a dependent join,
  which the optimizer's unnesting pass turns into ordinary joins
  ([ADR 0023](adr/0023-unnesting.md)).
  Over a block of `FROM` and `WHERE`, `EXISTS` and `NOT EXISTS` become a semi or anti join. An equality can supply
  the join key, as can `IS NOT DISTINCT FROM` (a NULL-equal key, so an outer NULL matches inner NULLs, OJ5b).
  SQ8b also answers correlated blocks with `GROUP BY`, `HAVING`, `DISTINCT`,
  `LIMIT`, `OFFSET` and ungrouped aggregates. Grouping preserves the correlation keys; an ungrouped aggregate
  has one row even over empty input, which its `HAVING` may reject. A positive `LIMIT` does not change existence,
  `LIMIT 0` gives FALSE, and `OFFSET n` tests whether more than n rows survive per binding (after grouping,
  `HAVING` and `DISTINCT`). SQ8b requires an inner equivalent of every outer column the block reads
  for grouping and nonzero offsets. SQ16 also supports correlated `EXISTS` and `NOT EXISTS` over grouping sets that mix
  `()` with nonempty sets. The planner uses distinct bindings when needed. For a binding with no matching
  rows, only each written `()` produces a row, with the usual aggregate defaults and every `GROUPING()`
  bit set. `HAVING` and `OFFSET` apply to the resulting rows. This rewrite requires safely repeatable inputs
  and expressions, with grouping-set keys bound inside the subquery. Under `OR`, `NOT` or `CASE`, and in the
  select items, `ORDER BY`, `GROUP BY` keys and
  aggregate arguments where a correlated value stands, a correlated `EXISTS` over such a block is a two-valued
  mark join (ADR 0041's SQ8a). The mark is TRUE where the block has a row that passes its keys, if any, and its other
  conjuncts, and FALSE otherwise. `NOT EXISTS` negates the mark, so `EXISTS (q) OR NOT EXISTS (q)` keeps every row.
  A conjunct that reads the outer block is a residual of the mark, so it marks the outer row FALSE and never drops
  it. The mark joins in the slot
  of the clause that binds it, as a value does (one text written twice in a slot is one mark, a select item's waits in
  the slot's tail), while a top-level `EXISTS` conjunct written like a mark plants its own semi or anti join; a
  `NOT NOT EXISTS` is a mark under two `NOT`s.
  A scalar aggregate under a comparison becomes a `GROUP BY` of the inner equivalent joined
  back to the outer side (an outer column correlated only through `IS NOT DISTINCT FROM` has that inner column as its
  equivalent, and the join keys on it NULL-equal, so an outer NULL reads the NULL group). Every aggregate call is
  answered, `COUNT` in each spelling and the variance family included, with any select item over the calls, a
  `HAVING`, and an uncorrelated value or `EXISTS` in the item or the `HAVING` (ADR 0041's SQ6). An outer row with no
  group gets the subquery's value over no rows: NULL for `SUM`, `AVG`, `MIN`, `MAX` and the variance family, 0 for a
  `COUNT`, the item over those (a constant keeps its constant, `COALESCE(SUM(x), 0)` is 0), and NULL where the
  `HAVING` rejects that row. So the join back is an inner join only where the comparison rejects that value, which
  the optimizer proves from the plan above it (`(q) > 0` over a `COUNT`, any comparison over a `SUM`), and a `LEFT
  JOIN` otherwise, the item computed above it and a count read through `COALESCE(count, 0)`: the `COUNT` bug of
  divergences D23 and D24 answered. A `HAVING` is a `CASE` over the value, never a filter, and an uncorrelated value
  in the block's item moves above the join with it, so a binding without rows reads `0 + value`. An equality of outer
  columns stays in the subquery when an `IS NOT DISTINCT FROM` correlates one of them (for NULLs it is NULL, not
  true), and a correlated `SUM(x + c)` keeps its form, as in DuckDB (no `COUNT`, below).
  For a scalar aggregate keyed by `=` or `IS NOT DISTINCT FROM`, plain integer and DECIMAL columns
  can have different types when one hash-key type represents both exactly (ADR 0041, SQ10).
  Each side widens to that type before grouping and joining. This also works for a NULL-equal key.
  A separate expression that reads the enclosing column at its original width still needs a
  representative of that type.
  An equality key can also be an expression on either or both sides when each operand reads only
  its own input and the planner can prove it safe to evaluate before matching. Examples include
  integer addition and multiplication within proven bounds, exact casts, `strlen`, `lower` and `upper`.
  The two keys must have an exact common hash type. Duplicate computed values share a group.
  Ordinary equality skips NULL keys and `IS NOT DISTINCT FROM` matches them. An inner derived projection with a
  checked expression can run after a semi join on the actual outer bindings when its input already carries
  every correlation key (see D39 for unprobed bindings). If precomputing a key or grouping unbound rows
  could still introduce an evaluation error, the rewrite declines (exit 4 when no existing rule applies).
  A scalar aggregate can lift a separate `WHERE` conjunct that tests only the enclosing row
  when inner equality keys represent every remaining enclosing reference. A chain of ordinary
  `=` predicates can connect two enclosing columns to the same inner key. A residual that
  also needs the distinct-binding domain described below falls outside this rule.
  A false or NULL test gives that row the aggregate over empty input, including zero for `COUNT`.
  Rows with the same key can therefore receive different values. A consumer that rejects the empty
  value (such as `COUNT(*) > 0`) can filter the enclosing rows first. Otherwise the empty aggregate
  values are selected before evaluating the scalar select list and `HAVING`. The lifted test must
  be safe to evaluate on the enclosing input. Checked aggregate arguments require an exact set of
  enabled keys; when the planner cannot safely obtain it, the rewrite declines.
  A scalar aggregate can also correlate through inequalities and through AND, OR or NOT over comparisons
  between plain inner and enclosing columns of the same hashable type. SQ9 groups the distinct tuples of
  enclosing values. A top-level equality conjunct (`=` or `IS NOT DISTINCT FROM`) supplies a hash key.
  Without one, a nested loop tests the condition on each inner row for each distinct tuple. As with an
  explicit inequality join, the estimated pair count has no cutoff and the execution memory budget applies.
  Each aggregate joins back to every occurrence of its tuple, including NULLs. A locally owned
  scalar aggregate can also read enclosing columns in its argument. If equality cannot supply one of
  those columns, the domain carries it to the argument after the per-binding predicate. An argument
  can supply the entire correlation. The inputs to this domain must be safe to evaluate before
  matching pairs. Empty input still gives zero for COUNT and NULL for SUM.
  When a binding depends on a pending outer filter or appended value, the planner can finish that
  input before cloning the domain. The resulting binding source must be safe to repeat. A source
  with a LIMIT, a window, or a filter that itself requires another probe replay is unsupported.
  A correlated scalar select can return an ordinary row or a group (SQ4b). For each outer row, zero
  qualifying rows give NULL, one gives its selected value, and two raise the scalar-subquery row
  error (exit 1), even if both values are equal or NULL. HAVING filters groups before this check.
  Grouping by exactly the correlation keys needs only a LEFT join. For an ordinary scalar with a
  simple selected column or constant and no equality key, a nested loop checks matches once per
  distinct binding when every outer row will be consumed. When a LIMIT or filter can skip a binding,
  the join checks it on demand. See divergence D39 for which bindings reach the cardinality check
  and selected expression.
  Correlated scalar, existence, and membership subqueries support literal `LIMIT` and `OFFSET` per binding
  (SQ14). The slice sees the rows after the subquery's grouping, HAVING, DISTINCT, or set operation. The
  planner numbers the rows in each binding, respects the requested NULL placement, and checks scalar
  cardinality on the selected rows. A scalar with no selected row returns NULL. Without `ORDER BY`, or
  where the order has ties, any eligible row may occupy a given position. Add a tie-breaker to choose a
  particular row.
  A bounded subquery's `ORDER BY` can read an enclosing binding even when no inner column supplies the
  same value. If the rewrite needs to build the binding domain, it requires an exact, replayable outer
  input and deterministic inner expressions that are safe to evaluate before restricting rows. The
  existing unsupported key types and order-sensitive aggregate restrictions still apply. The planner
  can use a count for `EXISTS` with an offset, since only the number of rows matters.
  Correlated scalar, existence and membership subqueries over grouping sets that mix `()` with
  other sets keep each written empty set for every binding, including bindings whose input is empty
  (SQ16). The empty set rolls up all written keys, so `GROUPING()` sets every argument bit.
  Aggregates in that set see the rows of the binding. Each nonempty set needs a real input row.
  HAVING, DISTINCT and set operations see the resulting rows before the scalar cardinality check or
  membership test.
  The binding domain requires a safely replayable input.
  Correlated `IN` and `NOT IN` as conjuncts of `WHERE` or an inner `ON` use semi and anti joins
  (SQ8c and SQ11). `IN` keeps an outer row when a correlated set item compares equal. `NOT IN` rejects an outer row when
  a surviving inner row matches its probe or either membership value is NULL. For equality-only correlations,
  separate hash lookups test membership, NULL items and set existence; additional correlation predicates use
  candidate-pair residuals. An empty set therefore keeps even a NULL probe. The set may project expressions,
  use `DISTINCT`, group or aggregate, and filter groups with `HAVING`; static aggregates preserve their empty-input row.
  Plain sets without an equality correlation use nested-loop candidate pairs, with the correlation predicates
  evaluated before the membership comparison. `IN` can hash a safely materialized item when that lookup can
  skip correlation tests without hiding a value error. `NOT IN` tests NULLs among surviving pairs for each
  outer row. An empty binding keeps a NULL probe even when other bindings see NULL items.
  A safe outer-only correlation can reuse an independent `NOT IN` lookup when the join already builds on the
  right and enough varying probes are expected. A FALSE or NULL correlation uses the empty-set result, so it
  keeps the outer row.
  Keyless `NOT IN` and keyless `IN` with a selected item evaluated on candidate pairs require a safe set input
  and a safe unused `ORDER BY` expression. These forms reject expressions that can distinguish the sign of
  a correlated floating-point zero where DuckDB can merge those bindings. For `IN` with a materialized item,
  checked derived expressions, unused sort expressions and signed-zero-sensitive predicates can still differ
  from DuckDB.
  Checked selected items in the current block run after correlation.
  A plain set can select an expression that reads both query blocks. For example,
  `COALESCE(i.value, o.fallback)` uses the current outer row's fallback, even when several outer rows
  share a key. A grouped or global aggregate can also select an enclosing value supplied by an equivalent inner
  key, whether the item is that value alone or combines it with an aggregate result. A group that exists carries
  the binding through grouping. A global aggregate supplies the enclosing value even when the aggregate reads no
  rows. The planner must prove that a plain mixed projection, its sort items, correlation predicates and
  both inputs can be evaluated without a value error. A mixed item can use an equivalent inner equality key
  for hash membership. Checked plain mixed expressions and division that can distinguish the sign of an outer
  floating-point zero during representative substitution are unsupported (exit code 4).
  In a keyed scalar subquery a select item may also read an enclosing value represented by an inner key.
  A scalar aggregate evaluates the item on the current enclosing row after restoring the empty aggregate values.
  A plain scalar select still returns NULL for no matching row and rejects a second matching row. An unused
  nonaggregate select item in a plain `EXISTS` is bound for name and type errors and then discarded. A potentially
  failing outer-dependent map in a plain scalar select or a retained `EXISTS` item is unsupported.
  Items that need the outer row run after the correlation predicates, so an empty set never evaluates
  them. A potentially failing inner-only item is also evaluated after correlation for IN, and after
  any correlation residuals for NOT IN. Plain NOT IN retains DuckDB's eager evaluation of inner items.
  Aggregated sets and DISTINCT IN restrict potentially failing maps to actual outer bindings before evaluating
  them; DISTINCT NOT IN retains DuckDB's eager evaluation of inner items.
  When that restriction would clone pending correlated subqueries, free outer references or a LIMIT in the
  outer input, the query is unsupported (SQ9's general binding domains); a nonthrowing column or exact widening
  needs no such restriction. An equality between computed expressions on separate sides can supply that key.
  `IN`, `NOT IN`, `= ANY`, and `<> ALL` under `OR`, `NOT`, or `CASE` can use a three-valued
  mark for a plain set with equality keys, safe residual predicates, or both. An equality can use
  expressions on separate inputs when each key is safe to compute before matching. The integer
  range proof includes arithmetic over a remainder with a positive constant divisor. These marks can also use
  a partitioned set formed by `DISTINCT`, `GROUP BY` or nonempty grouping sets, with `HAVING`
  applied inside each binding. Each enclosing reference needs an inner equivalent. An equal item
  gives TRUE for `IN`, even alongside NULL items. Without a match, a NULL item or a NULL probe
  against a nonempty binding gives UNKNOWN. An empty binding gives FALSE even for a NULL probe.
  Equality-only sets use grouped NULL counts. Residual predicates restrict the candidate pairs
  before the NULL check, including when there is no correlation equality key. An outer-only
  predicate can use one independent lookup and gives an empty set when it is FALSE or NULL. The mark requires
  deterministic, nonthrowing residuals and a safe probe and set input. In an equality-only plain set,
  a deterministic checked item that reads only the set row can run after a semi join restricts its input
  to the exact outer bindings. If the semi join hashes a large outer input with a small estimated key domain,
  it first groups the distinct binding keys.
  This rule requires an outer key computed by integer arithmetic over an unfiltered scan with safe projections
  and a known positive row count. DuckDB can evaluate a checked set eagerly for direct keys or an empty outer
  scan, so unproven evaluation orders return exit code 4. A remainder proven to fit a narrowing integer cast can
  be evaluated without a binding guard. Each item in a surviving
  binding is evaluated, including when an earlier item already matched the probe. Other selected
  expressions must be safe to evaluate at their planned location. In a plain set,
  the selected expression may read the enclosing row, the set row or both. The selected expression may
  supply the entire correlation, with an independent `FROM` and optional inner-only `WHERE`.
  Equality can supply outer values and let the build compute the item once per set row.
  A remaining outer-only item needs one presence
  lookup and is compared only for a nonempty binding. A remaining mixed item is evaluated on qualifying
  pairs in the match lookup and, when needed, the NULL lookup. With projection-only correlation,
  a two-argument `COALESCE` of an inner expression and an outer value can use an independent hash lookup
  and a single witness row. In the inner-first form the witness must be NULL. In the outer-first form
  any row suffices to compare a non-NULL outer value. Multi-item grouped sets can need two lookups.
  A proof of at most one group per binding allows one LEFT join with a row-presence flag for fixed-width items.
  VARCHAR items use hash lookups to avoid copying the item for each probe.
  The safety check is conservative even for a single build, since regrouping can also change aggregate
  evaluation order. A static aggregate compares its single item after applying the empty input defaults.
  If `HAVING` rejects that row, the mark sees an empty set.
  Per-binding `LIMIT` and `OFFSET` select the rows before applying membership semantics. A nullable
  membership mark uses a single evaluation of the slice so a true match, an unknown comparison, and
  an empty set all refer to the same selected rows. `LIMIT 0` gives an empty set for both a membership
  conjunct and a membership mark.
  A proven empty probe skips a safe grouped build. An explicit probe `LIMIT 0` can also skip a grouped
  set with potentially failing expressions after its clauses have bound.
  A plain correlated `EXISTS` or `NOT EXISTS` with no usable equality uses a nested-loop semi, anti, or
  two-valued mark join (SQ11). Each build row is a candidate and only a TRUE correlation predicate makes it a
  match. An empty build makes `EXISTS` false and `NOT EXISTS` true. Candidate pairs are processed in bounded
  batches under the existing memory budget. Keyed plans are preferred when an equality supplies a key.
  Unsupported correlated shapes exit 4. Per-binding slices require supported window and binding key types,
  including a non-BOOLEAN sort key where the planner must rank rows. A rewrite that builds the binding
  domain also requires safe inner expressions and an exact, replayable outer binding source.
  An `IN` or `NOT IN` conjunct in a correlated scalar subquery's `HAVING` also exits 4.
  In a grouped block's `HAVING`, scalar, `EXISTS` and membership subqueries can correlate through grouped FROM
  columns or through aggregates of the enclosing block. Above a global aggregate only the latter is supported.
  A correlated grouped scalar can itself contain a scalar subquery over its completed groups, including
  in `HAVING` and select items. Each nested scalar can read its immediate grouping output. The planner
  checks the entire build for potentially failing expressions, order-sensitive aggregates, and keyless
  nested-loop joins. Those shapes exit 4, as does a nested scalar whose at-most-one-row bound cannot
  be proved. After these checks, a provably empty probe skips the build.
  An `IN`/`NOT IN` conjunct whose probe reads only the enclosing block and whose set is independent is answered:
  a column probe (possibly widened exactly) uses an equivalent inner column when a same-type correlation key
  supplies one, including inside grouped or static aggregates and EXISTS with OFFSET. Otherwise its three-valued
  mark is computed on the enclosing rows and consumed by the correlated filter, under the existing representative
  requirements. Both preserve the outer rows of `NOT EXISTS` when the condition has no match.
  In a correlated `WHERE`, the same rule handles a membership mark under `OR`, `NOT`, or `CASE` when
  the probe reads only the enclosing block and the set is independent. The probe, its source and
  both inner blocks must be safe to evaluate before applying the correlation. A probe mixing local
  and enclosing columns or containing another subquery remains unsupported.
  In an inner `ON`, an enclosing-block membership probe is supported as a standalone conjunct.
  A mark under a compound condition must appear in `WHERE`. The safety check also refuses
  blocks with dependent or single-row subquery joins and order-sensitive aggregates.
  A conjunct of a correlated block that reads the enclosing block and holds an uncorrelated value is answered:
  the value's join stands in the block's slot, below the filter of its correlated conjuncts, and the conjunct is a
  residual of the unnesting (ADR 0041's decision 8). A correlated scalar subquery compared with an uncorrelated one,
  directly or in an expression, is answered too, the uncorrelated one a value whose join stands below the dependent
  join. A correlated value is answered in any expression of a condition of `WHERE` or of an inner `ON`
  (ADR 0041's SQ5a): under `OR`, `NOT`
  and `CASE`, in arithmetic, `COALESCE`, `BETWEEN`, an `IN` list or a function, as an `IN` subquery's probe, and two
  different correlated subqueries compared, each its block's dependent join in the slot, joined back inner where the
  consumer proof shows the condition rejects its value over no rows, and `LEFT` otherwise. It is answered in a select
  item, an `ORDER BY` item, a `GROUP BY` key (by its text, alias or position; next to `ROLLUP`, and by its alias or
  position inside `ROLLUP` or `CUBE`) and an aggregate's argument that reads a column, in any block, too (SQ5b): its
  join back is `LEFT`, since nothing between it and the block's aggregation, sort or select list rejects its value over
  no rows, unless a condition of `WHERE` or of an inner `ON` that rejects that value reads it too, below which it then
  stands, joined back inner. A value the select list binds -- its bare aggregate items before `WHERE`, its other items
  after `WHERE` and `GROUP BY` -- waits in the slot's tail, above `WHERE`'s filters, so its join back computes the
  subquery's maps only for the rows `WHERE` keeps, until a later clause that reads it moves it below that clause's own
  filter (divergence D16). `HAVING` and a grouped block's select list and `ORDER BY` read a `GROUP BY` key's value as
  that key, `HAVING`'s direct comparison `(q) > 0` included. One subquery written twice in a slot is one join, also
  where one occurrence is a direct operand, unless its names resolve differently (decision 10): the `ON`s of two comma
  groups resolve a name in their own groups first, so one text there can be two values, and a copy in `WHERE`, which
  sees more FROM items than an inner `ON`, binds again and reports its own bind errors (an ambiguous name). A correlated
  scalar value, `EXISTS` condition or `IN`/`NOT IN` condition in a grouped block's `HAVING`, select item or
  `ORDER BY` can read grouped columns (SQ13). The join sees the grouping output, including NULL where a grouping
  set rolls up the key. A membership test uses the set for that binding. An empty set makes `IN` false and
  `NOT IN` true even for a NULL probe, and a matching item takes precedence over NULL items.
  Correlated grouped membership requires a probe that is safe to evaluate before testing the set. A grouped
  column, an exact widening cast or integer remainder with a positive constant divisor can qualify.
  In HAVING, exact input bounds can prove a single integer addition, subtraction or multiplication
  safe. Operand bounds can come from grouping columns, integer literals, exact widening casts,
  bounded remainders or COALESCE. Exact bounds from a single grouping source can also prove expressions
  in grouped select and sort items safe. Narrowing casts and arithmetic that could overflow exit 4.
  Correlation comparisons between plain integer columns can use different widths when a common integer
  type holds both exactly. This applies to equality and inequality, including keyless membership.
  A scalar value or mark used only by the select list or sort runs after the enclosing `HAVING`.
  The mark evaluates the set before the surrounding `CASE` decides, under the evaluation rules of D16.
  Standalone `EXISTS`, `NOT EXISTS`, `IN` and `NOT IN` predicates in `HAVING` can use a semi or anti join
  when both inputs are safe to skip and the predicate's mark has no other consumer.
  A subquery above a global aggregate can correlate through aggregate results of the enclosing block.
  A correlated scalar with GROUP BY can evaluate a nested scalar, EXISTS or membership condition
  in HAVING. A plain equality guaranteed by the middle WHERE can supply a distant column through
  a middle grouping key. When extra groups could trigger a scalar cardinality error or keyless work,
  the planner requires an exact restriction to the outer bindings before forming those groups.
  SQ8c also answers a nested correlated scalar value
  or EXISTS in a conjunct that reads the enclosing block itself: each nested subquery binds to its immediate
  enclosing block, and the outer reference stays in the containing block's correlated filter. The existing key
  and representative requirements still apply. In a nested `[NOT] EXISTS` conjunct in the `WHERE` of an
  `EXISTS`, `IN` or `NOT IN` block, an ordinary equality between an inner column and a column two blocks
  out can use a middle-block column of the same type. The middle `WHERE` must equate those columns, directly
  or through a chain of ordinary column equalities that every passing row satisfies. The equality filters
  NULLs and preserves duplicate outer rows. Membership uses the resulting set, including the empty-input
  row of a static aggregate. Equality-only `NOT IN` can use the per-binding hash lookups once the nested
  EXISTS has been unnested, when the set can be evaluated twice and repeated keys make pair testing costly.
  A NULL set member can make `NOT IN` unknown, and an empty set makes it true even for a NULL probe. Names resolve in the
  nearest visible scope before substitution.
  A plain EXISTS or membership subquery can also take its only input from a derived table or a CTE
  declared in that subquery. The inner block selects plain columns or literals from one base table and
  can correlate through column equalities, including `IS NOT DISTINCT FROM`. The enclosing subquery
  projects columns or literals without its own filter, grouping, ordering or row limit. The correlation
  key stays available even when it is omitted from the projection, and aliases keep their written scope.
  Two such inputs can also be joined with CROSS, INNER, LEFT or FULL JOIN inside a plain EXISTS or membership
  subquery. Substitution can use the same enclosing columns on both inputs through plain equalities of matching
  types. When the inputs read different subsets of the binding, SQ9 carries the full tuple through them as needed.
  An independently evaluated preserved side of a padded join receives the tuple too. A scalar over a pair
  of such inputs can project a column or compute a static aggregate.
  Ordinary equality filters out NULL keys on its own input. The join compares the resulting binding keys
  NULL-equal in addition to its written ON. The ON can compare local columns, and the planner must prove
  the inputs and predicates safe on unbound rows. For FULL JOIN, a padded row uses the surviving input's key.
  An inner join can use a semi join when the predicate needs values from just one input.
  The inner plan must be safe to evaluate for middle rows whose key no outer row binds. A checked
  expression that could fail on such a row gives exit code 4. This check also covers the rewritten
  membership set, including its filters and eager projections, and sibling predicates over middle and inner rows.
  A deferred item in this middle-key rewrite runs only on matching bindings after the correlation predicates.
  Derived `UNION`, `INTERSECT` and `EXCEPT` (including `ALL`) are safe here when their inputs and
  conversions are safe. FLOAT columns cannot establish an equality for substitution (D11). The unnesting's
  refusals (for example, an inequality-only scalar aggregate whose binding source contains a LIMIT)
  come once the whole query is bound, after every bind error. A
  correlated `EXISTS` block binds its clauses before the unnesting checks its shape, so its own bind errors
  (including an ungrouped select column) precede an unsupported-shape error. A compound's arms all bind
  before a correlated arm is refused. What the enclosing block binds before the subquery comes first. A block binds its
  FROM list; then its select list's stars, columns, literals and bare aggregate items, their arguments included; then
  every `ON`, in FROM order, and `WHERE`; then `GROUP BY`; then its other select items; then `HAVING` and `ORDER BY`. A
  conjunct written after the subquery in its clause is never reached. A scalar subquery's shape is checked once its
  block is bound, so the block's own bind errors come first. DuckDB, which answers these subqueries, binds a block's
  `WHERE` before its select list and reports the first bind error it meets, so where a refused subquery hides one, it
  exits 1 where antb1 exits 4.
  [ADR 0041](adr/0041-subqueries-and-decorrelation.md) assigns these shapes to items of ADR 0037's phases 8 and 10.
  A subquery in an inner join's `ON` sees its block's FROM items as that `ON` does (rule 10 of
  [ADR 0022](adr/0022-joins-and-query-blocks.md)): an outer name there never resolves to a later item, as in DuckDB. An
  outer reference can be read in a `WHERE` conjunct of the subquery's own block, an inner join's `ON` included, or
  in the supported select-item and aggregate-argument forms above. A reference in WHERE or inner ON can reach
  two blocks out. The planner uses a middle-block equality when one supplies the value and carries the binding
  through the middle block otherwise. This also supports relational division with nested NOT EXISTS. Carrying a
  distant binding requires safe, repeatable inputs and declines a nested scalar that can raise a cardinality
  error. A distant grouped alias without a qualified column remains unsupported.
  Other distant references, unsupported select items, references in `GROUP BY`, `ORDER BY`, `HAVING` or
  a `LEFT JOIN`'s or `FULL JOIN`'s `ON`, and references in a
  derived table or a CTE outside the single-input projection rule above (a lateral reference) give exit code 4
  at the reference, each with its
  own message. A star in an `EXISTS` block is checked by name but not expanded (but under an uncorrelated block's
  `DISTINCT`): a `GROUP BY` or `ORDER BY` position there counts its columns, and one that names a column of it is exit
  code 4 (one out of range is a bind error, as in DuckDB);
- any of these in parentheses (`(a)`, `SUM((a))`, `WHERE (a = 1 AND b = 2)`), which group without changing
  anything.

Every other expression (function calls other than the five aggregates and the functions above, `EXTRACT` of other
fields, a condition used as a value, as in `SELECT a = 1`, a comparison of two constants, a bare column as a
condition, `TRY_CAST` and a cast to a type antb1 has no type for, such as `CAST(a AS FLOAT)`) parses, and is then
rejected by the binder with exit code 4 at its first unsupported token, before any name is resolved. `GROUP BY ALL`
and `ORDER BY ALL` are rejected by the parser, and so are `SUM`, `AVG`, `MIN` and
`MAX` with `DISTINCT`, and a string or quoted field name in `EXTRACT` (`EXTRACT('year' FROM d)`), which DuckDB accepts.
Grouping sets ([ADR 0038](adr/0038-grouping-sets.md)) parse in every form DuckDB parses: `ROLLUP (...)` and `CUBE (...)`
over expressions and composites `(a, b)`, `GROUPING SETS (...)` over any of these, nested ones included, the empty set
`()`, and a composite as a `GROUP BY` item; `rollup` and `cube` are names unless `(` follows. All of them are answered
(below). The forms DuckDB's grammar does not have are syntax errors (exit code 1), as there: `ROLLUP ()`, `()` inside
`ROLLUP` or `CUBE`, `GROUPING SETS ()`, and a list after `GROUP BY ALL`. The parser refuses with exit code 4 a trailing
comma inside `ROLLUP`, `CUBE` or `GROUPING SETS`, which DuckDB accepts, and an operator or a cast after a composite
(`(a, b) + 1`), a row value.

`GROUP BY ROLLUP (...)` (RU3), `GROUPING SETS (...)`, a composite `(a, b)`, the empty set `()` (RU5) and `CUBE (...)`
(RU6) are answered in every form, as DuckDB expands them: of keys and composites, nested, after or between other keys,
and several of them. `GROUPING SETS (s1, ..., sn)` groups by each of its elements' sets, one after another (a nested
`ROLLUP`'s in place); `CUBE (e1, ..., en)` groups by every subset of its elements, depth first as DuckDB lists them
(`CUBE (a, b, c)`: `()`, `(a)`, `(a, b)`, `(a, b, c)`, `(a, c)`, `(b)`, `(b, c)`, `(c)`), so 16 elements are past the
limit below; a composite is one set of its keys and `()` the empty set, so `GROUP BY ()` is the ungrouped aggregate,
with its one row even over no input rows. `ROLLUP (e1, ..., en)` groups by each prefix of its elements, from `()` to all
of them; the items of the `GROUP BY` combine as a cross product, so `x, ROLLUP (a, (b, c))` groups by `(x)`, `(x, a)`
and `(x, a, b, c)`. A key is an expression, a select alias or a position, as in a plain `GROUP BY`. Each set's rows are
its own `GROUP BY`, one after another: a key the set lacks is NULL in its rows (as a NULL of the data is: `GROUPING()`
tells them apart), and the empty set gives one row even over no input rows. A set listed twice (`ROLLUP (a, a)`) gives
its rows twice. More than 65535 sets is DuckDB's bind error, "Maximum grouping set count of 65535 exceeded". A constant
in a `ROLLUP`, a `CUBE`, a `GROUPING SETS` or a composite (a constant select item named by alias or position) is refused
with exit code 4: DuckDB groups by it, NULL in the sets without it, which the select list's constant would not show. So
is a constant `GROUP BY` item next to grouping sets, which DuckDB groups by in every set: no set is then `()`, and no
input rows give no row. A directly written key and a select-item key can occupy distinct slots even when both compute
the same expression. Each can be NULL independently. One divergence remains when the same column is written both
as `t.a` and as `a`: antb1 groups by one key, while DuckDB can give those spellings distinct slots.
A single set of every key (`GROUP BY (a, b)`, or `a, ()`) is a plain `GROUP BY`,
as DuckDB plans it; otherwise the plan is a `GroupingSets` node ([ADR 0038](adr/0038-grouping-sets.md)), run in two
levels where every call merges exactly. `GROUPING(k1, ..., kn)` and its alias `GROUPING_ID(...)` (RU4) are a BIGINT per
row, bit n-1-i set when `ki` is not in the row's set (so `GROUPING(a)` is 1 in a row where `a` is rolled up, and 0 over
a plain `GROUP BY`), in the select list, `HAVING`, `ORDER BY` and expressions there. Each argument must be a `GROUP BY`
key written as an expression or a duplicate named key after its ordinal. DuckDB's errors are antb1's: `GROUPING`
without a `GROUP BY`, in `WHERE` or inside an aggregate, and with 64 or more arguments
("cannot have more than 64 groups"). A `GROUPING`
of a constant `GROUP BY` item, which DuckDB answers with 0, is refused with exit code 4.

Outside the grammar, the parser recognizes common SQL and rejects it with exit code 4 and a source span, among others: a
star's modifiers (`* EXCLUDE (...)`, `REPLACE`, `RENAME`, and `LIKE`, `ILIKE`, `GLOB` or `SIMILAR TO`, the first two and
`SIMILAR TO` also after `NOT`, before a string, also one in parentheses, after any `*` or `t.*`), an alias after a star
(`* AS x`, `t.* x`, `* AS ''`, which DuckDB gives every column of the star; only before `,` or `FROM`, else a syntax
error as in DuckDB), `t.*` inside an expression, `DISTINCT ON`, `ILIKE`, `GLOB`, `LIKE ... ESCAPE`, `NULL` literals (but
a whole `CASE` value: `THEN NULL`, `ELSE NULL END`, a whole select item of a `UNION ALL` block, and a side of `IS [NOT]
DISTINCT FROM`), `IS` but `IS [NOT] NULL` and `IS [NOT] DISTINCT FROM` (`IS TRUE`), `ISNULL`, `NOTNULL`, a condition as
a select item (`SELECT a IS NULL`), `AT TIME
ZONE`, `||`, unary `+`, and in casts quoted or qualified type names, type names of several words
(`DOUBLE PRECISION`, `TIMESTAMP WITH TIME ZONE`), array types, `INTERVAL` and `UNION` types and type parameters other
than integers. After `LIMIT` and `OFFSET`: expressions such as `LIMIT 1 + 1`, `LIMIT '5'` and `LIMIT (5)`, calls and
typed literals, also of quoted and qualified names of at most three parts (`LIMIT abs(5)`, `LIMIT main.abs(5)`, `LIMIT
integer '5'`, `LIMIT E'5'`), a percentage, `LIMIT ALL` and `ROW` or `ROWS` after the value of `OFFSET` (`OFFSET 5 ROWS`,
also next to a `LIMIT`, which DuckDB answers; `LIMIT 5 ROWS` is a syntax error, as in DuckDB); a column there (`LIMIT
a`, `LIMIT t.a`) and a call or a typed literal of a longer name (`LIMIT a.b.c.d(1)`) are syntax errors, and DuckDB
refuses them too, and so are an operator after a star (`* + 1`, `t.* = 1`, `* ISNULL`) and a star with no FROM (`SELECT
1, *`). Known gaps, among others: a star in parentheses (`(*)`), `ORDER BY *` and `GROUP BY *` are syntax errors, which
DuckDB answers; `LIMIT` and `OFFSET` expressions that start with `CASE`, `NOT` or a minus (`LIMIT -(-5)`) and
conditions (`LIMIT 5 = 5`, `LIMIT 5 AND 3`) are syntax errors (exit code 1), although DuckDB answers them, and so are a
trailing comma in an `IN` list (`a IN (1,)`), `IN` before a list or a list column (`a IN [1, 2]`, `a IN b`), `BETWEEN
ASYMMETRIC` (`asymmetric` is a name, divergence D21), `MAP {...}`, a prefix alias (`SELECT x: 1`, `FROM x: t`), an
exponent without digits (`1e`, which DuckDB reads as `1 AS e`), a number that a name follows directly (`1x`, which
DuckDB reads as `1 AS x`), named arguments (`round(x := 2.5)`), a slice without its lower bound (`b[:2]`; `b[1:2]` is
unsupported), a `$` inside a name (`a$b`, which antb1 reads as a parameter), a one-parameter lambda (`lambda x: x + 1`)
and a string that continues after a line break (`'a'` and `'b'` on the next line, which DuckDB reads as `'ab'`), also in
a nested query; inside the arguments of a call some of them are unsupported (exit code 4) instead. In FROM: `JOIN ...
USING`, `NATURAL` and `RIGHT` joins, `SEMI`, `ANTI`, `ASOF` and `POSITIONAL` joins, nested joins (a `JOIN` before the
`ON` of an earlier one) and joins in parentheses, `LATERAL` before a subquery or a table function (also one with a
qualified name: `LATERAL main.range(3)`), `schema.table`, `ONLY`, table functions (also those named by the 14 reserved
words that DuckDB takes as function names, `BY`, `CROSS`, `FULL`, `ILIKE`, `INNER`, `IS`, `JOIN`, `LEFT`, `LIKE`,
`NATURAL`,
`OUTER`, `OVER`, `RIGHT` and `SIMILAR`: `FROM t, left(1)`), the reserved words `between`, `exists`, `interval` and
`over` as qualifiers of a table or a table function, which DuckDB accepts (`FROM t, over.x`, `FROM over.f(1)`, `LATERAL
over.f(1)`), column alias lists (`t AS a(x, y)`), `PIVOT`, `UNPIVOT`, `AT (...)` (time travel), `TABLESAMPLE`, a
trailing comma, and an empty, escape, bit or dollar-quoted string as a table alias (`AS ''`, `AS E'x'`, `AS B'1'`, `AS
$$x$$`, which
DuckDB accepts). Malformed SQL, such as `SELECT COUNT(*) FORM t`, is a syntax error with exit code 1, and so is a join
keyword where DuckDB has none (`SELECT 1 JOIN u`, a `JOIN` after `WHERE`) or without the rest of its join (`LEFT u`,
`FULL OUTER u`, `NATURAL LEFT u`, also before the `ON` of a `JOIN`), `LATERAL` before a table or a path (`FROM t,
LATERAL u`), a trailing comma of the FROM list before `FROM` or `INTO` (`FROM t, FROM u`). A table name or path
in one pair of parentheses is accepted (`FROM (t)`, `FROM ('t.parquet')`). An unsupported construct is reported at its
first token, and the
parser looks at most three tokens ahead, so a malformed FROM form that starts like an unsupported one is unsupported too
(exit code 4, where DuckDB gives a syntax error), such as a table in parentheses that anything else follows (`FROM (t
a)`, `FROM (f(1))`, and a reserved qualifier: `FROM (over.x)`), `LATERAL` in parentheses before `(`, a name or a
reserved word that DuckDB takes as a function name or a qualifier (`FROM (LATERAL t)`, `FROM (LATERAL between)`),
`LATERAL` before a qualified name without a call (`LATERAL s.t`, `LATERAL over.x`) or `NATURAL LEFT OUTER u`.

In `WITH` lists and nested queries, these are unsupported (exit code 4): `WITH RECURSIVE`, `MATERIALIZED`,
`NOT MATERIALIZED` and `USING KEY`; a string literal as a CTE name or a column alias (`WITH 'c' AS`, `s('x')`) and a
trailing comma in a column alias list (`s(x,)`), which DuckDB accepts; a query in parentheses (in FROM or as a CTE's
query) that starts with no `SELECT` or `WITH` (`(VALUES (1))`, `(FROM t)`, `(TABLE t)`, `(PIVOT ...)` and
`(UNPIVOT ...)`, also written `PIVOT_WIDER` and `PIVOT_LONGER`, in FROM also `(DESCRIBE t)`, `(SHOW t)` and
`(SUMMARIZE t)`, or `((SELECT ...))`, at its first token), also after a `WITH` list (`WITH c AS (...) FROM c`); a
statement other than a query after a `WITH` list, which DuckDB runs (`WITH c AS (...) INSERT ...`, also `UPDATE`,
`DELETE` and `MERGE`); and in
a nested query `SELECT` without `FROM` (`(SELECT 1)`, which DuckDB answers), a trailing comma in its select list, FROM
list or `GROUP BY`, and the clauses that are unsupported after a statement (`FETCH`, `QUALIFY`, ...). As elsewhere, a
construct is reported at its first token, so some of these are unsupported where DuckDB gives a syntax error, among
others: a trailing comma in a nested `ORDER BY` (`(SELECT ... ORDER BY a,)`); a nested query that `;` or the end of the
input cuts short (`(SELECT 1;`, `FROM (SELECT 1`, `FROM (SELECT a FROM t,`); `MATERIALIZED` without `(`; `RECURSIVE`
that no CTE follows (`WITH RECURSIVE;`, `WITH recursive, c AS (...)`); a word that starts a query, alone in parentheses
or before something else there (`FROM (pivot)`, `FROM (pivot_wider JOIN u ON ...)`, `WITH c AS (values) ...`);
`(DESCRIBE t)`, `(SHOW t)` and `(SUMMARIZE t)` as a CTE's query, which DuckDB takes in FROM only; another statement as
a CTE's query (`WITH c AS (DROP TABLE t) ...`) or one that DuckDB refuses after a `WITH` list
(`WITH c AS (...) DESCRIBE c`); what DuckDB refuses after `OFFSET n ROWS` (`OFFSET 1 ROWS ONLY`); a string CTE name
that a later CTE of its list repeats; and an escape or dollar-quoted CTE name that repeats an earlier one
(`WITH c AS (...), E'c' AS (...)`). Syntax errors (exit code 1), as in DuckDB: a
`WITH` list without its query (`WITH c AS (...)`, also before `;` or `)`), a CTE without `AS` or its parentheses, a
trailing comma in a `WITH` list, a second `WITH` list, an empty column alias list or one with a comma alone, a column
alias list after a derived table without an alias (`FROM (...) (x)`) or after a second one, a repeated CTE name,
`AT (...)` after a derived table, and `FROM (values)` (`values` is a name there: `FROM (values JOIN u ON ...)` is a join
in parentheses).

## Binding

The binder (`plan::Bind`) resolves the statement against the table and builds the logical plan. A bind error has exit
code 1 and points at the offending name, call or literal; the first error in query order wins (the tables, then every
star's name, as DuckDB expands its stars first, then the select list, the `ON` conditions and `WHERE`, the `GROUP BY`
names, the grouping rule below, `LIMIT`, `OFFSET`, `HAVING` and the `ORDER BY` items). A column of an unsupported
type exits 4 where it is referenced, so it can come before a later bind error, which DuckDB, which reads every type,
reports instead: `SELECT *, nope FROM t` over such a column exits 4 at `*`.

- Names: table and column names match ASCII case-insensitively, quoted identifiers included (as in DuckDB). An
  unknown table or column is a bind error, and so is a name that matches two columns differing only in case. A
  column of an unsupported type fails with exit code 4 wherever it is referenced (by a `*` or `t.*` that expands
  to it too).
  Each FROM item is one binding, named by its alias, else a table's name as written, else the file name of its path
  up to the first dot (a path with a glob character is named by its whole text). An alias hides that name, and the
  error for a qualifier nothing is named by says so. Two bindings may share a name: a qualified name then resolves
  to the one that has the column, and is a bind error when both do. A qualifier nothing is named by, and a binding
  without the column, are bind errors. An `ON` resolves a name in its own join group first (the items from the last
  comma up to its `JOIN`; a `CROSS JOIN` continues a group), then in the earlier comma siblings, and never in a
  later item, whose name its error points out; `WHERE` and every other clause see every binding in one level. A
  qualified name never names a select item's alias, as in DuckDB, so `ORDER BY t.x` over `SELECT i16 AS x` is a bind
  error.
- Select list: plain columns, aggregates, constants and other expressions, and stars anywhere among them, any number
  of times. A star expands where it stands: `*` to every binding's columns, in FROM order then column order (a bind
  error when two bindings of one name share a column name), and `t.*` to the columns of the one binding of its own
  block that `t` names, matched as a qualifier is. A `t.*` is a bind error when no binding of its block is named `t`
  or when two are, whatever their columns. A qualified star in an EXISTS select list can name a table of the
  directly enclosing block when EXISTS stands in that block's WHERE or ON, respecting JOIN visibility and name
  shadowing. These outer columns need no inner GROUP BY key. Outer stars in other positions, across more than one
  enclosing block, under DISTINCT, or requiring lateral execution remain unsupported (exit code 4). A `t` that
  names no binding but a STRUCT column, whose fields DuckDB expands, is unsupported. A star takes
  no alias. Without `GROUP BY`, aggregates (in the select list, in `HAVING` or in `ORDER BY`) and `HAVING` itself
  cannot be mixed with plain columns: a bind error at the first plain column in select order, a star's columns
  included (at the star, naming its first column). Constants mix with anything; with an aggregate (also one only in
  `HAVING` or `ORDER BY`) or `HAVING` the query has one row.
- Constants (as DuckDB types and names them): an integer is INTEGER when its signed value fits (including
`-2147483648`),
  else BIGINT or HUGEINT, and is named by its value (`007` is `7`); a string is VARCHAR named with its
  quotes (`'it''s'`); `DATE '2020-01-02'` is DATE named `CAST('2020-01-02' AS "DATE")` (so are
  `CAST('2020-01-02' AS DATE)` and `'2020-01-02'::DATE`), and
  `TIMESTAMP '2020-01-02 10:00:00'` TIMESTAMP named `CAST('2020-01-02 10:00:00' AS TIMESTAMP)`; a decimal is
  DECIMAL(digits, digits after the point), leading zeros included and the sign not, named by its value (`2.5` is
  DECIMAL(2,1), `.125` DECIMAL(3,3), `007.50` DECIMAL(5,2) named `7.50`; [ADR 0021](adr/0021-decimal-semantics.md)
  rule 3). A number DuckDB types as DOUBLE (an exponent, or a decimal with more than 38 digits) and an integer
  beyond HUGEINT's 38 digits are unsupported as select items (exit code 4). DuckDB 2.0 types integers beyond
  its signed/unsigned 128-bit ranges as BIGNUM. antb1 still folds their comparisons with integer columns
  exactly, rejects DECIMAL/BIGNUM comparisons with a bind error as DuckDB does, and reports unsupported
  for FLOAT/DOUBLE comparisons with BIGNUM literals; arbitrary-precision execution is outside this subset.
- Positions: in `GROUP BY` and `ORDER BY` an integer literal names the select item at that position (1-based; a star
  counts every column it expands to, wherever it stands); one out of range, a negative one too, is a bind error.
  `GROUP BY` of an aggregate item is a bind error. Any other literal is a constant: in `GROUP BY` it is no key but
  still makes the query grouped (one group when there are rows, none otherwise), in `ORDER BY` a number or string is
  a bind error (it would order nothing, as in DuckDB) and a DATE literal orders nothing. A position naming a constant
  item groups or orders nothing.
- `GROUP BY`: each name is a table column, or else the alias of a plain column of the select list (as in DuckDB; an
  alias of an aggregate is a bind error, an alias of a constant is no key); a key repeated, also in another spelling,
  is one key, and a key need not be selected. Every plain column of the select list, and every column a star expands
  to, must be a key: otherwise a bind error at that column (at its star)
  (`column 'b' must appear in the GROUP BY clause or be inside an aggregate function`).
- Result types: `COUNT(*)`, `COUNT(col)` and `COUNT(DISTINCT col)` are BIGINT; `SUM` of an integer column is
  HUGEINT and of a DOUBLE column DOUBLE; `AVG` of a number is DOUBLE and of a DATE or TIMESTAMP TIMESTAMP, as in
  DuckDB; `MIN` and `MAX` have the type of their column; the variance family is DOUBLE. `SUM` of a VARCHAR, DATE or
  TIMESTAMP and `AVG` of a VARCHAR are bind errors.
- Result names follow DuckDB: a plain column is named as declared in the table (`SELECT regionid` gives
  `RegionID`); an aggregate is named `count_star()`, `count(x)`, `count(DISTINCT x)`, `sum(x)`, `avg(x)`, `min(x)`
  or `max(x)`, with the argument as written in the query, double-quoted when it is not a plain identifier or is a
  reserved word (`sum("from")`). A qualifier inside an expression's name stays as written, each part quoted by that
  same rule (`sum(t.i16)`, `sum(t."Mixed Case")`), while a plain column select item keeps its declared name alone
  (`SELECT t.i16` is `i16`); a message that echoes a reference back prints it as written and unquoted, so a grouping
  error over `t.label` names `t.label`. A star's columns keep their declared names, so a name can repeat at the top
  level (`SELECT *, *`); a derived table's or a CTE's names are made unique (`a`, `a_1`) after its column alias
  list, as in DuckDB. Constants: see above. An alias replaces the name.
- `ORDER BY`: a name is the alias of a select item first, in any case, the last item with it winning, as in DuckDB
  (also when a table column has the same name). Like DuckDB, antb1 counts a plain column written otherwise than its
  column is declared as an alias of the declared name: over `SELECT x AS k, K`, `ORDER BY k` orders by the column
  `k`. A star's columns and the columns written as declared have no alias. Else the name is a table column; an
  aggregate call is computed like a select-list aggregate. DuckDB has a step between the two: a name that exactly
  one un-aliased column item carries as declared, a star's column included, orders by that item. Where the table
  columns alone make the name ambiguous (`SELECT t.*, u.y FROM t JOIN u ON t.k = u.k ORDER BY k`), antb1 refuses it
  (exit code 4) until a later PR answers it; a name both find ambiguous stays a bind error.
  A projection may order by any column of the table, selected or not. A grouped query orders by its keys and
  aggregates (an aggregate the select list lacks is computed and not returned); any other column is a bind error
  (`column 'b' must appear in the GROUP BY clause or be inside an aggregate function`). An aggregate query without
  `GROUP BY` has one row, so it may order by aggregates only. A key that repeats an earlier one changes nothing.
- `HAVING`: an aggregate call is computed like a select-list aggregate (one the select list lacks is computed and
  not returned). A name is a `GROUP BY` key when the table column of that name is one, else the alias of a select
  item (the last one with it, as in DuckDB): a key or an aggregate; an alias of a constant is unsupported (exit code
  4), and any other column is a bind error (`column 'b' must appear in the GROUP BY clause or be inside an aggregate
  function`). Without `GROUP BY` there are no keys. Literals are typed like those of `WHERE` (below) against the
  operand's type: `COUNT` is BIGINT, an integer `SUM` HUGEINT, a DECIMAL(p,s) `SUM` DECIMAL(38,s), `AVG` and a
  DOUBLE `SUM` DOUBLE, `MIN` and `MAX` their column's type (and FLOAT for a FLOAT column, as in DuckDB, while its
  `SUM` and `AVG` are DOUBLE).
- Arithmetic (as DuckDB types it): an integer literal operand that fits the other operand's integer type takes that
  type (`smallint_col + 1` is SMALLINT, `smallint_col + 40000` INTEGER); two integer types give the wider one, where
  USMALLINT with SMALLINT gives BIGINT; an integer literal alone is INTEGER, BIGINT or HUGEINT by its value; DOUBLE
  with anything is DOUBLE, and so is a number DuckDB types as DOUBLE (`1e3`); a decimal literal is a DECIMAL (below);
  `/` is always DOUBLE; unary `-` keeps the type. A DATE plus or minus a number of days, or days plus a DATE
  ([ADR 0037](adr/0037-tpcds-roadmap.md)'s CT5), is a DATE, the days a SMALLINT, USMALLINT or INTEGER (`d + 7`);
  another integer type, a DECIMAL or a DOUBLE as the days, and days minus a DATE, are DuckDB's bind error (`No
  function matches the given name and argument types '+(DATE, BIGINT)'`); an infinite DATE stays itself, and a
  result that leaves INTEGER or lands on one of DuckDB's infinities fails the query (`Date out of range`). Other
  DATE arithmetic (a DATE minus a DATE) and TIMESTAMP arithmetic, negating a
  USMALLINT (DuckDB wraps it), `//` and `%` of HUGEINT values and arithmetic on FLOAT columns (divergence D11) are
  unsupported; arithmetic on VARCHAR is a bind error. The result name is DuckDB's: `(a + 1)`, `-(a)`, `sum((a + 1))`,
  with columns as written and decimal
  literals by their value (`(a + 7.50)`).
- DECIMAL arithmetic ([ADR 0021](adr/0021-decimal-semantics.md) rules 4 to 6, 8 and 9): `+`, `-`, `*` and `%` of a
  DECIMAL (a column, an expression or a decimal literal) with a DECIMAL or an integer, which counts as DECIMAL(5,0)
  (SMALLINT, USMALLINT), DECIMAL(10,0) (INTEGER, and an integer literal that fits it: `7` does not shrink),
  DECIMAL(19,0) (BIGINT) or DECIMAL(38,0) (HUGEINT). `+` and `-` keep the larger scale s and give
  max(p1 - s1, p2 - s2) + s + 1 digits; `*` adds the scales and the widths. For `*` only, a width beyond 18 from two
  operands of at most 18 digits is capped at 18 unless the scale reaches 18. Addition and subtraction
  can widen to 19 or more digits. Every result width is capped at 38: DECIMAL(15,2) `+`
  DECIMAL(15,2) is DECIMAL(16,2), `*` is DECIMAL(18,4), DECIMAL(15,2) `*` BIGINT is DECIMAL(34,2), DECIMAL(38,10)
  `*` DECIMAL(38,10) is DECIMAL(38,20), `int_col + 1.5` is DECIMAL(12,1) and `1.5 * 2.25` DECIMAL(5,3), and a scale
  beyond 38 is a bind error with DuckDB's message (`Needed scale 40 to accurately represent the multiplication
  result, ...`). `%` keeps the larger scale and gives max(p1 - s1, p2 - s2) + s digits, with no cap to 18
  (DECIMAL(15,2) `%` INTEGER is DECIMAL(15,2), `int_col % 2.5` DECIMAL(11,1)). `/` and `//` of a DECIMAL, and any
  DECIMAL with a DOUBLE, are DOUBLE. For a checked DECIMAL expression divided by a finite nonzero constant,
  the engine can write the DOUBLE result directly. It still checks each intermediate DECIMAL and rounds
  the numerator to DOUBLE before dividing. Unary `-` keeps the type. `%` beyond 38 digits is DOUBLE, as in DuckDB
  (DECIMAL(38,0) `%` `0.5`): `fmod` of the operands converted to DOUBLE (Semantics, DECIMAL), with the dividend's
  sign (`-0` for a negative multiple) and an execution error for a zero divisor.
- Functions (names ASCII case-insensitive): `strlen(x)` takes a VARCHAR and is BIGINT; `regexp_replace(x, 'pattern',
  'replacement')` takes a VARCHAR and two string literals and is VARCHAR; `substring(x, start[, length])` and its
  alias `substr` take a VARCHAR and one or two integers and are VARCHAR, with the SQL-standard spelling
  `substring(x FROM start FOR length)` accepted for `substring` alone (the two clauses in either order, at most once
  each) and read as the comma form, which is also its canonical text and its result name. `SUBSTRING(x FOR n)`
  without `FROM` is unsupported (exit code 4): DuckDB reads it as `substring(x, 1, CAST(n AS INTEGER))`, and that
  cast both narrows the length to `INTEGER` -- a length the comma form answers is a conversion error there -- and
  shows in the result name, while antb1's subset casts nothing to `INTEGER`.
  A wrong number of arguments, another type or a non-literal pattern or replacement is a bind error
  (`strlen() needs a VARCHAR, but 'i16' is SMALLINT`); DuckDB's
  optional fourth argument (options), `\Q` in a pattern, `\8` and `\9` in a replacement and any other function are
  unsupported (exit code 4). The result name is
  DuckDB's: `strlen(URL)`, `regexp_replace(URL, '^(.)', '\1')`, and -- because DuckDB reserves the word --
  `main."substring"(URL, 1, 2)` where `substr(URL, 1, 2)` is plain. Unlike DuckDB, antb1 casts no argument
  implicitly, so a VARCHAR position that parses as a number (`substring(s, '2', 2)`, which DuckDB answers) is a bind
  error; for every other value and position type DuckDB is a binder error as well.
- `round(x)` and `round(x, n)` of a DOUBLE ([ADR 0037](adr/0037-tpcds-roadmap.md)'s FN2), n a constant integer
  expression of at least 0: a DOUBLE, as DuckDB rounds a DOUBLE -- half away from zero, and at n digits
  `round(x * 10^n) / 10^n` computed in double (so `round(2.675, 2)` of the DOUBLE nearest 2.675 is 2.68, its product
  being 267.5, while that of 1.005 is 1.0); the value itself where the result is not finite. Named as DuckDB names it
  (`round(f, 2)`). DuckDB's overloads for a DECIMAL (which give a DECIMAL) and for an integer type, a FLOAT column
  (D11) and a negative or computed precision are unsupported (exit code 4).
- `abs(x)` ([ADR 0037](adr/0037-tpcds-roadmap.md)'s FN3) returns the magnitude in the argument's type.
  For DOUBLE, -0.0 becomes 0.0 and NaN stays NaN. A signed integer's minimum raises an execution error
  such as `Overflow on abs(-32768)`. The same check applies when a Parquet DECIMAL contains the minimum
  signed value of its 64-bit or 128-bit storage, beyond its declared precision. The error reports the
  unscaled integer. A FLOAT column is unsupported (D11), a VARCHAR a bind error. Named `abs(x)`.
- `upper(s)` and `lower(s)` of a VARCHAR, and DuckDB's aliases `ucase(s)` and `lcase(s)`
  ([ADR 0037](adr/0037-tpcds-roadmap.md)'s FN4): a VARCHAR in which each codepoint is mapped as DuckDB maps it, by
  Unicode's simple case mapping in the version of DuckDB's bundled utf8proc, one codepoint to one codepoint (`ß`
  upper-cases to `ẞ`, never to `SS`; the Kelvin sign lower-cases to `k`). antb1 carries DuckDB's table
  (`src/exec/unicode_case.inc`, written by `tools/unicode/case_tables.py`), since the utf8proc Arrow links maps over
  a hundred codepoints differently; a test compares every codepoint with DuckDB. A value that is not UTF-8 stays as
  it is (D15). Any other argument type or count is a bind error. Named as written (`ucase(u)`).
- `concat(a, b, ...)` of one or more VARCHAR values ([ADR 0037](adr/0037-tpcds-roadmap.md)'s FN5): a VARCHAR, the
  values joined in order as DuckDB joins them, a NULL value skipped, so the result is never NULL (`concat(s)` of a
  NULL `s` is `''`). Named as written (`concat('<', s, '>')`). DuckDB casts a value of any other type to VARCHAR; in
  antb1 such a value is unsupported (exit code 4), the first one in the call reported, as is the `||` operator.
  `concat()` is a bind error, as in DuckDB.
- `COALESCE(a, b, ..., z)` ([ADR 0037](adr/0037-tpcds-roadmap.md)'s NL5): the first argument that is not NULL, NULL
  when every one is; it is `CASE WHEN a IS NOT NULL THEN a WHEN b IS NOT NULL THEN b ... ELSE z END`, so each
  argument is computed only for the rows no earlier one answered. Its arguments are typed as `CASE`'s values, folded
  from the first through the rest in written order (`COALESCE(s16, 7)` is SMALLINT; with a DECIMAL the order can
  change the type, `COALESCE(u16, s16, rate)` DECIMAL(13,3) where `COALESCE(rate, u16, s16)` is DECIMAL(8,3)), with
  `CASE`'s refusals naming COALESCE (`cannot mix values of type VARCHAR and SMALLINT in COALESCE`, a string literal
  next to a number unsupported) and its divergence D20 for some orders of literals without a DECIMAL. DuckDB's name:
  `COALESCE(x, 0)`, in upper case however it is written. A NULL argument is an unsupported NULL literal, and the
  quoted `"coalesce"(...)` an unsupported function (DuckDB has no function of that name: COALESCE is an operator).
- Timestamps: `toDateTime(t)` is ClickBench's DuckDB macro `epoch_ms(t * 1000)` (its `duckdb-parquet/create.sql` at
  the pinned commit; the test oracle defines the same macro): `t * 1000` is typed and checked as arithmetic (so a
  SMALLINT `t` above 32 overflows, as in DuckDB), and the result is TIMESTAMP. It takes an integer other than
  HUGEINT; any other type is a bind error. `EXTRACT(field FROM x)` takes a TIMESTAMP or DATE and is BIGINT (`epoch`:
  DOUBLE); `date_trunc('unit', x)` takes a TIMESTAMP or DATE and a string literal unit and is TIMESTAMP. Fields and
  units are DuckDB's, in its spellings (case-insensitive): `year` (`years`, `y`, `yr`, `yrs`), `quarter`(`s`),
  `month` (`months`, `mon`, `mons`), `week` (`weeks`, `w`, `weekofyear`), `day` (`days`, `d`, `dayofmonth`),
  `hour` (`hours`, `h`, `hr`, `hrs`), `minute` (`minutes`, `m`, `min`, `mins`), `second` (`seconds`, `s`, `sec`,
  `secs`), `millisecond` (`milliseconds`, `ms`, `msec`, `msecs`), `microsecond` (`microseconds`, `us`, `usec`,
  `usecs`), `decade` (`decades`, `decs`; `dec` for `date_trunc` only), `century` (`centuries`, `c`, `cent`),
  `millennium` (`millennia`, `mil`, `mils`), `isoyear`, `epoch`, and for `EXTRACT` also `dow`
  (`dayofweek`, `weekday`), `isodow` and `doy` (`dayofyear`), which `date_trunc` takes as `day` (`epoch` as
  `second`). `EXTRACT` names its field as DuckDB does: a spelling that is a DuckDB keyword (the singular and plural
  of `year` to `microsecond`, `quarter`, `week`, `decade`, `century` and `millennium`) by its field in lower
  case, any other as written. A TIMESTAMP compares with a TIMESTAMP literal, a string
  literal (the timestamp it spells) or a DATE literal (its midnight), exactly, as DuckDB casts them; in `CASE` a
  string literal next to TIMESTAMP values is a TIMESTAMP. Comparing a TIMESTAMP with a number is a bind error. Other
  fields and units, comparing a TIMESTAMP with a DATE operand, a DATE with a TIMESTAMP literal, and TIMESTAMP
  arithmetic are unsupported (exit code 4). The result names are DuckDB's: `todatetime(EventTime)`,
  `main.date_part('minute', todatetime(EventTime))`, `date_trunc('minute', todatetime(EventTime))`.
- `CASE` (as DuckDB types it): the values (`THEN` and `ELSE`) take their common type, where an integer literal takes the
  other values' integer type when it fits (`CASE WHEN .. THEN smallint_col ELSE 0 END` is SMALLINT), two integer types
  give the wider one (USMALLINT with SMALLINT: INTEGER, unlike arithmetic), DOUBLE with any number DOUBLE, and a string
  literal takes VARCHAR or DATE (`ELSE '2013-07-15'` next to a DATE); without other values literals give their own
  types, and no value at all but string literals VARCHAR. A VARCHAR or DATE value with a number is a bind error (`cannot
  mix values of type VARCHAR and INTEGER in CASE`); a string literal next to numbers is unsupported (DuckDB casts it to
  the number); for some orders of literals antb1's type differs from DuckDB's (divergence D20). With a DECIMAL value (a
  decimal literal too) the type is DuckDB's fold of [ADR 0021](adr/0021-decimal-semantics.md) rule 10, so the order of
  the values can change it: it starts from the `ELSE` value's type (NULL without an `ELSE`) and takes each `THEN` value
  in written order. Two DECIMALs give the larger scale s and the most integer digits e, DECIMAL(e + s, s), or
  DECIMAL(38, 38 - e) beyond 38 digits; a DECIMAL and an integer keep the DECIMAL's scale and widen to the integer's
  digits (SMALLINT and USMALLINT 5, INTEGER 10, BIGINT 19, HUGEINT 38), up to 38; an integer literal (negated too,
  `-(7)`, not `7 + 0`) takes an integer type it fits, becomes its own type (INTEGER) next to NULL (the first `THEN`
  value without an `ELSE`) or another literal, and counts as its own type next to a DECIMAL, so with a DECIMAL(5,3)
  column `rate` and a SMALLINT column `s16`, `CASE WHEN .. THEN 7 WHEN .. THEN rate ELSE s16 END` is DECIMAL(8,3) and
  `CASE WHEN .. THEN rate WHEN .. THEN 7 ELSE s16 END` DECIMAL(13,3); a DOUBLE value makes the CASE DOUBLE, the DECIMALs
  converted as DuckDB converts them (rule 8). Each value is cast to the result on the rows that take it, as DuckDB
  casts: rounded half away from zero where the scale shrinks, and an integer that does not fit fails the query with
  DuckDB's conversion error (`Could not cast value 123456789 to DECIMAL(38,30) when casting from source column b`, an
  execution error). A string literal is VARCHAR next to NULL or another literal, so a later DECIMAL is a bind error
  (`cannot mix values of type VARCHAR and DECIMAL(15,2) in CASE`), as is a DATE, TIMESTAMP or VARCHAR value with a
  DECIMAL; otherwise (an `ELSE` literal too) it takes the type folded next, and a string literal that a DECIMAL type
  takes is unsupported (DuckDB casts it), as is a FLOAT column as a value (divergence D11). `CASE x WHEN v THEN ..` is
  `CASE WHEN x = v THEN ..`. `ELSE NULL` is a `CASE` without `ELSE`, in DuckDB too: the same NULLs, type and name.
  `THEN NULL` (a whole value, before `WHEN`, `ELSE` or `END`; `THEN (NULL)` and `THEN NULL + 1` are unsupported NULL
  literals) is NULL for the rows its branch takes; it leaves the type of the other values as it is, and a literal its
  own type, as the NULL of a missing `ELSE` does (`CASE WHEN .. THEN NULL WHEN .. THEN s16 WHEN .. THEN rate ELSE 7
  END` is DECIMAL(13,3)). A `CASE` whose values are all NULL has DuckDB's NULL type, which antb1 does not support
  (exit code 4).
  The result name is DuckDB's: `CASE  WHEN ((a = 1)) THEN (b) ELSE NULL END`.
- `UNION ALL` ([ADR 0036](adr/0036-union-all.md)): each block binds as a query block of its own, in written order,
  against what the `UNION ALL` sees -- its `WITH` list, which is every block's, and for a derived table the FROM items
  before it, where a name only they have is a lateral reference (exit code 4) -- and never sees another block's
  names. As in DuckDB, every block binds before the column counts are compared, and a count that differs is a bind
  error at the `UNION ALL` before the first block that differs (`Set operations can only apply to expressions with
  the same number of result columns`); the types come after the counts. The result names are the first block's, made
  unique for a derived table's or a CTE's binding as any select list's are (rule 7) and kept as they are at the top
  level. Each column's type is a left fold over the blocks' types in written order, as DuckDB folds it: a literal is
  typed by itself (`1` next to a SMALLINT column is INTEGER, unlike in `CASE`), equal types stay, two integer types
  give `CASE`'s type (USMALLINT with SMALLINT: INTEGER), and a DECIMAL with a DECIMAL or an integer gives `CASE`'s
  DECIMAL: two DECIMALs DECIMAL(e + s, s), with e the most integer digits and s the larger scale, or DECIMAL(38,
  38 - e) beyond 38 digits; an integer keeps the DECIMAL's scale and widens it to its own digits (SMALLINT and
  USMALLINT 5, INTEGER 10, BIGINT 19, HUGEINT 38), DECIMAL(min(38, digits + s), s). So the order of the blocks can
  change the type: USMALLINT, SMALLINT and DECIMAL(9,2) make DECIMAL(12,2), but SMALLINT, DECIMAL(9,2) and USMALLINT
  DECIMAL(9,2); and BIGINT with DECIMAL(38,30) is DECIMAL(38,30), to which the BIGINT does not widen exactly. A
  parenthesized branch is typed independently in DuckDB 2.0, then folded into the surrounding run.
  Thus DECIMAL(9,2) UNION ALL (SMALLINT UNION ALL USMALLINT) first gives INTEGER inside the
  parentheses and then DECIMAL(12,2). A branch with its own WITH list or tail follows the same rule;
  a count that differs is reported at the operator before the branch, inside
  the parentheses too, and the names are the first block's, through them. A nested compound's column of NULL items is
  still unsupported (exit code 4).
  FLOAT with FLOAT is FLOAT and FLOAT with DOUBLE is DOUBLE: a column of FLOAT values alone keeps comparing with
  literals at FLOAT precision, one with a DOUBLE block does not (divergence D11). Every block's values must widen
  exactly to the column's type, which a block of another type is cast to once, below the union; values that do not,
  such as a DECIMAL past 38 digits (which DuckDB rounds) or a HUGEINT next to a DECIMAL with a scale, are unsupported
  (exit code 4), and so is every other mix -- VARCHAR, DATE or TIMESTAMP with another type, a DOUBLE with an integer
  or a DECIMAL, a FLOAT with an integer or a DECIMAL (D11) -- which DuckDB answers by casting, failing per row where a
  cast fails. Such a refusal points at the first select item in the query whose type does not fold or widen, or at
  the `*` or `t.*` it expands from (`UNION ALL of INTEGER and VARCHAR values is not supported`); a star's columns
  count in the column counts. A block's select item may be `NULL` or `NULL AS name` ([ADR
  0037](adr/0037-tpcds-roadmap.md)'s NL3): the fold skips it, in any block, so a VARCHAR, DATE or any other type with
  NULLs keeps its type, and the block computes a NULL of the column's type below the union; the name is the first
  block's (`NULL` without an alias). A column that is NULL in every block has DuckDB's NULL type, which antb1 does not
  support (exit code 4), and a NULL item outside a `UNION ALL` block, an implicit alias (`NULL x`) and NULL in an
  expression, its alias inside `HAVING` included, stay unsupported NULL literals. A `WHERE` above the union rules out
  a block whose column there is NULL, as for the other constants of a block.
- `UNION` [`DISTINCT`] ([ADR 0039](adr/0039-set-operations.md)'s X4b): its leaves bind as a `UNION ALL`'s blocks do,
  and it gives each distinct row of its operands once, rows compared as `GROUP BY` keys (NULL equals NULL, `-0.0`
  equals `0.0`, every NaN equals every other), in no particular order. A compound of `UNION` and `UNION ALL` binds
  along DuckDB's tree (see Grammar): an unparenthesized run of `UNION`, or of `UNION ALL`,
  folds in written order; a parenthesized right operand keeps its own type fold, as does a run of the other kind. Each
  column's type folds along that tree, a run's operands in
  written order and every edge widening exactly, so parentheses can change the type: USMALLINT `UNION ALL`
  (SMALLINT `UNION` DECIMAL(9,2)) is DECIMAL(9,2), where USMALLINT `UNION ALL` SMALLINT `UNION` DECIMAL(9,2) is
  DECIMAL(12,2). A NULL item is the fold's identity, as in a `UNION ALL`. The column counts are compared as DuckDB
  compares them: a run of `UNION` after all its leaves bind, a binary node right after its two operands. A type
  refusal names the run's operator (`UNION of VARCHAR and SMALLINT values is not supported`); a compound's own
  `ORDER BY`, `LIMIT` and `OFFSET`, and a subquery over a compound, name its root operator (`ORDER BY on a UNION is not
  supported`). Each leaf is cast once, straight to the root's type, below the compound, and each maximal region of
  `UNION` is one `SetOperation` node (Logical plans), a run of `UNION ALL` a `UnionAll`. A `WHERE` condition above a
  `UNION` stays above it (divergence D27); the value a `UNION` keeps of `-0.0` and `0.0` is the first seen in written
  order (D29), and of several failing blocks the first in written order fails the query (D30).
- `INTERSECT` [`DISTINCT`] and `INTERSECT ALL` ([ADR 0039](adr/0039-set-operations.md)'s X4c) bind as `UNION`
  does, and tighter: `a UNION b INTERSECT c` is `a UNION (b INTERSECT c)`, in one `SetOperation` node whose formula
  keeps the precedence. A run of `INTERSECT` is DuckDB's binary nodes, `((a INTERSECT b) INTERSECT c)`: its column
  counts are compared right after each operand, its types fold pair by pair, and each step's two sides must widen
  exactly to that step's type (`INTERSECT of DECIMAL(38,0) and DECIMAL(15,2) values is not supported`). So SMALLINT
  `UNION ALL` USMALLINT `INTERSECT` DECIMAL(9,2) is DECIMAL(9,2): the `INTERSECT` folds first. An `INTERSECT ALL`
  root prints each row's normalized value; below a DISTINCT root it keeps the value first seen in its left operand
  (D29). Both operands are read in full, the left one first (D30, D31).
- `EXCEPT` [`DISTINCT`] and `EXCEPT ALL` ([ADR 0039](adr/0039-set-operations.md)'s X4d) share `UNION`'s level and
  associate to the left: `a EXCEPT b UNION c` is `(a EXCEPT b) UNION c`, and `a EXCEPT b INTERSECT c` is
  `a EXCEPT (b INTERSECT c)`. A run of `EXCEPT` is binary, as a run of `INTERSECT` is, for its column counts and its
  types. Only the left operand's rows can reach the result: a block in a later operand is read in full but only looked
  up. An `EXCEPT ALL` root prints each row's normalized value; below a DISTINCT root a row keeps the value first seen
  among the blocks that can bring rows in, even one whose own row an `EXCEPT` removed (D29). Every operand is read, the
  left one first, even when the left one is empty (D30).
- Conditions with `OR` and `NOT` (and `AND` below them): each comparison, `LIKE` and `IN` is bound and folded exactly
  as a `WHERE` comparison, and a `WHERE` or `HAVING` conjunct with `OR` or `NOT` is computed as one condition and
  filters on it.
- Expressions and keys: a select, `HAVING` or `ORDER BY` expression equal to a `GROUP BY` expression is that key (so
  `SELECT a - 1 ... GROUP BY a - 1` works), and in a grouped query every column must be inside an aggregate or part of
  such a key. Inside an `ORDER BY` or `HAVING` expression a name is a table column first, else a select alias (as in
  DuckDB; a bare name is an alias first, see above). A `GROUP BY` or `ORDER BY` expression without a column (`1 + 1`)
  is unsupported.
- Comparisons of two operands (`a < b`, `a + 1 = b * 2`) compare numbers in their common type, VARCHAR with VARCHAR
  and DATE with DATE; any other pair is a bind error (a number or DECIMAL against a VARCHAR, DATE or TIMESTAMP
  operand: divergence D4). A DECIMAL compares with a DECIMAL of any precision and scale and with an integer exactly
  by value, and with a DOUBLE in DOUBLE, the DECIMAL converted as DuckDB converts it ([ADR
  0021](adr/0021-decimal-semantics.md) rule 11; DuckDB compares in a DECIMAL capped at 38 digits instead, divergence
  D13). A comparison of an operand with a literal folds the literal into the operand's type, as for a column.
- `LIMIT n` and `OFFSET m` take integers from 0 to 9223372036854775807, in either order.

Literals in `WHERE` and `HAVING` must fit the column's (or the aggregate's) type; any other combination is a bind
error that points at the literal:

| Column type | Literals | Compared as |
| --- | --- | --- |
| SMALLINT, INTEGER, BIGINT, USMALLINT, HUGEINT | integer, decimal | exactly, after folding (below) |
| DECIMAL(p,s) | integer, decimal | exactly, after folding into the column's scale (below); a number DuckDB types as DOUBLE (an exponent, a decimal of more than 38 digits, an integer outside -2^127 to 2^128 - 1), and in an `IN` list with one every number, in DOUBLE: the literal as DuckDB converts it to DOUBLE, the column as DuckDB converts a DECIMAL (Semantics, DECIMAL) |
| DOUBLE | integer, decimal | the nearest double, as in DuckDB for a DOUBLE column, except a decimal of at most 38 digits, which DuckDB types as DECIMAL and converts with its own two-step cast (Semantics, DECIMAL); beyond the double range `inf` or `-inf`, below the smallest subnormal `0`. A column stored as FLOAT is compared as DuckDB compares it: an integer or DECIMAL literal becomes the FLOAT that DuckDB casts it to, with DuckDB's rounding (`0.1` is `0.1F`; `16777217.5` and some long spellings of `0.1`, such as 16 or 24 decimals, are not the nearest FLOAT, and HUGEINT literals are rounded through a double), beyond the FLOAT range `inf` or `-inf`; a number DuckDB types as DOUBLE compares with the nearest double |
| VARCHAR | string | bytes; `LIKE` and `NOT LIKE` take a string pattern (only a VARCHAR column: LIKE on another type is a bind error, as in DuckDB) |
| DATE | string, `DATE` string, date cast | a date written exactly `YYYY-MM-DD` (years 0000 to 9999) that exists in the calendar |
| TIMESTAMP (an expression) | string, `TIMESTAMP` string, `DATE` string, date cast | a timestamp written `YYYY-MM-DD`, optionally followed by a space (or `T`) and `HH:MM` or `HH:MM:SS` (hours 00 to 23) and an optional fraction of up to 9 digits (past the sixth truncated, as in DuckDB), or a DATE's midnight |

A comparison of an integer column with a number is folded exactly at bind time, never through a lossy cast:

- A decimal that is not an integer becomes the nearest integer on the side the comparison keeps: `c > 1.5` and
  `c >= 1.5` become `c >= 2`, `c < -1.5` and `c <= -1.5` become `c <= -2`. `c = 1.5` is never true and `c <> 1.5` is
  true for every value. Decimals with an integer value compare as that integer (`c = 2.0`, `c > 1e3`).
- A number that DuckDB types as DOUBLE, one with an exponent (`1e3`) or a decimal of more than 38 digits (leading
  zeros count), is first rounded to the nearest double, as in DuckDB, and that double is folded exactly:
  `c = 1.0000000000000000000001e0` is `c = 1` (divergence D7 for BIGINT values beyond 2^53).
- A number outside the column type's range (SMALLINT -32768 to 32767, USMALLINT 0 to 65535, INTEGER and BIGINT
  their 32-bit and 64-bit ranges, HUGEINT -(10^38 - 1) to 10^38 - 1) makes the comparison true for every value or
  for none, depending on the operator: `smallint_col < 40000` is always true, `usmallint_col = -1` never.
- A comparison that is true for every value still rejects NULL: EXPLAIN shows it as `c IS NOT NULL`. One that is
  never true shows as `FALSE` and reads no column.
- A DECIMAL(p,s) column folds the same way in units of its scale: the number is multiplied by 10^s exactly, a
  remainder moves it to the side the comparison keeps, and the range is -(10^p - 1) to 10^p - 1 units. On
  DECIMAL(15,2), `c <= 12.345` becomes `c <= 12.34`, `c >= 12.345` becomes `c >= 12.35`, `c = 12.345` is never true,
  and `c < 10000000000000` is true for every value, as is `c < 100000000000000000000000000000000000000`. DuckDB
  compares in a DECIMAL(38,s) instead, capped at 38 digits, where an integer of more than 38 - s digits, as this one,
  fails to cast (divergence D13).
- A number DuckDB types as DOUBLE (an exponent, a decimal of more than 38 digits, an integer outside -2^127 to
  2^128 - 1) is not folded into a DECIMAL column: DuckDB compares them in DOUBLE, so does antb1, with the column
  converted as DuckDB converts a DECIMAL (`c = 1e-1` holds for 0.10, and a DECIMAL(38,10) value of
  9007199254740993.5 equals `9007199254740992e0`). An `IN` list with such a number compares every value in DOUBLE.

## Logical plans and EXPLAIN

A bound query is a tree of logical nodes: `Scan` (reads fields of the table), `Filter` (the `WHERE` conjunction, or
directly above the aggregation the `HAVING` one), `Compute` (appends one computed column per expression: over the
table for `WHERE` operands, aggregate arguments and `GROUP BY` expressions, and over the aggregation for `HAVING`
operands, below its `Filter`, then for select and `ORDER BY` expressions, above it), `Project` (the select list's
columns, every star expanded where it stands), `Aggregate` (the aggregates, one output row; `SINGLE_VALUE`, which no
query writes, is a scalar subquery's single value) or
`GroupAggregate` (`GROUP BY`: the keys, then the aggregates, one row per group; a
`Project` above it restores the select order), `Sort` (`ORDER BY`, below the `Project`, so it can use columns and
aggregates the query does not return) and `Limit` (with its offset). A `Join` has two inputs ([ADR
0022](adr/0022-joins-and-query-blocks.md)): its kind (inner, left, semi, anti, null-aware anti, one-row or full), key
pairs of one type each, residual conditions over both inputs and the input it builds on; what each kind does with its
rows is one table, `plan::JoinKindTraits`. A full join (ADR 0037's OJ2) gives every match, each left row without one
padded with NULLs and each right row without one padded with NULLs; `FULL OUTER JOIN` binds to it (OJ3). An inner, left
or full join may have no key pairs: a nested loop ([ADR 0040](adr/0040-nested-loop-joins.md)), every right row a
candidate of every left row and its residuals deciding, which no SQL binds to before ADR 0037's OJ4b. A `UnionAll` has
two or more, or one once the optimizer has ruled the others out ([ADR 0036](adr/0036-union-all.md)): every row of its
first input, then of the next, and so on; its columns are new, of the types the binder folded, and each input gives them
its own columns, a block of another type cast below the union by a `Compute`. A `SetOperation` ([ADR
0039](adr/0039-set-operations.md)) answers one tree of UNION, INTERSECT and EXCEPT, ALL or not, over one or more inputs,
every column a key, the tree a formula over its inputs; the binder makes one per maximal region of `UNION`, `INTERSECT`
[`ALL`] and `EXCEPT` [`ALL`] (X4b to X4d), its inputs the region's blocks and `UnionAll` subtrees in written order, and
EXPLAIN prints its formula with the tree's precedence (`SetOperation inputs=3 formula=(0 UNION (1 INTERSECT 2))
columns=[a]`). A query produces inner `Join`s: the binder factors each element of `WHERE` and of an inner `ON` (below,
below) and sends every conjunct that leaves it to the relations it reads, so one relation's conjuncts filter that
relation's own branch, a cross-relation equality whose two sides share one key type is a key of their join (each side
cast to that type on its own branch, an exact widening, or above the outer join that pads it, where a padded row's side
is what the expression makes of its NULLs; and an equality spelled twice is one key), and anything else
over two or more relations is the residual of the first join that has all of them. A join graph no key connects is a
cross product ([ADR 0040](adr/0040-nested-loop-joins.md)). A relation of exactly one row, a derived table or a CTE
reference whose query is an aggregate without `GROUP BY`, `HAVING`, `LIMIT` or `OFFSET`, that no key, no residual and no
conjunct of its own branch reads (one could leave it with no row), joins above the others, in FROM order, as a
`ONE-ROW` join that appends its row to every row. The others form parts that keys connect; each part joins on its own,
as below, keyed joins only, and the parts are then crossed left-deep: the part with the most rows first (an unknown
count as the most), the probe that streams, then the others from the fewest rows up, each the build of its cross step,
an inner `Join` without keys (a nested loop: every build row is a candidate of every probe row, and the residuals
decide). A residual between parts joins at the first cross step that has all its relations. A cross never comes inside
a part, where the estimates cannot tell it from a keyed join. A subquery conjunct, or a conjunct that holds a
subquery's value, that reads one stands in the block's slot above that join, as above every join of its block: a
value is a `Join ONE-ROW` there, and the conjunct that holds it a `Compute` of what it computes and a `Filter` above.

`query`, `explain` and `bench` accept the same `--join-order` modes ([ADR 0044](adr/0044-dphyp-join-order.md)).

| Mode | Join search |
| --- | --- |
| `cost` (default) | DPhyp searches after unnesting and filter pushdown, with a DPccp fallback. |
| `dpccp` | Restores the previous cost search during binding, with the greedy fallback described below. |
| `dphyp` | Explicitly selects the same search as `cost`. |
| `greedy` | Uses the binder's greedy rule for all blocks. |

With the default search, a join introduced by a subquery can move across an independent inner join.
For example, an `EXISTS` check can run before a join that produces many copies of each probe row.
If the check produces a Boolean that later steps need, the planner also prices copying it from
the build side for every match. Computing the Boolean after the join can be cheaper.

For three or more inputs joined by inner joins, DPhyp can combine the estimated effects
of equality and `IN` filters on a table. It counts only the strongest such filter when
columns have the same known range and domain size. Correlation between columns can
still make the estimate inaccurate.

With a memory limit, DPhyp prefers a plan whose estimated overlapping builds and probe windows
fit the budget. Among plans that fit, or if none fit, lower work wins. A tie keeps the initial
order. A large estimate alone never rejects a query. Each region is estimated separately.
The planner can search independent children of an ineligible region. For example, a single
inner join can keep its build side while DPhyp searches joins below a GROUP BY or in the
branches of a UNION ALL. The planner checks both inputs because an empty build can skip
evaluation of the other input. For example, a wider DECIMAL cast can still fail if a file
contains a value beyond the declared precision. DPhyp needs proof that the conversion
is safe before changing which rows reach it. If it cannot verify a provisional order, reaches a search
limit or finds no complete plan, it replans the statement once with `dpccp`. A separate execution
retry can use the pre-search plan. After a memory failure, if that retry would still use a
provisional greedy order, the session builds a DPccp plan on demand for the retry.

DPhyp usually delays partial aggregation until after join search.
When moving an aggregate or its argument could change which errors are visible,
it keeps the original placement decision. In the [D25 overflow case](dphyp-comparison.md#j20-preserving-aggregate-placement-errors)
both modes evaluate the multiplication before the join and raise the same error
on a discarded row. Blocking the placement keeps the multiplication above the
join, where only matched rows reach it.

Compare `explain --join-order dpccp` and `explain --join-order dphyp` on the same query to see whether
its plan changed. The search can run below a sort. As with any change of plan, rows tied on all
`ORDER BY` keys may appear in a different order. Include a unique tie-breaker when comparing ordered
results. An outermost LIMIT (including LIMIT 0) or positive OFFSET stops search for the whole
statement. The planner can then bind multiway joins directly with `dpccp`. It keeps the
provisional pass if a subquery expression reaches a FROM list of three or more inputs,
or if a UNION ALL reaches such a list and at least one arm projects a literal. For example,
a tagged union of two scans still allows a single bind for a multiway join elsewhere.
The planner validates every reachable block. OFFSET 0 alone has no effect. A limit inside
a subquery can stop search there while other branches remain eligible.
Use [`bench --plan-stats --join-search-details`](benchmarks.md#diagnosing-join-search) to identify
the region or barrier that triggered a planning fallback and see which alternative orders survived.

The binder's DPccp search chooses the order and tree shape from footer metadata (row counts, and
each key's domain from the parts' integer ranges capped at their non-NULL rows, else their distinct-count hints).
Binding and join search share these ranges and domains for the same table handle and field within one
statement. They estimate each alias separately using its own filters.
For ordinary grouped aggregates, the row estimator caps the input estimate by the product of known grouping-key
ranges, allowing one NULL value per key. It follows direct projections and earlier grouping keys back to scan fields
and counts aliases of the same field in one scan only once. If a key's integer range is unavailable, the aggregate
keeps the input estimate.
For connected inner joins in flat projection blocks, the cost search accounts for comparisons between columns
from different inputs. Once a subset contains the inputs of an eligible inequality, the search estimates that
half the rows survive. It charges for the payload gathered before the comparison and for the columns still
needed after it, using fixed type widths and 32 bytes for each VARCHAR. This discount is for search cost.
See "Join order and build sides" under Semantics. Within an inner block, equalities on the same bound key form a class.
The search can join two members before visiting a third that connects them in the written predicates. It costs
independent equalities within each subset and keeps the keys needed to enforce them in the chosen tree. A class
compared only with `IS NOT DISTINCT FROM` matches NULLs. An `=` anywhere in the class requires all its members
to be non-NULL. Outer joins bound each block. A join builds on its right input unless that input is estimated
at more than `--build-side-ratio` times its left. The default is `1`. The smaller estimated input is built, and
ties and unknown estimates retain the right input.
An explicit `--build-side-ratio 4` restores the previous threshold. A block of more than 12
relations, or any block under `--join-order greedy`, joins left-deep instead: the relation with the most rows (an
unknown count counts as the most) is probed first, then the connected relation with the smallest estimate joins next.
With a memory limit, DPhyp also considers the batch size when pricing probe windows.
The executor runs every kind as a
hash join: it builds a hash table of the input it builds on before it reads the other input, which then streams through
it in its rows' order.

- An inner join keeps each row's matches in the build input's order; its residual conditions are evaluated in order,
  each on the rows the ones before it kept.
- A semi join keeps each row with a match, once; an anti join each row without one (a NULL key never matches, but on a
  NULL-equal key, `IS NOT DISTINCT FROM`, where it matches a NULL); a
  null-aware anti join (SQL's `NOT IN`) each row without one whose key is not NULL, every row when its build input is
  empty, and none when its build input has a NULL key, though it still reads the other input to its end.
- A left join keeps each row with each of its matches, in the build input's order, and pads a row without one once
  with NULLs of the right input's types (a NULL key included).
- A full join gives a left join's rows, then each build row that no row matched, the NULL-key ones included, padded
  once with NULLs of the left input's types, after the whole probe.
- The residual conditions of a semi, anti or left join decide which candidates (the build rows with a row's key) are
  matches. They are evaluated in the order written, each on the candidates the ones before it passed (NULL counts as
  false), on every candidate of every row, without stopping at a row's first match, so whether an overflow fails the
  query does not depend on the batch size (unless a `LIMIT` above stops the join before it reads every row). The one
  exception gives the same answers and errors: a semi or anti join whose residuals read no column of the build but
  its keys meets only a row's first candidate, since every candidate of the row would give them the same values
  ([ADR 0022](adr/0022-joins-and-query-blocks.md)'s E2c). A row without candidates never meets them: an anti join
  keeps it, a left join pads it. A left join pads a row none of whose candidates passes right after its last
  candidate.
- A one-row join appends the single row of its right input, an aggregate without groups, to every row; any other row
  count is a planner bug, an internal error (exit code 70; [ADR 0041](adr/0041-subqueries-and-decorrelation.md)'s
  decision 23).
- When an inner or a semi join's build holds no row, the other input is never read.

OR factoring, before that classification: in each element of `WHERE` and of an inner `ON`, a conjunct whose root is
an `OR` gives up the conjuncts every one of its branches shares, because `(A AND X) OR (A AND Y)` is `A AND (X OR Y)`
in three-valued logic too. The shared conjuncts are then classified like any other, so a shared equality becomes a
join key — a condition that connects a join graph only through an `OR` is the reason for the rewrite — and a shared
single-relation conjunct reaches its relation's branch, while what is left of the branches stays one conjunct, a
residual when it reads more than one relation. When a branch keeps nothing, the shared conjuncts imply the whole
`OR`, which is then dropped (it is still bound, so a bind error inside it is still an error; a subquery in it is
bound for its errors but planted nowhere, so its own row error never shows: divergence D35). Its limits are
deliberate: one level only, so a branch's own nested `OR` is a conjunct of that branch and is not descended into, a
`NOT` is one opaque conjunct and a plain `BETWEEN` is one conjunct; matching is structural, so `a.k = b.k` in one
branch and `b.k = a.k` in another are not the same conjunct and nothing is shared; every branch must share it, two
of three are not enough; and `HAVING` is not factored. Hoisting a conjunct also changes when it is computed, which
divergence D16 covers.

The same rewrite derives the `IN` lists an `OR` implies ([ADR 0026](adr/0026-join-performance.md)): where every
branch bounds one column to literals — by `=` or by `IN`, with a literal on either side — the union of those literals
holds for every row the `OR` keeps, so `(a = 'X' AND b = 'Y') OR (a = 'Y' AND b = 'X')` also contributes
`a IN ('X', 'Y')` and `b IN ('Y', 'X')`. The derived conjunct is redundant, the `OR` staying where it is, so it
cannot change an answer; what it changes is the plan, since a single-column `IN` reaches that column's scan and its
row-count estimate where an `OR` over two relations is a join residual neither can see. Nothing is derived unless
*every* branch bounds the column: a branch that leaves it free, or bounds it by a range, a `<>`, a `NOT IN` or
another column, derives nothing for it, and literals of different kinds across branches derive nothing (the `IN`
would be a bind error on a query that binds). A single value for every branch is the shared-conjunct case above.
Because a derived conjunct can reach a scan, it takes rows away from the conditions above it, which **narrows**
divergence D16: `i16 * 2 > 1 AND (id = 6 OR id = 11)` used to overflow and now answers, agreeing with DuckDB.

A rule optimizer then rewrites the plan, through both inputs of every `Join` and every input of a `UnionAll` (a
`WHERE` condition is the one thing a rule moves through a `UnionAll`: a limit or a join's key filter above it stays
above it):

- a `WHERE` condition on a `UNION ALL` (a derived table's or a CTE's) goes into each of its blocks, read in the block's
  own columns ([ADR 0036](adr/0036-union-all.md)'s X7a); a condition the binder computes, a `NOT` or an `OR` say, stays
  above the union, though the `IN` list an `OR` implies (above) goes into the blocks. Where the block's select item is a
  constant -- a literal, through the exact widening that casts it to the union's type -- the constant decides the
  condition for the whole block: a block it makes never true is ruled out and never runs, and a condition it makes
  always true is dropped from that block. It decides a comparison or an `[NOT] IN` list whose constants have the item's
  type (numbers by value at any scale, DATE, TIMESTAMP, and VARCHAR by unsigned bytes) and a comparison of two constant
  items; never a DOUBLE or a `LIKE`. Any other condition filters the block's rows on top of the block, above its select
  list (divergence D27). A union left with one block stays a `UnionAll` of one input, and one left with none keeps its
  first block under a `FALSE` filter, which reads nothing. Each reference of a CTE keeps the blocks its own conditions
  leave;
- `Limit` moves below `Project`: a `Project` keeps every row, so the `Limit` copies only the rows it keeps and ends
  up right above a `Sort`, which the executor runs as a top-N (it keeps only `limit + offset` rows while it reads);
- a `GROUP BY` key computed only from other keys, none of them DOUBLE (`GROUP BY x, x + 1`), is dropped from the
  `GroupAggregate` and computed once per group in a `Compute` above it, with a `Project` restoring the output: the
  same groups with fewer keys to hash ([ADR 0018](adr/0018-dependent-group-keys.md)). Not under a `LIMIT` without
  `ORDER BY`, which reads only some groups: every group's keys are computed, so an overflow in any of them still
  fails the query;
- projection pruning: `Scan` reads only the columns that the nodes above it use (none for a bare `COUNT(*)`); each
  input of a `Join` keeps the columns used above it and the join's key and residual columns; a `UnionAll` keeps every
  column, read above it or not, and each of its inputs the columns it gives the union;
- an integer or DATE equality on a grouping key can move below aggregation and through direct-column projections.
  Across compatible equijoin keys, a restriction on a grouped input also restricts the matching input; for a LEFT
  join this inference only goes from the preserved side to the nullable side. Both inputs must be safe to skip
  before inferring a restriction, including any aggregate whose evaluation could overflow. Windows, row limits,
  grouping sets, and computations that may fail remain barriers. New filters over `UNION ALL` use the branch rule
  above, and projection pruning refreshes the columns needed after movement. This avoids building groups that a later key
  condition would discard. Aggregate placement and key pushdown preserve reuse across consumers of a shared
  aggregate, including when those consumers can share an inner partial aggregate after the rewrite. A push
  that skips a union branch or filters out a group whose aggregation could fail takes precedence over reuse;
- `COUNT(*)` alone without `WHERE`, over a table whose row count is known without scanning (every Parquet table),
  becomes `RowCount`, answered from the footers.
- (execution, not a plan rule) an `ORDER BY ... LIMIT` over a table reads first only the columns its `WHERE` and its
  keys use, and the other columns only for the rows of the result, when `LIMIT + OFFSET` is at most half of the row
  groups read ([ADR 0016](adr/0016-late-materialization.md)); `antb1 explain --analyze` shows `late=N columns`.

### EXPLAIN formats

With SQL supplied by `-c` or `-f`, every `antb1 explain` mode accepts `--format text` (the default) or
`--format json`. The workspace shows the text view. Only `--analyze` executes the query.

| Command | Plan | Fields on each JSON node |
| --- | --- | --- |
| `antb1 explain` | Optimized logical plan | `name`, `detail`, optional `notes`, optional `address` with `--addresses`, `inputs` |
| `antb1 explain --physical` | Physical operators | `name`, `detail`, `per_part`, `inputs` |
| `antb1 explain --analyze` | Physical operators with measurements | Physical fields plus `runs`, `rows`, `batches`, `time_ns`, `self_time_ns`, `cpu_time_ns`, `self_cpu_time_ns`, `has_timed_inputs` and `metrics` |

JSON output is one object on stdout. Its `output` string contains the `Output:` line with result names and
types. Start at `plan`, the root node, and follow each node's `inputs` array in order. A leaf has
`"inputs":[]`. The boolean `per_part` identifies operators that run once per part. An analyzed document
also has top-level `time_ns`, `cpu_time_ns`, `rows`, `peak_memory_bytes` and `threads`.
For [errors](#exit-codes), read stderr.
When combining `--format json` with `--trace`, specify `--trace-out` for the trace.

Logical nodes with annotations include a `notes` array of plain strings in display order. A shared
aggregate can have both a sharing note and a placement note. The text renderer adds the spacing
and brackets around each note. Nodes without annotations omit `notes`.

**Change for JSON profile readers.** Previously, a part pipeline's `HashBuild` appeared under the
operator that prepared it. Both physical and analyzed JSON now place it in the corresponding join's
`inputs`, in the same order as the text tree. For `build=left` the build is the first input, and for
`build=right` it follows the probe. A `PeriodLookup` can fuse the probe scan, leaving just the build
in its `inputs` array.

In `metrics`, keys ending in `_ns` measure nanoseconds and keys ending in `_bytes` measure bytes.
Other values are counts. A count whose name already ends in `_ns`, `_bytes` or `_count` gets an extra
`_count` suffix so its key stays distinct from a measurement.

Both `time_ns` and `self_time_ns` measure wall time, including waits.
Every analyzed node includes the boolean `has_timed_inputs`. It is true when the operator's timer
covers at least one input on the same thread. The text view then shows `self`. To compute `self_time_ns`,
the engine subtracts the time spent on those inputs from `time_ns`. Use this value directly in scripts.
Subtracting the times of all displayed children can give a wrong answer because a pipeline can prepare
a build outside the join or run parts on other threads.

`self_cpu_time_ns` measures the user and system CPU time spent on the operator itself, summed over
the calling thread and its workers. A blocked thread consumes no CPU while it waits. Several threads
working at once can consume more CPU time than the elapsed wall time.

`cpu_time_ns` adds the operator's own CPU time to the inclusive CPU times of all its displayed inputs.
This includes each build under its join and each shared producer under its first consumer only.
The top-level CPU time equals the root's `cpu_time_ns`. To break it down by operator, sum
`self_cpu_time_ns` across the tree. The total includes work repeated on a displayed operator, such as a
retried part. It excludes planning, attempts replaced in the displayed plan and work outside the profiled
operators. If a thread clock fails, the affected measurements and totals that depend on them are
`null` in JSON and `n/a` in text.

### Reading a logical plan

In text mode, `antb1 explain` prints the `Output:` line followed by one line per node from the root down.
Each input is the next line, linked by `├─`, or `└─` when it is the last input. Under an
earlier input the gutter is a vertical bar followed by a space; under the last input it is two spaces, so every
input lines up under its parent.
Names that are not plain identifiers are
double-quoted, and bytes outside printable ASCII are written as `\xHH`. A folded constant prints in its operand's
type: against a DECIMAL column with the column's scale (`p <= 12.34`, `d IN (1.25, 5.00)`); a DECIMAL column compared
in DOUBLE shows its conversion (`CAST(p AS DOUBLE) > 10`):

```text
Output: count_star():BIGINT width:HUGEINT
Aggregate COUNT(*), SUM(ResolutionWidth)
└─Filter IsMobile = 1 AND UserAgent >= 2 AND RegionID IS NOT NULL
  └─Scan table=t source=parquet(files=1, rows=10000) columns=[RegionID, UserAgent, ResolutionWidth, IsMobile]
```

```text
Output: RegionID:INTEGER c:BIGINT
Project RegionID, c
└─Limit 10 OFFSET 5
  └─Sort c DESC NULLS LAST, "max(EventTime)" ASC NULLS FIRST
    └─GroupAggregate keys=[RegionID] COUNT(*), MAX(EventTime)
      └─Scan table=t source=parquet(files=1, rows=10000) columns=[EventTime, RegionID]
```

A `Join` line shows its kind (`INNER`, `LEFT`, `SEMI`, `ANTI`, `NULL-AWARE ANTI`, `NULL-AWARE MARK`, `MARK`,
`ONE-ROW` or `FULL`), the input it builds on, its key pairs (`a.k = b.k`, or `a.k IS NOT DISTINCT FROM b.k` for a
NULL-equal one,
OJ5b; `keys=[]` for a nested loop, ADR 0040, which then has its residuals alone) and, when it has any,
its residual conditions; its left input follows, then its right input. A column whose binding the plan records is
shown qualified, as `a.k`. It ends with `carries N of M unread
above` where the join's output holds columns no node above it reads -- its own keys and residual columns, usually,
which its inputs must carry to it and no further (ADR 0026's C8a, and the `cols_dropped` metric below is what a build
did about it). The clause is absent where there are none, and on a plan rendered before `Optimize` has pruned it,
which records no such set:

```text
Join INNER build=right keys=[a.k = b.k] residual=[(a.x < b.y)] carries 2 of 4 unread above
├─Scan table=a source=parquet(files=1, rows=1000) columns=[k, x]
└─Scan table=b source=parquet(files=1, rows=10) columns=[k, y]
```

A `UnionAll` line shows the number of its inputs and its columns, named as the first block names them -- the first
block left, once a condition has ruled blocks out; its inputs follow in written order, linked the same way. A CTE whose
query is
a `UNION ALL`, referenced twice with the same conditions, prints `[shared #1 of 2, ...]` on the highest node the two
references repeat, since [ADR 0030](adr/0030-shared-sub-plans.md) finds the repeat: their `UnionAll` lines when every
condition went into the blocks and a block is left, else the `Filter` above the union (the `FALSE` when no block is
left, or a condition the binder computes). A `SetOperation` line shows the number of its inputs, its
formula over them in written order (`0 UNION 1 UNION 2`, parenthesized where a term nests) and its columns,
named as the first block names them. Use `--physical` to see which repeated results the executor plans to
materialize. Their consumers read a `Scan` marked `source=shared#N`. `N` numbers the retained results
in plan order, starting at 1, so every scan of one result carries the same `N`. A reader of one
lookup value is `source=shared-group-partition#N` with that same `N`. The operators that produce the
retained result are drawn in full under the first of those scans, in the same left-then-right order as
the rest of the plan. Each later scan with that `N` names the source and, under `--analyze`, its own
rows and time, without the subtree.

For an ordinary shared grouped result, a common comparison to a same-type integer, DATE or
DECIMAL literal can appear as a `Filter` in the producer subtree. That filter runs after grouping
and before materializing. The reader filters still appear in the plan.

```text
Output: x:INTEGER n:BIGINT
Project x, n
└─GroupAggregate keys=[x] COUNT(*)
  └─UnionAll inputs=2 columns=[x]
    ├─Compute CAST(x AS INTEGER)
    │ └─Project i16
    │   └─Filter id < 10
    │     └─Scan table=e source=parquet(files=1, rows=12) columns=[id, i16]
    └─Project i32
      └─Scan table=e source=parquet(files=1, rows=12) columns=[i32]
```

A condition on the union goes into its blocks (above). Over three blocks tagged `'small'`, `'large'` and `'wide'`,
`WHERE tag <> 'small' AND x > 5` rules the first block out, drops `tag <> 'small'` from the other two and puts
`x > 5` on top of each, above the cast:

```text
Output: x:BIGINT tag:VARCHAR
Project x, tag
└─UnionAll inputs=2 columns=[i32, "'large'"]
  ├─Filter i32 > 5
  │ └─Compute CAST(i32 AS BIGINT)
  │   └─Project i32, 'large'
  │     └─Scan table=e source=parquet(files=1, rows=12) columns=[i32]
  └─Filter i64 > 5
    └─Project i64, 'wide'
      └─Scan table=e source=parquet(files=1, rows=12) columns=[i64]
```

### `explain --addresses`

`antb1 explain --addresses` adds a private structural address to each logical plan node. JSON stores it
in the `address` field. Text shows `[address=unavailable]` when the node lacks a portable identity or
an unambiguous selector.
Use this flag with logical EXPLAIN only. See [matching nodes across runs](planner-tracing.md#match-a-logical-node-across-runs)
for the corresponding full-detail trace field and duplicate subtree selectors.

### Runtime knobs

Use repeatable `--set name[@selector]=auto|off` options to compare decisions on one binary. The
default, `auto`, runs the usual checks. A local `auto` restores that policy under a global `off`.
A valid local setting takes precedence in either argument order.

| Switch | Where to copy the selector | Commands |
| --- | --- | --- |
| `metadata_count` | `Aggregate` in the input to logical step 5 | `query`, `explain` (including `--physical`, `--addresses` or `--analyze`), `bench` |
| `probe_row_filter` | `Join` in the logical plan selected for execution | `query`, `explain --analyze`, `bench` |
| `shared_subplans` | Global only, no selector | `query`, `explain --analyze`, `bench` |

#### Metadata counts

A single global `COUNT(*)` over a direct scan can read the exact count from table metadata.
Compare the normal plan with the ordinary aggregate on the same table.

```sh
antb1 explain --table t=example.parquet -c "SELECT COUNT(*) FROM t" \
  --trace decisions --trace-plans all --trace-full --trace-out private.jsonl
antb1 explain --table t=example.parquet -c "SELECT COUNT(*) FROM t" --set metadata_count=off
```

The first plan shows `RowCount` when the table supplies an exact count. The second keeps the
aggregate. Column pruning still removes unused scan fields. Use `--analyze` to compare work.
A filter between the aggregate and the scan or a missing exact count leaves the setting unread.

To disable this choice at just one aggregate, open the private trace in the
[viewer](planner-tracing.md#match-a-logical-node-across-runs), select step 5 (`metadata_count`) and
copy the **Aggregate selector from the before tree** into `AGG_SELECTOR`. Include any `~` suffix.
The rewrite can replace the aggregate, and later column pruning can change its ID even with
the rewrite disabled. An address from the final plan can therefore be stale.

```sh
antb1 query --table t=example.parquet -c "SELECT COUNT(*) FROM t" \
  --set "metadata_count@${AGG_SELECTOR}=off" --knobs-strict
```

#### Probe row filters

`probe_row_filter` controls the ordinary row filter a join can attach to its probe scan.
First run `antb1 explain --addresses` with the same query, table registrations and planning options.
Copy the **entire** address of a Join into `JOIN_SELECTOR`, including any `~` suffix. For example,
to disable this filter everywhere except at that join, run

```sh
antb1 explain --analyze -f query.sql --table p=probe.parquet --table d=dim.parquet \
  --set probe_row_filter=off --set "probe_row_filter@${JOIN_SELECTOR}=auto"
```

To disable it only at the selected join, use just `--set "probe_row_filter@${JOIN_SELECTOR}=off"`.
Compare `key_filter` and `key_dropped` on the scan. Part pruning (`key_pruned`), group filters and
additional exact or range filters have independent gates. A part can still be skipped before a reader
opens. The switch leaves choices across potentially failing probe steps alone. It never forces a
sampled filter to run. A combined producer has no single local owner.

#### Shared subplans

`--set shared_subplans=off` makes each reader compute its own result. Use it to compare
[shared materialization](adr/0030-shared-sub-plans.md) with independent execution on the
same optimized tree. A setting on one reader would affect its siblings, so a selector is a
usage error. Check `shared_rows` and `shared_fallbacks` in the two profiles.

```bash
antb1 explain --analyze --table t=example.parquet -f repeated.sql --set shared_subplans=auto
antb1 explain --analyze --table t=example.parquet -f repeated.sql --set shared_subplans=off
```

The logical plan can still identify repeated inputs and protect them during join ordering.
Both policies search for eligible producers. If none qualify, the setting is `unread`, even
when the SQL references a CTE twice. An eligible group counts as `applied` even if an `auto`
attempt later falls back. The deferred dimension join keeps its own checks and retry. To
measure sharing together with `probe_row_filter`, use the
[four-way comparison](sharing-comparison.md).

#### Reading knob diagnostics

With settings, stderr reports each evaluation in decision order. The setting number starts at 1 in
command-line order. Each entry gives the name, scope, decision site, bind attempt, planner trial, run,
outcome and disposition. Run 0 means planning. Execution runs start at 1. Trial 0 is outside a
speculative planner trial. A fresh bind looks up planner selectors again. A retry of the same or a
saved tree keeps its original planning decisions. Only the surviving bind and successful execution
determine the verdict. Discarded attempts stay in the report.

`bench` evaluates each query and try separately. With `--format json`, the `knobs` array shares one
stderr object with any `error` or query `timing_seconds`. Diagnostics omit selectors and values.
Keep addresses and command histories private.

| Outcome | Meaning |
| --- | --- |
| `applied` | The rule or an accepted part consulted the setting. A sampled filter can still decline under `auto`. |
| `unread` | No eligible site consulted the setting. For example, local overrides can cover every eligible occurrence. |
| `unresolved` | The target is absent, stale, uses an unsupported version or names the wrong operator kind. |
| `ambiguous` | A bare ID or its anchor has several occurrences. Copy the full qualified selector. |

By default unused settings produce warnings. Add `--knobs-strict` to withhold normal output and exit
1 if any retained setting was never applied. A failed query keeps its original error. Invalid syntax,
names, values and duplicate settings for one scope are usage errors (exit 2), including different
selectors for the same operator and knob. Omit settings for the normal output and execution policy.

In C++, pass the same strings in `engine::SessionOptions::knobs`, set `knobs_strict` as needed, and
inspect `Session::knob_report()` before the next statement. Its setting index is zero-based.
The C++ `Explain` and `ExplainPhysical` methods evaluate only planner settings. The CLI rejects
execution settings on a non-executing EXPLAIN.
See [ADR 0031](adr/0031-runtime-knobs.md) for the binding and retry rules.

### `explain --physical`

`antb1 explain --physical` prints the physical plan the query would run, without running it: the operator tree
`--analyze` profiles, with none of what a run measures. It takes `--threads`, `--batch-size`, `--memory-limit`,
`--build-side-ratio` and `--join-order`, and cannot be given together with `--analyze`; its errors and exit codes
are those of `antb1 query`.

For repeated aggregates that would save enough input work, the planner checks the estimated fixed-width
result size against the 256 MiB sharing cap when group-count statistics are available. If the initial
estimate exceeds the cap, a filter on a scan can bound combinations of grouping keys. For example, if one
branch of an OR admits four pairs and another admits one pair, their union admits at most five.
Grouping keys from other scans need table-wide bounds, and the refined size allows for output
validity bitmaps. The sharing candidates in each planning stage use one fixed analysis budget.
The planner also considers repeated unions, set operations and projections of a join between a distinct
intersection and a table. Their estimated output must be smaller than the total input and fit the cap.
A finite streaming `LIMIT` keeps its original input plan so it can stop between batches and skip later
union branches. A positive `LIMIT` directly above a sort can still share work because top-N reads its input.
The runtime cap and query memory budget apply to the actual materialized result, including variable-width
columns.

It shows what no logical plan holds, because the physical planner is what decides it:

- part pipelines and the operators that consume them (`PartUnion`, `PartAggregate`, `PartGroupAggregate`,
  `PartGroupingSets`, `PartTopN`), and each hash join split into its `HashJoin` probe and the `HashBuild` drawn
  under that `HashJoin`. The left input is printed first: the `HashBuild` before the probe when the join builds
  on the left, and the probe before the `HashBuild` when it builds on the right. A part pipeline still prepares
  the build on the operator that runs the pipeline. The same ordering applies to `--analyze` and both
  [EXPLAIN formats](#explain-formats). No part pipeline goes through a `UnionAll`,
  so each of its inputs runs its own parts and one thread reads the union (ADR 0036).
- `ParallelDecimalAverage` for a single global `AVG` of a checked decimal arithmetic expression
  over `UNION ALL`. Compute workers can sum and count each batch. The reader merges these partials
  in order and divides once. The profile reports how many batches contributed partials in
  `partial_batches`. When the declared precision and row count can no longer guarantee that every
  prefix sum fits, the reader resumes checked addition in row order.
- a `Scan` that applies predicates of the `Filter` above it while it reads: `, N pushed predicates`
  ([ADR 0020](adr/0020-filter-pushdown.md));
- a `Scan` a dynamic join filter could be applied to ([ADR 0029](adr/0029-dynamic-join-filters.md)):
  `, key filter candidate on <column>` where that filter could reject rows as the scan decodes them, and
  `, part skip candidate on <column>` where it could only rule out a whole part. For a single integer or DATE
  key this depends on whether the table has a filtered decoder for the fields the scan reads.
  For Parquet, every file must support filtered decoding of those fields. For example, files
  can share a DECIMAL type but store it as integers in one file and bytes in another.
  A scan can combine pushed predicates with the key filter. When several joins offer filters, the scan lists their
  columns as `<column> or <column>`, innermost first.
  A join with two ordinary equalities can offer an INTEGER or BIGINT component for early filtering.
  This applies to an INNER or SEMI join that builds its right input and is the only join in the
  probe pipeline. In a chain, only an INNER join above another probe can offer a component.
  A missing component rules out a match. Surviving rows still undergo the full two-key comparison.
  The filter cannot bypass a scalar cardinality check or a predicate that could raise an error.
  A LEFT join that builds its left input and probes a scan directly can also show
  `part skip candidate on <column> or <column>` for two INTEGER or BIGINT equalities without a residual.
  Either column can rule out the part if it is all NULL or its range misses the build's range.

```text
Output: count_star():BIGINT
PartAggregate Aggregate COUNT(*)
└─HashJoin Join INNER build=right keys=[trips.tr_pickup = zones.zn_id] carries 4 of 5 unread above
  ├─Filter trips.tr_row >= 100
  │ └─Scan table=trips source=parquet(files=1, rows=3000) columns=[tr_row, tr_pickup], 1 pushed predicate, key filter candidate on tr_pickup
  └─HashBuild Join INNER build=right keys=[trips.tr_pickup = zones.zn_id] carries 4 of 5 unread above
    └─Scan table=zones source=parquet(files=1, rows=40) columns=[zn_id]
```

**A candidate is not a fact, and the word is load-bearing.** Four of the conditions behind a key filter are not
properties of a plan at all: whether the build really published a filter (it makes one as it finishes, and its keys
may not fit the budget), whether it stayed small enough against the probe for the filter to be worth its cost,
**which layout the build chose** -- an innermost direct join can use a packed comparison when its published
integer keys are contiguous and cover a small share of the scan part's key range. A direct join further up can use
a filter where it covers a small enough share of its own key range to reject nearly every probe row --
and whether a part's statistics exclude every published key. It is also why a scan under several joins names
several columns: which of them a run reads follows from those conditions, so a plan naming one alone would be
read as a claim it cannot make. Everything a plan *can* settle — the join's kind, a key
of a type a build can publish, the chain of nodes down to the scan, and which of the two mechanisms the table
supports — is settled before the line is printed, so a candidate is never offered where no run could attach one.
What a run really did is in `--analyze`'s `key_filter`, `key_dropped` and `key_pruned` metrics below; a candidate
with none of them beside it is a filter the run declined.

### `explain --analyze`

`antb1 explain --analyze` runs the query, drops its rows, and prints the physical plan with what each operator did
([ADR 0015](adr/0015-query-profiles.md)). It takes `--threads`, `--batch-size`, `--memory-limit` and
[`--format text|json`](#explain-formats). Its errors and exit codes are those of `antb1 query`.

- The text starts with the `Output:` line and a `Total:` line (wall time, CPU time, result rows, peak memory, threads).
- Then comes one line per physical operator, root first, linked as EXPLAIN: its name, its logical node's EXPLAIN
  text (without a first word that repeats the name), and in brackets:
  - `rows` and `batches` it returned;
  - its wall `time`, or for an operator of a part pipeline, `parts=N` and its time summed over the parts;
  - `self`, its wall time without the inputs that ran inside it;
  - `cpu`, the CPU time of the displayed subtree, and `self_cpu`, the operator's own CPU time.
    A leaf shows just `cpu` because both values are equal. See [EXPLAIN formats](#explain-formats);
  - its metrics.
- A `Scan` that applies predicates of the `Filter` above it while it reads (filter pushdown,
  [ADR 0020](adr/0020-filter-pushdown.md)) says so after its EXPLAIN text, `, N pushed predicates`; its `rows` are
  then those that passed them. A column such a predicate reads and nothing above the scan does is read and
  compared and never copied into a batch, which the `cols_filter_only` metric of `--analyze` counts.
- A hash join (any `Join` the executor runs) shows two lines, each with the join's EXPLAIN text:
  - `HashJoin`, its probe, where the input it does not build on is read: in that input's part pipeline (per part),
    or over it when it is no part pipeline;
  - `HashBuild`, its build, drawn under its `HashJoin` on the left or the right so that the left input is first.
    The operator running a part pipeline still prepares its build.
    Its input follows it, per part when it is a part pipeline. Its `rows` and `batches` are the rows its
    table holds and the table's chunks, and its time includes that of the builds its input probes, which come first.
    The rows it holds are those without a NULL in a key that compares `=` (a NULL-equal key's NULLs are held, as
    values), except for a join that emits the build rows which did not match (below), whose build keeps the rows
    with one too. When consecutive set operands share a completed lookup, only the `HashBuild` that
    prepared it records those rows, batches and table metrics. Each later `HashBuild` increments
    `reused_lookup_build` each time it takes the existing table, columns and scan filter.
- Metrics:
  - `parts`, `skipped` (by statistics);
  - `composite_filter_tested` and `composite_filter_rejected` count eligible rows tested by a hashed join's
    two-integer-key Bloom filter and the definite misses it skipped. `composite_filter_bypassed_batches`
    counts batches that had a filter but did not use it. The probe samples selected hashes across the batch.
    A build of up to 1,048,576 rows can reserve at most 2 MiB for this filter. The `speculative_build`
    trace records `insertions`, the number of hashes added after skipping duplicates where profitable.
    On an allocation failure,
    a query that reserved filter memory retries without composite filters or speculative probe lookahead;
  - a two-key join can also supply a scan with an exact bitmap of one component. This is a fallback
    when the scan has no other row filter. The probe must have at least 16,777,216 rows in the
    parts left after pruning. The build is limited to 8,388,608 rows and one sixteenth of that
    probe count. Once all builds are ready, the pipeline tries eligible joins from the innermost
    out and stops at the first successful bitmap. The bitmap uses at most 4 MiB, must leave at
    least half the memory budget free and requires distinct values to occupy at most one eighth
    of the range. Each part samples up to 128 probe keys and uses the bitmap only when more than
    half miss. When another predicate already requires filtered decoding, the scan samples
    the first batch without reopening the part. If the sample declines and no other predicate
    uses the key, the reader copies it only for selected rows and can skip it for empty batches.
    The scan records bitmap use under `key_filter` and `key_dropped`;
  - of a dynamic join filter on a `Scan`, where this scan is the probe side of a hash join whose build published
    one ([ADR 0029](adr/0029-dynamic-join-filters.md)): `key_filter` (1 where the scan applies the filter row by
    row), `key_dropped` (the rows it rejected, which the scan's own `rows` no longer counts) and `key_pruned` (the
    parts ruled out whole, because the build published no key their key column spans — those parts are not read at
    all, so they contribute no time and no rows). These appear beside `N pushed predicates` where a scan has both:
    it applies their conjunction, so `key_dropped` counts only rows still selected when the key filter
    rejects them. `key_exact_filter` is 1 when the scan
    applies a later join's exact membership filter. `key_exact_dropped` counts rows it clears from the current
    selection. On large scans with the same probe and memory limits as the two-key fallback,
    a later inner join can supply an exact bitmap alongside the primary join filter on a different column.
    The build must use a direct index on an ordinary `INTEGER` or `BIGINT` equality, with more
    than 65,536 indexed rows and at least eight slots per row. The bitmap uses at most 512 KiB.
    It leaves part pruning and existing small key lists unchanged. When fewer than one eighth
    of the rows remain selected in a batch of at least 64 rows, Bloom and exact bitmap
    filters check only the selected rows. For a NULL-free `INTEGER` or `BIGINT` batch with at least
    1,024 rows and at least half the rows selected, Bloom samples adjacent keys. If at least half
    the sampled pairs are equal, it counts runs in the first 2,048 rows (or the whole batch
    if shorter). When those rows average at least two per run, it hashes and checks each run
    of equal keys once. A possible match preserves the existing selection for the entire run.
    A definite miss clears it.
  - of a scan with pushed predicates ([ADR 0020](adr/0020-filter-pushdown.md)): `cols_filter_only`, the columns
    read so that a predicate can be applied to them and that no batch carries, because nothing above the scan
    reads them; and `dict_pieces`, how many (column, piece) pairs had a VARCHAR predicate asked once per distinct
    value of the column chunk's dictionary rather than once per row. `dict_pieces` appears only where a predicate
    is on a VARCHAR column, and a 0 there means the chunk's encoding did not allow it. Neither is visible in a
    result, which is why both are reported: a scan that stops doing either answers exactly the same;
  - `reused_membership_build` on a `PartGroupAggregate` counts how often its input semi join
    acquired the enclosing join's hash table for membership tests. This includes a `LEFT JOIN`
    that preserves the outer rows of a correlated `COUNT`. The profile shows
    the shared build once under the enclosing join. A skipped probe records no reuse.
  - `reused_build_rows` on a `PartGroupAggregate` counts rows grouped directly from an enclosing
    inner join's hash table. This skips a second scan of the same table when an inner lookup
    retained complete groups on the same integer key. The lookup keys must be unique at run time
    and the build must retain all the required columns. Grouping must safely skip unmatched groups,
    and an order-independent scalar aggregate must consume the join, optionally through projections
    and filters. A larger batch can exceed the size limit of a VARCHAR array, so reuse requires
    fixed-width retained columns, group results and intermediate expressions. A projection that
    repeats a VARCHAR literal also keeps the original scan. The engine keeps the parallel scan
    for builds over 1,048,576 rows, under memory pressure or on a memory retry.
  - `raw_parts` counts accepted GROUP BY parts that sent rows directly to the final partitions. `raw_rows`
    counts those rows and `local_rows` counts rows grouped within the part. For an exact SUM with two integer
    or date keys, the `group_tasks` choice `route_pairs` means the sample found little reduction within or
    across parts. Each subsequent task can route two parts directly. `raw_parts` counts each nonempty
    part separately. Periodic checks for duplicates contribute to `local_rows`. For two integer keys feeding
    `GroupedFullJoinCounts`, batches with few duplicates can send packed key pairs directly to the final
    partitions. Those partitions remove duplicates across both paths before the join counts matches.
    Each input samples its first eighth of accepted parts, rounded up and including empty parts.
    If at least half the selected rows in a nonempty sample took the direct path, each partition
    estimates its final size from the distinct groups merged so far. `merge_presized_partitions`
    counts partitions that grew their key storage or hash slots in advance. The partitions share
    the space below the memory pressure threshold. A refused reservation leaves normal growth available.
  - On a part pipeline feeding a pure `INTERSECT DISTINCT` or a left-associated `EXCEPT DISTINCT`,
    `local_distinct_rows_removed` counts duplicates removed by the part workers. `local_distinct_parts_bypassed` counts
    nonempty parts forwarded without deduplication. Both counters cover parts accepted by the consumer, counting
    each part once across retries.
  - `narrow_scan_parts` and `wide_scan_parts` count accepted parts in parallel grouped aggregation when it
    adjusts scan lookahead. The narrow target requests one outstanding part per worker and the wide target
    requests four. Memory pressure may reduce the actual number of outstanding parts.
  - `dense_tuple_slots` counts the accumulators reused across batches when a rollup indexes a single integer
    SUM or AVG directly by lookup tuple ID. Each batch updates its accumulator without routing rows to merge lanes.
    `decode_root` includes combining the accumulators before restoring the labels of matched groups.
  - For a semi join that builds its key set from grouped sums, `--trace decisions` reports
    `ordered_sum_candidate` when the planner detects potentially ordered keys. In the profile,
    `ordered_sum` counts successful scans that grouped equal runs and merged
    their boundaries. `ordered_sum_fallback` counts attempts that restarted with ordinary hash grouping.
  - For multi-part grouped aggregation, `group_sample_rows` and `group_sample_local_groups` count the rows and local
    groups from the per-part sample. `group_sample_groups` counts its groups after merging, or zero when
    the sample is rejected before that count. `group_parts_per_task` and `group_task_backlog` report the part and
    backlog limits while reusing a local group table. `group_task_downgrades` counts transitions to per-part
    grouping when reuse removes too few duplicates, direct routing encounters many duplicates or memory
    pressure rises. `group_task_retries` counts transitions that replay from the first unmerged
    part following a memory or capacity refusal.
  - `part_time` (the part tasks' time, summed);
  - `DeferredDimensionJoin` shows a guarded plan that fetches dimension attributes after joining grouped
    branches on an integer key. Its final `HashBuild` reports `dimension_check`, the time spent verifying the keys.
    `dimension_key_index` reports the temporary space for the string uniqueness index and its column pointers.
    With a finite Top-N over projected sort keys, the guard can also verify the sorted result for ties
    through one row beyond the limit. `dimension_verified` counts completed runs of the guarded plan.
    `dimension_fallbacks` counts retries
    with the original plan, which appears as a second input when executed. Inside the guarded plan,
    grouped branches that differ only by an integer or DATE equality on a retained key can share
    one aggregate. Each reader filters the materialized groups for its own value. For a DOUBLE
    SUM over a single partial SUM, two readers can share a fact scan while keeping separate
    accumulation states, as in `SharedGroupPartitions` below. The `single_split` layout
    requests fixed-key tables that read each selection directly from the shared batch.
    `single_local_parts` counts parts processed this way once across both readers. The guarded
    input reports `shared_rows` for a completed shared build. Its `shared_fallbacks` counter
    includes retries that keep the deferred lookup and run the per-value aggregates independently.
  - `SharedGroupPartitions` shows grouped readers sharing a fact scan and lookup join.
    For DOUBLE sums, each `source=shared-group-partition#N` reader receives the groups from its own
    accumulation state. Exact aggregates under a guarded Top-N can share a grouped result that retains
    the lookup value in its grouping keys. Each reader filters `source=shared#N` for its own value.
    The guard checks for ties in the returned sort keys and at the limit boundary before returning rows.
    `split_scan_parts` counts each fact part processed by a shared producer once.
    The producer's `local_rows` and `local_groups` include both accumulation states.
    `split_rows_0` and `split_rows_1` count joined rows routed to the first and second aggregate
    states in reader order. These counters are summed across producers. `shared_fallbacks` records
    a retry with the independent aggregates.
  - `grouped_lookup_rows` counts matches handed directly from a small, unique lookup build to a
    grouped producer. The producer uses a selection over the probe's existing columns and gathers
    only its BIGINT grouping key from the build. A deferred dimension join can use this path for
    a computed DOUBLE `SUM` when the join key is also BIGINT and the expression needs no other
    build columns. Only matched rows reach the expression. For a direct BIGINT lookup,
    `one_pass_lookup_rows` counts matches whose key and selection bit were produced during the probe.
    `selected_quotient_batches` counts batches where `Compute` evaluates a DECIMAL expression
    divided by a constant directly on selected rows. Each aggregate reader intersects its own
    filter with the lookup selection, preserving matches whose expression evaluates to NULL.
  - `GroupedFullJoinCounts` looks up the smaller set of grouped integer keys in the other side's
    index for each partition. `group_lookup_rows` counts keys submitted for lookup, including
    misses and keys containing NULL. Each partition contributes the smaller of its two group
    counts. `packed_lookup_rows` counts the subset handled directly from matching one- or
    two-column packed keys. This avoids building Arrow batches and lookup IDs. Keys with any
    NULL cannot match. Counting NULLs on the indexed side can still read every stored key,
    even when the other side is empty and the partition contributes zero lookups.
  - on the query's root, `shared` is time spent preparing shared sub-plans and `shared_rows` is
    the number of rows retained when sharing succeeds. The producer's operators are profiled as
    well and printed under the first `source=shared#N` scan; their rows and time are their own, not
    part of that scan's. If a shared result exceeds the 256 MiB cap, the query budget refuses a
    reservation, or preparation fails, antb1 releases the shared results and producer working
    memory before opening the original plan. In that case, `shared_fallbacks` counts the retry and
    the profile shows that original plan in place of the shared one, including when the shared plan
    is nested under another operator, with `shared` and `shared_fallbacks` on the replacement.
  - `wait` (for parts);
  - `merge`, `lanes_tail` (merging after the last part), `build` (output rows), `outer`;
  - `sort`, `groups`, and `sample_parts`, `heavy_keys`, `heavy_groups` of a two-level aggregation;
  - For a `Window` that builds local buckets, `bucket_prepare` measures elapsed time spent hashing
    partition keys and distributing row references, including attempts that run out of memory.
    `parallel_bucket_chunks` counts the input ranges prepared in parallel for successful layouts.
    A range can cover several input batches or part of a single batch.
  - For a routed rank window or a parallel nested rollup, `work_active`, `work_largest` and
    `work_mean` report the number of nonempty ranges and their largest and mean sizes before
    assigning spare workers. Sizes count rows for ranking and root groups for rollups. Each
    metric keeps its maximum across scheduling decisions. The `work_split` trace records the
    predicted largest task and the number of proposed extra tasks even when the schedule stays
    unchanged. For rollups the prediction includes the common sampling phase before
    the remaining groups are divided among workers.
  - For a routed `Window`, `rank_bucket_splits` counts splits between complete partitions.
    `rank_fill_tasks` counts tasks filling the initial row references in parallel.
    `rank_extra_runs` counts additional sort runs within the remaining ranges. `rank_merge`
    measures elapsed merge time, `rank_merge_buffer` records peak merge buffer size and
    `rank_merge_fallbacks` counts refusals of optional scratch.
  - `PartGroupingSets` records `derive` for time spent deriving coarser sets. `colocated_sets` counts sets
    completed inside their root buckets. `direct_sets` counts sets that split root groups across destination
    buckets for a single merge. `set_batches` counts batches of derived sets. A memory limit can require
    multiple batches. `subtotal_lanes` is the maximum number of tasks assigned to each active bucket
    in a batch. Independent subtotals can use spare workers when few buckets hold input groups.
    For a nested rollup, `parallel_rollup_buckets` counts the nonempty buckets scheduled together
    to build the first subtotal. `chained_sets` counts subtotals built from another subtotal within the batch.
    `rollup_sample_groups` records the largest subtotal sample result and `rollup_first_groups`
    records the complete first subtotal size in the largest root bucket. `rollup_extra_tasks`
    counts additional ranges admitted after sampling. `rollup_split` and `rollup_combine`
    measure the range and recombination phases within `derive`. `rollup_split_fallbacks`
    counts memory refusals and retries on the original schedule. `rollup_build_waves`
    counts groups of output tasks submitted together for a routed rollup.
    [ADR 0038](adr/0038-grouping-sets.md)
  - a `HashJoin`'s `find` (looking up the keys; none where a join keeps every row or none without looking: a one-row
    join, an anti join over a build without rows, a null-aware anti join over an empty build input or one with a NULL
    key, and an anti join on its left input over a build with no key at all, whose probe is never opened), `gather` (the
    rows' columns: the build columns an inner or a left join gathers, and the probe rows it takes on its other path than
    1:1; the columns of the candidates that residuals read; a one-row join's values, which its build makes once),
    `residual`, `pairs` (a join with residuals: the candidate pairs they met, on every path of an inner join too, one
    per probe row with candidates for a semi or anti join whose residuals read no build column but its keys, [ADR
    0022](adr/0022-joins-and-query-blocks.md)'s E2c).
    With unique build keys, an inner join or a left join without residuals reports the number of
    probe rows in its windows as `window_rows`. An inner join's `window_matched` counts how many
    of those rows found a match. A fully matched window keeps the probe columns in place.
    A window with misses can mask them or compact the matching rows
    ([ADR 0026](adr/0026-join-performance.md)).
    `reused_key_rows` counts matches where the probe array also supplies the build key. For an
    inner join on a single integer `=` condition with no residuals, this includes fully matched
    and compacted windows. With duplicate build keys, each matching pair counts once, even
    when several pairs share a probe row.
  - When only probe columns are needed above a right-built inner join on a single `=` condition,
    a unique direct lookup can keep a probe window in place if at least half the rows match.
    `probe_mask_rows` counts matches in those windows, including full windows returned without
    a selection.
    The match bitmap also marks valid build keys. `probe_compact_rows` counts matches copied
    from sparser windows of the same lookup. A row excluded by an earlier selection counts as a miss.
  - When a dictionary ID covers the full key of an `INTERSECT DISTINCT`, a unique direct
    lookup can emit just the matching IDs. `set_id_rows` counts IDs emitted by that join
    before the part removes duplicates. Different lookup keys can produce the same ID.
  - a `FULL JOIN` or a right-built `LEFT JOIN` with unique build keys and only equality conditions can probe
    a batch alongside its already materialized successors. Each batch in the wave contains at least 512 rows
    and fits one output batch. A left join finishes its wave before returning its first batch, so a subsequent
    eligible join can probe the same wave in parallel.
    A finite `LIMIT` that can stop the probe early keeps the join on one batch at a time. A join feeding a
    blocking operator such as an aggregate can still probe in parallel because that operator drains its input.
    Workers look up keys, record matches and gather output. The join returns batches in probe order
    and a full join emits unmatched build rows after all probes finish. If speculative work causes an
    out-of-memory failure, the session retries with serial probing, including when no explicit query
    memory limit is set.
    `parallel_probe_batches` counts batches returned by the parallel path.
    Its `find` and `gather` timings sum worker durations, which can overlap.
    For a full join, `ready_probe_wait` measures time the consumer spends retrieving parallel
    probe results in order.
    For two such left joins with unique builds and keys drawn from the original probe, a filter that
    requires either build's coalesced integer quantity to be positive can run before payload gathering.
    `quantity_filter_rows` and `quantity_filter_kept` count rows tested and kept in parallel waves.
    `quantity_filter_find` times the second build lookup used by the filter.
    When both joins probe integer grouping keys and the grouped input is a right-built anti join,
    the anti join may use both prepared builds to reject rows before its own lookup and grouping.
    This applies to groups with no aggregate calls or only exact sums whose types rule out overflow.
    `early_quantity_tested` and `early_quantity_kept` count the rows tested and kept by this check.
    `early_quantity_bypassed_parts` counts parts where a short sample kept at least half the rows
    and the early filter was disabled for that part. `early_quantity_filter` sums worker durations
    for sampling and filtering;
  - a `HashBuild`'s `finish` includes `key_filter_build` and `table_build`, plus column setup and
    any one-row join values. `key_filter_build` sums time spent preparing the probe scan's key
    filter, including attempts to build an exact bitmap for a single key or a component of a
    composite key. An ordinary serial join skips this work when its probe cannot use the
    filter. For example, a join or predicates pushed into a grouped scan can block the
    filter. In that case the timer is absent and the trace records `no_consumer`.
    For a direct `UNION ALL` probe, eligible branch scans can instead read the bounds
    of the finished integer index. The trace then records `direct_range` and the
    Bloom filter timer is still absent. A hashed build has no such bounds.
    The `key_scan` trace marks these branch decisions with `union_probe=1` and reports the
    remapped scan column. If a branch used dense range filtering and the query runs out of
    memory, the session first retries with plain decoding (`disable_union_range_filter`).
    The scan can still skip disjoint parts. If the query still needs memory and skipping
    a Bloom filter freed budget, the session restores it (`restore_unused_key_filter`) while keeping other
    optimizations available. Empty builds and filters that would not fit do not trigger this retry.
    `table_build` measures construction of the join table from its parts.
    The JSON durations have the suffix `_ns`.
    `hashed_bitmap_bytes` in JSON reports the size of an exact bitmap used in place of Bloom
    bits for the innermost hashed inner join. The scan tests membership by integer offset and
    still uses the build's bounds for part pruning. This requires an ordinary `INTEGER` or
    `BIGINT` equality, at least 16,777,216 probe rows after part pruning and a build that
    passes the usual Bloom gates. The inclusive key span must exceed 32 slots per build
    row. Bitmaps up to 4 MiB allow at most 1,024 slots per row. Larger bitmaps allow at
    most 64 slots per row and use at most 96 MiB. Builds with up to 65,536 keys also keep
    their sorted list for part pruning. The bitmap, any list and the estimated size of
    the finished hash table must leave at least half the query budget free so the probe
    can run in parallel. Wider spans, tight budgets and unsafe predicates keep the ordinary
    Bloom path. If a run using this bitmap runs out of memory after any unused filters
    have been restored, the session retries with
    Bloom in its place (`disable_hashed_bitmap`), keeping other choices such as range-only
    filters. A further memory failure can still trigger `disable_speculation`.
    `range_only_filter` counts builds that reused their key bounds for part pruning and skipped
    Bloom filter construction. An ordinary inner join with one integer or date key can do this
    when it has a single probe scan, the build exceeds the 65,536-key publication limit and its
    row count exceeds one sixteenth of the scan's exact row count. The usual size and memory
    limits for filter publication still apply. The saved memory can let a later build retain
    optional exact keys. If a query with a memory limit then runs out of space, the session
    retries the same plan with ordinary Bloom filters before changing the join order.
  - `null_keys` (rows with a NULL in a key that compares `=`, which no key's range holds and no
    lookup returns; a join that emits the build rows which did not match keeps their rows apart from the table it
    indexes, since such a row is unmatched by definition), `unique` (1: no key repeats), `proven_unique`
    (1 when the build skipped duplicate detection because the join uses both grouping keys),
    `packed_integer_pair` (1 when the directory stores both integer keys in one 64-bit word), `direct` (1: the table
    indexes its one integer key by value, ADR 0022) and `cols_dropped` (columns of its input it did not have to hold,
    because nothing above the join reads them: ADR 0026's C8a, and 0 for a build that holds them all);
  - `emitted` counts the build rows a `RightJoin` returns after probing. A semi join returns marked
    rows. An anti or full join returns unmarked rows followed by the retained NULL-key rows.
    A `HashJoin` that emits its own unmatched build rows reports the same count. `emit_wall`
    measures elapsed time preparing and returning those batches. Serial gathers contribute to
    `gather`, while `gather_range_work` sums worker time across parallel batches.
  - A full `HashJoin` that emits its own unmatched rows can gather the keyed batches in parallel
    after the last probe. `parallel_emit_batches` counts those batches. The consumer returns them
    in the same order and with the same boundaries as serial execution, then returns the NULL-key
    batches. If the parallel gather runs out of memory, the consumer resumes serially at the
    first batch it has yet to return.
- The counts do not depend on the number of threads, except under a `LIMIT` (it stops parts that already started,
  and how many depends on the threads) and after a part ran out of memory next to others (it runs again alone). The
  times do depend on the threads.
- With `--format json`, errors are JSON objects, as with `antb1 query --format json`.
- `--format json` prints the same as one object, times in nanoseconds and memory in bytes.

```text
Output: RegionID:INTEGER c:BIGINT
Total: time=52.243ms cpu=39.390ms rows=3 peak_memory=2.94 MB threads=4
Project RegionID, c  [rows=3 batches=1 time=50.255ms self=0.017ms cpu=39.390ms self_cpu=0.016ms]
└─TopN Sort c DESC NULLS LAST, RegionID ASC NULLS LAST Limit 3  [rows=3 batches=1 time=50.238ms self=0.679ms
  cpu=39.374ms self_cpu=0.643ms sort=0.406ms]
  └─PartGroupAggregate GroupAggregate keys=[RegionID] COUNT(*) top-N per partition keep=3  [rows=96 batches=32
    time=49.559ms cpu=38.731ms self_cpu=32.295ms parts=11 skipped=0 part_time=37.740ms wait=13.795ms
    lanes_tail=14.926ms build=8.250ms groups=4357 local_groups=4854 local_path=16.833ms local_rows=5064
    narrow_scan_parts=1 wide_scan_parts=10]
    └─Filter IsMobile = 1  [rows=5064 batches=11 parts=11 time=24.072ms (summed over parts) self=0.108ms
      cpu=6.436ms self_cpu=0.095ms]
      └─Scan table=t source=parquet(files=4, rows=10000) columns=[RegionID, IsMobile], 1 pushed predicate
        [rows=5064 batches=11 parts=11 time=23.964ms (summed over parts) cpu=6.341ms cols_filter_only=1]
```

## Types

| Parquet column | Arrow type as read | Engine type | Notes |
| --- | --- | --- | --- |
| INT32 annotated INT(16, signed) | int16 | SMALLINT | |
| INT32 | int32 | INTEGER | |
| INT64 | int64 | BIGINT | |
| INT32 annotated INT(16, unsigned) | uint16 | USMALLINT | read as DATE with `--clickbench` (EventDate) or `--column-type COL=DATE` |
| INT32 annotated DATE | date32 | DATE | |
| FLOAT | float | DOUBLE | widened exactly on read; `WHERE` compares like DuckDB (see Binding), results are DOUBLE (divergence D11) |
| DOUBLE | double | DOUBLE | |
| BYTE_ARRAY, unannotated | binary | VARCHAR | compared byte-wise |
| BYTE_ARRAY annotated STRING (UTF8) | utf8 | VARCHAR | same engine representation as unannotated |
| DECIMAL(p, s), p ≤ 38 (stored as INT32, INT64, FIXED_LEN_BYTE_ARRAY or BYTE_ARRAY) | decimal64(p, s) at p ≤ 18 and decimal128(p, s) above it ([ADR 0021](adr/0021-decimal-semantics.md)'s decimal64 item); every storage width an ARROW:schema may give is converted exactly on read | DECIMAL(p,s) | the exact unscaled value with scale s (Semantics); a DECIMAL(38, 0) column is DECIMAL(38,0), no longer HUGEINT ([ADR 0021](adr/0021-decimal-semantics.md) rule 2) |
| DECIMAL(p, s), p > 38 | – | unsupported | |
| – | decimal128(38, 0) | HUGEINT | only computed: the result type of integer SUM, and of integer literals beyond BIGINT |
| – | timestamp[us] | TIMESTAMP | only computed (`toDateTime`, `date_trunc`) or a literal; a Parquet timestamp column is unsupported |
| anything else | – | unsupported | `antb1 schema` shows `unsupported(<type>)`; a query that uses the column is rejected |

A column whose logical type does not fit its physical type (a STRING annotation on an INT32 column, say) is
unsupported: the file registers, and a query that reads the column exits 4. Arrow 26 drops such an annotation, and the
column's converted type with it (apache/arrow GH-50910), so the column would read as its physical type (an INT32
DECIMAL(9,2) as its unscaled integers, a DATE as day numbers) where DuckDB reads it by the converted type; Arrow 25
refused the file (exit code 3). A schema nested deeper than 100 levels is an I/O error when the file is registered
(GH-51238), and so is a column chunk of a compression codec that Parquet does not define, when a scan reads it
(GH-53518).

`--column-type COL=DATE` reinterprets a USMALLINT or INTEGER column as days since 1970-01-01; `--clickbench` is a
shortcut for `EventDate`. Both apply to every table (registered or opened with `FROM 'path'`) that has a column with
that name, matched ASCII case-insensitively like every column name (all columns it matches must be readable as DATE),
and tables without the column are left unchanged. The test oracle handles `FROM 'path'` differently (divergence D2
below).

## Semantics

The semantics follow DuckDB 2.0.0 ([ADR 0004](adr/0004-types-null-overflow-semantics.md)). The migration updates
numeric conversions, DECIMAL result types, division-by-zero errors and regular-expression replacement validation.
The existing supported SQL subset remains the scope: arbitrary-precision BIGNUM and additional DuckDB grammar
are not prerequisites for using the 2.0 oracle. Intentional differences are registered below.

- Identifiers: table and column names match ASCII case-insensitively, quoted identifiers included (as in DuckDB).
  Registering two tables whose names differ only in case is a usage error (exit code 2). A name that matches two
  columns differing only in case is a bind error.
- Literals: comparisons of a column with a literal are folded exactly at bind time, never through a lossy cast
  ([Binding](#binding)), except that a DECIMAL compares with a number DuckDB types as DOUBLE in DOUBLE, as DuckDB
  does. A literal outside the column type's range turns the comparison into constant true or false for non-NULL
  values; NULL values still compare as NULL. A decimal literal compared with an integer column becomes an
  equivalent integer comparison: `c > 1.5` becomes `c >= 2`, and `c = 1.5` is never true.
- WHERE: the comparisons are evaluated with Arrow's comparison kernels (a DECIMAL against a DECIMAL of another scale
  or an integer exactly by its unscaled values, against a DOUBLE after DuckDB's conversion) and combined with Kleene
  AND; a row passes
  only when every comparison is true, so a comparison that is NULL rejects it. `OR` and `NOT` follow SQL's
  three-valued logic too (`NULL OR TRUE` is true, `NOT NULL` is NULL); a comparison folded to always or never true
  is still NULL for a NULL operand there, so `NOT (smallint_col = 1.5)` rejects NULL and keeps every other row.
  `x IS NULL` and `x IS NOT NULL` ([ADR 0037](adr/0037-tpcds-roadmap.md)'s NL4) are never NULL: true or false for
  any value `x`, an expression too (`x + 1 IS NULL`), so `NOT (x IS NOT NULL)` keeps the rows where `x` is NULL. They
  are named as DuckDB names them (`(x IS NULL)`); EXPLAIN shows `x IS NULL` and, for a `WHERE` conjunct, `x IS NOT
  NULL`. Above a `LEFT JOIN`, `IS NULL` on a column of the null-supplying side keeps the rows the join pads, and
  above a `FULL JOIN` on a column of either side. A
  condition as the operand (`(a = 1) IS NULL`, a chained comparison) is unsupported.
  `x IS DISTINCT FROM y` and `x IS NOT DISTINCT FROM y` ([ADR 0037](adr/0037-tpcds-roadmap.md)'s OJ5b) are never NULL
  either: NULL is not distinct from NULL and is distinct from every value, and two values compare as `=` compares them
  (a DECIMAL with a DECIMAL of another scale or an integer by value, with a DOUBLE in DOUBLE), except that a DOUBLE NaN
  is not distinct from NaN and `-0.0` not from `0.0`, as in DuckDB (divergence D10 is `=`'s). Either side may be an
  expression or the `NULL` literal, but not both constants. Against `NULL` it is `IS [NOT] NULL`; against a value `c`,
  `x IS NOT DISTINCT FROM c` is `x = c AND x IS NOT NULL` and `x IS DISTINCT FROM c` is `x <> c OR x IS NULL`, so a
  `WHERE` conjunct `x IS NOT DISTINCT FROM c` filters, and is pushed to the scan, as `x = c` is. They are named as
  DuckDB names them, NOT folded in (`NOT (a IS DISTINCT FROM b)` is `(a IS NOT DISTINCT FROM b)`); EXPLAIN shows two
  columns' `a IS DISTINCT FROM b`. The type pairs `=` refuses are refused alike (DATE with TIMESTAMP, a FLOAT column).
- BETWEEN: `a BETWEEN lo AND hi` is `lo <= a AND a <= hi` in three-valued logic, both bounds inclusive: a range with
  `lo > hi` matches nothing, and a NULL operand (or a NULL bound column) makes it NULL, which rejects the row;
  `a NOT BETWEEN lo AND hi` is its negation, so it rejects that row too.
  An argument of `AND` or `OR` is computed only for the rows the earlier ones leave undecided (`x > 100 OR x * x > 0`
  never computes `x * x` where `x > 100`), as DuckDB does for the same order (divergence D16).
  VARCHAR compares byte-wise and DATE chronologically. A predicate folded to never-true reads no data at all.
- IN: `c IN (v1, v2, ...)` is `c = v1 OR c = v2 OR ...` with Kleene logic, and `c NOT IN (...)` its negation, so a NULL
  value rejects the row for both. Each value is typed and folded exactly like `c = v` ([Binding](#binding)), a
  constant integer expression (`c IN (10, 10 + 1)`) as the literal of its value; a value
  that no column value can equal (out of the column type's range, or not an integer for an integer column) is dropped,
  and without values `IN` is `FALSE` and `NOT IN` is `IS NOT NULL`. DuckDB gives the list one type: when a number in it
  types as DOUBLE (an exponent, or a decimal of more than 38 digits), every number is read as a double, so an integer
  column compares with the nearest doubles (divergence D7) and a FLOAT column in DOUBLE (`f IN (0.1, 1e0)` does not
  match the FLOAT `0.1`, while `f IN (0.1, 2)` does). A DECIMAL column then compares in DOUBLE with every value, each
  converted as DuckDB converts it (a decimal literal as its DECIMAL, a HUGEINT literal through DuckDB's 128-bit
  formula), and an integer outside -2^127 to 2^128 - 1 makes its list DOUBLE too. NaN is not equal to NaN, as for `=`
  (divergence D10).
- LIKE: `%` matches any sequence of characters (none included), `_` exactly one character, and every other byte
  itself; the match is case-sensitive and there is no escape character (`\` is a literal byte), as in DuckDB. A
  character is a UTF-8 sequence; in bytes that are not UTF-8 (which DuckDB refuses to read as VARCHAR) each byte is
  one character. `NOT LIKE` is the negation; a NULL value rejects the row for both. A pattern of only `%` folds:
  `LIKE` to `IS NOT NULL`, `NOT LIKE` to `FALSE`. Patterns without `_` are matched by their literal segments (a
  prefix, a suffix and substrings in order), the others by backtracking.
- COUNT: `COUNT(*)` counts rows; `COUNT(col)` counts non-NULL values; `COUNT(DISTINCT col)` counts distinct non-NULL
  values, with DOUBLE `-0.0` equal to `0.0` and every NaN one value (as DuckDB groups them) and VARCHAR by bytes. All
  return BIGINT, 0 over no values.
- SUM: over integer columns it accumulates in 128 bits and returns HUGEINT (decimal128(38, 0)), exactly like
  DuckDB, so it never overflows or wraps; Arrow's 64-bit `sum` kernel is never used. A result outside HUGEINT's
  range is an execution error (divergence D9); no column is HUGEINT, so only a `SUM` of a HUGEINT expression (one
  with an integer literal beyond BIGINT) or arithmetic on a `SUM` can reach it. Every group's result is checked
  before the first row comes out, so a `LIMIT` that reads only some groups still fails the query, on any number of
  threads (likewise for DECIMAL).
  Over DOUBLE it returns DOUBLE: it adds each row group's values (of each group), then the row group sums in order
  (the same for any number of threads; see Execution below). DOUBLE `AVG` sums the same way.
- AVG: over integer columns the sum accumulates exactly in 128 bits and is divided by the count once at the end, as
  DuckDB divides it ([ADR 0037](adr/0037-tpcds-roadmap.md)'s AG1): a SMALLINT's sum in double, any other integer's as
  a long double divided by the count in long double, then rounded to DOUBLE, so the result is DuckDB's to the bit on
  each platform (past 2^53 it can differ from the correctly rounded mean, and between platforms). Over DOUBLE it
  returns DOUBLE. Over DATE and TIMESTAMP it averages the microseconds (a DATE's midnight; its infinities as the
  TIMESTAMP ones, summed as their int64 values as DuckDB sums them, so that with finite values they give a large
  finite TIMESTAMP; a DATE beyond the TIMESTAMP range an error) in 128 bits and returns a TIMESTAMP, rounded as DuckDB
  rounds: the quotient truncated, one more when twice the remainder exceeds the count (a positive average to the
  nearest microsecond with halves down, a negative one toward zero).
- MIN and MAX: return the input type; VARCHAR compares byte-wise and DATE chronologically. They use Arrow's
  `min_max` kernel, over only the selected rows under `WHERE` (divergence D10 for NaN).
- The variance family ([ADR 0037](adr/0037-tpcds-roadmap.md)'s AG2): `STDDEV_SAMP`, `STDDEV_POP`, `VAR_SAMP` and
  `VAR_POP`, with DuckDB's aliases `STDDEV` (of `STDDEV_SAMP`) and `VARIANCE` (of `VAR_SAMP`), of any number column.
  They return DOUBLE, computed as DuckDB computes them: each value cast to DOUBLE as DuckDB casts it (a DECIMAL by
  [ADR 0021](adr/0021-decimal-semantics.md) rule 8), a running count, mean and sum of squared deviations updated per
  value, partial states combined by Chan's formula. The sample forms are NULL over at most one value, the population
  forms NULL over none and 0 over one. Non-finite results propagate as NaN or infinity, as in DuckDB 2.0;
  they do not fail the query. Partial means combine with a fused multiply-add. The result depends on
  the order of the additions, which differs
  between the engines in parallel runs, so the oracle compares it with the DOUBLE tolerance; antb1 merges in part
  order, so its result is the same for any number of threads. `DISTINCT` is unsupported (exit code 4), and a
  non-number is a bind error. Named as written (`stddev(x)`).
- NULL: aggregates skip NULLs. Over zero input rows `COUNT` returns 0 and every other aggregate returns NULL.
  A predicate that evaluates to NULL rejects the row.
- GROUP BY: one row per distinct combination of the keys; the aggregates of a group are exactly those of the same
  rows without `GROUP BY`. NULL is a key value (all NULLs form one group). A DOUBLE key groups `-0.0` with `0.0` and
  every NaN together, as DuckDB does, and the group shows the key as first seen. Over zero input rows there is no
  group, so no row. Groups come in no particular order (deterministic in antb1, not the order of first appearance),
  and the tests compare grouped results without regard to order; with `LIMIT` any groups are a right answer.
- SELECT DISTINCT ([ADR 0037](adr/0037-tpcds-roadmap.md)'s AG3): the distinct rows of the select list, in any block (a
  derived table, a CTE, a `UNION ALL` block, a subquery), compared as `GROUP BY` compares keys: NULL is a value,
  `-0.0` equals `0.0` and every NaN is one value. It applies after `WHERE`, `GROUP BY`, `HAVING` and the select list,
  and before `ORDER BY`, `LIMIT` and `OFFSET`; over a grouped block it removes repeated rows of the groups. Every item
  counts, a repeated one too (`SELECT DISTINCT a, a` gives two columns). `ORDER BY` takes a select item: a position,
  an alias, or an item written again; any other value is unsupported (exit code 4), since DuckDB orders such a query
  by a value of each distinct row that depends on the order of the rows. `DISTINCT ON (...)` is unsupported.
- Arithmetic: integer `+`, `-`, `*` and unary `-` compute in the result type, and an overflow fails the query with an
  execution error (exit code 1), as in DuckDB; HUGEINT (a `SUM` result) stays within -(10^38 - 1) to 10^38 - 1
  (divergence D9). `/` divides in DOUBLE: `x / 0` is `inf` or `-inf` and `0 / 0` NaN. `//` truncates toward zero
  and `%` takes the sign of the dividend (`-7 // 2` is -3, `-7 % 2` is -1); both fail for a zero divisor, and
  the type's minimum divided by -1 overflows. On DOUBLE, `//` divides (an error for a zero divisor) and `%` is
  `fmod` (NaN for a zero divisor); DECIMAL modulo computed in DOUBLE still rejects zero. NULL operands give NULL.
  An expression is computed only for the rows that `WHERE` keeps.
  The integer expression rewrites follow DuckDB 2.0's order: children are simplified before their
  parent, and children created by a parent rewrite are revisited. Constants in a chain of `+` or `*`
  of one integer type move to the front and fold where their evaluation succeeds; an overflowing
  constant stays computed. `x + 0`, `x - 0`, `x * 1` and `x // 1` become `x`; `x * 0` becomes
  `constant_or_null(0, x)`, retaining NULL propagation. A zero divisor raises an execution error.
  Consequently `x + 1 + -1` becomes `x`, but `x + 2147483647 + 1` fails for an INTEGER x because
  its regrouped constant overflows. A comparison's widening cast no longer lets its constants move
  before that rewrite. In a global signed-integer SUM, `SUM(x + c)` then becomes
  `SUM(x) + c * COUNT(x)` in HUGEINT, except in a correlated aggregate whose keys prevent that rewrite.
  Comparisons move constants across integer addition, subtraction and exact multiplication after
  simplifying their operand. A narrowing column cast is retained because it can fail; widening
  integer casts, including USMALLINT to INTEGER, may be removed when the constant fits exactly.
  SMALLINT, USMALLINT and INTEGER casts to DOUBLE are lossless and permit the same simplification.
  Integer/DECIMAL casts remain where DuckDB's reverse cast is not invertible. An equality whose
  moved constant cannot fit becomes FALSE (NULL for a NULL operand); an inequality against an
  impossible product becomes TRUE with the same NULL propagation. `IS [NOT] DISTINCT FROM` does
  not use those decisions. A NOT rewrites its child comparison first, then negates its result.
  A BETWEEN binds all three values in their common type and simplifies each comparison separately.
  Only integer literal arithmetic is folded by antb1; other constant functions keep divergence D33.
  Divergences D14, D16, D32 and D34 cover remaining differences in which expressions are evaluated.
- Timestamps: microseconds since 1970-01-01 00:00:00, without a time zone, printed as DuckDB prints them
  (`2013-07-15 14:00:00`, a fraction without trailing zeros, `0001-12-31 (BC) 23:59:59` before year 1).
  `toDateTime` fails the query when `t * 1000` overflows its type or the time is outside DuckDB's TIMESTAMP range,
  `290309-12-22 (BC) 00:00:00` to `294247-01-10 04:00:54.775807`, as in DuckDB. `EXTRACT` gives the civil field
  (the year astronomically: 1 BC is 0; `week` and `isoyear` are ISO 8601's; `dow` counts from Sunday = 0,
  `isodow` from Monday = 1; `millisecond` and `microsecond` include the seconds; `epoch` is the seconds since 1970;
  `decade` is the year / 10, `century` and `millennium` count from year 1 = 1 and go down from -1 before it) and
  `date_trunc` rounds down (`decade` to `millennium` truncate the year toward zero, as DuckDB does: 2013 is 2000
  for both century and millennium; `isoyear` gives the Monday of ISO week 1; before 1970 too:
  `date_trunc('minute', toDateTime(-61))` is `1969-12-31 23:58:00`), in 64-bit calendar arithmetic over the whole
  range; weeks start on Monday. A DATE is the timestamp of its midnight; `date_trunc` of a DATE whose result is
  outside the TIMESTAMP range fails the query, and of an infinite DATE is infinite, where `EXTRACT` is NULL.
  TIMESTAMP values sort, group and aggregate (`MIN`, `MAX`, `COUNT`, `COUNT(DISTINCT)`) like integers.
- Strings: `strlen` counts bytes, while `substring` counts codepoints, as DuckDB counts them for each (so
  `substring('Привет', 1, 2)` is two letters of four bytes where `strlen` of them is 4).
  A byte that is no UTF-8
  continuation byte starts a codepoint, and a continuation byte belongs to the codepoint before it;
  the first byte of a value always starts one, even when it is a continuation byte, so no byte ever
  falls outside every codepoint and a window covering the value returns it whole (divergence D15,
  since an unannotated Parquet `BYTE_ARRAY` is a VARCHAR here and may hold any bytes). `substring`'s
  window is one rule: a negative start counts from the end (`-1` is the last codepoint), a negative length extends
  the window backwards from the start, and the window is clipped to the value, so a start past the end or a window
  that closes before it opens gives the empty string. NULL in any argument gives NULL. Written without a length the
  window does **not** reach the end of the value: DuckDB defaults the length to 4294967295, which shows only at the
  bottom of the start's range, where `substring(x, -4294967296)` loses the last codepoint and
  `substring(x, -4294967295)` keeps the value whole. A start or a length outside
  [-4294967296, 4294967295] fails the query when it runs (exit code 1), with DuckDB's own message, one per side of
  each bound.
  `regexp_replace` replaces the first match only, with RE2 in UTF-8 mode as DuckDB
  runs it (`.` matches one character but no newline); in the replacement `\0` is the match, `\1` to `\9` its groups
  and `\\` a backslash. A replacement RE2 rejects (a group the pattern does not have, a lone or unknown backslash)
  fails the query (exit code 1), even when the pattern matches no text; an invalid pattern also fails. NULL gives
  NULL. Bytes that are not UTF-8 are divergence D15. It evaluates the pattern once per distinct
  value of a batch (values repeat within a batch), which only changes the speed.
- CASE: the first branch whose condition is true (a NULL condition is not) gives the value, else `ELSE`, else NULL.
  As in DuckDB, a condition is computed only for the rows no earlier branch took and a value only for the rows its
  branch answers, so `CASE WHEN x < 100 THEN x * 1000 END` never overflows on the other rows.
- HAVING: its conditions filter the rows of the aggregation (the groups, or the one row of an aggregate query
  without `GROUP BY`, which it may filter out) before `ORDER BY`, `LIMIT` and `OFFSET`, with the NULL, folding and
  operator rules of `WHERE`: a NULL aggregate (`SUM` of only NULLs) or NULL key rejects the row. As in DuckDB, the
  conjuncts without a subquery filter the groups first, those with one next, and the select list and `ORDER BY` are
  computed last, only over the groups that pass (D16 names where DuckDB computes more or less).
- ORDER BY: rows in the order of the first key, ties broken by the next ones. `ASC` is the default; NULLs come last
  unless `NULLS FIRST` is written, for `ASC` and `DESC` alike (DuckDB's default). VARCHAR orders by bytes, DATE
  chronologically, and DOUBLE with `-0.0` equal to `0.0` and NaN above every number (equal to NaN), as in DuckDB.
  Rows with equal keys come in no particular order (antb1 keeps their input order); the tests accept any order of
  tied rows, and any of the tied rows at the edges of a `LIMIT`/`OFFSET` window.
- LIMIT and OFFSET: `OFFSET m` skips the first `m` rows, then `LIMIT n` keeps at most `n`. With `ORDER BY` that is a
  window of the order. Without it, the first rows in file and row group order: the scan stops as soon as the window
  is out. `LIMIT 0` returns no row, also for an aggregate. Without `ORDER BY` a projection returns its rows in file
  order too, but SQL does not promise an order, and the tests compare such results without regard to order (with
  `LIMIT` or `OFFSET`, any rows of the full answer are right).
- UNION ALL: every row of the first block, then of the next block, and so on, duplicates and NULLs kept, each
  block's rows in its own order; the same on any number of threads. A block runs only once the one before it has
  ended, and a `LIMIT` met without `ORDER BY` stops before the blocks it does not need, which never run -- so their
  errors are never reported (divergence D26). Nor are those of a block a `WHERE` condition on the union rules out by
  its constants, in both engines; a block it does not rule out runs, and fails where DuckDB's plan may not run it
  (divergence D27). A cast below the union is an exact widening and never fails.
- UNION: each distinct row of its operands once, in no particular order, compared as `GROUP BY` keys. It reads every
  block in full, in written order, before it returns a row, so a `LIMIT` above it saves no block, and the first
  failing block in written order fails the query (D30). Its memory holds the distinct rows, charged to the memory
  limit; nothing spills (ADR 0039).
- INTERSECT: each distinct row of its left operand that every other operand holds; INTERSECT ALL: min(m, n) copies
  of a row its operands hold m and n times, each copy with its normalized value (`-0.0` as `0.0`, every NaN as one).
  Both read every operand in full, in written order, even after one turns out empty (D31). The membership table
  holds distinct rows from the left operand. Later operands only look them up. For a pure `INTERSECT DISTINCT`,
  a part worker can remove duplicates from any operand using the complete set key. It keeps each key's first
  original row. Small parts pass through directly. Larger parts pass through if the sampled keys show little
  repetition or the worker runs short of memory.
- EXCEPT: each distinct row of its left operand that no other operand holds; EXCEPT ALL: max(m - n - ..., 0) copies of
  a row its operands hold m, n, ... times, each copy with its normalized value. Both read every operand in full, in
  written order, the left one first even when it is empty (D30); only the left operand's distinct rows are held.
- VARCHAR: values are raw bytes. Unannotated BYTE_ARRAY columns (as in ClickBench) are VARCHAR and are never
  validated as UTF-8.
- DECIMAL: a DECIMAL(p,s) value is an exact integer of at most p digits, the unscaled value, times 10^-s ([ADR
  0021](adr/0021-decimal-semantics.md)). Comparisons with numbers (`=`, `<>`, `<`, `IN`, `BETWEEN`), `ORDER BY`, `GROUP
  BY`, `COUNT(DISTINCT)`, `MIN` and `MAX` use the unscaled value; `MIN` and `MAX` keep DECIMAL(p,s), `COUNT` is BIGINT.
  A DECIMAL compares with a DECIMAL of another precision or scale and with an integer exactly by value (the side with
  the smaller scale scaled up, never rounded, at any number of digits), and with a DOUBLE (a column, an expression, a
  number DuckDB types as DOUBLE) in DOUBLE after the conversion below. `+`, `-` and `*` compute exactly in their
  result type (Binding): an operand of `+` or `-` with a smaller scale is first rescaled to it, and a value that does
  not fit fails the query with DuckDB's conversion error (`Casting value "..." to type DECIMAL(38,10) failed: value is
  out of range! when casting from source column d`, or `Could not cast value ... to DECIMAL(...)` for an integer); a
  result beyond the width, which only a width capped to 18 or 38 can reach, fails with DuckDB's overflow error
  (`Overflow in addition of DECIMAL(18) (a + b). You might want to add an explicit cast to a bigger decimal.`, likewise
  `subtract` and `multiplication`). Both are execution errors (exit code 1). As in DuckDB, the left operand is computed
  and rescaled before the right one, then the operation; with several failing rows the error can name another row than
  DuckDB's (divergence D19). `SUM` of a DECIMAL(p,s) is an exact DECIMAL(38,s): the same for any number of threads, NULL
  over no values, and a sum beyond 38 digits is an execution error in both engines (D18 is resolved). `AVG` is DOUBLE,
  computed as DuckDB
  computes it: the exact sum, as a `long double` from its two 64-bit halves, divided by the count times 10^s (in
  `double` for a width up to 4), so it agrees with DuckDB to the bit on each platform, even where that is not the
  correctly rounded mean. `%` computes in its result type, both operands rescaled to its scale; it takes the dividend's
  sign and fails for a zero divisor. A scaled DECIMAL becomes DOUBLE or FLOAT with DuckDB 2.0's
  correctly rounded conversion: direct division when the unscaled value and power of ten fit the
  floating-point precision, otherwise conversion of the exact decimal text. Scale zero retains
  DuckDB's integer conversion, including its 128-bit formula. Thus `9007199254740993.5` becomes
  `9007199254740994` as DOUBLE. `/` follows IEEE division (`inf`, `-inf` or NaN for a zero divisor);
  `//` divides but fails for zero. `%` beyond 38 digits uses `fmod` and still fails for zero unless
  an operand is already DOUBLE, in which case it returns NaN. A `CASE` casts each value to its DECIMAL type as DuckDB
  casts
  (Binding): rescaled, rounded half away from zero where the scale shrinks, an integer times 10^s, and a value that
  does not fit fails with DuckDB's conversion error on the rows that take it. Not supported (exit code 4): a `BETWEEN`
  that mixes a DOUBLE value with DECIMAL values that antb1 would compare exactly ([Grammar](#grammar)), and a string
  literal as a value of a DECIMAL `CASE`. A DECIMAL against a VARCHAR, DATE or TIMESTAMP operand that is no literal is
  a bind error, as for any number (divergence D4). A scan that reads a DECIMAL column applies no predicate itself, so
  every `WHERE` condition of that scan is evaluated by the `Filter` (`explain --analyze` shows no pushed predicate),
  and a condition on a DECIMAL column skips no row group ([ADR 0021](adr/0021-decimal-semantics.md)).
- Join order and build sides. The default `cost` and explicit `dphyp` search the logical plan after unnesting,
  where joins from different query blocks can participate in the same search.
  With `--join-order dpccp`, the binder chooses the order and tree shape estimated to carry the
  fewest rows between joins, using dynamic programming over the subsets the join conditions connect
  ([ADR 0026](adr/0026-join-performance.md), C5). The tree need not be a chain: two groups of relations may be
  reduced separately and then joined, which is often much cheaper for a schema whose dimensions hang off one large
  table. The cost counts the rows each join produces and the rows it has to hold to produce them; it does not count
  the scans, which every order pays alike. A block of more than 12 relations keeps ADR 0022's older rule, the
  largest relation probing and the smallest join next, which `--join-order greedy` also selects for any block.
- The estimates behind that order account for the conjuncts routed to each relation, from the row counts, minimums,
  maximums and null counts in the Parquet footers, with a documented default factor for every condition the footers
  cannot measure. An equality narrows by the larger of its two columns' distinct-value estimates. A path that
  already equates the columns within the subset supplies that constraint once. For independent equalities between
  the same two relations, the largest divisor represents their composite key. A join builds its hash table on its
  right input and probes with its left; it
  builds on the left instead when the right is estimated at more than `--build-side-ratio` times it (default 1; `1`
  initially builds on the smaller estimated side). The ratio changes the plan, and a relation of unknown size
  is probed. Initial estimates use footer statistics. In a fact-led join chain, the binder may read a small
  dimension's keys selected by up to eight integer equalities to refine a close decision or account for a
  wider dimension key domain. It reuses the keys across matching filters and estimates overlap once per
  fact table and key column for each selection.
  At the default build ratio, a grouped query whose residual predicates all need the final lookup
  can use this estimate for that join alone. The optimizer favors building the lookup when its
  estimated key domain covers its row count, the intermediate is estimated at least twice as large,
  and probing from the intermediate offers more scan parts. The key domain only informs costing.
  Duplicate keys still produce every matching pair. The rule requires an order-independent result
  grouping and, for a slice, ordering by all grouping keys. With a memory limit the original build
  remains available for retry.
  For a single residual disjunction on this lookup, the optimizer can compute the leading
  lookup-only predicates once per build row. It stores their nullable Boolean result when this
  lets the build drop a payload column. Predicates must be safe even on unmatched rows. Eligible
  operands are direct columns and substrings of a column with constant INTEGER positions and
  lengths. The optimizer skips this computation when statistics show the join keys have
  disjoint ranges. A true result skips the remaining terms, while false and NULL still evaluate
  them in order. If precomputation runs out of memory under a limit, the engine retries the
  lookup build with the full predicate on matched pairs before trying the original build.
  When an inner join matches every column of an `INTERSECT DISTINCT` on equal types, the binder caps its
  estimated rows at the other input's estimate. Filters can preserve this guarantee, including computed
  conditions. Partial keys, computed replacements for keys and `INTERSECT ALL` have no such guarantee.
  Plain `explain` can perform this read and prints `build=left|right` on every join.
- What the order does **not** account for: a build whose one integer key is dense enough is probed by an array
  indexed by the key rather than by a hash table, which is about twenty times faster per probe, and reducing that
  side's rows without reducing its key's range makes the key sparser. The order does not read the layout, so a plan
  that carries fewer rows can still be slower; what keeps the two from fighting is that the array is laid out far
  past the density it needs to beat a hash, up to 32 slots a row -- the memory of 4 bytes a slot, bounded at an
  eighth of `--memory-limit`, is all a sparser one costs ([ADR 0026](adr/0026-join-performance.md)). A query near its
  limit is hashed rather than failed, so the limit changes how a join is laid out, never its answer; `explain
  --analyze` prints `direct=1` on a build the array serves.
- A semi join of an uncorrelated `IN` or `= ANY` conjunct or a correlated `EXISTS`, and an anti join of a
  correlated `NOT EXISTS`, build on the side they
  preserve -- the outer one -- when the subquery's side is estimated at more than the same ratio times it
  ([ADR 0026](adr/0026-join-performance.md)): such a subquery over a large table otherwise builds the whole of that
  table to probe it with far fewer rows. The estimate reads through a dependent join to its outer side, so the outer
  of two correlated subqueries at one level chooses a side as the inner one does. Such a join emits the rows of the
  side it builds on, so it ends its probe's pipeline rather than sitting inside one, and `explain` shows it as
  `RightJoin` with its probe and its build beneath; whatever is above it runs on one thread. The rows it returns are
  the rows the other direction returns, in the build's order rather than the probe's; neither order is specified
  without `ORDER BY`. An anti join returns the rows a semi join over the same condition drops, the rows whose key is
  NULL among them, so the two partition the side they preserve. A plan whose probe side is not a chain of streaming
  nodes over a scan -- a sorted or aggregated subquery, say -- keeps building on its right input, since there is no
  pipeline for the join to be the sink of. This fallback is resolved before planning its consumers, so they can
  retain their part pipelines. A probe scan whose row groups the statistics all prune does take this
  plan, and returns the whole preserved side for `NOT EXISTS` and no row for `EXISTS`. A keyed
  `LEFT JOIN` can also build on its preserved input when the right input is estimated at more
  than twice its size and exceeds `--build-side-ratio`. When the optimizer moves selective inner
  joins onto the preserved input, it repeats this comparison after the last move. It emits passing pairs during the
  right-input probe, then emits each unmatched left row with NULLs for the right columns.
  It uses a right build when a streaming `LIMIT` can stop the join early or the right input
  has no part pipeline, with one exception. For correlated `COUNT(*)` and `COUNT(column)`,
  the semi join below the grouping can reuse the preserved input's hash table. This avoids
  reading the outer input twice and still gives zero to rows with no match. The optimizer
  keeps the original build direction under `LIMIT`, `OFFSET` and windows. It also keeps the
  right build when the join must retain a VARCHAR or a consumer computes or projects a string
  literal. A widening DECIMAL cast must be safe for the stored values so that switching
  the build cannot change the first cast error. The planner uses key filters on both inputs
  to estimate the number of groups, compares the outer payload with the grouped keys and
  counts, and checks the estimated hash table against the memory limit before switching.
  An uncorrelated `EXISTS` or `NOT EXISTS`, a `NOT IN`, a keyless `LEFT JOIN`
  and a `FULL JOIN` build on their right input.
- Execution: the row groups of a query run on `--threads` threads (default: the hardware threads).
  `--batch-size N` sets the maximum rows per execution batch, from 1 through 1,048,576 (default: 65,536).
  Larger batches can reduce per-batch work and increase peak memory. Row group results are combined in file and
  row group order, so a result is deterministic for any number of threads. A DOUBLE `SUM` or `AVG` adds up every row group
  (per group with `GROUP BY`), then adds the row group sums in order. Rounding can make this differ from one
  running sum or from DuckDB. The batch size can affect plan choice, which can change floating-point addition
  order. The order of the groups of a `GROUP BY` follows a hash of their keys and the row groups, the same for
  any number of threads.
- Memory: a query may hold at most `--memory-limit` bytes (default: 80% of physical memory, as DuckDB's
  `memory_limit`; sizes such as `4GB`, `512MiB` or `50%`): the data it reads and computes and its results. A query
  that needs more fails with a `memory` error (exit code 1), never with a crash; under pressure it reads fewer row
  groups at a time, down to one, and a row group that runs out of memory next to others is read again alone.

## Output formats

For plans and profiles, see [EXPLAIN formats](#explain-formats).

`antb1 query --format table|csv|json` (default `table`). Every format renders values with the same canonical
formatter:

- integers (HUGEINT included) exactly; DECIMAL(p,s) as DuckDB prints it, with exactly s digits after the point and a
  leading `0` only when p > s (`17.00`, `-0.25`; DECIMAL(3,3) `.500`); DOUBLE as the shortest round-trip form
  (`nan`, `inf`, `-inf` for non-finite values); DATE as `YYYY-MM-DD`, and like DuckDB outside years 1 to 9999:
  `YYYY-MM-DD (BC)` before year 1, more year digits after 9999, `infinity` and `-infinity` for DuckDB's sentinel
  day numbers; VARCHAR as its raw bytes;
- NULL as `NULL` in `table`, an empty field in `csv` and `null` in `json`;
- `csv` has a header row and RFC 4180 quoting, with LF line endings; `json` is an array of objects (a name that
  repeats, as two stars can make it, repeats as a key, as in DuckDB's CLI), where numbers are
  JSON numbers except HUGEINT, DECIMAL and non-finite doubles, which are strings (exactness), and every byte of
  ill-formed
  UTF-8 in strings (RFC 3629, so also overlong forms, surrogates and code points above U+10FFFF) is written as the
  text `\xHH` with lowercase hex digits, so the output is always valid UTF-8; `table` and `csv` write the raw bytes.

`--timing` prints the elapsed seconds in fixed-point notation (for example `0.003620`) as the last line on stderr.

## Exit codes

| Code | Meaning | Examples |
| --- | --- | --- |
| 0 | success | |
| 1 | query error: syntax, bind, execution or memory error | `SELECT COUNT(*) FORM t`; `FROM t semi` (a word that is never a table alias); an unknown table or column; `SUM` of a VARCHAR column; a `SUM`, or arithmetic on a `SUM`, outside HUGEINT's range; an invalid `regexp_replace` pattern; `UNION ALL` blocks of different column counts; a scalar subquery that returns more than one row; an aggregate in a subquery's `WHERE` that belongs to the subquery's own block (`WHERE clause cannot contain aggregates!`), and one of an enclosing block whose subquery stands in its `GROUP BY` or an aggregate's argument; a query that needs more memory than `--memory-limit`; a worker thread the operating system refuses to start |
| 2 | usage error | unknown option, conflicting SQL sources, missing SQL when interactive entry is unavailable, `tui` without a usable terminal, a malformed `--table`, `--column-type` or `--memory-limit`, a column that `--column-type` cannot read as DATE, a table name registered twice |
| 3 | I/O error | a missing or unreadable file; not a Parquet file; schemas that differ; a glob that matches nothing; a schema nested deeper than 100 levels; a column chunk of a compression codec Parquet does not define |
| 4 | unsupported: valid-looking SQL outside the supported subset | `row_number() OVER ()`; `IS TRUE`; an unknown function; `SELECT 1e3`; `SUM(DISTINCT ...)`; `CAST(a AS FLOAT)`; a string literal as a DECIMAL `CASE` value; a column of an unsupported type; `FROM a RIGHT JOIN b ON a.k = b.k`; `FROM t semi JOIN u ON ...`; `a IN (SELECT ...)` outside a top-level `AND` conjunct; `EXISTS (SELECT ...)` and `(SELECT ...)` outside a condition of `WHERE`, of an inner `ON` or of `HAVING` and outside the select items, `GROUP BY` keys, aggregate arguments and `ORDER BY` of a block (`EXISTS` there only in a `CASE WHEN`), so in `LIMIT`, in a `LEFT JOIN`'s `ON` and in a `ROLLUP`, `CUBE` or `GROUPING SETS` element; `SUM((SELECT ...))`, an aggregate of subquery values alone; an `IN` over the aggregate of a correlated subquery; a correlated `(SELECT ...)` above a global aggregation that reads a FROM column of that block; an aggregate of a more distant enclosing block's columns inside a subquery, and any aggregate in the `WHERE` or `ON` of a derived table or a CTE body within such a subquery; more than 256 relations; `UNION` without `ALL`; `ORDER BY` on a `UNION ALL`; a `UNION ALL` of INTEGER and VARCHAR values ([ADR 0036](adr/0036-union-all.md)) |
| 70 | internal error: anything else, which is a bug | an uncaught exception; an Arrow `NotImplemented` or type error without SQL context; a one-row join whose right input is not one row |
| 130 | interrupted | Ctrl+C in the interactive workspace |

Exit code 4 is used only for errors that the parser, the binder or the physical planner marks as unsupported
(`SqlErrorDetail` kind `kUnsupported`). Any other `NotImplemented` or type error from Arrow maps to 70, so a
missing feature can never hide an internal bug ([ADR 0005](adr/0005-error-boundary.md)).

Errors go to stderr as `antb1: <kind> error: <message>`, followed by the line, column and a caret marker when the
error has a source position. With `--format json` the error is one JSON object on stderr instead (command-line syntax
errors such as an unknown option are always reported as plain text by CLI11):

```json
{"error":{"kind":"bind","message":"table 'nope' does not exist","offset":21,"length":4,"line":1,"column":22}}
```

The kinds are `parse`, `unsupported`, `bind`, `io`, `execution`, `memory`, `internal` and, for command-line errors (exit
code 2), `usage`. Strings in the error object (and in the `antb1 bench` report) are escaped like `--format json`
values, so it is valid UTF-8 whatever bytes the SQL holds.

## Divergences from DuckDB

Every intentional difference from DuckDB is registered here, with the way the tests handle it. The oracle tests
compare against DuckDB, so an unregistered difference is a bug.

| ID | Area | antb1 | DuckDB | How tests handle it |
| --- | --- | --- | --- | --- |
| D1 | Files with different schemas | a table (or a `FROM '<glob>'`) whose files have different Parquet schemas is an I/O error, exit code 3: `schema of '<file>' differs from '<first file>'` | `read_parquet` over the same files reads them and answers | an `onlyif antb1` record in `tests/slt/cases/basic/errors.slt`; `integration.ParquetErrors.*` (mismatched and mixed schemas); the CLI golden `io_schema_mismatch`; every table in `tests/slt/tables.txt` has a single schema |
| D2 | Column-type overrides | `--clickbench` and `--column-type COL=DATE` apply to every table with that column, including tables opened with `FROM '<path>'` | the oracle applies `make_date(EventDate)` only to the named tables with the `clickbench` option in `tests/slt/tables.txt`; `FROM '<path>'` reads the raw integers | the runner rejects a table list where some tables with an `EventDate` column have the option and others do not; the random generator reads no overridden column in a query with a `FROM '<path>'` item, a join's included; `.slt` records read `EventDate` only through table names |
| D3 | Literal types | a string literal compared with a numeric or DECIMAL column is a bind error, and so is one as the probe of an `IN` subquery over numbers or DECIMALs (`'1' IN (SELECT i FROM t)`, ADR 0041's SQ7b) | casts the string to the column's or the set's type | `onlyif antb1` records in `tests/slt/cases/basic/bind_errors.slt` and `tests/slt/cases/subqueries/in_forms.slt`; the query generator writes numbers for numeric and DECIMAL columns and sets |
| D4 | Literal types | a number or a `DATE` literal (also written as a cast) compared with a VARCHAR column is a bind error, and so is a number (a DECIMAL too) compared with a VARCHAR, DATE or TIMESTAMP operand that is no literal | casts the column's values at run time (a conversion error unless every value converts); with `=`, `<>` and `IN` it casts a VARCHAR operand to the number, and a number against a DATE or TIMESTAMP operand fails only when a row is compared | as D3, and in `tests/slt/cases/where/cast_date.slt`; `plan.Expressions/BindErrorTest` pins the operand errors (`h = s`, `h = dt`, `h = toDateTime(i64)`); the generator writes strings for VARCHAR columns and compares a DECIMAL column only with columns of numbers |
| D5 | Date and timestamp literals | a date must be written exactly `YYYY-MM-DD` (also in a cast to DATE), a timestamp exactly as in the literal table (two-digit fields, one space or `T`, hours 00 to 23) | also accepts `2013-7-1`, surrounding spaces and a time of day for a DATE, and single-digit fields, spaces and `24:00:00` for a TIMESTAMP | as D4; the generator writes `YYYY-MM-DD` and `YYYY-MM-DD HH:MM:SS` |
| D7 | DOUBLE literals and BIGINT | a number that DuckDB types as DOUBLE (an exponent, or a decimal of more than 38 digits) is rounded to the nearest double like in DuckDB, then compared exactly with the integer column; in an `IN` list with such a number every value is rounded to the nearest double, a decimal literal too, and an integer outside -2^127 to 2^128 - 1 does not make the list DOUBLE | converts BIGINT (and HUGEINT) values to DOUBLE for the comparison, so values beyond 2^53 compare rounded: `i64 >= 9223372036854775808e0` holds for `9223372036854775807`; in a DOUBLE `IN` list a decimal literal converts as its DECIMAL (`9007199254740993.5` becomes 2^53), and an integer outside -2^127 to 2^128 - 1 is DOUBLE as well | the `.slt` records with such literals avoid BIGINT values beyond 2^53 (`tests/slt/cases/where/folding.slt`); `plan.ApproximateNumbers/FoldThroughBinderTest.*` and `plan.BinderTest.In` pin antb1's folding; the generator writes no exponents for integer columns |
| D8 | Result names | an aggregate's argument is quoted when it is not a plain identifier or is a reserved word; an unaliased select item that holds a subquery is named by antb1's own text of the item, `(SELECT MIN(zn_id) FROM zones)` (ADR 0041's decision 11) | also quotes non-reserved keywords (`sum("year")`); names such an item by its own deparse, functions lower-case among other differences | the tests compare values and types, not names; the CLI golden `query_select_value_names` pins antb1's |
| D9 | HUGEINT range | HUGEINT is decimal128(38, 0): a `SUM`, or arithmetic on a `SUM`, outside -(10^38 - 1) to 10^38 - 1 is an execution error (exit code 1). An integer SUM over BIGINT or smaller types cannot reach it | HUGEINT holds -(2^127 - 1) to 2^127 - 1 | no column is HUGEINT (a DECIMAL(38, 0) column is DECIMAL); `exec.AggregateStateTest.HugeIntSumIsCheckedAgainstTheRange` checks the error |
| D10 | NaN | MIN and MAX ignore NaN like Arrow's `min_max`, whatever the batch and file boundaries: they return NaN only when every selected non-NULL value is NaN (so only MAX over NaN and other values differs from DuckDB). Arrow's comparison kernels follow IEEE 754: NaN compares unequal to everything, so `d > 1` and `d >= 1` are false for NaN (and `NOT (d > 1)` true: a `NOT` over an ordered comparison stays one), and `d IN (...)` never matches it; `IS [NOT] DISTINCT FROM` follows DuckDB instead (NaN is not distinct from NaN) | orders NaN above every other value and equal to itself: MIN and MAX return NaN when it is the extreme, `d > 1` is true for NaN | the fixtures contain no NaN (fixturegen builds doubles from integer ratios), and `tests/slt/cases/expressions/arithmetic.slt` computes one (`d % 0`) only where both engines agree; `exec.AggregateStateTest.MinMaxOfDoublesIgnoreNaNInEveryBatchSplit` and `engine.SessionTest.MinMaxIgnoreNaNAcrossBatchesAndFiles` pin antb1's MIN and MAX |
| D11 | FLOAT columns | read as DOUBLE (widened exactly): results of FLOAT columns are DOUBLE and print with double precision; `WHERE` compares like DuckDB (see Binding); arithmetic on them, and comparing them with other expressions, is unsupported (exit code 4); in a `UNION ALL`, FLOAT with FLOAT values stays FLOAT and FLOAT with DOUBLE values is DOUBLE, while FLOAT with integer or DECIMAL values is unsupported | keeps FLOAT (`MIN`, `MAX` and projections return FLOAT); a `UNION ALL` of FLOAT and integer or DECIMAL values is FLOAT | the random generator never references a FLOAT column (`ColumnOf` in `tests/slt/runner/query_gen.cc`, `harness.LoadGenTables.SkipsFloatColumns`); `tests/slt/cases/where/float.slt` selects only other columns, and `engine.SessionTest.FloatColumnsCompareLikeDuckDb` pins that results stay DOUBLE; `tests/slt/cases/having/having.slt` writes its FLOAT result twice, `onlyif duckdb` (FLOAT) and `onlyif antb1` (DOUBLE), since a record's type names must match, under a label shared with a record both engines answer as DOUBLE; `tests/slt/cases/setops/union_all.slt` counts the rows of FLOAT unions under `x = 0.1` |
| D12 | HUGEINT literals against DOUBLE | an integer literal beyond BIGINT compared with a DOUBLE column is the correctly rounded nearest double (a decimal literal converts as DuckDB converts a DECIMAL, [ADR 0021](adr/0021-decimal-semantics.md) rule 8: `9007199254740993.5` is 2^53 in both engines) | converts a HUGEINT literal through its 128-bit formula (lower + upper × 2^64), which can be one ulp off | the generator writes DOUBLE columns only their own sample values and short decimals (`DoubleText` and `ExactDecimalDouble` in `tests/slt/runner/query_gen.cc`); `plan.BinderTest` pins the decimal conversion and `tests/slt/cases/types/decimal_literals.slt` compares it with DuckDB |
| D13 | Decimals with many digits against integer and DECIMAL values | compared exactly, and a literal beyond the operand's type folds to a constant | compares in a DECIMAL whose width is capped at 38 digits: when the column type's digits plus the literal's decimals exceed 38, a column value with too many integer digits fails the query with a conversion error (`i16 = 1.0000000000000000000000000000000000001` over the value -32768); likewise an integer `SUM` (HUGEINT, 38 digits) in `HAVING` against any decimal fails once the sum has more digits than 38 minus the literal's decimals, and a DECIMAL(p,s) column against a literal with more than s decimals or more than p - s integer digits once their total exceeds 38 (`d38_10 > 0.00000000001` over a value of 28 integer digits). Two operands that are no literals fail the same way, in comparisons, `IN` lists and `BETWEEN`: a DECIMAL against a DECIMAL of another scale or an integer, once a value of the side with the smaller scale has more integer digits than 38 minus the larger scale (`d9_2 < d38_0` over d38_0's extremes, a DECIMAL(38,2) against a DECIMAL(38,12) past 26 integer digits). An integer literal of more than 38 - s digits against a DECIMAL(p,s) (`p < 1000000000000000000000000000000000000` on DECIMAL(15,2)), and one of 2^127 to 2^128 - 1 (UHUGEINT) against a SMALLINT, INTEGER or BIGINT operand, fails to cast on any input that reaches it | the `.slt` records and the generator keep literals short enough (`DecimalText` in `tests/slt/runner/query_gen.cc`) and compare two columns only while their common type stays within 38 digits (`ColumnComparison`, columns of two FROM items of a join included), and join two DECIMAL keys only then (`UsableEdges`); `tests/slt/cases/types/decimal.slt` and `decimal_comparisons.slt` pin both answers; `plan.Binder/FoldThroughBinderTest.*` and `plan.Binder/FoldDecimalTest.*` cover the exact folding, `exec.DecimalTest.CompareExactIsExactAcrossScalesAndIntegers` the exact comparison |
| D14 | Overflows DuckDB's optimizer does not avoid | a comparison that is a whole `WHERE` or `HAVING` conjunct and folds to never-true at bind time (a literal outside the operand's type, as in `smallint_col + 1 > 40000`, or a DECIMAL result's, as in `price * qty > 100000000000000000000` on DECIMAL(15,2) columns) computes nothing, so it cannot overflow (a subquery's value it reads still builds its join over a scan, whose own errors then show; over an aggregation or a set operation the join never builds, divergence D35); one that folds to always-true keeps `IS NOT NULL` over its operand, which is computed, and under `OR` or `NOT` or in a `CASE WHEN` condition a folded comparison keeps NULL for a NULL operand, so its operand is computed and overflows as in DuckDB (`p * q > 100000000000000000000 OR id = 1` fails in both engines) | computes the operand and fails on an overflow ("Overflow in addition of INT16") | the random generator never writes arithmetic that can overflow; `plan.BinderTest.WhereMovesConstantsLikeDuckDb` pins which comparisons move their constants |
| D15 | VARCHAR bytes that are not UTF-8 | answers: `strlen` counts every byte, `regexp_replace` runs RE2 over the bytes as UTF-8, where an invalid byte never matches (not even `.` or `[^a]`) and stays in the result, and `upper` and `lower` return such a value unchanged | cannot read such a value as VARCHAR: reading an unannotated BYTE_ARRAY column (`binary_as_string`) with it fails the query ("Invalid string encoding") | every fixture string is valid UTF-8, so the oracle tests never meet it; `exec.ComputeTest.StringFunctions` and `exec.ComputeTest.UpperAndLowerMapCodepointsAsDuckDb` pin antb1's behavior |
| D16 | Evaluation order in conditions | computes the arguments of `AND` and `OR` in the order written, each only for the rows still undecided (an `AND`'s later arguments for the rows its earlier ones leave true or NULL), and a WHERE conjunct's operands for every row; so an overflow, or a failed cast of a DECIMAL `CASE` value, inside a condition fails exactly when a row reaches it in that order. OR factoring makes a conjunct every branch of an `OR` shares a WHERE conjunct of its own, so its operands are then computed for every row: `id = 6 AND i16 * 2 > 1 OR id = 11 AND i16 * 2 > 1` overflows where the `OR`'s own argument order would have computed `i16 * 2` for one row only (the factoring's result written by hand, `i16 * 2 > 1 AND (id = 6 OR id = 11)`, has always failed the same way). In `HAVING` it computes the operands of every conjunct without a subquery for every group, a conjunct over `GROUP BY` keys alone included, and filters; then it joins the conjuncts that hold a subquery, each computing its operands over the groups that remain; then it computes the select list and `ORDER BY` over the groups that pass, so a derived table's or a CTE's select list is computed only over its groups that pass, also where an enclosing block filters on one of its columns. A subquery's value in a condition, a select item, a `GROUP BY` key, an aggregate's argument or an `ORDER BY` item is computed before any row is read, whatever the `AND`, `OR` or `CASE` around it decides (ADR 0041's decision 9), as in DuckDB; a correlated one's join (ADR 0041's SQ5a) computes its aggregate for every group before any `AND`, `OR` or `CASE` decides, and where the consumer proof joins it back inner, the conditions that read it, and any other computed between its join and the condition that rejects its value over no rows (an `IN` conjunct's probe, another value's comparison), are computed only for the outer rows whose binding has a group (D24); a WHERE conjunct that holds one computes its operands only for the rows that the conjuncts without one keep -- each goes onto its relation, below the values, whatever the order written -- and that the conjuncts with one written before it keep; an `IN` list that holds a value is the `OR` of its equalities, so it computes a later value of the list only for the rows the earlier ones leave undecided. An `IN` subquery under `OR`, `NOT` or `CASE` (ADR 0041's SQ7a) computes its probe for every row that reaches its mark join, as DuckDB's mark join does, so such a WHERE conjunct written before one that holds a value computes it before that value's filter (`(i32 + 2147483647 IN (SELECT ...) OR id >= 0) AND id > (SELECT MAX(id) FROM edge)` overflows); a correlated `EXISTS`'s mark (ADR 0041's SQ8a) computes its residuals over the candidate pairs of every row that reaches its join, so before the filter of a value conjunct written after it and after the filter of one written before it, as DuckDB does; a mark in the select list, which binds before `HAVING` (in a bare aggregate item before `WHERE` too), stands above the filters of `WHERE` and `HAVING` and computes its probe only for the rows and groups they keep, and so does a correlated value's join back (ADR 0041's SQ5b), which computes the subquery's maps only for the rows `WHERE` keeps, until a later clause that reads the value moves it below that clause's own filter. A `HAVING` inside a correlated scalar subquery (ADR 0041's SQ6) computes its conjuncts' operands for every group, and, over a `LEFT` join back, for every outer row without one too, over the subquery's values over no rows; its item only where the `HAVING` holds (a `CASE`) | may reorder conjunctions by its cost model, computes the argument of a `NOT` for every row, and, in a condition it selects rows by (`WHERE`, `HAVING`, a `CASE WHEN`), an `AND`'s later arguments only for the rows its earlier ones make true; so an overflow or a failed cast can fail in one engine and not the other (`NOT (x < 100 AND x * x > 0)` fails in DuckDB; both factored forms above answer; `CASE WHEN i32 > 2147483647 AND i32 + 2147483647 + 1 > 0` answers in DuckDB and fails in antb1 at a NULL `i32`). In `HAVING` it pushes a conjunct over `GROUP BY` keys alone below its aggregation, so its other conjuncts run only over the groups that one keeps (`HAVING MAX(i32) * 2 > id AND id = 6` answers in DuckDB and overflows in antb1), and it filters before it computes the select list, a conjunct that holds a subquery included; but it pushes an enclosing block's filter on a column that a derived table computes over its aggregation into that table's `HAVING`, ahead of its conjuncts (into a CTE's too where every reference to it filters on that column, as one read once), so the column is computed for every group (`SELECT id FROM (SELECT id, MAX(i64) * 2 AS m FROM edge GROUP BY id HAVING MAX(i64) BETWEEN -50 AND 50) t WHERE m > 0` fails in DuckDB and answers in antb1). Where its plan makes a comparison with a subquery's value a join condition whose build is the subquery, it computes the subquery's side of it once, at that build, for no row too: `id < 0 AND i32 > (SELECT MAX(i64) FROM edge) + 1` fails in DuckDB and answers in antb1; and it drops an argument of `OR` its footer statistics prove true, so `i32 > (SELECT MAX(i64) FROM edge) + 1 OR id >= 0` answers in DuckDB and fails in antb1; and it computes every value of an `IN` list for every row that reaches the list, so `ct_id = 1 AND ct_id IN (1, (SELECT MAX(zn_id) FROM zones) * 1000000000)` fails in DuckDB and answers in antb1 | the random generator never writes arithmetic that can overflow nor a `CASE` value whose cast can fail; `exec.ComputeTest.ConditionsAreThreeValued` pins antb1's order, and `tests/slt/cases/joins/or_factoring.slt` both forms of the overflow against DuckDB's answer, and `tests/slt/cases/expressions/arithmetic.slt` the `CASE WHEN` one with both engines' outcomes; `tests/slt/cases/having/having.slt` pins the `HAVING` order, the conjunct over keys alone and the enclosing block's filter with both engines' outcomes, and `tests/slt/cases/subqueries/conditions.slt` the subquery values', and `tests/slt/cases/subqueries/in_marks.slt` a mark's, and `tests/slt/cases/subqueries/exists_marks.slt` a correlated mark's in both orders, and `tests/slt/cases/subqueries/empty_values.slt` a correlated block's `HAVING`, with both engines' outcomes. Narrowed by the implied-`IN` derivation (ADR 0026): a derived conjunct reaches the scan and takes rows away from the arithmetic above it, so all three of that file's overflow cases now answer, and agree with DuckDB |
| D17 | Overflows in constant expressions | a constant integer expression on a side of a comparison, a `BETWEEN` bound or a value of an `IN` list that overflows its type (`a > 2147483647 + 1`) is a bind error, whatever the table holds | raises the overflow only when a row computes it: an empty table, or one whose rows another conjunct rejects first, answers | `plan.Expressions/BindErrorTest` pins the errors; `tests/slt/cases/where/between.slt` has the error on a table both engines fail on and, `onlyif antb1`, on the empty table, and `tests/slt/cases/in/in.slt` the same for an `IN` list |
| D18 | DECIMAL SUM beyond 38 digits (resolved in DuckDB 2.0) | fails with an execution error when the result exceeds DECIMAL(38,s) | also fails; DuckDB 1.5 previously returned some 39-digit sums | shared error records in `tests/slt/cases/types/decimal_arithmetic.slt` |
| D19 | Which failing row an error names | the overflow and cast errors of DECIMAL arithmetic, and the cast errors of DECIMAL `CASE` values, print the values of the first failing row of a batch (64Ki rows by default) (each operand, then the operation); a dependent `GROUP BY` key (ADR 0018) is computed per group, in group order; a failed cast names the column it casts (`when casting from source column b`) only for a column reference, an aggregate's output and a key included | evaluates 2048-row vectors, and every key per row: with several failing rows the message can show another row's values; it also names the column of an expression its optimizer reduces to one (`b + 0`); the exit code and whether a query fails are the same | the `.slt` records match the error text without the values; `exec.ComputeTest.DecimalOperandsInDuckDbOrder` pins the operand order, `exec.ComputeTest.DecimalCaseValuesCastToTheCaseType` the named columns |
| D20 | CASE types without a DECIMAL value | types the values that are no literals first, then lets each integer literal take their integer type when it fits and each string literal any type: `CASE WHEN c THEN 7 WHEN c2 THEN s16 END` and `CASE WHEN c THEN 8 WHEN c2 THEN s16 ELSE 7 END` are SMALLINT, and a string literal before a DATE value is that DATE (`THEN '2020-01-01' WHEN c2 THEN dt END`) and before a number unsupported | folds from the `ELSE` value (NULL without one) through the `THEN` values in order, where a literal next to NULL (the first `THEN` value without an `ELSE`, or a `THEN NULL`) or next to another literal becomes its own type (both CASEs are INTEGER), while an `ELSE` literal takes the next value's type, and a string literal next to NULL is VARCHAR (a bind error next to the DATE or the number) | `plan.BinderTest.CaseTypesWithoutADecimalAreAntb1s` pins antb1's types; the random generator writes the column first among its `CASE` values, where both agree; with a DECIMAL value antb1 folds as DuckDB does ([ADR 0021](adr/0021-decimal-semantics.md) rule 10) |
| D21 | Keywords as names | the 49 words that are never table aliases ([Grammar](#grammar)) are unquoted column, table and function names, qualifiers and select aliases, with or without `AS` (without `AS`, `glob`, `isnull` and `notnull` continue the expression: unsupported), so `SELECT default FROM t` answers with a column named `default`; `BETWEEN`, `EXISTS`, `INTERVAL` and `OVER` are reserved: no unquoted column or table names (an error) or qualifiers (unsupported), but table aliases, as in DuckDB; a name right after a star and before `,` or `FROM` is an alias there (unsupported), also a word DuckDB keeps as a keyword | refuses all 49 words as unquoted column names (`default` is its `DEFAULT` keyword, an error wherever a query uses it: `SELECT default FROM t` is a binder error), table names, qualifiers and select aliases without `AS` (after an expression `isnull` and `notnull` are its operators `IS NULL` and `IS NOT NULL`, not aliases); accepts them after `AS` and after a dot, and 14 of them as function names (`unpack(...)` is its `UNPACK` operator, the other 34 are syntax errors); accepts `BETWEEN`, `EXISTS`, `INTERVAL` and `OVER` as column and table names and as qualifiers; a keyword right after a star is a syntax error | the fixtures, the `.slt` records and the random generator use none of these words as an unquoted name; `sql.ParserTest.WordsThatCannotBeImplicitAliases`, `sql.ParserTest.EveryReservedWordAfterAsInFrom` and `sql.ParserTest.ReservedWordsThatQualifyNamesInFrom` and the reject case `KeywordAliasAfterAStar` pin antb1's rules, and `harness.TableAliasOracle.*` compares every DuckDB keyword as a table alias and as a qualifier in FROM with DuckDB itself |
| D22 | `IN` over a doubly parenthesized query | reads `x [NOT] IN ((query))` as an `IN` list holding one scalar subquery, because a `(` opens a nested query only before a reserved query word (divergence D21), and a list of one subquery is unsupported: exit code 4 at the inner `(` (a list of two or more values, or of values and literals, is the `OR` of its equalities, ADR 0041's SQ1) | reads an `IN` subquery and answers it exactly as the single-paren form | `plan.SubqueryPlacements/BindErrorTest` pins the refusal and its span, and `tests/slt/cases/subqueries/in.slt` compares the form with DuckDB's own answer under `onlyif duckdb` |
| D23 | A correlated `EXISTS`'s conjuncts over different rows | unnests it into a semi or anti join (ADR 0023's Path 1), or into a mark join under `OR`, `NOT` or `CASE` (ADR 0041's SQ8a), so a conjunct that reads both blocks is a residual, computed only over the candidate pairs a key matches, and a conjunct that reads only the outer block is a residual too, computed over those same pairs rather than over every outer row; a conjunct that reads only the inner block filters the join's build input, so it is computed for every inner row, those of keys no outer row binds included | plans a delim join and computes the subquery's conjuncts for the bindings of the outer side, so an overflow or a failed cast in such a conjunct can fail in one engine and not the other: `EXISTS (SELECT * FROM zones z WHERE z.zn_city = c.ct_id AND CAST(8 - z.zn_city AS USMALLINT) >= 0)` fails in antb1 on the zone of a city no row of `cities` has, and answers in DuckDB | the random generator writes no arithmetic that can overflow (as for divergences D14 and D16), and `tests/slt/cases/subqueries/exists.slt` compares every shape Path 1 answers with DuckDB's own answer; `tests/slt/cases/subqueries/exists_marks.slt` pins the inner-only conjunct, of a semi join and of a mark, with each engine's outcome, and the controls that agree |
| D24 | A correlated scalar aggregate over keys no outer row binds | unnests it by equivalence substitution (ADR 0023's Path 2, ADR 0041's value mode): the aggregation groups by the correlated key and computes the aggregate's argument for EVERY row of the subquery's own input, including rows whose key is NULL or bound by no outer row. Where the correlation is on more than one column, or on one column over a join or a union, the groups are restricted to the keys the outer side binds (the semi-join reduction), but above the argument, which is computed all the same; on one column over one table ADR 0029's D5 filter can skip, at run time, the rows whose key no outer row binds. Where the comparison can pass the subquery's value over no rows, the join back is a `LEFT JOIN` (ADR 0041's SQ6), which D5 does not reach, so the reduction restricts one key over one table too; where it cannot, the join back is inner and the subquery's value over no rows is never computed | DuckDB keeps its domain D, the outer rows' distinct correlated keys, where the subquery has a condition besides the correlation (`i.k = o.a AND i.k <> 5`, or one on another column) or the outer side has a filter of its own (`o.id < 6`), and then computes the argument only for the keys the outer rows bind; otherwise it removes D and computes the argument for every row whose correlated key is not NULL, keys no outer row binds included. With `COUNT` in any spelling, or a select item that is not NULL over no rows, it keeps D for every binding and joins it `LEFT` (ADR 0041's decision 25), computing the subquery's value over no rows for each binding without rows, in the order its `HAVING` is written | the answers agree: an outer row with no group is dropped by the inner join and rejected by the comparison alike, or kept by the `LEFT` join back with the subquery's value over no rows. Only an ERROR can differ, and in either direction: antb1 fails on a row whose key is NULL, or, where DuckDB keeps D, on a row whose key no outer row binds, where DuckDB answers; it answers where D5 skips a key that DuckDB computes and fails on; and where its join back is inner it never computes the value over no rows, so a `HAVING` operand or a select item that fails only there fails DuckDB alone (`HAVING CAST(COUNT(*) - 1 AS USMALLINT) >= 0 AND COUNT(*) > 0`). A correlated value in a condition (ADR 0041's SQ5a) widens this. The consumer proof passes the conditions that reject nothing, and the joins reached from their left input, on its way to one that rejects the value over no rows, and a condition's operands stand above its join back; so over an inner join back whatever stands between the join back and that condition is computed only for the outer rows with a group, and fails DuckDB alone where it fails only for the others: an earlier condition whose operand fails only over the value over no rows (`CAST((q) - 1 AS USMALLINT) >= 0 AND (q) > 0` over a `COUNT`, and over a `SUM` under `COALESCE`; written the other way round, both engines answer); an operand of the deciding condition that reads no value (`(q) + 0 > CAST(3 - c.ct_id AS USMALLINT)` over a `SUM`; with the value a direct operand, whose other side is computed below the join, both engines fail); and a condition between the two that reads no value, an `IN` conjunct's probe or another value's comparison (`(q) + 0 >= 0 AND CAST(3 - c.ct_id AS USMALLINT) IN (SELECT ...) AND (q) > 0`), with the first value a direct operand too, which main joined back `LEFT` apart from the second and failed on, as DuckDB does (written with the failing condition first, both engines fail). ADR 0041's SQ5b widens it again. Under a `LIMIT` without `ORDER BY` the `LIMIT` stands directly above a select item's `LEFT` join back, below the subquery's own item, which is then computed only for the rows kept, where DuckDB computes it for every binding before its `LIMIT` (`SELECT c.ct_id, (SELECT CAST(COUNT(*) - 1 AS USMALLINT) FROM riders r WHERE r.rd_city = c.ct_id) FROM cities c LIMIT 2` answers in antb1 alone; the rows kept follow the outer side's order, which a `LEFT` join back keeps). A bare aggregate item binds before `WHERE`, so a `WHERE` or inner-`ON` comparison of the same value reads the item's value rather than being a direct operand: over a `SUM` its join back is inner, and an operand of the comparison that reads no value is computed only for the outer rows with a group (`SUM(c.ct_id * (q)) ... WHERE (q) > CAST(3 - c.ct_id AS USMALLINT)` answers in antb1 alone; with the aggregate inside an expression item, which binds after `WHERE`, the comparison stays a direct operand and both engines fail). And a select item's value over keys no outer row binds fails antb1 alone where the semi-join reduction declines (an outer side not much smaller than the subquery's table) while DuckDB keeps D (the outer side or the query of its `IN` has a filter of its own), so computes nothing: `WHERE t.tr_rider IN (SELECT rd_id FROM riders WHERE rd_row < 0)` under a value whose aggregate overflows. So the random generator writes no arithmetic that can overflow (as for divergences D14, D16 and D23), and `tests/slt/cases/subqueries/scalar.slt` and `empty_values.slt` compare every shape the value mode answers with DuckDB's own answer, the latter pinning the `HAVING` error under `onlyif duckdb`, and `correlated_values.slt` pins SQ5a's and SQ5b's members with each engine's outcome |
| D25 | A moved Compute over rows a join above discards | computes a grouped aggregate on one input of a join below it (ADR 0032), and where the aggregate's argument is an expression a `Compute` above the join defines, that `Compute` travels DOWN with the partial -- a partial cannot aggregate a column that does not exist below it. The expression is then computed for every row of the aggregated side, including the rows the joins above discard | computes it above the join, so only for the rows that survive | the answers agree: a discarded row contributes to no group in either plan, and over a side the join pads only a `Compute` that is NULL wherever every column it reads is NULL travels down (a COALESCE, a CASE or a literal stays above, since a padded row has no input below the join). Only an ERROR can differ, so the random generator writes no arithmetic that can overflow (as for divergences D14, D16, D23 and D24), and `tests/slt/cases/aggregates/placement.slt` pins the overflow against DuckDB's own answer, with a control whose call refuses the placement and so answers in both engines |
| D26 | Errors of the blocks of a `UNION ALL` that a `LIMIT` does not need | a `LIMIT` met without `ORDER BY` stops before the blocks it does not need, which never run, so their errors -- an overflow, say -- are never reported ([ADR 0036](adr/0036-union-all.md)) | runs at least the first vector of every block, so an error in a later block fails the query | the answers agree where no block fails; the random generator writes no arithmetic that can overflow (as for divergences D14, D16, D23, D24 and D25), and `tests/slt/cases/setops/errors.slt` pins it: antb1's answer under `onlyif antb1`, DuckDB's error under `onlyif duckdb`, and with `ORDER BY` a control that fails in both |
| D27 | Errors of the blocks of a `UNION ALL` or a `UNION` that a condition on it does not rule out by their constants | a `WHERE` condition on a union goes on top of each block, above the block's select list, and rules a block out only where the block's constants decide it ([ADR 0036](adr/0036-union-all.md)'s X7a; never for a `LIKE` or a DOUBLE, and never for a condition the binder computes, such as a `NOT`, which stays above the union). Any other block runs, so an error of its select list -- an overflow, say -- fails the query, even on rows a condition on another column rejects. A condition above a `UNION` stays above it ([ADR 0039](adr/0039-set-operations.md)'s X4b, until its PF15), so every block runs in full | rules out a block whose constants make a `LIKE`, a DOUBLE comparison or a `NOT` never true too, and filters a column below the select list, so that error is never reported | the answers agree where no block fails; the random generator writes no arithmetic that can overflow and tags no block with a constant, and `tests/slt/cases/setops/errors.slt` and `union.slt` pin it: antb1's error under `onlyif antb1`, DuckDB's answer under `onlyif duckdb`, and the conditions both engines decide as records both pass |
| D28 | A DOUBLE cast to an integer type that rounds to one past the type's maximum (`CAST(32767.5 AS SMALLINT)`, half to even) | fails the query with DuckDB's out-of-range conversion error | answers what its platform's conversion of the rounded value gives (-32768 on arm64; an x86 build may give another value) | `exec.ComputeTest.CastsToIntegerTypesRoundAndCheckAsDuckDb` |
| D29 | Which of `-0.0` and `0.0`, or which NaN, a deduplication keeps | a `GROUP BY` key, a `SELECT DISTINCT` row and a `UNION`, `INTERSECT` or `EXCEPT` row show the value their group saw first, in input order and then part order (a set operation's blocks in written order, among those that can bring a row in: an `INTERSECT`'s or `EXCEPT`'s left operand, even a block whose own row an `EXCEPT` then removed), the same on any number of threads, and a condition above the deduplication tests that kept value; an `INTERSECT ALL` or `EXCEPT ALL` root shows the normalized value | shows a value that depends on its plan and threads, and can change between runs: `SELECT DISTINCT` over a `UNION ALL` of an empty block, a block holding `0.0` and one holding `-0.0` shows `-0.0` at one thread (D30's order), where antb1 shows `0.0`, and so does a `UNION` of the same three blocks; it passes an `INTERSECT ALL`'s rows on normalized, so `(N INTERSECT ALL N) UNION E`, with N holding `-0.0` and E empty, shows `0.0` where antb1 shows `-0.0`; `(B EXCEPT C) UNION A`, with B holding `-0.0` and C and A `0.0`, shows `0.0` where antb1 shows `-0.0`; it drops an `EXCEPT ALL` whose later operands a `LIMIT 0` or a constant condition empties, so `N EXCEPT ALL (P LIMIT 0)` shows `-0.0` where antb1 shows `0.0`; and it moves a condition on the value below the deduplication, so one that tells `-0.0` from `0.0` tests every row's own value: over `0.0`, `-0.0` and `3.0`, `SELECT DISTINCT` and then `WHERE 1 / d < 0` gives `-0.0` in DuckDB and no row in antb1 | the fixtures' DOUBLE columns hold no `-0.0` and no NaN, and the one FLOAT `-0.0` (`floats.parquet`) is compared only through counts (`tests/slt/cases/groupby/keys.slt`); the random generator groups by no DOUBLE key, writes no set operator but `UNION ALL` over a DOUBLE column and never reads a FLOAT column (D11); `tests/slt/cases/setops/union.slt`, `intersect.slt` and `except.slt` pin the set operations' cases with both engines' answers ([ADR 0039](adr/0039-set-operations.md)) |
| D30 | Which error a query reports when several blocks of a `UNION ALL` or a set operation fail | the first failing block in written order, since a union runs its blocks one after another ([ADR 0036](adr/0036-union-all.md)) | follows its pipeline order, which is not a stable error-order contract: DuckDB 2.0 can report either failing block of a `UNION` under `COUNT(*)` even at one thread; it builds an `INTERSECT`'s or `EXCEPT`'s right operand before it reads the left one, so with both failing it reports the right one's error, and it skips the other operand where a `LIMIT 0` or a constant empties an `INTERSECT`'s operand or an `EXCEPT`'s first one, which antb1 still reads; streamed to the client it runs them in written order; above one thread its choice varies between runs | the answers agree where at most one block fails; the random generator writes no arithmetic that can overflow (as for divergences D14, D16 and D23 to D27), and each error record of `tests/slt/cases/setops/errors.slt` has one failing block; `union.slt` pins antb1's error order in both directions and checks each overflow against both engines with one failing block; `intersect.slt` and `except.slt` pin their cases with both engines' errors ([ADR 0039](adr/0039-set-operations.md)) |
| D31 | An `INTERSECT` whose right operand turns out empty | reads the left operand in full, so an error anywhere in it -- an overflow, say -- fails the query | stops each pipeline that streams into the join after the first vector of 2,048 rows that reaches it with a row, and returns no rows; below an aggregate, a `DISTINCT`, a sort, a join's build side or another set operation it reads the left operand in full too; an `INTERSECT ALL`, an `EXCEPT` and an `EXCEPT ALL` read it in full in both engines ([ADR 0039](adr/0039-set-operations.md)) | the answers agree where no left row fails; the random generator writes no arithmetic that can overflow, and `tests/slt/cases/setops/intersect.slt` pins it: antb1's error under `onlyif antb1`, DuckDB's empty answer under `onlyif duckdb` |
| D32 | Expressions nothing reads, and a join's probe keys over an empty build | computes every select item of a derived table, a CTE or a `UNION ALL` branch (a correlated value's item too, ADR 0041's SQ5b) and every aggregate of a derived table or of an `EXISTS` block, whether or not a query above reads it (a `Project` and a `UnionAll` keep every output; an `EXISTS` block's select list is dropped, and with it that of a derived table or a CTE right under it, where nothing but a `LIMIT` or an `OFFSET` of the block stands between them, but not its aggregates, grouped or not, nor a subquery's value in such a derived table's or CTE's list, whose join stays in that block's slot (ADR 0041's SQ2a), so its error fails the query; a correlated value's join back stays too, so its aggregate's error fails the query, but its item is dropped unread), and the probe keys of a `LEFT JOIN`, an anti join, a `NOT IN` or an `IN` or `NOT IN` under `OR`, `NOT` or `CASE` (a mark join, ADR 0041's SQ7a) whose build side turns out empty, so an error there -- an overflow, say -- fails the query; it also computes every dependent GROUP BY key before LIMIT, including groups LIMIT discards; the constants DuckDB's own order regroups (`x + 2147483647 + 1`) fail it on every row. The other way round, it computes no `ORDER BY` key of a query or a block that aggregates without `GROUP BY`, whose one row it never sorts, nor of a correlated `EXISTS` (ADR 0023's Path 1 takes its `FROM` and `WHERE` alone), so an error in them never shows -- but a subquery's value in such a key, which joins in the block's slot, so its own error shows, as in DuckDB; a correlated value's join back stays too (ADR 0041's SQ5b), so its aggregate's error shows, but the subquery's own item above it, which nothing reads, is dropped, so the item's error never shows (`SELECT COUNT(*) FROM cities c ORDER BY SUM(c.ct_id + (SELECT MAX(r.rd_id) + 9223372036854775807 FROM riders r WHERE r.rd_city = c.ct_id))` answers, and so does a correlated `EXISTS` block's `ORDER BY` value whose item overflows) | computes dependent grouping keys only for the groups emitted after LIMIT, and removes the columns and the aggregates nothing reads, and computes no probe key over an empty hash table, so it answers; it computes every `ORDER BY` key, also of one row or of an `EXISTS` block, correlated or not, so it fails | `tests/slt/cases/groupby/dependent_keys.slt` covers dependent-key overflow under LIMIT; the answers agree where nothing fails; the random generator writes no arithmetic that can overflow, and `tests/slt/cases/expressions/arithmetic.slt` and `tests/slt/cases/subqueries/exists.slt` pin it: antb1's error under `onlyif antb1`, DuckDB's answer under `onlyif duckdb` (and the reverse for the `ORDER BY` keys), and a control that reads the column and fails in both; `tests/slt/cases/subqueries/select_values.slt` pins the values in a derived table's or a CTE's list under an `EXISTS` and in a correlated `EXISTS` block's `ORDER BY`, and `tests/slt/cases/subqueries/group_values.slt` a value in an `EXISTS` block's aggregate argument, and `tests/slt/cases/subqueries/in_marks.slt` a mark's probe over an empty set, and `tests/slt/cases/subqueries/correlated_values.slt` the correlated values' items, unread in a derived table and dropped with a global block's or a correlated `EXISTS` block's `ORDER BY`, and a correlated value's aggregate in a derived table's or a CTE's list under an `EXISTS`, with its item as a control |
| D33 | Constants antb1 does not evaluate | folds only integer literals and `+ - * // %`, negation, casts and `abs` over them; any other constant -- a function of constants such as `strlen('a')`, a `CASE` or a `COALESCE` of them -- is computed, to the same value, so the rewrites that need a constant's value do not apply to it: `x * 1`, `x + 0` and `x // 1` stay operations, a comparison moves no constant across it and `SUM(x + c)` is no sum rewrite, so `i32 + COALESCE(1, 2) > 5` computes the addition and fails at the type's maximum | folds every constant expression before these rewrites, so it answers | the answers agree where nothing overflows; the random generator writes no such constant, and `tests/slt/cases/expressions/arithmetic.slt` pins it: antb1's error under `onlyif antb1`, DuckDB's answer under `onlyif duckdb` |
| D34 | Comparisons of one value in a filter that contradict each other | computes the value they compare, so an overflow there fails the query: `WHERE i32 + 2147483647 + 1 BETWEEN 10 AND 5` computes `(2147483647 + 1) + i32` and fails on every row | its filter combiner finds that no row passes a `WHERE`, a `HAVING` or an inner join's `ON` whose comparisons of one value contradict each other (an empty `BETWEEN`, or `x > 10 AND x < 5`) and computes nothing, so it answers; in a `CASE WHEN` it computes the value as antb1 does | the answers agree where nothing overflows; the random generator writes no arithmetic that can overflow, and `tests/slt/cases/expressions/arithmetic.slt` pins it: antb1's error under `onlyif antb1`, DuckDB's answer under `onlyif duckdb` |
| D35 | Errors of subqueries next to a join that turns out empty or a condition that can never hold | prepares the builds of a pipeline's joins before its probe reads a row, outermost join first (a build whose input probes builds of its own prepares those first), and stops at the first build that empties its join, an inner or semi join whose build holds no row, such as an `IN` or a correlated `EXISTS` whose set turns out empty (a `LEFT` join back of ADR 0041's SQ6 never empties its join, so the builds below it run and their errors are reported, as in DuckDB): the builds below it never run and its probe never opens its input, so their errors -- an overflow, say -- are never reported (`PrepareBuilds` in `src/exec/hash_join.cc`; [ADR 0022](adr/0022-joins-and-query-blocks.md)'s J1b update). A block's subquery joins stack above its own joins in the order their conjuncts are written, the last outermost (an `IN` that ADR 0029's D0 moves onto one relation's branch stands below them all). So over a `u` whose `k` values are 1 and 3 and whose INTEGER `x` values include 2, `WHERE t.b < (SELECT MAX(u.x * 2147483647) FROM u) AND t.a IN (SELECT u.k FROM u WHERE u.k = 2)` answers, and with the `IN` written first it fails. Across blocks too, a failing subquery never runs inside a derived table, a CTE body or a `UNION ALL` branch that probes a join whose build turns out empty, inside an `IN` subquery whose join stands below one that empties, or in a `WHERE` under a `HAVING` `IN` that turns out empty. A condition that can never hold empties nothing before the builds run: `t.a = 1 AND t.a = 2` next to the failing subquery fails the query (antb1 has no filter combiner, D34). A conjunct antb1 folds to false, though -- a comparison with a literal outside its operand's type (D14), which DuckDB computes -- ends the plan where its filter stands: the joins below it never build, unless they run in the filter's own pipeline over a scan (no aggregation or set operation between), whose builds run first. So a `WHERE` subquery's error under such a `HAVING` conjunct is never reported, nor the error of a subquery written before a `HAVING` conjunct that compares a subquery's value and folds so (that conjunct's filter stands above the joins written before it), nor a subquery's whose own comparison folds so over a set operation or an aggregation, while over a scan the query fails. A `HAVING` subquery's join stands above the filter of `HAVING`'s conjuncts without a subquery, so its build runs and the query fails even where DuckDB's filter combiner proves those conjuncts never true and answers (`ct_id = 40000 AND ct_id = 40001` next to it). The values of ADR 0041's SQ1 behave the same way wherever they stand in a condition -- under `OR`, in a `CASE` or `COALESCE`, as an `IN` list's value -- and so do SQ2's in select items, `ORDER BY`, `GROUP BY` keys and aggregate arguments, some of which stand below an `IN` whatever the order written: an aggregate item's value binds with the select list, before `WHERE`, so its join stands below a `WHERE` `IN`; a value per row (a `GROUP BY` key's, an aggregate argument's) stands below the aggregation, so below every `HAVING` `IN`; and a value over the aggregates binds before `HAVING`, so its join stands below a `HAVING` `IN`; when that `IN` turns out empty the value's error is never reported (`SELECT SUM(zn_id * (SELECT ct_id FROM cities)) FROM zones WHERE zn_city IN (SELECT pm_id FROM promos)` answers). That holds for uncorrelated values: a correlated value the select list binds waits in the slot's tail, above a `WHERE` `IN` (ADR 0041's SQ5b), and its aggregate's error over an `IN` that turns out empty is hidden only where the semi-join reduction restricts its aggregation by that `IN`. Two more cases are SQ1's, and a correlated value's alike (ADR 0041's SQ5a): a subquery written twice in a slot is one value, planted where it is first bound (decision 10), so an `IN` that turns out empty written between the two hides its error (`ct_id > (q) AND ct_id IN (SELECT pm_id FROM promos) AND ct_id > (q)` answers); and a subquery that only an `OR` branch dropped by OR factoring holds is bound but never planted, so its error never shows, which differs from DuckDB only where the conjunct the branches share holds a value itself. ADR 0041's SQ7a adds two more: an `IN` subquery under `OR`, `NOT` or `CASE` is a mark join, which never empties, so it hides no error, but its set is a build like any other, never built where an `IN` conjunct prepared before it turns out empty; and an `IN` that every branch of an `OR` shares is one semi join of its own (OR factoring), which empties where its set is empty, so a failing value written before it never builds, where DuckDB keeps a mark per branch and fails. ADR 0041's SQ8a adds the correlated `EXISTS` under `OR`, `NOT` or `CASE`, a mark join as well, which never empties: written before an `EXISTS` conjunct that turns out empty, its build never runs, so its block's error never shows where DuckDB's does; written after it, it builds first and fails, where DuckDB computes the mark's block only for the outer rows that conjunct keeps, none, and answers | may eliminate subquery builds when statistics or runtime filters establish an empty probe, or when constant conditions, LIMIT 0, OR factoring or unused-column pruning remove the subquery. DuckDB 2.0 answers more such empty-input cases than 1.5; the paired records pin the observed cases | the answers agree where no subquery fails; the random generator writes no arithmetic that can overflow and no scalar subquery of more than one row (ADR 0041's decision 28), so no generated subquery fails. A scalar subquery's error over two or more rows (ADR 0041's SQ4a) is the family's most common member, and `tests/slt/cases/subqueries/values.slt` pins it: each engine's outcome under `onlyif`, for an `IN` written after the failing subquery, a condition that never holds, a conjunct folded to false above an aggregation, a `HAVING` subquery next to `HAVING` conjuncts DuckDB proves never true, a later folded subquery comparison, a `LIMIT 0` derived table and a `HAVING` `IN`, and controls that fail in both; `tests/slt/cases/subqueries/conditions.slt` pins the forms of values in conditions, the subquery written twice and the dropped branch, and `tests/slt/cases/subqueries/select_values.slt` a select item's value next to a condition that never holds and in a derived table's column nothing reads, and `tests/slt/cases/subqueries/group_values.slt` the values below a `WHERE` or a `HAVING` `IN`, and `tests/slt/cases/subqueries/in_marks.slt` the marks next to an `IN` that turns out empty, the shared `IN` and a condition that never holds, and `tests/slt/cases/subqueries/correlated_values.slt` a correlated select item's value next to an `IN` that turns out empty (antb1 answers under `onlyif antb1`, DuckDB fails under `onlyif duckdb`), and `tests/slt/cases/subqueries/exists_marks.slt` a correlated mark next to an `EXISTS` that turns out empty, in both orders, with each engine's outcome |
| D36 | Which error a query reports when several of its subqueries fail | prepares the builds of a slot's value and mark joins outermost first -- the value bound last -- and reports the first build that fails, so of two failing values the one bound last, the one written last unless OR factoring binds a shared conjunct's value first or a value written twice binds at its first occurrence (decision 10): `ct_pop > (SELECT MAX(i32) * 2 FROM edge) AND ct_id > (SELECT zn_city FROM zones)` reports the row error (live since ADR 0041's SQ4a) | reports an overflow before a row error (`More than one row returned by a subquery used as an expression`), whichever is written first, so that query reports its overflow; both exit with code 1 | the answers and the exit codes agree; the `.slt` records hold one failing subquery each, so the message each matches is both engines' |
| D37 | An `ORDER BY` expression over the alias of a select item that holds a subquery | binds the item's expression again inside the `ORDER BY` expression, which reads the same value or mark, one join (ADR 0041's decision 10), a correlated value's too (SQ5b), and answers: `SELECT ct_id, (SELECT COUNT(*) FROM cities) AS n FROM cities ORDER BY n - ct_id` | a bind error, `Alias "n" referenced in a SELECT clause - but the expression has a subquery`, where the item still holds the value once its `GROUP BY` keys and aggregates are taken out; it answers the alias alone, the item's position, and the alias of a `GROUP BY` key or of an aggregate over a value | `tests/slt/cases/subqueries/select_values.slt`, `group_values.slt`, `in_marks.slt` and `correlated_values.slt` pin both engines' outcomes under `onlyif`; the random generator orders by no expression over the alias of an item that holds a value or a mark |
| D38 | A `GROUP BY` key that holds a subquery, written again in the select list, `HAVING` or `ORDER BY` | matches the key only where the subquery is written alike as parsed (ADR 0041's SQ2b): another select alias inside it, or another case or quoting of a name, is another expression, whose columns are not grouped, a bind error (exit code 1): `SELECT zn_city + (SELECT MIN(CT_ID) FROM cities), COUNT(*) FROM zones GROUP BY zn_city + (SELECT MIN(ct_id) FROM cities)`; the same rule applies to a correlated value whose outer references are ungrouped | ignores both and answers | `tests/slt/cases/subqueries/group_values.slt` pins both engines' outcomes under `onlyif`, and `correlated_values.slt` pins the correlated cases; the alias or the position of the key's item answers in both, and the generator repeats no key |
| D39 | Errors in correlated scalar subqueries | checks cardinality for bindings that reach the single join and can restrict a checked select item or inner derived projection to actual bindings | can check other bindings or evaluate projections for unprobed keys | DuckDB can raise a cardinality, arithmetic or cast error where antb1 returns the value for the probed key or returns no rows |
| D40 | Empty aggregate arms of correlated scalar set expressions | preserves the row of a static aggregate on empty input, including a NULL result, unless HAVING rejects it | can omit the empty aggregate row when the projection propagates NULL and every aggregate returns NULL on empty input | cardinality or the scalar result can differ; `correlated_union.slt` and `correlated_set_operations.slt` pin both outcomes |
| D41 | Empty grouping sets in correlated subqueries | keeps each written `()` on an empty binding with its `GROUPING()` bits and empty aggregate values | can yield different `GROUPING()` results or retain fewer empty rows in a correlated query than for the same binding written as a literal | `mixed_grouping_exists.slt` and `mixed_grouping_values.slt` pin both engines and include literal-binding controls |

## ClickBench status

The target of the first slice was ClickBench Q0, Q1, Q2, Q3 and Q6, run with `--clickbench`; `GROUP BY`, `ORDER BY`
and `OFFSET` added the queries listed below them. Query numbers follow
ClickBench's DuckDB/Parquet query file at ClickBench commit `5a56398c975bfd9f328f544894bcb92533ed134c` (0-based); the
query text itself is never committed. The data test `data.clickbench.status` (`pixi run test-data`, CI job
`clickbench-hits0`) runs every query on antb1 over the first partition of the `hits` dataset, compares the answers
with DuckDB and fails when the passing queries differ from the ratchet `tests/data/clickbench_status.json`. `pass`
below means exactly the ratchet (`pixi run lint` compares them); the PR that changes the pass set updates both
([testing.md](testing.md#the-clickbench-ratchet)). Every other query must fail cleanly (exit code 4, or a parse or
bind error); today there is none: every query passes.

| Query | Status | Notes |
| --- | --- | --- |
| Q0 | pass | `COUNT(*)`: answered from the Parquet footer row counts |
| Q1 | pass | `COUNT(*)` under a `WHERE` comparison: the true count of the filter's selection |
| Q2 | pass | `SUM` (HUGEINT), `COUNT(*)` and `AVG` in one scan of the referenced columns |
| Q3 | pass | `AVG` of a BIGINT column: exact 128-bit sum, one division |
| Q4 | pass | `COUNT(DISTINCT)` of a BIGINT column over the whole table |
| Q5 | pass | `COUNT(DISTINCT)` of a VARCHAR column over the whole table |
| Q6 | pass | `MIN` and `MAX` of `EventDate` read as DATE (`--clickbench`) |
| Q7 | pass | `GROUP BY` one column under `WHERE`, ordered by the count descending, no `LIMIT` |
| Q8 | pass | `GROUP BY` one column with `COUNT(DISTINCT)`, ordered by it descending, top-N |
| Q9 | pass | `GROUP BY` one column with `SUM`, `COUNT(*)`, `AVG` and `COUNT(DISTINCT)`, ordered by the count, top-N |
| Q10 | pass | `GROUP BY` one column under `WHERE` with `COUNT(DISTINCT)`, ordered by it descending, top-N |
| Q11 | pass | `GROUP BY` two columns under `WHERE` with `COUNT(DISTINCT)`, ordered by it descending, top-N |
| Q12 | pass | `GROUP BY` one column under `WHERE`, ordered by the count descending, top-N |
| Q13 | pass | `GROUP BY` one column under `WHERE` with `COUNT(DISTINCT)` of another column, ordered by it descending, top-N |
| Q14 | pass | `GROUP BY` two columns under `WHERE`, ordered by the count descending, top-N |
| Q15 | pass | `GROUP BY` one column, ordered by the count descending, top-N |
| Q16 | pass | `GROUP BY` two columns, ordered by the count descending, top-N |
| Q17 | pass | `GROUP BY` two columns with `COUNT(*)` and `LIMIT` without `ORDER BY`: any groups are a right answer, compared as a subset of DuckDB's unlimited answer |
| Q18 | pass | `EXTRACT(minute FROM toDateTime(...))` grouped by its alias with two columns, ordered by the count, top-N |
| Q19 | pass | not a target: a projection under a `WHERE` comparison; fits the grammar and passes incidentally |
| Q20 | pass | `COUNT(*)` under `LIKE '%...%'` |
| Q21 | pass | `LIKE '%...%'` and a comparison, `GROUP BY` one column with `MIN` and `COUNT(*)`, ordered by the count, top-N |
| Q22 | pass | `LIKE` and `NOT LIKE` and a comparison, `GROUP BY` one column with `MIN`, `COUNT(*)` and `COUNT(DISTINCT)`, ordered by the count, top-N |
| Q23 | pass | `SELECT *` under `LIKE '%...%'`, ordered by a column, top-N |
| Q24 | pass | a projection under `WHERE`, ordered by a column it does not select, top-N |
| Q25 | pass | a projection under `WHERE`, ordered by the column it selects, top-N |
| Q26 | pass | a projection under `WHERE`, ordered by a column it does not select and then by the one it selects, top-N |
| Q27 | pass | `AVG(strlen(...))` grouped by a column under `WHERE`, with `HAVING` on the count, ordered by the average, top-N |
| Q28 | pass | `regexp_replace` with a group grouped by its alias, `AVG(strlen(...))`, `MIN`, `HAVING` on the count, ordered, top-N |
| Q29 | pass | 90 `SUM`s of a column plus a constant: DuckDB's sum rewriter, `SUM(x) + c * COUNT(x)` |
| Q30 | pass | `GROUP BY` two columns under `WHERE` with `COUNT(*)`, `SUM` and `AVG`, ordered by the count, top-N |
| Q31 | pass | `GROUP BY` two columns under `WHERE` with `COUNT(*)`, `SUM` and `AVG`, ordered by the count, top-N |
| Q32 | pass | `GROUP BY` two columns with `COUNT(*)`, `SUM` and `AVG`, no `WHERE`, ordered by the count, top-N: many groups tie at the cut |
| Q33 | pass | `GROUP BY` one column, ordered by the count descending, top-N |
| Q34 | pass | a constant, a column and `COUNT(*)`, `GROUP BY` the constant's position and the column, ordered by the count, top-N |
| Q35 | pass | a column and three expressions `column - constant`, all of them `GROUP BY` keys, and `COUNT(*)`, ordered by the count, top-N |
| Q36 | pass | `GROUP BY` one column under a `WHERE` conjunction, ordered by the alias of the count, top-N |
| Q37 | pass | `GROUP BY` one column under a `WHERE` conjunction, ordered by the alias of the count, top-N |
| Q38 | pass | `GROUP BY` one column under a `WHERE` conjunction, ordered by the alias of the count, a window with `OFFSET` |
| Q39 | pass | `CASE` over an `AND` of two comparisons, grouped by its alias with other columns, under a `WHERE` conjunction, ordered by the count, a window with `OFFSET` |
| Q40 | pass | a `WHERE` conjunction with `IN` over two values, `GROUP BY` two columns, ordered by the count, a window with `OFFSET` |
| Q41 | pass | `GROUP BY` two columns under a `WHERE` conjunction, ordered by the alias of the count, a window with `OFFSET` |
| Q42 | pass | `date_trunc('minute', toDateTime(...))` selected, grouped and ordered by (the same expression, a TIMESTAMP key) under a `WHERE` conjunction, a window with `OFFSET` |

## Queries derived from TPC-H

The second workload is the 22 queries derived from TPC-H, in DuckDB's dialect, as the pinned conda-forge package
`duckdb-extension-tpch` provides them. Their text, the data and the answers are generated at test time and never
committed ([ADR 0006](adr/0006-test-strategy-and-data-policy.md)); queries are referred to by their number (1-based).
The ratchet `tests/data/tpch_status.json` lists the queries verified to pass, and `pass` below means exactly the
ratchet (`pixi run lint` compares them); the PR that makes a query pass updates both. A query that does not pass must
fail cleanly with exit code 4 (unsupported). All 22 pass today; the plan is recorded in
ADRs 0021 (DECIMAL), 0022
(joins, query blocks and uncorrelated subqueries) and 0023 (correlated subqueries). `tests/tpch/` generates the data
at test time ([testing.md](testing.md#data-derived-from-tpc-h)), and `tpch.status.sf0_01`, `tpch.status.sf0_1` and
`parallel.tpch.status.sf0_1` enforce the ratchet
([testing.md](testing.md#the-ratchet-of-the-queries-derived-from-tpc-h)). The last column names the work whose PR
completes the query; most queries also need the DECIMAL work of ADR 0021 before it.

| Query | Status | Completed by |
| --- | --- | --- |
| Q1 | pass | DECIMAL arithmetic, SUM and AVG (ADR 0021) |
| Q2 | pass | a correlated scalar aggregate over four shadowing tables, unnested by equivalence substitution (ADR 0023's Path 2) |
| Q3 | pass | inner joins (ADR 0022) |
| Q4 | pass | a correlated EXISTS, unnested into a semi join (ADR 0023's Path 1) |
| Q5 | pass | inner joins (ADR 0022) |
| Q6 | pass | DECIMAL arithmetic, SUM and AVG (ADR 0021) |
| Q7 | pass | derived tables (ADR 0022) |
| Q8 | pass | derived tables (ADR 0022) |
| Q9 | pass | derived tables (ADR 0022) |
| Q10 | pass | inner joins (ADR 0022) |
| Q11 | pass | uncorrelated scalar subqueries (ADR 0022) |
| Q12 | pass | inner joins (ADR 0022) |
| Q13 | pass | left outer joins (ADR 0022) |
| Q14 | pass | inner joins (ADR 0022) |
| Q15 | pass | uncorrelated scalar subqueries (ADR 0022) |
| Q16 | pass | uncorrelated IN and NOT IN subqueries (ADR 0022) |
| Q17 | pass | a correlated scalar aggregate whose outer table the subquery reads again (ADR 0023's Path 2) |
| Q18 | pass | uncorrelated IN and NOT IN subqueries (ADR 0022) |
| Q19 | pass | OR factoring for joins (ADR 0022) |
| Q20 | pass | a correlated scalar aggregate inside an uncorrelated IN subquery, correlating into that middle block (ADR 0023's Path 2) |
| Q21 | pass | a correlated EXISTS and a NOT EXISTS over the outer block's own table, with a non-equality residual (ADR 0023's Path 1) |
| Q22 | pass | a correlated NOT EXISTS inside a derived table (ADR 0023's Path 1) |

This workload is derived from the TPC-H Benchmark and is not comparable to published TPC-H Benchmark results, as this
implementation does not comply with all requirements of the TPC-H Benchmark.

## Queries derived from TPC-DS

The third workload is the 99 queries derived from TPC-DS, in DuckDB's dialect, as the pinned conda-forge package
`duckdb-extension-tpcds` provides them. Their text and the data are generated at test time and never committed
([ADR 0006](adr/0006-test-strategy-and-data-policy.md)); queries are referred to by their number (1-based). The ratchet
`tests/data/tpcds_status.json` lists the queries verified to pass against DuckDB, and `pass` below means exactly the
ratchet (`pixi run lint` compares them); the PR that makes a query pass updates both. A query that does not pass must
fail cleanly with exit code 4 (unsupported). `tests/tpcds/` generates the data at scale factors 0.01, 0.1 and 1
([testing.md](testing.md#data-derived-from-tpc-ds)), and `tpcds.status.sf0_1`, the eight shards
`tpcds.status.sf1.1of8` to `8of8` and `parallel.tpcds.status.sf0_1` enforce the ratchet. For a query that does not
pass, the last column lists every construct it needs that antb1 does not answer yet, in the order of
[ADR 0037](adr/0037-tpcds-roadmap.md)'s Plan, from that ADR's survey of 2026-10-31. In parentheses is the id of the Plan
item that completes the query: the one that answers the last of them. The window items (W) are those of
[ADR 0043](adr/0043-window-functions.md) (2026-11-18): W1 prepared the canary and frontend; W2 answers
whole-partition aggregates and completes six queries; W3 adds RANK and completes eight more; W4 adds running
ROWS aggregates and completes Q51, bringing the ratchet to **99/99**. ADR 0043 separately lists the broader Standard
SQL window backlog. The subquery items (SQ) are those of [ADR 0041](adr/0041-subqueries-and-decorrelation.md)
(2026-11-10), whose phase 8 order the Plan follows; phase 8 and the workload milestone of phase 9 are complete.

| Query | Status | Completed by / needs |
| --- | --- | --- |
| Q1 | pass | answered when the ratchet was added |
| Q2 | pass | round of a DOUBLE (FN2) |
| Q3 | pass | answered when the ratchet was added |
| Q4 | pass | `UNION ALL` (ADR 0036) |
| Q5 | pass | ROLLUP (RU3) |
| Q6 | pass | a correlated aggregate inside arithmetic in a WHERE comparison, joined back inner (SQ5a) |
| Q7 | pass | answered when the ratchet was added |
| Q8 | pass | `INTERSECT` (X4c) |
| Q9 | pass | scalar subqueries in a select list's CASE (SQ2a) |
| Q10 | pass | a correlated EXISTS under OR, next to a top-level correlated EXISTS (SQ8a) |
| Q11 | pass | `UNION ALL` (ADR 0036) |
| Q12 | pass | whole-partition window aggregates over grouped results (W2) |
| Q13 | pass | answered when the ratchet was added |
| Q14 | pass | scalar subqueries that select a CTE's column (SQ4a) |
| Q15 | pass | answered when the ratchet was added |
| Q16 | pass | answered when the ratchet was added |
| Q17 | pass | stddev_samp (AG2) |
| Q18 | pass | ROLLUP (RU3) |
| Q19 | pass | answered when the ratchet was added |
| Q20 | pass | whole-partition window aggregates over grouped results (W2) |
| Q21 | pass | a quotient of literals folded into DOUBLE (CT4) |
| Q22 | pass | ROLLUP (RU3) |
| Q23 | pass | `*` next to other select items |
| Q24 | pass | upper (FN4) |
| Q25 | pass | answered when the ratchet was added |
| Q26 | pass | answered when the ratchet was added |
| Q27 | pass | NULL items of `UNION ALL` branches (NL3) |
| Q28 | pass | cross products of one-row inputs |
| Q29 | pass | constant integer expressions in IN lists |
| Q30 | pass | answered when the ratchet was added |
| Q31 | pass | `ELSE NULL` as a `CASE` without `ELSE` |
| Q32 | pass | answered when the ratchet was added |
| Q33 | pass | `UNION ALL` (ADR 0036) |
| Q34 | pass | `ELSE NULL` as a `CASE` without `ELSE` |
| Q35 | pass | a correlated EXISTS under OR, next to a top-level correlated EXISTS (SQ8a) |
| Q36 | pass | rank() and window partition expressions (W3) |
| Q37 | pass | answered when the ratchet was added |
| Q38 | pass | `INTERSECT` (X4c) |
| Q39 | pass | stddev_samp (AG2) |
| Q40 | pass | an identity CAST (CT1) |
| Q41 | pass | a correlated COUNT subquery, joined back LEFT where its comparison can pass 0 (SQ6) |
| Q42 | pass | answered when the ratchet was added |
| Q43 | pass | `ELSE NULL` as a `CASE` without `ELSE` |
| Q44 | pass | rank() (W3) |
| Q45 | pass | an IN subquery under OR, through a null-aware mark join (SQ7a) |
| Q46 | pass | constant integer expressions in IN lists |
| Q47 | pass | window aggregates over whole partitions, rank() and windows over aggregates (W3, after W2) |
| Q48 | pass | answered when the ratchet was added |
| Q49 | pass | rank() (W3) |
| Q50 | pass | answered when the ratchet was added |
| Q51 | pass | running ROWS window aggregates over grouped output and in successive query blocks (W4) |
| Q52 | pass | answered when the ratchet was added |
| Q53 | pass | whole-partition window aggregates over grouped results (W2) |
| Q54 | pass | scalar subqueries that are not aggregates, as the bounds of a BETWEEN (SQ4a) |
| Q55 | pass | answered when the ratchet was added |
| Q56 | pass | `UNION ALL` (ADR 0036) |
| Q57 | pass | window aggregates over whole partitions, rank() and windows over aggregates (W3, after W2) |
| Q58 | pass | scalar subqueries that are not aggregates (SQ4a) |
| Q59 | pass | `ELSE NULL` as a `CASE` without `ELSE` |
| Q60 | pass | `UNION ALL` (ADR 0036) |
| Q61 | pass | CAST to DECIMAL(p,s) (CT2) |
| Q62 | pass | `*` next to other select items |
| Q63 | pass | whole-partition window aggregates over grouped results (W2) |
| Q64 | pass | answered when the ratchet was added |
| Q65 | pass | answered when the ratchet was added |
| Q66 | pass | `UNION ALL` (ADR 0036) |
| Q67 | pass | rank() (W3) |
| Q68 | pass | constant integer expressions in IN lists |
| Q69 | pass | answered when the ratchet was added |
| Q70 | pass | rank(), window ordering over aggregates and window partition expressions (W3) |
| Q71 | pass | `UNION ALL` (ADR 0036) |
| Q72 | pass | DATE plus an integer (CT5) |
| Q73 | pass | `ELSE NULL` as a `CASE` without `ELSE` |
| Q74 | pass | `UNION ALL` (ADR 0036) |
| Q75 | pass | `UNION` (X4b) |
| Q76 | pass | IS NULL (NL4) |
| Q77 | pass | a cross product of two multi-row relations (OJ4b, [ADR 0040](adr/0040-nested-loop-joins.md)) |
| Q78 | pass | round of a DOUBLE (FN2) |
| Q79 | pass | constant integer expressions in IN lists |
| Q80 | pass | ROLLUP (RU3) |
| Q81 | pass | answered when the ratchet was added |
| Q82 | pass | answered when the ratchet was added |
| Q83 | pass | answered when the ratchet was added |
| Q84 | pass | concat (FN5) |
| Q85 | pass | answered when the ratchet was added |
| Q86 | pass | rank(), window ordering over aggregates and window partition expressions (W3) |
| Q87 | pass | `EXCEPT` (X4d) |
| Q88 | pass | cross products of one-row inputs |
| Q89 | pass | whole-partition window aggregates over grouped results (W2) |
| Q90 | pass | NULL as a CASE value and CAST to DECIMAL(p,s) (CT2) |
| Q91 | pass | answered when the ratchet was added |
| Q92 | pass | answered when the ratchet was added |
| Q93 | pass | IS NOT NULL (NL4) |
| Q94 | pass | answered when the ratchet was added |
| Q95 | pass | answered when the ratchet was added |
| Q96 | pass | answered when the ratchet was added |
| Q97 | pass | `FULL OUTER JOIN` (OJ3) |
| Q98 | pass | whole-partition window aggregates over grouped results (W2) |
| Q99 | pass | lower (FN4) |

This workload is derived from the TPC-DS Benchmark and is not comparable to published TPC-DS Benchmark results, as
this implementation does not comply with all requirements of the TPC-DS Benchmark.
