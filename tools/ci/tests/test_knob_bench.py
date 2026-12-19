"""Exercise the knob comparison protocol without running an engine or measuring the clock."""

import json
import subprocess
from argparse import Namespace
from collections import defaultdict
from pathlib import Path

import pytest

from tools import knob_bench as kb

SQL = b"SELECT secret_column FROM t"
ROOT = "UnionAll:v1:" + "a" * 32
JOIN = "Join:v1:" + "b" * 32 + "~" + ROOT
GLOBAL = "probe_row_filter"
LOCAL = f"{GLOBAL}@{JOIN}/0"
PLAN = f"""UnionAll [address={ROOT}]
├─Join INNER build=right [address={JOIN}/0]
├─Join INNER build=right [address={JOIN}/1]
└─Join INNER build=right [address=unavailable]
"""


def benchmark(seconds, peak):
    stats = {"peak_memory": peak, "retried": False, "legacy_fallback": False}
    meta = {
        "git_sha": "c" * 40,
        "compiler": "Clang",
        "arrow": "26",
        "build_type": "Release",
        "cpu_baseline": None,
        "flavor": "static-thinlto",
        "cache": "lukewarm",
        "threads": 4,
        "batch_size": 65536,
        "memory_limit": 4 * 2**30,
        "join_order": "cost",
        "tries": 1,
        "failed": [],
        "plan_stats": [[stats]],
    }
    return {"result": [[seconds]], "data_size": 80, "antb1": meta}


