# Measuring shared subplans and probe row filters

How much does a probe filter save if the join runs once, and how much if each reader runs it
again? [ADR 0031](adr/0031-runtime-knobs.md#k6-b-implementation) adds a global switch for
[shared materialization](adr/0030-shared-sub-plans.md). Use the same binary and logical plan
to measure both decisions together. For a single join, see the
[probe filter comparison](probe-filter-comparison.md).

## Run a comparison

Run `pixi run check` for the synthetic fixture and `pixi run static` for the standalone package.
The example uses the macOS path and Python 3.11 or newer. It registers 100 copies of the same
small file as one input. Eleven readers of the same aggregate cross the threshold of ten
million avoided input rows without generating a large dataset.

```bash
umask 077
fixture=build/ci/fixtures/hits_like.parquet
probe=$(python3 -c 'import sys; print(",".join([sys.argv[1]] * 100))' "$fixture")
python3 - <<'PY' | python3 -B tools/knob_bench.py --interaction \
  --binary build/static/package/antb1-0.1.0-darwin-arm64/antb1 \
  --queries - --table "p=$probe" --table "d=$fixture" --threads 4 --memory-limit 4GiB \
  --batch-size 65536 --join-order cost --rounds 24 > build/sharing-comparison.json
join = "SELECT COUNT(*) AS n FROM p JOIN d ON p.UserID=d.UserID WHERE d.CounterID=62"
other = "SELECT COUNT(*) AS n FROM p WHERE CounterID>0"
readers = " UNION ALL ".join(["SELECT n FROM g"] * 11)
print(f"WITH g AS ({join}) {readers}")
print(f"WITH g AS ({join}) {readers} UNION ALL {other}")
print(f"WITH g AS ({other}) {readers} UNION ALL {join}")
PY
```

For private inputs use `--queries FILE`, one complete statement per nonblank line. Keep the
executable, inputs and settings fixed and the reports private. The driver checks binary identity,
build metadata, data size and effective settings. Equal file sizes cannot rule out changed data.
It omits SQL, plans, file paths and results from the report. Follow
[ADR 0006](adr/0006-test-strategy-and-data-policy.md) when sharing measurements.

## Read the report

Each label gives the global `probe_row_filter` policy first and `shared_subplans` second.
`A` means `auto`, `O` means `off`. For example, `AO` keeps the ordinary probe filter eligible
and recomputes each reader's input. Both policies run the same sharing search.

The driver profiles all four combinations using `explain --analyze` and checks the output
schema and row count. The `reads` field records only retained decisions. A read can precede
a later decline, so use the separate profiles to check work and fallbacks.

| Outcome | What gets timed |
| --- | --- |
| `interaction` | All four combinations. Both settings were read throughout. |
| `partial` | All four combinations. The probe setting is unread under one sharing policy. That pair is a control for run variation. |
| `sharing_only` | A fresh pair of strict sharing runs without a probe setting. Neither sharing policy had an eligible probe filter. |
| `no_sharing` | Nothing. No execution consulted the sharing switch. |

Before timing, the driver compares each measured configuration's JSON answer byte for byte
against the default run, including order. Unordered output or a tie at a limit can stop the run.
It checks retained settings again on every query and benchmark invocation. Only the unread
control cells in a partial comparison omit `--knobs-strict` during these checks.

Each observation uses a fresh `bench --tries 1 --plan-stats` process. Timing covers parsing
through execution and excludes table registration, separate profiling and answer formatting.
Discard one warm-up per configuration. Run a multiple of four measured rounds, at least eight
and eight by default. In each four-round block every configuration occupies every position once
and follows each of the others once within a round. Sharing-only pairs alternate which runs first.

- `arms` contains median seconds and median peak tracked bytes plus every sample in round order.
  Separate profiles include scan and filter counters, `shared_rows`, `shared_ns`,
  `shared_fallbacks` and `shared_window_fallbacks`.
- `effects` compares `off` with `auto` at each fixed setting of the other switch. A positive
  change means turning the switch off was slower.
- `interaction` is `100 × ((OO / AO) / (OA / AA) − 1)` using elapsed seconds within one round.
  A positive value means disabling the filter costs a greater percentage when sharing is off.
  Compute ratios before summarizing. `delta_pct` is the median and `quartiles_pct` spans the
  middle half of the rounds. These quartiles describe the spread of the measured changes.

## Measurements on 2026-12-19

Apple M4 Pro, 14 CPU cores, 48 GiB, macOS arm64. One static ThinLTO Release build at
`d677c382` with Clang 23.1.6 and Arrow 26.0.1. Local Parquet files, 4 threads, 65,536-row
batches, a 4 GiB budget and `cost` search. Warm filesystem cache, one query at a time,
no refresh or concurrent streams. All times are medians in seconds. Peak memory is the
median of peak tracked bytes converted to MiB. Every timed configuration matched the default
answer. Retry and join-search fallback flags agreed across samples within each comparison.

### Synthetic examples

Each example above ran for 24 measured rounds.

| Location of join | AA | AO | OA | OO | Filter off with sharing | Filter off without sharing | Interaction (middle 50%) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Inside the repeated aggregate | 0.00999 | 0.07793 | 0.01273 | 0.10229 | +28.9% | +31.4% | +3.6% (−2.2 to +6.7) |
| Inside, with a separate scan | 0.01559 | 0.08188 | 0.01800 | 0.10784 | +18.2% | +31.6% | +11.8% (+8.8 to +19.5) |
| Outside the repeated aggregate | 0.01573 | 0.06419 | 0.01866 | 0.06919 | +19.2% | +3.5% | −10.3% (−15.8 to −3.4) |

With the join inside the producer, disabling sharing raised the number of ordinary filters
from one to eleven. Both the cost and the saving repeat. Adding a separate scan made the
filter account for a smaller fraction of time when the join ran once. Repeating the join
made the filter more valuable relative to total time.

Moving the join outside the repeated aggregate reversed the interaction. The single filter
dropped 975,100 rows with either sharing policy. Repeating unrelated work reduced the
percentage of total time that the filter saved. In all three cases the peak was 0.39 MiB
with the filter enabled and 0.45 MiB with it disabled.

### Queries derived from TPC-H

This workload is derived from the TPC-H Benchmark and is not comparable to published TPC-H Benchmark results,
as this implementation does not comply with all requirements of the TPC-H Benchmark.

Of the 22 SF10 queries, only Q15 qualified for a sharing comparison. The probe setting was
unread. Over eight pairs, disabling sharing raised the time from 0.24545 to 0.47338 seconds
(+92.9%, middle half +91.9% to +93.6%) and the peak from 35.5 to 45.1 MiB. Q02 and Q11
also had no eligible sharing group in a separate check on split SF100 files. Neither the
SF10 screen nor these two follow-ups provided a joint timing.

### Queries derived from TPC-DS

This workload is derived from the TPC-DS Benchmark and is not comparable to published TPC-DS Benchmark results,
as this implementation does not comply with all requirements of the TPC-DS Benchmark.

An initial `AA` profile of each of the 99 SF10 queries found 17 that read the sharing setting.
Those 17 went through the four-configuration eligibility check and eight measured rounds per
timed comparison. The other 82 were outside the timing sample. This screen can miss a query
that would first consult a setting on a different execution path.

Three queries read both switches. Times and peak MiB use the same order of configurations.

| Query | AA | AO | OA | OO | Peak MiB (AA / AO / OA / OO) |
| --- | ---: | ---: | ---: | ---: | ---: |
| Q23 | 1.51789 | 2.95547 | 1.52015 | 2.96678 | 2247.5 / 2220.0 / 2247.4 / 2224.6 |
| Q24 | 0.20494 | 0.39782 | 0.20948 | 0.40718 | 165.2 / 165.9 / 167.9 / 168.3 |
| Q64 | 0.49025 | 0.96395 | 0.58265 | 1.15184 | 148.3 / 148.9 / 148.6 / 149.0 |

| Query | Sharing off, filter auto | Sharing off, filter off | Filter off, sharing auto | Filter off, sharing off | Interaction (middle 50%) |
| --- | ---: | ---: | ---: | ---: | ---: |
| Q23 | +94.5% | +94.9% | +0.2% | +0.3% | +0.3% (−0.1 to +0.6) |
| Q24 | +94.2% | +93.7% | +2.3% | +2.0% | −0.3% (−0.9 to +0.2) |
| Q64 | +96.6% | +97.4% | +18.7% | +19.4% | +0.6% (+0.3 to +1.0) |

Sharing nearly halved the time in these three cases. The filter's effect varied much more
between queries than between sharing policies. In Q23, sharing raised peak memory by 27.5 MiB
with the filter on `auto`. The time improvement alone would miss that trade-off.

The other 14 comparisons used only the sharing switch. Peak MiB follows `auto` / `off` order.

| Query | Auto | Off | Change (middle 50%) | Peak MiB |
| --- | ---: | ---: | ---: | ---: |
| Q02 | 0.06736 | 0.12942 | +93.4% (+91.9 to +93.6) | 20.4 / 20.5 |
| Q04 | 0.82004 | 0.84038 | +2.4% (+2.1 to +2.6) | 297.6 / 252.5 |
| Q11 | 0.33863 | 0.40902 | +20.3% (+19.7 to +21.4) | 165.3 / 127.7 |
| Q14 | 0.50546 | 1.10785 | +119.4% (+118.9 to +119.5) | 92.0 / 90.6 |
| Q27 | 0.21590 | 0.58545 | +171.7% (+170.9 to +172.4) | 38.7 / 36.4 |
| Q31 | 0.49565 | 1.88727 | +281.2% (+279.6 to +281.5) | 73.7 / 90.6 |
| Q36 | 0.16612 | 0.47973 | +190.2% (+187.9 to +192.4) | 46.2 / 46.5 |
| Q39 | 0.18645 | 1.92630 | +932.1% (+925.8 to +936.2) | 566.8 / 1791.6 |
| Q44 | 0.15759 | 0.29187 | +85.4% (+84.4 to +86.0) | 29.3 / 34.3 |
| Q47 | 0.30190 | 0.85526 | +183.7% (+181.4 to +184.6) | 75.1 / 101.4 |
| Q57 | 0.14908 | 0.40804 | +173.7% (+170.7 to +175.3) | 113.3 / 145.4 |
| Q59 | 0.39865 | 0.76307 | +91.4% (+91.2 to +92.1) | 64.3 / 67.2 |
| Q74 | 0.34481 | 0.45167 | +31.1% (+29.9 to +31.5) | 214.1 / 176.5 |
| Q75 | 0.37661 | 1.14039 | +202.7% (+201.7 to +203.2) | 347.2 / 552.4 |

Across all 17 queries, disabling sharing with the probe filter at its default increased
elapsed time in every comparison. The median of the 17 paired changes was +96.6%. This
summary gives every eligible query equal weight and excludes the other 82. In Q39, sharing
cut peak memory by more than 1 GiB. In Q04, it cost an extra 45.1 MiB for a small time gain.

## Recommendation for ADR 0031

Keep both defaults at `auto`. The sharing results support the existing policy on this machine.
Investigate the cases where a small time saving costs a higher peak under tighter budgets.
The [per-join results](probe-filter-comparison.md#follow-up-measurements) also give reasons
to investigate filter cost at individual sites. Adding the two switches' percentages would
miss how often each operation runs.

The measurements support accepting the runtime knob interface for controlled comparisons.
They cover one host, single-query runs and the tested budgets. They cannot establish a
universal threshold or predict concurrent performance. A maintainer decides the ADR status.
