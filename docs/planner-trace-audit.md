# Planner trace audit

O27 closes the [coverage roadmap](planner-decision-inventory.md#coverage-roadmap) for
[ADR 0045](adr/0045-planner-tracing.md). Use the [tracing guide](planner-tracing.md) for individual
decisions. Use this audit to judge the evidence and the cost of collecting it.

The source audit found explanations at all 273 inventoried sites. The largest remaining issue is
[disabled tracing overhead on wide joins](#join-search-with-tracing-off). The ten-input case spent
48.5% longer in search. Total time on the 43-query workload changed by less than 1% in every mode.

## What coverage means

The [inventory](planner-decision-inventory.md) has **273 covered sites, 0 partial and 0 silent** across
11 areas. It checks all 29 logical step positions, including repeated passes. The source check matches
361 distinct decision labels to their emitting files. Seven additional recorder labels link the
events. Several sites can use the same label. A new silent branch is invisible to the checker until
someone inventories it.

The audit found omissions within existing sites and corrected them without adding new site IDs.

- A successful `binding.check_supported` covers reachable blocks. The post-bind syntax check now
  reports a named or deferred window in an unused CTE as `binding.window_execution`.
- `cost.directed_build` now exposes cases where the original plan must change its build side before
  pricing. Compare `proposed_left` and `build_left` when `input_override=1`.
- A rule or scope filter could consume node IDs for omitted decisions. The recorder could then lose a
  requested ID and report truncation despite enough room for every selected event. Evidence producers
  now check selection before assigning those IDs. On an 80-alias inner join with greedy ordering,
  `--trace-rule bind_block --trace-limit 128` produced 42 records on both #556 and the candidate.
  The selected block went from node ID zero to one and the drop count went from 912 to zero.
- The last available slot can go to `physical.build`. The session now counts selected operator evidence
  already captured by that profile, including when a physical EXPLAIN ends there.
- `physical.late_gate` keeps thresholds and comparison results. It no longer exports `bounded_keep`,
  which could equal a small literal `LIMIT`.

### What the synthetic runs reached

For each of the eight queries in the measurement script, run `query` and logical `explain` with
`cost`, `dpccp` and `greedy`. This gives 48 invocations per mode. The results and plans matched
the control byte for byte with tracing off and in all four traced modes. The modes below use
`--trace-out` with default anonymous labels.

| Mode | Distinct decision labels | Label, outcome and reason combinations | Events |
| --- | ---: | ---: | ---: |
| Summary | 6 | 7 | 2,120 |
| Decisions | 163 | 307 | 9,591 |
| Search | 182 | 353 | 32,203 |
| Search with all snapshots | 182 | 353 | 33,649 |

The [inventory reader](../tools/planner_trace/inventory.py) recognized all 192 recordings. Every
mode visited all 29 step positions, including skips. No recording was incomplete and no decision
label had an empty reason. The most detailed runs exercised **182 of 361** decision labels. That
leaves 179 labels unobserved by this sample. The site counts above are a source audit. They say
nothing about how frequently those branches run.

Three further cases covered a parse error, a missing column and an unsupported named window in an
unused CTE. Each preserved exit status, stdout and stderr. The private test names and invalid input
marker were absent from the recordings.

## Measuring overhead

The control is `f7cbc047`, the last commit before trace implementation in #545. The candidate is
`d5e90ec9` in this PR. Its package label includes `-dirty` because the measurement script was
untracked at build time. The compiled sources matched the commit. Both builds used the same lockfile,
static Release packages with ThinLTO, Clang 23.1.6 and Arrow 26.0.1. Measurements used an Apple M4 Pro with
14 cores and 48 GiB on macOS 26.7.3. All queries used one thread and `--join-order cost`.
These local measurements apply to this host and concurrency level.

### Workload runs

`antb1 bench` times `Session::Execute`, including synchronous trace delivery. It excludes registration,
recorder construction, final file close and printing results. All arms use `--plan-stats`. Bind includes
optimization and search. The separate search column is a subset of bind. Workload tracing omits operator
trees, storage details, cost evidence and snapshots. No cache drops were requested.

The [measurement script](../tools/planner_trace/measure.py) compares four modes in balanced blocks of
four rounds. Each mode occupies every position once and follows every other mode once per block. A
round discards the first try of each query in each mode and sums the remaining per-query medians.
The tables give the median sum in milliseconds and the median paired percentage change from the
control, with the 25th and 75th percentiles in brackets. Paired changes divide each round by its own
control before aggregation. Each phase has its own median.

The script checks every try for equal non-timing statistics, including search counters, fallbacks and
memory peaks. It also checks trace continuity, completeness and known labels outside the timer. These
checks cannot establish answer equivalence on a workload that discards results.

**Eight synthetic queries**, 20 rounds, 16 tries each. The fixture exercises aggregates, a six-way inner
join, a left join chain, correlation, sharing, UNION ALL and NOT IN.

| Mode | Total ms | Paired change | Bind ms | Search ms | Execute ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| Pre-tracing | 1.995 | — | 0.245 | 0.069 | 1.712 |
| Off | 2.023 | +1.56% [+0.62, +2.20] | 0.262 | 0.082 | 1.724 |
| Summary | 2.417 | +20.84% [+20.18, +21.38] | 0.578 | 0.106 | 1.770 |
| Decisions | 3.689 | +84.82% [+83.89, +88.44] | 1.554 | 0.474 | 2.077 |

**ClickBench on the local hits_0 file**, all 43 queries, 12 rounds, 4 tries each.

| Mode | Total ms | Paired change | Bind ms | Search ms | Execute ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| Pre-tracing | 1,466.241 | — | 2.989 | 0.027 | 1,462.490 |
| Off | 1,461.484 | -0.28% [-0.38, +0.11] | 3.110 | 0.044 | 1,457.660 |
| Summary | 1,468.235 | +0.06% [-0.23, +0.74] | 5.415 | 0.195 | 1,461.852 |
| Decisions | 1,467.740 | +0.02% [-0.21, +0.24] | 8.090 | 0.337 | 1,458.574 |

Execution dominates the real workload. All three paired ranges for total time include zero. Binding
and optimization still took 4.55% longer with tracing off. The search baseline across all 43 queries
is only 27 microseconds, too small to extrapolate to join-heavy workloads.

On the synthetic mix, disabled tracing increased bind time by 6.61% and search time by **19.37%**
(about 13 microseconds across eight queries). The search counters matched. This comparison measures
the net change since the pre-tracing build, including code layout. It cannot attribute the change to
any particular hook. With `--plan-stats` omitted, a separate 16-round comparison of the same
eight queries gave 2.010 ms for the control and 2.020 ms with tracing off. The paired median
change rounded to 0.0% with quartiles of -0.4% and +1.6%.

### Join search with tracing off

The aggregate times hide a larger regression as join width grows. For each width, run only
`"SELECT COUNT(*) FROM " + chain(width)` from the script. Compare control and off, alternating
which goes first for 16 rounds. Keep the workload settings above, with eight tries and one
discarded warm-up per query. All three used the `all_fit` strategy and had identical non-timing
statistics across builds.

| Inputs | Pairs | Control search ms | Off search ms | Paired search change | Paired total change |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 6 | 301 | 0.053 | 0.064 | +23.6% [+17.0, +26.8] | +2.5% |
| 8 | 3,025 | 0.283 | 0.382 | +37.3% [+30.9, +39.2] | +11.2% |
| 10 | 28,501 | 2.075 | 3.066 | +48.5% [+45.6, +49.4] | +33.9% |

The ten-input case costs about **one extra millisecond per search**. These queries join aliases
on the same key, so inferred equalities create many alternatives. The next performance investigation
should separate pair discovery, pricing and memo retention in the inner search. Keep the same
counter and plan checks when evaluating changes.

### Single queries

For the synthetic six-way join alone, time a fresh `antb1 query` process from launch to exit,
including registration, result output and closing the JSONL file. Use the same binaries and settings,
capture stdout and stderr, and verify the result and file after stopping the clock. Rotate all six
modes through each position. Discard one full rotation, then measure six rotations for 36 samples
per mode. File sizes are approximate because the number of digits in timings varies.

| Mode | Wall ms | Paired change | Events | File size |
| --- | ---: | ---: | ---: | ---: |
| Pre-tracing | 6.255 | — | — | — |
| Off | 6.399 | +1.7% [-8.2, +7.5] | — | — |
| Summary | 6.493 | +3.4% [-2.6, +8.4] | 48 | 14 KB |
| Decisions | 6.931 | +12.7% [+8.1, +20.5] | 644 | 235 KB |
| Search | 19.648 | +216.5% [+203.9, +231.5] | 9,607 | 3.87 MB |
| Search with `--trace-plans all` | 19.917 | +220.2% [+211.0, +231.8] | 9,679 | 3.89 MB |

Process startup makes these timings sensitive to noise. The single-query decision stream includes
operator and storage evidence. Use the workload measurements above for in-process timing.

## When a trace fills up

Use `explain --analyze --trace decisions` with the generated edge fixture. For the grouped CTE in
[the measurement script](../tools/planner_trace/measure.py), compare two shapes.

- Start with `SELECT COUNT(*) AS n FROM g a0`. Add a LEFT JOIN of each alias `a1` through `a127`
  to the preceding alias on equal `k`. Finish with `WHERE a0.k < 2000000000`.
- Under one copy of the CTE, join 64 copies of the script's `READER` query with `UNION ALL`.

| Shape | Detail | Events including finish | Statistics | Sharing | `select_producer` | Dropped |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| 128 aliases | Default limit | 100,001 | 98,595 | 0 | 0 | 262,623 |
| 128 aliases | `--trace-limit 1000000` | 368,634 | 353,104 | 1,960 | 4 | 0 |
| 128 aliases | `--trace-rule select_producer` | 87 | 0 | 14 | 4 | 0 |
| 64 branches | Default limit | 15,929 | 1,858 | 2,161 | 7 | 0 |
| 64 branches | `--trace-rule select_producer` | 55 | 0 | 15 | 7 | 0 |

In the longer trace the first sharing event was number 178,887. The complete file occupied about
127 MB. Filtering preserved every producer selection in about 26 KB. Summary events such as trial
boundaries remain. Check `statement.finish` before interpreting a missing rule. The terminal event
has a reserved slot. Once the budget is exhausted the engine can skip optional collection, so adding
`dropped` to the recorded count cannot reconstruct an unlimited trace.

## Reproducing the comparison

Build each revision in its own checkout with `pixi run static` and use the packaged executables.
On macOS, `COPYFILE_DISABLE=1 pixi run static` keeps AppleDouble metadata out of the archive.
Set `BEFORE` and `AFTER` to the two packaged binary paths. From the candidate checkout run the
following commands with Python 3.11 or newer. The last command requires the local ClickBench cache
from `pixi run fetch-data`. The script makes no downloads.

```bash
pixi run test -R '^fixtures[.]generate$'
python3 -B tools/planner_trace/inventory.py --gaps
python3 -B -m tools.planner_trace.measure --control "$BEFORE" --candidate "$AFTER" \
  --edge build/dev/fixtures/edge.parquet --rounds 20 --tries 16
python3 -B -m tools.planner_trace.measure --control "$BEFORE" --candidate "$AFTER" \
  --clickbench "$HOME/.cache/antb1/clickbench" --rounds 12 --tries 4
```

The script prints aggregate times and paired changes only. It keeps sidecars in a private temporary
directory for validation and deletes them after use. Follow [ADR 0006](adr/0006-test-strategy-and-data-policy.md)
for workload data. Never share workload traces, including redacted ones.
