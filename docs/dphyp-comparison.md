# Post-unnesting join search comparison

**[J21](#j21-making-dphyp-the-default) makes DPhyp the default cost search.**
Use `--join-order dpccp` to restore the previous planner.
[J20](#j20-preserving-aggregate-placement-errors) resolved the D25 overflow
discrepancy on both hosts by preserving the original aggregate placement
decision when it can affect which rows raise errors.

[J10](#j10-primary-search) moves the opt-in cost search after unnesting
and defers partial aggregate placement. It cuts planning time on dense joins and reduces work on
selective existence tests. [J12](#j12-planning-under-an-outermost-limit-or-offset) reduces replans
from 88 to 31 on the 99-query set. [J13](#j13-directed-join-costs) fixes the MARK and ONE-ROW
slowdowns in the original cases. [J14](#j14-overlapping-build-memory) accounts for overlapping
builds and avoids five retries on each host. The number of final memory failures stays the same.
[J15](#j15-filtered-inner-joins-and-aggregate-inputs) restores column pruning under aggregates
and improves estimates on selective inner joins. Binding still costs more on the two SF1
queries that prompted the change.
[J16](#j16-binding-once-under-an-outer-limit) avoids six more replans on the 99-query set.
[J17](#j17-sharing-column-statistics) cuts the cost of planning the three SF1 searches
by reusing the binder's column statistics.
[J18](#j18-searching-below-a-fixed-inner-join) admits two more SF1 searches below
fixed joins and reduces fallbacks from 25 to 23.
[J19](#j19-promotion-assessment) fixes a DECIMAL error exposed by reversing a build
and identifies the [aggregate placement discrepancy](#why-promotion-is-blocked).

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

## J11 eligibility and fallback diagnostics

**Investigate LIMIT and OFFSET first.** On the 99-query set at SF1, 76 of the 88 replans began
at this boundary. Only one candidate in a later branch went unvisited after an earlier fallback.
None of these replans discarded a cheaper order. In this sample, preserving winners from
independent branches would save no completed replacements. The next experiment should test
whether the binder can recognize an unavoidable barrier early enough to plan only once.
Allowing search below LIMIT would require a separate proof that the rewrite preserves which
rows and errors are observable.

### Reading the evidence

J11 adds [per-try diagnostics](benchmarks.md#diagnosing-join-search) to J10 at `d17b9936`.
The [method and machines](#method) and [workload definitions](#analytical-coverage-and-calibration)
apply here. Each trace run uses one ordinary attempt followed by three detailed attempts.
The driver checks the ordinary counters against each trace and requires identical decisions
across the three tries. It also checks that region totals reproduce the statement's work,
pairs, entries, completions, declines and retained replacements.

The first set is derived from TPC-H. This workload is derived from the TPC-H Benchmark and is not
comparable to published TPC-H Benchmark results, as this implementation does not comply with all
requirements of the TPC-H Benchmark.

The second set is derived from TPC-DS. This workload is derived from the TPC-DS Benchmark and is not
comparable to published TPC-DS Benchmark results, as this implementation does not comply with all
requirements of the TPC-DS Benchmark.

### Coverage and missed searches

The first four numeric columns count statements. The last three count events. A blocked candidate
is the first join root below a barrier in a branch. An unvisited candidate is a root in a later
branch after planning has already requested fallback. Both are structural observations. Neither
establishes that a separate search could legally replace the order. Lost counts cheaper orders
discarded by sharing retries or by statement replanning.

| Host and set | Queries | Searched | Changed | Replanned | Blocked | Unvisited | Lost |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Mac synthetic | 12 | 11 | 7 | 1 | 0 | 0 | 0 |
| Linux synthetic | 12 | 11 | 7 | 1 | 0 | 0 | 0 |
| Mac first SF0.1 | 22 | 3 | 0 | 10 | 15 | 0 | 0 |
| Linux first SF100 | 22 | 3 | 0 | 10 | 15 | 0 | 0 |
| Mac second SF1 | 99 | 3 | 2 | 88 | 131 | 1 | 0 |
| Linux second SF1 | 99 | 3 | 2 | 88 | 131 | 1 | 0 |
| Linux second SF100 sample | 6 | 3 | 1 | 3 | 5 | 0 | 0 |
| Mac single-table control | 43 | 0 | 0 | 0 | 0 | 0 | 0 |

### Why statements fell back

Each replanned statement contributes to one cause. The blocked and unvisited columns count
candidates in those statements only, so they omit barriers that kept the original order.
The counts below apply to each host unless indicated. The first set used SF0.1 on Mac and SF100
on Linux. Both hosts used the same second SF1 set. The six-query sample ran on Linux alone.

| Set | First cause | Replans | Blocked | Unvisited |
| --- | --- | ---: | ---: | ---: |
| Synthetic | `vertex_limit` | 1 | 0 | 0 |
| First | `limit_barrier` | 5 | 5 | 0 |
| First | `unsafe_compute` | 3 | 3 | 0 |
| First | `overflow_sensitive_aggregate` | 1 | 1 | 0 |
| First | `unsafe_filter` | 1 | 1 | 0 |
| Second SF1 | `limit_barrier` | 76 | 100 | 0 |
| Second SF1 | `declined_parent` | 4 | 7 | 0 |
| Second SF1 | `unsafe_compute` | 2 | 2 | 0 |
| Second SF1 | `vertex_limit` | 2 | 0 | 1 |
| Second SF1 | `overlap_scan_deferred` | 1 | 0 | 0 |
| Second SF1 | `scalar_barrier` | 1 | 8 | 0 |
| Second SF1 | `set_operation_barrier` | 1 | 3 | 0 |
| Second SF1 | `unsafe_filter` | 1 | 1 | 0 |
| Linux second SF100 sample | `declined_parent` | 3 | 5 | 0 |

The diagnostic times sum per-query medians in milliseconds over replanned statements.
Discarded time covers the provisional bind and optimization, including diagnostic work. Replan
time covers the DPccp fallback. The last two columns give the portions attributable to LIMIT.

| Host and set | Replans | Discarded ms | Replan ms | LIMIT discarded ms | LIMIT replan ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| Mac synthetic | 1 | 0.10 | 0.08 | — | — |
| Linux synthetic | 1 | 0.80 | 0.66 | — | — |
| Mac first SF0.1 | 10 | 5.41 | 2.13 | 2.51 | 1.26 |
| Linux first SF100 | 10 | 176.82 | 47.19 | 94.06 | 33.50 |
| Mac second SF1 | 88 | 328.27 | 205.40 | 279.20 | 173.46 |
| Linux second SF1 | 88 | 1116.56 | 687.26 | 950.69 | 584.50 |
| Linux second SF100 sample | 3 | 42.44 | 1.66 | — | — |

In the second SF1 set, `LIMIT` accounted for 85% of the discarded planning time on each host.
It stopped traversal in 83 statements. Seven kept a safe initial order.
The other 76 had an unverified greedy order below the barrier. A limit can change which rows reach
a consumer if a different plan changes the order of tied rows. The trace identifies the first
failed proof. It cannot say which additional restrictions would apply under that boundary.

For three of the four `declined_parent` cases, the parent was a lone INNER with no alternative
association. The other had a set operation as an input. An unverified descendant could affect
the parent's build side in all four cases. A separate `overlap_scan_deferred` replan occurred
during binding, before region discovery. Increasing the vertex limit alone would address at
most two of the 88 first causes.

### Query-level diagnosis

Queries with identical counts and fallback reasons share a row. Each count applies to **one**
query in the row. A dash means no statement fallback. The query numbers refer to the workload
definitions above. Attempted counts regions considered, including declines and exhausted searches.
Retained counts cheaper orders kept after sharing checks. All replacements in this table survived
planning. The 43 single-table control queries had zero region attempts and zero barriers.

| Set | Query numbers | Fallback reason | Attempted | Declined | Completed | Retained | Blocked | Unvisited |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Synthetic | 1–6, 12 | — | 1 | 0 | 1 | 1 | 0 | 0 |
| Synthetic | 7–9, 11 | — | 1 | 0 | 1 | 0 | 0 | 0 |
| Synthetic | 10 | `vertex_limit` | 1 | 0 | 0 | 0 | 0 | 0 |
| First | 1, 6 | — | 0 | 0 | 0 | 0 | 0 | 0 |
| First | 2, 3, 10, 18, 21 | `limit_barrier` | 0 | 0 | 0 | 0 | 1 | 0 |
| First | 4, 13, 16 | — | 1 | 0 | 1 | 0 | 0 | 0 |
| First | 5, 7, 8 | `unsafe_compute` | 0 | 0 | 0 | 0 | 1 | 0 |
| First | 9 | `overflow_sensitive_aggregate` | 0 | 0 | 0 | 0 | 1 | 0 |
| First | 11 | `unsafe_filter` | 0 | 0 | 0 | 0 | 1 | 0 |
| First | 12, 15 | — | 1 | 1 | 0 | 0 | 0 | 0 |
| First | 14, 17, 19, 22 | — | 0 | 0 | 0 | 0 | 1 | 0 |
| First | 20 | — | 1 | 1 | 0 | 0 | 1 | 0 |
| Second SF1 | 1, 3, 4, 6–8, 10–12, 15–22, 25, 26, 29, 30, 32, 35, 37, 40, 42–47, 50, 52–55, 57–59, 61–63, 65, 67–70, 72, 74, 75, 79, 81–86, 89, 92, 94–96, 99 | `limit_barrier` | 0 | 0 | 0 | 0 | 1 | 0 |
| Second SF1 | 2, 28, 41, 51, 78, 93, 97 | — | 0 | 0 | 0 | 0 | 1 | 0 |
| Second SF1 | 5, 14, 27, 33, 36, 38, 56, 60, 76, 77, 80 | `limit_barrier` | 0 | 0 | 0 | 0 | 3 | 0 |
| Second SF1 | 9 | `vertex_limit` | 1 | 0 | 0 | 0 | 0 | 0 |
| Second SF1 | 13, 91 | — | 1 | 0 | 1 | 1 | 0 | 0 |
| Second SF1 | 23, 66 | `limit_barrier` | 0 | 0 | 0 | 0 | 2 | 0 |
| Second SF1 | 24 | `unsafe_filter` | 0 | 0 | 0 | 0 | 1 | 0 |
| Second SF1 | 31, 98 | `unsafe_compute` | 0 | 0 | 0 | 0 | 1 | 0 |
| Second SF1 | 34, 73 | `declined_parent` | 1 | 1 | 0 | 0 | 1 | 0 |
| Second SF1 | 39 | `declined_parent` | 1 | 1 | 0 | 0 | 2 | 0 |
| Second SF1 | 48 | — | 1 | 0 | 1 | 0 | 0 | 0 |
| Second SF1 | 49 | — | 0 | 0 | 0 | 0 | 3 | 0 |
| Second SF1 | 64 | `vertex_limit` | 2 | 1 | 0 | 0 | 0 | 1 |
| Second SF1 | 71 | `declined_parent` | 1 | 1 | 0 | 0 | 3 | 0 |
| Second SF1 | 87 | `set_operation_barrier` | 0 | 0 | 0 | 0 | 3 | 0 |
| Second SF1 | 88 | `scalar_barrier` | 1 | 1 | 0 | 0 | 8 | 0 |
| Second SF1 | 90 | `overlap_scan_deferred` | 0 | 0 | 0 | 0 | 0 | 0 |
| Linux second SF100 sample | 13, 48 | — | 1 | 0 | 1 | 0 | 0 | 0 |
| Linux second SF100 sample | 34, 73 | `declined_parent` | 1 | 1 | 0 | 0 | 1 | 0 |
| Linux second SF100 sample | 71 | `declined_parent` | 1 | 1 | 0 | 0 | 3 | 0 |
| Linux second SF100 sample | 91 | — | 1 | 0 | 1 | 1 | 0 | 0 |

### Checking the cost of diagnostics when disabled

The same 12 synthetic cases used the J10 and J11 static binaries. Each host ran one warm-up pair
and 15 measured pairs per case, alternating which binary ran first. Both used DPhyp with
`--plan-stats` alone. Each ratio is the geometric mean of per-query medians for J11 divided by J10.

| Host | Bind | Search | Execution | Total | Peak |
| --- | ---: | ---: | ---: | ---: | ---: |
| Mac | 1.005 | 1.004 | 1.002 | 1.001 | 1.000 |
| Linux | 0.972 | 1.001 | 1.005 | 1.003 | 1.006 |

With details disabled, the physical plans and result bytes matched J10 in both join modes for
all 133 comparisons on Mac and 139 on Linux. The Mac single-table control checked counters only.
Detailed runs reproduced the ordinary counters and explained every planning fallback.

## J12 planning under an outermost LIMIT or OFFSET

**Keep `cost` on DPccp.** [J12](adr/0044-dphyp-join-order.md#7-rebuild-and-integrate) saves
planning work in `dphyp` when a row limit would force the planner to bind twice. It leaves the
execution plans and the J10 concerns about MARK and ONE-ROW joins unchanged.

### How many replans disappeared

The baseline is J11 at `5e1db8db`. The [method and machines](#method) and
[workload definitions](#analytical-coverage-and-calibration) apply here. As in J11, each
ordinary run was checked against three runs with detailed diagnostics. A direct decision has
`direct_reason = limit_barrier` and zero provisional attempts. A replan still has a
`fallback_reason` and a second bind. A direct decision never counts as a DPhyp search.

The first set is derived from TPC-H. This workload is derived from the TPC-H Benchmark and is not
comparable to published TPC-H Benchmark results, as this implementation does not comply with all
requirements of the TPC-H Benchmark.

The second set is derived from TPC-DS. This workload is derived from the TPC-DS Benchmark and is not
comparable to published TPC-DS Benchmark results, as this implementation does not comply with all
requirements of the TPC-DS Benchmark.

| Set | Queries | J11 replans | J12 replans | Direct | Still replanned at LIMIT | Searched | Changed by search |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Original synthetic | 12 | 1 | 1 | 0 | 0 | 11 | 7 |
| Slice cases | 12 | 9 | 1 | 8 | 1 | 1 | 0 |
| First, SF0.1 Mac and SF100 Linux | 22 | 10 | 6 | 4 | 1 | 3 | 0 |
| Second SF1 | 99 | 88 | 31 | 57 | 20 | 3 | 2 |
| Linux second SF100 sample | 6 | 3 | 3 | 0 | 0 | 3 | 1 |

The counts agree across hosts where both ran the set. In the first set, cases 3, 10, 18 and 21
now plan directly and case 2 still replans. In the second SF1 set, 56 of the 76 LIMIT replans
disappeared. Case 90 also plans directly. Its first J11 fallback reason was a deferred key scan.
The remaining LIMIT replans are cases 4, 5, 11, 14, 23, 27, 30, 33, 54, 56, 58, 60, 66, 70, 74,
76, 77, 80, 81 and 83. A separate count of the binder's two exclusions on Mac found nine cases
with only a reachable UNION ALL, five with only the combination of a subquery expression and
a nested block of at least three inputs, and six with both. Case 2 of the first set met only
the second exclusion. In both versions only cases 13 and 91 changed order in the second SF1 set.

The slice cases use the 64-key synthetic table `tiny`. Cases 1–5 join three copies on their key with
LIMIT 8, sorted LIMIT 8, OFFSET 5, sorted LIMIT 8 OFFSET 5 and LIMIT 0. Case 6 groups a six-way
star by key before sorted LIMIT 8. Cases 7 and 8 put a limit on a global count and on a derived
three-way join. All eight now plan directly. Case 9 limits the join inside a derived table below
a count and still replans. Cases 10–12 keep their original paths for a limited pair, a limited
scan and an unlimited sort.

### Planning and execution time

Both binaries ran `bench --join-order dphyp --plan-stats` without details. Each case had one
warm-up pair followed by 15 measured pairs for synthetic cases and five for analytical cases,
alternating which binary ran first. The analytical timings cover **all** J11 LIMIT replans,
including those that still replan. They exclude case 90. Times are sums of per-query medians in
milliseconds. Ratios are geometric means of per-query medians for J12 divided by J11. Peak omits
pairs with a zero measurement.

| Host and set | Cases | J11 bind | J12 bind | J11 total | J12 total | Execution ratio | Peak ratio |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Mac original synthetic | 12 | 11.90 | 12.08 | 120.75 | 120.95 | 1.000 | 1.000 |
| Linux original synthetic | 12 | 52.84 | 52.77 | 603.82 | 607.79 | 1.011 | 1.001 |
| Mac slice cases | 12 | 1.86 | 1.67 | 11.51 | 11.31 | 1.011 | 1.000 |
| Linux slice cases | 12 | 9.50 | 8.23 | 133.16 | 132.31 | 1.007 | 1.000 |
| Mac first SF0.1 | 5 | 4.49 | 3.90 | 108.85 | 108.37 | 1.003 | 1.009 |
| Linux first SF100 | 5 | 148.08 | 133.19 | 41503.68 | 40416.26 | 0.990 | 0.999 |
| Mac second SF1 | 76 | 499.47 | 468.41 | 8869.45 | 8844.00 | 1.003 | 1.000 |
| Linux second SF1 | 76 | 1260.97 | 1212.17 | 25727.18 | 25889.22 | 1.009 | 1.007 |

A discarded attempt includes work needed even when binding once. For the 56 second-set LIMIT
cases that now plan directly, J11's Mac diagnostic runs attributed 205.4 ms to provisional
planning. J11 reused the same table statistics cache in the second bind. J12 must still populate
it. With details off, the measured bind time fell from 330.3 to 304.6 ms on Mac and from 820.4 to 771.1 ms
on Linux. The provisional timer alone overstates the saving.

Across all 76 cases, summed median planning time fell by 6.2% on Mac and 3.9% on Linux.
Summed total time fell by 0.3% on Mac and rose by 0.6% on Linux. No individual execution
slowdown exceeded both 10% and 50 ms. The timing differences on unchanged execution plans
give no evidence of a consistent execution speedup.

With detailed diagnostics off, physical plans and result bytes matched J11 for 145 cases on Mac
and 151 on Linux in each of `dphyp` and `dpccp`. The separate Mac single-table control checked
counters for all 43 queries. Outside the direct decisions, the search counters were unchanged.

## J13 directed join costs

**Keep `cost` on DPccp.** On the [original synthetic cases](#original-synthetic-cases),
[J13](adr/0044-dphyp-join-order.md#j13-directed-join-costs) changed just two physical plans
relative to J12. MARK and ONE-ROW both returned to the DPccp order. SEMI, ANTI and SINGLE
kept their earlier lookups. The sparse LEFT join stayed in place. Each host completed 11 searches
and replaced five initial orders, down from seven. The only counter that changed was `changed`.

Use the [same hosts and settings](#method) with the J12 static binary at `a745a2fc` and the
J13 static binary after the wide-key correction. Time three arms per query, rotating the starting
arm and reversing adjacent rounds to cover all six orders. Discard one warm-up round, then
take medians over 15 rounds with details off. Separately compare physical plans and JSON result
bytes, including J12 DPccp as a fourth control. Check ordinary counters against three detailed
attempts. Run five separate `explain --analyze` profiles per arm.

### Execution and peak memory

Each cell gives **DPccp / J12 DPhyp / J13 DPhyp**. Execution is in ms and tracked peak is in
decimal MB. The unchanged plans help show the timing and memory variation between runs.

| Case | Mac ms | Linux ms | Mac MB | Linux MB |
| --- | ---: | ---: | ---: | ---: |
| 1 · SEMI, few | 10.08 / 4.81 / 4.85 | 50.97 / 34.40 / 34.94 | 7.68 / 5.36 / 5.36 | 23.56 / 21.19 / 21.20 |
| 2 · SEMI, everyone | 11.87 / 10.88 / 11.00 | 63.51 / 58.00 / 59.85 | 18.20 / 14.39 / 14.39 | 57.64 / 44.96 / 46.01 |
| 3 · ANTI, few | 13.83 / 11.37 / 11.83 | 56.44 / 55.79 / 54.93 | 16.51 / 16.64 / 16.64 | 55.94 / 49.43 / 49.41 |
| 4 · ANTI, everyone | 12.99 / 2.22 / 2.24 | 65.72 / 24.04 / 24.75 | 18.72 / 4.81 / 4.81 | 58.67 / 4.81 / 4.81 |
| 5 · SINGLE | 20.76 / 18.23 / 18.23 | 73.51 / 63.68 / 63.58 | 24.96 / 19.40 / 19.40 | 73.81 / 59.87 / 58.86 |
| 6 · ONE-ROW | 10.24 / 12.60 / 10.08 | 44.83 / 48.63 / 44.57 | 14.91 / 17.29 / 14.91 | 48.08 / 53.07 / 47.01 |
| 11 · LEFT | 18.27 / 17.95 / 18.52 | 53.18 / 52.28 / 52.44 | 17.30 / 17.30 / 17.30 | 53.13 / 54.17 / 53.60 |
| 12 · MARK | 12.20 / 26.47 / 12.84 | 56.36 / 68.06 / 58.12 | 17.66 / 15.53 / 17.65 | 56.60 / 51.46 / 54.96 |

Across all 12 cases, including the dense joins, the geometric mean execution ratio of J13 to
J12 was 0.931 on Mac and 0.982 on Linux. Against DPccp it was 0.789 and 0.872. Search time
relative to J12 was 0.983 on both hosts. These are small synthetic workloads with one particular
key distribution. The gains do not predict how often a different plan will help other queries.

### Why more output rows can cost less

The two joins together emitted exactly the estimated number of rows in these profiles. The
timings below are the median `gather_ns` of the multiplying INNER join, in ms summed across
workers. They can exceed elapsed time. Each arrow runs from J12 to J13. Costs compare the
initial order to the best complete order **within J13**, in relative work units.

| Case | J13 initial / best | Join rows, millions | Mac gather ms | Linux gather ms |
| --- | ---: | ---: | ---: | ---: |
| 5 · SINGLE | 16,102,000 / 8,502,000 | 4.1 → 4.1 | 33.93 → 34.37 | 134.31 → 135.61 |
| 6 · ONE-ROW | 8,100,001 / 8,100,001 | 4.1 → 8.0 | 18.42 → 8.82 | 128.78 → 72.07 |
| 12 · MARK | 12,101,000 / 12,101,000 | 4.1 → 8.0 | 63.71 → 8.60 | 345.02 → 66.71 |

In case 12, checking existence on 100,000 rows before the fan-out saves 3.9 million probes
and 3.9 million mark outputs. But carrying the packed flag costs 100,000 units to retain it and
eight million to gather it four million times. That puts the early plan at 12,401,000 units.
The late plan wins by 300,000. Case 6 broadcasts slices with no hash lookup. The savings from
moving the broadcast onto the build also fall short of the gather cost. Case 5 still saves
enough keyed lookups and nullable gathers to move the SINGLE early.

### Memory limits

MARK traded higher peak memory for lower execution time relative to J12. ONE-ROW reduced both.
Repeat the [J10 sweep](#j10-primary-search) at 24, 32, 40, 48 and 64 KiB and at 1, 2, 4, 8, 12,
16, 20, 24 and 32 MiB. Add 48, 64 and 96 MiB on Linux. Count a memory failure only on exit 1
with a JSON memory error. Check every successful answer against DPccp at the normal budget.

Each arm covered 168 query and budget combinations on Mac and 204 on Linux. On **each** host
DPccp had 67 memory failures and both DPhyp versions had the same 66. Only case 1 at 2 MiB
succeeded exclusively under DPhyp. All successful answers matched. This includes the session's
existing retry. The test says nothing about whether the first plan would fit without a retry.

### Analytical checks and remaining regressions

The first set is derived from TPC-H. This workload is derived from the TPC-H Benchmark and is not
comparable to published TPC-H Benchmark results, as this implementation does not comply with all
requirements of the TPC-H Benchmark.

The second set is derived from TPC-DS. This workload is derived from the TPC-DS Benchmark and is not
comparable to published TPC-DS Benchmark results, as this implementation does not comply with all
requirements of the TPC-DS Benchmark.

All four arms returned identical JSON bytes on 145 cases on Mac and 151 on Linux. Each host
ran the 12 original and 12 slice cases, all 22 queries of the first set (Mac SF0.1, Linux SF100)
and all 99 of the second at SF1. Linux also ran the six-query SF100 sample of the second set.
All DPccp plans matched across versions. All analytical and slice plans in DPhyp matched J12.
On Mac the additional 43 single-table control queries had unchanged diagnostics.

Within the analytical sets, the only physical plan differences between DPhyp and DPccp were
queries 13 and 91 at SF1 and query 91 in the SF100 sample. For those cases the table gives
median execution in ms and peak in decimal MB over five rounds after one warm-up, in the same
**DPccp / J12 DPhyp / J13 DPhyp** order.

| Host and scale | Query | Execution ms | Peak MB |
| --- | ---: | ---: | ---: |
| Mac SF1 | 13 | 108.24 / 115.02 / 114.26 | 12.98 / 17.48 / 17.48 |
| Mac SF1 | 91 | 47.85 / 48.98 / 49.75 | 2.27 / 2.27 / 2.27 |
| Linux SF1 | 13 | 250.36 / 265.86 / 248.51 | 14.91 / 19.50 / 19.25 |
| Linux SF1 | 91 | 84.79 / 103.01 / 101.20 | 2.27 / 3.09 / 2.95 |
| Linux SF100 | 91 | 182.12 / 175.37 / 171.61 | 125.81 / 131.28 / 129.12 |

Query 91 at SF1 still trailed DPccp on both machines, by 19% on Linux. For query 13 the
Linux timing was close to DPccp, but both machines used more memory. J12 and J13 picked
the same orders on these queries. In the first run, before the wide-key correction, query 13
at SF1 took 246.57 / 267.59 / 270.15 ms on Linux. The variation on unchanged plans makes
the timing difference inconclusive. The next comparison should account for overlapping
build lifetimes, including ties on dense joins, before revisiting the default.

## J14 overlapping build memory

[J14](adr/0044-dphyp-join-order.md#j14-overlapping-build-memory) prefers a plan whose
estimated peak fits the session budget. This matters even when two plans have the same work
estimate. Stacking hash tables on a chain of probes keeps them all live. Building a subtree
first can release its own tables before the next probe.

Compare J13 (`982a556a`) and J14 using the [same hosts and settings](#method). For the
[12 synthetic cases](#original-synthetic-cases), run DPccp, J13 DPhyp and J14 DPhyp after
one warm-up per arm. Rotate through the six permutations and take medians over 15 rounds.
Time ordinary `bench --plan-stats` separately from detailed diagnostics and five operator
profiles. Repeat the [J13 memory sweep](#memory-limits) on each host. Check the final
outcome and the retry flag separately. A retry can turn an out-of-memory error on the
first plan into a successful query.

### What changes at a tight limit

The 10-input join switched orders at 24 and 32 KiB. The 12-input join also switched at
40 KiB. **All five J13 retries disappeared on each host.** At 24 KiB the plans tie on
work at 1,152 units for 10 inputs and 1,408 for 12. The six-input control already fits.
The estimates below compare the initial order with the best complete alternative. The
measured peaks compare the selected J14 order at 64 KiB with the one at 24 KiB. Both
measurements are first attempts, so neither includes a failed allocation or a retry.

| Inputs | Estimated initial / best bytes | Mac tracked bytes | Linux tracked bytes |
| ---: | ---: | ---: | ---: |
| 6 | 20,480 / 11,776 | 21,844 → 21,844 | 22,036 → 22,036 |
| 10 | 36,864 / 17,920 | 37,988 → 16,844 | 38,180 → 17,036 |
| 12 | 45,056 / 20,992 | 46,060 → 19,036 | 46,252 → 19,228 |

The six-input search keeps the original order because both plans fit and tie on work.
The comparison covers eight `better_memory_fit` decisions per host. Besides the five
changes above, SEMI at 2 and 4 MiB and ANTI at 8 MiB already favored the fitting plan
on work alone. These are cases 1 and 4. The estimates cover the join region. The tracked
peaks include the rest of the session and can be higher or lower.

### Time spent to avoid a retry

Median total time in ms includes search and any execution retry. Each cell gives
**DPccp / J13 DPhyp / J14 DPhyp**. Both versions use the initial order at 64 KiB.

| Inputs | Limit | Mac ms | Linux ms |
| ---: | ---: | ---: | ---: |
| 10 | 24 KiB | 5.26 / 7.93 / 4.88 | 44.57 / 73.50 / 47.90 |
| 10 | 32 KiB | 5.28 / 8.39 / 4.96 | 47.45 / 81.28 / 50.00 |
| 10 | 64 KiB | 5.33 / 3.91 / 3.94 | 47.53 / 43.40 / 44.75 |
| 12 | 24 KiB | 26.69 / 35.99 / 20.93 | 91.76 / 145.68 / 111.76 |
| 12 | 32 KiB | 26.72 / 36.76 / 21.11 | 94.38 / 156.13 / 114.62 |
| 12 | 40 KiB | 26.83 / 36.96 / 21.07 | 92.27 / 160.69 / 114.97 |
| 12 | 64 KiB | 26.90 / 11.00 / 10.80 | 95.61 / 73.92 / 76.97 |

At 24 KiB the 12-input search rose from 7.86 to 17.73 ms on Mac and 30.83 to 69.36 ms
on Linux. Execution including retry fell from 27.85 to 2.96 ms and from 113.78 to 41.53 ms
respectively. Avoiding the retry paid for the extra planning on both machines. DPccp
still finished faster on Linux at every limit that forced a J13 retry.

The tight 12-input search retained 6,605 entries and used 973,772 of its 1,000,000 work
units. The 10-input search retained 1,409 entries and used 94,796 units. Neither exhausted
a limit. The tight 12-input search had only 26,228 work units left. A wider range of
row estimates can produce more alternatives and trigger a full DPccp replan. At 64 KiB
the bound on disjoint builds proves every order fits. The 12-input
search then needs only 4,095 entries and 788,970 units, the same as J13. An earlier
bound charged every column to every build. That kept the extra states even at 64 KiB
and raised Mac total time from 10.53 to 20.23 ms in the pilot.

### Outcomes across budgets

All successful runs matched the normal-budget DPccp answers. Each arm ran 168 combinations
on Mac and 204 on Linux. On **each** host DPccp had 67 final memory failures. J13 and
J14 each had the same 66. Only case 1 at 2 MiB succeeded exclusively under DPhyp.
The change avoids wasted work on successful queries. It leaves the set of failures intact.

At the normal 4 GiB and 16 GiB limits the geometric means across the 12 synthetic cases
were as follows. Ratios divide J14 DPhyp by J13 DPhyp. Small differences on identical
plans include run-to-run variation.

| Host | Bind | Search | Execution | Total | Peak |
| --- | ---: | ---: | ---: | ---: | ---: |
| Mac | 0.992 | 1.026 | 0.998 | 0.997 | 1.000 |
| Linux | 0.967 | 1.003 | 0.987 | 0.991 | 1.000 |

### Remaining analytical differences

The first set is derived from TPC-H. This workload is derived from the TPC-H Benchmark and is not
comparable to published TPC-H Benchmark results, as this implementation does not comply with all
requirements of the TPC-H Benchmark.

The second set is derived from TPC-DS. This workload is derived from the TPC-DS Benchmark and is not
comparable to published TPC-DS Benchmark results, as this implementation does not comply with all
requirements of the TPC-DS Benchmark.

Repeat the [J13 comparison](#analytical-checks-and-remaining-regressions) at the normal
budgets with both versions of DPccp and DPhyp. All four arms returned identical JSON
bytes on 145 cases on Mac and 151 on Linux. Every physical plan matched J13 within each
mode. The additional 43 single-table controls on Mac had unchanged diagnostics.

The same queries in the second set still differed between DPccp and DPhyp. The table
gives median execution in ms and peak in decimal MB over five rounds after one warm-up,
in **DPccp / J13 DPhyp / J14 DPhyp** order.

| Host and scale | Query | Execution ms | Peak MB |
| --- | ---: | ---: | ---: |
| Mac SF1 | 13 | 93.27 / 96.17 / 95.78 | 12.98 / 17.48 / 17.48 |
| Mac SF1 | 91 | 37.12 / 41.32 / 42.20 | 2.27 / 2.27 / 2.27 |
| Linux SF1 | 13 | 256.81 / 272.36 / 259.35 | 15.16 / 19.76 / 19.76 |
| Linux SF1 | 91 | 93.97 / 101.46 / 110.48 | 2.27 / 3.08 / 3.01 |
| Linux SF100 | 91 | 171.01 / 184.03 / 182.35 | 130.64 / 131.44 / 131.36 |

At SF1 query 13 still used more memory than DPccp on both machines. Query 91 took
14% longer on Mac and 18% longer on Linux. Both orders fit the budget, so the new
preference leaves these decisions to the work model. The Linux SF100 timing difference
for query 91 changed direction from the J13 comparison on unchanged plans. Keep the
default on DPccp and investigate the SF1 choices separately.

## J15 filtered inner joins and aggregate inputs

[The J14 comparison](#remaining-analytical-differences) identified two SF1 regressions.
One came from restoring column order after search. The other also involved the order of
the joins. [J15](adr/0044-dphyp-join-order.md#j15-filtered-inner-joins-and-aggregate-inputs) changes the
opt-in search and leaves `cost` on DPccp.

Compare static builds of J14 (`e40727bb`) and J15 on the [same hosts](#method).
Use the [J13 rotation](#j13-directed-join-costs) and one warm-up per arm. Take medians
over 15 rounds for synthetic queries, 11 at SF1 and seven at SF100. Run five separate
operator profiles per arm for synthetic queries and the two SF1 cases. Compare ordinary
counters with three detailed attempts. Tables give **DPccp / J14 DPhyp / J15 DPhyp**
in that order. Peak is tracked memory in decimal MB. Total includes binding.

### Where the SF1 differences came from

The analytical checks use the same two sets as [J13](#analytical-checks-and-remaining-regressions).
The first workload is derived from the TPC-H Benchmark and is not comparable to published
TPC-H Benchmark results, as this implementation does not comply with all requirements
of the TPC-H Benchmark. The second workload is derived from the TPC-DS Benchmark and is
not comparable to published TPC-DS Benchmark results, as this implementation does not
comply with all requirements of the TPC-DS Benchmark.

At the normal limits, both versions of DPccp and DPhyp returned identical JSON bytes
on all 150 Mac and 156 Linux cases. These include the [J13 suites](#analytical-checks-and-remaining-regressions)
and the five new synthetic cases below. Every DPccp plan matched across builds. Within
the analytical sets J15 changed only queries 13 and 91 at SF1 and query 91 at SF100.
Only SF1 query 91 still differed from DPccp. The 43 single-table controls on Mac kept
the same diagnostics. On Mac the SF1 estimates also changed for query 48, with no change
to its physical plan.

In the second set, **query 13** already had the same build sides, 110,766 build rows and
656,548 join rows under both searches. J14 added a projection to restore the previous
column order. That projection read every column even though the aggregate above it could
address its inputs by ID. Removing the permutation let pruning drop 16 unused build
columns. The SF1 physical plan now matches DPccp.

For **query 91**, taking only the strongest scan restriction missed the combined effect
of filters on different columns. The first join builds on 30 rows in J15 and
5,449 in J14. Total build rows fell from 17,824 to 3,996 and join rows from 12,782 to 4,021.
DPccp built 4,024 rows and emitted 4,049. Removing the permutation also let J15 drop
48 build columns, matching DPccp. Both hosts recorded the same row and column counts.

| Host and scale | Query | Execution ms | Total ms | Peak MB |
| --- | ---: | ---: | ---: | ---: |
| Mac SF1 | 13 | 92.93 / 96.94 / 92.84 | 99.71 / 108.97 / 104.90 | 12.98 / 17.48 / 12.98 |
| Mac SF1 | 91 | 36.87 / 41.45 / 37.43 | 40.08 / 46.39 / 42.61 | 2.27 / 2.27 / 2.27 |
| Linux SF1 | 13 | 180.48 / 188.74 / 178.18 | 196.34 / 218.78 / 208.72 | 15.40 / 19.69 / 15.40 |
| Linux SF1 | 91 | 72.81 / 79.58 / 69.70 | 80.39 / 92.70 / 83.07 | 2.27 / 3.00 / 2.31 |
| Linux SF100 | 13 | 2230.70 / 2232.83 / 2238.37 | 2251.04 / 2271.21 / 2277.35 | 183.04 / 180.65 / 180.19 |
| Linux SF100 | 91 | 143.66 / 141.74 / 145.09 | 146.24 / 145.44 / 148.80 | 129.79 / 129.72 / 129.39 |

On each host a separate SF1 run of query 13 needed a retry with J14 at 14 and 16 MiB.
J15 and DPccp finished on the first attempt at both limits. All three failed at 12 MiB
and finished without a retry at 18 and 20 MiB. On query 91 all three failed at 2 MiB
and finished directly at 2.5, 3 and 4 MiB. These are individual observations. A tighter
budget can change both the plan and the overlap between workers.

**Keep the default on DPccp.** J15 reduced SF1 execution time on both machines, but
binding still took 1.7 to 2 times as long as DPccp on these two queries. Total time
was 3–6% higher. Neither SF100 case showed a clear improvement.

### How much to trust two filters

Use an original star with 2,097,152 events and two dimensions of 65,536 keys each.
Write uncompressed Parquet with 65,536 rows per group. For zero-based event number
`i`, use `i % 65536` as the first key and `(i % 16) * 4096 + (i // 16) % 4096` as
the second. Join each to its dimension's unique key and count the matches. Take
`zone = key % 4` on the first dimension and `bucket = key % 8` on the second.
Keep zones 1 and 3 and buckets 0, 3 and 5 unless specified.

1. Also keep bands 1 and 3 where `band = (key // 4 + key) % 4`.
2. Repeat with `band = zone`. The two columns have the same footer statistics as in case 1.
3. Drop the band condition.
4. Use the first layout and keep only zone 1, band 1 and bucket 0.
5. Keep bands 0, 2, 5 and 7 where `band = (key // 128 + key) % 8`.
   Every combination of zone, band and bucket occurs 8,192 times.

Multiplying filters on all distinct physical fields helped case 1 but increased intermediate
rows in case 2 from 786,432 to 1,048,576. In case 4 the new order lost a runtime filter.
Intermediate rows rose from 16,384 to 131,072. This first version failed at 8 MiB in case 2
and 4 MiB in case 4 on both hosts where J14 succeeded.

J15 counts the strongest restriction once per set of matching bounds and domain size.
Cases 1–4 keep the J14 order. This misses the opportunity in case 1, where J15 took
7.29 ms on Mac and 64.03 ms on Linux versus 6.36 and 60.42 ms for DPccp. It also
cannot detect copies with shifted bounds. In case 5 the two reductions combine.
Intermediate rows fell from 786,432 to 524,288. Execution fell from 7.86 to 6.49 ms
on Mac and 65.25 to 62.65 ms on Linux. DPccp took 6.46 and 62.28 ms.

Repeat the [memory sweep](#memory-limits) on all 17 synthetic cases. Each arm ran 238 query
and budget combinations on Mac and 289 on Linux. Every successful answer matched. On each host
the original 12 had 67 / 66 / 66 final failures and the five new ones had 41 / 39 / 39.
The two DPhyp versions failed on exactly the same cases and limits. Neither retried on
the original 12. For those 12, the geometric mean of the J15 to J14 total time ratios was
0.996 on Mac and 0.984 on Linux. Only case 4 changed physical plan, dropping a projection.

## J16 binding once under an outer limit

[ADR 0044](adr/0044-dphyp-join-order.md#j16-binding-once-under-an-outer-limit) narrows two
[J12 exclusions](#j12-planning-under-an-outermost-limit-or-offset). Under an outer LIMIT
or positive OFFSET a multiway join in a derived table can use the final DPccp order
on the first bind even when a separate subquery expression reads one table. A UNION ALL
without literal outputs also permits a single bind. Both cases still require that no
other reachable block can discard a multiway join.

Use the [same hosts and settings](#method) and the [J13 rotation](#j13-directed-join-costs)
with static builds of J15 (`bbf6db29`) and J16. Compare both DPccp and DPhyp across builds.
Check exact physical plans within each mode and JSON result bytes across all four runs.
For DPhyp compare ordinary counters to three detailed attempts. A new direct decision
must replace a fallback with zero search work and keep execution retry behavior.
Other decisions must have identical counters and details, excluding times.

Add 16 original cases on the [synthetic](#original-synthetic-cases) table `tiny`. Use a
three-way equijoin on its key in a derived table or a CTE and a separate correlated
existence check. Also put the join in the expression itself. Exercise UNION ALL with
two such arms or with a scan and a join distinguished by literal tags. Include tag
filters that remove or retain the multiway arm, LIMIT 0, positive and zero offsets,
a nested limit, an unused CTE and unsliced controls.

### Planning decisions

The first analytical set is derived from the TPC-H Benchmark and is not comparable to
published TPC-H Benchmark results, as this implementation does not comply with all
requirements of the TPC-H Benchmark. The second is derived from the TPC-DS Benchmark and
is not comparable to published TPC-DS Benchmark results, as this implementation does
not comply with all requirements of the TPC-DS Benchmark.

The second set at SF1 had 57 direct decisions and 31 fallbacks with J15. J16 had
63 direct decisions and 25 fallbacks. Cases 33, 54, 56, 58, 60 and 83 switched from
a LIMIT replan to a single bind. Fourteen LIMIT replans remain. The number of queries
with a completed DPhyp search stayed at three and the number with a new order at two.

Of the 16 new synthetic cases, three switched to a single bind. One has two untagged
UNION ALL arms. The other two have a small correlated subquery alongside a multiway
join in a derived table or a CTE. Four cases now bind directly and nine still fall back.
The [J12 cases](#j12-planning-under-an-outermost-limit-or-offset) retain eight direct
decisions and one fallback. Case 2 of the first analytical set still replans.

### Planning and execution time

Discard one warm-up per arm. Take medians over 15 rounds for synthetic cases, 11 for the
20 previous LIMIT fallbacks in the second set at SF1 and seven for case 2 of the first
set at SF0.1 on Mac and SF100 on Linux. Each cell sums per-query medians in milliseconds
in the order **DPccp / J15 DPhyp / J16 DPhyp**. The first two groups overlap.

| Group | Host | Bind and optimize | Total |
| --- | --- | ---: | ---: |
| Six new direct decisions at SF1 | Mac | 30.30 / 31.88 / 29.61 | 388.16 / 391.93 / 395.20 |
| Six new direct decisions at SF1 | Linux | 111.60 / 120.36 / 112.19 | 3103.35 / 3135.79 / 3114.50 |
| All 20 previous LIMIT fallbacks at SF1 | Mac | 153.01 / 172.92 / 168.83 | 3387.87 / 3376.54 / 3388.50 |
| All 20 previous LIMIT fallbacks at SF1 | Linux | 564.43 / 614.61 / 625.39 | 23856.48 / 24156.82 / 23336.60 |
| Three new synthetic direct decisions | Mac | 0.53 / 0.74 / 0.58 | 4.17 / 4.49 / 4.21 |
| Three new synthetic direct decisions | Linux | 2.68 / 3.41 / 2.47 | 28.55 / 29.28 / 27.85 |
| First set, case 2 | Mac | 0.50 / 0.71 / 0.69 | 9.07 / 9.25 / 9.41 |
| First set, case 2 | Linux | 4.27 / 5.69 / 5.48 | 1124.09 / 1144.97 / 1123.65 |

On the six affected queries, binding and optimization took 7.1% less time on Mac and
6.8% less on Linux. Total time moved in opposite directions on the two hosts. Across
all 20 queries the geometric mean of the J16 to J15 planning time ratios was 0.964 on
Mac and 0.979 on Linux. On Linux one unchanged fallback, case 4, added 21.49 ms to
the sum of planning times, more than the increase across the whole group.

Three Linux execution slowdowns exceeded both 10% and 50 ms. Case 60 crossed the
threshold against J15, cases 76 and 80 against DPccp. Repeat these three cases and
case 4 together for 17 rounds with the same settings. The medians below use the same
arm order and units as above.

| SF1 case | Phase | Original 11 rounds | Repeat 17 rounds |
| --- | --- | ---: | ---: |
| 4 | Bind and optimize | 80.25 / 79.99 / 101.48 | 80.62 / 102.81 / 102.43 |
| 60 | Execute | 568.99 / 494.52 / 564.55 | 238.89 / 238.79 / 239.86 |
| 76 | Execute | 619.33 / 779.45 / 807.80 | 241.87 / 234.64 / 238.04 |
| 80 | Execute | 1037.59 / 1084.39 / 1180.27 | 452.46 / 449.54 / 433.90 |

None crossed the execution threshold again. Both DPhyp versions still spent more
time planning case 4 than DPccp in the repeat. Absolute times varied considerably
on the shared host. The clearest gain is the six avoided replans. These measurements
do not establish an end-to-end speedup or justify changing the default.

### Plan, result and memory checks

All four runs returned identical JSON result bytes on 161 cases on Mac and 167 on Linux.
Each mode kept its physical plans across versions. Both hosts covered 40 synthetic cases,
the 22 queries in the first analytical set and all 99 in the second at SF1. Linux also
covered cases 13, 34, 48, 71, 73 and 91 of the second set at SF100.
Detailed attempts agreed with the ordinary counters. Outside the nine new direct
cases, the time-independent diagnostics stayed the same. The 43 single-table controls
on Mac also kept their original diagnostics.

For the 16 new synthetic cases, test each arm at 1, 4, 8, 12, 16, 24, 32 and 64 KiB
and 1 MiB. On each host all three arms failed on exactly the same 44 of 144 case and
budget combinations. Neither DPhyp version retried on Mac. On Linux both retried once,
on the unsliced control with a derived table and an existence check at 12 KiB. DPccp
never retried. The result comparisons above used the normal memory budgets.

## J17 sharing column statistics

**Keep `cost` on DPccp.** [J17](adr/0044-dphyp-join-order.md#j17-sharing-column-statistics)
reuses the binder's estimates of key and predicate columns during join search.
The [J15 comparison](#where-the-sf1-differences-came-from) found that planning the
second analytical set's cases 13 and 91 still took 1.7 to 2 times as long as DPccp
at SF1. Include case 48 because its search spends substantial time on just 32 pairs
and keeps the initial order.

The first analytical set is derived from the TPC-H Benchmark and is not comparable to
published TPC-H Benchmark results, as this implementation does not comply with all
requirements of the TPC-H Benchmark. The second is derived from the TPC-DS Benchmark and
is not comparable to published TPC-DS Benchmark results, as this implementation does
not comply with all requirements of the TPC-DS Benchmark.

### Locating the work

On Linux sample user-mode cycles on the planning thread with `perf record` and
hardware branch records over 30 attempts per SF1 case. In J16 (`4c71750d`), of the
samples showing both `BindAndOptimize` and `SearchJoinRegions`, 757 of 883 in case 13
and 626 of 750 in case 48 also showed `RowEstimates::Range`. These short stacks
did not capture both callers in case 91. Treat the counts as a clue to where to look.
Use separate runs for timing.

The binder and search each walked the parts of the same columns. Reading a part
can involve decoding Parquet statistics and converting its extrema to Arrow scalars.
A second walk for distinct-count hints was also repeated when ranges were unknown.
Planner tests count the reads directly. Two aliases of a two-part table need four
range reads for a key and a filter field combined. With two missing ranges the
hint test reads each field's two hints once, even when the last hint is missing.

### Planning time by case

Use static builds on the [same hosts](#method), with the [J13 rotation](#j13-directed-join-costs)
and one warm-up per arm. Take medians over 11 rounds at SF1, seven at SF100 and
on the first set, and 15 on the synthetic cases. The three arms are **J17 DPccp /
J16 DPhyp / J17 DPhyp**. Times are milliseconds with detailed diagnostics off.
Search is part of binding and optimization. DPccp does not record a DPhyp search time.

| SF1 case | Host | Bind and optimize | Search J16 / J17 | Total |
| --- | --- | ---: | ---: | ---: |
| 13 | Mac | 6.51 / 11.59 / 6.75 | 5.242 / 0.151 | 99.18 / 104.67 / 100.11 |
| 13 | Linux | 15.74 / 30.35 / 16.15 | 14.466 / 0.425 | 197.38 / 206.95 / 197.76 |
| 48 | Mac | 5.72 / 9.96 / 5.73 | 4.333 / 0.073 | 155.34 / 159.85 / 155.78 |
| 48 | Linux | 13.32 / 25.58 / 13.55 | 12.204 / 0.169 | 228.86 / 233.38 / 240.87 |
| 91 | Mac | 2.95 / 4.99 / 3.80 | 1.507 / 0.173 | 40.04 / 42.48 / 41.22 |
| 91 | Linux | 7.29 / 13.17 / 9.25 | 4.409 / 0.458 | 80.46 / 82.63 / 79.58 |

Summing the three medians, planning fell from 26.53 to 16.27 ms on Mac and
69.09 to 38.95 ms on Linux. For each attempt subtract `search_ns` from `bind_ns`
before taking the median. The sums outside search moved from 15.48 to 15.88 ms
on Mac and 37.98 to 37.90 ms on Linux. In case 91 the remaining planning gap
to DPccp was 0.84 ms on Mac and 1.96 ms on Linux. The entire DPhyp search took
less than a quarter of that gap on each host.

Execution varied on unchanged plans. In particular, Linux case 48 took 207.54 ms
to execute on J16 and 227.00 ms on J17, offsetting the planning gain. The three
total times sum to 307.00 and 297.10 ms on Mac, 522.96 and 518.21 ms on Linux.

The default planner also uses the shared cache. In a separate alternating comparison
of DPccp on the three SF1 cases, with one warm-up and 11 measured rounds per build,
planning totals moved from 14.95 to 15.26 ms on Mac and 40.58 to 40.05 ms on Linux.
There was no consistent change across hosts.

### Other planning costs

At SF100 on Linux the same three cases of the second set took 26.74 / 50.12 /
27.23 ms to plan. Search fell from 23.21 to 0.70 ms. Total time was
3474.37 / 3488.05 / 3456.75 ms.

Time all three completed searches in the first set as well. In cases 4, 13 and 16
combined, planning took 0.98 / 1.49 / 1.24 ms on Mac at SF0.1 and 13.10 / 30.70 /
27.17 ms on Linux at SF100. The largest remaining difference was case 4 on Linux.
DPhyp spent 10.05 ms in search for one pair. Five separate detailed rounds on each
host confirmed the pair counts for both analytical sets at their primary scales.
The number of pairs alone is a poor predictor of the cost of a region.

On the [original 12 synthetic cases](#original-synthetic-cases), J16 and J17
took 13.68 and 13.40 ms to plan on Mac, 51.84 and 53.29 ms on Linux. Total time
was 116.60 and 116.51 ms on Mac, 557.54 and 558.53 ms on Linux. Neither host
showed a consistent benefit on this set. Across the timed comparisons no execution
slowdown exceeded both 10% and 50 ms.

### Checking plan stability

Repeat [J16's checks](#plan-result-and-memory-checks) on both hosts. Check the
four combinations of planner and version at normal memory limits. Compare ordinary
DPhyp counters with three detailed attempts. Require identical diagnostics between
versions after removing timers.

The 161 cases on Mac and 167 on Linux returned identical JSON result bytes across
all four runs. Physical plans stayed identical within each mode. DPhyp counters
and time-independent diagnostics matched on both hosts and on the additional
43 single-table controls on Mac. The second set at SF1 kept 63 direct decisions,
25 fallbacks, three completed searches and two changes of order.

Repeat the nine budgets for J16's 16 new synthetic cases and the
[J14 sweep](#outcomes-across-budgets) for the original 12. This gives 312 case
and budget combinations per arm on Mac and 348 on Linux. Both DPhyp versions
failed on the same 110 combinations on each host. Each retried once on Linux
and never on Mac. All eight decisions on each host to change order for a
better memory fit were preserved.

## J18 searching below a fixed inner join

[J18](adr/0044-dphyp-join-order.md#j18-searching-below-a-fixed-inner-join)
avoids two of the four `declined_parent` fallbacks on the second analytical set at SF1.
Both child searches tie the provisional plan. The main gain is wider search coverage.
The measurements give no reason to switch the default from DPccp.

The first analytical set is derived from the TPC-H Benchmark and is not comparable to
published TPC-H Benchmark results, as this implementation does not comply with all
requirements of the TPC-H Benchmark. The second is derived from the TPC-DS Benchmark and
is not comparable to published TPC-DS Benchmark results, as this implementation does
not comply with all requirements of the TPC-DS Benchmark.

### Which children became eligible

Revisit the [J11 inventory](#j11-eligibility-and-fallback-diagnostics). In cases 34
and 73 the parent remains a declined `single_inner`. After checking both inputs,
the planner reaches one four-input region per case. Proving that an integer column
times a decimal literal always fits is needed both above the group and inside the
region. Each search visits 12 pairs, spends 47 work units and keeps 11 memo entries.
Case 39 still has an order-sensitive aggregate and an unproved expression. Case 71
has a multiway parent with a set operation. Both still rebind.

Add nine synthetic cases to the [original inputs](#original-synthetic-cases).
Put a grouped three-way join on the left, right or both sides of a single INNER.
Also test two UNION ALL arms and a grouped join with a larger fan-out. These five
cases complete seven searches. Each replaces the greedy child order and reaches
the same physical plan as J17's fallback. A limited sibling, a checked cast, a
multiway parent and a duplicate-eliminating union still require fallback.

### Cost of the extra searches

Compare static builds of J17 (`67e3ac7c`) and J18 on the [Mac](#method), with four
threads, a 4 GiB limit and 65,536 rows per batch. Use the [J13 rotation](#j13-directed-join-costs)
and one warm-up per arm. Take medians over 11 rounds on the four SF1 cases and 15 on
the synthetic cases. The three arms are **J18 DPccp / J17 DPhyp / J18 DPhyp**.
Times are milliseconds with detailed diagnostics off. Search is part of planning.

| SF1 case | Bind and optimize | Search J17 / J18 | Execute | Total |
| --- | --- | --- | --- | --- |
| 34 | 4.152 / 4.242 / 4.172 | 0.015 / 0.053 | 78.77 / 77.96 / 79.28 | 83.08 / 82.46 / 83.54 |
| 39 | 10.835 / 10.924 / 11.197 | 0.019 / 0.018 | 134.73 / 136.30 / 134.61 | 145.64 / 147.26 / 145.69 |
| 71 | 2.252 / 2.307 / 2.383 | 0.018 / 0.020 | 62.36 / 61.81 / 62.56 | 64.68 / 64.21 / 65.04 |
| 73 | 4.311 / 4.439 / 4.281 | 0.013 / 0.052 | 65.15 / 64.06 / 64.99 | 69.59 / 68.61 / 69.65 |

Cases 34 and 73 saved 0.070 and 0.158 ms in planning against J17. Execution
varied by more than those savings. On the five newly eligible synthetic cases,
planning rose by 0.011 to 0.033 ms in four and fell by 0.017 ms in the UNION ALL
case. The extra proof and search can cost more than rebinding. Across all nine
new cases the geometric means of the J18 to J17 ratios were 1.015 for planning,
0.994 for execution and 1.000 for tracked peak memory. Across all 53 timed cases
no execution slowdown exceeded both 10% and 50 ms against either baseline.

### Eligibility and memory checks

Repeat the [J17 checks](#checking-plan-stability) on the Mac. All 170 cases returned
identical JSON result bytes in both modes on both builds. Physical plans stayed
identical within each mode. Compare ordinary counters with three detailed attempts
per case, including another 43 single-table controls. Only the seven newly eligible
cases changed diagnostics apart from timers. The 99-query set kept 63 direct decisions.
Fallbacks fell from 25 to 23, searches completed on five queries instead of three,
and two queries still changed order.

Repeat the 312 case and budget combinations from J17. Add 11 limits from 24 KiB to
64 MiB on the nine new cases and eight from 2 to 256 MiB on SF1 cases 34 and 73.
Both DPhyp builds failed on the same 146 of 427 combinations. Neither retried.
J18 preserved the eight previous choices for a better memory fit and made one more
at 4 MiB on the larger synthetic fan-out. Repeat on Linux before a promotion decision.

## J19 promotion assessment

[ADR 0044](adr/0044-dphyp-join-order.md#j19-promotion-assessment) requires a comparison
against explicit DPccp before changing `cost`. First check whether both orders evaluate
the same expressions. Then measure planning, execution and memory separately.

The first analytical set is derived from the TPC-H Benchmark and is not comparable to
published TPC-H Benchmark results, as this implementation does not comply with all
requirements of the TPC-H Benchmark. The second is derived from the TPC-DS Benchmark and
is not comparable to published TPC-DS Benchmark results, as this implementation does
not comply with all requirements of the TPC-DS Benchmark.

### An error hidden by an empty build

In the new Parquet regression test a three-way join feeds a group. DPccp estimates
12 groups and builds that input. The greedy plan estimates 13 and builds the
other input on a tie. The first input is actually empty. DPccp skips a DECIMAL
cast on the other side. With J18 (`c04df3d4`) on Linux the same statement under
DPhyp raised an out-of-range error.

A wider DECIMAL can represent every *declared* source value. A Parquet column
can hold a larger physical integer. J19 requires proof of the source bounds
before allowing a change of order across the conversion. The test checks both
the empty result and a matching input where both modes must raise the same
error. Planner tests cover implicit CASE conversions, missing bounds, both
endpoints, a safe range and a residual evaluated on newly formed pairs.
For a residual, both inputs are visible even when the join hides right-side
columns in its output. Tests cover INNER, LEFT, SEMI, ANTI and MARK, and
the decision to descend past a residual into a grouped child.

### Why promotion is blocked

The [D25 record](../tests/slt/cases/aggregates/placement.slt) expects a BIGINT
multiplication overflow. DPccp moves the computation below the join with a
partial aggregate. It evaluates rows the join later discards. DPhyp checks
the normalized argument before moving it, leaves it above the join and
returns three groups. This difference occurs on a binary join with only
one possible split. It comes from aggregate placement.

Run the D25 overflow statement and its control separately with `query`
against the `star` fixtures, selecting `cost`, `dpccp` and `dphyp`. Use
one thread with batches of 65,536 and 1,000, and four threads with batches
of 1,000. J18 and J19 agreed on both hosts. The control prevents placement
and all modes returned the same three groups. Only `dphyp` returned those
groups on the overflow statement. The extra DPhyp SQL logic tests cover
joins and subqueries. This record lives in the aggregate suite, which runs
with the default, so a green test run can miss the discrepancy.

There is a related limit to the DECIMAL fix. In a separate Mac test with
`MIN(CAST(x AS DECIMAL(5,3)))`, only unmatched rows held 100.00. With
DECIMAL(5,2) input, DPccp raised an error and DPhyp returned nine groups.
With the same physical integer outside a declared DECIMAL(4,2) precision,
both modes moved the computation and failed. Both also failed when the
offending rows matched. J19 changes the proof for join search. The
[aggregate placement rule](adr/0032-aggregate-placement.md) is unchanged.

### Comparing the modes

Use one J19 static binary per [host](#method), with the same data, thread counts,
memory limits and batch size as before. Timings and memory sweeps used the
initial J19 implementation (`6960eb10`), before review extended the residual
range lookup to hidden inputs. Discard one warm-up pair and alternate
which mode runs first on each subsequent pair. Run 16 measured pairs on each
synthetic case, 12 on the Mac analytical sets, 10 on the Linux first set and
second set at SF1, eight on the Linux SF100 sample of the second set and six
on the Mac single-table control. The six cases at SF100 were selected for search
activity. They cannot represent the full second set. Run detailed diagnostics,
answer comparisons and operator profiles separately. Linux is a shared host.
Some verification ran on separate cores on the other NUMA node.

Each ratio is the geometric mean of the per-query DPhyp median divided by the
DPccp median. Lower is better. Planning includes binding and optimization.
Total includes parsing, planning and execution. Peak counts tracked bytes.
J12 case 5 and J16 case 3 used zero tracked bytes in both modes on both
hosts. Omit those undefined ratios from the peak column only.
The three counts after Cases refer to statements that completed a search,
changed the provisional order or required a DPccp rebind. A change to the
provisional order can produce the same physical plan as DPccp.

| Host and set | Cases | Searched | Changed | Rebinds | Planning | Execution | Total | Peak |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Mac original | 12 | 11 | 5 | 1 | 0.954 | 0.788 | 0.727 | 1.004 |
| Linux original | 12 | 11 | 5 | 1 | 1.046 | 0.857 | 0.849 | 0.934 |
| Mac J12 | 12 | 1 | 0 | 1 | 1.045 | 0.997 | 1.004 | 1.011 |
| Linux J12 | 12 | 1 | 0 | 1 | 1.031 | 1.000 | 1.000 | 1.010 |
| Mac J16 | 16 | 2 | 0 | 9 | 1.132 | 0.985 | 1.004 | 1.015 |
| Linux J16 | 16 | 2 | 0 | 9 | 1.135 | 1.007 | 1.023 | 1.014 |
| Mac J18 | 9 | 5 | 5 | 4 | 1.311 | 0.998 | 1.019 | 1.000 |
| Linux J18 | 9 | 5 | 5 | 4 | 1.315 | 1.003 | 1.010 | 1.002 |
| Mac first SF0.1 | 22 | 3 | 0 | 6 | 1.072 | 0.983 | 0.986 | 0.999 |
| Linux first SF100 | 22 | 3 | 0 | 6 | 1.069 | 0.997 | 0.997 | 0.999 |
| Mac second SF1 | 99 | 5 | 2 | 23 | 1.024 | 0.998 | 0.999 | 1.000 |
| Linux second SF1 | 99 | 5 | 2 | 23 | 1.027 | 0.999 | 1.000 | 0.995 |
| Linux second SF100 sample | 6 | 5 | 1 | 1 | 1.046 | 0.999 | 1.000 | 0.991 |
| Mac single-table control | 43 | 0 | 0 | 0 | 1.009 | 0.997 | 0.996 | 0.999 |

Every suite was below the 1.03 execution threshold. Two cases added over
50 ms, both on Linux. Case 18 of the first set added 109 ms (0.4%) and
case 67 of the second at SF1 added 66 ms (4.3%). Neither completed a search.
No median execution time rose by more than 10%. No timed statement used a memory retry.

A completed search was uncommon on the 99-query set. On both hosts, 63 cases
went directly to DPccp, 23 required a DPccp rebind and five completed a search.
The remaining eight did not need any of those routes. Only cases 13 and 91
kept a different order from the provisional one. Time saved by a selective
synthetic join therefore says little about performance on that set.

### Where the time went

On the [original synthetic set](#original-synthetic-cases), case 1 moves a
selective SEMI before the fan-out. In two separate profiles per mode on each
host, hash builds fell from 101,000 to 2,000 rows. Summed join output fell
from 93,383 to 41,000 rows, against estimates of 8,000,000 and 41,000.
Median execution fell from 9.93 to 4.83 ms on Mac and 40.40 to 23.87 ms on
Linux. In case 4 the ANTI eliminates every row. The subsequent INNER builds on
the right and skips the fan-out. Join output fell from four million rows to
zero. Execution fell from 12.93 to 2.29 ms on Mac and 67.33 to 22.87 ms on Linux.

At 12 inputs the dense graph took 261,625 pairs, 788,970 work units and 4,095
memo entries. Planning fell from 24.13 to 7.71 ms on Mac and 48.38 to 32.78 ms
on Linux. At 13 inputs the limit stops enumeration before the first pair.

On the nine [J18 parent cases](#which-children-became-eligible), the extra proof
and search raised planning time. Summing per-query medians gives 1.80 to
2.37 ms on Mac and 9.13 to 12.02 ms on Linux. Both modes reached the same
physical plans on these cases.

The first set's case 4 illustrates the remaining planning cost at SF100 on
Linux. Planning took 7.87 ms with DPccp and 14.68 ms with DPhyp, including
6.77 ms in the search pass. Execution took 1,477 and 1,476 ms respectively.
The execution ratio alone hides the extra work.

On the 99-query set, summing per-query medians gives 16.51 ms more planning
time on Mac and 47.41 ms more on Linux. For the 23 statements that required
a DPccp rebind, the increases were 18.10 and 54.89 ms. Savings elsewhere
offset part of this cost. Case 4 of this set alone added 7.63 and 20.53 ms
without completing a search.

### Results, plans and diagnostics

First repeat the J17 to J18 comparison on Linux. Cases 34 and 73 of the
second set went from fallback to a completed search at both SF1 and SF100.
Both searches kept the initial order. Cases 39 and 71 still fell back at SF1.
The same five synthetic cases became eligible as on Mac. All seven child
searches changed the provisional order. Answers and physical plans stayed
the same across versions for each mode.

Compare J18 and J19 on all 49 synthetic cases and both analytical sets.
The four combinations of build and mode returned identical JSON bytes on
170 cases on Mac and 176 on Linux. Each mode kept its physical plans across
versions. Between modes, 11 synthetic cases and just one analytical case
(91 at SF1) had different physical plans on each host. At SF100 none of
the six sampled cases differed between modes.

DPhyp counters agreed with and without detailed diagnostics. Excluding
timers, the diagnostics matched across three tries and both versions on
all 170 Mac and 176 Linux cases, plus 43 single-table controls on Mac.

### Memory under pressure

Repeat the [J18 sweep](#eligibility-and-memory-checks) on both hosts. On Linux
also run the 12 original cases at 48, 64 and 96 MiB. At each limit run
`bench` for retries and `query` separately to check the answer against the
high-budget reference. Verify that a memory error exposes no output. Retry
counts cover successful `bench` runs only. Failed runs return no counters.

| Host | Case and budget pairs | DPccp failures | DPhyp failures | DPccp retries | DPhyp retries |
| --- | ---: | ---: | ---: | ---: | ---: |
| Mac | 427 | 147 | 146 | 0 | 0 |
| Linux | 463 | 147 | 146 | 0 | 1 |

Both commands failed on the same combinations in this sweep. All successful
answers matched. On each host only original case 1 at 2 MiB changed outcome,
from failure with DPccp to success with DPhyp. DPhyp preferred an order
predicted to fit in nine runs per host. The Linux retry was the same unsliced
control at 12 KiB as in [J16](#j16-binding-once-under-an-outer-limit).

The Linux J17 and J18 DPhyp builds failed on the same 146 combinations.
J18 also retried on its synthetic case 5 at 8 and 12 MiB. To check how
repeatable this was, run 12 more pairs at each limit on J19, alternating
the first mode. DPhyp succeeded on all 24 attempts with each command and
reported no retries. DPccp failed once with `bench` and four times with
`query` at 8 MiB, and once with `query` at 12 MiB. Outcomes near the limit
vary between processes with 16 threads. These repeats cannot establish a
memory improvement from the DECIMAL fix.

### Recommendation

Hold promotion until the two modes agree on the D25 cases or a separate
decision revises the error contract. Exercise aggregate placement explicitly
in both modes, including matched and discarded rows. Keep the existing
overflow expectation in force. Repeat the comparisons after any change to
placement. If `cost` switches, retain explicit `dpccp` for rollback and run
the second serial and parallel join, subquery and differential test legs
with it so both planners remain covered.

## J20 preserving aggregate placement errors

[ADR 0044 J20](adr/0044-dphyp-join-order.md#j20-preserving-aggregate-placement-errors)
keeps D25's error behavior. A partial can evaluate an argument on a row
that a join would discard. If evaluating that row could fail, preserve
the early decision about placing the partial. That includes the cases in
which the optimizer decides to keep the computation above the join.

### Error checks

On J19 (`8e1217f8`), running the unchanged
[placement file](../tests/slt/cases/aggregates/placement.slt) with explicit
DPhyp failed on the overflow statement in both serial and parallel tests.
With J20 the same file passes. Both runs now belong to the regular test suite.

Repeat the [D25 comparison](#why-promotion-is-blocked) on both hosts with
the J19 and J20 static binaries. Include `greedy` as a fourth mode.

| Statement | J19 DPhyp | J20 DPhyp | Both builds with cost, DPccp or greedy |
| --- | --- | --- | --- |
| BIGINT multiplication before a join discards rows | Three groups | Overflow | Overflow |
| Control with a distinct count blocking placement | Three groups | Three groups | Three groups |

Every successful run returned the same three groups. Each error left
standard output empty. The Parquet regression also checks the DECIMAL cast
on matching and disjoint inputs. The error now matches DPccp even when
100.00 fits the declared DECIMAL(5,2) source. With placement blocked,
disjoint inputs return no rows and matching inputs still raise the error.

### Comparison method

The first analytical set is derived from the TPC-H Benchmark and is not comparable to
published TPC-H Benchmark results, as this implementation does not comply with all
requirements of the TPC-H Benchmark. The second is derived from the TPC-DS Benchmark and
is not comparable to published TPC-DS Benchmark results, as this implementation does
not comply with all requirements of the TPC-DS Benchmark.

Use the [J19 cases](#comparing-the-modes) and [host settings](#method).
Compare J20 DPccp, J19 DPhyp and J20 DPhyp. Discard one warm-up per mode.
Run six measured rounds, using each possible order once. Compare per-query
medians and report their geometric mean ratios. Lower is better. Check
answers, physical plans, three detailed attempts and matched memory limits
separately. Linux verification runs on separate cores on the other NUMA node.

### Cost of the placement check

The first version read Parquet statistics separately for each argument.
On the Mac second set at SF1, planning cases 4, 11, 49 and 80 took an extra
11.8, 3.7, 1.7 and 2.2 ms respectively compared with J19. The time was spent
in provisional planning. None of those cases changed physical plan.

Use the [J17 cache](#j17-sharing-column-statistics) for this check. On case 49
the extra time disappeared in a focused repeat. In the other three cases an
outer LIMIT already forced a rebind. Defer the check until that decision is
known, retaining the original input in case group-filter pushdown removes the
last provisional component. In the full rerun the planning differences on
the same four cases were −0.1, +0.5, +0.4 and +0.5 ms.

### Six-round comparison

Each cell compares J20 DPhyp with the named baseline. DPccp uses the same
J20 binary. J19 uses explicit DPhyp on `8e1217f8`. Use the same definitions
and exclusions for zero-byte peaks as in [J19](#comparing-the-modes).

| Host and set | Plan vs DPccp | Execute vs DPccp | Total vs DPccp | Peak vs DPccp | Plan vs J19 | Execute vs J19 | Total vs J19 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Mac original | 0.952 | 0.785 | 0.723 | 1.005 | 1.015 | 1.000 | 1.003 |
| Linux original | 1.079 | 0.879 | 0.865 | 0.919 | 0.973 | 1.040 | 1.047 |
| Mac J12 | 1.080 | 1.039 | 1.032 | 1.011 | 1.009 | 1.019 | 1.015 |
| Linux J12 | 0.983 | 0.994 | 0.993 | 1.010 | 0.889 | 0.971 | 0.955 |
| Mac J16 | 1.156 | 0.990 | 1.020 | 1.015 | 1.010 | 0.999 | 1.004 |
| Linux J16 | 1.127 | 0.983 | 1.012 | 1.014 | 0.899 | 0.961 | 0.955 |
| Mac J18 | 1.296 | 0.994 | 1.015 | 1.000 | 0.993 | 0.995 | 1.000 |
| Linux J18 | 1.413 | 0.993 | 1.009 | 1.001 | 0.965 | 0.998 | 0.994 |
| Mac first SF0.1 | 1.066 | 1.002 | 1.005 | 0.999 | 1.002 | 0.999 | 0.999 |
| Linux first SF100 | 1.081 | 0.990 | 0.991 | 1.004 | 0.974 | 1.004 | 1.004 |
| Mac second SF1 | 1.025 | 0.999 | 1.000 | 1.000 | 1.025 | 0.999 | 1.000 |
| Linux second SF1 | 1.032 | 0.997 | 0.998 | 1.008 | 0.988 | 1.007 | 1.005 |
| Linux second SF100 sample | 1.049 | 1.019 | 1.020 | 1.001 | 0.975 | 1.008 | 1.007 |
| Mac single-table control | 1.036 | 1.000 | 1.002 | 0.999 | 1.000 | 0.998 | 0.999 |

The original synthetic set still benefits from DPhyp. Planning was more
expensive on the J18 cases, which exercise searches below a fixed INNER
join. On both hosts the total time for that set was within 2% of DPccp.
No timed query used a memory retry.

### Checking the slower cases

The Mac J12 set exceeded the 1.03 execution threshold against DPccp.
The Linux original set exceeded it against J19. Repeat all four synthetic
sets for 30 balanced rounds per host. The extra execution time did not
repeat. On Mac the J16 and J18 sets still took 3.8% and 3.5% longer overall
than DPccp, including planning.

| Set | Mac execution vs DPccp | Linux execution vs DPccp | Mac execution vs J19 | Linux execution vs J19 |
| --- | ---: | ---: | ---: | ---: |
| Original | 0.785 | 0.856 | 0.999 | 0.995 |
| J12 | 0.995 | 1.006 | 0.991 | 0.970 |
| J16 | 1.010 | 0.993 | 0.985 | 0.972 |
| J18 | 1.019 | 0.989 | 1.009 | 0.986 |

Three individual Linux comparisons exceeded both 10% and 50 ms. None of
these queries completed a search or changed physical plan. Repeat cases
28, 39, 70 and 74 of the second set at SF1 for 24 rounds and the full
six-case sample at SF100 for 12 rounds. The SF100 execution ratio against
DPccp fell from 1.019 to 0.997. None of the three differences remained
above both thresholds.

| Second set | Baseline | First ratio | Extra ms | Repeat ratio | Extra ms |
| --- | --- | ---: | ---: | ---: | ---: |
| SF1 case 70 | DPccp | 1.173 | 61.0 | 1.018 | 5.3 |
| SF1 case 74 | J19 DPhyp | 1.135 | 106.9 | 1.034 | 24.9 |
| SF100 case 71 | DPccp | 1.112 | 180.4 | 0.987 | −20.7 |

SF1 case 28 still took 43.4 ms longer than J19 DPhyp in the repeat.
Both J20 modes were within 1% of each other and neither searched any
region. A further 24 rounds using the final build and adding the J19
DPccp control measured 368.5 ms for J19 DPccp, 362.0 ms for J19 DPhyp
and 367.3 ms for J20 DPhyp. These measurements do not isolate a cause
for the earlier difference.

### Plans and answers

Compare all four combinations of J19 and J20 with DPccp and DPhyp.
All JSON answers agreed across modes and versions on 170 Mac and 176 Linux
cases. Physical plans stayed the same within each mode across versions.
The two modes differed on 11 synthetic cases and just one analytical case
(91 at SF1) per host. The six cases at SF100 in the second set were selected
for search activity. None differed in physical plan between modes.

DPhyp search counters agreed with and without diagnostics. The counts
of searches, order changes and rebinds stayed at the [J19 values](#comparing-the-modes).
For example, on each host only five of the 99 second-set SF1 queries
completed a search and two kept a different order. The other cases
include 63 direct decisions and 23 rebinds.

Excluding timers, only cases 5 and 11 of the first set changed detailed
diagnostics on each host. Both already required a DPccp rebind. J19
stopped at `unsafe_compute` and `unsafe_filter` respectively. J20 requests
the rebind at `placement` with `aggregate_placement` before the first
traversal. All three attempts agreed. The 43 Mac single-table controls
kept their decisions.

After timing, a lint fix made a pointer comparison explicit and the test
helper began checking for a missing argument. Repeating the answer and plan
comparisons on both hosts and the diagnostic comparison on Mac confirmed
that these edits changed none of those results.

### Matched memory limits

Repeat the [J19 budget sweep](#memory-under-pressure) with J20. Verify each
successful query against the high-budget answer and check that failed queries
emit no rows. Count retries only on successful `bench` runs. DPhyp had no
additional failures in the main sweep.

| Host | Pairs | DPccp failures, bench / query | DPhyp failures, bench / query | DPccp / DPhyp retries |
| --- | ---: | ---: | ---: | ---: |
| Mac | 427 | 147 / 147 | 146 / 146 | 0 / 0 |
| Linux | 463 | 148 / 147 | 146 / 146 | 0 / 2 |

Original case 1 at 2 MiB again succeeded only with DPhyp on both hosts.
On Linux, DPhyp retried J16 case 16 at 12 KiB and J18 case 5 at 4 MiB.
On the latter, DPccp failed in `bench` and succeeded in `query`. Repeat
that case 16 times per configuration, alternating which mode runs first.

| Build | Threads | Limit | DPccp failures, bench / query | DPhyp failures, bench / query |
| --- | ---: | ---: | ---: | ---: |
| J19 | 16 | 4 MiB | 6 / 5 | 2 / 3 |
| J20 | 16 | 4 MiB | 4 / 5 | 1 / 4 |
| J20 | 1 | 4 MiB | 0 / 0 | 0 / 0 |
| J20 | 16 | 8 MiB | 2 / 3 | 1 / 1 |

At 4 MiB with 16 threads, both builds had pairs where only DPhyp failed
and pairs where only DPccp failed. On J20, three `query` pairs failed only
with DPhyp and four only with DPccp. Each successful answer matched.
The single-threaded control was stable. This variability limits what a
single sweep can establish about memory near the limit.

### Decision after J20

The D25 discrepancy that blocked J19 is resolved. Keep `cost` on DPccp
for this change. A separate promotion decision should weigh the synthetic
gains against the limited search coverage on the analytical sets, the
planning cost on small queries and the variability near the memory limit.
Keep explicit DPccp coverage and a rollback path if the default changes.

## J21 making DPhyp the default

The first analytical set is derived from the TPC-H Benchmark and is not comparable to
published TPC-H Benchmark results, as this implementation does not comply with all
requirements of the TPC-H Benchmark. The second is derived from the TPC-DS Benchmark and
is not comparable to published TPC-DS Benchmark results, as this implementation does
not comply with all requirements of the TPC-DS Benchmark.

### What changes

Omitting `--join-order` or passing `cost` now selects the same post-unnesting
search as `dphyp`. The benchmark still records the requested name, so compare
against explicit `dpccp` when testing a regression. The planner can still
choose DPccp up front or rebind once if it cannot verify a provisional
order. A separate execution retry can request DPccp after a memory failure.

Run the [D25 probe and control](#j20-preserving-aggregate-placement-errors)
on J20 and J21 with the flag omitted and with each of the four explicit
modes. Check batches of 65,536 and 1,000 rows on one thread and 1,000 rows
on four threads. All 60 checks per host agreed on the overflow and the
successful control.

### How the default was measured

Use the [J19 cases](#comparing-the-modes) and [host settings](#method).
Compare both explicit cost planners on J20 (`e30c44c8`) and J21, and add
the J21 default and explicit `cost`. Check answers and physical plans
separately from timings. Compare ordinary search counters and three detailed
attempts for each of the three J21 selections of DPhyp, excluding timers.
Include the 43 single-table controls on Mac only for timing and diagnostics.

Time the default against explicit DPccp on the same J21 static binary.
Discard a warm-up pair and alternate which runs first for six measured
pairs. Report geometric means of per-query median ratios. Lower is better.
Planning includes binding and optimization. Omit zero-byte peaks from the
memory ratio only. Linux verification runs on separate cores on the other
NUMA node. The six cases in the second SF100 sample were selected for search
activity and do not represent the full set.

### What the default searched

All six combinations agreed on answers for 170 Mac and 176 Linux cases.
Each explicit planner kept its physical plans across versions. The J21
default, explicit `cost` and explicit `dphyp` agreed on every physical plan.
Compared with DPccp, the default changed 11 synthetic plans and one
analytical plan per host (case 91 of the second set at SF1).
The default and both explicit selections of DPhyp agreed on search
counters and detailed decisions on both hosts. The Linux pause came
during diagnostics, after timing. Repeating the answer and plan checks
on the final builds after formatting and test changes reproduced the
results on both hosts.

The counts below refer to statements where a search completed, where a new
order replaced the provisional one and where the planner rebound the whole
statement with DPccp. Changing the provisional order can lead to the same
physical plan as DPccp.

| Host and set | Cases | Searched | Changed | Rebinds | Plan | Execute | Total | Peak |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Mac original | 12 | 11 | 5 | 1 | 0.973 | 0.762 | 0.705 | 1.008 |
| Linux original | 12 | 11 | 5 | 1 | 1.116 | 0.853 | 0.836 | 0.923 |
| Mac J12 | 12 | 1 | 0 | 1 | 1.048 | 1.010 | 1.016 | 1.011 |
| Linux J12 | 12 | 1 | 0 | 1 | 1.006 | 0.978 | 0.984 | 1.010 |
| Mac J16 | 16 | 2 | 0 | 9 | 1.161 | 0.995 | 1.025 | 1.015 |
| Linux J16 | 16 | 2 | 0 | 9 | 1.141 | 1.028 | 1.039 | 1.014 |
| Mac J18 | 9 | 5 | 5 | 4 | 1.310 | 1.014 | 1.032 | 1.001 |
| Linux J18 | 9 | 5 | 5 | 4 | 1.337 | 1.025 | 1.039 | 1.002 |
| Mac first SF0.1 | 22 | 3 | 0 | 6 | 1.082 | 0.996 | 0.999 | 1.001 |
| Linux first SF100 | 22 | 3 | 0 | 6 | 1.082 | 0.999 | 1.000 | 1.000 |
| Mac second SF1 | 99 | 5 | 2 | 23 | 1.020 | 1.003 | 1.004 | 1.000 |
| Linux second SF1 | 99 | 5 | 2 | 23 | 1.027 | 1.009 | 1.010 | 1.001 |
| Linux second SF100 sample | 6 | 5 | 1 | 1 | 1.044 | 0.910 | 0.911 | 0.994 |
| Mac single-table control | 43 | 0 | 0 | 0 | 1.026 | 0.999 | 1.001 | 1.000 |

On the original synthetic set, execution fell by 24% on Mac and 15% on
Linux. The gain is smaller where the planner rarely gets to search. On
the 99-query set, only five statements completed a search and two kept
a new order. Summing per-query medians, planning this set took an extra
15.3 ms on Mac and 50.2 ms on Linux. On the nine J18 cases, the 31–34%
planning overhead amounts to 0.53 ms on Mac and 2.70 ms on Linux. End-to-end
time increased by 3.2% and 3.9% respectively.

### Execution checks

All sets were within the [1.03 execution threshold](adr/0044-dphyp-join-order.md#verification-and-promotion).
No timed statement needed an execution retry. Two cases in the second set
at SF1 on Linux took over 10% and 50 ms longer. Case 11 rebound with DPccp
and case 94 completed no search. Neither changed physical plan.

Repeat those cases for 32 alternating pairs on the same cores. Neither
execution slowdown persisted. The extra planning work on case 11 did
persist. Median planning time was 54.0 ms with the default and 46.2 ms
with DPccp in the repeat.

| Case | First execution ratio | Extra ms | Repeat execution ratio | Extra ms |
| --- | ---: | ---: | ---: | ---: |
| 11 | 1.127 | 77.8 | 0.979 | −15.1 |
| 94 | 1.527 | 62.4 | 0.988 | −0.7 |

Two other Linux queries in the first set at SF100 exceeded 50 ms but
stayed below 10%. Case 4 added 74 ms (4.8%) and case 21 added 443 ms
(3.8%). Neither changed physical plan.

### Memory and retries

Repeat the [matched budget sweep](#memory-under-pressure) with the option
omitted and with explicit DPccp. Each successful query matched the
high-budget answer. Failed queries emitted no rows. Count retries on
successful `bench` runs only.

| Host | Pairs | DPccp failures, bench / query | Default failures, bench / query | DPccp / default retries |
| --- | ---: | ---: | ---: | ---: |
| Mac | 427 | 147 / 147 | 146 / 146 | 0 / 0 |
| Linux | 463 | 148 / 150 | 146 / 147 | 0 / 3 |

No pair failed only with the default in the main sweep. Original case 1
at 2 MiB again succeeded only with DPhyp on both hosts. On Linux the
default retried J16 case 16 at 12 KiB, J18 case 5 at 4 MiB and case 34 of
the second SF1 set at 8 MiB.

For the two Linux cases where `bench` and `query` disagreed near the
limit, repeat 16 pairs at each setting, alternating which mode runs first.

| Case | Threads | Limit | DPccp failures, bench / query | Default failures, bench / query |
| --- | ---: | ---: | ---: | ---: |
| J18 case 5 | 16 | 4 MiB | 6 / 5 | 5 / 2 |
| J18 case 5 | 16 | 8 MiB | 8 / 4 | 0 / 0 |
| J18 case 5 | 1 | 4 MiB | 0 / 0 | 0 / 0 |
| Second SF1 case 34 | 16 | 4 MiB | 4 / 1 | 0 / 0 |
| Second SF1 case 34 | 16 | 8 MiB | 0 / 1 | 0 / 0 |
| Second SF1 case 34 | 1 | 4 MiB | 0 / 0 | 0 / 0 |
| Second SF1 case 34 | 1 | 8 MiB | 0 / 0 | 0 / 0 |

The [J20 variability](#matched-memory-limits) remains visible. On J18
case 5 with 16 threads at 4 MiB, one `query` pair failed only with the
default and four failed only with DPccp. For `bench` those counts were
four and five. Both modes passed every single-threaded repeat. These
results show no consistent increase in failures, but individual parallel
runs near the limit can still fail after switching planners.

### J21 promotion recommendation

The gain on selective joins repeated on both
hosts, the D25 error stayed visible and no suite exceeded the execution
threshold. The main cost is extra planning for queries that still run
the DPccp plan. J21 proposes DPhyp as `cost` and keeps `--join-order dpccp`
available for those workloads and for investigating regressions.
The default-only failures in the parallel repeats mean the strict memory
criterion was not met in every pair. [ADR 0044](adr/0044-dphyp-join-order.md#j21-making-dphyp-the-default)
records the exception for maintainer review.