@pytest.fixture
def driver(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    binary = Path("secret_binary")
    binary.touch()
    queries = Path("secret_queries")
    queries.write_bytes(b"\n" + SQL + b"\n\n")
    args = Namespace(
        binary=binary,
        queries=queries,
        table=["t=secret_table.parquet"],
        rounds=6,
        threads=4,
        memory_limit="4GiB",
        batch_size=65536,
        join_order="cost",
    )
    state = Namespace(args=args, orders=defaultdict(list), queries=[], fault=None)

    def launch(command, *, input, capture_output, **kwargs):
        assert Path(command[0]) == binary.resolve()
        assert capture_output and input.strip() == SQL

        def option(key):
            return command[command.index(key) + 1]

        assert option("--table") == args.table[0]
        assert str(option("--threads")) == "4"
        assert option("--memory-limit") == "4GiB"
        assert option("--join-order") == "cost"
        assert str(option("--batch-size")) == "65536"
        if "--addresses" in command:
            assert command[1] == "explain" and "--set" not in command
            plan = PLAN.replace("unavailable", "secret_address") if state.fault == "address" else PLAN
            return subprocess.CompletedProcess(command, 0, plan.encode(), b"")
        target, _, arm = option("--set").partition("=") if "--set" in command else ("", "", "")
        applied = target in (GLOBAL, LOCAL)
        info = {"knob": GLOBAL, "site": "KeyScanOf", "setting": 1, "scope": "local" if "@" in target else "global"}
        diagnostics = [
            dict(info, disposition="discarded", outcome="applied", run=1),
            dict(info, disposition="retained", outcome="applied" if applied else "unread", run=2),
        ]
        if state.fault == "discarded_only":
            diagnostics.pop()
        stderr = b"allocator warning\n" + json.dumps({"knobs": diagnostics}).encode() if target else b""
        if command[1] == "explain":
            assert "--analyze" in command and option("--format") == "json"
            assert arm in ("auto", "off") and ("--knobs-strict" in command) == (arm == "off")
            if target == LOCAL and state.fault == "malformed":
                return subprocess.CompletedProcess(command, 0, b"secret_profile", stderr)
            filtering = arm == "auto" and state.fault != "sample_declined"
            metrics = {"key_filter": 1, "key_dropped": 7, "key_pruned": 3} if filtering else {"key_pruned": 3}
            rows = 8 if filtering else 15
            scan = {"name": "Scan", "rows": rows, "metrics": metrics, "detail": "secret_scan", "inputs": []}
            plan = {"name": "HashJoin", "rows": 1, "metrics": {}, "inputs": [scan]}
            result = {"output": "secret_output", "rows": 1, "plan": plan}
            if target == LOCAL and state.fault == "missing_metrics":
                del scan["metrics"]
            if arm == "off" and state.fault == "schema":
                result["output"] = "secret_other_type"
        elif command[1] == "query":
            assert option("--format") == "json"
            assert not target or (applied and "--knobs-strict" in command)
            state.queries.append((target, arm))
            result = [{"secret_answer": 2 if target and state.fault == "mismatch" else 1}]
            if state.fault == "reordered":
                result.append({"secret_answer": 2})
                if arm == "off":
                    result.reverse()
        else:
            assert command[1] == "bench" and applied and "--knobs-strict" in command
            stderr = (
                f"antb1: Q0 try 1: setting=1 knob={GLOBAL} scope={info['scope']} outcome=applied "
                "disposition=retained site=KeyScanOf attempt=1 trial=0 run=1\n"
            ).encode()
            assert option("--queries") == "/dev/stdin" and "--plan-stats" in command
            assert option("--out") == "-" and str(option("--tries")) == "1"
            order = state.orders[target]
            i = order.count(arm)
            order.append(arm)
            seconds = [99, 1, 1, 1, 2, 2, 2] if arm == "auto" else [99, 2, 2, 2, 2, 2, 2]
            result = benchmark(seconds[i], 100 if arm == "auto" else 200)
            if state.fault == "engine":
                return subprocess.CompletedProcess(command, 1, b"", b"secret_error")
            if arm == "off":
                if state.fault == "shape":
                    result["result"] = [[2], [3]]
                if state.fault == "failed":
                    result["antb1"]["failed"] = [{"query": 0, "kind": "secret_error"}]
                if state.fault == "metadata":
                    result["antb1"]["threads"] = 8
                if state.fault == "rebuild":
                    binary.write_bytes(b"replacement")
                if state.fault == "dynamic":
                    result["antb1"]["flavor"] = "dynamic"
                if state.fault == "time":
                    result["result"] = [[None]]
        return subprocess.CompletedProcess(command, 0, json.dumps(result).encode(), stderr)

    monkeypatch.setattr(subprocess, "run", launch)
    return state


def test_balanced_pairs_measure_only_retained_reads(driver):
    report = kb.run(driver.args)
    assert "secret" not in json.dumps(report) and ":v1:" not in json.dumps(report)
    [query] = report["queries"]
    comparisons = query["comparisons"]
    assert [(c["join"], c["outcome"]) for c in comparisons] == [
        (None, "applied"),
        (1, "applied"),
        (2, "unread"),
        (3, "unavailable"),
    ]
    order = ["auto", "off"] + ["auto", "off", "off", "auto"] * 3
    assert driver.orders == {GLOBAL: order, LOCAL: order}
    assert ("", "") in driver.queries
    for comparison, target in zip(comparisons[:2], (GLOBAL, LOCAL), strict=True):
        for arm in ("auto", "off"):
            assert (target, arm) in driver.queries
        assert comparison["auto"]["seconds"] == 1.5
        assert comparison["off"]["seconds"] == 2
        assert comparison["auto"]["peak_memory"] == 100
        assert comparison["off"]["peak_memory"] == 200
        counts = {"key_filter": 1, "key_dropped": 7, "key_pruned": 3, "key_exact_dropped": 0, "scan_rows": 8}
        assert comparison["auto"]["profile"] == counts
        assert comparison["off"]["profile"] == dict(counts, key_filter=0, key_dropped=0, scan_rows=15)
        assert comparison["counters_changed"]
        assert [s["seconds"] for s in comparison["auto"]["samples"]] == [1, 1, 1, 2, 2, 2]
        # Per-round changes are 100%, 100%, 100%, 0%, 0%, 0%. Dividing medians gives 33%.
        assert comparison["delta_pct"] == pytest.approx(50)


def test_applied_read_can_leave_the_work_counters_unchanged(driver):
    driver.fault = "sample_declined"
    [query] = kb.run(driver.args)["queries"]
    global_result = query["comparisons"][0]
    assert global_result["outcome"] == "applied"
    assert not global_result["counters_changed"]


@pytest.mark.parametrize("rounds", [4, 7])
def test_invalid_rounds_fail_before_measurement(driver, rounds):
    driver.args.rounds = rounds
    with pytest.raises(kb.MeasurementError, match="even number of at least six"):
        kb.run(driver.args)
    assert not driver.queries and not driver.orders


def test_empty_workload(driver):
    driver.args.queries.write_bytes(b" \r\n\t\n")
    with pytest.raises(kb.MeasurementError, match=r"^No queries$"):
        kb.run(driver.args)


@pytest.mark.parametrize(
    ("fault", "message"),
    [
        ("address", "join 3: Unexpected logical join address"),
        ("discarded_only", "global: Invalid or missing CLI response"),
        ("malformed", "join 1: Invalid or missing CLI response"),
        ("missing_metrics", "join 1: Invalid or missing CLI response"),
        ("reordered", "global: Query answer changed"),
    ],
)
def test_errors_keep_scope_without_disclosing_inputs(driver, fault, message):
    driver.fault = fault
    with pytest.raises(kb.MeasurementError) as error:
        kb.run(driver.args)
    assert str(error.value) == f"Query 1: {message}"
    if fault in ("malformed", "missing_metrics"):
        assert set(driver.orders) == {GLOBAL}
    else:
        assert not driver.orders


@pytest.mark.parametrize(
    "fault",
    [
        "engine",
        "mismatch",
        "schema",
        "shape",
        "failed",
        "metadata",
        "rebuild",
        "dynamic",
        "time",
    ],
)
def test_invalid_campaign_rejects_without_disclosing_inputs(driver, fault):
    driver.fault = fault
    with pytest.raises(ValueError) as error:
        kb.run(driver.args)
    assert "secret" not in str(error.value) and ":v1:" not in str(error.value)
    if fault in ("mismatch", "schema"):
        assert not driver.orders
