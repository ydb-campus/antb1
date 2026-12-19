# Benchmarks

antb1 has two kinds of benchmarks: Google Benchmark micro benchmarks of the hot paths, and ClickBench runs of the
whole engine through `antb1 bench`. Both are advisory: benchmark numbers never gate a pull request. The micro
benchmark series of `main` is published to the `gh-pages` branch, and a regression of more than 50% gets a commit
comment.

**Performance numbers come only from the standalone static build** (`pixi run static`, [ADR 0033](adr/0033-standalone-static-binary.md)):
the micro benchmarks, ClickBench runs, timings of the queries derived from TPC-H and every arm of a campaign.

- Both tasks below build in `build/static`, against the static Arrow, at `-O3` with ThinLTO.
- `bench-clickbench` also runs a given package (`ANTB1_BENCH_BIN`). On a host without the repository, run the
  package directly ([below](#on-a-host-without-the-repository-or-pixi)).
- Profiles (`explain --analyze`) and the costs the ratchets of the queries derived from TPC-H and TPC-DS print in the
  test builds (each query's seconds and antb1's peak memory, `--costs`, in every CI leg's job summary) are
  diagnostics: they measure the ratchets against their timeouts and memory limit (ADR 0037's SF 1 budget), not
  performance.
- The dynamic builds (`dev`, `ci-release`) are for tests.

## Micro benchmarks

```bash
pixi run bench                                    # all of them -> build/static/bench-results/micro.json
pixi run bench --benchmark_filter=Sum             # a subset; any Google Benchmark option works
pixi run bench --benchmark_repetitions=5 --benchmark_report_aggregates_only=true
```

`pixi run bench` (`scripts/bench-micro.sh`, env `static`):

- **Builds:** it builds the static Arrow when its prefix is missing (`pixi run static-arrow`: network on the first
  run only), then `antb1-bench-micro` in `build/static` (`scripts/static.sh --build`).
- **Runs:** it runs the benchmarks, prints the table and writes the JSON report to `micro.json` in
  `$ANTB1_BENCH_OUT` (default `build/static/bench-results`).
- **Identity:** the report's context names the build: `antb1_commit`, `antb1_flavor`, `antb1_cpu_baseline` and
  `antb1_build_type`.
- **Inputs:** the benchmarks are in `bench/micro_bench.cc`. Their inputs are synthetic (splitmix64 values, 1Mi rows),
  never ClickBench data.
- **Prerequisites:** they need the repository and pixi. They link the environment's shared Google Benchmark and,
  unlike `antb1`, have no CPU check at start.

| Benchmark | Measures |
| --- | --- |
| `BM_ParseSmallAggQuery` | lexing and parsing a small aggregate query with a `WHERE` conjunction (`sql::Parse`) |
| `BM_SumInt16_Exact` | integer `SUM` over a SMALLINT column in antb1's exact 128-bit aggregate state |
| `BM_SumInt16_ArrowKernel` | the same sum with Arrow's `sum` kernel, which wraps at 64 bits and is never used by the engine: the price of exactness |
| `BM_NotEqualTrueCount` | `COUNT(*) ... WHERE x <> 0`: Arrow's `not_equal` kernel and the true count of the selection |
| `BM_Int128AvgAccumulate` | `AVG` over a BIGINT column: exact 128-bit accumulation, one division at the end |
| `BM_ScanColumn` | decoding one SMALLINT column of a Parquet file through `io::ParquetTable::Scan` in 64Ki-row batches |
| `BM_StringFilterAfterScan` | `io::ParquetTable::ScanPart` of a VARCHAR column, then the substring filter over the decoded `BinaryArray` |
| `BM_StringFilterInScan` | the same filter pushed into the scan as a `plan::ScanFilter`, matched on views into the decoded pages (ADR 0020) |
| `BM_SortRows` | `ORDER BY` a random BIGINT over 1Mi rows with a VARCHAR payload, no `LIMIT`: a full sort and the gather of its output (`exec::SortOperator`) |
| `BM_TopNRows` | the same with `LIMIT 10`: the top-N path, which keeps only the best rows while it reads |
| `BM_JoinTableBuild` | building a join hash table (`exec::JoinTableBuilder`, no executor) of 1Mi rows with a BIGINT key and a BIGINT payload in 16 parts: `/0` dense keys (the direct layout), `/1` random keys (the hashed layout); the `direct` counter shows the layout |
| `BM_JoinTableProbe` | `exec::JoinTable::Find` over that table with 1Mi probe keys in 64Ki-row batches, every other one absent: `/0` direct, `/1` hashed; the `matches` counter counts the matches |
| `BM_GroupInt64`, `BM_GroupInt64Int32`, `BM_GroupString`, `BM_GroupInt64String` | grouping every batch with one grouper, as `GroupTable::Consume` does per part, for the four key shapes of ADR 0019's gates (BIGINT; BIGINT and INT; VARCHAR; BIGINT and VARCHAR) at 1000 to 16Mi groups; the `groups` counter shows the count |
| `BM_GroupInt64Budget`, `BM_GroupInt64Int32Budget` (and `...BudgetRandom`) | the same grouper with its buffers from an `exec::MemoryBudget`, as the engine's are, at 1000 to 4Mi groups: the baseline of step 0 below. `Random`: ids drawn at random (splitmix64), so groups repeat early as in real data, instead of the permutation the other grouping benchmarks use |
| `BM_KeyTable_<shape>_<growth>[_Random]` | the fixed-width candidate backend through `MakeKeyTable`, including pool-budgeted buffers and returned IDs, on the same one/two-key inputs as the budgeted grouper. `SlotOrder` is the default growth policy; `IdOrder` is the diagnostic alternative. Each name checks IDs, unique keys and refused optional sizing outside timing. Compare against `BM_Group<shape>Budget[Random]` of the same run; ADR 0019 retains the 1.3x target at 1000, 16Ki, 256Ki and 1Mi groups, with 4Mi reported. This replaces the duplicate step-0 loop; its prior variants remain in PR #253's history |
| `BM_KeyTable_Int64Int32Bool_{Grouper,Column}[_Random]` | groups 4 Mi rows by BIGINT, INTEGER and a nullable BOOLEAN. All three columns contribute to identity. Both arms use the same KeyTable interface, data and query pool. The benchmark checks group IDs, all three output columns and backend selection outside the timed loop, and reports peak pool bytes alongside CPU and wall time. |
| `BM_GroupProgram/<shape>/<arm>` | times local grouping, aggregate updates, partitioning and merging. Grouper, Fixed and Batch compare the Arrow baseline, the step 2 fixed backend and the step 3 batch program. DensePrefetch exercises the optional three-column merge. Single and Partitioned compare one local table with worker-local lane tables. |

The fixed-width candidate is selected explicitly with private `KeyTableKind` options in tests and these
microbenchmarks. Automatic query execution retains the Grouper and packed-string paths: the initial candidate
passed the micro gate but missed ADR 0019's end-to-end gates at 32 threads. This backend is a building block for
the later integration steps, not a default query optimization or a new runtime switch.

### Grouping key layouts

The private key-table factory uses the physical types presented by the execution engine. A byte-aligned
fixed-width key here means SMALLINT, USMALLINT, INTEGER, BIGINT, DATE32, TIMESTAMP, normalized DOUBLE, DECIMAL64
or DECIMAL128 (including HUGEINT). DECIMAL precision and scale and TIMESTAMP units are preserved in the output.

| Input columns | Automatic selection | Explicit fixed candidate |
| --- | --- | --- |
| One or two byte-aligned fixed-width columns | Arrow Grouper | Step 1 packed words |
| Three or more byte-aligned fixed-width columns | Arrow Grouper | Step 2 column storage |
| Any positive number of fixed-width columns including BOOLEAN | Arrow Grouper | Step 2 column storage |
| One or two STRING or BINARY columns | Short-string packing when eligible, with Grouper fallback | Arrow Grouper |
| Mixed strings and numbers, other string shapes, or other Grouper-supported types | Arrow Grouper | Arrow Grouper |

The column layout stores distinct keys in group-ID order. Each column keeps its own validity bitmap, and
BOOLEAN values are bit-packed. Hash matches are checked against the full key. Both explicit fixed options use
the same column layout. Their growth-order choice and optional sizing estimate apply to the packed layout.
The SQL binder and input type conversions determine which of these physical types a query can supply.

#### Step 2 measurements on 2026-11-20

One static Release binary ran both backends on physical CPU 0 of a Xeon Gold 6338 with default NUMA placement.
Each cell used five randomly interleaved repetitions with a 0.5 s minimum benchmark time. The untimed checks
verified dense IDs, the stored key values and the backend used. Sampled external CPU use averaged 0.15 cores
and peaked at 0.26. The table gives median wall nanoseconds per input row. Across cells the CPU medians were
within 0.04 ns/row of wall time.

| Target groups | Permuted Grouper | Permuted columns | Random Grouper | Random columns |
| ---: | ---: | ---: | ---: | ---: |
| 1,000 | 26.45 | 22.70 | 26.76 | 36.25 |
| 16 Ki | 26.89 | 30.54 | 27.42 | 39.45 |
| 256 Ki | 30.74 | 44.98 | 33.30 | 66.28 |
| 1 Mi | 38.91 | 56.19 | 48.74 | 78.87 |
| 4 Mi | 81.07 | 100.62 | 80.24 | 109.80 |

Permuted inputs visited every target group. At 4 Mi target groups, random sampling visited 2,651,659 groups.
Peak pool usage at that size was 176.33 MiB for the Grouper and 232.75 MiB for columns on permuted input.
On random input it was 104.33 MiB and 116.50 MiB respectively. At 256 Ki groups one permuted Grouper
repetition reached 51.41 ns/row, compared with a 30.74 ns/row median. All five samples count toward each median.
The column layout won one cell out of ten. Its best speedup was 1.165x, below the 1.3x activation threshold.
Automatic execution continues to use the existing backend for this shape.

To repeat the comparison in one binary, run
`pixi run bench --benchmark_filter=BM_KeyTable_Int64Int32Bool --benchmark_repetitions=5 --benchmark_min_time=0.5s`
with `--benchmark_enable_random_interleaving=true`. The `Grouper` arm is the automatic backend in #389 for this
schema. The `Column` arm explicitly selects the new layout.

#### Step 3 aggregate update and merge measurements

`BM_GroupProgram` runs COUNT(*) plus SUM and MAX of a nullable BIGINT payload. Its 4 Mi rows reach random
groups drawn from 1,000, 16 Ki, 256 Ki, 1 Mi or 4 Mi target groups. The key shapes are BIGINT, BIGINT/INTEGER and
BIGINT/INTEGER/nullable BOOLEAN. All arms aggregate their input locally. Four 64 Ki-row batches form a
part. Two clustered controls visit the same BIGINT or three-column key for 16 consecutive rows at 256 Ki groups.
A single worker merges each of 32 lanes in input-part order. Keeping this policy fixed isolates update and
merge costs from the execution engine's adaptive decision to route raw rows.

For the three-column keys, compare `Batch` with `DensePrefetch` on the same input. Both use the batch aggregate
program. During destination merge, DensePrefetch gathers 256 selected hashes, key values and validity bits at a
time and prefetches the destination bucket eight probes ahead. The benchmark verifies which merge loop ran.

For step 4, `Single` and `Partitioned` use the same fixed key layout, aggregate program, direct destination merge
and always-local aggregation policy. Both turn off the optional group count estimate. Single builds one table per
part and partitions its group IDs on completion. Partitioned routes input row indices to up to 32 local tables in
each worker, then hands each table to its destination lane and releases it after the merge. The
`Int64Int32BoolSelected` case uses a nullable filter mask over the original key and payload columns. The oracle
checks output keys and aggregates from the selected rows. All synthetic workers and merge lanes run on one thread.

The experimental `Hybrid` arm starts each input part with one local table. When that table exceeds 32 Ki
distinct groups and another selected input tile arrives, the worker transfers the accumulated keys and states
to their lanes once. DOUBLE SUM and AVG stay on one table to preserve their accumulation order.
`Hybrid16K` and `Hybrid64K` vary the threshold. Compare `promoted_parts`, `stayed_parts` and `promoted_groups`
with `parts` and `partial_groups`. A worker starts counting again for each new part.
`promotion_ms` sums migration elapsed time within the local-update phase. Random targets include 32 Ki and 64 Ki.
The sparse three-key case selects roughly one row in 17. The alternating case gives every other part only 1,000
possible groups. The high-cardinality `LongParts` cases give each part 2 Mi input rows out of a 16 Mi-row stream.

The table gives median elapsed milliseconds on one pinned physical core from five interleaved Release runs of
the BIGINT-key benchmark. Group counts are the observed mean per part. The first three rows use four 64 Ki-row
batches per part and the last uses 32. All arms produced identical groups and aggregates.

| Groups per part | Single ms | Partitioned ms | Hybrid ms | Parts promoted |
| ---: | ---: | ---: | ---: | ---: |
| 1,000 | 41.0 | 78.5 | 40.9 | 0 of 16 |
| 64,336 | 188.0 | 210.6 | 237.6 | 16 of 16 |
| 254,101 | 638.1 | 514.8 | 543.7 | 16 of 16 |
| 1,650,127 | 2,445.1 | 2,001.7 | 2,014.1 | 8 of 8 |

At 1,000 groups Single and Hybrid both peaked at 1.54 MB of query memory, compared with 7.18 MB for
Partitioned. At 64,336 groups Hybrid spent 35.0 ms moving existing groups. The 64 Ki threshold kept those
parts on one table and took 188.0 ms. Longer parts amortized migration over more subsequent input rows.
Automatic execution retains the existing adaptive local/raw policy.

The ordinary part operator also accepts these layouts internally for comparisons. It checks eligibility before
reading input. Partition top-N, unsupported key/state combinations, and aggregates with order-sensitive update
errors (including AVG of DATE and wide DECIMAL or HUGEINT sums) use adaptive grouping. The query profile counts
rows, groups, layouts and promotions once per accepted part. Hash, dispatch and promotion times include work
on completed parts that the scheduler subsequently retries.

The `local_ms` counter covers table creation, insertion and updates. `merge_ms` includes freezing or partitioning
the producers, building and merging the destination tables, and releasing them and the producers. `output_ms`
includes checking finalization and emitting every key and aggregate through NextChunk. Within `merge_ms`,
`partition_ms` covers finishing local tables for handoff and `lane_merge_ms` covers destination merges and
the completed source partitions they release. Each phase also reports
process CPU milliseconds. Peak memory is the maximum charged to the query budget, with the input batches
and validation model allocated separately. `local_bytes` is the query charge after all local updates.
`local_rows`, `local_tables` and `partial_groups` count rows aggregated, populated local tables and groups
across producer parts. The batch program grows its state vectors by 1.5× and charges the old
and replacement buffers together during growth. The separate-update arms use the existing vectors' resize policy.
Before timing, each arm checks its program choice, all output keys,
counts, exact sums, NULLs and maxima against the synthetic inputs, and verifies that all query charges are released.

Run `pixi run bench --benchmark_filter=BM_GroupProgram/` for the grid. To exercise a global lane with 47 Mi groups,
set `ANTB1_BENCH_LARGE_GROUPS=1` and use `--benchmark_filter=BM_GroupProgram/Int64LargeLane/`. That benchmark
merges 47 Mi distinct permuted BIGINT keys into one destination. It measures a large destination's lookup and
growth costs on one core.

One static Release executable on CPU 0 of a Xeon Gold 6338 ran five randomly interleaved repetitions per arm,
with a 0.5 s minimum benchmark time and default NUMA placement. The table gives median total wall milliseconds
and the ratio of fixed/separate time to batch/direct time for each phase. A phase ratio above 1 favors the batch
program. Peak MiB lists Grouper, fixed/separate and batch/direct in that order. On these inputs process CPU
medians were within 0.06% of wall time. Sampled external load averaged 0.21 cores and peaked at 0.59.

| Key | Target | Grouper ms | Fixed ms | Batch ms | Local ratio | Handoff ratio | Output ratio | Peak MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| BIGINT | 1,000 | 59.5 | 37.9 | 39.1 | 0.96 | 1.55 | 0.82 | 2.3 / 1.3 / 1.4 |
| BIGINT | 16 Ki | 97.2 | 74.3 | 77.3 | 0.94 | 1.11 | 0.78 | 29.2 / 28.9 / 20.3 |
| BIGINT | 256 Ki | 422.6 | 343.4 | 383.7 | 0.86 | 0.93 | 0.83 | 224.3 / 227.2 / 233.0 |
| BIGINT | 1 Mi | 584.6 | 531.8 | 597.9 | 0.83 | 0.96 | 0.84 | 295.6 / 466.6 / 510.3 |
| BIGINT | 4 Mi | 706.9 | 592.7 | 658.8 | 0.83 | 0.95 | 0.83 | 311.0 / 487.2 / 520.5 |
| BIGINT/INT | 1,000 | 73.3 | 46.3 | 48.0 | 0.95 | 1.72 | 0.77 | 2.5 / 1.6 / 1.7 |
| BIGINT/INT | 16 Ki | 118.1 | 86.6 | 92.5 | 0.90 | 1.23 | 0.68 | 32.4 / 34.0 / 24.3 |
| BIGINT/INT | 256 Ki | 478.3 | 397.4 | 431.8 | 0.87 | 1.00 | 0.75 | 267.2 / 273.9 / 269.2 |
| BIGINT/INT | 1 Mi | 651.2 | 612.0 | 627.0 | 0.91 | 1.07 | 0.72 | 342.3 / 602.0 / 631.5 |
| BIGINT/INT | 4 Mi | 802.3 | 675.2 | 698.4 | 0.90 | 1.05 | 0.67 | 360.0 / 630.1 / 647.8 |
| BIGINT/INT/BOOL | 1,000 | 136.3 | 188.7 | 192.4 | 0.98 | 1.70 | 0.77 | 2.5 / 1.5 / 1.6 |
| BIGINT/INT/BOOL | 16 Ki | 191.9 | 254.0 | 260.9 | 0.96 | 1.16 | 0.85 | 32.5 / 33.2 / 23.5 |
| BIGINT/INT/BOOL | 256 Ki | 652.4 | 714.1 | 795.1 | 0.90 | 0.88 | 1.02 | 267.9 / 240.2 / 234.7 |
| BIGINT/INT/BOOL | 1 Mi | 901.4 | 941.4 | 1123.3 | 0.87 | 0.81 | 1.02 | 343.2 / 357.1 / 385.8 |
| BIGINT/INT/BOOL | 4 Mi | 1031.8 | 1064.6 | 1288.7 | 0.87 | 0.79 | 1.03 | 361.0 / 373.9 / 390.5 |
| BIGINT clustered | 256 Ki | 138.7 | 70.8 | 71.7 | 0.94 | 1.14 | 0.85 | 20.3 / 19.9 / 22.1 |
| BIGINT/INT/BOOL clustered | 256 Ki | 292.9 | 184.0 | 181.6 | 0.97 | 1.22 | 1.21 | 23.5 / 24.3 / 25.4 |

The batch program took longer than the step 2 fixed control in all 15 random cells. The geometric mean of the
fixed/batch wall ratios was 0.925, or 8.1% more time for the batch program. Against Grouper the geometric
mean was 1.030, with nine wins. Local updates took longer in all 15 cases. Handoff improved at 1,000 groups
for every layout, then slowed on the three-column random keys at 256 Ki through 4 Mi. In the clustered controls,
the three-column batch program took 1.3% less time than fixed/separate, and the single-key program took 1.3% more.

The one-lane run reached 49,283,072 distinct groups on the same binary. Three interleaved single iterations per
arm gave the following medians. Each phase median is calculated independently. Sampled external load averaged
0.19 cores and peaked at 0.33.

| Arm | Local s | Handoff s | Output s | Total wall s | CPU s | Peak query GiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Grouper | 2.955 | 6.574 | 0.466 | 9.993 | 9.988 | 7.56 |
| Fixed/separate | 2.466 | 5.534 | 0.468 | 8.443 | 8.440 | 6.82 |
| Batch/direct | 2.736 | 6.079 | 0.627 | 9.443 | 9.440 | 7.04 |

A separate `perf` capture on the same binary sampled user-space cycles at 499 Hz for ten measured iterations
per arm. Saved return addresses distinguished the measured call from fixture construction and the oracle. The
table gives sampled cycles per input row for the calls to Consume, Partition and MergePartition. Time spent
releasing parts or producing final output is outside these three calls.

| Random key and target | Arm | Local Consume | Producer Partition | Lane MergePartition |
| --- | --- | ---: | ---: | ---: |
| BIGINT, 256 Ki | Fixed/separate | 135.9 | 19.1 | 92.0 |
| BIGINT, 256 Ki | Batch/direct | 152.1 | 10.3 | 107.8 |
| BIGINT/INT/BOOL, 4 Mi | Fixed/separate | 294.6 | 64.8 | 376.7 |
| BIGINT/INT/BOOL, 4 Mi | Batch/direct | 329.0 | 34.8 | 530.7 |

For the three-column case, the producer saved 30.0 cycles per input row while the destination lane spent
154.0 more. The direct `ColumnKeyTable::MergeStored` loop accounted for 108.9 cycles per row exclusive
of callees. Samples clustered at the call site that reads the selected source group's saved hash, locates
the destination ID scratch and calls `Probe`. Within the lane, `ColumnKeyTable::Find` rose from 86.8 to
112.7 cycles per row. The three aggregate `MergeRange` functions together rose from 112.3 to 125.0.
For the single BIGINT key, SUM and MAX local updates together rose from 42.8 to 50.2 cycles per row,
and the direct packed-key merge loop took 17.0 cycles per row exclusive of callees.

The `bench-smoke` tests run every registered benchmark once at its full size (`--benchmark_dry_run`).
CTest runs the local grouping layouts in one shard and the rest of the catalog in a second. A shared resource lock
limits peak memory by allowing one shard at a time. Each shard retains its correctness checks and 300-second timeout.

- On every PR, the `macos-release` CI job runs both shards with `pixi run release`.
- Nightly, `static-test` runs both shards.
- The nightly `static-cold` jobs run `pixi run bench --benchmark_dry_run=true` on all three static targets.

`build/static` is shared with `pixi run static` and `static-test`. Every new commit relinks `antb1` and
`antb1-bench-micro` with ThinLTO, and a `static-test` run after it relinks its 20 test executables too. Never run two
of these tasks at the same time.

## ClickBench runs

`antb1 bench` runs a query file and writes the result JSON of [ClickBench](https://github.com/ClickHouse/ClickBench):

```bash
antb1 bench --queries queries.sql --table hits=/data/hits_0.parquet --clickbench --tries 3 --out result.json
```

- `--queries FILE`: one query per line; blank lines are skipped. Query `Qn` is the n-th non-blank line, counted from
  0 as ClickBench does.
- `--table NAME=PATH[,PATH|GLOB]`, `--clickbench` and `--column-type` work as for `antb1 query`.
- `--tries N` (default 3) runs of every query; `--out FILE` (`-` for stdout) the JSON.
- `--threads N` (default: the hardware threads) threads that run the row groups of every query, as for
  `antb1 query`; the JSON records it.
- `--batch-size N` sets the maximum rows per execution batch, from 1 through 1,048,576 (default: 65,536).
  The JSON records it.
- `--memory-limit SIZE` (default: 80% of physical memory) as for `antb1 query`; the JSON records it in bytes.
- `--join-order cost|dpccp|dphyp|greedy` selects the same search as for `antb1 query`. The default `cost`
  and explicit `dphyp` search eligible joins after unnesting. Use `dpccp` to compare with the previous
  binder search. If DPhyp hits a limit or cannot prove a safe order, the
  planner replans the whole statement once with `dpccp` ([ADR 0044](adr/0044-dphyp-join-order.md)).
- `--plan-stats` adds [per-try planner and execution measurements](#comparing-join-orders) to the JSON.
- `--join-search-details` requires `--plan-stats` and adds [join search decisions](#diagnosing-join-search)
  for each try.
- `--machine TEXT` describes the machine (default: operating system, architecture and CPU count of the host);
  `--git-sha SHA` records another commit than the one built into the binary.
- `--drop-caches` (Linux) drops the page cache before the first run of every query, with
  `sudo -n sh -c 'sync && echo 3 > /proc/sys/vm/drop_caches'`; without it the runs are lukewarm.
- The allocator: on Linux `antb1` runs with `MIMALLOC_PURGE_DELAY=-1` unless it is set (ADR 0017), so freed memory
  stays with the process between runs. Set it (e.g. to `1000`) to measure with mimalloc's default.

Each run times `Session::Execute` (parse, bind, optimize and execute, without printing the result). `load_time` is the
time to register the tables (reading the Parquet footers) and `data_size` the sum of their Parquet file sizes. A
query that fails gets `null` for every run and is listed in `antb1.failed` with its error kind. Progress goes to
stderr: one line per query with its number and timings, or its error kind; never query text or results.

To see where one query's time goes, run it with `antb1 explain --analyze` (same `--table`, `--clickbench`,
`--threads`, `--batch-size` and `--memory-limit`): every physical operator with its rows, times, part waits and merge phases
([sql-subset.md](sql-subset.md#explain---analyze), [ADR 0015](adr/0015-query-profiles.md)). `--format json` is for
scripts. The plan text shows column names and the query's constants: keep it out of anything committed for
ClickBench queries.

Static glibc has no vDSO, so in the static binary every clock read is a system call:

- **A profile** costs up to about 4% of a query's time on the worst cases measured: many batches, many operators.
- **A default `bench` run** without `--plan-stats` reads the clock 7 times per run of a query, about 2.4 µs
  ([ADR 0033](adr/0033-standalone-static-binary.md)).

The JSON (timings shortened):

```json
{
  "system": "antb1",
  "date": "2026-10-25",
  "machine": "Linux x86_64, 128 CPUs",
  "cluster_size": 1,
  "proprietary": "no",
  "hardware": "cpu",
  "tuned": "no",
  "tags": ["C++", "column-oriented", "embedded", "stateless"],
  "load_time": 0.004447,
  "data_size": 2241295,
  "concurrent_qps": null,
  "concurrent_error_ratio": null,
  "result": [
    [0.000185, 0.000073, 0.000066],
    [null, null, null]
  ],
  "antb1": {
    "version": "0.1.0",
    "git_sha": "ccb6f988af20eea7a821d0c0520ed3a46b71fda7",
    "compiler": "Clang 23.1.3",
    "arrow": "25.0.0",
    "build_type": "Release",
    "flavor": "static-thinlto",
    "cpu_baseline": "-march=x86-64-v3",
    "cache": "lukewarm",
    "tries": 3,
    "batch_size": 65536,
    "threads": 16,
    "memory_limit": 54975581388,
    "failed": [{"query": 1, "kind": "unsupported"}]
  }
}
```

`flavor` is `static-thinlto` for the standalone binary (the build every number comes from) and `dynamic` for a build
on conda's shared Arrow; `cpu_baseline` is the binary's CPU baseline (`null`: the compiler's default). Without
`--git-sha`, `git_sha` is the commit built into the binary (with `-dirty` for a build with uncommitted changes), so a
copy on a host without the repository still names its commit. `antb1 version --verbose` prints the same facts, plus
Arrow's own build, the SIMD level in use and the allocator's settings.

The `result` timings are plain fixed-point seconds. The exit code is 0 when every query ran or failed as outside the subset
(`parse`, `bind` or `unsupported`); any other failure (`io`, `execution`, `internal`) sets the exit code of the first
such failure, after the JSON is written. An unreadable query file, a table that cannot be registered or a page cache
that cannot be dropped stop the run (exit code 3).

With [runtime knobs](sql-subset.md#runtime-knobs), each query and try reports its evaluations on
stderr. The measured interval includes resolution and execution. Formatting knob diagnostics happens
after the timer stops. A duplicate target or a strict verdict failure ends the run without publishing
partial benchmark JSON. Strict mode preserves an earlier query failure's exit code.

### Comparing runtime knobs

The [probe filter comparison](probe-filter-comparison.md) uses
[`tools/knob_bench.py`](../tools/knob_bench.py) to compare `auto` and `off` on one static package.
It checks each answer against the default run and measures the global switch and each eligible
join separately. Run it on a quiet machine with fixed inputs. Keep its JSON local.

Use the same driver with `--interaction` for the [sharing comparison](sharing-comparison.md).
It measures `shared_subplans` and `probe_row_filter` globally in balanced rounds, checks
retained reads in each configuration and reports how one switch changes the effect of the other.

### Comparing join orders

See the [DPhyp comparison](dphyp-comparison.md) for measurements, limits and the default decision.

Use the same static binary, data, cache conditions, thread count, batch size and memory limit for both modes.
Warm up both, then interleave at least five measured runs per mode, alternating which goes first. For example,
run this command once per arm per round with `mode` set to `dpccp` or `dphyp` and a distinct round number.

```bash
antb1 bench --queries queries.sql --table a=a.parquet --table b=b.parquet \
  --threads 16 --batch-size 65536 --memory-limit 16GiB --tries 1 \
  --join-order "$mode" --plan-stats --out "$mode-$round.json"
```

With `--plan-stats`, `antb1.join_order` records the selected mode. Each `antb1.plan_stats[q][t]` describes
the same query and try as `result[q][t]`. A failed query has `null` in every slot of both arrays.
The extra fields contain no SQL text, plans or results.

| Field | Meaning |
| --- | --- |
| `parse_ns`, `bind_ns`, `execute_ns` | Nanoseconds for parsing, binding plus logical optimization, and physical planning plus execution, respectively |
| `search_ns` | Time inside `bind_ns` spent on the post-unnesting DPhyp pass |
| `peak_memory` | Peak tracked session bytes during the query, including the result |
| `retried` | True if execution used the fallback logical plan after a memory or guarded-build failure |
| `legacy_fallback` | True if the planner discarded a DPhyp attempt and rebound the statement with DPccp |
| `unproved_order` | True if the search could not verify a provisional multi-input order, for example below a nested LIMIT |
| `pairs`, `work`, `entries` | Connected pairs, work including search growth and attempted combinations, and retained memo entries across DPhyp trials |
| `completed`, `changed` | Completed region searches and replacements retained after sharing checks |
| `declined` | Regions skipped before enumeration, including unsupported shapes, protected inputs and lone INNER joins |
| `no_plan` | Searches with no complete legal plan |
| `vertex_limit`, `work_limit`, `memo_limit` | Counts of regions that reached each search limit |

Readers should ignore unknown fields. J10 adds `legacy_fallback` and `unproved_order` to the opt-in
object in every mode. A sharing retry may search the same region twice. Its work counts toward both
trials but only the retained tree contributes to `changed`.

Compare per-query medians. Check `changed`, `legacy_fallback` and `retried` before attributing a speedup
to a new order. On a planning fallback, `changed` is zero and the other DPhyp counters still describe
the attempted search. A tie with a greedy initial order can have `changed = 0` even when the final
plan differs from DPccp. Compare physical plans between modes as well.
To isolate planning overhead, also compare `search_ns` and the rest of `bind_ns`.
Subtract the timers within each attempt before taking medians. A change in the cost
of preparing a region can lower `search_ns` with identical `pairs`, `work` and
`entries`, as in [J17](dphyp-comparison.md#j17-sharing-column-statistics).
The execution retry is independent of the planning fallback. A retry that constructs a DPccp plan
on demand after a memory failure includes its replanning time in `execute_ns`.
Omitting `--join-order` records `cost`. Explicit `dphyp` records its own name with the same search
and counters. The DPhyp counters are zero for `dpccp` and `greedy`. Collect operator rows with a separate
`explain --analyze --format json` run so profiling overhead stays out of these measurements.
Compare a join's `metrics.estimated_rows`, when available, with its `rows`. The estimate covers the
entire join across all parts. Under `PartUnion`, use the per-part `HashJoin` with its accumulated rows.
When `RightJoin` emits the final rows, it owns the estimate instead of its partial probe. Fused operators
that produce aggregate counts directly have no joined-row output to compare. The optional JSON metric
is available in every mode. Text profiles are unchanged.

### Diagnosing join search

To find out why a query used DPccp, collect details in a separate run. Recording decisions and
inspecting unsearched branches adds planning work. Leave `--join-search-details` off for timing comparisons.

```bash
antb1 bench --queries queries.sql --table a=a.parquet --table b=b.parquet \
  --threads 16 --batch-size 65536 --memory-limit 16GiB --tries 1 \
  --join-order dphyp --plan-stats --join-search-details --out decisions.json
```

Each successful `antb1.plan_stats[q][t]` now contains a `join_search_details` object. A failed
query still has `null` for every try. The object contains no SQL text, identifiers, literals or results.
In `dpccp` and `greedy` modes the arrays are empty, counts and times are zero and the
fallback fields and `direct_reason` are `none`.

| Field | Meaning |
| --- | --- |
| `direct_reason` | `limit_barrier` or `aggregate_placement` when the optimizer chooses the DPccp phases with a final order, otherwise `none` |
| `fallback_stage`, `fallback_reason` | Where and why a provisional attempt triggered a DPccp rebind, or `none` for both if it did not |
| `provisional_ns` | Time in the first DPhyp planning attempt, including binding, optimization and search, even if the plan is retained. Zero for a direct decision. |
| `replan_ns` | Time spent planning again with DPccp after a planning fallback |
| `trials` | Number of join search passes, including retries to protect shared aggregates. Counting stops when a pass requests fallback. |
| `regions` | Region decisions and a structural inventory of candidates the search did not visit |
| `barriers` | Joins where the planner stopped descending and other operators where it stopped above at least one join |

Check `direct_reason` first. A direct decision preserves the selected mode (`cost` or `dphyp`). The single DPccp
pass contributes to `bind_ns`. Both `legacy_fallback` and `unproved_order` are false, `search_ns`,
`provisional_ns`, `replan_ns` and `trials` are zero and the arrays are empty.
With [J16](dphyp-comparison.md#j16-binding-once-under-an-outer-limit),
a subquery expression prevents a direct slice decision only if it reaches a FROM list of
three or more inputs. A UNION ALL also needs a literal output in at least one arm to
prevent a direct decision. Count these transitions separately from completed DPhyp searches.

With [J20](dphyp-comparison.md#j20-preserving-aggregate-placement-errors), a checked aggregate
argument above a binary join can select `direct_reason = aggregate_placement`. If a provisional
order remains elsewhere in the statement, the check requests a rebind with
`fallback_stage = placement` and `fallback_reason = aggregate_placement`.
An outer slice can already require the rebind and takes priority. If group-filter
pushdown removes the last provisional join under that slice, the placement check can
still request a rebind after one traversal trial. That trial records the barrier
and skipped regions. The placement reason identifies a possible error. It does
not imply a partial was built.

For a rebind, check `fallback_reason`. A decision such as `overlap_scan_deferred` can precede
region discovery. For a fallback during traversal, find the record with `caused_fallback: true`.
For example, a nested `limit_barrier` above a provisional greedy order can trigger a rebind. A LIMIT
without such an order can stop descent without triggering a rebind.
With `declined_parent`, the parent cannot safely retain a provisional order below it. The
corresponding `declined` region explains why the parent could not be searched. Its path may
start at a projection directly above the join. Since [J18](dphyp-comparison.md#j18-searching-below-a-fixed-inner-join),
a `single_inner` decline can be followed by completed child searches when both inputs are safe.
Look at the child records and the statement's fallback reason to distinguish these outcomes.
An unproved DECIMAL widening can cause `declined_parent` when checking a sibling, or
`unsafe_compute` or `unsafe_residual` when checking the expression in a candidate region.
A deferred key scan during binding and a refusal during unnesting can leave both arrays empty.

Both arrays record the one-based `trial` and the `path` of zero-based child indices from the
pre-search root (`[]`). Compare paths across trials of the same try. Each record has a `reason`,
whether the subtree contains a provisional greedy order (`has_deferred_order`) and whether that
decision caused the fallback (`caused_fallback`). Region records also contain the following fields.

| Region field | Meaning |
| --- | --- |
| `id` | One-based record number within the try |
| `stage`, `outcome` | Where the decision was made and what happened |
| `retained` | True only for a replacement that survived both sharing checks and statement planning |
| `inputs`, `joins`, `hyperedges` | Region and graph sizes, zero where unavailable |
| `pairs`, `work`, `entries`, `search_ns` | Work counters and elapsed nanoseconds for this region |
| `initial_cost`, `best_cost` | Estimated work of the initial order and best complete alternative, `null` where unavailable. Compare orders within one region using the same binary. [Directed join costs](adr/0044-dphyp-join-order.md#j13-directed-join-costs) include live build columns and gathers. |
| `initial_peak_bytes`, `best_peak_bytes` | Estimated peak bytes of overlapping builds and probe windows for the corresponding orders, `null` where unavailable |

A `reason` of `better_memory_fit` means only one order fits the session limit.
`reordered` selects the fitting alternative. `unchanged` keeps a fitting initial tree.
Within either budget class lower work wins and a tie retains the original order.
The [peak estimates](adr/0044-dphyp-join-order.md#j14-overlapping-build-memory) cover one
region. Compare them with the measured session `peak_memory` and `retried` separately.
The estimate precedes final column pruning. For example, an aggregate
[can consume a reordered join directly](dphyp-comparison.md#j15-filtered-inner-joins-and-aggregate-inputs).
Its measured peak can fall even if the estimated cost includes all the columns needed
to restore the previous order.
Without a memory limit, an inner search skips reconstruction if its memo finds no work
saving. In that case `best_cost` is the memo estimate and `best_peak_bytes` is `null`.

An `outcome` of `declined` means the planner skipped enumeration. A completed search is
`unchanged` or `reordered`. Count a `reordered` record with `retained: false` as a discarded
replacement. A search limit gives `exhausted`, and `no_plan` means the search could not construct
a complete legal tree. The inventory distinguishes `blocked` candidates below a barrier from
`unvisited` candidates skipped after an earlier fallback. It records the first join root in each
such branch, looking through aliases and skipping joins already covered by a declined parent.
Neither observation establishes that a local search would be legal or profitable. The inventory
never runs enumeration. Its time counts toward the pass, while each region's `search_ns` covers
only the actual attempt, including extraction and eligibility checks.

### `pixi run bench-clickbench`

`scripts/bench-clickbench.sh` (env `static`):

- **What it runs:** `antb1 bench --clickbench` with 3 runs per query. It builds `antb1` in `build/static`
  (`pixi run static-arrow` first, so network on the first run only), unless `ANTB1_BENCH_BIN` names the binary.
- **What it writes,** into `$ANTB1_BENCH_OUT`:
  - `clickbench.json`;
  - `version.txt`: the `antb1 version --verbose` of the binary that ran, kept with the timings because the JSON does
    not record the allocator or the SIMD level.
- **The data:** the ClickBench files must already be on disk, outside the repository.

| Variable | Default | Meaning |
| --- | --- | --- |
| `ANTB1_DATA_DIR` | `~/.cache/antb1/clickbench` | where the ClickBench files are (a relative path is relative to the repository) |
| `ANTB1_HITS_FILES` | `$ANTB1_DATA_DIR/hits_0.parquet` | the `hits` Parquet files: a path, a glob or a comma-separated list |
| `ANTB1_QUERIES_FILE` | `$ANTB1_DATA_DIR/queries.sql` | ClickBench's DuckDB/Parquet query file |
| `ANTB1_BENCH_TRIES` | `3` | runs of every query |
| `ANTB1_BENCH_COLD` | `auto` | `auto`: cold runs when `sudo -n true` works; `0`: never drop the page cache |
| `ANTB1_BENCH_OUT` | `build/static/bench-results` | the results directory (also for `pixi run bench`); a relative path is a directory inside the default one, so results never land in the work tree. Give every arm or commit its own |
| `ANTB1_BENCH_BIN` | none | absolute path of an `antb1` to run instead of building one: a release binary, a `static.yml` artifact or a campaign arm |
| `ANTB1_BENCH_ANY_BUILD` | `0` | `1`: run a binary that is not the standalone static Release build anyway, with a warning |
| `ANTB1_ARROW_DIR` | `~/.cache/antb1/arrow` | where `static-arrow` keeps the static Arrow prefixes |

**A given binary** (`ANTB1_BENCH_BIN`):

- **Nothing is built,** so once env `static` is installed it needs no network.
- **The path must be absolute.** The script runs the file the path resolves to: started through a symlink of
  another name, `antb1` would skip its allocator restart.
- **The check on every run:**
  - `version --verbose` must name the standalone static Release build (flavor `static-thinlto`). Any other build is
    refused unless `ANTB1_BENCH_ANY_BUILD=1`, which is for a deliberate A/B of builds; the JSON records the flavour.
  - On Linux, `mimalloc purge delay: -1` must show, which means the restart happened. Without it the binary runs
    about 5% slower (ADR 0017). A `MIMALLOC_PURGE_DELAY` you set yourself, or a pool other than mimalloc, is printed
    and accepted.
- **Once per downloaded package,** `pixi run static-check <BIN>` checks it fully: linkage, identity, restart and smoke
  tests. `pixi run static-check antb1-<target>.tar.gz`, with its `SHA256SUMS` (and on Linux its `.debug` tarball)
  next to it, checks the tarball first, as a fresh runner does ([ci.md](ci.md#standalone-static-build)).

It drops the page cache (cold runs, a machine-wide effect) only on Linux when `sudo -n true` works and
`ANTB1_BENCH_COLD` is not `0`; otherwise the JSON records `"cache": "lukewarm"`. The pinned inputs (the ClickBench
data tests download and verify the same files):

| File | Bytes | sha256 | Source |
| --- | --- | --- | --- |
| `hits_0.parquet` | 122446530 | `fa134fe101e68324e0de851146fda69624f5cbb707d387141d1c2a88a219a16d` | <https://datasets.clickhouse.com/hits_compatible/athena_partitioned/hits_0.parquet> |
| `queries.sql` | 8320 | `e84ea26e1ed13a1dc1e46e76ddc9e49ead67a0444cdd5ae92085daad269c5508` | <https://raw.githubusercontent.com/ClickHouse/ClickBench/5a56398c975bfd9f328f544894bcb92533ed134c/duckdb-parquet/queries.sql> |

For the full dataset (100 partitions, about 14.7 GB, host only), point `ANTB1_HITS_FILES` at all of them, for example
`ANTB1_HITS_FILES="$HOME/.cache/antb1/clickbench/full/hits_*.parquet"`.

Never commit ClickBench data, query text, results or result files, and never upload them as CI artifacts
([ADR 0006](adr/0006-test-strategy-and-data-policy.md)); the result JSON holds only timings, so it may be uploaded.

### On a host without the repository or pixi

The package is one file, so a perf host needs only it, the data and a shell.

1. **The binary.** Take a release ([README.md](../README.md#install)), with the target `linux-x86_64`,
   `linux-aarch64` or `darwin-arm64`. The asset names carry no version: `releases/download/<tag>` serves a given
   release and `releases/latest/download` the latest stable one. No `gh` is needed:

   ```bash
   t=linux-x86_64
   url=https://github.com/ydb-campus/antb1/releases/download/v0.1.0   # the release to measure
   mkdir -p pkg && (cd pkg && curl -fsSLO "$url/antb1-$t.tar.gz" && curl -fsSLO "$url/SHA256SUMS" &&
     sha256sum --ignore-missing -c SHA256SUMS)   # macOS: shasum -a 256 --ignore-missing -c SHA256SUMS
   tar -xzf "pkg/antb1-$t.tar.gz"
   bin=$(cd antb1-*-"$t" && pwd)/antb1
   "$bin" version --verbose     # its commit, CPU baseline and "mimalloc purge delay: -1"
   ```

   `SHA256SUMS` proves the download intact, and the build provenance proves that `release.yml` built the file from
   the release's tag ([SECURITY.md](../SECURITY.md#verifying-a-release)).

   For a commit of `main` that no release has yet, take its `static.yml` artifact `antb1-<target>` instead, kept 30
   days. A Linux run also has `antb1-<target>-sources`, the sources that go with the package
   ([ADR 0034](adr/0034-licence-and-static-sources.md)); a perf host does not need them. Download it on any machine
   where `gh` is logged in, then unpack it as above:

   ```bash
   run=$(gh run list -R ydb-campus/antb1 -w static.yml -b main -e push -s success -L 1 --json databaseId -q '.[0].databaseId')
   gh run download "$run" -R ydb-campus/antb1 -n antb1-linux-x86_64 -D pkg
   (cd pkg && sha256sum --ignore-missing -c SHA256SUMS)   # macOS: shasum -a 256 --ignore-missing -c SHA256SUMS
   ```

   That `SHA256SUMS` comes from the same run, so it proves the download intact, not who built it. Either way,
   `version --verbose` and the package's BUILDINFO.json name the commit. Fetch with `curl` or `gh`, not a browser:
   macOS quarantines browser downloads.
2. **The data.** Fetch the pinned files of `tools/data/clickbench.lock` at the binary's commit, and check each one's
   size and sha256 before use: a file is kept only when both match. A data directory already checked on another
   host can be copied instead.

   ```bash
   commit=$("$bin" version --verbose | sed -n 's/^commit: //p')
   mkdir -p data
   curl -fsSL --proto '=https' -o clickbench.lock \
     "https://raw.githubusercontent.com/ydb-campus/antb1/${commit%-dirty}/tools/data/clickbench.lock"
   grep -vE '^(#|$)' clickbench.lock | while read -r name sha bytes url; do
     part="data/$name.part"
     if curl -fL --proto '=https' --proto-redir '=https' --retry 5 -o "$part" "$url" &&
       [ "$(wc -c <"$part" | tr -d ' ')" = "$bytes" ] &&
       echo "$sha  $part" | sha256sum -c - >/dev/null; then # macOS: shasum -a 256 -c -
       mv "$part" "data/$name" && echo "data/$name: OK"
     else
       rm -f "$part" && echo "data/$name: FAILED (download, size or sha256): do not use it" >&2
     fi
   done
   ```

3. **The run,** with the settings of `pixi run bench-clickbench`: 3 tries, and cold only where `--drop-caches` may
   drop the machine's page cache. In a container, give `--threads` and `--memory-limit` explicitly: the defaults read
   the host, not the container's limits. On a shared host, run lukewarm.

   ```bash
   "$bin" version --verbose >version.txt
   "$bin" bench --clickbench --queries data/queries.sql --table hits=data/hits_0.parquet --tries 3 \
     --threads 16 --out clickbench.json
   ```

Keep the package, SHA256SUMS, its release tag (or the run id), version.txt and the result JSON together. Only the
timings may be shared; the data, the query text and query results stay on the host.

### The series break of 2026-10-25

Until 2026-10-25 every number came from the dynamic preset `bench`, which has since been removed: Release, `-O3` and
`-Werror` on conda's shared Arrow (GCC, `-O2`), without LTO across antb1 and Arrow. Its micro series stays on
gh-pages as <https://ydb-campus.github.io/antb1/dev/bench/>, no longer extended. The static build's series starts
with this change at <https://ydb-campus.github.io/antb1/dev/bench-static/>. Do not read one series against the other
point by point.

The A/B that decided the move (ADR 0033): with ClickBench on the 100 files, the static binary took 0.822 of the
dynamic build's summed hot time at 1 thread, 0.854 at 16, 0.940 at 64 and 0.950 at 128, with every answer equal.

The micro series' own break, measured on 2026-10-25:

- **Setup:** both micro benchmark binaries built from the same commit, on the two-socket Xeon Gold 6338 host, pinned
  to one NUMA node.
- **Runs:** four runs each in ABBA order behind the host's idle gate, 5 repetitions per run. Every run was clean.
- **Reading the table:** each ratio is the static build's median time over the dynamic one's; below 1 is faster. Run
  to run a benchmark's median moved by 1.1% (the median over benchmarks; at most 5.9%). The geometric mean over the
  38 benchmarks is 0.919.

| Benchmark | static / dynamic |
| --- | --- |
| `BM_ParseSmallAggQuery` | 0.924 |
| `BM_SumInt16_Exact` | 0.690 |
| `BM_SumInt16_ArrowKernel` | 0.878 |
| `BM_NotEqualTrueCount` | 0.571 |
| `BM_Int128AvgAccumulate` | 1.377 (slower) |
| `BM_ScanColumn` | 0.566 |
| `BM_StringFilterAfterScan` | 0.893 |
| `BM_StringFilterInScan` | 0.994 |
| `BM_SortRows` | 1.018 |
| `BM_TopNRows` | 0.982 |
| `BM_JoinTableBuild` `/0`, `/1` | 1.009, 0.982 |
| `BM_JoinTableProbe` `/0`, `/1` | 0.929, 1.012 |
| `BM_GroupInt64` at 1000, 16384, 262144, 1Mi, 4Mi and 16Mi groups | 0.981, 0.974, 0.945, 0.880, 0.842, 0.873 |
| `BM_GroupInt64Int32`, the same counts | 0.953, 0.947, 0.929, 0.885, 0.865, 0.883 |
| `BM_GroupString`, the same counts | 1.011, 1.005, 0.988, 0.930, 0.900, 0.911 |
| `BM_GroupInt64String`, the same counts | 0.985, 0.981, 0.974, 0.954, 0.933, 0.940 |

The Arrow kernels and the scan gain most: Arrow is built with Clang at `-O3` for x86-64-v3, and ThinLTO crosses into
antb1. `BM_Int128AvgAccumulate` is the one clear loss, 1.38 times slower and steady across runs, and needs its own
look. Large group counts gain 6-16%.

## Keyless correlated existence

Generate the synthetic fixtures with `pixi run test -R '^fixtures[.]generate$'`. Run the following statements
individually with `pixi run antb1 explain --analyze --threads 1`, registering
`--table fleet=build/dev/fixtures/star/fleet.parquet` and `--table zones=build/dev/fixtures/star/zones.parquet`.
Pass each statement with `-c` and read `pairs` on the join and `peak_memory` on the `Total` line.

```sql
SELECT COUNT(*) FROM fleet o WHERE o.fl_row < 16
AND EXISTS (SELECT 1 FROM fleet i WHERE i.fl_row < 64 AND i.fl_row > o.fl_row + 100000);

SELECT COUNT(*) FROM fleet o WHERE o.fl_row >= 256 AND o.fl_row < 512
AND EXISTS (SELECT 1 FROM fleet i WHERE i.fl_row < 256 AND i.fl_row < o.fl_row);

SELECT COUNT(*) FROM zones o WHERE EXISTS (SELECT 1 FROM fleet i WHERE o.zn_id > 0);
```

The first statement has no matches. Change the two row bounds to 1,024 to measure the largest case in ADR 0041.
The second statement has a match on the first candidate for each outer row. On macOS with `--memory-limit 1MiB`,
it examined 256 pairs and peaked at about 51 KB. The third measures the outer-only witness. It examined 40 pairs
with `--memory-limit 512KiB`.

## Keyless correlated membership

Use the synthetic `fleet` fixture and the `explain --analyze --threads 1` command above. Add `--memory-limit 1MiB`
and run each statement individually with `-c`.

```sql
SELECT COUNT(*) FROM fleet o WHERE o.fl_row < 16
AND o.fl_row IN (SELECT i.fl_row % 1000 FROM fleet i WHERE i.fl_row < 64 AND i.fl_row > o.fl_row + 100000);

SELECT COUNT(*) FROM fleet o WHERE o.fl_row < 16
AND o.fl_row NOT IN (SELECT i.fl_row FROM fleet i WHERE i.fl_row < 64 AND i.fl_row > o.fl_row + 100000);
```

Both statements have empty sets for all outer bindings. The IN case has a deferred selected expression, so both
statements use candidate pairs. On macOS, the first run checked 1,024 pairs and used about 78 KB for IN and 82 KB
for NOT IN. With both bounds raised to 1,024, each checked 1,048,576 pairs, with respective peaks of 143 KB and
152 KB. Median query time over five measured runs was 82 ms for IN and 115 ms for NOT IN at the larger size.

## Keyed correlated membership marks

Generate the synthetic `fleet` fixture with `pixi run test -R '^fixtures[.]generate$'`. Run this statement with
`pixi run antb1 explain --analyze --threads 1 --table fleet=build/dev/fixtures/star/fleet.parquet -c` and the SQL
as one argument.

```sql
SELECT COUNT(*) FROM fleet o WHERE o.fl_row < 7488 AND
  (o.fl_available IN (SELECT i.fl_available FROM fleet i WHERE i.fl_model = o.fl_model AND i.fl_row < 7488)
   OR o.fl_row < 0);
```

On macOS the grouped mark visited 7,488 candidate pairs for 7,488 probe rows. The median of five measured Debug
runs was 11.58 ms and the tracked peak was 2.46 MB. Read `pairs` on the grouped lookup and `peak_memory` on the
`Total` line. The logical and physical audit against `7af6353b` found no changes among 1,384 previously plannable
membership queries.

The following case checks the empty-probe shortcut with the same fixture and command.

```sql
SELECT COUNT(*) FROM (SELECT CAST(fl_row * 10000 AS SMALLINT) AS y FROM fleet LIMIT 0) o
WHERE o.y IN (SELECT i.fl_row FROM fleet i WHERE i.fl_zone = o.y) OR o.y = 0;
```

With `--memory-limit 8MiB`, the five-run median fell from 4.80 ms at `d304a73b` to 1.06 ms. Tracked peak
memory fell from 2.53 MB to 66.44 KB. At `--memory-limit 1MiB`, the earlier plan fails and the new plan
returns zero.

## Residual correlated membership marks

Generate the synthetic fixtures with `pixi run test -R '^fixtures[.]generate$'`. Use
`pixi run antb1 explain --analyze --threads 1 --memory-limit 8MiB` and register
`--table trips=build/dev/fixtures/star/trips.parquet` and `--table fleet=build/dev/fixtures/star/fleet.parquet`.

```sql
SELECT COUNT(*) FROM trips o WHERE o.tr_row >= 1024 AND o.tr_row < 2048
AND (o.tr_dropoff IN (
  SELECT i.fl_row FROM fleet i WHERE i.fl_row < 1024 AND i.fl_row > o.tr_row
) OR o.tr_row < 0);
```

Every binding is empty after correlation. The set item is known to be non-NULL, so only the 60 NULL probes enter
the NULL lookup. It examined 61,440 pairs on macOS, down from 1,048,576 without the probe restriction. The five-run
Debug median was 7.66 ms and tracked peak memory was 213.70 KB. Setting the upper probe bound to 1,040 and the
set's row bound to 64 reduced the NULL lookup to 64 pairs, the median to 1.85 ms, and the peak to 41.69 KB.

The plan audit against the #452 merge found zero changes among 1,402 previously plannable membership queries.

The following case uses an outer-only predicate. Register `--table edge=build/dev/fixtures/edge.parquet` as well.
The independent lookup visited no candidate pairs and used 327.18 KB.

```sql
SELECT o.id, CASE WHEN o.id IN (SELECT i.fl_row FROM fleet i WHERE o.id >= 0)
                  THEN 1 ELSE 0 END
FROM edge o;
```

## Membership marks over grouped sets

Generate the synthetic fixtures with `pixi run test -R '^fixtures[.]generate$'`. Save the query as
`grouped-mark.sql` and profile it with the one-thread Debug CLI.

```sh
pixi run antb1 explain --analyze --threads 1 --memory-limit 8MiB -f grouped-mark.sql \
  --table fleet=build/dev/fixtures/star/fleet.parquet
```

```sql
SELECT COUNT(*) FROM fleet o WHERE o.fl_row IN (
  SELECT MIN(i.fl_row) FROM fleet i WHERE i.fl_zone = o.fl_zone
  GROUP BY i.fl_model HAVING COUNT(*) > 0
) OR o.fl_row < 0;
```

The build grouped 72 items across three bindings. The probe and the grouped MIN are proven
non-NULL, so one mark was enough. The plan used 2.27 MB of tracked peak memory. Removing
`GROUP BY i.fl_model` gave a static aggregate with one LEFT join back and 2.25 MB of tracked peak
memory. The integration tests pin a 2,600 KiB limit for a grouped COUNT, a nullable probe with one group
per binding, and the equivalent static aggregate. They also cover an empty probe under 256 KiB.

## Deferred membership projections

Use the same one-thread profiling command with the synthetic `fleet` fixture.

```sql
SELECT COUNT(*)
FROM (SELECT fl_row AS id FROM fleet WHERE fl_row >= 1024 AND fl_row < 2048) o
WHERE o.id IN (
  SELECT COALESCE(i.fl_row, o.id) FROM fleet i WHERE i.fl_row < 1024 AND i.fl_row <= o.id
) OR o.id < 0;
```

The first item is proven non-NULL, so the mark hashes it and visits no candidate pairs. Tracked peak memory
was 89.10 KB, the same as selecting `i.fl_row` directly. To keep the fallback live, use a derived input that
selects `fl_row AS k` and `CASE WHEN fl_row = 0 THEN NULL ELSE fl_row END AS v` from those same build rows.
Selecting `COALESCE(i.v, o.id)` and correlating on `i.k <= o.id` uses one mark and visits 1,024 pairs.
Every probe matches the first candidate because that candidate's `v` is NULL. Reversing the inequality to
`i.k > o.id` gives no match and visits all 1,048,576 pairs. The non-NULL fallback removes the second lookup
in both cases.

If the outer input also supplies `CASE WHEN fl_row = 1024 THEN NULL ELSE fl_row END AS v`, selecting
`COALESCE(i.v, o.v)` with `i.k <= o.id` needs a second lookup. The NULL restrictions leave one candidate
pair for that lookup, down from 1,047,553 pairs before the restrictions.

## Queries derived from TPC-H

Local comparisons use the static build. Their numbers (per-query seconds and their
geometric mean) may be published like the ClickBench timings, but never as TPC-H Benchmark results: no TPC metrics
(QphH, QppH, QthH, $/kQphH), no comparison with official TPC results, the deviations and the machine listed, and next
to them this disclaimer ([ADR 0006](adr/0006-test-strategy-and-data-policy.md)): "This workload is derived from the
TPC-H Benchmark and is not comparable to published TPC-H Benchmark results, as this implementation does not comply
with all requirements of the TPC-H Benchmark."

## CI: `bench.yml`

| Job | Runs on | What it does |
| --- | --- | --- |
| `bench-run (pixi run bench && pixi run bench-clickbench)` | pushes to `main` that touch `src/`, `bench/`, `tools/fixturegen/`, `cmake/`, `CMakeLists.txt`, `CMakePresets.json`, `pixi.toml`, `pixi.lock`, the static and bench scripts or `bench.yml`; pull requests with the `performance` label; manual runs | in env `static`, restores `main`'s static Arrow prefix read-only. On a miss (a key `main` has not built yet), `static-arrow` builds it cold in the job, about 8 minutes, and nothing saves it. Runs the micro benchmarks and, when the ClickBench data is in the CI cache, `bench-clickbench`. The job summary gets the CPU, whether the prefix came from the cache, `version.txt` and the micro table. Uploads `build/static/bench-results` (`micro.json`, `clickbench.json`, `version.txt`: timings and build facts) as the `bench-results` artifact (30 days). Read-only token |
| `bench-publish` | pushes to `main` only | appends `micro.json` to the `googlecpp` series on the `gh-pages` branch (`dev/bench-static`) with benchmark-action/github-action-benchmark, comments on the commit when a benchmark gets 50% slower (alert threshold 150%), never fails. The only job with `contents: write`; one publish at a time |

Points on `dev/bench-static` can come from different runner CPUs (the summary names each one), and two pushes can
publish in the other order when one waits for a cold prefix. Only the `performance` label starts or cancels a run on
a pull request; other labels do neither.

The ClickBench data cache is filled by the data tests on `main`; `bench.yml` only restores it and skips
`bench-clickbench` when it is empty. To compare a change locally, run `pixi run bench` on both commits, each with its
own `ANTB1_BENCH_OUT` (and `--benchmark_repetitions=10` on a noisy machine), then compare the two `micro.json` files.
