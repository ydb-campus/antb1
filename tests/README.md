# Cross-module tests

Module unit tests live in `src/<module>/tests/` (label `unit`). This directory holds the suites that span
modules. Every suite except `tpch/` reads the Parquet fixtures of `tools/fixturegen`: the ctest `fixtures.generate`
(label `setup`) writes them to `build/<preset>/fixtures` before any test that needs them, also in filtered runs. The
`tpch/` suite works on data derived from TPC-H that the pinned `duckdb-extension-tpch` package generates at test
time: the ctest `fixtures.tpch` (label `setup`) writes it to `build/<preset>/fixtures/tpch` (ADR 0006,
[docs/testing.md](../docs/testing.md#data-derived-from-tpc-h)).

| Directory | ctest names | Label | What it checks |
|---|---|---|---|
| `slt/` | `slt.<area>.<file>`, `oracle.<area>.<file>` | `slt`, `oracle` | sqllogictest files on antb1 and DuckDB |
| `slt/` | `diff.random`, `diff.decimal`, `diff.star`, `diff.dpccp.{random,star}` | `diff` | generated queries, antb1 vs DuckDB (fixed seeds) |
| `metamorphic/` | `metamorphic.*` | `metamorphic` | relations between antb1 answers |
| `integration/` | `integration.*` | `integration` | `engine::Session` end to end; bad Parquet inputs; globs; hand-built hash-join plans over the star fixtures |
| `cli/` | `cli.<case>` | `cli` | stdout, stderr and exit code of the `antb1` binary |
| `slt/`, `harness/`, `cli/` | `harness.*` | `harness` | the harness itself: mutations, redaction, digest |
| `data/` | `data.*` | `data` | ClickBench data tests on downloaded data, redacted (`pixi run test-data` only) |
| `tpch/` | `tpch.status.*`, `parallel.tpch.status.sf0_1`, `harness.tpch.*`, `diff.tpch.1of2` and `.2of2`, `parallel.diff.tpch.1of2` and `.2of2` | `oracle`, `harness`, `diff`, `parallel` | the data derived from TPC-H (Linux only, redacted): the ratchet of the 22 queries on antb1 against DuckDB, DuckDB's answers on the generated files, antb1 against DuckDB on generated queries over them |
| `tpcds/` | `tpcds.status.*`, `parallel.tpcds.status.sf0_1`, `fixtures.tpcds`, `harness.tpcds.*`, `diff.tpcds.1of2` and `.2of2`, `parallel.diff.tpcds.1of2` and `.2of2` | `oracle`, `tpc-sf1`, `parallel`, `setup`, `harness`, `diff` | the data derived from TPC-DS (Linux only, redacted), generated at test time at scale factors 0.01, 0.1 and 1: the ratchet of the 99 queries on antb1 against DuckDB (scale factor 1: label `tpc-sf1`, under ASan only nightly), antb1 against DuckDB on generated queries joined along the schema's foreign keys (scale factor 0.01) |

```bash
pixi run test -L diff          # one label
pixi run diff-random           # 2000 generated queries, random seed (tests/slt/README.md)
pixi run slt-complete          # rewrite .slt expectations from DuckDB, then review the diff
```

Tests use our own tables, columns and queries only: never ClickBench data or ClickBench query text. The one
exception is `data/` ([docs/testing.md](../docs/testing.md#clickbench-data-tests)): it reads the ClickBench files
that `pixi run fetch-data` downloads (never committed) and runs with `--redact`, so no value or query text reaches
a log. Its own queries (`data/hits0_slice.sql`) and relations (`data/hits_relations.cc`) are ours.

## What antb1 supports: `slt/supported_features.h`

`kSupportedFeatures` declares the SQL features antb1 answers today: the whole slice grammar of
`docs/sql-subset.md` (global aggregates, projections, `WHERE` conjunctions, `LIMIT`) over every column type, in any
case, quoting and layout. The random differential test generates queries from it, and the metamorphic relations are
active or pending by it. The PR that implements a new feature adds it there; the tests then demand correct answers
for it.

## Metamorphic relations (`metamorphic/`)

`relations.cc` lists relations: queries whose answers must relate whatever the data, such as COUNT(*) over
the split table equal to the sum over its parts, a path reference equal to the registered table, and the
same answers for batch sizes 1, 7 and 65536. Each relation declares the features its queries use:

- all declared in `kSupportedFeatures`: active, the relation must hold;
- otherwise pending: at least one query must still be answered Unsupported, and the test is reported as
  skipped with the missing features. When antb1 answers every query, the test fails until the features are
  declared, which activates the relation.

The relations cover TLP-lite partitions of WHERE (`<`/`>=`, `=`/`<>`, NULLs through `COUNT(col)`), SUM, MIN and
MAX over partitions and over split files, literal folding (a decimal bound equals its integer bound, out-of-range
bounds), AND symmetry, literal-first comparisons, LIMIT, projections and batch sizes, and an inner join's
independence of its FROM order, its connectors and where its keys are written. The relations of the forms the
engine does not answer yet are pending (ADR 0022's T2 added them for derived tables, CTEs, uncorrelated subqueries
and LEFT JOIN; each is activated by the PR that declares its features -- J4 the first two, J6 LEFT JOIN). Add a
relation with `r.push_back({...})` in `AllRelations()`; the checks (`AllEqual`, `FirstEqualsSumOfRest`,
`FirstEqualsMinOfRest`, `FirstEqualsMaxOfRest`, `RowCountsEqualFirst`, `RowCountsAreMinOf`) are in `relations.h`.
`metamorphic.RowCount.MatchesAnIndependentParquetScan` compares COUNT(*) with the rows the Parquet library decodes, and
`metamorphic.TablesTxt.RefsJoinColumnsOfOneKind` checks the `ref=` options of `slt/tables.txt` against the files.

## CLI goldens (`cli/`)

`cli/CMakeLists.txt` registers each case with `antb1_add_cli_golden()` (`cmake/Antb1Testing.cmake`), run by
`cmake/scripts/CompareOutput.cmake`:

- the exit code must equal `EXIT_CODE` (0 ok, 1 query error, 2 usage, 3 I/O, 4 unsupported);
- stdout must equal `cli/golden/<case>.stdout` (no file: empty), or match `STDOUT_REGEX`;
- with `STDERR`, stderr must equal `cli/golden/<case>.stderr`; with `STDERR_REGEX` it must match.

Outputs are normalized first: the fixtures directory reads `${FIXTURES}`, the source tree `${SOURCE}`. After an
intended change of the output, rewrite the golden files and review the diff:

```bash
ANTB1_UPDATE_GOLDENS=1 pixi run test -L cli
```

Exit codes are never rewritten: change `EXIT_CODE` in `cli/CMakeLists.txt` deliberately.

`ANTB1_CLI_UNDER_TEST=<absolute path>` runs every golden against another binary, such as the packaged standalone
antb1 that `pixi run static` checks (`harness.cli.under_test*` prove that it is honoured and that it is refused
together with `ANTB1_UPDATE_GOLDENS`).

The static preset also runs `cli.debug_restart` against the same binary. A pseudo-terminal drives the debugger
through a knob change, all three restart choices and history navigation, then checks terminal restoration on Ctrl+Q.

## Harness self-tests (label `harness`)

- `pixi run test -R '^harness\.planner_trace\.'` runs the [trace analysis](../docs/planner-tracing.md)
  against real CLI sidecars from the synthetic edge fixture and controlled histories in DuckDB. The tests
  check pass and operator links, redaction, retries, incomplete recordings and comparisons across runs.
  `pixi run lint` also runs the offline viewer's JavaScript in Node with a simulated DOM. It checks
  navigation and rendered content. Browser layout still needs a visual check.
- `harness.slt.mutate.<kind>` and `harness.diff.mutate.<kind>`: corrupting antb1's answers (`--mutate`) must
  make the slt runner and the differential test fail, with the expected report.
- `harness.slt.redact`, `harness.slt.redact_sentinels`, `harness.diff.redact`: with `--redact` a failure
  report never prints SQL, values, error messages or regexes; the sentinel files are in `slt/canary/`.
- `harness.*.redact_table`: over a table marked `redact` (`slt/canary/tables_redact.txt`) every report is redacted
  without `--redact`, and `diff --list` and `complete` are refused.
- `harness.answers.*`: `antb1-slt answers` accepts DuckDB's stored answers in their own spelling, catches every
  corrupted result in a redacted report, and refuses `--show-values` on GitHub Actions.
- `harness.cli.changed_stdout`, `harness.cli.changed_exit_code`: the golden comparison catches changes.
- `harness.slt.pending`: every `pending <roadmap id>` record of the registered `.slt` files still gets an
  Unsupported answer from antb1 (`antb1-slt pending`); one that antb1 answers fails with `remove the guard (<id>)`.
  `harness.slt.pending.mutate.<kind>`: corrupting antb1's answers to `slt/selftest/pending.slt` must fail the check.
- `harness.fixtures.digest`: the fixtures this build generated match `fixtures/fixtures.digest`, a logical
  digest (schema, row groups, values; not compression or page layout), so Linux and macOS generate the same
  data. The top-level `tpch/` and `tpcds/` directories of the data derived from TPC-H and TPC-DS are skipped. After
  an intended generator change:

  ```bash
  build/dev/bin/antb1-fixture-digest --write tests/fixtures/fixtures.digest build/dev/fixtures
  ```

- `harness.<Suite>.<Case>`: unit tests of the runner, comparator, query generator, differential test,
  fixture generator and digest.
- `harness.tpch.extension`: the pinned `duckdb-extension-tpch` package loads into the duckdb CLI by absolute path
  (one thread, no extension auto-install or auto-load) and provides the 22 query texts derived from TPC-H.
  `harness.tpcds.extension` does the same for `duckdb-extension-tpcds` and the 99 query texts derived from TPC-DS.
- `harness.tpch.answers.sf0_01`, `harness.tpch.answers.sf0_1`: the 22 queries derived from TPC-H on the DuckDB oracle
  equal DuckDB's stored answers on the generated files; `harness.tpch.answers.redact`: with `--mutate canary` every
  query fails and the report leaks nothing; `harness.tpch.drift`: query texts that differ from
  `tpch/queries.sha256` fail with numbers and digests only; `harness.tpch.generate.*` and
  `harness.tpch.run_redacted.*`: the generator and `tpch/run_redacted.cmake` print nothing but numbers, kinds and
  `SUMMARY:` lines when something fails.
- `harness.tpch.status.*`: `antb1-slt tpch`, the ratchet of the queries derived from TPC-H, on our own numbered
  queries over the canary table: every way the ratchet can fail is caught, and the report stays redacted.
  `harness.tpch.status.costs`, `.costs_repro`, `.costs_memory` and `.costs_unwritable` check `--costs`: its lines,
  its file (never a query's text), a repro line without it, a memory error and a file it cannot write.
  `harness.tpcds.status.pass`, `.parse_error` and `.costs` run `antb1-slt tpcds` on the same queries.
  `harness.tpch.status.refusals_*`: the local report of the refused queries holds a canary's message at its place and
  keeps it out of a redacted log (`_local`); `--show-values` prints it (`_shown`); no report is written on GitHub
  Actions (`_actions`) or for `--only` (`_only`), an earlier one goes even when the setup fails (`_setup`), and one
  that cannot be written is a setup error (`_unwritable`). `harness.tpch.run_redacted.refusal`: a message that
  reaches the log anyway is withheld.
