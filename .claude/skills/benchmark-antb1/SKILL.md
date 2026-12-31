---
name: benchmark-antb1
description: Benchmark antb1 against DuckDB on queries derived from TPC-H, from one query to a full suite. Use for timing comparisons, thread scaling, finding antb1 optimization candidates or an explicitly requested before/after benchmark.
---

# Benchmark antb1

Follow the [benchmark recipe](../../../docs/recipes/benchmark-antb1.md) for commands, placement, timing boundaries,
validation and report tables. For microbenchmarks or ClickBench, use the [existing tasks](../../../docs/benchmarks.md).

## One independent comparison

- Compare the current source built with `pixi run static` to the repository's pinned DuckDB. Record the revision,
  local changes and both binary identities. Only compare revisions when the user explicitly requests before/after.
- Default to all 22 queries derived from TPC-H at SF100. Honor requested queries, scales, layouts and settings.
  Prefer validated split Parquet files. Give both engines identical file lists and memory limits, pre-read the
  files and enable DuckDB's `parquet_metadata_cache`.
- Follow [ADR 0006](../../../docs/adr/0006-test-strategy-and-data-policy.md). Keep generated inputs and answers
  private. Publish only redacted metrics and query numbers with the required disclaimer, machine and deviations.

## Threads and measurements

1. Count available physical cores per NUMA node after affinity restrictions, grouping SMT siblings. Let N be the
   largest count on one node. Use 4, 8, 16 and 32 up to N. If N is below 32 and missing, include N once.
2. Before each pair, sample background load. Bind both engines to the same least busy physical cores and memory
   on the quietest eligible node. Use one hardware thread per core. Monitor siblings and I/O contention.
3. Keep one valid pair per query and thread count. Run fresh processes sequentially, alternating which goes first.
   Record rejected attempts. Retry interference within the recipe's limits. Check answers separately.
4. Measure launch-to-exit wall seconds, query seconds including planning after setup, and whole-process CPU usage
   (100% per busy core). Use `antb1 bench --tries 1` and DuckDB's query timer. Keep profiling outside timing.

## Report

- Save per-query CSV and a Markdown report in a new ignored run directory. Show coverage and exclusions.
- Compute antb1 / DuckDB query and wall ratios and their geometric means per thread count. Higher means slower
  for antb1. Keep scales, layouts and configurations separate.
- Show one table per thread count with independent top tens by query ratio, wall ratio, antb1 wall seconds and
  antb1 CPU percentage. Show which ten queries recur most often in the query-ratio top tens across thread counts.
- Prioritize opportunities by absolute time gap, ratios, scaling and CPU usage. Separate observations from possible
  causes and suggest the next measurement. Leave code and optimization work for an explicit request.
