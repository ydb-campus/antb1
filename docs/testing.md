# Testing

Every behavior change ships with tests in the same PR, and `pixi run check` runs all hermetic tests before a PR is
opened. This page describes the test layers, the ctest labels, the rules every test follows and the workflows for
SQL logic tests, differential tests, goldens, fixtures, coverage, fuzzing and the ClickBench data tests. The
strategy and the data policy are decided in [ADR 0006](adr/0006-test-strategy-and-data-policy.md); the harness
internals are described next to the code in [tests/README.md](../tests/README.md),
[tests/slt/README.md](../tests/slt/README.md) and [fuzz/regressions/README.md](../fuzz/regressions/README.md).

The DuckDB test oracle and CLI are pinned to 2.0.0 in `pixi.toml`. On Linux, the TPC-H and TPC-DS extensions use
the same version and resolve against the same `libduckdb` build. These dependencies belong to the `base` feature,
shared by the `default`, `gcc` and `static` environments; DuckDB is never linked into the engine.

## Test layers

| Layer | Where | What it checks | Status |
| --- | --- | --- | --- |
| Unit tests (GoogleTest) | `src/<module>/tests/` | one module in isolation: lexer, parser, unparser, binder, types, Parquet table, operators, formatter, CLI | in use |
| Integration tests | `tests/integration/` | `engine::Session` end to end; corrupt, missing and mismatched Parquet inputs; globs; hand-built hash-join plans over the star fixtures | in use |
| SQL logic tests | `tests/slt/cases/` | `.slt` files with expected results written by DuckDB, run against antb1 | in use |
| Oracle tests | `tests/slt/cases/` | the same `.slt` files run against DuckDB, so every expectation stays DuckDB's answer | in use |
| Random differential tests | `tests/slt/runner/` | seeded generated queries, antb1 against DuckDB | in use |
| Metamorphic tests | `tests/metamorphic/` | relations between answers: split files, path vs name, batch sizes, predicate partitions | in use |
| CLI golden tests | `tests/cli/` | stdout, stderr and exit code of the `antb1` binary, including EXPLAIN output | in use |
| Harness self-tests | `tests/harness/`, `tests/slt/`, `tests/cli/`, `tests/tpch/`, `fuzz/`, `tools/fixturegen/` | a deliberately wrong engine is caught, redaction leaks nothing, fixtures match their digest | in use |
| Fuzzing | `fuzz/` | parser round trip `Parse(ToSql(ast)) == ast`, idempotent unparser, no crash or UB | in use |
| Coverage floors | `tools/ci/` | line and branch coverage of each module never drops below its floor | in use |
| ClickBench data tests | `tests/data/` | antb1 against DuckDB on the pinned `hits_0` partition, metamorphic relations on it and the ClickBench ratchet, with redacted output | in use |
| Data derived from TPC-H | `tests/tpch/` | data, query texts and answers generated at test time; DuckDB's answers on the generated files, and antb1 against DuckDB on generated queries over them, with redacted output (Linux only) | in use |
| Data derived from TPC-DS | `tests/tpcds/` | data and query texts generated at test time from the pinned dsdgen extension, checked byte for byte and against committed digests; the ratchet of the 99 queries, and antb1 against DuckDB on generated queries joined along the schema's foreign keys, with redacted output (Linux only) | in use |
| Benchmark smoke tests | `bench/` | every micro benchmark runs once (`pixi run release`), so they keep building and running | in use |

