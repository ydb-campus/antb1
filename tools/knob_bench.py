"""Measure probe row filters globally and one join at a time on a single static antb1 binary."""

import argparse
import json
import math
import re
import subprocess
import sys
from contextlib import contextmanager
from pathlib import Path
from statistics import median, quantiles

ARMS = ("auto", "off")
KNOB = "probe_row_filter"
# The gutter is part of logical EXPLAIN. Ignore "Join" and address-like text in expressions.
JOIN = re.compile(r"^[ │├└─]*Join .+ \[address=([^\]]+)\]$")
SELECTOR = re.compile(r"Join:v1:[0-9a-f]{32}(?:~[A-Za-z]+:v1:[0-9a-f]{32}(?:/[0-9]+)+)?")
METRICS = ("key_filter", "key_dropped", "key_pruned", "key_exact_dropped")
CONFIG = (
    "git_sha",
    "compiler",
    "arrow",
    "build_type",
    "flavor",
    "cpu_baseline",
    "cache",
    "threads",
    "batch_size",
    "memory_limit",
    "join_order",
)


class MeasurementError(ValueError):
    """A diagnostic safe to print without revealing child output or arguments."""


@contextmanager
def measurement_context(label):
    """Keep the query and scope while hiding any private inputs in library errors."""
    try:
        yield
    except MeasurementError as exc:
        raise MeasurementError(f"{label}: {exc}") from None
    except (KeyError, TypeError, ValueError, OSError):
        raise MeasurementError(f"{label}: Invalid or missing CLI response") from None


def targets(plan):
    """Report one-based logical join ordinals, keeping full private selectors inside the driver."""
    yield None, KNOB
    ordinal = 0
    for line in plan.split("\n"):
        if not line.lstrip(" │├└─").startswith("Join "):
            continue
        ordinal += 1
        match = JOIN.fullmatch(line)
        if not match or (match[1] != "unavailable" and not SELECTOR.fullmatch(match[1])):
            raise MeasurementError(f"join {ordinal}: Unexpected logical join address")
        yield ordinal, None if match[1] == "unavailable" else f"{KNOB}@{match[1]}"


def verdict(stderr, local):
    # Some systems also write allocator warnings. Require exactly one diagnostics object.
    (line,) = [line for line in stderr.splitlines() if line.startswith(b'{"knobs":')]
    (read,) = [item for item in json.loads(line)["knobs"] if item["disposition"] == "retained"]
    if (
        read["setting"] != 1
        or read["knob"] != KNOB
        or read["scope"] != ("local" if local else "global")
        or read["site"] != "KeyScanOf"
        or read["outcome"] not in ("applied", "unread", "unresolved", "ambiguous")
    ):
        raise MeasurementError("Unexpected knob diagnostics")
    return read["outcome"]


def profile_counts(root):
    """Keep only additive work counters. The profile text and output schema are private."""
    counts = dict.fromkeys((*METRICS, "scan_rows"), 0)
    todo = [root]
    while todo:
        node = todo.pop()
        todo.extend(node["inputs"])
        if node["name"] == "Scan":
            counts["scan_rows"] += node["rows"]
        for key in METRICS:
            counts[key] += node["metrics"].get(key, 0)
    return counts


def sample(report):
    """One successful query and one try. An unsupported query can still exit with status zero."""
    meta = report["antb1"]
    if meta["flavor"] != "static-thinlto" or meta["build_type"] != "Release":
        raise MeasurementError("Expected the standalone static Release package")
    if meta["failed"] or meta["tries"] != 1:
        raise MeasurementError("Incomplete benchmark")
    ((seconds,),) = report["result"]
    ((stats,),) = meta["plan_stats"]
    peak = stats["peak_memory"]
    if type(seconds) not in (int, float) or not math.isfinite(seconds) or seconds <= 0:
        raise MeasurementError("Invalid benchmark time")
    if type(peak) is not int or peak < 0:
        raise MeasurementError("Invalid memory peak")
    if not all(isinstance(stats[key], bool) for key in ("retried", "legacy_fallback")):
        raise MeasurementError("Invalid benchmark retry flags")
    config = {k: meta[k] for k in CONFIG}
    config["data_size"] = report["data_size"]
    return config, {
        "seconds": seconds,
        "peak_memory": peak,
        "retried": stats["retried"],
        "legacy_fallback": stats["legacy_fallback"],
    }


def paired(rounds, measure):
    """Discard one warm-up pair, then alternate which setting goes first in each measured pair."""
    for mode in ARMS:
        measure(mode)
    pairs = [{mode: measure(mode) for mode in (ARMS if i % 2 == 0 else ARMS[::-1])} for i in range(rounds)]
    deltas = [100 * (p["off"]["seconds"] / p["auto"]["seconds"] - 1) for p in pairs]
    q1, center, q3 = quantiles(deltas, method="inclusive")
    result = {"delta_pct": center, "quartiles_pct": [q1, q3]}
    for mode in ARMS:
        observations = [p[mode] for p in pairs]
        result[mode] = {
            "seconds": median(s["seconds"] for s in observations),
            "peak_memory": median(s["peak_memory"] for s in observations),
            "samples": observations,
        }
    return result


