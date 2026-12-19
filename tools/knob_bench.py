"""Measure probe row filters by join or together with subplan sharing on one static antb1 binary."""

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
SHARING = "shared_subplans"
SITES = {KNOB: "KeyScanOf", SHARING: "MaterializableSubPlans"}
CELLS = {
    "AA": {KNOB: "auto", SHARING: "auto"},
    "AO": {KNOB: "auto", SHARING: "off"},
    "OA": {KNOB: "off", SHARING: "auto"},
    "OO": {KNOB: "off", SHARING: "off"},
}
# Each cell occurs once per position and follows every other cell once in each block.
WILLIAMS = (
    ("AA", "AO", "OO", "OA"),
    ("AO", "OA", "AA", "OO"),
    ("OA", "OO", "AO", "AA"),
    ("OO", "AA", "OA", "AO"),
)
# The gutter is part of logical EXPLAIN. Ignore "Join" and address-like text in expressions.
JOIN = re.compile(r"^[ │├└─]*Join .+ \[address=([^\]]+)\]$")
SELECTOR = re.compile(r"Join:v1:[0-9a-f]{32}(?:~[A-Za-z]+:v1:[0-9a-f]{32}(?:/[0-9]+)+)?")
METRICS = ("key_filter", "key_dropped", "key_pruned", "key_exact_dropped")
SHARING_METRICS = ("shared_rows", "shared_ns", "shared_fallbacks", "shared_window_fallbacks")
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


def flags(settings, strict):
    args = ["--knobs-strict"] if strict else []
    for target, mode in settings.items():
        args.extend(("--set", f"{target}={mode}"))
    return args


def verdicts(stderr, settings, *, bench=False):
    # Ignore allocator warnings. Bench prints text diagnostics for the one query and try.
    if bench:
        items = []
        for line in stderr.splitlines():
            if line.startswith(b"antb1: Q0 try 1: "):
                item = dict(field.split("=", 1) for field in line.decode().split() if "=" in field)
                item["setting"] = int(item["setting"])
                items.append(item)
    else:
        (line,) = [line for line in stderr.splitlines() if line.startswith(b'{"knobs":')]
        items = json.loads(line)["knobs"]
    retained = [item for item in items if item["disposition"] == "retained"]
    retained.sort(key=lambda item: item["setting"])
    outcomes = {}
    for i, (target, read) in enumerate(zip(settings, retained, strict=True), 1):
        knob = target.partition("@")[0]
        if (
            read["setting"] != i
            or read["knob"] != knob
            or read["scope"] != ("local" if "@" in target else "global")
            or read["site"] != SITES[knob]
            or read["outcome"] not in ("applied", "unread", "unresolved", "ambiguous")
            or ("@" not in target and read["outcome"] not in ("applied", "unread"))
        ):
            raise MeasurementError("Unexpected knob diagnostics")
        outcomes[knob] = read["outcome"]
    return outcomes


def profile_counts(root, metrics=METRICS):
    """Keep only additive work counters. The profile text and output schema are private."""
    counts = dict.fromkeys((*metrics, "scan_rows"), 0)
    todo = [root]
    while todo:
        node = todo.pop()
        todo.extend(node["inputs"])
        if node["name"] == "Scan":
            counts["scan_rows"] += node["rows"]
        for key in metrics:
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


def balanced(rounds, measure, orders=(ARMS, ARMS[::-1])):
    """Discard one warm-up per cell. Keep samples in matched round order."""
    for mode in orders[0]:
        measure(mode)
    blocks = [{mode: measure(mode) for mode in orders[i % len(orders)]} for i in range(rounds)]
    result = {}
    for mode in orders[0]:
        observations = [block[mode] for block in blocks]
        result[mode] = {
            "seconds": median(s["seconds"] for s in observations),
            "peak_memory": median(s["peak_memory"] for s in observations),
            "samples": observations,
        }
    return result