Build-level gates run on every PR as well: ASan and UBSan (`pixi run asan`), clang-tidy (`pixi run tidy`), the
coverage floors (`pixi run coverage`), a libFuzzer smoke run (`pixi run fuzz-smoke`), the GCC 15 compatibility
build (`pixi run ci-gcc`) and the data tests on `hits_0` (`pixi run test-data`). ThreadSanitizer (`pixi run tsan`),
shuffled test order (`pixi run ci-shuffle`), long fuzzing (`pixi run fuzz`), the data tests under ASan
(`pixi run asan-data`) and on ARM64, the ratchet of the queries derived from TPC-DS at scale factor 1 under ASan
(`pixi run asan-tpc-sf1`; `gcc-compat` and `clang-coverage-fuzz` run it on every PR), and a 20,000-query differential
run are deep checks outside the PR gates: the nightly workflow runs them ([ci.md](ci.md#nightly)).

## Labels

Every ctest test has exactly one label. The canonical list is the comment in `cmake/Antb1Testing.cmake`, and this
table must match it (`pixi run lint` compares them).

| Label | Status | Meaning |
| --- | --- | --- |
| `unit` | in use | module unit tests in `src/<module>/tests/*_test.cc`, named `<module>.<Suite>.<Case>` |
| `integration` | in use | cross-module gtest suites in `tests/integration/` (`integration.*`), including invalid Parquet inputs and hand-built hash-join plans over the star fixtures |
| `slt` | in use | sqllogictest files run against antb1 (`slt.<area>.<file>`) |
| `oracle` | in use | the same `.slt` files checked against DuckDB (`oracle.<area>.<file>`) |
| `diff` | in use | `diff.random`, `diff.decimal`, `diff.star`, `diff.tpch` and `diff.tpcds` (the last two in halves `.1of2` and `.2of2`): seeded random differential queries against DuckDB (fixed seeds, 300 queries each, 200 for `diff.tpcds`; `diff.random` over the tables it names, so a new table does not change its queries, `diff.decimal` over `decimals`, `diff.star` over the star schema's first eight tables, `diff.tpch` and `diff.tpcds` over the data derived from TPC-H and TPC-DS) |
| `parallel` | in use | parallel execution on 4 engine threads ([ADR 0013](adr/0013-parallel-execution.md)): every `.slt` case file (`parallel.<area>.<file>`) and the random differential queries of `diff.random`, `diff.star`, `diff.tpch` and `diff.tpcds` (`parallel.diff.random.1of2` and `.2of2`, `parallel.diff.star`, `parallel.diff.tpch.1of2` and `.2of2`, `parallel.diff.tpcds.1of2` and `.2of2`; each pair of halves is interleaved slices of the same queries, `antb1-slt diff --shard K/N`, so that neither nears the timeout under ASan), in 1000-, 700- and 97-row batches; every result must also equal the 1-thread result byte for byte (`antb1-slt --same-as-threads 1`) |
| `metamorphic` | in use | metamorphic relations on the generated fixtures (`metamorphic.*`) |
| `cli` | in use | golden tests of the `antb1` command line (`cli.<case>`): output formats, errors, exit codes, EXPLAIN |
| `harness` | in use | self-tests of the harness (`harness.*`): mutated engines, redaction canaries, fixture digest, runner unit tests, the pending check of the `.slt` files, the data derived from TPC-H against DuckDB's answers |
| `fuzz-replay` | in use | `fuzz.replay.sql_parser`: the fuzz corpus and regressions replayed as an ordinary test, on every leg |
| `fuzz` | in use | `fuzz.sql_parser.smoke`: a short libFuzzer run with a fixed seed (Clang `fuzz` preset only) |
| `setup` | in use | `fixtures.generate`, `fixtures.tpch` and `fixtures.tpcds`: write the Parquet fixtures (and the data derived from TPC-H and TPC-DS) before any test that needs them |
| `data` | in use | ClickBench data tests (`data.*`, [below](#clickbench-data-tests)): downloaded data, always redacted; only the `data` and `asan-data` test presets run them |
| `bench-smoke` | in use | every micro benchmark once across two shards (presets with benchmarks: `ci-release`, `static`); numbers never gate |
| `tpc-sf1` | in use | the ratchet of the queries derived from TPC-DS at scale factor 1, `tpcds.status.sf1.1of8` to `8of8` ([below](#data-derived-from-tpc-ds)): hermetic, but the `ci-asan` and `tsan` test presets leave it out; the `asan-tpc-sf1` preset runs only it, nightly |

The hermetic test presets (`dev`, `ci`, `ci-asan`, `ci-release`, `ci-gcc`, `coverage`, `tsan`, `ci-shuffle`,
`static`) exclude the `data` and `fuzz` labels, and `ci-asan` and `tsan` also `tpc-sf1`. Under the sanitizers its
shards come close to their timeout ([ADR 0036](adr/0036-union-all.md)), while `gcc-compat` and `clang-coverage-fuzz`
check the same answers on every PR without them. So ASan runs the shards nightly (`asan-tpc-sf1`) and scale factor
0.1 on every PR; ThreadSanitizer keeps the 4-thread run at 0.1, since the shards run one engine thread. The `fuzz`
test preset runs only `fuzz` and `fuzz-replay`.

## Running tests

- `pixi run test` builds the `dev` preset and runs its hermetic tests. It accepts these ctest arguments, and only
  these: `-R`, `-E`, `-L`, `-j`, `-N`, `-V`, `-VV`, `--rerun-failed`, `--output-on-failure`, `--timeout`, `--repeat`,
  `--schedule-random`, `--stop-on-failure` (`scripts/ctest.sh` rejects everything else).
- Examples: `pixi run test -R '^sql\.'` (one module), `pixi run test -L slt` (one label),
  `pixi run test -L '^(slt|oracle)$'` (two labels; repeated `-L` options must all match),
  `pixi run test -R '^cli\.CliTest\.JsonErrorObject$' -V` (one test), `pixi run test --rerun-failed`,
  `pixi run test -R '^io\.' --repeat until-fail:20` (hunt a flaky test).
- A filtered run still generates the fixtures first: every test that reads them requires the ctest fixture that
  `fixtures.generate` sets up.
- `pixi run ci`, `pixi run asan`, `pixi run ci-gcc` and `pixi run release` run the same tests in the CI
  configurations (`asan` all but `tpc-sf1`; `release` also builds the micro benchmarks and runs the `bench-smoke` tests).
  Each writes JUnit XML to `build/<preset>/junit.xml`. Benchmarks themselves are not tests:
  [benchmarks.md](benchmarks.md).
- `pixi run tsan` runs the hermetic tests but `tpc-sf1` under ThreadSanitizer (`build/tsan`); `pixi run ci-shuffle`
  runs the tests of the `ci` build in random order, each repeated until it fails (at most twice), and writes
  `build/ci/junit-shuffle.xml`; `pixi run asan-tpc-sf1` runs the `tpc-sf1` tests on the `ci-asan` build, four at a
  time, and writes `build/ci-asan/junit-tpc-sf1.xml`.

## Hermetic rules

Every test except those labeled `data` must be hermetic:

- no network, no dependence on the machine (absolute paths, user, locale, time zone, wall-clock time) and no sleeps;
- use a directory unique to each test because CTest runs up to eight tests in parallel. GoogleTest cases write
  under `::testing::TempDir()`. The planner trace harness sets `TEST_TMPDIR` and runs the CLI and DuckDB in
  `build/<preset>/tests/cli/harness.planner_trace.<case>/` for its synthetic inputs, sidecars and analysis.
  The `antb1-slt` tests use `build/<preset>/slt-tmp/<test>/` for DuckDB temporary files, sanitizer reports and
  the local refusal report. The TPC-H and TPC-DS ratchets write costs to `build/<preset>/tpc-costs/<test>.jsonl`,
  which `tools/ci/tpc_costs.py` reads after the tests.
- only fixture generators write shared Parquet fixtures. `fixtures.generate` writes to `build/<preset>/fixtures`
  (see [Fixtures](#fixtures)) and `fixtures.tpch` and `fixtures.tpcds` to its `tpch/` and `tpcds/` directories.
  Other tests only read these files.
- test data is generated by the test itself or by our fixture generator; nothing is downloaded. The data derived
  from TPC-H is the one exception: the pinned `duckdb-extension-tpch` package generates it at test time (see
  [Data derived from TPC-H](#data-derived-from-tpc-h));
- queries, tables and values are our own, never ClickBench data or query text; the TPC-H-derived queries come from
  the pinned package at test time and are never committed;
- randomness uses fixed, printed seeds; DuckDB runs single-threaded, and so does the engine except in the `parallel`
  label and the exec unit tests of parallel execution, which use a fixed count of 4 threads and assert nothing about
  timing;
- the test presets set `OMP_NUM_THREADS=1`, `ARROW_IO_THREADS=2`, `LC_ALL=C`, `TZ=UTC` and `GTEST_COLOR=no`, and each
  gtest case has a 120-second timeout.

The sanitizer presets (`pixi run asan`, `asan-data`, `asan-tpc-sf1` and `fuzz-smoke`) additionally use
`ARROW_DEFAULT_MEMORY_POOL=system`, abort on the first ASan error and run UBSan in recoverable mode with
`halt_on_error=1`, so every finding still fails the test while the suppression files in `tools/sanitizers/` can work.
The suppression files start empty; every entry needs a comment that justifies it and a maintainer's agreement.

## Fixtures

`tools/fixturegen` (`antb1-fixturegen`) writes deterministic Parquet files with a hits-shaped schema and synthetic
values: `hits_like.parquet` (10,000 rows in 4 row groups), `hits_like_nulls.parquet` (the same rows with NULLs),
`hits_like_split/part-0.parquet` to `part-3.parquet` (the same rows in 4 files), `hits_like_required.parquet` (REQUIRED
columns and UTF8 strings), `edge.parquet` (type extremes, escapes, empty strings, NULLs), `floats.parquet` (bit-exact
FLOAT values: 0.1F and its lower neighbour, 2^24 and 2^100 with their next FLOATs, the FLOAT maximum, +-inf, +-0, NULL),
`decimals.parquet` (DECIMAL(9,2) stored as INT32, (18,4) and (15,2) as INT64, (38,10) and (38,0) as
FIXED_LEN_BYTE_ARRAY: negatives, NULLs and each precision's extremes; a BIGINT column with its extremes and a DOUBLE
column whose sums are exact in any order; 40 rows in 5 row groups) and `empty.parquet` (0 rows). The ctest
`fixtures.generate` (label `setup`) writes them to `build/<preset>/fixtures`.
Values come from splitmix64 with integer-only arithmetic (no `<random>` distributions, no libm, no NaN), so every
platform generates the same data.

`star/` holds the star schema of the join and subquery tests (`tools/fixturegen/star.h` describes every column):
`trips`, a ride-hailing fact table of 3000 rows, and its dimensions `riders`, `drivers`, `zones`, `cities`, `shifts`,
`tariffs` and `promos` (empty); and a second pair of facts, `bookings` and the weekly snapshot `fleet`, joined
many-to-many on `models` and closed by a cycle through two roles of the calendar `days` ([ADR
0037](adr/0037-tpcds-roadmap.md)'s PF1, whose join order the CLI goldens `explain_join_fact_pair*` pin). Their values
are integer formulas of the row number: NULL keys, keys without a match, repeated keys (two of them across a row group
boundary), a key beyond INTEGER, keys of two types (INTEGER to BIGINT, DECIMAL(4,2) to DECIMAL(5,3)), a two-column key,
a join cycle, a many-to-many shortcut, dimensions in two and three roles and DOUBLE columns in two tables, and every
non-empty table has several row groups. Every column name carries its table's prefix (`tr_`, `rd_`, ...) except `label`,
a deliberate collision of `zones` and `cities`, and `<prefix>row` numbers each table's rows. `tests/slt/tables.txt`
declares the references between the tables with `ref=` options ([tests/slt/README.md](../tests/slt/README.md#layout)),
along which the random differential test joins them, and the `harness.StarSchema.*` tests pin the properties that the
join tests rely on.

The fixtures carry no distinct-count hints, since parquet-cpp writes none. `harness.ParquetDistinctCountOracle.*` has
DuckDB write a file of its own under the test's temporary directory (single-threaded, without extension autoloading)
and checks that `io::ParquetTable::part_distinct_count` reads exactly the counts that DuckDB's `parquet_metadata`
reports for each part and field.

`harness.fixtures.digest` compares the generated files with `tests/fixtures/fixtures.digest`, a logical digest
(schema, row groups and values; not compression or page layout), on every leg, macOS included. It skips the
top-level `tpch/` and `tpcds/` directories, where the data derived from TPC-H and TPC-DS is generated at test time.
After an intended change of the generator, run the tests once (they regenerate the fixtures, and the digest test
fails), rewrite the digest, regenerate the `.slt` expectations and the CLI goldens, and review every diff:

```bash
pixi run test   # regenerates build/dev/fixtures; harness.fixtures.digest fails
build/dev/bin/antb1-fixture-digest --write tests/fixtures/fixtures.digest build/dev/fixtures
pixi run slt-complete
ANTB1_UPDATE_GOLDENS=1 pixi run test -L cli
```

The row counts that `integration.JoinTest.*` pins for its hand-built joins of the star tables are DuckDB's, which
the `COUNT(*)` records of the same joins hold too (`tests/slt/cases/joins/inner.slt`, and `names.slt` for trips
with zones, both answered since J2b-2), for its semi, anti, null-aware anti and one-row joins the pending J5 and
U2 records of the subqueries they stand for (`tests/slt/cases/subqueries/in.slt`, `exists.slt` and `scalar.slt`),
and for its left joins the records of `tests/slt/cases/joins/left.slt` (each case names its record):
set the test's counts to those `slt-complete` writes there.

## SQL logic tests

SQL behavior is tested with sqllogictest files in `tests/slt/cases/<area>/<file>.slt`, run by `antb1-slt`. Each file
becomes two ctest tests: `slt.<area>.<file>` checks antb1 and `oracle.<area>.<file>` checks DuckDB against the same
expectations. The file format, the tables (`tests/slt/tables.txt`) and the DuckDB lockdown are described in
[tests/slt/README.md](../tests/slt/README.md).

The default `cost` mode uses DPhyp. The join and subquery files and
[aggregate placement](../tests/slt/cases/aggregates/placement.slt) also run under
`--join-order dpccp` against the same expectations, including the D25 overflow.
`slt.dpccp.<area>.<file>` uses the ordinary serial settings and `parallel.dpccp.<area>.<file>` uses
the parallel suite's 1000-row batches and comparison with one thread.

Workflow for new or changed SQL:

1. Add `statement ok`, `statement error` or `query <types> [nosort|rowsort|valuesort]` records to a file under
   `tests/slt/cases/`. Write only the SQL and leave out the expected block. A new file is picked up by the next build.
2. Run `pixi run slt-complete`. It regenerates the fixtures, runs every record on DuckDB and rewrites the expected
   blocks (and wrong column-type letters, printed as `NOTE`) of every registered `.slt` file. A block opens with the
   result's type names (`BIGINT`, `DECIMAL(15,2)`), which both engines must match exactly. `ERROR` lines are records
   that could not be completed; `REVIEW` lines are `onlyif antb1` records, completed from antb1, which you must check
   by hand.
3. Review `git diff tests/slt`: only the records you meant to change may differ. Never edit an expected block by
   hand.
4. Run `pixi run test -L '^(slt|oracle)$'`, and for `pending` records (below) also the pending check, which has the
   label `harness`: `pixi run test -R '^harness\.slt\.pending$'`.

An antb1 `Unsupported` answer always fails, also for `statement error`. A record for SQL that antb1 does not support
yet carries a guard: `pending <roadmap id>` when a roadmap PR implements the SQL, else `onlyif duckdb`. DuckDB runs a
pending record as usual and antb1's `slt.*` and `parallel.*` tests skip it, while `harness.slt.pending` checks that
antb1 still answers every pending record with Unsupported and fails with `remove the guard (<id>)` once it answers
one. The PR that implements the feature removes its guards and declares the feature in
`tests/slt/supported_features.h`, which also activates its random differential queries and metamorphic relations. The
join and subquery corpus (`tests/slt/cases/joins/`, `tests/slt/cases/subqueries/`) waits on the roadmap PRs of
ADRs 0022 and 0023 this way; its rules are in [tests/slt/README.md](../tests/slt/README.md#current-support-is-the-contract).
`onlyif antb1` is for antb1's own error texts and for registered divergences
([sql-subset.md](sql-subset.md#divergences-from-duckdb)).

### Oracle exclusions inherited from DuckDB 1.5.6

`slt-complete` writes DuckDB's answers into the records, and the oracle and differential tests take them as right, so
the shapes below, observed to fail or return wrong answers in DuckDB 1.5.6, remain outside generated oracle
comparisons. The 2.0 upgrade retains these conservative generator constraints; this historical list does not assert
that every bug persists in 2.0. Metamorphic tests independently check antb1's answers for the supported shapes.
Antb1 answers them correctly or refuses them (exit code 4). The original observations were:

- **Correlated subqueries for an outer row that matches no inner row: one family.** A correlated block that aggregates
  without `GROUP BY`, or with a grouping set `()`, returns one row over no input, its aggregates at their empty values.
  DuckDB does not compute that row. Where every aggregate call of the block, and every select item over the calls,
  turns a NULL into NULL (a constant passes, and a `HAVING` is not read), it joins the outer rows' distinct bindings
  (its domain D) to the groups INNER, so the subquery is NULL for an outer row whose binding has no group; otherwise it
  joins D to them LEFT and computes the items over a NULL-padded row, where only `COUNT` gets its empty value, 0, and
  `GROUPING()` is NULL. DuckDB is known to answer three shapes wrongly:
  - a constant item over `ORDER BY MAX(x)`: `(SELECT 42 FROM i WHERE i.k = o.a ORDER BY MAX(i.x))` is 42 for every
    outer row, but NULL in DuckDB for one whose `a` no `i.k` matches; over `ORDER BY COUNT(*)` DuckDB answers 42, the
    form `tests/slt/cases/subqueries/scalar.slt` uses;
  - a constant item under `HAVING SUM(x) IS NULL OR SUM(x) > 0`: the constant, since the row over no input passes the
    `HAVING`, but NULL in DuckDB; under `HAVING MAX(x) IS NULL` likewise, where DuckDB keeps no outer row that
    compares the constant;
  - `GROUPING()` in a correlated block with grouping sets: 1 in the `()` set's row over no input, but NULL in DuckDB.

  The PR of each [ADR 0041](adr/0041-subqueries-and-decorrelation.md) item whose generator Feature could write a member
  of this family adds it to the generator's list of shapes it never writes. SQ6's `correlated_empty_value` writes a
  constant item or a `HAVING` only in a block that holds a `COUNT`, which DuckDB joins `LEFT` and answers right, and
  SQ5a's `correlated_condition_value` and SQ5b's `correlated_item_value` draw the same blocks.
- **A correlated scalar subquery in an `ON` that also reads a comma sibling** (`FROM a, b JOIN c ON ...`, the `ON`
  reading `a` as well): DuckDB can drop every row there, or fail with an internal error, where antb1 answers, so no
  record of `tests/slt/cases/subqueries/scalar.slt` has that shape.
- **`x * -1 > -2147483648`** over an INTEGER `x` is false on every row in DuckDB; it holds for every `x` whose product
  does not overflow.
- **An aggregate of an enclosing block's columns mixed with the subquery's own**, in the `WHERE` of a subquery that
  stands in the select list or in `HAVING` (`SELECT (SELECT COUNT(*) FROM u WHERE u.x < SUM(t.a + u.k)) FROM t`):
  DuckDB fails with an internal error (`unordered_map::at: key not found`), so no record writes it; antb1 raises a
  bind error (exit code 1) under both (ADR 0041's SQ1b and SQ2b).
- **`d / -0.0` next to `d / 0.0` in one select list**, the DOUBLE -0.0 and 0.0 (`d / -(0)::DOUBLE` and
  `d / CAST(-(0) AS DOUBLE)`): DuckDB's elimination of common subexpressions computes them once, as one expression, so
  the second column repeats the first (with `SET disabled_optimizers = 'common_subexpressions'` it answers right);
  `tests/slt/cases/types/casts.slt` writes them in two records.
- **A correlated `EXISTS` under `OR`, `NOT` or `CASE` whose residual is `<>` against an outer column that is NULL**
  (`CASE WHEN EXISTS (SELECT * FROM zones WHERE zones.zn_id = trips.tr_pickup AND zones.zn_id <> trips.tr_driver)`):
  `zn_id <> NULL` is NULL, so the trip has no match and its mark is FALSE, but DuckDB's mark join takes it for TRUE;
  its semi join, the same block as a top-level `EXISTS`, answers right, and so do `=`, `<`, `<=`, `>` and `>=`. No
  record of `tests/slt/cases/subqueries/exists_marks.slt` has that shape, and SQ8a's `correlated_exists_mark` writes
  no `<>` residual.

A self-check that needs no DuckDB covers the correlated shapes above in antb1 from ADR 0041's SQ4a on (its decision
28): for each binding of a small outer table, a correlated subquery's value equals the uncorrelated subquery with the
binding written as literals, which holds where DuckDB's decorrelation is wrong. The metamorphic relations
`correlated_exists_is_its_bindings_as_literals`, `correlated_not_exists_is_its_bindings_as_literals` and
`correlated_aggregate_is_its_bindings_as_literals` (`tests/metamorphic/relations.cc`) hold it over the six cities of
the star schema; each item that answers a correlated shape adds its own. The SQ15 relations check correlated
unions, both forms of `EXCEPT` and `INTERSECT`, and static aggregates with no matching rows under
scalar, existence, and membership consumers.
ADR 0041's SQ6 adds
`correlated_empty_value_*_is_its_bindings_as_literals` for a count, a `CASE`, a `COALESCE`, a `HAVING`, a moved
uncorrelated value and the three constant shapes above, which only these cover, with their batch-size invariance; it
also holds a correlated `COUNT` to its `LEFT JOIN`, `GROUP BY` and `COALESCE` rewrite
(`correlated_count_equals_a_left_join_group_by_and_coalesce_*`) and `= 0` and `> 0` to a partition of the outer rows
(`correlated_count_partitions_the_outer_rows_*`), NULL-equal keys included. SQ5a adds the same self-check for a
value under `CASE`, `NOT` and `OR`, in arithmetic and two compared (`correlated_value_*_is_its_bindings_as_literals`,
with a constant over `ORDER BY MAX` under `OR`, which DuckDB answers wrongly), and holds a value under `OR` to the union
of its branches (`correlated_value_under_or_is_the_union_of_its_branches_*`), two values compared and the NULL rows to
a partition of the outer rows (`correlated_values_compared_partition_the_outer_rows_*`) and `BETWEEN` to its two
comparisons (`correlated_between_equals_two_comparisons_*`). SQ5b adds the self-check for an item, an `ORDER BY`'s
order and an aggregate argument's sum (`correlated_{item,order_by,argument}_*_is_its_bindings_as_literals`), holds an
item, a `GROUP BY` key's groups and an aggregate argument to a `LEFT JOIN` of the inner groups
(`correlated_{item,key,argument}_equals_a_left_join_of_its_groups_*`, NULL-equal keys included), and a value in the
slot's tail to the same value read by `WHERE` and to a derived table's item
(`correlated_item_in_the_tail_changes_no_answer`). SQ8a holds a correlated `EXISTS`'s mark to the semi and anti joins
of the same block: a `CASE` over it splits the rows as they do (`exists_mark_in_case_is_its_semi_and_anti_joins_*`),
it is never NULL (`exists_mark_or_its_negation_keeps_every_row_*`), two `NOT`s over it are the semi join and under
`OR` it is the union of its branches; `E1 AND (E2 OR E3)` distributes (`exists_marks_beside_a_semi_join_distribute`),
and an item's mark, an `ORDER BY`'s order and an aggregate argument's sum are their bindings written as literals
(`exists_mark_{item,order_by,argument}_is_its_bindings_as_literals`). A null-aware mark (ADR 0041's SQ7a) is
checked against operators that existed before it too: `in_mark_is_its_three_valued_composition_*` classifies each row
as TRUE, FALSE or NULL from a `LEFT JOIN` to the set's distinct values and a `CROSS JOIN` to its row and NULL counts,
over sets with a NULL, without one, of NULLs alone and empty. SQ7b's forms are held to the same composition
(`in_form_any_is_in_*`, `in_form_not_equal_all_is_not_in_*`), and an `IN` over a set operation to its arms' marks:
`UNION` to their `OR`, three-valued, and `INTERSECT` and `EXCEPT` to `IN` and `IN`, or `IN` and `NOT IN`, over arms
without a NULL. The oracle's other traps (internal
errors, a leak of DuckDB 1.5.5, ASOF matches of NULL) are noted in [tests/slt/README.md](../tests/slt/README.md).

## Random differential tests

`antb1-slt diff` generates queries over the tables of `tests/slt/tables.txt`, runs each on antb1 and on DuckDB and
compares the results and the exact column types: without regard to row order for projections and `GROUP BY`, any
rows of the unlimited answer for a `LIMIT` or `OFFSET` without `ORDER BY`, and in order for `ORDER BY`, where tied
rows may come in any order, also at the edges of a `LIMIT`/`OFFSET` window (`tests/slt/runner/ordered_compare.h`).
The generator orders by columns, aliases and aggregates with integer or text values only (a DOUBLE `SUM` or `AVG`
can differ in its last bits between the engines and so order near-ties differently). Query `i` of seed `s` depends
only on `s`, `i`, the tables and the supported features, so a single case reproduces on its own.

- ctest `diff.random` (label `diff`) runs 300 queries with a fixed seed on every leg, over the tables it names in
  `tests/slt/CMakeLists.txt`. `diff.dpccp.random` repeats those queries with `--join-order dpccp`.
  `diff.decimal` runs 300 more over `decimals`, and `diff.star` 300 over the first eight
  tables of the star schema, which it names (`parallel.diff.star` runs them on 4 threads in 97-row batches, so that a
  row group spans several batches). `diff.dpccp.star` and `parallel.dpccp.diff.star` repeat the same
  queries and batch settings with DPccp during binding.
- `pixi run diff-random` runs 2000 queries with a random seed, printed first. `ANTB1_DIFF_SEED` and
  `ANTB1_DIFF_COUNT` set the seed and the count. Extra arguments go to `antb1-slt diff`: `--list` prints the queries
  without running them, `--table NAME` restricts the tables, `--target-percent P` sets the share of queries that
  sample the full target grammar, and `--shard K/N` runs or lists only the queries whose index is K - 1 modulo N.
  `ANTB1_DIFF_ONLY` selects one original index regardless of the count or shard.
  `--join-order` selects the antb1 search for both the main session and the `--same-as-threads` session.
  The short reproduction command preserves table selection, target percentage, join search, thread and
  batch settings, and the knob check.
- By default `pixi run diff-random` replays each answer that passed the DuckDB check with
  `probe_row_filter=off`, `metadata_count=off`, `shared_subplans=off` or all three settings together.
  The seed and case index select the settings.
  The two antb1 answers must have identical types and canonical rows in the same order. A replay error
  fails the case. The summary gives applied/requested counts and the first case that read each setting.
  Use `--no-perturb-knobs` for the original single antb1 configuration. The underlying `antb1-slt diff`
  command enables the extra run with `--perturb-knobs`, so the fixed CTest suites keep their usual workload.
- Most queries use only the features declared in `tests/slt/supported_features.h`; for them an antb1 `Unsupported`
  answer is a failure. The rest sample the whole target grammar of [sql-subset.md](sql-subset.md#grammar):
  there an `Unsupported` answer is counted per missing feature and reported, not a failure.
- Over tables with `ref=` options (the star schema, and the tables derived from TPC-DS of `diff.tpcds`) a query that
  may use a join feature often joins 2 or 3 tables along the refs, as commas, `CROSS JOIN` or `[INNER] JOIN ... ON`,
  with aliases and qualified names, within a row bound computed from the keys' statistics
  ([tests/slt/README.md](../tests/slt/README.md#random-differential-test)). The join features are declared
  supported, so every generated join is compared against DuckDB like any other query.
- A failure prints the seed, the case index, the features, the SQL, at most 5 differing rows and the command that
  reproduces the case:

```bash
ANTB1_DIFF_SEED=<seed> ANTB1_DIFF_ONLY=<case> pixi run diff-random
ANTB1_DIFF_SEED=7 ANTB1_DIFF_COUNT=20000 pixi run diff-random   # a longer run
ANTB1_DIFF_SEED=7 pixi run diff-random --join-order dpccp
ANTB1_DIFF_SEED=7 pixi run diff-random --join-order dphyp
```

The reproduction holds while `tests/slt/supported_features.h`, the generator, the tables and the eligible
knob registry are unchanged. Once the bug is fixed, add the query to an `.slt` file
(with `pixi run slt-complete`) so that it stays covered. A run over
another tables file prints its own command line with `--only <case>` instead of the `pixi run diff-random` line.

## Stored answers

`antb1-slt answers` checks answers that DuckDB stored next to their queries, for data, queries and answers
generated together at test time. It runs numbered queries (`q01.sql`, `q02.sql`, ...) on the DuckDB oracle and
compares each result with the stored answer of the same number: the column count, then the cells by the oracle's
column class (DECIMAL by value, since a stored answer may drop trailing zeros), and the rows in order or, reported as
such, in another order. Its output is always redacted; `--show-values` prints the SQL and the rows in a local run
and is refused on GitHub Actions. Details: [tests/slt/README.md](../tests/slt/README.md#stored-answers-answers).

## Metamorphic tests

`tests/metamorphic/` checks relations between antb1 answers that must hold whatever the data: `COUNT(*)` of a split
table equals the sum over its parts, a path reference equals the registered table, and batch sizes 1, 7 and 65536
give the same answers. A relation whose features are not all declared in `tests/slt/supported_features.h` is
pending: it is reported as skipped with the missing features, and once antb1 answers all its queries it fails until
the features are declared. Details: [tests/README.md](../tests/README.md#metamorphic-relations-metamorphic).

## CLI goldens

`tests/cli/` runs the `antb1` binary and compares its exit code, stdout and (where registered) stderr with the files
in `tests/cli/golden/`; fixture and source paths are normalized to `${FIXTURES}` and `${SOURCE}`. After an intended
change of the output, rewrite the golden files and review the diff:

```bash
ANTB1_UPDATE_GOLDENS=1 pixi run test -L cli
```

Exit codes are never rewritten: change `EXIT_CODE` in `tests/cli/CMakeLists.txt` deliberately.

`ANTB1_CLI_UNDER_TEST=<absolute path>` runs the goldens against that binary instead of the build tree's `antb1`.
`pixi run static` checks the packaged standalone binary this way ([ci.md](ci.md#standalone-static-build)). The
variable is refused together with `ANTB1_UPDATE_GOLDENS`, so goldens are only written from the build tree's binary.
`pixi run static-test` runs every hermetic test in `build/static`, against the static Arrow of that binary.

## Harness self-tests

The `harness` label proves that the harness catches failures: every corruption of antb1's answers (`--mutate`) must
make the slt runner and the differential test fail; `--redact` output never contains SQL, values or error messages
(the canaries in `tests/slt/canary/`), and neither does the output of `answers` or of a run over tables marked
`redact` in their tables file, which is redacted without `--redact`; the golden comparison catches changed output and
exit codes and honours `ANTB1_CLI_UNDER_TEST`, never together with `ANTB1_UPDATE_GOLDENS`; the fuzz replay catches a
broken unparser; the fixtures match their digest; every `pending` record of the `.slt` files still gets Unsupported
from antb1 (`harness.slt.pending`), and the check fails when antb1 answers the pending records of
`tests/slt/selftest/pending.slt` (`harness.slt.pending.mutate.*`). A change to the harness comes
with a self-test that fails without it.

## Coverage

`pixi run coverage` (CI job `clang-coverage-fuzz`) builds the `coverage` preset (Clang source-based coverage, Debug,
`build/coverage`), runs every hermetic test and then `tools/ci/coverage.py`, which:

- merges the profiles from `build/coverage/prof/` and runs `llvm-cov` over the binaries in `build/coverage/bin`;
- counts only the code in `src/<module>/`: tests (`src/<module>/tests/` too), `fuzz/`, `bench/`, `tools/` and build
  trees do not count;
- writes `build/coverage/summary.md` (a per-module table, also used as the CI job summary and the PR comment),
  `build/coverage/report.txt` (per file) and `build/coverage/coverage.lcov` (for editors);
- fails when a module's line or branch coverage is below its floor in `tools/ci/coverage_thresholds.json`, or when a
  module has no floor. A module without branches (or lines) is N/A for that floor.

Floors only go up. Each floor is the measured value minus 2, rounded down to 0.1. A PR that raises a module's
coverage may raise its floors; a slice PR that extends a module sets its floors again from the new measurement.
Changing the thresholds file needs a maintainer's approval (AGENTS.md, "Ask a human first"). The long-term targets:

| Modules | Lines | Branches |
| --- | --- | --- |
| `common`, `sql`, `plan` | 90% | 75% |
| `io`, `exec`, `engine` | 85% | 70% |
| `cli` | 60% | 40% |

When the gate fails, `build/coverage/summary.md` names the module and the metric, and `build/coverage/report.txt`
shows the files. Add tests for the uncovered code instead of lowering a floor.

## Fuzzing

The fuzz target `antb1-sql-parser-fuzzer` checks the property in `fuzz/sql_parser_property.h` for every input: the
parser neither crashes nor triggers UB, and for every accepted query `Parse(ToSql(ast))` equals `ast` and `ToSql`
is idempotent. The seeds in `fuzz/corpus/sql_parser/` and the dictionary `fuzz/sql.dict` are our own.

| Run | Command | What it does |
| --- | --- | --- |
| Replay | `pixi run test` (every leg, GCC too) | `fuzz.replay.sql_parser` runs the seeds and `fuzz/regressions/` through the property, without libFuzzer |
| Smoke | `pixi run fuzz-smoke` (CI `clang-coverage-fuzz`) | the `fuzz` preset (Clang, ASan and UBSan, RelWithDebInfo, `-Werror`, only `common`, `sql` and `fuzz/`) runs `fuzz.sql_parser.smoke` (libFuzzer `-seed=1 -runs=200000`, deterministic) and the replay |
| Long | `pixi run fuzz` | libFuzzer for `ANTB1_FUZZ_SECONDS` (default 600) with `ANTB1_FUZZ_SEED` (default random, printed); extra arguments go to libFuzzer, e.g. `-jobs=8 -workers=8` |

The long run keeps its work corpus in `build/fuzz/corpus/sql_parser` between runs and never modifies the committed
seeds. Crash, leak and timeout inputs are written to `build/fuzz/artifacts/`; in CI a failed smoke run uploads them
as the `fuzz-artifacts` artifact for 14 days.

### Fuzz regressions

Every fuzzer finding becomes a regression test. Reproduce the saved input with the fuzzer binary
(`build/fuzz/bin/antb1-sql-parser-fuzzer`), minimize it, copy it as raw bytes to `fuzz/regressions/` under a name
like `<what-broke>[-<issue>]`, fix the bug and check the replay with `pixi run test -R fuzz.replay`. Commit the input
together with the fix. The exact commands are in [fuzz/regressions/README.md](../fuzz/regressions/README.md).

## ClickBench data tests

The data tests run antb1 on real ClickBench data: `hits_0.parquet`, the first of the 100 partitions of the `hits`
dataset (122 MB), and ClickBench's own query file. Both are pinned by sha256 and size in
`tools/data/clickbench.lock`, downloaded on demand and never committed ([data policy](#data-policy)).

```bash
pixi run fetch-data     # NETWORK: download the pinned files into ~/.cache/antb1/clickbench (kept once verified)
pixi run test-data      # fetch-data, then the ci-release build and the data tests -> build/ci-release/junit-data.xml
pixi run asan-data      # the same tests on the ASan build (nightly)
```

- `pixi run fetch-data` downloads with conda curl (retries, HTTPS only, no range requests) into a `.part` file,
  checks size and sha256 against the lock and renames the file atomically; files that already match are kept, so a
  second run needs no network. `ANTB1_DATA_DIR` moves the data directory (CI uses `.cache/clickbench` in the
  workspace; a directory inside the repository must be git-ignored).
- `pixi run test-data` runs `fetch-data` first, then the `data` workflow preset: the `ci-release` build and the
  `data` test preset (label `data`, 2 tests in parallel). The hermetic presets never run these tests, and
  `pixi run test` cannot select them.

| Test | What it checks |
| --- | --- |
| `data.hits0.verify` | the files of the lock are in the data directory with the pinned size and sha256 (`cmake/scripts/VerifyData.cmake`); the other data tests only run after it passed. On failure it says `run pixi run fetch-data` |
| `data.hits0.schema` | the hits files have the 105-column physical schema that `tools/fixturegen` models (`antb1-fixturegen --check-schema`) |
| `data.hits0.slice` | `tests/data/hits0_slice.sql`, our own queries over the hits columns, on antb1 and DuckDB (`antb1-slt queries`) |
| `data.hits0.metamorphic` | the relations of `tests/data/hits_relations.cc` on the hits data, and COUNT(*) against the rows the Parquet library decodes (`antb1-data-metamorphic`) |
| `data.clickbench.status` | ClickBench's queries on antb1 against DuckDB and the ratchet `tests/data/clickbench_status.json` (`antb1-slt clickbench`) |

### Redaction

Every data test runs with `--redact` (`pixi run lint` rejects a data test without it), so neither a value nor
ClickBench query text reaches a log, a JUnit report or a CI annotation. A failure prints only the query id
(`hits0_slice.sql:<line>` or `Q<n>`), the features, the column types, the error kind, the row counts, the first
differing row and the sha256 of each engine's canonical result, plus the unredacted command. Run that command
locally after `pixi run test-data` to see the SQL and the values:

```text
FAIL Q0: result mismatch: values differ
  rows: DuckDB 1, antb1 1; first differing row: 0
  sha256: DuckDB <64 hex digits>
          antb1  <64 hex digits>
  repro (unredacted, prints values and query text; run it locally):
    build/ci-release/bin/antb1-slt clickbench ... --only 0
```

Sanitizer reports never reach the log either, because a UBSan report prints operand values: under
`pixi run asan-data` they go to files in `build/ci-asan/data-tmp/<test>/sanitizers/`, and the test prints only
their `SUMMARY:` lines (the kind of error and the source location). The harness self-tests `harness.queries.*` and
`harness.clickbench.*` prove on the fixtures that corrupted answers are caught and that redacted reports print no
SQL and no value.

### Queries of our own: `tests/data/hits0_slice.sql`

Each query ends with `;` and follows a `-- features:` line that lists the SQL features it uses, with the names of
`tests/slt/supported_features.h` (the format is in `tests/slt/runner/query_file.h`). DuckDB runs every query. A
query whose features are all declared supported must give DuckDB's answer. The others are pending: antb1 must
answer Unsupported or reject the query with a parse or bind error (an I/O, execution or memory error fails the test), and
once antb1 answers one, the test fails until the slice PR declares its features. Write new queries yourself; never
copy ClickBench's.

### The ClickBench ratchet

`data.clickbench.status` runs every query of ClickBench's `queries.sql` (pinned at ClickBench commit
`5a56398c975bfd9f328f544894bcb92533ed134c`; `Q<n>` is the 0-based statement number) on antb1 with EventDate read as
DATE. DuckDB runs only the queries antb1 answers. A query passes when antb1 answers and the answer equals DuckDB's.
Every other query must fail cleanly: Unsupported, or a parse or bind error. The test fails on a wrong answer, on
an unclean failure (an I/O, execution, memory or internal error) and on any difference from the ratchet
`tests/data/clickbench_status.json`: `{"clickbench_commit": "<commit>", "pass": [<n>, ...]}`.

The PR that changes the pass set updates the ratchet and the status table in
[sql-subset.md](sql-subset.md#clickbench-status) in the same PR (`pixi run lint` checks that they agree and that
the commit matches the lock). An unexpected pass is good news: add the query to both. An unexpected fail is a
regression to fix. The ratchet lists all 43 queries today.

### Full dataset (host only)

```bash
pixi run fetch-data --full    # all 100 partitions (about 14.7 GB) into ~/.cache/antb1/clickbench/full
ANTB1_HITS_FILES="$HOME/.cache/antb1/clickbench/full/hits_*.parquet" pixi run test-data
```

`--full` checks the free space first. `hits_0` is verified against the pin; the other partitions are
trust-on-first-use: their sha256 is recorded in `full/SHA256SUMS` on the first download (outside the repository)
and checked on every later run. `ANTB1_HITS_FILES` takes a file, a glob in the file name or a comma-separated list;
`data.hits0.verify` then skips the pinned `hits_0` with a warning. The published full-dataset answers are compared
by hand with the CLI, never committed.

## Data derived from TPC-DS

`tests/tpcds/` tests the engine on data derived from TPC-DS, under the same rules as the data derived from TPC-H
below, with the differences of ADR 0006's TPC-DS amendment: no stored answers (the live DuckDB oracle is the only
judge). Linux only, as for TPC-H. So far it holds:

- `harness.tpcds.extension`: the pinned `duckdb-extension-tpcds` package loads into the duckdb CLI by absolute path
  (one thread, no extension auto-install or auto-load) and provides the 99 query texts, of which only the count is
  printed.
- `fixtures.tpcds` (label `setup`): `tests/tpch/generate.cmake` with `-DWORKLOAD=tpcds`, the generator of the
  data derived from TPC-H below. It writes the 24 tables at scale factors 0.01, 0.1 and 1 and the 99 query texts to
  `build/<preset>/fixtures/tpcds`, checks every text byte for byte and against `tests/tpcds/queries.sha256`, and
  prints numbers and digests only. Scale factor 1 because at 0.1 DuckDB returns no rows for 18 of the 99 queries
  (for 1 at scale factor 1), and an empty answer that equals an empty answer shows little. After an intended update
  of the package: `ANTB1_UPDATE_TPCDS_DIGESTS=1 pixi run test -R '^fixtures\.tpcds$'`, then review the diff.
  `ANTB1_TPCDS_SHOW=1` shows DuckDB's messages after a failure in a local run.
- `harness.tpcds.drift`: query texts that differ from the committed digests fail with numbers and digests only;
  `harness.tpcds.generate.duckdb_fails.on_ci` and `.local`: as for TPC-H, with `ANTB1_TPCDS_SHOW`;
  `harness.tpcds.generate.unknown_workload`: the generator refuses an unknown `-DWORKLOAD`. `fixtures.tpch` and
  `fixtures.tpcds` share a ctest resource lock, so the two generators never run at once.
- `tests/tpcds/tables_sf0_1.txt` and `tables_sf1.txt`: the tables, each marked `redact`, for the ratchet;
  `tables_sf0_01.txt` for the differential test, which also declares the schema's 107 foreign keys (`ref=`, table and
  column names only).
- `tpcds.status.sf0_1` (label `oracle`), `tpcds.status.sf1.1of8` to `tpcds.status.sf1.8of8` (label `tpc-sf1`:
  scale factor 1 in eight shards, since one run of all 99 outlasts the timeout under AddressSanitizer once the queries
  with UNION ALL CTEs pass; under ASan they run nightly, `pixi run asan-tpc-sf1`, not in `pixi run asan`, and not
  under ThreadSanitizer) and `parallel.tpcds.status.sf0_1` (label `parallel`: 4 threads, 1000-row batches, equal to
  the 1-thread results byte for byte; scale factor 0.1, as for TPC-H, because at scale factor 1 it outlasted the
  timeout under AddressSanitizer on a CI runner): the ratchet. Each shard runs the queries that
  `tests/tpcds/sf1_shards.json` lists for it (`antb1-slt tpcds --shard K/8 --shard-map`), split by measured cost:
  `python3 -I tools/ci/tpc_costs.py --shard-map 8 build/<preset>` proposes the map from the costs of every shard of one
  split, each finished, the longest query first, each to the shard with the fewest seconds so far, and a query that
  does not pass yet counted as the median passing one. Propose it again when a shard misses ADR 0037's budget.
  `antb1-slt tpcds` runs the 99 queries against `tests/data/tpcds_status.json` with the rules of the TPC-H ratchet
  ([below](#the-ratchet-of-the-queries-derived-from-tpc-h)), through `tests/tpch/run_redacted.cmake`, with memory
  limits of 2 GiB for antb1 and 1 GiB for DuckDB, and a 900-second timeout; its status table is "Queries derived
  from TPC-DS" in [sql-subset.md](sql-subset.md#queries-derived-from-tpc-ds). Each run prints and keeps each query's
  seconds and antb1's peak memory (`--costs`, [below](#the-ratchet-of-the-queries-derived-from-tpc-h)): the numbers
  of ADR 0037's scale factor 1 budget. `harness.tpcds.status.pass`, `.parse_error` and `.costs` run `antb1-slt tpcds`
  on our own numbered queries (`harness.tpch.status.*` covers the rest of the shared ratchet).
- `diff.tpcds.1of2` and `.2of2` (label `diff`) and `parallel.diff.tpcds.1of2` and `.2of2` (label `parallel`: 4
  threads, 1000-row batches, equal to the 1-thread results byte for byte): 200 generated queries, in two interleaved
  halves (`--shard K/2`) as for TPC-H, over the tables at scale factor 0.01, joined along their
  foreign keys, antb1 against DuckDB (`antb1-slt diff`, a fixed seed; ADR 0037's HC7). The run must print that the
  generator can follow all 107 foreign keys, since it drops one it cannot follow without an error. Scale factor 0.01
  and 200 queries, where `diff.tpch` runs 300, keep both runs within the default timeout under AddressSanitizer on a
  CI runner: at 0.1 the same 200 queries took 5.8 times as long in a Debug build on a developer's Apple silicon Mac
  (test-build diagnostics).

This workload is derived from the TPC-DS Benchmark and is not comparable to published TPC-DS Benchmark results, as
this implementation does not comply with all requirements of the TPC-DS Benchmark.

## Data derived from TPC-H

`tests/tpch/` tests the engine on data derived from TPC-H. The tests run on Linux only: on macOS the package does not
install, and they are not registered. Nothing of the data, the query texts or the answers is committed or printed
([Data policy](#data-policy)).

`fixtures.tpch` (label `setup`) runs `tests/tpch/generate.cmake`. A separate duckdb CLI process loads the pinned
`duckdb-extension-tpch` package by absolute path and generates the data at scale factors 0.01 and 0.1 in memory.
Then it locks itself down (allowed directories, no external access, a locked configuration) and writes into
`build/<preset>/fixtures/tpch`:

| Path | Contents |
| --- | --- |
| `queries/q01.sql` to `q22.sql` | the 22 query texts, in DuckDB's dialect |
| `sf0_01/<table>.parquet`, `sf0_1/<table>.parquet` | the eight tables, snappy, row groups of 2048 rows |
| `sf0_01/answers/q01.csv` to `q22.csv`, the same in `sf0_1/answers/` | DuckDB's answers at each scale factor |

It checks that every dumped text is DuckDB's text byte for byte, and that the query texts match the committed digests
`tests/tpch/queries.sha256`: another text is another workload. It prints only numbers and digests. When the duckdb CLI
fails, it prints the exit code and DuckDB's error kind; `ANTB1_TPCH_SHOW=1` shows DuckDB's messages in a local run and
is refused on GitHub Actions. After an intended update of the package (together with `libduckdb`, ADR 0006), rewrite
the digests and review the diff:

```bash
ANTB1_UPDATE_TPCH_DIGESTS=1 pixi run test -R '^fixtures\.tpch$'
```

The tests read the data through `tests/tpch/tables_sf0_01.txt` and `tables_sf0_1.txt`, whose tables are marked
`redact` (`tests/slt/runner/tables.h`), so every report is redacted. They run through `tests/tpch/run_redacted.cmake`,
which sends sanitizer reports to files in `build/<preset>/slt-tmp/<test>/sanitizers` and prints only their `SUMMARY:`
lines, because a UBSan report prints values. It also checks the output before it prints it: output that looks
unredacted (an SQL keyword, the `SQL:` block or the differing rows of a report) or that matches a forbidden pattern of
the test is withheld, so a broken redaction fails the test without publishing the data.

| Test | Label | What it checks |
| --- | --- | --- |
| `tpch.status.sf0_01`, `tpch.status.sf0_1` | `oracle` | the ratchet: the 22 queries on antb1 against DuckDB and `tests/data/tpch_status.json` ([below](#the-ratchet-of-the-queries-derived-from-tpc-h)) |
| `parallel.tpch.status.sf0_1` | `parallel` | the same on 4 threads with 1000-row batches, equal to the 1-thread results byte for byte |
| `harness.tpch.answers.sf0_01`, `harness.tpch.answers.sf0_1` | `harness` | the 22 queries on the in-process DuckDB oracle against DuckDB's stored answers (`antb1-slt answers`): the oracle reads the generated files as dbgen meant them |
| `diff.tpch.1of2`, `diff.tpch.2of2` | `diff` | 300 generated queries over the tables at scale factor 0.01, antb1 against DuckDB (`antb1-slt diff`, fixed seed), in two interleaved halves (`--shard K/2`) so that neither nears the timeout under ASan |
| `parallel.diff.tpch.1of2`, `parallel.diff.tpch.2of2` | `parallel` | the same queries and halves on 4 threads with 1000-row batches, equal to the 1-thread results byte for byte |
| `harness.tpch.answers.redact` | `harness` | `--mutate canary`: every query fails, and the report prints no sentinel, no query text and no sanitizer report |
| `harness.tpch.drift` | `harness` | query texts that differ from the committed digests fail, and the report gives numbers and digests only |
| `harness.tpch.generate.duckdb_fails.on_ci`, `.local` | `harness` | a failing duckdb CLI: only its exit code and error kind are printed; `ANTB1_TPCH_SHOW=1` shows its messages locally, never on GitHub Actions |
| `harness.tpch.run_redacted.forbid`, `.unredacted`, `.sanitizer`, `.timeout` | `harness` | `run_redacted.cmake` withholds forbidden and unredacted output, prints only the `SUMMARY:` line of a sanitizer report, and fails a command that outlasts its timeout with exit code 125 after printing how far it got |
| `harness.tpch.status.*` | `harness` | `antb1-slt tpch` on our own numbered queries over the canary table: all unsupported passes; an unexpected pass, an unexpected fail, a wrong answer and a parse, bind or execution error each fail, redacted; `--costs` prints and writes each query's costs, never a query's text, and stays out of the repro line; `--oracle-memory-limit` reaches DuckDB, which fails a query it cannot fit with an out-of-memory error |
| `harness.tpch.extension` | `harness` | the pinned extension loads into the duckdb CLI |

### The ratchet of the queries derived from TPC-H

`tpch.status.sf0_01`, `tpch.status.sf0_1` and `parallel.tpch.status.sf0_1` run `antb1-slt tpch`
(`tests/slt/runner/ratchet.h`, which the ClickBench ratchet shares): `q01.sql` to `q22.sql` as Q1 to Q22 on antb1,
with a memory limit of 2 GiB, and on DuckDB, with 1 GiB, the queries antb1 answers. Beyond its limit DuckDB spills to
the test's temp dir, `build/<preset>/slt-tmp/<test>`; a query it still cannot fit fails the test, with the error kind
`Out of Memory Error` in the log. A query passes when antb1's answer equals DuckDB's: the same type names, DOUBLE
within 1e-9, ORDER BY order with ties in any order, and any row order otherwise. Every other query must be Unsupported
(exit code 4): unlike ClickBench, a parse or bind error is not a clean failure, because these queries are valid SQL.
The tests fail on a wrong answer, on any other error and on any difference from the ratchet
`tests/data/tpch_status.json` (`{"pass": [<n>, ...]}`). Both scale factors read the same ratchet, so a query must pass
at both, and the parallel run must equal the 1-thread run byte for byte. The PR that makes a query pass adds it to the
ratchet and to the table in [sql-subset.md](sql-subset.md#queries-derived-from-tpc-h) (`pixi run lint` checks that
they agree); both are protected paths, so the maintainer signs off.

Each query is logged as `Q<n>: running` before it runs, and `run_redacted.cmake` stops the run 30 seconds before
the ctest timeout (900 seconds), so the log of a run that hangs names the query. Every registration passes
`--costs build/<preset>/tpc-costs/<test>.jsonl`. Each outcome line then gets the query's seconds (antb1, DuckDB and
the comparison) and, where antb1 answered, antb1's own seconds and its peak memory: the most bytes its memory budget
held, the count the 2 GiB limit checks, exact and the same on every run at one thread. The summary gets the
geometric mean of the passing queries, the disclaimer comes first and after the summary, so that a log cut short
still carries it, and the file gets the same numbers as JSON lines, flushed record by record so that a run that times
out keeps the queries it finished.
`python3 -I tools/ci/tpc_costs.py build/<preset>` prints them, and every CI leg that runs these tests puts them in its
job summary ([ci.md](ci.md#test-reports-and-logs)), with a warning for a scale-factor-1 shard of TPC-DS that misses
ADR 0037's budget (60% of the 870-second inner timeout, or a passing query above 1.5 GiB). They are costs of test
builds, for that budget: performance numbers come from the static build ([benchmarks.md](benchmarks.md)). A failure
prints the query number, hashes and an unredacted repro command to run locally.

Each run outside GitHub Actions also reports why antb1 refuses each query it refuses, in
`build/<preset>/slt-tmp/<test>/refusals.txt`. The file has one line per refused query: `Q<n>`, the place of the
refusal in the query's file (`line:column`, or `-`) and antb1's message.

- **Local only.** The messages can quote the query, so the file is never committed, pasted or uploaded (ADR 0006). It
  is not written on GitHub Actions, for the repro of one query (`--only`) or with a temp dir outside the build tree,
  and an earlier run's file is removed before anything else, so a run that fails in its setup leaves none. The log
  names only the file, and `tests/tpch/run_redacted.cmake` withholds a message that reaches it anyway.
- **One file is enough.** Refusals do not depend on the scale factor, so `tpcds.status.sf0_1`'s file covers every
  query derived from TPC-DS that antb1 refuses. It shows each query's first refusal, not every construct the query
  needs.
- **A local repro** with `--show-values` also prints each message under its query's outcome line.

The seed of the differential test is fixed. DuckDB 1.5.5 and 1.5.6 leak the state of a string `MIN` or `MAX` over many
groups without `ORDER BY`, so a new seed is checked with `pixi run asan` first, and one whose queries make DuckDB leak
is replaced. The queries of a seed also depend on the query generator and on the supported features
(`tests/slt/supported_features.h`), so a PR that changes either runs `pixi run asan` too. A failure in antb1 is fixed,
never avoided with another seed. The DECIMAL queries of the generator change only the seeds of tables with DECIMAL
columns (`diff.decimal`, `diff.star`, `diff.tpch`, `diff.tpcds`): every draw for them is taken where a DECIMAL column
is used. The joins draw from a second random stream of the seed and the query index, so a query that joins nothing is
the same with or without refs, and the join generation changes only the join queries of the seeds of tables with refs
(`diff.star`, `diff.tpcds`). Stars among the select items and qualified stars draw from a ninth stream: they changed
the star queries of every seed and no other query ([tests/slt/README.md](../tests/slt/README.md)). FULL JOINs draw
from a stream of their own too: they changed only the queries whose `LEFT JOIN` became a `FULL JOIN`. So do cross
products (ADR 0040): they changed only the queries that cross a third item, or that write a LEFT or FULL JOIN's keys
as inequalities (OJ4c). So do uncorrelated values (ADR 0041's SQ4a) and values inside conditions (SQ1): each changed
only the queries that took one.

This workload is derived from the TPC-H Benchmark and is not comparable to published TPC-H Benchmark results, as this
implementation does not comply with all requirements of the TPC-H Benchmark.

## Writing tests

- Put unit tests in `src/<module>/tests/<topic>_test.cc` and add the file to `antb1_add_module_tests(...)` in
  that module's `CMakeLists.txt`. Extra libraries go under `LIBS`: modules reachable through the allow-list (for
  example `antb1::plan` in the `cli` tests) and libraries that build test data (for example
  `Parquet::parquet_${ANTB1_ARROW_LINKAGE}`: Arrow's targets end in the linkage, shared or static).
  Tests of `common` and `sql` stay Arrow-free.
- A test that replaces the global `operator new` (the allocation-failure hook of
  `src/exec/tests/bad_alloc_test.cc`, which fails chosen allocations of one call with `std::bad_alloc`) is an
  executable of its own, registered with `antb1_add_gtest(...)` in the module's `CMakeLists.txt`, never a file of
  the module's shared test binary.
- Cross-module suites are registered in `tests/CMakeLists.txt` with `antb1_add_gtest(... LABEL <label> ...)`, or with
  `antb1_add_fixture_gtest(...)` when they read the fixtures (`cmake/Antb1Testing.cmake`).
- SQL behavior goes into `.slt` files ([SQL logic tests](#sql-logic-tests)); command-line behavior into CLI goldens.
- A bug fix comes with a test that fails without the fix.
- Test the error path too: the error kind, the source span and, for the CLI, the exit code.
- Never use ClickBench-derived data or query text in a test.

## Failure output

`pixi run test` prints the output of every failing test, then a reproduction hint and a final status line:

```text
Reproduce: pixi run test --rerun-failed   |   one test: pixi run test -R '^<name>$' -V
ANTB1-TESTS: FAIL preset=dev junit=build/dev/junit.xml
```

The last line is always `ANTB1-TESTS: PASS ...` or `ANTB1-TESTS: FAIL ...`, which is easy for humans and agents to
check. A failing `.slt` record prints the file and line, the SQL, the expected and actual blocks and a repro command;
a failing differential case prints its seed and case index. In CI, failing tests appear as annotations on the PR and
in the job summary (from the JUnit file), and the ctest logs are uploaded as the `logs-<job>` artifact for 7 days.

## Reproducing CI

Every CI job name contains the command that reproduces it, for example `clang-asan (pixi run asan)`.
[ci.md](ci.md) has the full map. `pixi run check-full` runs every Linux PR gate locally: `check` (lint and the Clang
Debug build with tests), `asan`, `tidy`, `coverage`, `fuzz-smoke` and `ci-gcc`. The data tests run separately:
`pixi run test-data` (CI job `clickbench-hits0`).

## Data policy

Nothing derived from ClickBench is ever committed: no Parquet files or samples, no query text and no result values. No
file larger than 1 MiB is committed either. `pixi run lint` rejects data files (`*.parquet`, `*.arrow`, `*.feather`,
`*.csv.gz`, `queries.sql`), the TPC-H and TPC-DS material it can recognize (dbgen tables `*.tbl` and `*.tbl.*`, the
distribution file `dists.dss`, dsdgen tables `*.dat`, its distribution sources `*.dst`, index `tpcds.idx` and query
templates `*.tpl`, query and answer files named like DuckDB's or the TPC kits': `q01.sql`, `q01.csv`, `01.sql`,
`01.csv`, `query_0.sql`, `q1.out`, `q1.ans`, `1.ans`, and any file that carries the TPC legend) and any other file over
1 MiB except `pixi.lock`; authors and reviewers check the rest. Fixtures, `.slt` queries, golden files and fuzz seeds
are our own. The data tests download the pinned `hits` partition and query file into a cache outside the repository,
redact their output (query ids, column types, row counts and hashes only) and never upload data or logs as CI
artifacts; committed are only pins, our own queries and the pass/fail ratchet. The full policy is [ADR 0006](adr/0006-test-strategy-and-data-policy.md).

The data derived from TPC-H follows the same model with one difference: nothing is downloaded. The pinned conda-forge
package `duckdb-extension-tpch` (TPC's dbgen, under the TPC EULA v2.2) generates the data, the query texts and DuckDB's
answers at test time into the build tree. A separate duckdb CLI process loads it by absolute path; the oracle never
loads extensions. Never commit or paste TPC-H data, answers, query text in any dialect (fragments included) or EXPLAIN
output of those queries; refer to queries by number. The tests are described in
[Data derived from TPC-H](#data-derived-from-tpc-h). The package is installed on Linux only (pixi cannot re-sign the
osx-arm64 build), so these tests run on Linux and are not registered on macOS. Installing the `default`, `gcc` or
`static` environment on Linux, also on CI runners, installs dbgen and accepts its EULA. Timings of these queries may appear
anywhere, CI logs included, but never as TPC-H Benchmark results: no TPC metrics such as QphH, no comparison with
official TPC results. This workload is derived from the TPC-H Benchmark and is not comparable to published TPC-H
Benchmark results, as this implementation does not comply with all requirements of the TPC-H Benchmark.
