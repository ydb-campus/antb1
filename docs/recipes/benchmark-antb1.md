# Benchmark antb1 against DuckDB

Use this Linux procedure to find queries worth improving in the current antb1 checkout. A run compares each requested
query once per thread count against DuckDB. Default to all 22 queries derived from TPC-H at SF100. A request for
one query or a subset narrows the run. Only compare revisions [on explicit request](#explicit-beforeafter-comparisons).
For microbenchmarks and ClickBench use the [benchmark tasks](../benchmarks.md).

This workload is derived from the TPC-H Benchmark and is not comparable to published TPC-H Benchmark results, as
this implementation does not comply with all requirements of the TPC-H Benchmark.

## Prepare one run

1. Make a fresh private directory under `build/static/bench-results/` for the run. Follow
   [ADR 0006](../adr/0006-test-strategy-and-data-policy.md). Keep generated SQL, plans, raw diagnostics and answers
   out of version control, prompts and reports. Capture both output streams privately, including on failure.
   Refer to queries by number. Remove temporary inputs, results and spill files after use.
2. Run `pixi run static` (the first Arrow build may need network access). Check the output of
   `build/static/bin/antb1 version --verbose` for `static-thinlto` and Release. Use the pinned DuckDB CLI from
   `.pixi/envs/static/bin/duckdb`. Record versions, hashes of both binaries and the loaded DuckDB library,
   source revision, local changes, allocator settings and machine topology.
   Keep builds, correctness checks and profiling outside the measurements.
3. Use the pinned query generator with digest updates disabled. The following task verifies the original query
   files against [the pinned hashes](../../tests/tpch/queries.sha256) and also produces small smoke-test datasets.

   ```bash
   unset ANTB1_UPDATE_TPCH_DIGESTS
   pixi run test -R '^fixtures[.]tpch$'
   ```

   Take q01.sql through q22.sql from `build/dev/fixtures/tpch/queries/`. Preserve these originals. Prepare each
   selected statement separately as one nonblank line ending in a semicolon. Replace line breaks outside quoted
   text with spaces, handling comments before joining lines. Feed that same statement to both engines.
   `antb1 bench` treats each nonblank line as a query and numbers the single entry Q0. Retain its original ID.
4. Use the requested dataset. By default look under `~/.cache/antb1/tpch-sf<SF>/`. Prefer the validated
   `parquet-split/<table>/part-*.parquet` layout. Check the scale, all eight tables, file names and sizes against
   `parquet-split.json` manifest when available. If there is no verified split set, use a complete
   `parquet/<table>.parquet` dataset and report the fallback. Respect an explicit layout. Never combine partial
   datasets or substitute a smoke-test scale. Report missing inputs.
5. Freeze one sorted list of absolute paths per table. Record the layout, sizes and modification times, and check
   for changes before accepting results. Pre-read each file once before timing. Record cache conditions and
   whether the files fit in memory. Leave the host page cache intact. Choose one explicit memory limit in GiB
   that fits the eligible nodes and process limits with headroom. Keep it fixed across both engines and threads.

## Choose threads and place each pair

Intersect each Linux NUMA node's online CPUs with the process affinity mask. Exclude nodes outside the allowed
memory mask. Group logical CPUs by their full `thread_siblings_list` in sysfs, counting each physical core once
if any sibling is available. Count a core even when only its second hardware thread is allowed.

Let N be the largest of these per-node counts. If no cores are available, report the placement problem. Honor an
explicit thread list if it fits. Otherwise compute the default list as follows.

```python
threads = [t for t in (4, 8, 16, 32) if t <= N]
if N < 32 and N not in threads:
    threads.append(N)
```

| Maximum physical cores on one node | Threads |
| ---: | --- |
| 3 | 3 |
| 6 | 4, 6 |
| 8 | 4, 8 |
| 12 | 4, 8, 12 |
| 16 | 4, 8, 16 |
| 20 | 4, 8, 16, 20 |
| 24 | 4, 8, 16, 24 |
| 28 | 4, 8, 16, 28 |
| 32 or more | 4, 8, 16, 32 |

For each query and thread count T, consider only nodes with at least T available cores and enough local memory.
On a 16 + 24 core host, either node can serve 16 threads and only the larger node can serve 24.

1. Sample per-CPU deltas in `/proc/stat` for 1.5 seconds. Rank nodes by mean busy time per available physical core,
   including load on its SMT siblings. Track I/O wait separately. Choose the quietest eligible node and its T
   least busy cores. Pick one allowed logical CPU per core. Break ties by ascending ID.
2. Use the same `numactl --physcpubind="$cpus" --membind="$node"` prefix for both processes. Check both masks
   with that prefix and `numactl --show`. Report binding errors. Never fill a shortfall with SMT or another node.
3. Run fresh processes sequentially. Alternate the first engine by query index plus thread-count index so the
   same query changes order across thread counts. Sample load again before each launch and across each process.
   Keep unrelated work, including verification, off the selected cores.

## Time both engines

Prepare input files before starting the clocks. In these examples `pin` is the Bash array holding the binding
prefix, `t` is T, `limit` includes the GiB suffix and `tables` contains one `--table "name=path1,path2"` pair per
table. Capture stdout and stderr separately. Launch the binaries directly after building to exclude Pixi startup.

```bash
"${pin[@]}" build/static/bin/antb1 bench --queries "$one" --tries 1 --out - \
  --threads "$t" --memory-limit "$limit" "${tables[@]}"
"${pin[@]}" .pixi/envs/static/bin/duckdb -no-init -no-agent -batch -bail :memory: < "$duck_input"
```

Build DuckDB's input file locally. Set `threads` and `memory_limit` to the same values. Set
`parquet_metadata_cache=true` before registering views so DuckDB can reuse Parquet footers as antb1 does.
Record any requested override. Disable the progress bar and extension auto-install and auto-load. Give each
process a private temporary directory. Create one view per table over `read_parquet` with the exact ordered file
list, quoting paths as SQL literals. Then put `.mode trash`, `.timer on 9`, the single statement and `.timer off`
on separate lines. Only the query should produce a timer record.

| Metric | Measurement |
| --- | --- |
| Wall seconds | Monotonic time immediately before process launch through exit and reap, including setup and teardown |
| antb1 query seconds | The single JSON value at `result[0][0]` from `bench`, with an empty `antb1.failed` array |
| DuckDB query seconds | The single `real` value on the CLI's `Run Time (s)` line |
| Process CPU seconds | Per-child user plus system CPU seconds from `wait4`, including all worker threads |
| CPU usage | `100 * process_cpu_seconds / wall_seconds`. One fully busy core is 100% |

Both query intervals include parsing, planning and execution after setup and table registration. The antb1
`query --timing` flag includes setup and formatting. The `bench --plan-stats` field `execute_ns` omits parsing and
binding. Keep those diagnostics and earlier instrumented execution-only measurements out of this series.

Estimate other CPU use in core equivalents by subtracting process CPU seconds from busy seconds on the pinned
CPUs, flooring at zero and dividing by wall seconds. Measure busy time on unselected SMT siblings and I/O wait
on pinned CPUs in the same units. As a starting rule, flag a pair if either process sees more than
`max(0.75, 0.08 * T)` other busy cores, `max(0.5, 0.04 * T)` busy sibling cores or 1.25 cores of I/O wait.
For runs shorter than 20 clock ticks, use a wider load sample including 250 ms on either side of the process.
Subtract the child's CPU time only once and divide by the full sample duration. Keep the measured wall and CPU
intervals unchanged. Record thresholds and observed load. For interference, discard both measurements, wait for
load to settle and resample placement for up to two retries. Keep the first clean pair. Record exhausted retries
as contended and exclude them.

## Validate outside timing

Require successful exits, a single positive finite query time per engine, positive wall times and no query failures.
An unsupported query can produce a null antb1 timing with exit code zero. Record failures by query and kind.

Separately check the same statement on the same files with both measured binaries and settings. Use
`antb1 query --format json -f` and DuckDB's `.mode json` with timing off. Keep answers private and discard them
after comparison. Get column types with DuckDB's `DESCRIBE` outside timing. Preserve ordered JSON key-value
pairs, including duplicate names. Compare cells by position, preserving duplicate rows and NULLs. antb1 emits
DECIMAL and HUGEINT as strings. Parse exact numeric columns losslessly on both sides and leave text intact. Allow
floating-point error up to `1e-12 + 1e-9 * max(abs(a), abs(b))`. Respect ordering except within ties. For
unordered answers compare multisets. See the [test harness](../../tests/slt/README.md) for comparison semantics.
Exclude mismatches and unverified pairs and report their IDs. An incomplete run may still have useful timings.

## Report and prioritize

Save run metadata, rejected attempts, a per-query CSV and a Markdown report together. Keep each scale, layout
and engine configuration separate. Include the machine, build IDs, memory and cache settings, deviations from
standard conditions and the disclaimer above. Include thread count, query ID, node, CPU list, background load,
validation status, both engines' times and CPU usage and both ratios in the CSV.

1. Divide antb1 by DuckDB separately for query and wall seconds. Ratios above 1 mean antb1 took longer.
   For each thread count, show valid pairs / requested pairs and both geometric means over the same valid set.
   Compute `exp(mean(log(ratio)))` before rounding. With no valid pairs, report the reason and omit the mean and
   rankings for that thread count.
2. For each thread count show one table like the following, up to ten rows. Rank each column independently in
   descending order with query number ascending for ties. Show the query ID and metric in every cell.

   | Rank | Query ratio | Wall ratio | antb1 wall | antb1 CPU |
   | ---: | --- | --- | --- | --- |
   | 1 | Qn · × | Qn · × | Qn · s | Qn · % |

3. Count appearances in the query-ratio top tens, once per thread count. Show the ten most frequent queries,
   their counts, ranks by thread count and geometric mean query ratio across all their valid thread counts.
   Break count ties by higher geometric mean, then lower query number. With ten or fewer queries, every valid
   query makes the list, so recurrence alone cannot distinguish slow queries.
4. Prioritize a few queries for investigation. Compare absolute seconds lost, ratios, recurrence, CPU usage and
   scaling at matching thread counts. A large ratio on a short query can cost little time. A gap mostly in wall
   time suggests examining setup. Flat query times as threads increase warrant a scaling profile. Distinguish
   hypotheses from observations and recommend a focused follow-up. Stop before changing code.

## Explicit before/after comparisons

Only when requested, compare the specified antb1 revisions under matching conditions, including placement,
data, settings, build flavor and timing definitions. Reuse earlier measurements only when the metadata confirms
compatibility. Otherwise build the two revisions separately and interleave matched runs. Label the ratios
candidate / baseline. Values below 1 indicate an improvement. Keep those ratios separate from antb1 / DuckDB.
