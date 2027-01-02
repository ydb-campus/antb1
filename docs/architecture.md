# Architecture

antb1 is a small, single-process SQL engine over Parquet files. It is split into seven C++23 static libraries
(modules) and one binary, `antb1`. This page describes the code as it is today; the engine design beyond the first
SQL slice is still open (see [ADR 0003](adr/0003-engine-architecture.md)). Joins, derived tables, common table
expressions and uncorrelated subqueries are designed in [ADR 0022](adr/0022-joins-and-query-blocks.md): the executor
runs inner, left, semi, anti, null-aware anti, null-aware mark, mark, one-row and full joins as hash joins, a query
binds to the inner joins of the tables in its `FROM`, and the steps below change with the PRs that build the rest.

## Modules

`cmake/Antb1Modules.cmake` is the single source of truth for which module may depend on which module and which
external libraries it may link. `antb1_add_module()` fails the configure step on any other edge, and
`antb1_check_module_graph()` catches edges added around it. The table below must match that file exactly
(`pixi run lint` compares them); changing an edge is an architecture decision that needs an ADR.

| Module | May depend on | External libraries |
| --- | --- | --- |
| `common` | none | none |
| `sql` | `common` | none |
| `plan` | `common`, `sql` | Arrow |
| `io` | `common`, `plan` | Arrow, Parquet |
| `exec` | `common`, `plan` | Arrow, ArrowCompute |
| `engine` | `common`, `sql`, `plan`, `io`, `exec` | Arrow, ArrowCompute |
| `cli` | `common`, `engine` | Arrow, CLI11 |

The table names CMake packages. Arrow's targets also carry the linkage (`ANTB1_ARROW_LINKAGE`): `Arrow::arrow_shared`,
conda's shared libraries, in every preset but one, and `Arrow::arrow_static` in preset `static`, the standalone release
binary, which links Arrow and its dependencies statically ([ADR 0033](adr/0033-standalone-static-binary.md)).

Responsibilities:

- `common`: invariant checks (`ANTB1_CHECK`, `ANTB1_DCHECK`), checked integer narrowing (`TryNarrow`, `Narrow`),
  `SourceSpan`, the `Int128` helpers, UTF-8 validation (`Utf8SequenceLength`, shared by the lexer, the JSON output and
  the test harness), the ordered, owning `antb1::Json` value used for plans, and the version string. Arrow-free.
- `sql`: lexer, hand-written recursive-descent parser, AST with source spans, canonical unparser (`ToSql`) and
  `EqualIgnoringSpans`. Arrow-free; errors are `std::expected<T, sql::ParseError>`
  ([ADR 0008](adr/0008-parser-and-unparser.md)).