def binary_identity(path):
    # A rebuild can replace the executable without changing its reported Git revision.
    info = path.stat()
    return info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns


class Campaign:
    def __init__(self, args):
        if args.rounds < 6 or args.rounds % 2:
            raise MeasurementError("Use an even number of at least six measured pairs")
        self.binary = args.binary.resolve(strict=True)
        self.identity = binary_identity(self.binary)
        self.common = [
            "--threads",
            str(args.threads),
            "--memory-limit",
            args.memory_limit,
            "--batch-size",
            str(args.batch_size),
            "--join-order",
            args.join_order,
        ]
        for table in args.table:
            self.common.extend(["--table", table])
        self.rounds = args.rounds
        self.config = None

    def invoke(self, sql, command, *args):
        # Never pass SQL in argv, print a selector, or propagate child diagnostics.
        child = subprocess.run([self.binary, command, *self.common, *args], input=sql, capture_output=True)
        if self.identity != binary_identity(self.binary):
            raise MeasurementError("Executable changed during measurement")
        if child.returncode:
            raise MeasurementError(f"{command} failed (exit {child.returncode})")
        return child

    def profile(self, sql, target, mode):
        strict = ["--knobs-strict"] if mode == "off" else []
        child = self.invoke(
            sql, "explain", "--analyze", "--format", "json", "-c", "-", "--set", f"{target}={mode}", *strict
        )
        return verdict(child.stderr, "@" in target), json.loads(child.stdout)

    def bench(self, sql, target, mode):
        child = self.invoke(
            sql,
            "bench",
            "--queries",
            "/dev/stdin",
            "--out",
            "-",
            "--tries",
            "1",
            "--plan-stats",
            "--knobs-strict",
            "--set",
            f"{target}={mode}",
        )
        config, observation = sample(json.loads(child.stdout))
        if self.config is None:
            self.config = config
        elif self.config != config:
            raise MeasurementError("Build, data size or execution settings changed")
        return observation

    def compare(self, sql, join, target, baseline):
        if target is None:
            return {"join": join, "outcome": "unavailable"}
        outcome, normal = self.profile(sql, target, "auto")
        record = {"join": join, "outcome": outcome}
        if outcome != "applied":
            return record
        disabled, off = self.profile(sql, target, "off")
        if disabled != "applied" or normal["output"] != off["output"] or normal["rows"] != off["rows"]:
            raise MeasurementError("Inconsistent application or output schema")
        profiles = {"auto": profile_counts(normal["plan"]), "off": profile_counts(off["plan"])}
        for mode in ARMS:
            answer = self.invoke(
                sql, "query", "-c", "-", "--format", "json", "--knobs-strict", "--set", f"{target}={mode}"
            )
            if answer.stdout != baseline:
                raise MeasurementError("Query answer changed")
        record.update(paired(self.rounds, lambda mode: self.bench(sql, target, mode)))
        for mode in ARMS:
            record[mode]["profile"] = profiles[mode]
        record["counters_changed"] = profiles["auto"] != profiles["off"]
        return record

    def query(self, sql):
        plan = self.invoke(sql, "explain", "--addresses", "-c", "-").stdout.decode()
        scopes = list(targets(plan))
        default = self.invoke(sql, "query", "-c", "-", "--format", "json").stdout
        comparisons = []
        for join, target in scopes:
            with measurement_context("global" if join is None else f"join {join}"):
                comparisons.append(self.compare(sql, join, target, default))
        return comparisons


def run(args):
    campaign = Campaign(args)
    data = sys.stdin.buffer.read() if args.queries == Path("-") else args.queries.read_bytes()
    queries = []
    for line in data.split(b"\n"):
        if not (query := line.strip(b" \t\r")):
            continue
        ordinal = len(queries) + 1
        with measurement_context(f"Query {ordinal}"):
            comparisons = campaign.query(query + b"\n")
        queries.append({"query": ordinal, "comparisons": comparisons})
    if not queries:
        raise MeasurementError("No queries")
    return {"knob": KNOB, "config": campaign.config, "rounds": args.rounds, "queries": queries}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--queries", type=Path, required=True, help="One query per line, or - for stdin")
    parser.add_argument("--table", action="append", required=True, help="NAME=PATH, repeat for more tables")
    parser.add_argument("--threads", type=int, required=True)
    parser.add_argument("--memory-limit", required=True)
    parser.add_argument("--batch-size", type=int, default=65536)
    parser.add_argument("--join-order", choices=("cost", "dpccp", "dphyp", "greedy"), default="cost")
    parser.add_argument("--rounds", type=int, default=6, help="Measured pairs per target (even, at least 6)")
    args = parser.parse_args()
    try:
        report = run(args)
    except OSError:
        parser.error("Cannot open binary or input")
    except MeasurementError as exc:
        parser.error(str(exc))
    print(json.dumps(report, indent=2, allow_nan=False))


if __name__ == "__main__":
    main()
