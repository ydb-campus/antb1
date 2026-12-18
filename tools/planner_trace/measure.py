"""Compare static pre-tracing and candidate packages locally. Print aggregate timings only."""

from __future__ import annotations

import argparse
import json
import subprocess
import tempfile
from pathlib import Path
from statistics import median, quantiles

from tools.planner_trace import inventory

# Four balanced orders. Each mode occupies every position once and follows every other mode once.
MODES = ("control", "off", "summary", "decisions")
ORDERS = ((0, 1, 3, 2), (1, 2, 0, 3), (2, 3, 1, 0), (3, 0, 2, 1))


def chain(count, source="t", key="i32", join="JOIN"):
    return f"{source} a0" + "".join(f" {join} {source} a{i} ON a{i - 1}.{key} = a{i}.{key}" for i in range(1, count))


GROUP = "WITH g AS (SELECT i32 AS k, COUNT(*) AS n FROM t WHERE i32 > 121617 GROUP BY i32) "
READER = "SELECT COUNT(*) FROM g a JOIN g b ON a.k = b.k WHERE a.k < 2000000000"
QUERIES = (
    "SELECT COUNT(*) FROM t",
    "SELECT i32, COUNT(*) FROM t WHERE i32 > 0 GROUP BY i32 ORDER BY i32 LIMIT 3",
    "SELECT COUNT(*) FROM " + chain(6),
    "SELECT a.i32 FROM t a JOIN t b ON a.i32=b.i32 WHERE EXISTS (SELECT 1 FROM t c WHERE c.i32=a.i32)",
    "SELECT COUNT(*) FROM " + chain(4, join="LEFT JOIN"),
    GROUP + READER,
    "SELECT i32, SUM(n) FROM (SELECT i32, COUNT(*) AS n FROM t GROUP BY i32 UNION ALL "
    "SELECT i32, COUNT(*) AS n FROM t GROUP BY i32) u GROUP BY i32 ORDER BY i32",
    "SELECT COUNT(*) FROM t a WHERE a.i32 NOT IN (SELECT b.i32 FROM t b WHERE b.i32 > 0)",
)


def summarize(report, count, tries):
    """Sum per-query medians after one warm-up per query. Compare counters even for warm-ups."""
    meta, times = report["antb1"], report["result"]
    stats = meta["plan_stats"]
    if meta["failed"] or len(times) != count or len(stats) != count:
        raise ValueError("Incomplete benchmark")
    if any(len(row) != tries for row in times + stats):
        raise ValueError("Incomplete tries")
    counters = [[{k: v for k, v in attempt.items() if not k.endswith("_ns")} for attempt in row] for row in stats]
    ms = {"total": sum(median(row[1:]) for row in times) * 1000}
    for key in ("bind", "search", "execute"):
        ms[key] = sum(median(attempt[key + "_ns"] for attempt in row[1:]) for row in stats) / 1e6
    return ms, counters


def distribution(rounds, mode, metric):
    values = [row[mode][metric] for row in rounds]
    if any(row["control"][metric] == 0 for row in rounds):
        return [round(median(values), 5), None, None, None]
    ratios = [100 * (row[mode][metric] / row["control"][metric] - 1) for row in rounds]
    return [round(median(values), 5), *[round(x, 2) for x in quantiles(ratios, method="inclusive")]]


def run(args, temp):
    # A relative "./antb1" becomes "antb1" under Path and would search PATH at launch.
    control = args.control.resolve(strict=True)
    candidate = args.candidate.resolve(strict=True)
    if control.samefile(candidate):
        raise ValueError("Supply two different binaries")
    book = inventory.load()
    queries = temp / "synthetic.sql"
    queries.write_text("\n".join(QUERIES) + "\n", encoding="utf-8")
    count = len(QUERIES)
    table = ["--table", f"t={args.edge}"]
    if args.clickbench:
        queries, count = args.clickbench / "queries.sql", 43
        table = ["--clickbench", "--table", f"hits={args.clickbench / 'hits_0.parquet'}"]
    common = [
        "bench",
        "--queries",
        queries,
        *table,
        "--threads",
        "1",
        "--tries",
        str(args.tries),
        "--join-order",
        "cost",
        "--plan-stats",
        "--out",
        "-",
    ]
    sidecar = temp / "events.jsonl"
    rounds = []
    reference = None
    for i in range(args.rounds):
        row = {}
        for index in ORDERS[i % len(ORDERS)]:
            mode = MODES[index]
            binary = control if mode == "control" else candidate
            recording = ["--trace", mode, "--trace-out", sidecar] if index >= 2 else []
            # Neither the engine's diagnostics nor the raw trace may leave the machine.
            result = subprocess.run([binary, *common, *recording], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
            if result.returncode:
                raise ValueError(f"{mode} benchmark failed")
            report = json.loads(result.stdout)
            meta = report["antb1"]
            if meta["build_type"] != "Release" or meta["flavor"] != "static-thinlto":
                raise ValueError("Expected standalone Release packages")
            ms, counters = summarize(report, count, args.tries)
            match = (
                [meta[k] for k in ("compiler", "arrow", "cpu_baseline", "threads", "batch_size", "memory_limit")],
                counters,
            )
            if reference is None:
                reference = match
            if reference != match:
                raise ValueError("Inconsistent build settings, search counters or memory peaks")
            if recording:
                with sidecar.open(encoding="utf-8") as lines:
                    observed = inventory.observations(book, lines)
                sidecar.unlink()
                if observed["incomplete"] or observed["unknown"] or observed["tries"] != count * args.tries:
                    raise ValueError("Incomplete or unrecognized trace")
            row[mode] = ms
        rounds.append(row)
    return {mode: {metric: distribution(rounds, mode, metric) for metric in rounds[0][mode]} for mode in MODES}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--control", type=Path, required=True, help="Pre-tracing antb1")
    parser.add_argument("--candidate", type=Path, required=True, help="Trace-capable antb1")
    inputs = parser.add_mutually_exclusive_group(required=True)
    inputs.add_argument("--edge", type=Path, help="Generated edge.parquet fixture")
    inputs.add_argument("--clickbench", type=Path, help="Local directory with queries.sql and hits_0.parquet")
    parser.add_argument("--rounds", type=int, default=8)
    parser.add_argument("--tries", type=int, default=3, help="Includes one discarded warm-up per query")
    args = parser.parse_args()
    if args.tries < 2 or args.rounds <= 0 or args.rounds % len(ORDERS):
        parser.error("Use at least two tries and a positive multiple of four rounds")
    try:
        with tempfile.TemporaryDirectory() as directory:
            summary = run(args, Path(directory))
    except (OSError, ValueError, TypeError, KeyError) as error:
        parser.error(str(error) if type(error) is ValueError else "Cannot read benchmark inputs or reports")
    print("Median ms and paired change vs control in percent (Q1, median, Q3)")
    for mode, metrics in summary.items():
        print(mode, json.dumps(metrics))


if __name__ == "__main__":
    main()