def effect(arms, off, auto, other_off=None, other_auto=None):
    """Summarize within-round ratios or ratios of ratios, preserving pairing before aggregation."""
    deltas = []
    for i in range(len(arms[off]["samples"])):
        times = {key: arm["samples"][i]["seconds"] for key, arm in arms.items()}
        ratio = times[off] / times[auto]
        if other_off is not None:
            ratio /= times[other_off] / times[other_auto]
        deltas.append(100 * (ratio - 1))
    q1, center, q3 = quantiles(deltas, method="inclusive")
    return {"delta_pct": center, "quartiles_pct": [q1, q3]}


def binary_identity(path):
    # A rebuild can replace the executable without changing its reported Git revision.
    info = path.stat()
    return info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns


class Campaign:
    def __init__(self, args):
        interaction = getattr(args, "interaction", False)
        self.rounds = args.rounds if args.rounds is not None else (8 if interaction else 6)
        if interaction:
            if self.rounds < 8 or self.rounds % 4:
                raise MeasurementError("Use a multiple of four with at least eight measured rounds")
        elif self.rounds < 6 or self.rounds % 2:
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
        self.config = None

    def invoke(self, sql, command, *args):
        # Never pass SQL in argv, print a selector, or propagate child diagnostics.
        child = subprocess.run([self.binary, command, *self.common, *args], input=sql, capture_output=True)
        if self.identity != binary_identity(self.binary):
            raise MeasurementError("Executable changed during measurement")
        if child.returncode:
            raise MeasurementError(f"{command} failed (exit {child.returncode})")
        return child

    def profile(self, sql, settings, *, strict=False):
        child = self.invoke(sql, "explain", "--analyze", "--format", "json", "-c", "-", *flags(settings, strict))
        return verdicts(child.stderr, settings), json.loads(child.stdout)

    def check_answer(self, sql, settings, reads, baseline):
        strict = all(outcome == "applied" for outcome in reads.values())
        answer = self.invoke(sql, "query", "-c", "-", "--format", "json", *flags(settings, strict))
        if verdicts(answer.stderr, settings) != reads:
            raise MeasurementError("Retained knob reads changed")
        if answer.stdout != baseline:
            raise MeasurementError("Query answer changed")

    def bench(self, sql, settings, reads):
        strict = all(outcome == "applied" for outcome in reads.values())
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
            *flags(settings, strict),
        )
        if verdicts(child.stderr, settings, bench=True) != reads:
            raise MeasurementError("Retained knob reads changed")
        config, observation = sample(json.loads(child.stdout))
        if self.config is None:
            self.config = config
        elif self.config != config:
            raise MeasurementError("Build, data size or execution settings changed")
        return observation

    def compare(self, sql, join, target, baseline):
        if target is None:
            return {"join": join, "outcome": "unavailable"}
        settings = {arm: {target: arm} for arm in ARMS}
        reads, normal = self.profile(sql, settings["auto"])
        outcome = reads[KNOB]
        record = {"join": join, "outcome": outcome}
        if outcome != "applied":
            return record
        disabled, off = self.profile(sql, settings["off"], strict=True)
        if disabled != reads or normal["output"] != off["output"] or normal["rows"] != off["rows"]:
            raise MeasurementError("Inconsistent application or output schema")
        profiles = {"auto": profile_counts(normal["plan"]), "off": profile_counts(off["plan"])}
        for mode in ARMS:
            self.check_answer(sql, settings[mode], reads, baseline)
        arms = balanced(self.rounds, lambda mode: self.bench(sql, settings[mode], reads))
        record.update(arms)
        record.update(effect(arms, "off", "auto"))
        for mode in ARMS:
            record[mode]["profile"] = profiles[mode]
        record["counters_changed"] = profiles["auto"] != profiles["off"]
        return record

    def interaction(self, sql):
        reads, profiles = {}, {}
        schema = None

        def preflight(cell, settings, *, strict=False):
            nonlocal schema
            with measurement_context(cell):
                reads[cell], report = self.profile(sql, settings, strict=strict)
                output = (report["output"], report["rows"])
                if schema is not None and schema != output:
                    raise MeasurementError("Inconsistent output schema")
                schema = output
                profiles[cell] = profile_counts(report["plan"], (*METRICS, *SHARING_METRICS))

        # Probe eligibility can change when a shared producer is replaced by independent scans.
        for cell, settings in CELLS.items():
            preflight(cell, settings)
        if reads["AA"][KNOB] != reads["OA"][KNOB] or reads["AO"][KNOB] != reads["OO"][KNOB]:
            raise MeasurementError("Inconsistent probe eligibility at fixed sharing policy")
        if not any(r[SHARING] == "applied" for r in reads.values()):
            return {"outcome": "no_sharing", "reads": reads, "arms": {}, "effects": {}}
        probe_reads = [r[KNOB] == "applied" for r in reads.values()]
        if not all(r[SHARING] == "applied" for r in reads.values()):
            raise MeasurementError("Inconsistent sharing eligibility")
        if any(probe_reads):
            outcome = "interaction" if all(probe_reads) else "partial"
            cells = CELLS
            orders = WILLIAMS
        else:
            outcome = "sharing_only"
            cells = {mode: {SHARING: mode} for mode in ARMS}
            orders = (ARMS, ARMS[::-1])
            for mode, settings in cells.items():
                preflight(mode, settings, strict=True)

        baseline = self.invoke(sql, "query", "-c", "-", "--format", "json").stdout
        for cell, settings in cells.items():
            with measurement_context(cell):
                self.check_answer(sql, settings, reads[cell], baseline)

        def measure(cell):
            with measurement_context(cell):
                return self.bench(sql, cells[cell], reads[cell])

        arms = balanced(self.rounds, measure, orders)
        for cell, arm in arms.items():
            arm["profile"] = profiles[cell]
        if outcome == "sharing_only":
            effects = {"sharing_off_probe_auto": effect(arms, "off", "auto")}
        else:
            effects = {
                "probe_off_sharing_auto": effect(arms, "OA", "AA"),
                "probe_off_sharing_off": effect(arms, "OO", "AO"),
                "sharing_off_probe_auto": effect(arms, "AO", "AA"),
                "sharing_off_probe_off": effect(arms, "OO", "OA"),
                "interaction": effect(arms, "OO", "AO", "OA", "AA"),
            }
        return {"outcome": outcome, "reads": reads, "arms": arms, "effects": effects}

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
    interaction = getattr(args, "interaction", False)
    data = sys.stdin.buffer.read() if args.queries == Path("-") else args.queries.read_bytes()
    queries = []
    for line in data.split(b"\n"):
        if not (query := line.strip(b" \t\r")):
            continue
        ordinal = len(queries) + 1
        with measurement_context(f"Query {ordinal}"):
            sql = query + b"\n"
            record = campaign.interaction(sql) if interaction else {"comparisons": campaign.query(sql)}
        queries.append({"query": ordinal, **record})
    if not queries:
        raise MeasurementError("No queries")
    knobs = {"knobs": [KNOB, SHARING]} if interaction else {"knob": KNOB}
    return {**knobs, "config": campaign.config, "rounds": campaign.rounds, "queries": queries}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--queries", type=Path, required=True, help="One query per line, or - for stdin")
    parser.add_argument("--table", action="append", required=True, help="NAME=PATH, repeat for more tables")
    parser.add_argument("--threads", type=int, required=True)
    parser.add_argument("--memory-limit", required=True)
    parser.add_argument("--batch-size", type=int, default=65536)
    parser.add_argument("--join-order", choices=("cost", "dpccp", "dphyp", "greedy"), default="cost")
    parser.add_argument("--interaction", action="store_true", help="Cross global probe filters and subplan sharing")
    parser.add_argument(
        "--rounds", type=int, help="Even measured rounds from 6, or multiples of 4 from 8 with --interaction"
    )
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
