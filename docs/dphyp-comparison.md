# Post-unnesting join search comparison

**Keep `cost` on DPccp.** [J10](#j10-primary-search) moves the opt-in cost search after unnesting
and defers partial aggregate placement. It cuts planning time on dense joins and reduces work on
selective existence tests. Many analytical statements still need a second bind, and moving a MARK
or ONE-ROW join earlier can slow execution even when the intermediate result is smaller.

## J9 second search

[ADR 0044, J9](adr/0044-dphyp-join-order.md) adds an opt-in second search. Both arms start with the
binder's cost plan. `dpccp` stops there for join enumeration and `dphyp` also searches the decorrelated
plan. **Keep the default on DPccp.** Moving a selective existence check before a fan-out pays off on
both machines. The extra pass rarely changes the larger analytical queries and can make a MARK or
ONE-ROW plan slower even when it correctly predicts fewer intermediate rows.

## Method

The initial comparison uses J9 standalone static builds on top of `ec09e125` and the
[benchmark counters](benchmarks.md#comparing-join-orders). On each machine the two modes use the same
binary and local Parquet files. Use a warm page cache, batches of 65,536, the default build ratio and
`bench --plan-stats --tries 1`. Run one warm-up pair and five measured pairs per query, alternating
which mode runs first. Use a fresh invocation per query except for the single-table control, where a
pair covers the whole file. Run result checks and operator profiles separately from timing.

| Host | Engine threads | Tracked memory limit |
| --- | ---: | ---: |
| Apple M4 Pro, 48 GiB, macOS 26.7.3 | 4 | 4 GiB |
| Dual Xeon Gold 6338, 1 TiB, Ubuntu 20.04, CPUs 0–15 and memory on node 0 | 16 | 16 GiB |

The Linux host was shared. Verification ran on separate cores on the other NUMA node during part of
the run. Small differences on unchanged plans give a sense of the noise. Each ratio is the geometric
mean of per-query medians for DPhyp divided by the corresponding DPccp medians. Lower is better.
Bind includes logical optimization. Execution includes physical planning and draining the result.
Total is the timed session call, excluding process startup and catalog registration. Peak measures
bytes charged to the session, including the result. Search and change counts are numbers of queries
with at least one completed search and at least one retained replacement, respectively.

## Original synthetic cases

Generate each table with DuckDB using the expression below and Parquet row groups of 65,536.
Use 100,000 rows for `actors` and `everyone`, 4,000,000 for `events`, 1,000 for `few` and 64 for `tiny`.

```sql
SELECT i % 100000 AS k, i AS v FROM range(100000) t(i)
```

Cases 1–4 count rows from `actors a JOIN events b ON b.k = a.k`, filtered by correlated `EXISTS` or
`NOT EXISTS` on `d.k = a.k` against `few` or `everyone`. Cases 5–6 project a scalar over that same
fan-out in a derived table and count its non-NULL results. SINGLE looks up the count grouped by
`few.k` for `a.k`. ONE-ROW uses the global count of `few`. Cases 7–10 count a star of aliases of
`tiny` joined on the first alias's key. Equality inference makes the graph dense. Case 11 inserts
`LEFT JOIN few d ON a.k = d.k` before the fan-out. Case 12 adds `OR a.k = 9` to case 1 to require a mark.

Both machines completed 11 searches and changed seven plans. The table shows median execution in ms
and peak memory in decimal MB. Arrows run from DPccp to DPhyp.

| Case | Mac ms | Linux ms | Mac MB | Linux MB |
| --- | ---: | ---: | ---: | ---: |
| 1 · SEMI, few | 10.37 → 4.86 | 54.63 → 34.90 | 7.67 → 5.36 | 23.63 → 20.73 |
| 2 · SEMI, everyone | 12.12 → 11.33 | 65.26 → 58.97 | 18.20 → 14.39 | 60.24 → 43.90 |
| 3 · ANTI, few | 13.30 → 10.98 | 58.64 → 56.92 | 16.52 → 15.60 | 54.37 → 51.48 |
| 4 · ANTI, everyone | 13.29 → 2.22 | 68.37 → 24.69 | 18.72 → 4.81 | 57.64 → 5.34 |
| 5 · SINGLE | 21.54 → 18.34 | 77.49 → 62.32 | 24.96 → 19.40 | 73.30 → 55.74 |
| 6 · ONE-ROW | 10.29 → 12.77 | 46.21 → 49.53 | 14.91 → 17.29 | 47.55 → 51.51 |
| 11 · LEFT | 17.01 → 17.33 | 55.29 → 53.28 | 17.30 → 17.30 | 54.68 → 52.56 |
| 12 · MARK | 11.77 → 25.58 | 57.15 → 74.00 | 18.21 → 15.51 | 56.65 → 51.46 |

Separate Mac profiles sum rows across both joins, before the final aggregate. In case 1 the old
estimate was 8,000,000 and the run emitted 93,383. Runtime filtering can already remove much of the
fan-out. DPhyp predicted and emitted 41,000. Each order built once on the left and once on the right,
but the rows entering hash builds fell from 101,000 to 2,000. Case 4 switched from one left and one
right build to two right builds. Estimated and actual output fell from 8,000,000 and 4,000,000,
respectively, to zero. Cases 5, 6 and 12 all went from 8,000,000 to 4,100,000 estimated and actual
rows. The differing runtimes show why the cost model needs to account for the work of carrying scalar
or mark values through the next join.

| Inputs | Pairs | Work | Memo entries | Mac bind ms | Linux bind ms | DPhyp pass ms, Mac / Linux |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 6 | 301 | 966 | 63 | 0.22 → 0.29 | 0.83 → 1.26 | 0.06 / 0.26 |
| 10 | 28,501 | 86,526 | 1,023 | 3.09 → 4.29 | 10.23 → 15.21 | 1.34 / 5.17 |
| 12 | 261,625 | 788,970 | 4,095 | 25.84 → 34.05 | 49.48 → 74.61 | 7.93 / 24.51 |
| 13 | 0 | 0 | 0 | 0.23 → 0.22 | 1.29 → 1.12 | 0.01 / 0.04 |

Keep the provisional limits of 12 inputs, 1,000,000 work units and 65,536 memo entries. The dense
12-input case completes within the work bound and already costs more to plan than to execute. The
13-input case keeps the binder tree before allocating a memo. Tests with smaller work and memo caps
verify that exhaustion discards the entire partial search.

## Analytical coverage and calibration

The first set is derived from TPC-H. This workload is derived from the TPC-H Benchmark and is not
comparable to published TPC-H Benchmark results, as this implementation does not comply with all
requirements of the TPC-H Benchmark.

The second set is derived from TPC-DS. This workload is derived from the TPC-DS Benchmark and is not
comparable to published TPC-DS Benchmark results, as this implementation does not comply with all
requirements of the TPC-DS Benchmark.

Use the repository's DuckDB-generated SQL and local Parquet data. These are isolated single-user
runs with a warm cache, fixed settings, no refresh or throughput streams and no audit. The Linux
SF100 sample of the second set covers queries 13, 34, 48, 71, 73 and 91 selected from a pilot for
search activity. It cannot characterize all 99 queries at that scale. The single-table control uses
the 43 cached ClickBench queries on `hits_0`.

| Host and set | Successful | Searched | Changed | Bind | Execution | Total | Peak |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Mac synthetic | 12 | 11 | 7 | 1.264 | 0.853 | 0.896 | 0.828 |
| Linux synthetic | 12 | 11 | 7 | 1.299 | 0.885 | 0.917 | 0.765 |
| Mac first SF0.1 | 22 | 2 | 0 | 1.053 | 1.004 | 1.007 | 1.000 |
| Linux first SF100 | 22 | 2 | 0 | 1.099 | 0.998 | 0.999 | 1.000 |
| Mac second SF1 | 99 | 3 | 1 | 1.029 | 1.000 | 1.001 | 1.001 |
| Linux second SF1 | 99 | 3 | 1 | 1.029 | 0.993 | 0.996 | 0.998 |
| Linux second SF100 sample | 6 | 4 | 0 | 1.561 | 0.993 | 1.000 | 1.005 |
| Mac single-table control | 43 | 0 | 0 | 1.021 | 0.998 | — | 1.002 |

Both modes completed every timed query at the stated budgets. No comparison in the synthetic or
analytical sets exceeded both 10% and 50 ms of execution slowdown. No timed query in those sets used
the logical retry. The SF1 runs hit the vertex cap three times each. The single-table control measured
timing and memory only.

The two modes returned byte-identical JSON in 133 comparisons on the Mac and 139 on Linux, covering
every synthetic and analytical case in the table. The SQL logic tests repeat join and subquery cases
in serial and parallel against the same expectations. Both modes also matched DuckDB on 2,000
generated queries with seed 7. A CLI test checks the error class and span of an unsupported nested
query. Separate plan and engine tests cover evaluation errors, guarded builds and retry behavior.

A pilot identified a build-side regression on query 12 of the first set at SF100 on Linux. A single
INNER join has no alternative grouping, but repricing its two inputs from individual filter estimates
reversed the build. Median execution rose from 2.03 to 5.29 s and tracked peak from 209 MB to 7,887 MB.
J9 now keeps the binder decision for this shape. The same five-pair comparison then took
2.23 s and 2.22 s with peaks of 210 MB and 209 MB. Multiple joins and directed joins remain eligible.

Across the six SF100 sample queries the median of the per-query bind times rose from 16.6 ms to 28.3 ms,
including a median 11.5 ms in the extra pass. The search retained all six plans. At SF1 only query 91
changed. Execution rose from 47.2 ms to 52.4 ms on the Mac and from 71.6 ms to 78.3 ms on Linux.
Its Linux peak increased from 2.27 MB to 3.16 MB. Check the counters before interpreting the ratios.

A separate Mac sweep of the 12 original cases at 1, 2, 4, 8, 12, 16, 20, 24 and 32 MiB found no new
out-of-memory failures. Some cases failed in both modes below 8 MiB. A session regression test also
forces a wide preserved build past 2 MiB and checks that retrying the initial order returns every row.

Keep the review thresholds in ADR 0044 for the next comparison. A suite-wide execution ratio of 1.03
and the individual 10% plus 50 ms slowdown check are useful screens, but passing them on mostly
unchanged plans would be weak evidence for promotion. Repeat the comparison when the initial binder
tree and aggregate placement change. Include MARK and ONE-ROW and check memory at matching limits before
changing the default.

## J10 primary search

J10 starts from `cee29488` and uses the same [method](#method), hosts, data, settings and cases as J9.
Only `dphyp` starts with a greedy multi-input order and delays partial aggregation until after search.
A tie keeps that order. The `changed` counter measures replacements of the initial order within a
mode. Physical plans can therefore differ between modes even with zero replacements.
A planning fallback discards every winner in the statement and calls DPccp once. A query that
completed a search in another branch before the fallback contributes to both counts.

### Calibration

In the first Linux run at SF100, query 13 of the first set slowed from 3.72 to 7.14 seconds.
Pruning had discarded the right input's filtered row estimate. Deferred aggregate placement compared
the unfiltered count with the filtered join output and rejected a useful partial aggregate.
Preserving estimates across column pruning restores the partial and the original build side.
In the five-pair rerun the medians were 3.99 s and 4.00 s. Tracked peak was 1,403 MB and 1,402 MB,
respectively. The full 22-query rerun had no slowdowns exceeding both 10% and 50 ms.

### Performance by workload

The two analytical sets and the six-query SF100 sample are defined in
[Analytical coverage and calibration](#analytical-coverage-and-calibration). The ratios use the
geometric mean of per-query medians. A ratio below one favors DPhyp. Replans count statements
that fell back to the binder's cost search before execution.

| Host and set | Successful | Searched | Changed | Replans | Bind | Execution | Total | Peak |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Mac synthetic | 12 | 11 | 7 | 1 | 1.037 | 0.843 | 0.783 | 1.009 |
| Linux synthetic | 12 | 11 | 7 | 1 | 1.171 | 0.887 | 0.877 | 0.937 |
| Mac first SF0.1 | 22 | 3 | 0 | 10 | 1.121 | 0.997 | 1.002 | 1.000 |
| Linux first SF100 | 22 | 3 | 0 | 10 | 1.190 | 0.999 | 1.000 | 1.000 |
| Mac second SF1 | 99 | 3 | 2 | 88 | 1.079 | 0.997 | 1.002 | 1.004 |
| Linux second SF1 | 99 | 3 | 2 | 88 | 1.101 | 1.001 | 1.006 | 1.003 |
| Linux second SF100 sample | 6 | 3 | 1 | 3 | 1.332 | 1.013 | 1.017 | 1.002 |
| Mac single-table control | 43 | 0 | 0 | 0 | 1.028 | 1.001 | — | 1.001 |

All timed queries succeeded without an execution retry at the stated budgets. The single-table
control measured timing and memory only. Neither host had an execution slowdown above both 10%
and 50 ms in the final five-pair run. In the first Linux SF1 run, queries 44, 59 and 61 crossed
that threshold. All three had already switched back to DPccp before execution. On repetition their
medians went from 639 to 617, 339 to 341 and 236 to 241 ms respectively.

In the 99-query set, each host replanned 86 statements because the initial order could not be
verified and two because of the vertex limit. Only queries 13 and 91 retained a DPhyp replacement.
At SF1 query 91 took 48.1 → 51.5 ms on the Mac and 70.9 → 78.7 ms on Linux. At SF100 it was
the only replacement in the sample and took 137.3 → 147.9 ms. In contrast, the 22-query set kept
the initial orders for all three completed searches and replanned ten statements.

### Synthetic join costs

Arrows run from DPccp to DPhyp for the [original cases](#original-synthetic-cases).
Times are median execution in milliseconds. Peak is tracked memory in decimal MB.

| Case | Mac ms | Linux ms | Mac MB | Linux MB |
| --- | ---: | ---: | ---: | ---: |
| 1 · SEMI, few | 10.56 → 5.21 | 43.35 → 27.37 | 7.67 → 5.36 | 23.53 → 21.21 |
| 2 · SEMI, everyone | 12.32 → 11.50 | 56.54 → 54.00 | 17.68 → 14.39 | 57.10 → 45.49 |
| 3 · ANTI, few | 13.54 → 11.39 | 49.21 → 49.24 | 16.52 → 16.64 | 57.01 → 48.60 |
| 4 · ANTI, everyone | 13.59 → 2.44 | 56.68 → 21.36 | 18.72 → 4.81 | 57.64 → 5.34 |
| 5 · SINGLE | 21.91 → 19.27 | 66.10 → 53.91 | 24.96 → 19.40 | 72.77 → 62.58 |
| 6 · ONE-ROW | 10.60 → 12.79 | 39.95 → 39.95 | 14.91 → 17.29 | 43.85 → 52.56 |
| 11 · LEFT | 17.71 → 17.44 | 48.16 → 47.77 | 17.30 → 17.30 | 55.20 → 51.02 |
| 12 · MARK | 12.22 → 25.53 | 48.05 → 62.51 | 17.74 → 15.53 | 56.72 → 51.52 |

The Mac profiles reproduce J9's intermediate counts. In case 1 the estimated join outputs fell from
8,000,000 to 41,000 rows, the observed outputs from 93,383 to 41,000, and the hash build inputs
from 101,000 to 2,000. Each order built once on each side. In case 4 two right builds replaced one
left and one right build, eliminating 4,000,000 output rows. SINGLE, ONE-ROW and MARK all reduced
both estimated and observed intermediate rows from 8,000,000 to 4,100,000. Only SINGLE consistently
improved execution. A smaller output can still cost more to carry through the next join.

### Dense joins and memory

The memo sizes and work bounds are unchanged from J9. The 12-input search visits 261,625 pairs,
uses 788,970 work units and retains 4,095 entries. At 13 inputs the planner stops before allocating
a memo and rebinds once. Bind time includes the entire planning fallback.

| Inputs | Mac bind ms | Linux bind ms | DPhyp pass ms, Mac / Linux |
| ---: | ---: | ---: | ---: |
| 6 | 0.22 → 0.23 | 0.98 → 0.95 | 0.06 / 0.28 |
| 10 | 3.04 → 1.59 | 9.83 → 8.56 | 1.39 / 7.64 |
| 12 | 26.08 → 8.49 | 47.04 → 33.27 | 8.26 / 32.16 |
| 13 | 0.24 → 0.34 | 1.17 → 1.42 | 0.01 / 0.04 |

On ties, cases 7–9 kept the greedy order. Identical join counts and work estimates hid a difference
in simultaneously live builds. With 12 aliases the Mac peak rose from 19 to 46 kB. In the first sweep,
the 10- and 12-input queries failed only under DPhyp at 24 and 32 KiB. At 40 KiB only the 12-input case
still failed. Retrying the same order would make the same allocations, including when a different
branch supplied the pre-search retry plan.

The session now constructs a DPccp plan on demand for the single memory retry when the saved plan
would still use that initial order. The repeated Mac sweep covered all 12 cases at 24, 32, 40, 48
and 64 KiB and at 1, 2, 4, 8, 12, 16, 20, 24 and 32 MiB. No budget produced a new out-of-memory
failure. Both modes completed every case from 8 MiB. Session tests cover the tie alone, the tie
in one branch of a union with a changed order in another branch, and execution under profiling.
A separate regression forces a partial aggregate in the other branch to exceed the budget.
The single retry then uses the DPccp tree from before that placement.

### Default decision

The final runs pass the execution-time screens in [ADR 0044](adr/0044-dphyp-join-order.md#performance)
and the matched memory sweep. The small number of analytical plans changed, frequent second binds
and the MARK slowdown make this insufficient evidence for promotion. Keep the existing limits and
`cost` default. Before another review, measure how often a cheaper safe initial order can avoid
rebinding, and price the cost of carrying marks and scalar results through a fan-out.