- `plan`: logical types and their Arrow mapping, the `plan::Table` interface, the case-insensitive `Catalog`, the binder
  with exact literal folding (`binder.h`, `literal.h`) and its private name scopes (`src/plan/scope.h`: the bindings of
  a query block and the name rules of [ADR 0022](adr/0022-joins-and-query-blocks.md)) and join order
  (`src/plan/join_order.h`). By default the binder supplies an initial order and DPhyp searches
  eligible regions after unnesting. DPccp can instead search connected blocks during binding.
  Both searches are bounded at 12 inputs. Within each search, `join_graph.h` identifies input occurrences and predicates.
  `join_statistics.h` provides row counts, ranges and distinct-count estimates. `join_cost.h` prices each split
  and separately estimates the rows used to choose the build side. These private interfaces are shared under
  [ADR 0044](adr/0044-dphyp-join-order.md). The private DPhyp search in `src/plan/dphyp.h` accepts a supplied
  hypergraph, enumerates connected splits and costs both orientations bottom-up. Tests compare it with exhaustive
  enumeration. The private region builder in `src/plan/join_region.h` traces direct projections by column ID,
  numbers each input occurrence separately and records the original splits and predicates. It can rebuild
  the same join tree, including aliases, across nested query blocks. `inner_join_search.h` searches one
  such inner region over safe scan, filter and compute inputs. It infers keys separately for ordinary and
  NULL-safe equality. A total comparison can connect two sets of inputs, such as a sum over two tables
  compared with a third. The winning tree applies each residual once and restores the original output IDs
  and order.
  For regions containing outer joins, existence and membership tests or scalar subqueries, `join_conflicts.h`
  derives CD-C eligibility sets and conditional conflicts from the original tree. `directed_join_search.h`
  checks each oriented split before costing it. It keeps all conditions of a join together so a single
  right row must satisfy both keys of a two-key SEMI. FULL joins require ordinary equality keys and no
  residuals. Two such joins can rotate because both predicates reject NULL padding of their shared
  input. FULL cannot rotate through other kinds. Swapping a FULL join reverses its keys and prices
  the new right input as the build.
  MARK, NULL-aware MARK and NULL-aware ANTI can move past an independent INNER join on the probe side.
  Their complete matching input stays on the right. A mark belongs to the join that produces it.
  A consumer must see that mark, including through a direct alias. Each mark preserves the probe
  count. For `NOT IN`, the cost model accounts for an empty matching input and NULL keys before
  estimating key coverage.
  SINGLE and ONE-ROW also preserve the probe count and can move only past independent INNER joins.
  SINGLE needs equalities covering every ordinary grouping key on the right, following direct aliases.
  Grouping guarantees at most one match even for NULL-safe keys. Distinct-count estimates alone cannot
  rule out a second match. ONE-ROW needs a global aggregate or an exact metadata count. Its alternative
  probe inputs give the same operator several discovery edges. A plan attaches it exactly once.
  Both proofs restrict calls to `COUNT(*)`, `COUNT(column)`, `MIN` and `MAX`. Each global call returns
  a value even on empty input (zero or NULL) and can process a second row without a cardinality error.
  Folding a scan's `COUNT(*)` to an exact metadata count preserves this guarantee. Filters and computations
  below the aggregate must be safe to evaluate or skip. A `SINGLE_VALUE` check can fail on the second
  row, so it stays in place even when an empty join could skip it.
  The memo distinguishes applied operators, visible inputs and marks, estimated
  rows and whether the probe can stream. In a directed region these properties also identify the
  live build columns. [J13](adr/0044-dphyp-join-order.md#j13-directed-join-costs) groups columns
  by source and uses, then prices retention and gathers on the executable build side.
  [J14](adr/0044-dphyp-join-order.md#j14-overlapping-build-memory) carries peak and retained
  bytes for overlapping builds. Both searches prefer plans that fit the session limit. Within
  the same budget class they minimize work and keep the initial tree on ties. The inner search
  can use a single entry per subset if all orders fit and preserve the same row count.
  [J15](adr/0044-dphyp-join-order.md#j15-filtered-inner-joins-and-aggregate-inputs) combines equality and
  `IN` filters on distinct known domains in multiway inner regions. After search, an aggregate
  can read the reordered inputs by ID without an intervening permutation. Pruning can then
  discard unused build columns before positions are resolved.
  The session calls `BindAndOptimize` for queries, plans and benchmarks.
  [J17](adr/0044-dphyp-join-order.md#j17-sharing-column-statistics) shares a single `RowEstimates`
  across binding, join search and a possible DPccp rebind. It caches ranges and domains by table
  handle and physical field. Each alias keeps its own filters and row estimates.
  With the default `cost` or explicit `--join-order dphyp`,
  an outermost LIMIT or positive OFFSET can select DPccp on the first bind. The slice covers all
  joins even after it moves through projections or computations. A nested slice alone leaves siblings
  eligible for search. [J16](adr/0044-dphyp-join-order.md#j16-binding-once-under-an-outer-limit) tracks
  the largest FROM list reachable from each block, reusing a CTE's count at every reference.
  A subquery expression or a UNION ALL with a literal output keeps the provisional path
  if its own subtree can contain a multiway join. After unnesting, a surviving DPccp
  component of 3 to 12 inputs or a reserved key scan selects the original DPccp aggregate placement
  for a statement bound this way. [J20](adr/0044-dphyp-join-order.md#j20-preserving-aggregate-placement-errors)
  also keeps the original placement phase when a partial or its argument could fail on
  rows a join discards. It reuses the bound tree if its order is final, or asks the
  statement planner for one DPccp rebind if a provisional order survives. Otherwise
  DPhyp still defers partial aggregates.
  On the ordinary path the DPhyp binder constructs greedy multi-input blocks and keeps DPccp's
  binary orientation without a memo.
  Unnesting, arithmetic normalization, pruning, group-filter pushdown and the dependency check precede
  join search. In `post_unnesting_search.cc` the planner tries the largest eligible join region through
  direct projections. When a region is ineligible it looks for independent regions below safe consumers.
  LIMIT, windows, unsafe expressions, order-sensitive aggregates and guarded builds stop the walk.
  A single INNER keeps its binder build side. [J18](adr/0044-dphyp-join-order.md#j18-searching-below-a-fixed-inner-join)
  lets a fixed, keyed INNER without residuals keep that choice above a provisional child after
  checking both inputs down to the scans. Each child still needs its own search proof.
  [J19](adr/0044-dphyp-join-order.md#j19-promotion-assessment) checks physical DECIMAL bounds for
  widening casts and implicit CASE conversions, including in residuals. A tie keeps the initial order.
  Search allows up to 12 inputs, one million work units and 65,536 memo entries per region.
  A search budget limit, a missing complete plan or an unverified initial order discards all choices for the statement.
  This includes a provisional estimate that could reverse a declined parent join's build and expose a
  failing sibling. A close build that needs a bounded key scan leaves the read budget to the final bind.
  In each case the statement planner binds once more with DPccp and fresh IDs. It also checks unnesting
  refusals against the original traversal when the provisional order could change the reported span.
  After a successful search, aggregate placement checks the normalized expressions against unmatched rows,
  allocates fresh IDs and refreshes column demand before UNION placement. Sharing checks protect reusable
  aggregates throughout. If the plan changed, the pre-search tree remains available for retry.
  When a final lookup precomputes part of a residual, the session first retries a memory failure
  with that lookup build and the full residual. This preserves a smaller build when evaluating
  predicates on unmatched rows needed too much temporary memory.
  If a bounded execution runs out of memory and the retry would still contain a provisional greedy order,
  the session builds a DPccp plan on demand for that same retry. It takes the DPccp tree from before the
  memory-sensitive alternatives, since a different branch might have exhausted the budget. A failed replan
  or a guarded build rejection keeps the saved plan.
  Use `--join-order dpccp` to restore the previous binder search. `greedy` retains its existing order.
  Optional [join search details](benchmarks.md#diagnosing-join-search) attach a reason and a path to
  each decision. They follow the provisional plan through sharing trials, separately identifying
  blocked branches and branches left unvisited after fallback. The inventory never runs a search.
  See the [measurements](dphyp-comparison.md) and [benchmark counters](benchmarks.md#comparing-join-orders).
  In a fact-led join chain, the binder can refine a close hash-build decision or one that could reverse
  because the dimension's key domain is wider than the fact's. It compares unique integer keys selected by
  one to eight integer equalities with the fact row groups' footer ranges. Before requesting a read,
  it checks whether matching every fact row could meet the twofold margin for a build switch. The binder
  shrinks the key buffer to the selection and caches it by table, field and sorted equality conditions.
  For each selection, it estimates overlap once per fact table and key column. The read budget from
  [ADR 0026](adr/0026-join-performance.md#bounded-build-side-refinement) remains 100,000 dimension rows and
  four dimension row groups per bind. When a build changes, the binder recomputes later estimates
  in join order, applying each join's own selectivity.
  An inner join matching the full tuple of an `INTERSECT DISTINCT` can produce at most one match per row
  of the other input. The binder carries that bound through filters and direct column projections,
  including filters that compute a predicate but preserve the key columns. It applies the bound
  before estimating enclosing outer joins or deciding whether to push down semi joins.
  The logical plan (`logical_plan.h`; a `Join` and a
  `DependentJoin` have two inputs, a `UnionAll` ([ADR 0036](adr/0036-union-all.md)) and a `SetOperation` ([ADR
  0039](adr/0039-set-operations.md)) one or more, every other node at most one), the join kinds and their table of
  properties (`join_kind.h`: which columns a kind outputs, which rows it pads, filters or drops, its keys and residuals,
  the side it may build on), which every rule that tells kinds apart reads -- the binder's outer join unit (a `LEFT
  JOIN`, or since ADR 0037's OJ3 a `FULL JOIN`), the optimizer, aggregate placement, the physical planner and the hash
  join -- rather than a list of kinds (ADR 0037's OJ1), the rule optimizer (`optimizer.h`), EXPLAIN, and the error
  boundary between `std::expected` and `arrow::Status` in `src/plan/include/antb1/plan/sql_status.h` ([ADR
  0005](adr/0005-error-boundary.md)).
- `io`: `io::ParquetTable`, which implements `plan::Table` over one or more Parquet files with identical schemas,
  and glob expansion. Its `Scan` reads the requested top-level fields file by file (one `parquet::arrow::FileReader`
  at a time, single-threaded, mapping each field to its Parquet leaf columns, without pre-buffering, so it holds
  about one row group of the scanned columns rather than every chunk read so far) and converts the batches to the
  engine view: UTF8 and large strings to binary without UTF-8 validation, FLOAT to DOUBLE, a USMALLINT or INTEGER
  column read as DATE to date32. Every Parquet exception and read failure becomes an `IOError` here. The footers
  read at `Open` are kept and reused by every scan; a file whose size or footer bytes changed since is an
  `IOError`. Each execution has a `plan::ScanContext`: the first reader of a file compares the full footer,
  and later parts share that successful validation while the open descriptor's device, inode, size, modification
  time and change time remain equal. A changed fingerprint requires another full comparison. At successful
  completion, after readers close and before results return, the context compares every used file's full footer
  again: timestamp granularity must not hide a footer rewrite. Different files are checked on the query's existing
  executor, with at most its configured thread count in flight; memory pressure reduces concurrency and a check
  that runs out of memory in parallel is retried alone. The first error in file order is returned after all workers
  stop. Every new execution also compares the footer again,
  even when these attributes are unchanged. C++ calls to `Table::Scan` or `Table::ScanPart` that omit a context
  validate independently; SQL execution supplies the context automatically. Validation retains no file handle
  or query-pool buffer; parts keep independent readers and their
  column reads run concurrently. Files must remain stable during an execution: these checks detect observed
  changes but do not provide a transactional snapshot against concurrent writers. Callers that supply their own
  scan context must finish its readers and call `ScanContext::Finish` before accepting the results; without an
  executor runner that call checks files serially.
  Both scan paths use Arrow's Parquet page parser and column decoders. For large, flat, plain INT64 chunks
  compressed with Snappy, `src/io/snappy_pages.h` reads V1 page bodies into a reusable query-pool buffer.
  The raw decoder in `src/io/snappy.h` can combine a short literal and a copy into one eight-byte value.
  It checks the block length against the page header and bounds each read, write and back-reference.
  Dictionary, encrypted and V2 pages stay with Arrow's decompressor.
  The table's parts (`plan::Table::num_parts`, `part_rows`, `ScanPart`), the units of parallel work of
  [ADR 0013](adr/0013-parallel-execution.md), are its row groups with rows in file order; scanning them one after
  another gives the rows of `Scan`. Other tables are one part by default. A part's footer statistics are the exact
  min, max and NULL count of an integer-valued column (`part_stats`, for skipping parts) and the distinct count a
  writer stored for a column (`part_distinct_count`, a hint for the join order: DuckDB stores one for each
  dictionary-encoded column chunk, parquet-cpp none). A part can also be scanned with a
  `plan::ScanFilter` (filter pushdown, [ADR 0020](adr/0020-filter-pushdown.md)): for flat integer, DATE, DOUBLE and
  VARCHAR columns (`supports_scan_filter`), `src/io/filtered_scan.cc` reads the row group through Parquet's column
  readers, applies the filter to the filter's columns as it decodes them (strings as views into the decoded pages,
  piece by piece) and copies only the rows that pass, for every column.
- `exec`: pull-based, batch-at-a-time physical operators (`TableScan`, `Filter`, `Compute`, `Project`,
  `ScalarAggregate`, `GroupAggregate`, `GroupingSets`, `Sort`, `Limit`, `RowCount`, `UnionAll`, `SetOperation`; see
  [Execution](#execution)), the exact aggregate states (scalar and grouped), the row comparator and sort buffer, the
  join hash table (`JoinTableBuilder`, `JoinTable`) and the hash joins' operators (`JoinBuild`, `BuildsFirstOperator`,
  `HashJoinOperator`, which the physical planner plans every join with; see [Execution](#execution)), the physical
  planner and `Drain`. It scans only through `plan::Table` and never depends on `io`.
- `engine`: `engine::Session` (owns the catalog, calls `arrow::compute::Initialize()`, runs parse, bind, plan and
  execute) and the canonical value formatter used for every output format.
- `cli`: the CLI11 command line (`query`, `explain`, `schema`, `bench`, `version`, `tui`), error reporting and exit codes;
  `bench` writes ClickBench's result JSON ([benchmarks.md](benchmarks.md)), and `version --verbose` names the build
  behind a binary (commit, flavor, compiler, CPU baseline, Arrow's build and codecs; ADR 0033). The `antb1`
  executable is `src/cli/main.cc` with `src/cli/cpu_guard.cc`, the check of a raised CPU baseline.
  The private terminal adapter for [ADR 0047](adr/0047-interactive-sql-workspace.md) owns POSIX terminal modes,
  decodes input across reads and draws clipped, escaped text. The executable supplies the workspace hook
  only when stdin and stdout are terminals and `TERM` is nonempty and different from `dumb`. After argument
  validation, `RunCli` uses that hook for explicit `tui`, bare `antb1`, `schema` without tables, and `query` or
  `explain` without a SQL source or with `--interactive`. Under the [entry rules](sql-subset.md#interactive-sql-editor),
  `--interactive` loads supplied SQL into the editor and requires a usable terminal. Otherwise, supplying
  `-c` or `-f` keeps the one-shot stream path, even for stdin or an empty source. Interactive entry
  rejects output and trace options before file creation.
  The controller selects the initial tab or registration form without submitting SQL. It manages pane focus,
  layout, scrollable help and the searchable command palette. The terminal decodes SGR mouse reports and
  restores reporting modes on normal and interrupted exits. `--no-mouse` leaves those modes untouched.
  Mouse handling uses the rendered tab, shortcut, editor and grid positions. Footer actions follow the
  same keyboard dispatch and busy screens. The editor keeps SQL, selection and undo history
  in memory. The workspace creates one engine session inside the terminal lifetime.
  Startup and interactive registrations use the same Parquet registration helper as one-shot commands.
  The browser reads column names and logical types from the session catalog using the same helper as `schema`.
  F5 through F8 submit a selection or the whole buffer synchronously. F5 calls `Session::Execute`.
  F6 (logical), F8 (physical) and F7 (analyze) call `Session::ExplainJson` and render the returned
  document with `engine::FormatPlan` in text mode. The workspace translates diagnostic spans to buffer offsets
  and keeps the last 100 distinct nonblank submissions in memory. Each tab caches its submitted SQL, output
  and scroll position. Switching tabs only reads that state. Plan views and diagnostics share a text
  pager that indexes line and match offsets in bytes and clips by terminal display width.
  The results grid owns the `QueryResult`, including the memory pool backing the Arrow table. It lazily
  builds an Arrow chunk resolver for each displayed column. Visible cells use chunk-local indices and
  `engine::FormatValue`, with raw text previews clipped directly from Arrow buffers to avoid copying
  large strings. The cell viewer wraps one value at the terminal width.
  Editor changes and successful registrations mark all cached output stale. Run and Analyze destroy the
  previous grid before execution so its buffers no longer count against the session memory limit.
  Both dry plans preserve the grid.

`common` and `sql` never include Arrow, so the front end stays small, fast to build and easy to fuzz.

```mermaid
graph TD
  cli --> engine
  engine --> exec
  engine --> io
  engine --> plan
  engine --> sql
  exec --> plan
  io --> plan
  plan --> sql
  sql --> common
```

Every module except `common` may also depend on `common` directly; those edges are left out of the diagram.

## Query lifecycle

The [optimizer pipeline](optimizer-pipeline.md) lists the logical passes in execution order and
shows how unnesting, DPhyp search and DPccp fallback interact in steps 4 and 5.

A query such as `antb1 query -c "SELECT COUNT(*) FROM t" --table "t=/data/part_*.parquet"` runs through these
steps (only step 7 uses more than one thread):

1. `cli` parses the command line, reads the SQL (`-c`, `-c -` for stdin, or `-f`) and creates an `engine::Session`,
   which calls `arrow::compute::Initialize()`.
2. `--table NAME=PATH[,PATH|GLOB]` registers an `io::ParquetTable`: globs expand to a sorted file list, every
   footer is read, schemas must match, and column overrides such as `--clickbench` (EventDate as DATE) apply. No
   data pages are read at this point.
3. Parse (`sql::Parse`): tokens, then a `SelectStatement` AST with spans; expressions are trees (`sql::Expr`), parsed
   by precedence climbing with a depth limit, and the FROM clause is a flat list of items (tables, paths or derived
   tables, with their aliases and joins). A derived table and each query of a `WITH` list are `SelectStatement`s of
   their own, held in heap boxes, and every such nested query counts against the same depth limit. A compound
   (branches joined by `UNION`, `INTERSECT` or `EXCEPT`, each a block or a parenthesized query) keeps its branches in a
   flat list of boxes, each with the operator written before it and one level below it, and owns the `WITH` list
   before them and the `ORDER BY`, `LIMIT` and `OFFSET` after them ([ADR 0036](adr/0036-union-all.md),
   [ADR 0039](adr/0039-set-operations.md)); `sql::SetOperationTree` gives DuckDB's tree of it, whose levels (each
   change of operator or quantifier can nest one, and a run of `INTERSECT` after a `UNION` or `EXCEPT` sits one
   below it) count against the depth limit too. Syntax outside the
   grammar is a `kUnsupported` error with the span of the offending token. The engine converts a parse error with
   `plan::ToArrowStatus` into an `arrow::Status` that carries a `SqlErrorDetail`.
4. Binding starts in `plan::BindAndOptimize`. What the binder does not answer yet
   (an `IN` subquery outside a condition of `WHERE`, of an
   inner `ON` or of `HAVING` and outside a `CASE WHEN` of a select item, `GROUP BY` key, aggregate argument or `ORDER
   BY` item (the parser refuses the quantified comparisons other than `= ANY`, `= SOME`, `<> ALL` and `!= ALL`, which
   it reads as IN and NOT IN); a scalar subquery or an `EXISTS`
   outside a condition of `WHERE`, of an
   inner `ON` or of `HAVING` and outside the select items, `GROUP BY` keys, aggregate arguments and `ORDER BY` of a
   block (ADR 0041's SQ2; an `EXISTS` there only in a `CASE WHEN`), a scalar one inside a grouping-set element or as an
   aggregate's whole argument; a lateral reference, more
   than 256 relations counting every sub-plan and every subquery, a compound's own `ORDER BY`, `LIMIT` or `OFFSET` and
   a subquery over one (ADR 0036's X5), many expressions) is `kUnsupported` before
   any name resolves, over every
   block the statement reaches — its own, each derived table's, each subquery's, each compound's blocks, and the body of
   each CTE something references; then each FROM item resolves, in FROM order, one binding per item in the block's scope
   (`src/plan/scope.h`: its rule-1 name — its alias, else a CTE's name as written, else a table's name as written, else
   a path's file name, else `unnamed_subquery` for a derived table without one — and its columns' ids, types and FLOAT
   flags). A derived table and a CTE reference are each bound as a sub-plan of their own, recursively, from the one id
   source, and a CTE is bound once per reference; a name only an enclosing block has exits 4 (rule 9), while a `t.*`
   names a FROM item of its own block only and is a bind error otherwise, as in DuckDB (exit 4 when it names a STRUCT
   column instead, whose fields DuckDB expands). A compound of `UNION`, `INTERSECT` and `EXCEPT`, `ALL` or not, binds
   each leaf of its tree so (a block, or a parenthesized query with its own `WITH` list or tail; a parenthesized run of
   one operator is spliced into the run around it), in its own CTE frame and scope, checking a run's column counts in
   DuckDB's order, then folds their types along the tree (a run of `INTERSECT` or `EXCEPT` as binary nodes) and casts
   each leaf of another type once, straight to the root's type: a run of `UNION ALL` becomes a `UnionAll` node and each
   maximal region of the other operators one `SetOperation` node (`SetOperationBinder`, [ADR
   0036](adr/0036-union-all.md), [ADR 0039](adr/0039-set-operations.md)). Columns resolve there, an `ON` seeing only its
   own join group and the comma siblings before it ([ADR 0022](adr/0022-joins-and-query-blocks.md) rule 10); types are
   checked, and every `WHERE` literal is folded exactly into its column's type ([Binding](sql-subset.md#binding)). Each
   element of `WHERE` and of an inner `ON` first gives up the conjuncts every branch of a top-level `OR` shares, `(A AND
   X) OR (A AND Y)` becoming `A AND (X OR Y)` one level deep (`src/plan/or_factoring.h`), so that an `OR` can connect a
   join graph. Each conjunct then goes to the relations it reads: one relation filters that relation's own branch, a
   cross-relation equality whose sides share one key type (each side computed and cast to it on its own branch where
   it must be, or above the outer join unit that pads it) becomes a join key, and anything else over two or more
   relations becomes a join's residual. An accepted `IN` subquery conjunct takes neither route: its query is a
   sub-plan of its own and the conjunct becomes a semi or null-aware anti join above the block's inner joins, in the
   order the conjuncts are written -- or, for a `WHERE` semi join whose key reads one relation, on that relation's own
   branch below them (ADR 0029's D0). Nor does a conjunct that holds an uncorrelated subquery's value or `EXISTS`
   ([ADR 0041](adr/0041-subqueries-and-decorrelation.md)'s SQ1): the value is a one-row join in the block's slot above
   its inner joins (a padded unit's left input has a slot of its own), bound once per slot, so a subquery written alike
   twice reads one join, and the conjunct is a `Compute` of what it computes and a `Filter` after that join, in the
   order written. An `IN` subquery inside such a conjunct (SQ7a) is a null-aware mark join in the same slot, its
   BOOLEAN read like a value, bound once per slot by its set and its bound probe, so `IN` and `NOT IN` share it; one
   the select list binds (its bare aggregate items before `WHERE`, its other items after `WHERE` and `GROUP BY`, all
   before `HAVING`) waits in the slot's tail above the filters of `WHERE` and `HAVING`, as does a correlated value's
   dependent join the select list binds (SQ5b), until a later clause that reads it moves it below that clause's own
   entry. A correlated `EXISTS` under `OR`, `NOT` or `CASE` (SQ8a) is a dependent mark join in the slot, its BOOLEAN
   mark read like a value and bound once per slot as a correlated value is; the unnesting lifts it into a mark join
   keyed on its correlation, as it lifts a top-level `EXISTS` into a semi join. SQ8b carries the correlation
   representatives through grouping and DISTINCT, and counts surviving rows per binding for OFFSET. A static
   aggregate uses the existing LEFT join and empty values, with a constant presence value that HAVING makes NULL
   when it rejects the row; EXISTS tests that presence, not whether an aggregate result is NULL. HAVING membership
   joins become marks before this step, so they also evaluate the aggregate row over empty input.
   A join graph no key connects is a cross
   product ([ADR 0040](adr/0040-nested-loop-joins.md)): a relation the keys leave out that is a sub-plan of exactly one
   row (an aggregate without groups) that no key, no residual and no conjunct of its own branch reads joins above the
   others as a one-row join, and the parts the keys connect are crossed left-deep, each the build of an inner join
   without keys (a nested loop), the largest part the probe. The binder chooses an initial tree using
   footer row counts, integer ranges and distinct-count hints (`src/plan/join_order.h`). The default can
   replace that tree after unnesting. Each join builds on its right input unless that side is estimated to be
   much larger. `HAVING` binds against the aggregate output and becomes a `Compute` of its operands and a
   `Filter` directly above it, then a join for each subquery conjunct of it, all below the `Compute` of the select list
   and `ORDER BY` (DuckDB filters `HAVING` before it computes the select list). The result is a
   `plan::LogicalPlan`: a tree of immutable nodes in a `std::variant` (`Scan`, `Filter`, `Compute`, `Project`,
   `Aggregate`, `GroupAggregate`, `Sort`, `Limit`, `RowCount`, `Join`, `DependentJoin`, `UnionAll`, `GroupingSets`,
   `SetOperation`) plus the output columns.
   `GroupingSets` (ROLLUP, CUBE and GROUPING SETS, [ADR 0038](adr/0038-grouping-sets.md)) holds the distinct keys, the
   sets as lists of key indices, the calls and the GROUPING calls; no SQL binds to it before ADR 0037's RU3. A
   correlated subquery binds to a `DependentJoin`, whose right input reads columns of its left input as free variables
   (`plan::FreeVariables`). A `UnionAll` concatenates two or more inputs, each the plan of a block of its own, into new
   columns of one type each ([ADR 0036](adr/0036-union-all.md)); the optimizer may leave it one. `SetOperation` answers
   one tree of UNION, INTERSECT and EXCEPT, ALL or not, over one or more inputs: new columns of one type each, every one
   of them a key, and the tree as a postfix formula over the inputs ([ADR 0039](adr/0039-set-operations.md)); the binder
   makes one per maximal region of `UNION`, `INTERSECT` [`ALL`] and `EXCEPT` [`ALL`] since ADR 0037's X4b to X4d. Every
   column gets a `plan::ColumnId` where it is created (a field, a computed expression, an aggregate call or key, a
   select item), and a column reference names the column it reads by id and by its position in the input ([ADR
   0022](adr/0022-joins-and-query-blocks.md)).
5. `plan::BindAndOptimize` calls `OptimizeBoundPlan`. Its first pass, unnesting (`src/plan/unnesting.h`), replaces
   every `DependentJoin` with ordinary joins or rejects the query with exit code 4, so no later rule and no operator
   meets one (ADR 0023): one rule table, read by the join's kind traits, with a rule per node type on the way to the
   correlated filter and substitution as its terminal step (ADR 0041's decisions 16 to 20). A scalar subquery's
   aggregate is joined back inner only where the consumer proof shows the condition over it rejects its value over
   no rows, and `LEFT` otherwise, the select list, a `HAVING` (a `CASE`) and a `COALESCE(count, 0)` above the join
   (decisions 19 and 21, SQ6). The proof walks up from the join through Computes, Filters that decide nothing and
   joins reached from their left input that pad no left row, to the first Filter that rejects that value (decision
   20, SQ5a); then
   the conditions of a `Filter` over a `UnionAll` go on top of each of its inputs, and an input whose constants make
   one never true is ruled out (a union of one input stays a union; of none, its first input stays, under a `FALSE`
   filter: ADR 0036's X7a); `COUNT(*)` without `WHERE` to `RowCount`; a `GROUP BY` key computed only from other
   (not DOUBLE) keys is dropped from the `GroupAggregate` and computed once per group above it, unless a `Limit`
   without a `Sort` reads it (ADR 0018);
   a selective inner equijoin below a left join, on its preserved input, when the inner join uses only that
   input and the dimension. Both joins require ordinary equality keys and inputs that the optimizer can safely
   skip. The inner join's estimated output must be smaller than the original left join's filtered probe input.
   After all such moves, the optimizer compares the reduced preserved input with the right input using
   the binder's LEFT join build threshold. Choosing a left build earlier would block later moves.
   A single ordinary equality on the NULL-supplying input of a left join can instead turn both joins into inner
   joins and build from the restricted input. The estimate must predict a build no larger than half the smaller
   of the original inputs. If the build exceeds that bound at runtime, the session discards the attempt and
   retries the original order, including for queries with no memory limit.
   `Limit` moves below `Project` and `Compute`. Unless a DPhyp search is pending, eligible grouped
   aggregates become partials on one input of a join here (ADR 0032's G2b). The optimizer rewrites integer
   arithmetic in every `Compute` and join residual as DuckDB's expression rewriter
   computes it (the constants of a `+` or `*` chain first and folded, `x + 0` as `x`: docs/sql-subset.md; the binder
   reads the same rewrite before it moves a comparison's constants or rewrites a `SUM`). Projection pruning follows (a
   `Scan` reads only the fields used above it; a `Join` asks both
   inputs for what is used above it plus its keys and residuals; a `Project`, a `UnionAll` and a `SetOperation`
   keep every output, each asking its inputs for the columns it maps). Integer/DATE key equalities then move below
   grouping and direct projections, and grouped-input restrictions propagate across compatible join keys (only
   from the preserved side of a LEFT join). Limits, windows, grouping sets and potentially failing computations
   remain barriers; new filters over `UNION ALL` use its branch rule. Pruning runs again to refresh column demand.
   After this second pruning pass and the dependency check, a pending DPhyp search chooses a join order and applies
   deferred partial aggregation to the resulting tree.
   The optimizer can turn a left equijoin into an inner join when a filter directly above it rejects the rows
   padded with NULLs and neither the filter nor the inputs can raise a value error. A selective join on the
   preserved input can move below this filter first. The optimizer then moves right-only conjuncts into the
   right input and chooses a build side from the updated estimates. Ordinary comparisons, membership tests,
   pattern tests, `IS NOT NULL`, and Boolean column tests prove rejection when they read a padded column.
   Joins with NULL-equal keys or residuals and filters separated from the join by a projection or computation
   are outside the rule. The pass runs before later filter pushdown.
   Aggregate placement and grouped-key pushdown check whether every consumer of a reusable aggregate still
   shares computation after the rewrite. A shared inner partial qualifies even if the outer groups now differ.
   When a consumer loses reuse, the optimizer retries with the affected producers protected. It keeps the original
   pushdown when a filter eliminates a union branch or crosses an aggregate that can raise a numeric or temporal
   range error. Both planning stages use the same input-row and result-size criteria for aggregate reuse.
   Once a producer is chosen for sharing, the physical planner checks its readers' filters. If every reader
   requires an equality or a finite list on the same integer or date grouping key, the producer can restrict
   that key to the union of their values. The planner considers reader lists of up to nine values and
   applies the combined list only when it also fits that limit. This bounds the comparisons per input row
   before aggregation. Each reader still applies its own filter. The planner can trace a reader's
   grouping key through a projection, a filter or a computation when skipping excluded groups
   preserves expression evaluation errors. A projected alias must read the input slot identified by
   its column ID. Once a projection or computation materializes a selection, later predicates see
   only the surviving rows, so the planner can retain the earlier key restriction. Readers selecting
   different periods can share one aggregate over those periods even when they also filter on a computed measure.
   A reader that needs the full range prevents a shared restriction on that key. The restriction can pass
   through a distinct union into each input, and through safe computations to a scan. A checked aggregate
   retains its input. For narrow exact addition or subtraction, bounds from every scan part can prove that
   both operands, including a nullable join input with a `COALESCE` fallback, fit throughout evaluation.
   For a single-key inner join probing direct scan projections under `UNION ALL`, a grouped aggregate
   can also move into the branches. Conditional sums with a build-side predicate and a narrow fact
   measure first group each branch by its join key when the estimated partial count, bounded from the
   footers, is at most one eighth of the probe rows. Conditions sharing a measure reuse one partial.
   The ordinary join still applies its multiplicity and NULL semantics. Otherwise branch-local joins
   and mergeable aggregates need a 20% estimated saving after duplicate builds, part tasks and both
   levels of merging. The estimate credits at most four workers per branch and accounts for its largest
   part. Both placements bound SUM magnitudes and screen their group-state workspace against the session
   budget. Under a finite limit, an out-of-memory error releases the candidate and retries the original
   plan once before returning any rows.
   The logical optimizer can move a grouping-key equality through arithmetic that
   is safe on every input row. For decimal addition and subtraction, it checks the bounds of
   each scanned operand across every row group and requires the result type to have room for
   rescaling and a carry. Ordinary floating-point arithmetic can pass the same check when
   both operands can be evaluated and converted safely.
   After pushing a grouping-key equality, the optimizer can build an inner join on the
   filtered groups so a multi-part scan probes it and the next aggregate can group in parallel.
   Every grouping key except the ordinary join key must be fixed. Exact scan bounds must cover
   the grouped key range, and its maximum number of matchable groups must fit the configured
   build-side ratio. The fixed-width values in a grouped row must fit within the width of the
   scan columns needed for the final grouping, counting only the offset for a string. The
   choice applies at every thread count to preserve the probe and accumulation order. A
   finite memory limit keeps the previous build side for an OOM retry.
   An integer or DATE equality against an uncorrelated scalar subquery can move into the
   build of a key join. The executor prepares that build first to preserve the scalar
   subquery's cardinality check. The filtered build can supply a key filter to its probe
   scan. If preparing the reordered build exhausts a finite memory budget, the session
   retries the original build order.
   A comparison against a completed aggregate such as a decimal sum or an integer count can also
   run on the grouped probe of a residual-free inner join. The planner moves the filter as a whole
   when its predicates can safely read the probe alone. The aggregate still evaluates every input
   row, and only qualifying groups reach the join. The filter stays above the join when moving it
   could hide a row from an error-producing predicate or pack a later row into a batch evaluated
   before a limit is satisfied. A scalar aggregate consumes its input before emitting one row,
   so a limit above it cannot observe its input batches. Group cardinality estimates and shared-reader
   key lists continue to require their own proofs of which grouping-key values can survive.
   Every rule visits every input of a node
   (`plan::InputsOf`, `plan::WithInputs`). The binder and
   every rule refer to columns by id only, and columns keep their ids through every rule. The last step of both
   `Bind` and `Optimize`, `plan::ResolvePositions`, sets every position from the ids; the executor reads positions
   only.
6. Physical plan (`exec::BuildPhysicalPlan`): an exhaustive `std::visit` turns each logical node into an operator
   over the operators of its inputs; a `Limit` over a `Sort` becomes one top-N `SortOperator` (over a partitioned
   `GROUP BY`, each partition first keeps its own top rows, ADR 0011). A global aggregation
   whose calls are all `COUNT(DISTINCT x)` of one column over a part pipeline becomes a `GroupAggregate` by `x`
   (merged in parallel, partitioned) with `COUNT(x)` over its groups. Other aggregations with `COUNT(DISTINCT)`
   over a part pipeline run in two levels when their calls allow it (`exec::TwoLevelAggregation`,
   [ADR 0014](adr/0014-two-level-aggregation.md)). The chain of `Filter`,
   `Compute` and `Project` nodes and joins' probes over a `Scan` is a part pipeline, built once per table part
   (see [Execution](#execution)); a `UnionAll` ends one, each of its inputs planned on its own. A `Join` of any kind
   is a hash join
   ([ADR 0022](adr/0022-joins-and-query-blocks.md)): a build of one input (keyless for a one-row join and for a
   nested loop, [ADR 0040](adr/0040-nested-loop-joins.md)), made once per
   pipeline before the factory of its parts, and a probe of the other, in that input's part pipeline or over it; a
   malformed join (keys of two types, say) is `Invalid`.
   When planning an inner join without a residual, the physical planner can also place a filter
   directly on completed probe groups. It checks the resolved column positions before moving
   grouping-key equalities or comparisons on aggregate results. The build still runs first, so an
   empty build can skip the probe.
7. Drain (`exec::Drain`): `Open`, pull batches with `Next` until the end of the stream, `Close` (also after an
   error); the selected rows of the batches form an `arrow::Table`, and the engine names its columns. The part
   pipelines run on the session's thread pool (`--threads`, `engine::SessionOptions::threads`), and so do the batches
   of a `Compute` over a whole input (`ParallelComputeOperator`).
8. Format (`engine::FormatResult`): `table`, `csv` or `json` output on stdout, built from one canonical value
   formatter. With `--timing`, the elapsed seconds are the last line on stderr.

`antb1 explain` stops after step 5 with the optimized logical plan. `--physical` builds the operator tree
in step 6 without running it. `--analyze` runs the tree with a profile root (`exec::ProfileNode`) and drops
the result rows. Each operator has an `exec::ProfiledOperator` wrapper. Each part of a pipeline contributes
to the same profile nodes ([ADR 0015](adr/0015-query-profiles.md)).

The one-shot CLI and the workspace use `engine::Session::ExplainJson(sql, mode, trace, addresses)`. The mode is
`engine::ExplainMode::kLogical`, `kPhysical` or `kAnalyze`. On success the session returns an owning
`antb1::Json` document. `engine::FormatPlan(document, format)` renders that tree for `ProfileFormat::kText`
(the default) or serializes it directly for `ProfileFormat::kJson`. Both formats end with a newline.
Callers can render both from one document without running the statement twice. The existing `Session::Explain`,
`Session::ExplainPhysical`, `Session::ExplainAnalyze`, `FormatPhysicalPlan` and `FormatProfile` APIs remain available.

The [physical and analyzed documents](sql-subset.md#explain-formats) put each `HashBuild` under its join
in left-to-right input order. A pipeline consumer can prepare that build elsewhere. The engine computes
`time_ns`, `self_time_ns` and `has_timed_inputs` from the execution profile before rendering the tree.
For Analyze, `exec::CpuScope` charges thread CPU time to the innermost active operator. A submitted task
captures its operator's profile node and enters a new scope on the worker, so each clock interval starts
and ends on the same thread. Inline execution and retries use the same nesting rules. Each node accumulates
`self_cpu_time_ns` atomically. Once the engine has placed builds and attached each shared producer once,
it sums these counters up the displayed tree to obtain `cpu_time_ns` for each subtree and the query.
Any error travels up as an `arrow::Status`, and `cli` maps it to an exit code
(see [the SQL subset](sql-subset.md#exit-codes)).

## Execution

Operators pull `exec::Batch`es from their input: an Arrow record batch and an optional selection, a boolean array
without NULLs that marks the rows taking part. A filter never copies data. A projection turns a selection into data,
and so does a hash join's probe when it copies rows: an inner or a left join's (probe row, match) pairs of a build
whose keys repeat, the rows it evaluates residuals on, and the columns of candidate pairs that residuals read; with
unique build keys it keeps the probe batch and selects the matched rows (a left join without residuals, its selected
rows; a left join with residuals copies its rows). A semi, anti or null-aware anti join only selects rows, and a
one-row join appends its build's values to the probe batch.
Every operator instance is used by one thread.

**Parts** ([ADR 0013](adr/0013-parallel-execution.md)). A table is split into parts (`plan::Table::num_parts`,
`ScanPart`): the row groups of a Parquet table. The pipeline below the first blocking operator, a chain of `Filter`,
`Compute`, `Project` and joins' probes over a `Scan` (a probe's input is the side it does not build on), is
built once per part with a `TableScanOperator` of that part, so parts share no operator state; the probes of every
part read the same builds, made once with the pipeline. `exec::PartScheduler` runs the parts on
`ExecContext::executor` (an Arrow `ThreadPool` the `Session` owns when it has more than one thread) and hands their
results back strictly in part order. `exec::Drain` creates a fresh scan context per execution; part pipelines and
late-column fetches share it so independent readers can reuse file validation. The scheduler can have up to
2 × threads submitted parts awaiting consumption, or 4 × threads under a sink that merges the parts into
partial states (an aggregate or a top-N, a join's probe below one included), whose finished parts mostly hold far
less than their rows: one slow part then holds up fewer of the others (ADR 0013, amended 2026-10-22). With one
thread, each part runs on the calling thread
when it is reached: the same code, so a result does not depend on the thread count. The first failing part in part
order decides the error. Parts after the point where the consumer stops (a met `LIMIT`) are never started or are
stopped at their next batch, and their errors are dropped.

Parallel grouped aggregation that can route unaggregated rows starts with one outstanding scan part per worker.
The coordinator watches for two conditions in the parts handed to the merge lanes. At least half the input rows
must have been routed, and at least three quarters of the locally aggregated rows must have created groups.
An empty sample or a sample below either threshold widens the scan window to four parts per worker.
The coordinator checks the first part immediately, then checks totals for each block of eight parts, including
the first part in the first block. Once wide, the window narrows again after two consecutive qualifying blocks.
The scheduler drains already-submitted parts when the cap shrinks. Memory pressure can reduce either window
further. The merge lanes can accept up to four parts per worker ahead of completion. Both stages share the
query's worker pool.

**Shared results.** Aggregate reuse is priced by the input work it avoids across consumers.
A fully ordered top-N can share a selective join as the build for an inner join and a semi join
when both read an already shared aggregate. The materialized join retains its full logical output
for both consumers. When the inner join instead builds on the grouped branch, each consumer
keeps its own selective join and the final probe keeps its scan partitions. In either
orientation the shared aggregate can expose 16 ordered ranges of retained batches when
all three uses are accounted for and the consuming aggregate can merge its parts exactly.
For wide decimal sums and averages, the producer checks that each summand fits in 64 bits.
If the check fails, the runtime trace records `decimal_bound` and the guard retries
with serial readers. When only the readers were parallelized, the retry keeps the shared
aggregate and any uniqueness check needed to bound its size.

When an inner join probes a grouped aggregate, its hash table is ready before the aggregate
opens. A semi join inserted by decorrelation directly below that aggregate can reuse the
table for an exact membership test on the single integer grouping key. The planner matches
the two build trees by scan identity, filters and inner join equalities, following direct
aliases and allowing the copy to omit payload columns. The semi join keeps one row per
matching probe even when the enclosing build has duplicate keys. The enclosing join still
emits every match.

For a correlated `COUNT(*)` or `COUNT(column)`, the join back must also preserve outer rows
with no matches. When the same proof holds, the LEFT join can build on its preserved input
and lend that exact table to the semi join below the grouped count. The grouped probe runs
in parts and the LEFT join emits unmatched rows, including NULL keys, after its last match.
The existing scalar expression maps each missing group to zero. This change in row order
rules out consumers such as limits and windows. A widening DECIMAL cast above the join
requires evidence that the stored values fit their declared precision, since reordering
the rows could change which value fails first.

The preserved build gathers outer rows across parts. A retained VARCHAR could exceed Arrow's
32-bit offset limit in one batch, so only fixed-width fields may survive the join. The same
limit applies to string literals and computed strings above the join. A string read only by
a filter below it is safe. To account for the serial gather, the planner compares
the retained outer bytes, including the key on every row, with the key and counts per estimated
group in the original build. The estimated outer row count, available key domains and
key filters such as equality and IN on either input cap the group estimate. An inner
filter leaves the number of preserved outer rows unchanged. The planner keeps
the original right build if its payload is smaller or the preserved hash table would exceed
the memory limit. A memory retry also keeps the original right build.

For an optional semi join inserted during decorrelation, the planner can build the membership
set from a smaller scan. It follows aliases and inner join equalities until it finds one scan
covering every key in the tuple. The full scan must be at most a quarter of the probe input
and its filtered estimate must beat the cloned join. The planner also compares distinct key
estimates across scans that supply the whole tuple. A large scan with few distinct keys can
rule out a smaller scan that would create many more groups.

The scan keeps its filters and may admit extra keys. The original joins still decide which
groups contribute to the answer. The planner saves the exact post-pushdown tree for a memory
retry before replacing the membership build, since estimates can miss correlated filters. Before
admitting extra groups without a retry, the planner checks for fixed-size group state and
safe evaluation on both the probe and the extra groups. Even a widening decimal cast needs
proof that the stored values fit. The planner keeps the exact keys when changing join batches
could expose a checked expression before a limit stops execution.

With guarded parallel readers the planner chooses the replacement after proving sharing and
before planning the shared aggregate. It treats the shared occurrences as materialized scans.
The replacement scan reads only the membership keys and filter columns.

When every reader restricts the same grouping key through a small filtered lookup, the producer
can apply a semi join at the fact scan before grouping. It takes the union of the lookup keys.
Even two readers of the same lookup table can use different columns and need different groups.
The reader joins still enforce their own matches and multiplicities. An error or empty result
retries the original membership build with serial readers and without this prefilter.
Explicit SQL membership tests keep their exact inputs.

**Skipping parts.** The physical planner reads only the parts a pipeline's WHERE can match: for each part it asks
`plan::Table::part_stats` (for Parquet, the row group's column chunk statistics from the footer: exact min, max and
NULL count of integer-valued columns, including a DATE read from day numbers, but not HUGEINT, whose decimal
statistics some writers got wrong) and drops the part when a predicate of
a `Filter` directly on the scan is false for every row there (`exec::KeptParts`, `src/exec/part_pruning.h`):
`= < <= > >=` against the min/max, `<>` when every value is the constant, `IN` with every value outside, any
comparison, `IN` or `IS NOT NULL` on an all-NULL column, and a folded `FALSE`. Unknown statistics (DOUBLE, whose
min/max may leave NaN out; VARCHAR, whose min/max may be truncated; TIMESTAMP; a file without statistics) never
skip, so a skipped part never holds a matching row and results do not change.

Runtime join key filters can also skip parts (ADR 0029's D2). Multiple builds in the same probe pipeline can
rule out a part independently. Additional pruning requires that all intervening filters can safely be skipped
and that the intervening joins have neither residual predicates nor scalar cardinality checks. A surviving scan
can apply its usual per-row key filter (D1) alongside an exact membership filter from a higher join on a
different column. The higher join must publish at most four distinct integer keys, and the part's key range must span
at least eight times that many values. The same safety checks apply to early row filtering.

An inner join that probes a `UNION ALL` directly on one ordinary INTEGER or BIGINT equality
can share its direct index bounds with the branch scans. Each branch maps the union key through
its own projections. Only a scan with projections, fixed-width literals and safe integer widenings
can use the bounds. A computed key, a potentially failing expression or a limit stops the offer.
The ordinary build reads the bounds from its index without collecting a key list or a Bloom filter.
Disjoint and all-NULL parts can be skipped. For up to 1,024 consecutive keys covering at most
a quarter of a part's key span, a filtered reader can also discard rows during decoding.
The join checks the surviving rows and preserves duplicates and branch order.
When most rows survive, holding both the decoded and compacted columns can increase peak
memory. After an allocation failure, the session retries with plain readers for those branches.
That retry keeps part pruning and leaves the build's Bloom allocation policy unchanged.

A LEFT join that builds its preserved side and probes a scan directly can also skip parts on two
ordinary INTEGER or BIGINT equalities with no residual. For up to 1,048,576 indexed rows, the build
computes each key's inclusive range once, excluding the NULL-key rows kept for unmatched output.
The scan skips a part if either column is all NULL or its range is disjoint from the corresponding
build range. Missing statistics leave that column undecided. The ranges need no Bloom filter
allocation. Surviving parts still go through the normal two-key probe and equality checks.

**Filtering while scanning.** Within the parts it reads, the scan applies the predicates of that `Filter` that read
one column against literals (`<op>`, `[NOT] IN`, `[NOT] LIKE`, `IS NOT NULL`; `exec::PushableToScan`), when the
table supports it for the scanned columns (`plan::Table::supports_scan_filter`): the `TableScanOperator` builds an
`exec::MakeScanFilter` (`src/exec/include/antb1/exec/scan_filter.h`) and the table returns only the rows that pass ([ADR
0020](adr/0020-filter-pushdown.md)). Fixed-width columns are evaluated with the `Filter`'s own `PredicateEvaluator`,
VARCHAR columns on views into the decoded pages, with the same results. The `Filter` keeps the other predicates
(comparisons of two columns, computed conditions); with a folded `FALSE`, which reads nothing, it keeps them all.
The narrow scans of late materialization are filtered too, on their early columns: the table reports each passing
row's position in the part (`ScanPart` with `positions`), and the row ids are made from those.

**Memory.** The `Session` owns an `exec::MemoryBudget` (`--memory-limit`, `engine::SessionOptions::memory_limit`):
an Arrow memory pool that is `ExecContext::pool` for every query, and that the Parquet reader decodes into
(`plan::Table::Scan` and `ScanPart` take the pool). It counts every buffer and, through `Reserve`, the containers
operators keep outside Arrow buffers: the grouped aggregate states (`GroupedAggregateState::memory_usage`), the
sort buffer's row references and its per-column lists of its chunks' arrays (`SortBuffer::memory_usage`, plus
`sort_memory` while it sorts), a join build's containers (each part's row hashes, the partitions' runs of rows, the
table's row references, offsets and bucket directories, the list of its chunks' column arrays that its gathers read,
and the temporaries of `Finish`) and a probe's (the matches of its batch, the rows of its output),
each held in an `exec::MemoryReservation` that gives the bytes back on `Close` (a join table's when the table is
destroyed). A finished build stays held until the parts of its probe pipeline are done, and counts toward the
pressure below; the builds a build's input probes go once that build is finished. The count is atomic and checked
before an allocation, so threads never pass the limit together; past it, an allocation fails with
`Status::OutOfMemory` and nothing is left behind. A result keeps the budget alive (`QueryResult::memory`) as long as
its buffers exist. `Execute` restarts the budget's peak from the bytes held when it starts (`MemoryBudget::ResetPeak`,
as `ExplainAnalyze` does) and reports it as `QueryResult::peak_memory`: with one thread and no earlier result alive,
the query's own peak, the same on every run. The
part scheduler's window adapts to the budget: every part taken above half of the limit halves it, every part taken
below widens it by one, and above half no new part starts while another is in flight. A part that runs out of memory
next to others does not fail the query: the parts ahead are dropped (and run again when reached) and it runs again
alone. The partition lanes of a GROUP BY hold at most as many parts as the window (one above half of the limit)
before the consumer waits for them to merge, and they finish merging before a part runs again alone. A
`std::bad_alloc` from a container (outside the budget's view) is caught in the part tasks, in `exec::ForEach` (in
its tasks and around each `Submit`), in `PartitionLanes::Add` (queuing a part, starting a lane's task), around the
part scheduler's `Submit`, in `Drain`, in every call of the join hash table, in a join build's `Prepare` and in
making a GROUP BY's key table and its calls, and becomes `OutOfMemory` too. A worker thread that Arrow's pool cannot
start (the operating system refuses one, or `std::bad_alloc` while starting it) comes back from `Submit` as an
`UnknownError` since Arrow 26, which exec reports as an `ExecutionError`, exit code 1 (`SubmitStatus`, at every
`Submit`). Four places in Arrow still end the process on one: its thread pool's `Spawn`, where an OpenTelemetry call
allocates in a `noexcept` function, a compute function's call, which allocates its tracing span where an exception
cannot pass, the making of an `arrow::Result`
from a `Status`, whose `noexcept` constructor copies it, and the Grouper's `GetUniques` (reached by a `GroupTable`'s
`Merge`, `Partition`, `PrefixHashes` and `uniques()`), which cannot unwind out of its own `noexcept` frames.

The budget's pool is Arrow's default pool, mimalloc. On Linux the `antb1` executable restarts itself once with
`MIMALLOC_PURGE_DELAY=-1` (`cli::RestartForAllocator`, ADR 0017), so that mimalloc keeps the memory a query frees
instead of returning it to the system and faulting it back in: unless the variable is set (a value the user set
wins) or `ARROW_DEFAULT_MEMORY_POOL` names another pool. The process then keeps its peak resident memory until it
exits; the budget, which counts allocations, is unchanged.

**Join builds** ([ADR 0022](adr/0022-joins-and-query-blocks.md)). An `exec::JoinBuildPart` takes one part of a build
input on any thread: it keeps the selected rows whose keys are not NULL, splits them into 64 partitions by
`exec::KeyHashes` modulo 64 (the GROUP BY rule) with one Take per column, and keeps each row's hash. An
`exec::JoinTableBuilder` takes the parts on the consumer thread in any order and hands them to `exec::PartitionLanes` in
part order, so every partition lists its rows in (part, row) order. `Finish` builds an immutable `exec::JoinTable`
in parallel when the executor and memory budget allow it.

For a single SMALLINT, INTEGER, BIGINT, USMALLINT, DATE or TIMESTAMP key, the direct layout indexes an offsets
array by the key minus its minimum. The span must be below 8 times the build row count, or below 32 times that
count if the budget can afford the sparse index ([ADR 0026](adr/0026-join-performance.md)). Direct builds
initialize the offsets and row references in parallel once the arrays total 8 MiB. For clustered inputs with
at least eight parts, these parallel builds target 8, 16, 32 or 64 key ranges, up to the number of parts.
The count and fill passes omit trailing empty ranges. Each task walks the overlapping parts in order.
The build keeps the hash partitions if the ranges would visit more than twice the input rows in total or
any task would visit more than four times its fair share. Each task reports duplicates once after counting its keys.

The hashed layout uses `bit_ceil(rows)` buckets per partition, selected by the hash bits above the partition's.
Each bucket lists its distinct keys with a 64-bit word and a range of rows. The word is normally a hash,
so probes compare the key columns on a hit. For two INTEGER or BIGINT keys compared with `=`, the build
stores the pair itself in that word if every inserted value fits a signed 32-bit integer. Probes compare
the word directly and reject out-of-range values. Partitioning, bucket selection and Bloom filters
still use the original hashes. The composite Bloom filter takes one hash per distinct key from
ordinary directories. For packed pairs it reads the original build hashes sequentially, or looks
up one representative row per key in partitions with many duplicates.

For an equality join on
both keys of a two-key GROUP BY (integer or DATE), the planner can prove that each indexed key occurs once.
It follows direct column references through projections and windows back to the two distinct grouping positions.
The build then keeps the words in bucket order and skips grouping duplicates. Entry `i` refers to row `first + i`
in the partition starting at `first`, saving two 32-bit offsets per key.
The rows stay in the parts'
taken batches (`JoinTable::chunks`, referenced as `JoinRowRef{chunk, row}`, at most 2^32 - 1 rows), each key's rows
together and in (part, row) order. The table keeps whether any key repeats (`unique`), whether the input had a NULL key
(`has_null`) and whether it was empty. A NULL-equal key (`IS NOT DISTINCT FROM`, ADR 0022's OJ5a update) holds its
NULLs as a value, so a table that holds one is hashed and compares validity first. A keyless build
(`JoinBuildSpec::Keyless`: a one-row join's, or a nested loop's, ADR 0040, which keeps only the columns read above)
holds every row as the rows of one key, without hashes or a directory, and has nothing to probe:
`JoinTable::FindEvery` gives each selected probe row every row as its candidates, with no hash and no lookup.
`JoinTable::Find` gives every probe row the range of its matches, from any number of threads
at once and without a lock; neither the thread count nor the order in which parts arrive changes the table, nor the
failure of a build that fails: the failure of its earliest part, as in the serial order (a merge's before a later part's
failed release). The hash joins' operators (`src/exec/hash_join.h`) use it. An `exec::JoinBuild` builds a table for a
join of its kind from a part pipeline (its parts on the pool through the part scheduler) or from any operator drained on
the consumer thread, after the builds its own input probes (post-order); a one-row join's build must hold one row, whose
values it then makes once as columns of up to `batch_size` rows (fewer for long VARCHAR values) that every probe slices.
Every build also takes each chunk's array of each column once (`exec::JoinColumns`), and every gather of its rows reads
those: asking a batch for a column locks the batch, so a gather over the chunks would lock every chunk on every call. An
`exec::BuildsFirstOperator` prepares a probe pipeline's builds when it is first pulled, then opens the pipeline's sink,
and releases them once the sink's parts are done (`exec::PartSink`'s callback). An `exec::HashJoinOperator` probes, by
its build's kind: an inner join with a build of unique keys keeps the probe batch's columns and selects the matched
rows, otherwise it takes a (probe row, match) pair per output row, and its residuals are evaluated in order, each on the
rows the ones before it kept; a left join takes its pairs the same way, with NULLs for a row without a match (on its 1:1
path it keeps the probe's selection), and evaluates its residuals on candidate pairs, as a semi or anti join does; a
semi, anti or null-aware anti join passes on slices of the probe batch with the rows it keeps selected; a one-row join
appends the slices of its build's values; a full join probes as a left join does and marks the build rows its pairs
match, and the build rows no mark selects come out after the whole probe, padded on the left (ADR 0037's OJ2). The
residuals of a semi, anti or left join are evaluated (`exec::EvaluateExpr`) on the candidate pairs (a probe row and a
build row of its key), in batches of at most `batch_size` pairs with only the columns they read, in order, every pair
evaluated: semi and anti evaluate a probe batch's pairs before its windows, a left join each batch of pairs before it
emits the passing ones and, after a row's last candidate, the row padded when none passed. The one exception is a semi
or anti join whose residuals read no build column but its keys: a row's candidates would all give them the same values,
so the row meets its first candidate only (ADR 0022's E2c).

For an inner join on a single integer `=` condition with no residuals, the probe key also
supplies the build key in the output. With unique build keys, both columns share the array
from a fully matched or compacted window. With duplicate keys, the join takes the probe rows
once per matching pair. Both key columns share that expanded array, even when a probe row's
matches span several batches.

When only probe columns are needed above a right-built inner lookup, the planner can also keep
the probe arrays in place across misses. It checks the required column IDs against both inputs.
At runtime the build must use a direct index with unique keys and retain only the key. The
lookup writes a match bitmap directly, skipping the array of match ranges. For each window,
the join compares the matches it would copy with the misses the consumer would visit.
It compacts when misses outnumber matches, counting rows excluded by earlier selections as
misses. Otherwise the join shares the probe key's values and uses the match bitmap for both
selection and build-key validity. This preserves NULLs at misses. A fully matched window
returns without a selection. Other masked joins still gather the build key.

When adjacent semi and anti joins build on the same candidates and test the same key and integer
inequality, the physical planner can share the build and probe scan. This applies when the anti
probe adds only a DATE column comparison to the same table scan. The shared probe marks candidates
that match and candidates that are rejected in separate bitmaps, then emits the marked rows with
no rejection. A published sparse set of integer build keys can also use an exact bitmap to filter
a scan before copying its payload columns.

An adjacent chain of left-built semi and anti joins can retain one hash table when it starts with
a semi join and uses identical left key columns with ordinary equality. Each right branch needs
a part pipeline. Residuals are limited to total comparisons of already computed columns. Special
build handling, including build limits, reordered preparation, and period routing, disqualifies a
join. Each probe checks the current survivor bitmap before gathering residual inputs, then keeps
its matches for a semi join or clears them for an anti join.

The cost rule compares estimated avoided hash inserts with bitmap walks and extra lookups through
the original key filter. It uses the top join's estimate for a probe with upstream joins and
counts rows in kept scan parts for a scan probe. A nonfinal residual can leave holes in a
duplicate-key range, so later probes carry a higher lookup charge. A successor index lets a probe
skip empty bitmap words in one step even when a duplicate-key range is large. The cost rule
charges for indexing and caps each later build credit by that stage's row estimate. Separate joins
handle unknown estimates, uniqueness-guarded builds, and the session's memory retry.

The physical planner plans every join so. It walks a part pipeline with one helper (`PipelineInput`: through `Filter`,
`Compute`, `Project` and a join's probe input) to find its scan, the predicates its statistics and its scan use (only a
`Filter` right on the scan: one above a join reads the join's columns) and its joins; each join's build is made then,
once, outermost join first, before the factory of the pipeline's parts, so no part number of the probe side reaches a
build input, whose part pipeline has its own parts, pruning and pushdown. A build input that is no part pipeline is
drained. The sink of a pipeline with joins runs behind a `BuildsFirstOperator`; a probe over a serial input prepares its
own build at its first `Next`. Late materialization declines over a join; the `COUNT(DISTINCT)` rewrite, the partition
top-N and a `LIMIT` over a pipeline apply over one, its builds first. An inner or a semi join's build whose table holds
no row empties its join (`exec::EmptiesJoin`): the probe never opens its input, and the builds below it are not
prepared. An anti, null-aware anti, left or full join reads its probe input whatever its build holds (over a build input
with a NULL key, the null-aware one keeps no row but reads them all, as DuckDB does). Errors follow the serial order:
the builds, outermost first and each after the builds its input probes, then the probe's parts.

**Deferred dimension joins.** Several grouped branches can join the same dimension to translate an
integer fact key into a business identifier and collect descriptive fields. The planner can keep
the integer key through the joins and fetch the dimension fields once before sorting when each
branch produces at most one group per integer key. A branch may also group by a period fixed by
an equality filter. This bound keeps a key missing from the dimension from multiplying rows
when two branches match on it.
This proof also lets a final DOUBLE SUM pass through a single partial DOUBLE SUM. The
partial has already accumulated its inputs starting at positive zero. Adding that result to
positive zero again leaves it unchanged, and an all-NULL partial stays NULL. The rule keeps
the original grouping for floating-point keys and floating-point MIN and MAX.

The final hash build proves that its integer keys are unique and non-NULL and checks the business
identifiers in the same retained rows for duplicates and NULLs. For binary strings, a temporary
index stores a row number and a short hash tag in each four-byte slot. A matching tag requires
an exact comparison against the retained string. A long probe chain or a refusal to allocate
the index releases its scratch space before the ordinary grouping table checks uniqueness.
Both checks use the same 256 MiB scratch limit within the query budget.
The executor buffers up to 256 MiB
of sorted output and validates the scans before releasing any rows. The query also validates the
winning plan's files at completion. If the proof fails or the attempt cannot finish within its
memory allowance, the executor releases the attempt and runs the original plan.

Within this guarded plan, branches that compute the same exact aggregates for different values of
a retained grouping key can share a producer. The producer reads the requested values together
and groups by the original keys, including the restricted key. Each reader selects its own value
from the materialized groups. The planner requires matching inputs and aggregate expressions,
at least ten million input rows, and at most nine distinct filter values. For a direct scan,
it skips sharing when part statistics prove that each reader would scan different parts.
When estimating the combined result against the 256 MiB cap, it counts one value for each
other grouping key fixed by a common equality.

Two branches summing the same DOUBLE expression for different lookup values can still
share the fact scan under this guard. Each reader can apply a selection mask to the
same batch and update its own fixed-key table in row order. Each part contributes one
subtotal per group, and the executor merges those subtotals in part order. A table that
cannot consume selected rows uses the original grouping path. The guarded dimension
plan consumes each partial directly, so a change in group emission order cannot affect
a later sum. If dimension verification fails, the original plan can still qualify for
a shared scan under its own ordering and size checks. It reads the facts again and
discards all results from the failed attempt.

If widening a lookup build could make its key range span extra probe parts, the producer must
retain the exact lookup keys. An unchanged build that exceeds the exact-key limit can use the
same range as the independent aggregates. The planner skips a widened build when the footers
prove that whole parts pass the lookup filter and contain more non-NULL keys than the limit.
If the shared attempt fails or returns an empty joined result, the executor can retry the
independent aggregates with deferred lookup and a fresh scan context. Only the winning attempt
contributes files to final validation.

**Sizing a shared aggregate over a unique join build.** If the grouping domains alone
exceed the shared-result cap, a single BIGINT inner equijoin can still qualify. For a
grouping key from each of its two scans, intersect the join-key ranges and use the overlap
to bound the build-side grouping domain, conditional on a unique build key. Multiply it by
the probe-side grouping domain, including NULL where possible. The producer checks build
uniqueness before opening its probe, then uses that same build. The shared-result cap still
applies, and a declined build retries the independent readers.

**Sharing deterministic window results.** Identical RANK and unordered whole-partition aggregates over exact
inputs can share the windowed result above a reusable aggregate. The matcher compares the window arguments,
partition keys, ordering directions, NULL placement and frame. Reader predicates stay above the window.
The shared result uses the existing 256 MiB cap. If retention fails or the shared result prevents a later
allocation, replan exact aggregate sharing below the independent windows. This retry can recover
aggregate candidates covered by the original shared window.
When the estimate rules out a window but all its readers already share an exact aggregate,
the executor can try the window again using the aggregate's actual row count and retained bytes.
The cap applies to each window and its retained input, including any rank layout. If any deferred
window cannot be retained, the fallback runs all deferred windows independently over the completed
aggregate tables.

**Reusing rank order inside a window.** An exact whole-partition AVG can identify its groups from
the rank sort when its partition keys form a prefix of that layout. The aggregate still reads
values in input order, including for checked wide sums. Large compatible windows can sort
independent rank partitions in parallel and keep the original output row positions.

**Reading adjacent ranks.** Three readers of one shared window linked by inner equijoins can read
consecutive ranks directly from the window's sorted row positions through a scan profiled as
`RankNeighbors`. The planner requires ordinary
equality on every partition key, and the rank keys must cover the complete grouping key so each
rank identifies one row. The reader keeps the original probe order, excludes NULL partition keys,
and omits rows without both neighbors. If the layout cannot be retained, execution retries the
original joins.

**Sharing a joined input across UNION ALL branches.** A top-N can share a repeated inner
equijoin without residual predicates feeding independent aggregates. It drains every branch,
and its sort keys must distinguish the groups within each sharing branch. Grouping keys cannot
be DOUBLE. The rule admits COUNT and COUNT(*), and MIN, MAX, SUM and AVG on inputs that preserve
results when partitions are combined. It excludes DOUBLE for these four aggregates and excludes
SUM and AVG with checked intermediate arithmetic. The planner sums the input row counts over
all scans of the join, including dimension scans. It requires at least ten million input rows,
estimates at most one output row per eight input rows, and expects the widest reader's rows to
fit the 256 MiB shared-result cap.

The executor builds the join once, measures the retained buffers against the cap and query
budget, including the retained batch bookkeeping. Each reader projects the columns it needs
as it pulls a batch. The executor buffers the top-N result
until the shared run finishes and its scans validate. If the attempt cannot finish, it releases
the materialization and retries the independent readers before returning rows. A late failure
can cost most of the shared run plus the independent run. The profile counts these retries in
`shared_fallbacks`. This extends the shared-build mechanism in [ADR 0030](adr/0030-shared-sub-plans.md).

**Sharing a fact scan between grouped sums.** Two branches of an inner join may sum the same
DOUBLE expression for different values of a lookup column. When both group by that column and
one other key, one producer can read the two lookup values together and probe the fact table once.
Within each fact part it routes joined rows to separate aggregate states. Each value keeps its
own partition merges in fact-part order and its own output batches. Each consumer sees only the
batches for its original equality. This preserves floating-point addition order and avoids
materializing the joined fact rows.

The planner considers fact inputs with at least ten million rows and checks the combined group
estimate against the 256 MiB materialization cap. If every lookup part excludes one reader's value,
the independent join can skip the fact scan. When some split candidates exceed the exact-key cap,
the planner retains the accepted splits and rechecks the remaining branches for exact sharing.

Outside a deferred dimension join, the final sort must cover all observable columns and a
result row must depend on both readers.
The planner also checks the final projection against its own 256 MiB cap. A top-N bounds the
rows directly. For an unlimited result, the planner requires known output widths and bounds
the joined rows using table counts and grouping-key domains. Each left row fixes the right
join keys, limiting the number of groups it can match. A top-N with variable-width columns
still checks the actual string bytes at execution. The executor buffers the sorted
result and validates the scans before publication. An empty result can mean that a join skipped
a reader. In that case, or if the attempt fails, the original execution determines the result
and the files to validate.

**Summing ordered runs for a membership test.** A right-built semi join can build its key set
from a single BIGINT grouping key and an exact SUM over a direct scan. The planner requires
a key-only projection after a comparison on the sum, a BIGINT or narrow DECIMAL argument,
and part statistics showing non-NULL keys with nondecreasing ranges. Adjacent ranges may
share an endpoint. Only membership is observable, so the order of the groups is immaterial.
This also applies when a correlated count uses the grouped sums to reconstruct its exact
set of outer keys.

Each worker checks key order across its batches, sums runs in Int128, and builds output
chunks for the interior groups. The consumer combines matching boundary runs in part order,
including keys spanning several single-key parts. All-NULL runs stay NULL. The consumer packs
small interior chunks with the boundary runs to limit join-build tasks and forwards large
chunks without copying. The memory budget covers both the Arrow buffers and the vectors of
batch references. The operator publishes the chunks and counts the groups only after
checking the whole input. On disorder, a NULL key or an allocation refusal, the operator
discards the attempt and restarts ordinary hash grouping. If a later operator runs out of
memory, the session can retry with ordered grouping disabled.
The existing HAVING filter still sees complete sums.

**Reusing a local group table across scan parts.** For composite grouping keys with a string
and exact COUNT or SUM calls, the adaptive scheduler uses tasks of up to 16 adjacent parts.
It measures reduction across single-part group tables before switching and checks it again
for each multi-part task. If a task cannot fit or does not reduce its input enough, execution
continues with single-part tasks from the first unmerged part. EXPLAIN reports the task size,
the backlog, and any replay or downgrade.

**Routing short parts directly to the final partitions.** A selective filter can leave too few
rows for a part to reach the usual 65,536-row routing decision. For eligible narrow-input
exact SUM calls on two integer or date keys, the scheduler samples the first 16 parts when
there are at least 32 parts and the batch size is at least 4,096. It considers direct routing
when the sample used only local grouping, averaged at least 4,096 but fewer than 65,536 rows per part
and retained at least 90% of the rows as local groups. If merging those groups removes less than 25%,
subsequent tasks send pairs of parts directly to the final partitions. Local and final tables
number groups in first-seen order even when routing is disabled, so the worker count and
the point where a memory retry switches back to local grouping cannot change output order.
Each task combines up to eight batches at a time, with a 65,536-row limit on concatenation.
Every 32nd pair groups locally to check for a change. If it removes at least 25% of its rows,
the scheduler resumes ordinary grouping from that pair. Memory pressure and allocation
failures use the same fallback as other multi-part tasks.

**Encoding lookup tuples for grouping.** A chain of inner equijoins can replace multiple
string grouping fields from each eligible lookup with one integer ID per lookup. Each
join still matches on its original key. Equal tuples receive the same ID, including
tuples with NULL fields, and the aggregate restores the original column order after grouping.
Part grouping can still reuse a local table when two or more tuple dictionaries remove all
string keys. Tuple encoding applies to exact sums when the labels are read only as grouping keys
and an existing scalar dictionary is unavailable. The decoder bounds the size of reconstructed
string batches. Before any output, a failed dictionary allocation, an input over 64 MiB, or a
decode allocation failure can replay the ordinary grouped pipeline.

An exact nested rollup can also use one lookup tuple when every key of its finest set
is a string label from the same inner join and no aggregate reads those labels.
The immediate consumer must be a sort or top-N ordering by every grouping key.
This restores the same order within each set after a retry with ordinary keys.
Ties across sets retain their set order. A ranking window directly above a rollup
can still request partitioning on a label from the ordinary operator.

For one SUM or AVG of INTEGER or BIGINT, a dictionary of at most 262,144 tuples can
index the aggregate state directly. The scan window must fit its estimated state in
512 MiB and a quarter of the remaining query budget. Each batch borrows an accumulator
with a 128-bit sum, a non-NULL count and a presence bit per ID. Batches with at most
one row per 1,024 dictionary entries update under the pool lock so a sparse join can
reuse one accumulator. Other batches update in parallel. The final merge hashes each
matched ID once, using the same partitions as ordinary grouping by tuple ID. This
keeps adjacent IDs with a common prefix from biasing the largest-bucket probe that
chooses how to build subtotals. A worker allocation failure requires replay from the
beginning because earlier batches may already have updated a shared accumulator.

Otherwise the part tables and merge lanes group on the tuple ID. In both paths each
distinct ID belongs to one merged partition, so the operator restores the labels once
per group. It transfers the aggregate states, including both the sum and the non-NULL count of an average,
before projecting subtotals. Tuples with a common prefix then contribute to the same
subtotal. The ID hash cannot provide partitioning on an individual label. A memory
failure before the first output batch can replay the rollup with its original keys.

| Operator | Logical node | Does |
| --- | --- | --- |
| `TableScanOperator` | `Scan` | `plan::Table::ScanPart` (in a part pipeline) or `Scan` of the referenced fields only, in batches of `ExecContext::batch_size` rows (64Ki) |
| `PartUnionOperator` | the top of a part pipeline | the batches of every part in part order, parts computed ahead on the pool; under a `Limit`, each part stops after `limit + offset` selected rows |
| `PartAggregateOperator` | `Aggregate` over a part pipeline | aggregates every part into its own `AggregateState`s on the pool, then merges them in part order and emits one row |
| `PartGroupAggregateOperator` | `GroupAggregate` over a part pipeline | groups each task into its own `exec::GroupTable` on the pool. Ordinary tasks read one part. For eligible narrow-input exact SUM, ordinary per-part grouping samples the first four parts (or one per worker, if larger), unless the 16-part sample above applies. When enough rows survive, the sample uses no raw routing, and the merge reduces the sample's local group count by at least 25%, subsequent tasks read up to 32 adjacent parts in order and aggregate all their rows locally. While combining local groups, scans and partition merges each keep up to one task per worker outstanding. Ordinary grouping and direct routing keep the existing windows. Under memory pressure the executor drains outstanding tasks and resumes per-part grouping. If a large task reduces too few groups or reaches a memory or capacity limit, the scheduler releases pending work and resumes per-part grouping from the first unmerged part. Errors in partial merges can require a session-level retry. Each task splits its groups into 32 partitions by a hash of their normalized keys (`GroupTable::Partition`, on the worker); merges the parts in part order into one table per partition (a part whose first 65536 rows (a batch, or more under a filter) make more groups than 1/4 of them stops aggregating on its own: its other rows are split by the same key hash, `GroupTable::RouteRows`, and the partitions aggregate them after the part's groups), each partition in its own lane on the pool (`exec::PartitionLanes`: a lane merges the parts in the order they come and never waits for another lane; the partition's unique keys through the partition table's grouper give the groups they become; `GroupedAggregateState::MergeGroups(part_state, from, to)` folds just the partition's groups, in time proportional to them; a new group keeps the part's first-seen keys); then builds the partitions' rows in parallel, as many partitions at a time as threads (one under memory pressure), and emits them partition after partition as `GroupAggregate` does; under a top-N (`Limit` over `Sort` right above it) each partition keeps only its first `limit + offset` rows in the top-N's order as it builds them (`PartitionTopN`, ADR 0011) |
| `PartTwoLevelAggregateOperator` | `GroupAggregate` or `Aggregate` with `COUNT(DISTINCT)` over a part pipeline, when `TwoLevelAggregation` allows it | groups every part into one inner `GroupTable` per distinct column (keys K and the column) and a plain one by K for the other calls; the first parts (4M rows by metadata) decide the heavy K (`HeavyHitters`); partitions a light K by the hash of K and a heavy K's groups by the hash of K and the column (`GroupTable::Partition(prefix, heavy)`); merges as `PartGroupAggregateOperator`; then, per partition in parallel, groups the inner groups by K (`OuterGroups`: a distinct column's count is its inner groups with a non-NULL value) and builds the light groups' rows; merges the heavy K's groups across partitions in partition order and emits them last ([ADR 0014](adr/0014-two-level-aggregation.md)) |
| `PartGroupingSetsOperator` | `GroupingSets` over a part pipeline | groups every part into one `GroupTable` per root set (a set no other set contains, when every call merges exactly; otherwise every distinct set), each with `PartGroupAggregateOperator`'s routing rule (`PartGrouper`), and merges the parts as it does, every root's partition p in lane p; then, in one pass and one barrier, merges each partition's root groups into a table per other set (`GroupTable::MergeProjected`, in parallel over the partitions) and gathers each such set's own partitions from them (in parallel over the sets and partitions); under a memory limit merges the other sets in batches that fit half of the budget's free bytes by the probe's estimate, each batch emitted before the next is built (a root kept until the last set merged from it); checks the roots' and the first batch's finalize before the first row, then emits the sets in list order, each partition by partition, keys a set lacks as NULL and one BIGINT per GROUPING call ([ADR 0038](adr/0038-grouping-sets.md)) |
| `PartTopNOperator` | `Limit` over `Sort` (a top-N) over a part pipeline | keeps every part's first `limit + offset` rows of the order in its own `SortBuffer` on the pool, merges the buffers in part order (ties keep their input order, parts in part order) and keeps the first `limit + offset` again: exactly the serial top-N's rows and order; emits the window; with late materialization ([ADR 0016](adr/0016-late-materialization.md): limit + offset at most half of the kept parts) the parts scan only the columns their filters, computations and keys read (`exec::LateScan`: the others are NULL placeholders, one of them carries the rows' ids), and the window's other columns are read from their parts afterwards, one task per part and column |
| `FilterOperator` | `Filter` | evaluates every comparison with Arrow's comparison kernels (`equal`, `less`, ...) and `[NOT] LIKE` with `exec::LikePattern` (DuckDB's rules; patterns without `_` match by their literal segments), `[NOT] IN` as `equal` per value combined with `or_kleene` (and `invert` for NOT IN), compares two columns with the same kernels in their common type (a DECIMAL against a DECIMAL of another scale or an integer exactly by value, `exec::CompareExact`, and against a DOUBLE after DuckDB's conversion, `exec::DecimalToDouble`, which also converts a DECIMAL column compared with DOUBLE constants), combines them with `and_kleene`, keeps the rows of a computed BOOLEAN condition (`IS TRUE`, for `OR` and `NOT`), turns NULL into false and attaches the result as the selection (one `exec::PredicateEvaluator` per predicate, shared with `Compute`); skips batches without a selected row; a folded `FALSE` ends the stream without reading |
| `ComputeOperator` | `Compute` | materializes the selected rows and appends one array per expression (`exec::EvaluateExpr`): Arrow's checked kernels for integer `+ - *` and negation in the result type (an overflow is an execution error), `divide` in DOUBLE, own loops for `//`, `%` and HUGEINT arithmetic, `binary_length` for `strlen`, `replace_substring_regex` (RE2) for `regexp_replace`, an own codepoint walk for `substring` (whose positions are evaluated per row, where every other function's non-value arguments are constants), a checked loop for `epoch_ms` (`toDateTime`), own 64-bit civil-calendar loops for `EXTRACT` and `date_trunc` (DuckDB's whole TIMESTAMP range; infinities kept or NULL), the filter's predicate evaluation for comparisons inside conditions, `and_kleene`/`or_kleene`/`invert` for `AND`/`OR`/`NOT`, and `CASE` branch by branch, each condition and value computed only for its rows (`Filter`, then `replace_with_mask`), a value cast to a DECIMAL result as DuckDB casts it (`CastToDecimal` in `src/exec/decimal.h`), and a join key's cast (`plan::CastExpr`, an exact widening; any other cast is `Invalid`) through Arrow's safe cast or `CastToDecimal` ([ADR 0012](adr/0012-scalar-expressions.md), [ADR 0021](adr/0021-decimal-semantics.md), [ADR 0022](adr/0022-joins-and-query-blocks.md)) |
| `ParallelComputeOperator` | `Compute` outside a part pipeline (over an aggregation or a sort) | as `ComputeOperator`, with the executor: reads its input ahead on the consumer's thread and computes several batches at a time, returning them strictly in input order, so its output and its first error in batch order are `ComputeOperator`'s; a batch read ahead but never returned never reports its error. Memory as the part scheduler: a window of `threads` batches, halved by every batch taken under pressure and widened by one otherwise; a batch out of memory on a worker is computed again alone on the consumer's thread (the others in flight dropped and computed again when reached), and only that failure fails the query; results are released on the consumer's thread |
| `ParallelComputeOperator` as `ParallelDecimalAverage` | one global `AVG` of decimal arithmetic over `UnionAll` | workers reduce computed batches to sums and counts for a prefix of at most 10^(38 − precision) input rows. The consumer merges in order, adds subsequent batches row by row to preserve overflow checks, then divides once |
| `ProjectOperator` | `Project` | selects columns and materializes the selected rows with Arrow's `Filter` kernel; a constant item becomes an array of its value per batch (`MakeArrayFromScalar`) |
| `ScalarAggregateOperator` | `Aggregate` over other input | feeds every batch and its selection to one `AggregateState` per call, then emits one row |
| `GroupAggregateOperator` | `GroupAggregate` over other input | through an `exec::GroupTable`, materializes the selected rows, maps their keys to group ids with Arrow's `Grouper` (DOUBLE keys normalized first), feeds one `GroupedAggregateState` per call; after the input, emits one row per group: the keys as first seen, then the aggregates; without keys (`GROUP BY` of constants only) every row is in one group |
| `GroupingSetsOperator` | `GroupingSets` over other input | as `PartGroupingSetsOperator` on one thread: a `GroupTable` per root set fed from the input, every other set merged from its root's groups (`GroupTable::MergeProjected`), the sets emitted in list order |
| `WindowOperator` | `Window` with whole-partition aggregate calls (W2) | retains the pruned selected input once; shares a `GroupTable` and row-to-group IDs for compatible partition keys; finalizes each group once in bounded chunks, releases aggregate state, then gathers results back to the original rows; serial after upstream part pipelines, with every retained buffer and container charged to the query budget; empty input emits no row; a barrier to filter, top-N and decorrelation rewrites ([ADR 0043](adr/0043-window-functions.md)) |
| `SortOperator` | `Sort`, or `Limit` over `Sort` over other input | reads its whole input into a `SortBuffer`, sorts row references stably with `RowComparator` (DuckDB's order: NULLs last by default, NaN above every number, VARCHAR by bytes; large multi-key sorts with a fixed-width leading field can pack several keys into an integer comparison) and emits the rows in batches, gathered column by column with typed builders from the arrays it took of each chunk as it arrived (asking a batch for a column locks the batch); with a limit it keeps only `limit + offset` rows while it reads (top-N) and emits the window ([ADR 0011](adr/0011-sorting-and-top-n.md)) |
| `LimitOperator` | `Limit` | skips `offset` rows, passes on at most `limit` rows (narrowing selections, not copying) and then never pulls its input again |
| `HashJoinOperator` | a `Join`: its probe, in the part pipeline of the input it does not build on, or over that input | for every probe batch, `JoinTable::Find` of its selected rows' keys (`FindEvery` for a nested loop, an inner, left or full join without keys, ADR 0040: every build row is a candidate of every selected row, and its residuals decide, on the paths below); an inner join with a build of unique keys, windows of `batch_size` rows of the probe batch (slices, not copies) selected where they matched, the build's columns gathered by match and NULL elsewhere (`exec::GatherRows`); otherwise a batch of up to `batch_size` (probe row, match) pairs, the probe's columns taken and the build's gathered; then the residuals in order, each on the rows the ones before kept (NULL is false); rows in probe order, each one's matches in the build's (part, row) order; a left join the same, with a row without a match padded with NULLs of the build's types, and the probe's selection kept on the 1:1 path; a semi, anti or null-aware anti join, windows of `batch_size` rows of the probe batch selected where it keeps a row, without a lookup when it keeps every row or none; the residuals of a semi, anti or left join on the candidate pairs, every pair evaluated (a row's first candidate only, for a semi or anti join whose residuals read no build column but its keys: ADR 0022's E2c), a left join padding a row none of whose candidates passed after its last candidate; a one-row join, windows of the probe batch with its build's values sliced; a null-aware mark join (ADR 0041's SQ7a), windows of the probe batch with a BOOLEAN appended: FALSE throughout over an empty build, NULL throughout over a build of NULL keys alone, else TRUE where the row matched and NULL or FALSE where it did not (NULL for a NULL key or a build that holds one); a mark join (SQ8a) the same, two-valued: FALSE throughout over a build that holds no row, else TRUE where a candidate passed every residual (evaluated as a semi join's) and FALSE elsewhere, never NULL; over a serial input it prepares its own `JoinBuild` at its first `Next`; when its build empties the join it never opens its input; a FULL join (ADR 0037's OJ2) probes as a left join does and marks the build rows its pairs match, and the build rows no mark selects come out after the whole probe, their probe columns NULL: from the `RightJoin` sink over a part pipeline, or from the operator itself over a serial probe, which then prepares its own marks |
| `PartRightJoinOperator` | a `Join` that emits its build rows (`plan::EmitsBuildRows`): a semi or anti join building on its left input, or a FULL join | the sink of the join's own probe pipeline: its parts run on the executor and their probes mark the build rows they match; a semi or anti join's parts hand on no row, a FULL join's their pairs and padded rows, handed on in part order; once every part is in, the build rows the marks select (or do not, plus the NULL-key rows), in `JoinTable::rows()` order, in batches of `batch_size`, behind a FULL join's NULL probe columns (`BuildRowEmitter`); the same rows in the same order on any number of threads ([ADR 0026](adr/0026-join-performance.md), ADR 0037's OJ2) |
| `BuildsFirstOperator` | the sink of a part pipeline whose probes read builds | prepares the pipeline's builds (`exec::JoinBuild`: the `JoinTable` of a build input's parts, or of a drained operator's batches) at its first `Next`, outermost first and stopping after one that empties its join, then opens the sink and returns its batches; releases the builds once the sink's parts are done, or at `Close` |
| `RowCountOperator` | `RowCount` | one BIGINT row from the table's exact row count |
| `UnionAllOperator` | `UnionAll` | the batches of each input in input order, on the consumer's thread (an input that is a part pipeline runs its own parts); an input is opened when the previous one is exhausted and closed before the next one opens, so one input's resources at a time and none of an input a `Limit` never reaches; each batch rebuilt in the union's schema (input 0's names, nullable fields) with its selection kept, no row copied; the first failing input in order decides the error ([ADR 0036](adr/0036-union-all.md)) |
| `SetOperationOperator` | `SetOperation` | pure `UNION DISTINCT` hashes all columns and assigns each hash to a worker-owned index. Equal hashes compare full rows. Bounded windows compact the first occurrences in input order, and the indexes are released before the first output batch. Small inputs use one index. Mixed set operations use one `GroupTable` keyed on every column, the inputs read in full in written order, one open at a time as in `UnionAllOperator`; the rows of a starter (an input that can bring a row into the result: `plan::SetStarters`) insert their groups, every other input's only look theirs up (`KeyTable::Lookup`) and add none; per group and input a presence bit, or a count where the formula reads one (`plan::SetCounted`), charged to the budget; after the last input the formula gives each group its copies, in chunks: under a DISTINCT root each kept group once with its keys as first seen among the starters, selected over the table's chunks; under an ALL root each group repeated by its copies with its normalized keys, in batches of at most 64Ki rows; the first failing input in order decides the error ([ADR 0039](adr/0039-set-operations.md)) |

Pure `INTERSECT DISTINCT` and left-associated `EXCEPT DISTINCT` can use the same hash partitions
as `UNION DISTINCT`. The first operand inserts keys and later operands mark them. A difference
keeps only keys never marked by a later operand. Each partition has one writer, and retained
starter rows are emitted in first-seen order. Lookup windows hold row references and temporary
routing buffers. Row and binary-byte limits bound coalescing, and small windows run on the caller.
When no keys survive, remaining operands are still read in written order so their errors surface.
A query with a retry boundary can retry the serial set operation after an allocation failure.
The physical planner can bypass a directly preceding keys-only grouping and retain adaptive
part-local deduplication. For fixed-width keys, part workers can project just the key columns
and apply selections before handing batches to the set operator (`project_set_keys`). When
compaction would exceed a part's memory allowance or a query retries after memory pressure,
the consumer applies the selection instead.
Membership windows can group up to 64 tiles of 32,768 rows for fixed keys of at most eight
bytes per row. Wider keys, variable-length keys and unions retain the 16-tile row limit.
The existing budget, fragment and binary-byte limits can end a window sooner.
This implements the membership paths of X4p and PF12
([ADR 0039](adr/0039-set-operations.md)).
When a scalar aggregate directly above a left-associated distinct difference contains only
`COUNT(*)` calls, the set operator returns the surviving row count in a zero-column batch.
Each partition counts a key only on its first match across all later operands. The serial path
keeps normalized keys and one exclusion bitmap. Both paths skip gathering survivor rows, read
every operand and report `count_only_difference` in the profile.
For this count and for `INTERSECT DISTINCT`, identical lookup scans can share one encoded
build input. The first scan interns the projected label tuple. The set operation compares
tuple IDs and any other set keys, and the count does not need to decode the labels.
Consecutive inner joins with the same build key, NULL semantics, encoded schema, retained
columns and tuple ID mode can reuse the finished index, its columns and the probe scan
filter. A hit increments `reused_lookup_build` on the receiving `HashBuild`. Only the
original build records the rows it indexed. An incompatible join releases the old index
and builds its own from the encoded batches. Speculative builds with combined filters
still make their own pruning decisions. The last operand releases the index when its
probes finish. Closing or retrying the set operation clears the cache.
For large lookups, the first scan can partition binary tuples by hash across workers. Each
partition keeps its own dictionary across batches and compares the full tuples, including NULLs.
The partition number and local ID together identify a tuple. Workers write IDs at the original
row positions so replay preserves the association with each join key. Plans that decode labels
keep a single dictionary with dense IDs.
The first decoded batch estimates the total tuple width before encoding. A wide sample or an
encoding or cache allocation failure retries with ordinary lookup builds. Retained batches and
their directory are charged to the query memory pool.

When a shared dictionary encodes the entire key of an `INTERSECT DISTINCT`, each part needs
only the matching tuple IDs. The planner marks the outermost lookup of each operand for that
collector. Each build checks once that the retained ID column contains non-NULL 32-bit integers.
The tuples themselves can contain NULLs.

For an inner join with one ordinary equality, no residuals and a unique direct index on the
right, the probe writes matching IDs in input order. It skips unselected rows and NULL keys.
Only the ID column is meaningful in this output. A probe slice and typed placeholders keep
column positions stable through an optional projection. Other lookups use the ordinary join.
Part-local bitmaps still remove repeated IDs, including those from different lookup keys.
The final intersection preserves the first operand's encounter order and drains every operand.

A grouped part pipeline can route a family of conditional SUMs over the same value column.
The physical planner recognizes distinct VARCHAR equality literals and single-arm CASE
expressions with a NULL fallback, over integer or narrow DECIMAL values of unchanged type.
The group table classifies each row once and updates its corresponding SUM with the original
value array. Group creation, per-part state merges and finalization follow the ordinary path.

A shared grouped producer that verifies a unique lookup build can also pre-aggregate that
same family of sums. If the fact keys have bounded integer domains and their product is
small relative to the scan, it sums the value by the fact grouping key and join key before
probing the lookup. The lookup and conditional sums then run on exact subtotals. The
lookup is prepared and checked for uniqueness before the pre-aggregate opens its input.
DOUBLE lookup grouping keys retain the original plan so the first representation of each
floating-point key is preserved.

**Sharing exact sums across disjoint lookup slices.** Readers that join a shared aggregate
to small filtered lookups can restrict its fact scan with a distinct union of their lookup
keys. Each reader's own join still determines multiplicity. For compatible disjoint slices
of an exact SUM, the planner can instead join the lookup before grouping and share the final
groups. The executor checks that the lookup builds are unique before probing. If the attempt
fails, it retries the original plan. For eligible integer lookups, the Parquet scan maps each
matched key to its period before decoding the remaining fact columns.

A shared period aggregate can encode a VARCHAR grouping key from a small dimension build.
The build assigns one INTEGER ID per distinct byte string across all dimension batches and
keeps NULLs as NULLs. The join carries those IDs into the fact-side aggregation. The
producer decodes the grouped keys before its consumers read them, so those consumers still
see the original VARCHAR values for comparisons and ordering.

For a rollup over a part pipeline, wide decimal SUM and AVG can reuse the finest groups when
all intermediate sums fit in 38 digits. The exact scan row count bounds the number of inputs
through filters, computations, projections and joins that emit at most one row per probe row.
For a join that can emit multiple matches, the operator checks uniqueness in the prepared build.
The decimal argument must come from a checked producer such as arithmetic or a range-checked cast.
A CASE or COALESCE carries that proof only when every result arm fits. A raw scan can deliver values
outside the declared precision. The row bound times the proven magnitude must fit at the original scale. Without
that proof, each grouping set accumulates its own wide decimal state in the original order.

For an exact nested rollup with at least two subtotal levels, a part can route rows before
finishing its first batch. The batch must fill the routing sample (32,768 to 65,536 rows)
and the calls must allow raw routing. After grouping the first third, the worker compares
the number of groups with one quarter of the **whole batch**. If it already exceeds that
threshold, even a tail of repeats cannot achieve fourfold reduction. The worker routes the
tail to the final partitions, which consume it after the local groups. Otherwise the worker
finishes grouping the batch and applies the usual reduction test.

A grouped producer can distribute its output on one requested grouping column. Its part tables
still compare every grouping key. Raw rows, partial groups and derived grouping sets use the
same routing hash when the set includes the column. Normally each such subtotal is complete in
its root bucket, so it can be emitted directly after the local merge.

An exact nested rollup can split each of the 32 output buckets into two merge lanes when
every nonempty level retains the requested column. To spread the cost of the extra tables
the rollup needs at least 64 parts, a known scan bound of at least 64 × 65,536 rows and
two levels finer than a two-key subtotal. One hash
bit from the other key of that subtotal selects the lane. A part skips lanes with neither
local groups nor routed rows. Unused destinations share one empty batch per routing call.
The pair and all finer levels finish within each lane. Each single-key subtotal bucket
reads its two lanes in order, without building and repartitioning intermediate tables.
It reads the two-key subtotal in a complete chain and the root groups otherwise.
Emission drops the extra bit so the consumer still sees one bucket per key, including NULL.
The split is independent of worker count and memory pressure to keep group order stable.

Exact nested grouping sets can derive each
subtotal from its immediate finer level using the existing aggregate states and key chunks. The
part operator measures the first subtotal in the largest root bucket. If every nonempty subtotal
keeps the routing key, it can first estimate a batch assuming each subtotal is as large as the root.
When the entire rollup fits that estimate and at least two buckets share 4,096 or more groups,
workers build the first subtotal across buckets in parallel, starting with the largest buckets.
One bucket can also use this path if it qualifies for splitting below. Otherwise the operator
probes the largest bucket for tighter estimates. Under a memory limit,
those probes discard non-reducing colocated tables until their batch is selected.
When the first subtotal reduces the largest bucket at least fourfold and all levels fit in one
batch, each bucket builds the remaining levels in dependency order. Other batches read their
subtotals from the finest groups. When the active buckets leave workers idle,
workers can build different subtotals from the same immutable chunks. Each subtotal table has one
writer. Batches that need a shared key snapshot keep one task per bucket. A set omitting the
routing column completes its normal aggregation and sends its result batches to the bucket for
NULL. Projections remap a requested column and filters preserve the distribution. Unsupported
operators decline the request.

The first subtotal and ordered rank windows use `PlanWorkSplits` when their existing ranges
leave workers free. It assigns spare slots to the longest predicted task, breaking ties by input
position. It keeps at least 65,536 groups or rows per piece and at most four pieces per range.
It drops splits that do not lower the maximum task size and requires a reduction of at least
one fifth to justify the extra merge. Under memory pressure or with every worker occupied,
the original schedule stands. The consumer submits each phase to the same executor and waits
for it to finish. Worker tasks never wait for work they submitted.

For an exact nested rollup, the planner includes a shared sampling phase in its estimate.
Each bucket projects up to 65,536 root groups concurrently, including buckets that will stay
unsplit. Only the remaining groups count toward the minimum size of each parallel piece.
The operator keeps each prefix and divides the rest evenly among the proposed tasks only
when the prefix reduces fourfold or its duplicate frequency predicts fourfold reduction
within one piece. This estimate assumes uniform sampling and only affects scheduling.
If a rejected bucket prevents the required one-fifth reduction, all buckets continue
unsplit. Each task reads a contiguous range of the immutable key chunks into a private
subtotal. Merging the subtotals in range order preserves the first occurrence of each
key. The complete bucket determines whether to chain
later levels. The batch allowance includes an extra root-sized subtotal for the temporary
tables. If allocation fails, the operator releases them and retries from the original roots.
When building output from a routed rollup, empty buckets leave slots for later nonempty
buckets in the same wave. The operator still emits rows in physical bucket order.

An ordered rank window can reuse this layout when all its calls partition on that column.
It sorts disjoint ranges of row references on the query executor, compares the actual window
keys inside each bucket, and writes ranks in input row order. It passes the distribution to a
subsequent GROUP BY on the same column, which consumes each batch directly into its bucket's
aggregate table. A large mixed rank bucket can split even when every worker already has a
sort task. A sample of its partition keys selects a pivot that keeps each SQL partition on
one side. A range containing a single partition can skip the partition keys when sorting.
Splitting at partition boundaries targets up to four tasks per worker within the existing
bucket directory.
The profile counts populated buckets as `rank_buckets` and `group_buckets`, and extra sort
ranges as `rank_bucket_splits`.

When populated buckets leave workers free, the window can fill the row references in
parallel using disjoint destinations assigned in input order. With workers still available
after partition splitting, a large remaining range can sort in runs even when it contains
one SQL partition. Each merge pass divides the output into disjoint slices and binary-searches
their boundaries in the input runs. Row identity breaks sort ties. Each slice finds its initial
partition and peer group in the merged order using SQL comparisons alone, so ties crossing
slices receive the same rank. Split ranges share a budgeted scratch array of row references.
If the pool refuses the array, the window uses the original ranges. Both operators preserve
the upstream bucket assignment.

Large ordered windows, full sorts and top-N compactions can pack several sort fields into one
64-bit key when every value fits. Wider keys use up to 128 bits. Equal prefixes resume comparison
at the first unresolved field, and input row identity breaks ties. Ordinary sorts with a leading
VARCHAR keep their existing first-key sorter. The window profile counts rows sorted with packed
keys as `packed_sort_rows`.

For large partitioned running aggregates and compatible rank windows, the window can hash the
first partition column into local buckets. Workers count bucket sizes over contiguous row ranges
of at least 65,536 rows, splitting batches as needed. Each worker uses up to 64 KiB of hash
scratch and stores bucket IDs in the bytes later used for partition starts. A prefix sum in
range order assigns each worker disjoint positions in every bucket. Workers then scatter row
references in parallel, preserving input order within each bucket. The number of ranges is
bounded by the worker count and the number of buckets.

Each worker sorts a bucket and computes complete SQL partitions. Fixed-width
prefix results go straight to their final input-row positions in batch-sized Arrow buffers.
The profile counts those columns as `direct_prefix_columns`. A memory refusal during bucket
preparation can retry the sort and prefix evaluation using the single-range layout.

The aggregate states (`src/exec/include/antb1/exec/aggregate_state.h`) implement `Consume(values, selection)`,
`Merge` and `Finalize`. `COUNT(*)` is the true count of the selection; `COUNT(col)`, `SUM` and `AVG` walk the runs
of rows that are both selected and non-NULL (one bitmap AND); integer `SUM` and `AVG` accumulate in `antb1::Int128`
and `SUM` returns decimal128(38, 0), so nothing wraps at 64 bits; `MIN` and `MAX` run Arrow's `min_max` on the
filtered values of each batch and keep the best; `COUNT(DISTINCT col)` keeps the distinct values as the keys of an
Arrow `Grouper` (DOUBLE values normalized like `GROUP BY` keys) and counts them without NULL. The grouped states
(`src/exec/include/antb1/exec/grouped_aggregate_state.h`) keep the same accumulators per group, fed rows with a group
id each (`COUNT(DISTINCT col)`: a `Grouper` over the distinct (group, value) pairs); their `Merge` folds another
state's groups through a group map, so partial results of separate parts of the input can be combined
([ADR 0010](adr/0010-grouped-aggregation.md)). Semantics:
[sql-subset.md](sql-subset.md#semantics).

The private fixed-key grouping candidate binds supported aggregate calls once per table and validates each
input batch before its first update. The key table probes up to 256 rows at a time. Each aggregate reads its
payload at the same offset and updates its existing typed states from those group IDs. Callers that request
an ID for every input row can still obtain the full mapping. On an ordinary partition handoff, the finished
part owns its index and states, and each lane reads a list of source group IDs in part order. Only new
groups copy a stored key into the destination. Output materializes fixed keys in bounded ranges and preserves
first-seen representations for DOUBLE keys. Tests and benchmarks select this path explicitly.
[ADR 0019 implementation sequence](adr/0019-own-aggregation-hash-table.md#implementation-sequence-separate-reviewable-prs).

## Where to add things

| To add | Change | Also update |
| --- | --- | --- |
| SQL syntax | `src/sql/` (lexer, parser, AST, unparser) with tests in `src/sql/tests/` | [sql-subset.md](sql-subset.md) grammar |
| Name resolution or type rules | `src/plan/binder.cc`, `src/plan/scope.cc`, `src/plan/types.cc`, `src/plan/type_fold.cc` (the common type of CASE values and UNION ALL columns) | [sql-subset.md](sql-subset.md), [ADR 0004](adr/0004-types-null-overflow-semantics.md) if semantics change |
| A logical plan node | the variant in `src/plan/include/antb1/plan/logical_plan.h`; the compiler then points at every `std::visit` to extend (`InputsOf`, `WithInputs`, `OutputIds`, the ids a node reads and defines (`MaxColumnId`, `FreeVariables`), the position resolver, `CloneWithFreshIds`, pruning, `EstimateRows`, the shared sub-plans' origins and keys, EXPLAIN, the physical planner, the unnesting's descent in `src/plan/unnesting.cc`); then check the walks that compile for any node but assume a shape, such as the semi-join reduction's gate in `src/plan/unnesting.cc` | tests in `src/plan/tests/` and `src/exec/tests/` |
| An optimizer rule | `src/plan/optimizer.cc`; a rule of the unnesting, `src/plan/unnesting.cc` (one rule per node type in its descent) | tests in `src/plan/tests/optimizer_test.cc` or `src/plan/tests/unnesting_test.cc`, an EXPLAIN golden in `tests/cli/` |
| A physical operator | `src/exec/`; its name in the physical planner (`Builder::Name`), and metrics for its phases through `profile()` and `ProfileTimer` | tests in `src/exec/tests/` |
| A SQL feature antb1 now answers | the modules above | `.slt` records in `tests/slt/cases/` (`pixi run slt-complete`), the feature in `tests/slt/supported_features.h`, [sql-subset.md](sql-subset.md); when `pixi run test-data` reports a new ClickBench pass, the ratchet `tests/data/clickbench_status.json` and the status table; when a query derived from TPC-H or TPC-DS starts to pass, `tests/data/tpch_status.json` or `tests/data/tpcds_status.json` and its table |
| A table source or file format | a new `plan::Table` implementation in `src/io/` | an ADR if it needs a new dependency |
| A CLI flag or subcommand | `src/cli/cli.cc` | tests in `src/cli/tests/`, CLI goldens in `tests/cli/`, [sql-subset.md](sql-subset.md) |
| An output format | `src/engine/format.cc` | tests in `src/engine/tests/` |
| A micro benchmark | `bench/micro_bench.cc` | [benchmarks.md](benchmarks.md) |
| A module edge or external library | `cmake/Antb1Modules.cmake` (ask a maintainer first) | this page and a new ADR |
| A cross-module test suite | `tests/CMakeLists.txt` | [testing.md](testing.md) |
| A pixi task | `pixi.toml`, in exactly one environment (ask a maintainer first) | the command table in [AGENTS.md](../AGENTS.md) or [ci.md](ci.md) |
