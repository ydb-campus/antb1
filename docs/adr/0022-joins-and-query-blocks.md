# 22. Joins, query blocks and uncorrelated subqueries

Date: 2026-10-02

## Status

Accepted (with the maintainer-approved roadmap for joins, query blocks and uncorrelated subqueries)

## Context

- **The target:** the 22 queries derived from TPC-H. Query numbers in this ADR are theirs, not ClickBench's. Each of
  them exits 4 today, at its first unsupported construct. (Seven pass since J2b: Q1, Q3, Q5, Q6, Q10, Q12 and Q14,
  `tests/data/tpch_status.json`.) On 2026-10-02 the maintainer approved a roadmap to all 22,
  with the decisions cited here by their ids (C6, C8, C9, C10, C16) and the PRs named in the Plan below. Its DECIMAL
  work is ADR 0021, its correlated subqueries are ADR 0023, and this ADR designs the rest of the relational work.
  What the queries need from it:
  - **Inner equi-joins of several FROM items:** 17 queries (Q2, Q3, Q5, Q7-Q12, Q14-Q21). Q5's join graph has a
    cycle, Q9 joins on a two-column key, and in Q2, Q8 and Q9 the FROM order starts with two tables that share no
    predicate, so joining in FROM order would build a cross product.
  - **Aliases and qualified names:** Q7, Q8 and Q21. Q7 and Q8 join a table with itself.
  - **Derived tables:** Q7, Q8, Q9, Q13 and Q22, each the only FROM item of its block.
  - **One common table expression** (Q15), referenced twice.
  - **One LEFT JOIN** (Q13), whose ON holds a conjunct on its right table only.
  - **Uncorrelated subqueries:** scalar ones in Q11 and Q15, IN in Q18 and NOT IN in Q16. Q20 and Q22 hold
    uncorrelated subqueries next to correlated ones.
  - **Correlated subqueries:** Q2, Q4, Q17, Q20, Q21 and Q22. They are ADR 0023's subject.
  - **An OR across tables:** Q19's only equality between its two tables sits inside every branch of an OR.
- **What they never need** (the research read all 22 texts):
  - a subquery under OR, in CASE or in a select list: every subquery is a top-level conjunct of WHERE or HAVING;
  - a scalar subquery that is not an ungrouped aggregate;
  - USING, NATURAL, RIGHT or FULL joins, LATERAL, nested joins or set operations;
  - a DOUBLE join key.
- **Their data:** every join key pair has one type on both sides (BIGINT with BIGINT, INTEGER with INTEGER), and no
  key is NULL. NULL keys, dangling keys and duplicate dimension keys therefore need fixtures of our own.
- **The front end today** parses one query block with one FROM item (`sql::SelectStatement`). The parser rejects
  comma lists, every join keyword, aliases, qualified names, derived tables, WITH and subqueries with exit code 4.
  Its reserved words (`kReservedWords`: the join keywords, `QUALIFY`, `WINDOW` and others) cannot be unquoted names,
  but words such as `SEMI` and `ANTI` are not reserved. The depth limit of 256 levels
  ([ADR 0008](0008-parser-and-unparser.md)) counts expressions only.
- **The binder today** binds one table. `plan::BoundColumn` is `{index, name, type}`, where `index` is the position
  in the input node's output; computed columns get temporary index bands (`kPreBase`, `kPostBase`) that the binder
  relocates when it assembles the plan, and a WHERE predicate goes to the scan's filter or to a computed filter by
  comparing its index with the table's width.
- **The logical plan today** has nine node kinds, each a leaf or with one input (`plan::InputOf` returns one). The
  four optimizer passes, EXPLAIN and the physical planner each walk one chain, and `plan::Optimize` cannot fail.
- **The executor today** ([ADR 0013](0013-parallel-execution.md)):
  - Part pipelines (`Filter`, `Compute` and `Project` over a `Scan`) are built once per part by a factory and run on
    the pool. Sinks merge the parts' partial results in part order, through a window of twice the threads.
  - The GROUP BY sink splits each part's groups into 64 partitions by key hash (`exec::KeyHashes`, deterministic),
    and `exec::PartitionLanes` merges each partition's parts in part order, one lane per partition.
  - `exec::MemoryBudget` counts every buffer and, through reservations, the operators' own containers. The window
    narrows above half the limit, and a part that runs out of memory next to others runs again alone.
  - Every wait happens on the consumer thread: a worker that blocks on pool tasks can deadlock the pool
    ([ADR 0014](0014-two-level-aggregation.md)).
- **Arrow's `Grouper` cannot be probed by several threads.** Its `Lookup` is not const and writes the grouper's
  scratch state, so concurrent probes of one grouper race. It also keeps only distinct keys and cannot be pre-sized.
- **Arrow's Acero is not installed, and it emits rows in schedule order.** The environment has `libarrow` and
  `libarrow_compute` but not `libarrow_acero`, and `exec` may link only the first two (`cmake/Antb1Modules.cmake`).
  Acero's hash join hands each output batch to a callback on whichever thread produced it.
- **Statistics:** the footers give row counts, part rows and, for integer-valued columns, exact min, max and NULL
  counts per part (`plan::Table::part_stats`). DuckDB's Parquet writer also stores distinct-count hints, but only for
  dictionary-encoded column chunks, and `plan::Table` does not expose them yet. No statistics persist between
  queries; the plan of 2026-09-29 had sketches come with joins.
- **Answers must not depend on the thread count:** an answer with 4 threads is byte-identical to one with 1 thread
  (ADR 0013), and EXPLAIN does not depend on it either.

## Decision

### Front end

- **A flat FROM list, not a join tree.** A FROM clause is a list of items, and each item after the first carries its
  connector to the items before it: a comma, `CROSS JOIN`, `[INNER] JOIN ... ON` or `LEFT [OUTER] JOIN ... ON`. As
  in DuckDB, a JOIN binds tighter than a comma and associates to the left, so the items from the last comma up to a
  LEFT JOIN form its left input. Without nested joins (parenthesized ones, or a JOIN whose ON comes after a later
  JOIN) this represents every FROM clause, and no walk of the AST recurses along the list: a long chain of joins
  cannot overflow the stack when it is copied, compared or printed. The plan that the binder builds from it is a tree
  of joins whose walks recurse per node; the relation limit below is what keeps every such walk bounded. The grammar
  grows by these rules (in the notation of docs/sql-subset.md):

  ```ebnf
  statement  = query , [ ";" ] ;
  query      = [ "WITH" , cte , { "," , cte } ] , block ;
  cte        = identifier , [ columns ] , "AS" , "(" , query , ")" ;
  block      = "SELECT" , select_list , "FROM" , from_list (* then WHERE to LIMIT, as today *) ;
  from_list  = from_item , { "," , from_item
                           | "CROSS" , "JOIN" , from_item
                           | [ "INNER" ] , "JOIN" , from_item , "ON" , expr
                           | "LEFT" , [ "OUTER" ] , "JOIN" , from_item , "ON" , expr } ;
  from_item  = ( identifier | string_literal | "(" , query , ")" ) , [ [ "AS" ] , identifier , [ columns ] ] ;
  columns    = "(" , identifier , { "," , identifier } , ")" ;
  column_ref = [ identifier , "." ] , identifier ;
  primary    = (* as today, with column_ref for a column *) | "(" , block , ")" ;
  condition  = (* as today *) | sum , [ "NOT" ] , "IN" , "(" , block , ")" | "EXISTS" , "(" , block , ")" ;
  ```

- **ON conditions** are split into conjuncts like WHERE, and their names resolve in the FROM items up to their own
  JOIN, never in a later one (rule 10 below). The ON conjuncts of an inner join then behave as WHERE conjuncts; a
  LEFT JOIN keeps its ON with the join (see the logical plan). ON gets an aggregate-placement context of its own, in
  which an aggregate is an error.
- **Nested query blocks:** derived tables, WITH lists, scalar subqueries, `[NOT] IN (query)` and `EXISTS (query)`
  parse as blocks of their own (`NOT EXISTS` through the prefix `NOT`).
  - Each block starts fresh aggregate-placement contexts: an aggregate in the select list of a subquery inside WHERE
    is legal.
  - Every nested block counts against the depth limit of 256 levels, together with the expressions around it, so
    neither the parser nor any recursive walk of the AST can overflow the stack.
  - **At most 256 relations per query.** The depth limit bounds the AST, not the plan that the binder builds from it:
    a FROM list becomes a left-deep tree of joins and each CTE reference a sub-plan of its own, and every walk of the
    plan recurses per node (the optimizer passes, EXPLAIN, the physical planner, the operators' `Next` calls and the
    plan's destruction). Before anything is bound, `CheckSupported` counts the FROM items of every block as
    relations, those of a CTE's body once per reference to the CTE (an unreferenced CTE is never bound, as in
    DuckDB). Each CTE's count is computed once, so counting stays linear, and a query of more than 256 relations
    exits 4, like the depth limit. Every block has a FROM item, so the count bounds the subqueries too, and with them
    the size and depth of every plan. The largest of the 22 queries joins 8 relations in one block, far below the
    limit.
  - Update (2026-10-10, J2b-2): the count is one block's FROM items, since a derived table, a CTE and a subquery
    still exit 4 before it; J4 and J5 add the sub-plans and the per-reference counting. It is checked before the
    per-item checks, so a query of 300 items reports the limit and not its first LEFT JOIN.
  - The doubly parenthesized `x IN ((query))` exits 4: DuckDB reads it as an IN subquery, while `x IN ((query), 3)`
    is a list that holds a scalar subquery. `(WITH ...)` inside an expression exits 4 too.
  - Update (2026-10-09, roadmap PR S4a): the parser accepts derived tables and WITH lists, and the binder exits 4 for
    them until J4; S4b adds the subqueries in expressions.
    - A CTE's name and the names of a column alias list follow S3's rules for a table alias without AS. DuckDB also
      takes a string there and a trailing comma in a column alias list, which exit 4. A CTE's column alias list is
      kept at any length (DuckDB ignores the extra names).
    - A CTE name that repeats an earlier one of its list, ASCII case-insensitively, is a syntax error at that name,
      as in DuckDB, before the repeated CTE's query is parsed (an escape or dollar-quoted string name exits 4 first).
    - A CTE named `BETWEEN`, `EXISTS`, `INTERVAL` or `OVER` is read quoted only, since these words are no unquoted
      table names (divergence D21).
    - `WITH RECURSIVE`, `MATERIALIZED`, `NOT MATERIALIZED` and `USING KEY` exit 4; `RECURSIVE` before AS, `(` or
      USING names the first CTE, as in DuckDB.
    - Depth: a derived table's or a CTE's query is one level below the clauses around it, and `sql::Depth` counts the
      same levels as the parser: 256 derived tables in each other parse, the 257th exits 4.
    - For J4: DuckDB reads a string FROM item as a CTE's name before it reads it as a path
      (`WITH c AS (...) SELECT * FROM 'c'` reads `c`), so a string FROM item names a CTE first.
- **Names follow DuckDB 1.5.5,** as the research checked them against it. The binder implements them in steps (see
  the Plan): rules 1-6 in J2b (rule 1's CTEs and derived tables in J4); 7 and 8 in J4 (8 inside subqueries in J5);
  9, 12 and 13 in J5; 11 in J6; and the three parts of rule 10 (the scope of an ON, lateral references and a LEFT
  JOIN ON that reads outside the join) in J2b, J4 and J6.
  1. Each FROM item is one binding, and names match ASCII case-insensitively. A binding is named by its alias, else as
     DuckDB names it:
     - a table or a CTE by its name;
     - a path by its file name up to the first dot, leading dots skipped: `FROM 'dir/a.b.parquet'` binds as `a`;
     - a path with a glob character (`*`, `?` or `[`) by its whole text: `FROM 'dir/t*.parquet'` binds as
       `"dir/t*.parquet"`;
     - the derived tables of a block that have no alias, in FROM order, as `unnamed_subquery`, `unnamed_subquery2`,
       `unnamed_subquery3` and so on.
  2. An alias hides the table's name: with `FROM t AS a`, the name `t.x` is a bind error.
  3. Two bindings may have the same name (`FROM t, t`). A qualified reference `t.x` then resolves to the one of them
     that has a column `x`, and is ambiguous, a bind error, when both have one.
  4. An unqualified column found in two bindings is ambiguous, a bind error that names the qualified candidates. Two
     columns whose names differ only in case stay ambiguous, as today.
  5. `SELECT *` returns every binding's columns in FROM order, duplicates included. When two bindings of the same name
     share a column name, `*` is a bind error (`SELECT * FROM t, t`), like the qualified reference to that column
     (rule 3).
     Update (2026-10-31): stars stand anywhere among the select items, any number of times, each expanded where it
     stands. `t.*` expands the one binding of its own block named `t`: two of that name make it a bind error whatever
     their columns (unlike rule 3), and a `t` that only an enclosing block has is a bind error too, never rule 9's
     correlation, both as in DuckDB.
  6. A plain column item `a.x` is named `x`; inside an expression the qualifier stays as written: `sum(a.x)`,
     `(a.x + 1)`.
  7. A derived table's output names are de-duplicated (`x`, `x_1`). A column alias list may be shorter than the
     select list; a longer one is a bind error. A derived table needs no alias (rule 1 names it). A column alias list
     after a table name, a CTE name or a path exits 4 (DuckDB renames a table's leading columns).
  8. A CTE hides a catalog table of the same name and is visible inside subqueries.
  9. A name resolves in the innermost block that has it; a name found only in an enclosing block is a correlation
     (ADR 0023; until then it exits 4, never the bind error "does not exist").
  10. Within its block, an ON resolves names only in the FROM items up to and including its own JOIN, earlier comma
      siblings included (DuckDB answers `a, b JOIN c ON a.x = c.x`). A name that only a later item has is a bind
      error there, as in DuckDB (`a JOIN b ON b.x = c.x JOIN c ON a.y = c.y`), or a correlation when an enclosing
      block has it (rule 9); a later item's column never makes a name in an ON ambiguous. Once bound, inner ON
      conjuncts are treated as WHERE conjuncts, which gives DuckDB's answers. DuckDB also answers an implicitly lateral
      derived table; antb1 exits 4 for a lateral reference and for a LEFT JOIN ON that reads outside the join.
  11. A LEFT JOIN ON conjunct that reads only the right input filters that input, not the join's result.
  12. Scalar subqueries: their rules for columns and rows are under the uncorrelated subqueries below.
  13. A scalar subquery's result is named by its text in parentheses; the tests compare values and types, not names
      (divergence D8).
- **Words that cannot be implicit aliases** are every word that DuckDB 1.5.5 refuses as an implicit table alias and
  antb1 does not reserve, among them `SEMI`, `ANTI`, `ASOF`, `POSITIONAL`, `PIVOT`, `PIVOT_WIDER`,
  `PIVOT_LONGER`, `UNPIVOT`, `TABLESAMPLE`, `AT`, `ONLY` and `RETURNING`. DuckDB also refuses `QUALIFY`, `WINDOW`,
  `LATERAL`, `NATURAL`, `SIMILAR` and `COLLATE`, which antb1 already reserves. DuckDB reads
  `t semi JOIN u ON t.x = u.x` as a semi join and the same with `anti` as an anti join; read as an alias, the word
  would run an inner join instead, a silent wrong answer.
  - After a FROM item such a word is never an alias, and it gets an error of its own: `kUnsupported` where DuckDB
    gives the word a meaning there (`SEMI JOIN is not supported`), a syntax error where DuckDB refuses it there too.
    S3's parser tests enumerate every word.
  - They are not added to the parser's reserved words, which decide result-name quoting (D8) and would break
    columns of those names.
  - After AS, antb1 accepts what DuckDB accepts; a quoted alias is always allowed.
- **Canonical forms** (ADR 0008's round trip and idempotence hold for every new form):
  - every alias prints as a quoted `AS "a"`, written with AS or not, so the oracle, which reads `sql::ToSql` output,
    never reads an alias as a join keyword;
  - `JOIN` prints as `INNER JOIN`, and `LEFT OUTER JOIN` as `LEFT JOIN`;
  - a qualified name prints its qualifier, quoted where the source quoted it;
  - a nested block prints in parentheses, and a column alias list as `("c1", "c2")`.

  Every canonical form is SQL that DuckDB parses with the same meaning.
- **Exit code 4 for the rest:** `USING`, `NATURAL`, `RIGHT` and `FULL` joins, `LATERAL`, nested joins (parenthesized
  ones, and a JOIN followed by another JOIN before its ON), `schema.table` in FROM, `t.*`, `a.b.c`, a column alias
  list after a table, CTE or path (rule 7), `WITH RECURSIVE` and `MATERIALIZED`. The binder's `CheckSupported` walks
  the FROM items, ON conditions, CTEs and subqueries before any table resolves, so such a join exits 4 even over a
  table that is not registered. Each grammar PR lands ahead of the engine, as the expressions did (ADR 0008's
  update): the binder rejects every form it does not answer yet with exit code 4.
  Update (2026-10-31): `t.*` as a select item is answered (rule 5); inside an expression it still exits 4.

### Logical plan

- **Stable column ids come first** (P1 and P2, before any join code; decision C6).
  - Every column a node outputs gets a plan-unique `ColumnId`, which `BoundColumn` and `ColumnExpr` carry, and every
    node exposes the ids it outputs. The binder and every optimizer pass refer to columns by id.
  - `plan::ResolvePositions`, the last step of `plan::Optimize`, fills each `index` with the column's position in its
    input's output. The executor and its hand-built test plans stay positional and unchanged.
  - Join ordering, pushdown into either input, pruning across two inputs, sub-plans and the free variables of
    ADR 0023 all need a column to keep its identity when its position changes. With positions, the multi-table
    binder and the pruning would be written for positions first and rewritten for ids later.
- **Scopes of bindings (J2a).** A binding is one FROM item: its name, its source (a table or a bound sub-plan) and
  its columns (id, name, type, and whether it is stored as FLOAT). A block's scope holds its bindings and links to the
  scope of the enclosing block. Scopes replace the single-table column lookup, the table width and the positional
  FLOAT check.
  - Update (2026-10-07): P2 had already removed the table width and the positional FLOAT check. `plan::Scope`
    (`src/plan/scope.h`) replaces the single-table column lookup and the binder's table and schema members. A column
    without an engine type keeps its id and slot, and is `kUnsupported` only where it is referenced.
- **Join nodes (J1a).** `JoinNode` has two inputs, a kind, key pairs of one common type each, residual conjuncts
  over both inputs and the chosen build side. A match is a pair of rows with equal keys whose residual is true; a
  NULL key never matches.

  | Kind | Output columns | Rows | Planned from |
  | --- | --- | --- | --- |
  | inner | left, then right | every match | commas, `CROSS JOIN`, `INNER JOIN` |
  | left | left, then right | every match, and each left row without one, padded with NULLs | `LEFT JOIN` (J6) |
  | semi | left | each left row with a match, once | `x IN (query)` (J5); `EXISTS` (ADR 0023) |
  | anti | left | each left row without a match | `NOT EXISTS` (ADR 0023) |
  | null-aware anti | left | as SQL's `NOT IN` (see below) | `x NOT IN (query)`, `NOT (x IN (query))` (J5) |
  | one-row | left, then right | each left row with the right input's single row | a scalar subquery (J5) |

  Every consumer handles both inputs: a list of inputs and a rebuild over new inputs replace the single-input
  helpers; every optimizer pass handles the node on ids; projection pruning splits what is needed between the inputs
  and adds the columns of the keys and residuals; EXPLAIN renders both inputs, with qualified column names. The
  physical planner rejects a kind with `kUnsupported` until J1b (inner) or E2 (the others) implements it.
- **Inner blocks.** The FROM items that commas, `CROSS JOIN` and `INNER JOIN` connect form an inner block, and their
  ON conjuncts, bound in the scope of their ON (rule 10), join the block's WHERE conjuncts. A LEFT JOIN with its two
  inputs is one fixed unit: a single relation of the enclosing block, while each of its inputs is planned as an inner
  block of its own.
- **WHERE classification (J2b).** Each conjunct goes by the relations of its block that it reads, which ids give
  directly, also through the `Compute` that an OR or NOT conjunct is lowered into; a binding inside a fixed unit
  counts as the unit:
  - **One relation:** directly above it. Over a scan, part pruning and filter pushdown
    ([ADR 0020](0020-filter-pushdown.md)) apply as today. Over a LEFT JOIN unit, a conjunct that reads only the unit's
    left input moves on into that input, and one that reads its right input stays above the unit.
  - **An equality between two relations,** each side reading one of them, whose common type is not DOUBLE: a key of
    the join that brings the second of them in. Both sides are cast to that common type (DECIMAL included,
    ADR 0021): the key hash reads raw bytes, so an INTEGER key would never meet the equal BIGINT. A side that is an
    expression is computed below the join.
  - **Anything else** (a non-equality across relations, an OR or NOT across relations, a side that reads two
    relations, an equality whose common type is DOUBLE): a residual, directly above the lowest join that brings all
    its relations in.
  - **No DOUBLE keys yet:** an equality whose common type is DOUBLE never becomes a key, whichever side makes it
    DOUBLE: a DOUBLE or FLOAT column, or a DOUBLE expression such as `/` or an AVG of numbers. On raw bytes `-0.0`
    would never meet `0`, which DuckDB matches; a DOUBLE key needs GROUP BY's normalization of `-0.0` and NaN, and
    waits until a query joins on DOUBLE columns. In WHERE and in an inner ON such an equality stays a residual, so a
    join graph connected only through it exits 4 (see the connectivity rule). An IN or NOT IN subquery with that
    common type, and a LEFT JOIN whose ON has no other key, exit 4.
  - Update (2026-10-10, J2b-2): an equality whose two sides have no exact common key type stays a residual as well,
    exactly as a DOUBLE one does, so a graph connected only through it exits 4 with the same cross-product error: the
    key type is the narrowest type both sides widen to exactly (`plan::IsExactWidening`), which two integers always
    have and a DECIMAL with a DECIMAL or an integer has below 39 digits, so BIGINT against DECIMAL(38,30) has none.
    An equality on a FLOAT-stored column keeps divergence D11's exit 4 at the comparison instead, since the binder
    rejects a FLOAT column compared with another expression before anything is classified: one uniform FLOAT rule.
- **OR factoring (J3).** Before classification, `(A AND X) OR (A AND Y)` becomes `A AND (X OR Y)` for every conjunct
  `A` that all branches share, compared by structure (`sql::EqualIgnoringSpans`). AND distributes over OR in
  three-valued logic too, so the rewrite is exact. When a branch has no conjunct left, the OR is true and is
  dropped: `A OR (A AND Y)` is `A`. A shared equality then becomes a key, a shared single-binding conjunct reaches
  its scan, and what is left of the OR is classified like any other conjunct: a residual when it reads several
  relations. Filters implied by an OR (each binding's conjuncts from every branch, OR-ed) are deferred.
  - Update (2026-10-10, J3): shipped as `src/plan/or_factoring.h`, called per element of `WHERE` and of an inner
    `ON`; `HAVING` is not factored. Q19 passes, so the TPC-H-derived ratchet moves to 8 of 22.
  - Update (2026-10-21, J3): **the implied filters are no longer deferred** -- the sentence above was left standing
    after they shipped. `DeriveImpliedInLists` (`src/plan/or_factoring.cc`) derives them per COLUMN rather than per
    binding: where every branch of a top-level OR constrains one column to literals, their union holds for every row
    the OR keeps, so `(c = 'A' AND x) OR (c = 'B' AND y)` contributes `c IN ('A', 'B')` beside the OR. The OR stays
    where it is, which is what makes the derived conjunct redundant and so unable to change an answer -- only a plan.
    Shipped 2026-10-15 in `f6c8563` (#144), which recorded the change in docs/sql-subset.md rather than here because
    this path is CODEOWNERS-owned.
  - Update (2026-10-10, J3): the drop rule above is implemented as bind-then-drop, not as a plain drop. Taken
    literally, dropping `A OR (A AND Y)` down to `A` deletes `Y` before it is ever bound, so a bind error inside it
    disappears and `WHERE id = 1 OR (id = 1 AND nope > 1)` would answer instead of reporting that `nope` does not
    exist — against this ADR's own rule that DuckDB's bind errors stay bind errors. The rewrite therefore hands such
    an OR back separately and the binder binds it for its errors alone, discarding the result: `BindBool` mints no
    column id and appends to no member, so nothing of the dropped OR reaches the plan or costs anything at run time.
  - Update (2026-10-10, J3): one level only, as the scope above implies but did not say. A branch's own nested `OR`
    is a conjunct of that branch and is not descended into, a `NOT` is one opaque conjunct, and a plain `BETWEEN` is
    one conjunct, so two branches with different bounds share no half of it. Matching stays literal: `a.k = b.k` and
    `b.k = a.k` are different conjuncts, so that query still exits 4, and every branch must share a conjunct for it
    to be hoisted — two of three are not enough.
  - Update (2026-10-10, J3): hoisting changes when a conjunct is computed, which widens the reach of divergence D16
    rather than adding a divergence. A hoisted conjunct is a `WHERE` conjunct of its own, whose operands antb1
    computes for every row, so `id = 6 AND i16 * 2 > 1 OR id = 11 AND i16 * 2 > 1` fails on an overflow that the
    `OR`'s own argument order would not have reached; the result of the factoring written by hand,
    `i16 * 2 > 1 AND (id = 6 OR id = 11)`, has always failed the same way, and DuckDB answers both. It cuts the
    other way too: a shared comparison that folds to never-true computes nothing once it is a conjunct of its own
    (D14), while inside the `OR` it keeps NULL for a NULL operand and so computes its operand, so
    `i16 + 1 > 40000 AND id = 6 OR i16 + 1 > 40000 AND id = 11` answers where the unfactored shape overflows.
    Both directions are pinned in `tests/slt/cases/joins/or_factoring.slt`, the second for antb1 only: whether
    DuckDB reaches such an overflow is its cost model's choice, and it was observed to answer under the test
    harness and to fail through its Python API on the same query — which is what D16 records.
  - Update (2026-10-10, J3): a warning for J6. A LEFT JOIN's ON classifies conjuncts by other rules — one that
    reads only the preserved side is a residual there, because a left row that fails it is padded and not dropped —
    so factoring a LEFT JOIN's ON must keep every hoisted conjunct inside the ON and must never let rule 11 push one
    that reads the preserved side below the join. Factoring is restricted to `WHERE` and inner `ON` for that reason,
    not only because LEFT JOIN is still unsupported.
- **Connected join graphs only.** The relations of an inner block are the nodes of its join graph and its keys are
  the edges; residuals connect nothing.
  - The binder rejects a disconnected graph with exit code 4, whether the cross product is written with a comma or
    with `CROSS JOIN`. Cross products have no design yet, and one planned by accident grows with the product of its
    inputs.
  - The keyless one-row joins of scalar subqueries are exempt: their right input has exactly one row.
  - Update (2026-10-31): so is a FROM item of exactly one row -- a derived table or a CTE reference whose query is
    an aggregate without GROUP BY, HAVING, LIMIT or OFFSET -- that no key, residual or condition of its own reads.
    It joins the key-connected others as a one-row join, after them in FROM order. A condition on it alone stays
    refused, as it could leave the join's right input with no row; a subquery conjunct that reads it joins above.
  - Update (2026-11-07, [ADR 0040](0040-nested-loop-joins.md)): cross products get a design. Once ADR 0037's OJ4b
    is built, a disconnected graph is no longer refused. A join with no equality key, inner and later LEFT and FULL,
    is a nested loop whose conditions are residuals, and the join-order cost search places cross products. The
    one-row joins above stay as they are.
- **Join order (J2b, decision C9): greedy and left-deep, from footer statistics only.**
  1. The probe is the relation with the largest footer row count (for a sub-plan or a fixed unit, its estimate).
  2. Then, of the relations connected to those already joined, the one that gives the smallest estimated result
     joins next. Every equality between it and the joined relations becomes a key of that join, so the equality
     that closes a cycle becomes a second key.
  3. An equi-join of L and R is estimated as |L| × |R| / max(dom(L key), dom(R key)). The domain dom is the key
     column's exact integer range (max - min + 1 over the parts), else its footer distinct-count hint, else its
     relation's row count. A column's distinct-count hint is the largest over its parts, used only when every part
     has one: the writer stores a hint per part, and the largest is a lower bound of the column's count. With several
     key pairs, the pair with the largest domain decides: a lower bound of the whole key's domain, so the estimate
     errs high. A LEFT JOIN unit is estimated like an inner join of its inputs, but never below its left input.
  4. A single-table filter scales its relation by a selectivity: from the min/max range for a range comparison on an
     integer-valued column, from the distinct-count hint for an equality or an IN list, and a fixed default
     otherwise. A sub-plan is estimated from its input, an ungrouped aggregate as one row.
  5. Ties go to the relation that comes first in FROM.

  The domains keep a many-to-many edge (a key with few values on both sides) out of the order while a key edge is
  available; ordering by row counts alone can take such an edge first and multiply the intermediate result. The
  plan normally depends on footer metadata. [ADR 0026](0026-join-performance.md#bounded-build-side-refinement)
  permits a bounded dimension read for a close build-side decision. Join answers are the same for any thread count.
  - Update (2026-10-09, J2b-1): `src/plan/join_order.h` computes rules 1, 2, 3 and 5 for the tables and sub-plans
    of an inner block, and rule 4's estimate of a sub-plan, but no filter selectivity; fixed units, a LEFT JOIN unit
    among them, come with J5 and J6. It adds three refinements. The domain of an exact range is capped at the
    column's non-NULL rows, min(max - min + 1, non-NULL rows): a sparse key, a few values spread over a wide range,
    would otherwise shrink every estimate of its joins to one row and put them first. An estimate is computed in 128
    bits, rounded down and saturated at 2^63 - 1, and is at least 1 unless an input has no row or a key column no
    non-NULL value (then it is 0). A relation of unknown rows counts as the largest, also where its rows stand in for
    an unknown domain.
  - Update (2026-10-22): **an unknown domain no longer stands in its relation's rows, because this ADR stated both
    halves of a hazard and never joined them up.** Four lines above, it says the domains are what keep a
    many-to-many edge out of the order, since "ordering by row counts alone can take such an edge first and
    multiply the intermediate result". Then the refinement above made an unknown domain read as exactly that: the
    relation's rows. An edge with one such side therefore divided by the row count instead of by the domain the
    footers did know, because the pair's divisor is the larger of the two.
    - **A domain divides, so it is the mirror of a row count and not its twin.** Unknown rows must read as the
      largest because rows multiply, and the largest reading is the most rows. A domain in a denominator inverts
      that: the largest reading is the FEWEST rows, which is the one direction an estimate may not err in. The two
      helpers sat beside each other with the same word and opposite safety.
    - **Measured, and it is not a small error.** A derived table's columns carry no domain at all -- the binder
      reads one only from a table -- so an edge between a base-table column of 25 values and a derived column of
      1,200,243 rows divided by 1,200,243. A join the search then ranked **cheapest at 150,000 rows produced
      6,697,748,923**, and the query ran **145.2 s where the same query with that one join ordered differently runs
      140.6 ms: 1033x**, same answer either way. With the domain read correctly the estimate lands within 8% of the
      truth: one wrong input, nothing else.
    - **What it now does.** An edge divides by the largest of its two sides' domains that the footers know, and an
      unknown side contributes nothing. One known side is enough: since the divisor is the larger of the two
      domains, and the unknown one can only be larger or smaller with nothing to say which, the known domain is
      the whole of what the pair's selectivity is known to be. Where neither side is known the edge divides by 1
      and the join reads as the
      product of its inputs -- deliberately the most pessimistic reading available, since any value between "the
      largest domain possible" and "no information" is a guess, and a guess here is paid for in materialised rows.
    - **No query of the 22 reached it**, because none of them joins on a derived table's column inside a block
      where the order matters. Every rewrite that introduces a derived table does reach it, which is how it was
      found: the first attempt at moving a grouped aggregate below a join hit it immediately.
    - **Two tests encoded the old reading as correct, and both are now corrected rather than relaxed.** One
      asserted an estimate of 10 for a join whose output its own comment put at 5,000 -- a 500x under-statement,
      labelled "the control"; it now reads 10,000, a 2x over-statement. The other was a guard against moving a
      semi join onto more rows than it would see above (ADR 0029's D0), and its comment credited "a wide key
      domain" that did not exist: the fixture's table declared a row count and no statistics, so the guard rested
      on the substitution it was testing against. The fixture now declares the domain, which is the number the
      estimator used to invent, so that case reads as it always did and now for a stated reason.
    - **A guard against the shape was considered and refused.** Penalising a join whose only edge has a tiny
      domain fires on 9 of the 22 -- every one a dimension lookup where the small side's key is its primary key,
      including Q09's own supplier-to-nation join, which is the query ADR 0026's C5 rule exists to protect. The
      discriminating condition is non-uniqueness on both sides, which the metadata gives for a base table and
      cannot give for a derived one, so the fix belongs at the input and not at the decision. Propagating a base
      column's domain through a derived table's pass-through columns would narrow the remaining gap and is left as
      its own item.
- **Build sides.**
  - An inner join builds on the input with the smaller footer row count, where a join below stands in with its
    estimate, and on the relation being added on a tie. With the largest relation as the probe, the probe side
    normally streams through all of a block's joins in one pipeline.
  - An outer, semi, anti or one-row join is a fixed unit for ordering, and builds on the side whose rows it does not
    preserve: a LEFT JOIN on its right input, a semi or anti join on its subquery, a one-row join on its single row.
    Building on the preserved side needs build-side output, which waits for its own ADR.
    Update (2026-10-18, [ADR 0029](0029-dynamic-join-filters.md)'s D0): **a WHERE semi join whose key reads one
    relation of the block is no longer a fixed unit.** It is a filter -- it keeps or drops a row of its left input
    and never duplicates one -- so it runs on that relation's own branch, below the joins rather than above them, and
    a joined row matches exactly when its row from that relation matches. It moves only where the relation's estimate
    does not exceed the estimate of the tree it would otherwise stand on, since a semi join probes the rows of
    whatever it stands on. Everything else in this bullet is unchanged, this one included for a null-aware anti join,
    a dependent join, and a key the join computes in a layer of its own. `Binder::PushableSemiJoin` holds the
    conditions and `plan.BinderTest.ASemiJoinOverOneRelationRunsOnItsBranch` pins each of them.
  - Update (2026-10-10, J2b-2): an inner join builds on the relation it adds, always. The smaller-footer-rows choice
    above, and join-order rule 4's filter selectivity, are deferred together to the cost-based-ordering trigger
    below: both need estimates that account for filters, and `OrderJoins` decides the side in one field, so the
    change is local when they arrive.
  - Update (2026-10-14): **they have arrived.** A run of all 22 at SF 1, SF 10 and SF 100 fired the
    cost-based-ordering trigger below, and the build-side trigger for the preserved side with it, naming the queries
    it predicted. [ADR 0026](0026-join-performance.md) records the evidence and takes over both items, the estimates
    that account for filters and the side they decide.
  - Update (2026-10-10, J2b-2): one equality is one key, however often it is written. The binder drops a repeated
    edge between the same relation pair on the same two columns, in either orientation, so `JOIN b ON a.k = b.k`
    with `WHERE b.k = a.k` costs one hash column, not two. A `JoinNode::span` is the connector that added the
    join's relation, or that relation's own text when it is the first FROM item and so has no connector.
- **LEFT JOIN (J6).**
  - The ON condition stays with the join. ON conjuncts that read only the right input are pushed into it (rule 11),
    equalities between the two inputs are keys as in WHERE, and every other ON conjunct is a residual of the join,
    even one that reads only the left input: a left row that fails it is padded, not dropped. An ON conjunct that
    reads a binding outside the join's two inputs (a comma sibling before them; later items are out of its scope,
    rule 10) exits 4.
  - A LEFT JOIN without a key between its two inputs (an ON with no equality between them, or only ones whose common
    type is DOUBLE) exits 4, as a disconnected inner graph does: E1's table and E2's candidate pairs need a key.
  - The binder routes a WHERE conjunct that reads only the preserved side below the join. A conjunct that reads
    the null-supplying side binds above it so it can also evaluate the padded rows.
  - The binder orders the inputs separately and keeps the LEFT JOIN as a unit in the enclosing join order. Its
    ON equalities never feed equivalence classes (ADR 0023's U3 builds those from the correlated conjuncts
    alone, which excludes a LEFT JOIN's ON by construction).
  - Update (2026-12-06). The logical optimizer can turn an ordinary left equijoin into an inner join when a filter
    directly above it contains a conjunct that cannot pass a padded row. An ordinary comparison (including
    either operand of a column comparison), `IN`, `NOT IN`, `LIKE`, `NOT LIKE`, `IS NOT NULL`, or a Boolean
    column test proves rejection when it reads a column padded by that join. Each conjunct of the filter must be
    safe to skip. Each input must also be safe to skip, consisting of scans, total filters, or ordinary inner
    equijoins of such inputs. This preserves value errors when the build or probe order changes or the inner
    join can skip an input. Right-only conjuncts move to the right input, and the optimizer reconsiders which
    side to build. A selective inner equijoin on the preserved input can move below the filtered left join
    first. The binder estimates the outer unit before the WHERE filter, so the selectivity gate prices the
    dimension join independently of the filter's effect on the unit's output.
  - The conversion skips joins with residuals, NULL-equal keys, or specialized build behavior. A projection or
    computation between the filter and the join prevents this proof. Nested outer joins fall outside the
    input safety check. This pass runs before later filter pushdown and union rewrites.
- **Sub-plans (J4, decision C8).**
  - Each derived table and each CTE reference is bound as its own sub-plan with its own scope, and is one binding of
    its block. A CTE referenced twice is bound twice and scanned twice, as ADR 0013 scans a table that two pipelines
    read; the per-part determinism makes both copies identical.
  - Binding every reference anew multiplies the work along a chain of CTEs: when each CTE joins the previous one with
    itself, 30 of them bind 2^30 copies of the first. The relation limit (at most 256 per query) counts a CTE's body
    at each reference, so such a chain exits 4 before any sub-plan is bound.
  - Names follow rules 7 and 8, and a lateral reference to a sibling FROM item exits 4. An aggregate over an
    aggregate uses the existing serial operators.
  - A sub-plan without a sink (a select-project-join block) streams into its consumer's pipeline. One that ends in a
    sink (an aggregation, a top-N) is drained by its consumer: a build, or a probe pipeline over a serial input.
  - Update (2026-10-11, J4): a column alias list longer than the block's select list follows DuckDB, which differs
    between the two forms: for a derived table it is a bind error, for a CTE the extra names are dropped and the
    query answers. Rule 7's "a longer one is a bind error" is therefore about a derived table, as its sentence
    says, and the S4a note above about a CTE's list being kept at any length is the other half. Shorter and equal
    behave alike in both forms: the list renames the leading columns, each one losing its own name, and the rest
    keep theirs.
  - Update (2026-10-11, J4): rule 7's de-duplication applies to the names of a column alias list too, not only to
    the names a block infers — `(…) AS g(a, a)` gives `a` and `a_1` in both forms, as in DuckDB, and an unqualified
    `a` then resolves to the first of them rather than being ambiguous. The alias list is applied first and the
    de-duplication runs over the result.
  - Update (2026-10-11, J4): a FLOAT-stored column keeps divergence D11 through a sub-plan. The binder carries
    `stored_as_float` out of a nested block with the column, so a comparison against a literal folds at FLOAT
    precision wherever the column is read. Without it the same query would answer differently wrapped and
    unwrapped, which no gate would catch: the random generator never references a FLOAT column.
  - Update (2026-10-11, J4): a lateral reference is found through the scope chain. A sub-plan's scope is given the
    enclosing one, and a name it does not have is looked up through every enclosing scope in turn: a hit exits 4 as
    rule 9 requires, and only a name no scope has is the bind error "does not exist". The whole chain matters, not
    one level — DuckDB answers a reference two blocks down — and so does an unqualified one, which a check over
    qualifiers alone would miss.
  - Update (2026-10-11, J4): the relation limit counts a derived table or a CTE reference as `1 +` its body's
    count, which is what "counts the FROM items of every block, those of a CTE's body once per reference" above
    says. It bounds a plan's size, and the chain of 30 self-joining CTEs exits 4 before any sub-plan binds, but it
    does not bound nesting depth on its own: 255 nested blocks count 256 and still bind, so the parser's depth
    limit is what bounds them.
- **Uncorrelated subqueries (J5, decision C16).**
  - They are allowed only as a top-level conjunct of WHERE or HAVING: `x IN (query)`, `x NOT IN (query)`,
    `NOT (x IN (query))` and `x <op> (query)` in either order. A subquery conjunct of an inner join's ON counts as a
    WHERE conjunct; one in a LEFT JOIN's ON exits 4. Any other placement exits 4, and so does an uncorrelated
    `EXISTS`, which no query of the workload has. Update (2026-11-10,
    [ADR 0041](0041-subqueries-and-decorrelation.md)): ADR 0037's phase 8 answers them in conditions and as values,
    the uncorrelated EXISTS included; the Plan's update of 2026-11-10 lists what stays exit 4, a LEFT or FULL JOIN's
    ON among it.
  - Each subquery is a sub-plan with its own scope, resolved innermost first (rule 9); a name found only in an
    enclosing block exits 4 until ADR 0023's PRs. An IN subquery may have GROUP BY and HAVING: nothing is pulled out
    of it. Aggregate detection never descends into a subquery, so an aggregate inside one does not make the outer
    block an aggregate query.
  - `x IN (query)` is a semi join on `x` and the subquery's column, cast to their common type; a DOUBLE common type
    exits 4 (no DOUBLE keys yet). As a WHERE or HAVING conjunct, IN keeps a row only when it has a match, so the semi
    join is exact with NULLs too.
  - `x NOT IN (query)` and `NOT (x IN (query))` both become the null-aware anti join, keyed as IN is. An empty set
    keeps every row, one with a NULL `x` included. Otherwise a row is kept only when `x` is not NULL, has no match,
    and the set holds no NULL. A plain anti join would keep rows that SQL drops.
  - A scalar subquery must have one column: two are a bind error, as in DuckDB. In DuckDB zero rows give NULL and
    several rows are an execution error; antb1 meets neither, because it accepts only an ungrouped aggregate without
    HAVING, LIMIT or OFFSET (each of which can leave no row), which returns exactly one row, so no row count is
    checked at run time. Any other scalar subquery exits 4. It becomes a one-row join that appends its row's
    columns, and a comparison above it. Over an empty input SUM, AVG, MIN and MAX are NULL, which the comparison
    rejects, and COUNT is 0, which it compares as usual; both as in DuckDB.
    - Update (2026-11-13, ADR 0041's SQ6): a correlated scalar subquery (ADR 0023) gets the same values over no rows:
      COUNT's 0 reaches an outer row with no group through a LEFT join back, and so does any select item and a HAVING
      inside it.
    - Update (2026-11-13, ADR 0041's SQ5a): and it stands, as a value, in any expression of a condition of WHERE or
      an inner ON, not only as a direct operand of a top-level comparison; unlike an uncorrelated one, not inside a
      FULL JOIN's left input, nor in a conjunct that also reads an enclosing block (SQ8).
    - Update (2026-11-14, ADR 0041's SQ5b): and in a select item, ORDER BY, a GROUP BY key and an aggregate's
      argument that reads a column, below the block's aggregation; HAVING reads a GROUP BY key's value as the key.
      Above the aggregation otherwise (in HAVING, and in a grouped or global block's select item or ORDER BY item that
      is no key) it waits for SQ13.
    - Update (2026-10-09, E2a): a one-row join's build is keyless (`exec::JoinBuildSpec::Keyless`). It must hold
      exactly one row: any other count is `Invalid` from its `Prepare`, before any probe part runs, a planner bug
      that SQL never sees. Its values are made once, as columns that every probe window slices, of fewer rows than
      `batch_size` when its VARCHAR values are long.
    - Update (2026-11-10, ADR 0041): ADR 0037's SQ4a answers any uncorrelated scalar subquery through a single-value
      aggregate under this one-row join, which stays exact, and makes the check above an internal error, exit code 70
      (the Plan's update of 2026-11-10). Update (2026-11-10, SQ4a): built. The check is a bare `NotImplemented`, so it
      exits 70 (ADR 0041's decision 23); the exec module's other planner-bug checks still return `Invalid`. An
      uncorrelated EXISTS takes the same join: COUNT(*) over `LIMIT 1` of its block, compared with 1, or 0 for NOT
      EXISTS, above it (ADR 0041's SQ4a update).
  - A subquery's join sits above the inner joins of its block (WHERE) or above the aggregation (HAVING), in the
    order the conjuncts are written. Update (2026-10-18): a WHERE semi join whose key reads one relation of the
    block runs on that relation's own branch instead, below those joins; see the "Build sides" exception above and
    [ADR 0029](0029-dynamic-join-filters.md)'s D0.
- **Statistics come from the footers only (decision C10).** Planning reads row counts, part rows, integer min/max
  and NULL counts and, new with J2b, the distinct-count hints that a writer stored, through Arrow's Parquet
  statistics. The planner keeps nothing between queries. A bounded dimension read can refine a close build-side
  decision under [ADR 0026](0026-join-performance.md#bounded-build-side-refinement). Persistent sketches
  (HyperLogLog, Count-Min) need a separate storage decision.
  - Update (2026-10-09, J2b-1): the hints reach the planner through `plan::Table::part_distinct_count`, Parquet's
    `distinct_count` of a part's column chunk, read by leaf index. DuckDB stores one for each dictionary-encoded
    chunk and parquet-cpp none; `harness.ParquetDistinctCountOracle` compares antb1's reading with DuckDB's
    `parquet_metadata`.
- **Where it runs.** OR factoring, classification, the connectivity check and the join order run when a block is
  bound, on ids, so plain EXPLAIN shows the order and the build sides. `plan::Optimize` then prunes columns through
  both inputs of every join and ends with `plan::ResolvePositions`; ADR 0023 adds its unnesting pass in front.

### Execution

- **A DAG of pipelines** (ADR 0013, "Towards joins"). A join's build input ends in a build sink, and its probe is a
  streaming operator, like `Filter`, of the pipeline that reads its probe input. A probe pipeline over a table's parts
  runs on the pool, and the sink above it merges in part order, as today.
- **Builds come first, on the consumer thread.** The operator that runs a probe pipeline (its sink, or the probe
  itself over a serial input) prepares the pipeline's builds in its `Open`, before it creates its part scheduler or
  pulls any input, and a build whose input probes builds of its own prepares those first: post-order. One part
  scheduler runs at a time, as the two-level aggregation's two runs of parts already do, and no part task ever waits
  for a build, since a worker that blocks on pool tasks can deadlock the pool.
  - Update (2026-10-09, J1b): the operator that runs a probe pipeline prepares the pipeline's builds when it is first
    pulled, not in its `Open`, and opens its sink only then: an unpulled query (`LIMIT 0`) runs no build, as in
    DuckDB. Within a pipeline the outermost join's build comes first, and a build whose input probes builds of its
    own prepares those first (post-order). Errors follow that order: the first failing part of the first failing
    build decides (in a chain the outer build's), before any probe part starts. A probe whose build holds no row
    never opens its input, and the builds below it are not prepared. Builds are released once the probe pipeline's
    parts are done (the part sinks' parts-done callback) or at its `Close`. An inner join's residuals are evaluated by
    its probe, in order, each only on the rows the ones before it kept (NULL counts as false), not by a `Filter`
    above it. A build's profile line sits under the operator that prepares it.
  - Update (2026-10-09, E2a): the empty-build rule per kind. Only an inner or a semi join whose build holds no row
    empties its join (`exec::EmptiesJoin`): its probe never opens its input, and the builds below it are not
    prepared. Every other kind reads its probe input: an anti join over no build row keeps every selected row, and a
    null-aware anti join over an empty build input every selected row, NULL keys included. `NOT IN` over a set with a
    NULL reads its probe input too and keeps no row, as DuckDB does (it reads every probe row through a mark join):
    the builds below it are prepared, and an error of the probe side surfaces as in DuckDB.
- **Each build is created once,** by the physical planner, outside the factory that makes a fresh operator chain for
  every part. The factory captures it, and every part's probe reads the same table.
- **Build inputs:** a part pipeline, whose parts run on the pool through the part scheduler, with its window, its
  memory rules and its retry; or any other operator (a sub-plan's aggregation, a HAVING above a GROUP BY), drained on
  the consumer thread and then partitioned in parallel.
- **Partitioned in part order (E1).** For each part, the build materializes the selected key and payload columns,
  hashes the keys with `exec::KeyHashes` and splits the rows into 64 partitions by the GROUP BY rule (the hash
  modulo 64, with one Take per column). The parts go to `exec::PartitionLanes` in part order, so every partition holds
  its rows in (part, row) order, and the build depends only on its input's parts; a drained input's batches play the
  parts. The partitions' tables are then built in parallel; they are also the partitions a spilling grace hash join
  would write.
- **The join hash table (E1)** is our own, and read-only once built, so the probe threads share it without locks.
  - **Direct index** for one dense integer key, whose value range is at most about 8 times the build's rows: the key
    minus the minimum indexes an offsets array into the rows. It is one array for the whole range, which the
    partitions fill in parallel (each key lies in one partition).
  - **CSR** otherwise: per partition, the rows' 64-bit hashes and a bucket directory over the rows in insertion
    order, with no next pointers.
  - In both layouts a key's rows come in (part, row) order. A **uniqueness flag** says that no key repeats.
  - Keys are one or more typed columns of any type but DOUBLE (integers, DATE, TIMESTAMP, VARCHAR, decimal128), which
    the planner has cast to a common type on both sides; equal values of one such type have equal bytes.
  - Update (2026-10-05): a partition's CSR directory lists its distinct keys bucket by bucket, first seen first, each
    with its 64-bit hash and the range of its rows, which keep their (part, row) order; rows are referenced as
    (chunk, row) in the parts' batches, which the table keeps without copying; a build of more than 2^32 - 1 rows is
    an out-of-memory error.
- **The probe (J1b)** is a streaming operator of the probe side's part pipeline, or one over a serial input.
  - It hashes the keys of the selected rows, looks them up and emits at most `batch_size` rows per `Next`, resuming
    inside a probe batch: a 1:N join can fan out beyond one batch, and a part union holds a part's whole output.
  - **The 1:1 path:** with a unique build, an inner join keeps the probe batch and its columns, clears the selection
    bits of the rows without a match and appends the build's payload columns, taken by match; a semi join only
    clears bits. No probe column is copied.
    - Update (2026-10-09, J1b): with residuals, a window where some rows did not match is copied to its matched
      rows before the residuals are evaluated (the update under "Builds come first, on the consumer thread"), and
      a residual that drops some rows leaves a copy of the rest; only a window where every row matched and no
      residual drops a row, or a window without residuals, copies no probe column.
    - Update (2026-10-09, E2a): semi, anti and null-aware anti joins emit windows of at most `batch_size` rows of
      the probe batch, slices with new selection bits (none when the window keeps every row; a window that keeps
      none is skipped), and their output is the probe's own schema. A one-row join's windows are slices of the probe
      batch with its selection, and its build row's values sliced.
    - Update (2026-10-09, E2b): a left join without residuals over a unique build keeps the probe batch with its own
      selection (a window without a selected row is skipped, one without a match is not) and gathers the build's
      columns by match, NULL for a padded row. With residuals, or over repeated keys, it emits batches of at most
      `batch_size` slots, each a (probe row, match) pair or a padded row, the probe's columns taken and the build's
      gathered.
  - Rows keep the probe side's part and row order, and a probe row's matches come in the build's (part, row) order.
    Every sink above merges as it does today, and answers are byte-identical for any thread count.
- **NULL keys never match,** on either side: the build does not insert them, and a probe row with a NULL key has
  no match. That row then fares as any row without a match: an inner or semi join drops it, a left join pads it, an
  anti join keeps it, and the null-aware anti join keeps it only when the set is empty. GROUP BY's hash treats NULL
  as a key value; joins do not. The build keeps two flags for the null-aware anti join: its input had a NULL key,
  and its input was empty. A left join pads with NULLs of every type, DECIMAL included.
- **Residuals (E2).** An inner join's residual is a `Filter` above the probe, in the same pipeline. A semi, anti or
  left join evaluates its residual inside the join, over candidate (probe, build) pairs gathered in chunks, with the
  filter's `exec::PredicateEvaluator`. A semi or anti join ORs the results for each probe row; a left join emits
  every pair that passes and pads a probe row only when none passes. A semi or anti build keeps only distinct keys
  when its join has no residual, and every row when it has one.
  - Update (2026-10-09, J1b): an inner join's residuals are evaluated by its probe, not by a `Filter` above it: in
    order, each only on the rows the ones before it kept (the update under "Builds come first, on the consumer
    thread"). The other kinds' residuals stay E2's, as above.
  - Update (2026-10-09, E2a): semi, anti and null-aware anti builds keep every row. Builds of distinct keys are
    deferred until a profile shows a semi or anti build whose repeated keys cost memory or time; results never
    depend on it, since these joins read only whether a key has a match. Their residuals run with E2b; until then a
    semi or anti join with residuals exits 4. A null-aware anti join of other than one key, and residuals on a
    null-aware anti or a one-row join, are `Invalid`: no planned producer makes them.
  - Update (2026-10-09, E2b): the residuals of semi, anti and left joins are evaluated by their probe with
    `exec::EvaluateExpr`, not the filter's `PredicateEvaluator`, on candidate pairs (a probe row and a build row of
    its key) gathered in chunks of at most `batch_size` pairs, each with only the columns the residuals read (a left
    join then takes and gathers its output's columns): in the order written, each on the pairs the ones before it passed
    (NULL counts as false), and on every pair, without stopping at a row's first passing pair, so whether an error comes
    does not depend on the batch size (unless a `LIMIT` above stops the join before it reads every row). The order is
    antb1's rule, the same as for an inner join's residuals and for the arguments of `AND`; it is not a claim about
    DuckDB, which may reorder conjunctions by its cost model (divergence D16). A semi or anti join ORs the results of a
    probe row's pairs; a left join emits the passing pairs and pads a row none of whose candidates passed once, right
    after its last candidate, whatever chunk that falls in. A row without candidates never meets a residual: an anti
    join keeps it, a left join pads it. No join kind exits 4 in exec any more.
  - Update (2026-11-02, E2c, [ADR 0037](0037-tpcds-roadmap.md)'s PF9): one exception to "on every pair", which keeps
    what that rule promises. A semi or anti join has *alike candidates* when three things hold:
    - its residuals read no column of the build but its keys;
    - its keys compare by their bytes (`JoinTable::KeysEqual`);
    - its residuals are deterministic.

    Every key type and every function qualifies today. `KeyEqualityIsBytewise` and `IsDeterministic` in
    `src/exec/hash_join.cc` decide each by an exhaustive switch, so a new type, expression kind or function cannot
    compile until it is decided. A probe row's candidates then hold its key's bytes in every key column, and each pair
    carries the row's own probe columns, so its pairs give the residuals the same values and the same true, false,
    NULL or error. Such a row meets its first candidate alone. Building on the left (ADR 0026's C2b and C2c), a passing
    pair marks its key's whole range: the bits its pairs would have marked one by one. The answers, the errors and
    their independence of the batch size are E2b's, and the probe's `pairs` metric counts the pairs met ([ADR
    0015](0015-query-profiles.md)). A residual over another build column keeps the full walk. An early stop for those
    waits for a profile of a query that needs one.
- **One build feeds one probe pipeline,** until a later ADR. Nothing else is buffered for reuse: a table or sub-plan
  read twice is computed twice (ADR 0013).
- **Memory.** A build's Arrow buffers come from the budget's pool, and its own containers are charged through
  `exec::MemoryReservation`. A build part that runs out of memory next to others runs again alone, as any part does;
  a build that does not fit is an out-of-memory error (exit code 1). Finished builds stay pinned until their probe
  pipeline finishes, and count toward the pressure that narrows the window. The research estimates every build of
  the workload far below half of the default limit up to SF 100 on the development host.
- **Errors** follow the serial order of the plan: builds in post-order, then the probe. The first failing part of
  the first failing build decides the error, before any probe part starts; within a pipeline, the first failing part
  in part order decides, as today.
  - Update (2026-10-09, J1b): within a pipeline the outermost join's build is prepared first, and a build whose input
    probes builds of its own prepares those first (post-order), so in a chain of joins over one pipeline the outer
    build's error wins (the update under "Builds come first, on the consumer thread").
- **The hidden physical rules follow the probe input or decline (J1b):** Filter-on-Scan pushdown, part pruning by
  footers (`exec::KeptParts`), late materialization, the `COUNT(DISTINCT)` rewrite, the partition top-N and the
  Limit over a pipeline. Each looks only along the probe input, or does not apply. Late materialization declines over
  joins ([ADR 0016](0016-late-materialization.md)'s update).
- **Profiles (J1b).** `explain --analyze` shows a line for every build and every probe, with their metrics;
  [ADR 0015](0015-query-profiles.md) gets an update line that lists them.
- **Pull pipelines stay.** This answers [ADR 0003](0003-engine-architecture.md)'s pull-versus-push question for joins:
  builds are sinks prepared on the consumer thread, probes are streaming operators of pull pipelines, and there are
  no exchange operators.
- **No Acero** (see the alternatives) **and no spilling yet.** Spilling gets its own ADR when its trigger is met: a
  target of SF 300 or above, or a runner with less memory than the builds need.

## Consequences

- **What passes when,** with ADR 0021's DECIMAL work: J2b answers Q3, Q5, Q10, Q12 and Q14 (7 of 22, with Q1 and
  Q6), J3 Q19 and J4 Q7, Q8 and Q9 (11 of 22), J5 Q11, Q15, Q16 and Q18, and J6 Q13 (16 of 22). The six queries
  with correlated subqueries need ADR 0023.
- **Join builds and probes keep part order.** This preserves answers across thread counts. The planner uses footer
  metadata and, where [ADR 0026](0026-join-performance.md#bounded-build-side-refinement) applies,
  the selected keys of a small dimension.
- **Exit codes.** A join or subquery outside this design exits 4 until a query needs it: USING, NATURAL, RIGHT and
  FULL joins, DuckDB's SEMI, ANTI, ASOF and POSITIONAL joins, LATERAL, nested joins (parenthesized ones, and a JOIN
  followed by another JOIN before its ON), `schema.table` in FROM, `t.*`, `a.b.c`, a column alias list after a table,
  CTE or path, WITH RECURSIVE, MATERIALIZED, more than 256 relations in a query (a CTE's body counted at each
  reference), a disconnected join graph (a cross product), a LEFT JOIN without a key, an IN or NOT IN subquery whose
  common type with its left operand is DOUBLE, a subquery that is not a top-level conjunct (under OR, in CASE, in a
  select list, in a LEFT JOIN's ON), an uncorrelated EXISTS, a scalar subquery other than an ungrouped aggregate
  without HAVING, LIMIT or OFFSET (others can return no row, or several, which needs DuckDB's run-time error), a
  lateral reference, a LEFT JOIN ON that reads outside the join and, until ADR 0023, an outer reference. DuckDB's
  bind errors stay bind errors (exit code 1): an ambiguous name, `*` over two bindings of the same name that share a
  column name, a table name that its alias hides, a name in an ON that only a later FROM item has, a column alias
  list longer than the select list, a scalar subquery with two columns.
  Update (2026-10-31): `t.*` as a select item is answered and stays exit 4 inside an expression; a `t.*` that names
  no FROM item of its own block, or two, is a bind error (exit code 1), as in DuckDB; one that names a STRUCT column
  instead exits 4, since DuckDB expands its fields.
- **Correct plans that are not the fastest,** each deferred until its trigger:
  - DOUBLE join keys, until a user or generated query joins on DOUBLE columns;
  - cost-based join order (dynamic programming, selectivity estimates, equivalence edges, key ranges carried across
    joins), until a query of the SF 1 nightly run is far slower than DuckDB, or builds a very large table, because of
    its join order — **fired 2026-10-14, [ADR 0026](0026-join-performance.md)**;
  - building on the preserved side (right outer, right semi and right anti joins) and one build probed by several
    pipelines, until profiles of Q13 or Q20-Q22 at SF 10 or above, or the general unnesting domain, need them —
    **fired 2026-10-14 by profiles of those very queries, [ADR 0026](0026-join-performance.md)**;
  - runtime join filters and part pruning by build keys, until performance work resumes, after DECIMAL reaches the
    filtered scan;
  - batch-range parts (ADR 0013) and co-clustered range joins with in-order aggregation, until benchmarks sit idle
    at 64 or more threads, or SF 100 is targeted;
  - pressure measured without the pinned builds, until a memory-limit test or a run at SF 10 or above shows probes
    running one part at a time — **a run at SF 100 showed a build, not a probe, serialized this way;
    [ADR 0026](0026-join-performance.md)'s C4**;
  - materialized CTEs, until a profile shows that the recomputation dominates -- **fired 2026-10-18 at SF 100;
    [ADR 0030](0030-shared-sub-plans.md)**;
  - filters implied by ORs and late materialization across joins, until profiles ask for them;
  - LEFT-to-INNER conversion under a provably NULL-rejecting filter — **the direct filter case was added
    2026-12-06**, as described under J6;
  - spilling, until a target of SF 300 or above, or a runner with less memory than the builds need; until then a
    query whose builds do not fit fails with exit code 1.
- **Tests:**
  - Our own star-schema fixtures (roadmap PR H6) have NULL keys, dangling keys, duplicate dimension keys, an empty
    dimension and several row groups, and come with a corpus of join and NULL semantics whose expectations DuckDB
    writes.
  - The `.slt` cases run at 1 and 4 threads. Plan-shape EXPLAIN goldens over those fixtures check that there is no
    cross product, the build sides, and that no many-to-many edge is taken while a key edge is available.
  - Exec tests use in-memory tables of several parts, since exec cannot use io; the Parquet-based join tests are
    integration and `.slt` tests.
  - The random generator learns joins (T1), then derived tables, CTEs, LEFT JOINs and uncorrelated subqueries (T2),
    before the PR that declares each feature supported, so the differential tests compare them from that PR on.
    Update (2026-10-31): stars among the select items went the other way round. The binder answered them first
    (rule 5), and the next PR taught the generator, from a ninth random stream, and declared them.
  - Nothing derived from TPC-H is committed: no query text, data, answers or EXPLAIN output of the 22 queries.
- **Module edges stay as they are:** joins live in plan and exec, statistics reach the planner through `plan::Table`,
  and no library is added.
- **Docs move with the code:** each PR updates the docs/sql-subset.md sections it changes, J2b rewrites the binding
  step of docs/architecture.md, and J1b adds the build and probe metrics to ADR 0015.

## Plan

**The order of the tracks** (amending the order approved on 2026-09-29: DECIMAL and INTERVAL, hash joins,
decorrelation): first CAST of string literals to DATE, BETWEEN and DECIMAL; then hash joins, derived tables and
CTEs; then uncorrelated subqueries as joins, and correlated ones by unnesting; spilling only on its trigger. The type
lane and the relational lane run side by side after their shared refactors, and INTERVAL waits for a query that
needs it (none of the 22 does).

The PRs of this ADR, one each, by their roadmap ids; the roadmap's dependencies decide the order. Each PR updates the
docs/sql-subset.md sections it changes.

- **P1, refactor(plan): stable column ids.** Ids on `BoundColumn` and `ColumnExpr`, the output ids of every node,
  and `plan::ResolvePositions` at the end of `plan::Optimize`, with a debug check against the binder's positions.
- **P2, refactor(plan): optimizer rules on column ids.** Dependent GROUP BY keys, the Limit pushdown and the
  projection pruning on ids; the index bands and the remapping code are deleted.
- **J1a, feat(plan): join nodes with two inputs.** `JoinNode` with every kind, traversal of several inputs, pruning
  through both inputs and EXPLAIN; the physical planner rejects a join with exit code 4.
- **S3, feat(sql,plan): from lists, joins, aliases and qualified names in the grammar.** The flat FROM list, aliases,
  qualified names, the words that cannot be implicit aliases and the canonical forms; the binder exits 4 for more
  than one FROM item, joins, aliases and qualified names until J2b.
- **S4, feat(sql,plan): derived tables, with and subqueries in the grammar.** Nested blocks, fresh aggregate
  contexts and the depth limit; the binder exits 4 for every new form until J4 and J5. Update (2026-10-09): split
  into S4a (derived tables and WITH lists) and S4b (subqueries in expressions).
  - Update (2026-10-12, S4b): shipped. One `sql::SubqueryExpr` with a `Kind` carries all three forms, and the binder
    refuses each at its own operator in `FirstUnsupported`, which is the walk that runs before any name resolves --
    so a statement with both a subquery and an unknown name still reports the subquery, as it did when the parser
    refused the form. T2b and J5 follow. Two consequences worth recording: a malformed nested query is now a parse
    error (exit code 1) rather than exit code 4, since the parser reaches inside it, which is what DuckDB reports
    too; and `kInSubquery`/`kScalarSubquery` stay in `kGeneratorPending`, so J5 still waits on T2b.
- **E1, feat(exec): a hash table for join builds.** The 64 partitions in part order, both layouts, the uniqueness
  flag, typed keys of several columns, the NULL flags and the reservations.
- **J1b, feat(exec): inner hash join.** Build sinks prepared in post-order on the consumer thread, the streaming probe
  with the 1:1 path, the hidden rules along the probe input, and the profile lines.
- **J2a, refactor(plan): name scopes in the binder.** Scopes of bindings, with single-table behavior unchanged.
- **T1, test(diff): generate joins along foreign keys.** Joins of two and three tables in the random generator, as
  comma joins and as JOIN ... ON, with aliases and qualified names. Update (2026-10-07): also `CROSS JOIN`; every join
  stays within a true row bound from the refs' key statistics (non-NULL rows, distinct keys and the largest
  multiplicity), and two metamorphic relations of join order and connectors are pending until J2b.
- **J2b, feat(plan): inner joins of the tables in from.** Rules 1-6, the scope of an ON (rule 10), the relation
  limit, the WHERE classification, the connectivity check, and the join order and build sides from footer statistics
  with distinct-count hints. Its `.slt` cases cover the bind errors of these rules, among them `*` over two bindings
  of the same name that share a column name and an ON that reads a later FROM item. Q3, Q5, Q10, Q12 and Q14 pass.
  - Update (2026-10-09): J2b ships as two PRs. J2b-1, `feat(plan,exec,io): key casts, join order and name rules for
    joins`, adds the building blocks and changes no SQL answer: `plan::CastExpr` and its evaluation, the scope's
    rules 1-5 and 10 (`src/plan/scope.h`), the join order (`src/plan/join_order.h`) and the distinct-count hints.
    J2b-2, `feat(plan): inner joins of the tables in from`, binds the joins with them, and the five queries pass.
- **E2, feat(exec): semi, anti, null-aware anti, left outer and one-row joins.** Residuals over candidate pairs,
  builds of distinct keys, NULL padding of every type and the one-row join. Update (2026-10-09): split in two, E2a
  (semi, anti, null-aware anti and one-row joins without residuals) and E2b (residuals over candidate pairs and
  left outer joins); builds of distinct keys are deferred (the update under "Residuals (E2)").
- **T2, test(diff): generate derived tables, ctes, left joins and uncorrelated subqueries.** With their metamorphic
  relations, pending until the engine supports them.
  - Update (2026-10-11, T2): T2 ships the metamorphic relations of all four forms and generates two of them,
    derived tables and `WITH` lists, so J4 can declare them. The other two leave `kGeneratorPending` later. The
    uncorrelated subqueries wait for S4b, which is unmerged: `sql::Parse` rejects them, so generating them would
    fail the round-trip test, and they ship as **T2b**, which J5 depends on. `LEFT JOIN` waits on the row bound:
    `JoinRowBound` counts matches, a LEFT JOIN also emits a padded row per unmatched left row, and the FROM order
    is shuffled after the walk, so the bound of an item's left input is no longer a prefix of it. Generating it
    needs that bound extended and the `row_bound` assertions widened, which is its own PR before J6. Both follow
    as their own ids below.
- **T2b, test(diff): generate uncorrelated subqueries.** After S4b, which the parser needs first: `IN (query)`,
  `NOT IN (query)` and a scalar subquery as a top-level conjunct of WHERE or HAVING, taking `kInSubquery` and
  `kScalarSubquery` out of `kGeneratorPending`. J5 depends on it.
  - Update (2026-10-12, T2b): shipped, and `kGeneratorPending` is empty for the first time. The forms go in
    `WHERE` only; the `HAVING` site is not generated, because there the left side must be a grouped key or an
    aggregate and the shape adds a second type rule for no relation the generator could reach that
    `relations.cc` does not already run as a fixed query. The probe is a column of one end of a single-column
    ref and the block reads the other end, so the ref's existing guard — one `ValueKind`, never DOUBLE, never
    DATE through the clickbench option, DECIMAL within 38 common digits — is the only type rule the form needs,
    and the ref makes the two columns' values overlap, so the answer is neither empty nor everything.
  - Update (2026-10-12, T2b): two constraints worth recording, because both are invisible in the grammar. A
    `NOT IN` set holding a NULL keeps no row at all, which both engines agree on but makes the answer empty
    whatever the data, so the generator prefers a NULL-free set. And an aggregate inside a block records its
    feature on the whole query, which the row-shape rule `query_gen_test` derives from the feature set cannot
    attribute to a block: for a select list that settles no shape of its own — constants or arithmetic alone —
    an inner aggregate would read as the query's own, so the scalar form waits for a select list that settles
    it. Six of the nine pending subquery relations are reachable from what T2b generates; the other three need
    an inner `WHERE`, which would mean threading a random stream through the literal helpers, and they are fixed
    queries in `relations.cc` that J5 runs regardless.
- **T2c, test(diff): bound a left join's padded rows and generate it.** `JoinRowBound` counts matches only, so a
  LEFT JOIN's bound needs the left input's rows added and `query_gen_test`'s `row_bound` assertions widened; then
  the generator promotes an inner join whose ON reads only its own two inputs. Takes `kLeftJoin` out of
  `kGeneratorPending`. J6 depends on it.
  - Update (2026-10-12, T2c): shipped as `LeftJoinRowBound(matched, left_rows, right_multiplicity)` =
    `min(left_rows + matched, left_rows * max(1, right_multiplicity))`. A LEFT JOIN emits `max(1, its matches)`
    rows per left row, and both bounds follow from that sum; the factor is at least 1 because a right input with
    no matching key pads every left row, which the inner bound alone puts at zero. `matched` has to bound the
    inner join of every FROM item and `left_rows` the inner join of all of them but the right input, so the
    sketch above — "the left input's rows added" to a per-key bound — is not enough: on the star fixtures
    `drivers JOIN trips ON tr_driver = dv_id LEFT JOIN shifts ON dv_id = sh_driver` yields 14159 rows against a
    per-key bound of 3071, and a bound that is too small makes the generator write a query DuckDB answers and
    antb1 fails. The generator therefore promotes only the item its walk added last, which is what makes the rest
    of the FROM list a connected walk prefix whose bound it already has.
  - Update (2026-10-12, T2c): the promotion is group-scoped — every key that touches the promoted item must reach
    back no further than its own join group — so a LEFT JOIN's left input may be several items joined by a comma
    or a `CROSS JOIN`. J6's WHERE classification therefore has to implement the descent of the "One relation"
    rule above: `FROM drivers CROSS JOIN trips LEFT JOIN zones ON tr_pickup = zn_id WHERE tr_driver = dv_id`
    answers 2577 rows in DuckDB, and a conjunct that only collapses to the unit instead of moving on into its
    left input leaves that input disconnected and exits 4.
- **J3, feat(plan): factor conjuncts shared by every branch of an or.** Q19 passes.
- **J4, feat(plan): derived tables and common table expressions.** Sub-plans with rules 7 and 8 and rule 1's names
  for CTEs and derived tables, and a CTE's body counted against the relation limit at each reference. Q7, Q8 and Q9
  pass.
- **J5, feat(plan): uncorrelated subqueries as joins.** IN, both spellings of NOT IN and scalar subqueries, with
  rules 9 and 12-13, and CTEs visible inside subqueries (rule 8); outer references exit 4. Q11, Q15, Q16 and Q18
  pass.
  - Update (2026-10-13, J5): split in two at the IN/scalar seam, since no generated query and no `.slt` record
    uses both forms, the nine metamorphic relations split six to three, and the four TPC-H queries split two to
    two. **J5a** ships `kInSubquery` (Q16 and Q18, ratchet 14 of 22) and **J5b** `kScalarSubquery` (Q11 and Q15,
    16 of 22). J5b also owns the metamorphic canary: once both features are declared no relation is pending, and
    `metamorphic.RelationList.PendingRelationsHoldInDuckDb` asserts there is one to check, so a permanently
    pending relation tagged `kWindowFunctions` keeps it honest.
  - Update (2026-10-13, J5a): three rules the ADR left open, decided. A subquery counts **1 plus its body** for
    the relation limit, as a derived table and a CTE reference do, and the overflow is reported at the
    subquery's operator, since a subquery in WHERE has no FROM item of the outer block to point at. A column
    count other than one is a **bind error** for the IN form as well as for the scalar one, as DuckDB reports
    for both. And `x [NOT] IN ((query))` stays exit 4 with a message of its own at the inner `(`: a `(` opens a
    nested query only before a reserved query word, so antb1 reads an IN list holding one scalar subquery where
    DuckDB reads an IN subquery (divergence D22 of docs/sql-subset.md, which this resolves).
  - Update (2026-10-13, J5a): the static check is the single place that decides. `CheckConjuncts` recognises the
    three named spellings over the binder's own conjuncts (`plan::Conjuncts`, which flattens AND alone) and the
    binder intercepts exactly what it accepted, so the two cannot disagree -- which is what keeps
    `FirstUnsupportedOf` the one place a subquery is refused and every other placement at exit 4 for free, an OR
    branch and a LEFT JOIN's ON included. `NOT (x NOT IN (query))` and `NOT NOT (x IN (query))` both mean IN
    where one NOT means NOT IN, so they are no match and keep their exit 4 rather than risk the other form's
    rows. A correlated subquery needs no new check: the sub-block binds against the enclosing block's scope, so
    rule 9's `Scope::CorrelationError` reports it as Unsupported rather than as a missing column. That matters
    because the TPC-H ratchet fails a bind error outright, listed query or not (`rejections_clean = false`): the
    four correlated queries each happen to be refused for another reason first today, so two `binder_test`
    `ErrorCase`s are what pin it.
  - Update (2026-10-13, J5b): the scalar form needs no comparison logic of its own. The one-row join appends its
    row's column and `BindConditionWith` binds the conjunct with that column standing for the subquery, so every
    rule a comparison of two operands follows applies unchanged -- the DECIMAL and DATE pairs, the folding of a
    literal side, `MoveConstants`, and the `FLOAT` refusal of divergence D11, which `BindingColumn` carries across
    the block boundary. That is also why the other side may be a literal (`0 = (query)`) or a constant integer
    expression for free. "An ungrouped aggregate" is `IsAggregateQuery(query) && group_by.empty()` --
    `Shape::kGlobal` -- and not "a bare aggregate call": `scalar.slt`'s HAVING record and Q11 both compare against
    an *expression over* an aggregate, and reading it narrowly would stop the ratchet at 15.
  - Update (2026-10-13, J5b): a one-row join leaves a column above what it stands on, where a semi or anti join
    does not. In `Shape::kGlobal` that means the Project which restores the select list is needed whenever a HAVING
    subquery conjunct has a join at all, not only when its probe needed a cast -- the same abort J5a fixed for the
    cast, reached by a second route. `SubqueryJoin::AddsColumns` is the one place that decides.
- **J6, feat(plan): left outer joins.** The ON placement and the fixed-unit rules. Q13 passes.
  - Update (2026-10-12, J6): shipped. The binder's join state is now per inner block
    (`Binder::JoinBlock`), a unit is one relation of its enclosing block with a `Relation` of its
    own for the conjuncts that filter it, and `OrderRelations` and `JoinTree` recurse over the
    blocks, a unit's inputs first. The "One relation" rule's descent is what the shape of a
    group-scoped LEFT JOIN needs: a conjunct that reads only the unit's left input is re-classified
    inside that input and may become its key, without which
    `FROM a CROSS JOIN b LEFT JOIN c ON ... WHERE <a = b>` exits 4 where DuckDB answers. A LEFT
    JOIN's ON is routed to the unit instead of through `BindElement`, so it is never OR-factored and
    never reaches rule 11 for a conjunct on the preserved side. Shipping J6 before J5 makes the
    ratchet 12 of 22, not the 16 the Consequences below assume; J5a then makes it 14 and J5b 16.

- Update (2026-11-07, ADR 0037's OJ2): **a FULL join kind and its operator.** `JoinKind::kFull` gives every match,
  each left row without one padded with NULLs and each right row without one padded with NULLs. Its row in ADR 0037's
  OJ1 table (`plan::JoinKindTraits`) pads both inputs. No SQL binds to it before OJ3 (`FULL OUTER JOIN`, which keeps
  exiting 4 until then). The design:
  - **It builds on its right input only.** A plan that builds it on its left fails `ResolvePositions`. The build keeps
    its NULL-key rows, which it emits padded.
  - **The probe** runs as a left join's does: the 1:1 window path on a unique build without residuals, the padded
    slots otherwise. It marks, in the build's `JoinMarks`, the build row of every pair it emits (every candidate
    without residuals, the pairs that pass them otherwise). The marks are an idempotent OR, so a part that runs again
    after running out of memory sets the same ones.
  - **Over a part pipeline,** the join ends that pipeline as ADR 0026's C2b sink (`PartRightJoinOperator`). Its parts
    hand on their pairs and padded rows, which the sink hands on in part order. Once every part is in, the marks are
    final and the sink emits the build rows no mark selects, then the NULL-key rows, in `JoinTable::rows()` order,
    with NULL probe columns. The rows and their order are the same on any number of threads.
  - **Over a serial probe,** which has no pipeline to end, the probe operator prepares its own marks and emits the
    same rows itself once its input ends. Flipping the build side, which C2b's semi and anti joins fall back to, would
    not change what a FULL join must emit.
  - **Its output fields are all nullable,** since either side's unmatched rows are padded.
  - **Its row estimate** is at most every match and every row of both inputs, saturated
    (`plan::PaddedJoinRows`).
  - **No dynamic filter** (ADR 0029) narrows either input, no aggregate is placed below it (ADR 0032), and no
    condition moves below it: both inputs' unmatched rows come out.

- Update (2026-11-07, ADR 0037's OJ3): **FULL [OUTER] JOIN in SQL.** The parser takes `FULL [OUTER] JOIN ... ON` as
  it takes a LEFT JOIN, and the binder makes it the same unit (J6's rules above) with the FULL kind. Where the J6
  rules name the preserved or the null-supplying side, the kind's row in ADR 0037's OJ1 table now decides, and a
  FULL JOIN pads both:
  - **Its ON.** Its keys are found as a LEFT JOIN's are. Every other conjunct is a residual, even one over a single
    input, since a row of either input that fails it is padded and not dropped. Rule 10's visibility and the exit
    code 4 of a FULL JOIN without a key are the LEFT JOIN's.
  - **WHERE.** A conjunct over either input stays above the unit, where it sees the padded rows.
  - **An inner join's ON before the unit** in FROM order belongs to a join inside the unit's left input, and binds
    there although the unit pads that input. A WHERE conjunct over that input does not move there, so a WHERE
    equality is no key of it: `FROM a CROSS JOIN b FULL JOIN c ON ... WHERE <a = b>` is a cross product, exit code 4,
    where DuckDB answers (a LEFT JOIN takes the equality as its left input's key). A conjunct of such an inner ON
    that would bind above every join of the block, as a subquery conjunct (T2b's semi join), a reader of an
    enclosing block's column (ADR 0023's block-top filter) and one that reads a comma sibling before the join group
    do, exits 4: above the unit it would drop the rows the unit pads on the left. Under a LEFT JOIN, whose left input
    is never padded, each is answered as before.
  - `RIGHT [OUTER] JOIN` stays exit code 4.

- Update (2026-11-08, ADR 0037's OJ5a): **NULL-equal keys in the executor.** A key may compare IS NOT DISTINCT FROM
  (`plan::JoinKey::null_equal`): a NULL in it matches a NULL on the other side and no value. "NULL keys never match"
  above now holds for the keys that compare `=`. Every kind with keys takes such a key but the null-aware anti join,
  whose NOT IN rules are those of `=`; `ResolvePositions`, the physical planner and the operator refuse it there. EXPLAIN
  shows the key as `a IS NOT DISTINCT FROM b`, and a NULL-equal join is never one shared sub-plan with an `=` join
  (ADR 0030). No SQL makes such a key before OJ5b. The design:
  - **The build** inserts a row whose NULLs are in NULL-equal keys only, hashed as KeyHashes hashes a NULL (GROUP BY's
    rule). A row with a NULL in an `=` key is left out, counted and retained as before.
  - **A table whose NULL-equal keys hold no NULL is the table of `=` keys**: the same layout, a probe that masks out a
    NULL in any key, and the byte comparison. Only a table that holds such a NULL changes: it is hashed whatever its
    span, a probe masks only its `=` keys, and its key comparison reads validity first, since Arrow gives the bytes
    under a NULL no value. A join of `=` keys runs the code it ran before.
  - **Dynamic filters (ADR 0029).** The row filter (D1) and the aggregate filter (D5) take the NULL hash with the build's
    other hashes, so a probe row with a NULL key passes them where the build holds a NULL. A build holding a NULL in a
    NULL-equal key publishes no key values (D2): a part of NULLs, or of values outside the build's, may hold a match.
  - **Kept as they are:** a semi or anti join's alike candidates (a NULL key's range holds NULLs only), the marks of a
    build that emits its unmatched rows, and aggregate placement below a join (pre-grouping makes NULL one group, which
    the key then matches).

- Update (2026-11-08, ADR 0037's OJ5b): **NULL-equal keys from SQL.** `a IS NOT DISTINCT FROM b` between two relations
  is a key wherever an `=` of the same two sides would be one (an inner block's WHERE or ON, a LEFT or FULL JOIN's ON),
  NULL-equal. One pair compared both ways is the `=` key, which implies the other. A NULL-equal edge estimates as an
  `=` edge does, its NULL pairs uncounted. `IS DISTINCT FROM`, and `IS NOT DISTINCT FROM` of a pair no key type holds
  (DOUBLE, BOOLEAN), are residuals: alone, a nested loop (ADR 0040). ADR 0023's OJ5b update gives the correlated keys.

- Update (2026-11-10, [ADR 0041](0041-subqueries-and-decorrelation.md)): **uncorrelated subqueries of any shape, in
  every clause.** ADR 0041 designs them ahead of the code, as ADR 0037's phase 8 items SQ4a, SQ1, SQ2 and SQ7. J5's
  rules change as follows:
  - **The single-value aggregate under the one-row join (SQ4a).** The rule that a scalar subquery be an ungrouped
    aggregate without HAVING, LIMIT or OFFSET goes. Any uncorrelated scalar subquery's plan is wrapped in a new
    aggregate: NULL over no row, that row's value over one, and over two or more an `ExecutionError` (exit code 1)
    whose message begins with DuckDB's first sentence, "More than one row returned by a subquery used as an
    expression". A NULL counts as a row.
    - The one-row join above it stays exact, since one-row FROM items share it (the update of 2026-10-31 under
      "Connected join graphs only"), and for them no row is an empty product, not a NULL.
    - `ExactlyOneRow` skips the wrapper over a plan of exactly one row, so every scalar subquery answered today keeps
      its plan and its EXPLAIN goldens.
    - The aggregate is on the build side, and builds come first (the J1b update), so the error fires over an empty
      outer side, as in DuckDB. No `LIMIT 2` goes below it: DuckDB reads every row.
    - The column count is checked first, so a scalar subquery of two columns is DuckDB's bind error (exit code 1)
      whatever its shape, where today one that is not an aggregate exits 4.
  - **The one-row join's own check exits 70 (SQ4a).** The E2a update's `Invalid` from `Prepare`, for a build of
    other than one row, exits 1 today, like a query's error (`src/cli/cli.cc`). Once a subquery has a row error of
    its own, a planner bug must not pass for one, so the check becomes an internal error, exit code 70
    ([ADR 0005](0005-error-boundary.md)).
  - **The uncorrelated EXISTS is a one-row value (SQ4a).** `EXISTS (q)` is COUNT(*) over `LIMIT 1` of q under the
    one-row join, compared with 1, and NOT EXISTS compares it with 0. That is DuckDB's plan, and never a mark, which
    would keep every probe row for a value that is the same for every row. SQ4a answers it as a top-level conjunct of
    WHERE, an inner ON and HAVING; SQ1 under OR, NOT or CASE in a condition, and SQ2 in a CASE of the select list.
  - **Values in every clause (SQ1, SQ2).** SQ1 answers uncorrelated subqueries in conditions: WHERE, an inner ON
    (also inside a FULL JOIN's left input, which the OJ3 update above refuses) and HAVING, under AND, OR, NOT and CASE
    and inside expressions. SQ2 answers them as values: select items (CASE included), ORDER BY, GROUP BY keys,
    aggregate arguments and the list of a SELECT DISTINCT. Where DuckDB raises a bind error in a newly opened place,
    so does antb1 (exit code 1).
    - **Slots.** Each block gets two places for these joins: per row, between the block's joins and its input
      Compute, and after the aggregation, directly above it, which generalize J5's places for WHERE and HAVING
      subqueries. Within a slot the joins stack in written order, as today.
    - **Eager values.** A slot's join computes its value for every row before an AND, OR or CASE above it decides,
      as in DuckDB. D16's lazy AND and OR apply to the expression over the appended column, which SQ1 records in
      D16.
    - **Bound once.** The binder binds some expressions more than once (a select item bound speculatively, an alias
      bound again, BETWEEN's operand and bounds, a folded comparison's copy), and each binding would plant a join. A
      memo keyed by block scope, binding mode and structure binds each subquery once per scope and mode, and merges
      subqueries written alike. OR factoring's bind-then-drop (the J3 update) binds as a dry run that registers no
      join.
    - **Names.** Rule 13 stays under divergence D8, which SQ2 extends to unaliased subquery items. A deparser in
      DuckDB's style is a coverage item after phase 10.
    - **Still exit 4:** a subquery in the ON of a LEFT or FULL JOIN, a coverage item after phase 10, and a subquery
      in a ROLLUP, CUBE or GROUPING SETS element, refused as a constant there is (ADR 0037's RU3 and RU5 updates).
      LIMIT or OFFSET given by a subquery and a subquery as the whole of an aggregate's argument wait for general
      features that no item plans yet (ADR 0041's open decisions).
    - Update (2026-11-10, SQ1a): built for WHERE and the inner ONs (ADR 0041's SQ1a update), and with a third slot:
      the left input of a unit that pads it, below the unit, which answers the subquery conditions in an inner ON
      inside a FULL JOIN's left input that the OJ3 update refuses. DuckDB refuses a subquery in a FULL JOIN's own
      ON, and one in a LEFT JOIN's ON whose conjunct reads the left input or no column, so those stay exit 4 for
      good; a LEFT JOIN's ON conjunct that reads the right input alone (a value, an IN or an EXISTS) stays the
      coverage item.
    - Update (2026-11-11, SQ2a): built for the select items and ORDER BY of a block that neither groups nor
      aggregates (ADR 0041's SQ2a update), in the per-row slot, below the computed items, the sort and the
      projection. An EXISTS block's list is dropped, so a value there that no clause reads binds as a dry run. One
      newly opened place answers where DuckDB raises a bind error, by the maintainer's choice: an ORDER BY expression
      over the alias of an item that holds a value (divergence D37). SQ2b answers the blocks that aggregate.
    - Update (2026-11-11, SQ2b): built for blocks that aggregate (ADR 0041's SQ2b update): `GROUP BY` keys and aggregate
      arguments per row, select items and `ORDER BY` over keys and aggregates after the aggregation, a key matched
      through the value it bound; a subquery written inside a grouping-set element stays exit 4, as a constant there
      does, and so does one as an aggregate's whole argument.
  - **IN and NOT IN under OR, NOT or CASE (SQ7).** A top-level conjunct keeps its semi or null-aware anti join.
    Elsewhere in a condition, IN becomes a null-aware mark join, a new kind that keeps each left row once and appends
    a BOOLEAN: TRUE on a match; else FALSE for an empty set, even for a NULL probe; else NULL where the probe is NULL
    or the set holds a NULL; else FALSE. NOT IN is a NOT over the mark. The build's two flags, a NULL key and an empty
    input, decide it, as they decide the null-aware anti join. `= ANY`, `= SOME` and `<> ALL` become the parser's
    aliases of IN and NOT IN. OR factoring runs before a subquery under OR is classified, so that one every branch
    shares is hoisted rather than made a mark. SQ7 also answers NOT over NOT IN and NOT NOT over IN, which the J5a
    update leaves at exit 4, and makes an IN of VARCHAR against INTEGER or DATE DuckDB's bind error (exit code 1),
    where it exits 4 today.
    - Update (2026-11-12, SQ7a): SQ7 is two PRs at the maintainer's request (ADR 0041's SQ7a update). SQ7a builds the
      mark: IN and NOT IN under OR, NOT and CASE in WHERE, an inner ON and HAVING, and in a `CASE WHEN` of the
      select items, `ORDER BY`, `GROUP BY` keys and aggregate arguments, with the probe and set J5a takes; `NOT (x
      NOT IN (q))` and `NOT NOT (x IN (q))` answer as NOT over a mark until SQ7b folds them into J5's conjunct forms.
      SQ7b adds the quantified aliases, constant and value probes, IN over a set operation and the type bind error.
    - Update (2026-11-13, SQ7b): built (ADR 0041's SQ7b update). J5's conjunct forms now take any number of NOTs,
      whose parity folds with the IN's, a probe of any operand (a constant, a subquery's value) and a set operation as
      the set; `= ANY`, `= SOME`, `<> ALL` and `!= ALL` parse as IN and NOT IN.
  - **An aggregate whose arguments are only the enclosing block's columns** is the enclosing block's aggregate,
    anywhere in a subquery. Where the subquery stands in the enclosing WHERE, ON or GROUP BY, DuckDB raises a bind
    error; where it stands in the enclosing HAVING or select list, DuckDB answers it. In the subquery's WHERE it is a
    parse error today (exit code 1), and in its select list or HAVING it exits 4. SQ1 moves the parse check to the
    binder, which knows whose columns an aggregate reads and which clause holds the subquery: the form in the
    subquery's WHERE then exits 4 in the enclosing HAVING or select list, until phase 10's SQ13 answers it, and stays
    exit code 1 elsewhere, as an aggregate of inner columns in WHERE does. In the enclosing WHERE, ON or GROUP BY,
    phase 10 makes the other two forms DuckDB's bind error: SQ10 the select list's, SQ13 the HAVING's.
  - **Errors next to a join that turns out empty.** The J1b order stands, and no join is reordered for errors. antb1
    reports the errors of the builds it prepares, outermost first, and stops at a build that empties its join. DuckDB
    prepares every build, whatever turns out empty: an empty file, a filter outside a column's range and join keys
    outside the other side's range delete nothing. Its optimizer deletes a failing subquery only where its filter
    combiner proves a condition never true in the block the subquery is written in (a contradiction pair such as
    `a = 1 AND a = 2`, an empty BETWEEN, a constant false; also inside an IN subquery there), where an IN subquery
    there has `LIMIT 0`, or where nothing reads the derived-table or CTE column that holds it. So a subquery's error
    (an overflow today, and SQ4a's row error) can fire in one engine and not the other, in both directions. ADR 0041
    registers the family once, as divergence D35 of docs/sql-subset.md.

## Alternatives considered

- **Arrow's Acero hash join:** a complete join, but not installed, so linking it needs a new package, a new module
  edge and an ADR. It hands output batches to a callback in schedule order, which breaks byte-identical answers
  across thread counts. It takes residuals as Arrow expressions, which would duplicate our evaluators of DuckDB's
  semantics; it has no null-aware anti join; and it does not take part in the memory budget's retry. Rejected.
- **Arrow's `Grouper` as the table that probes read:** concurrent probes race on its scratch state. Probing it safely
  needs a radix exchange of the probe rows into one lane per partition, a pipeline breaker at every join, and it
  keeps only distinct keys and cannot be pre-sized. Rejected; GROUP BY keeps the grouper
  ([ADR 0019](0019-own-aggregation-hash-table.md) stays parked).
- **Dynamic-programming join order now** (DPccp with a cost on intermediate results, and a greedy fallback above
  about 12 relations): cheap at this size, since an 8-relation clique has 255 connected subsets. But it pays only
  with selectivity estimates and equivalence edges, and the greedy connected order is correct and deterministic up
  to SF 1. Deferred to its trigger.
- **Materialized CTEs and shared sub-plans:** a CTE computed once into a shared sink. One query of the workload has a
  CTE, a second scan costs one more scan and aggregation, and every optimizer pass would have to become aware of
  shared nodes (today a rebuild un-shares a DAG and prunes each path its own way). Deferred to its trigger
  (decision C8).
  Update (2026-10-18): **the trigger fired, and this bullet's premise was too narrow** --
  [ADR 0030](0030-shared-sub-plans.md) takes it up. A profile at SF 100 puts the recomputation at 49% of one query
  and 37% of another, and **three** queries duplicate substantial work where this expected one: only Q15 is written
  with a CTE, while Q11 repeats its `FROM` list in a `HAVING` subquery and Q2 in an unnested correlated one. So the
  duplication is of sub-plans whatever syntax made them, and materialising CTEs alone would miss two of the three.
  The objection about shared nodes stands and is what makes ADR 0030 share *after* the passes rather than teach
  them about DAGs.
  Update (2026-10-19): **and after the passes no DAG was needed either, which is worth knowing because this
  bullet deferred the work on that objection.** ADR 0030 is accepted and shipped, and the mechanism is that each
  reference becomes its **own** `ScanNode` over **one shared** `plan::Table` object, carrying its own column ids.
  `ScanNode::table` was already a `shared_ptr<Table>`, so the plan stays a tree, no pass meets a shared node, and
  the column indices above a consumer are not rewritten. The objection was answerable by not building a DAG at
  all -- so a deferral resting on "every optimizer pass would have to become aware of shared nodes" was resting on
  a cost the design never had to pay.
- **Build-side output now** (right outer, right semi and right anti joins, which build on the preserved side): they
  need matched flags and a source that runs after the probe pipeline. DuckDB builds on the preserved side when it is
  the smaller one, but building on the side that is not preserved is correct, so this is performance only. Deferred
  to its trigger.
- **Persistent sketches now** (HyperLogLog, Count-Min; the plan of 2026-09-29): they need a storage decision, and
  tests may write only under their temporary directory. The footers decide every build side the workload needs.
  Deferred to cost-based ordering (decision C10).
- **Kim-style rewrites of subqueries in the binder:** special cases for each subquery shape would be thrown away once
  a general unnesting approach lands. The binder plans uncorrelated subqueries directly as joins and leaves
  correlated ones to ADR 0023's dependent joins and its unnesting pass. Rejected.
- **Joins over positions, without column ids** (decision C6): the first join would arrive about one PR earlier, but
  the multi-table binder and the pruning would be rewritten for ids anyway, before ordering or unnesting. Rejected.
- **A recursive join tree in the AST:** every walk of the AST would recurse along the joins, so a long chain could
  overflow the stack before the binder's relation limit applies. The flat list covers every FROM clause without
  nested joins (parenthesized, or a JOIN whose ON comes after a later JOIN). Rejected.

This workload is derived from the TPC-H Benchmark and is not comparable to published TPC-H Benchmark results, as
this implementation does not comply with all requirements of the TPC-H Benchmark.

- Update (2026-10-14, A1): **all 22 pass.** The counts above are this ADR's own roadmap, which ended at 16 of 22;
  ADR 0023's U2 and U3 then unnested the six correlated queries, and `tests/data/tpch_status.json` lists all 22. The
  Context's "exits 4 today" and the Consequences' "what passes when" are the record of 2026-10-02 and are left as
  written, as an ADR's are.
