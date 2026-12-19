"""Exercise the knob comparison protocol without running an engine or measuring the clock."""

import json
import subprocess
from argparse import Namespace
from collections import Counter, defaultdict
from itertools import pairwise, permutations
from pathlib import Path

import pytest

from tools import knob_bench as kb

SQL = b"SELECT secret_column FROM t"
ROOT = "UnionAll:v1:" + "a" * 32
JOIN = "Join:v1:" + "b" * 32 + "~" + ROOT
GLOBAL = "probe_row_filter"
SHARING = "shared_subplans"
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


@pytest.fixture
def interaction(driver, monkeypatch):
    driver.args.interaction = True
    driver.args.rounds = None
    driver.probe_unread = set()
    driver.order = []
    driver.profiles = []
    driver.second = b"SELECT another_secret FROM t"

    def launch(command, *, input, capture_output):
        assert capture_output and input.strip() in (SQL, driver.second)
        settings = [command[i + 1].split("=") for i, flag in enumerate(command) if flag == "--set"]
        if not settings:
            assert command[1] == "query" and "--knobs-strict" not in command
            driver.queries.append("default")
            return subprocess.CompletedProcess(command, 0, b"secret_answer", b"")
        dual = len(settings) == 2
        assert [s[0] for s in settings] == ([GLOBAL, SHARING] if dual else [SHARING])
        sharing = settings[-1][1]
        cell = "".join({"auto": "A", "off": "O"}[mode] for _, mode in settings) if dual else sharing
        reads = []
        for i, (name, _) in enumerate(settings, 1):
            applied = sharing not in driver.probe_unread if name == GLOBAL else input.strip() == SQL
            site = "KeyScanOf" if name == GLOBAL else "MaterializableSubPlans"
            reads.append(
                dict(
                    setting=i,
                    knob=name,
                    scope="global",
                    outcome="applied" if applied else "unread",
                    disposition="retained",
                    site=site,
                )
            )
        if command[1] == "explain":
            assert "--analyze" in command and ("--knobs-strict" in command) == (not dual)
            driver.profiles.append(cell)
        else:
            assert ("--knobs-strict" in command) == all(r["outcome"] == "applied" for r in reads)
        if cell == "OO" and driver.fault == "duplicate":
            reads.append(reads[-1])
        if cell == "OO" and driver.fault == "site":
            reads[-1]["site"] = "secret_other_site"
        if cell == "OO" and driver.fault == "global":
            reads[-1]["outcome"] = "unresolved"
        if cell == "OO" and driver.fault == "probe":
            reads[0]["outcome"] = "unread"
        if cell == "AO" and driver.fault == f"changed_{command[1]}":
            reads[0]["outcome"] = "applied"
        diagnostics = [dict(reads[-1], disposition="discarded", outcome="applied"), *reversed(reads)]
        stderr = json.dumps({"knobs": diagnostics}).encode()
        if command[1] == "explain":
            metrics = {"shared_rows": 7, "shared_ns": 110, "shared_fallbacks": 1} if sharing == "auto" else {}
            scan = {"name": "Scan", "rows": 8, "metrics": {"key_filter": 1}, "inputs": []}
            plan = {"name": "SharedBuilds", "metrics": metrics, "inputs": [scan]}
            result = {"output": "secret_output", "rows": 2 if driver.fault == "schema" and cell == "OO" else 1}
            stdout = json.dumps(dict(result, plan=plan)).encode()
        elif command[1] == "query":
            driver.queries.append(cell)
            stdout = b"secret_wrong" if driver.fault == "mismatch" and cell == "OO" else b"secret_answer"
        else:
            assert command[1] == "bench" and "--plan-stats" in command
            assert cell in driver.queries
            if cell == "AA" and driver.fault == "missing_bench":
                diagnostics.pop()
            stderr = b""
            for item in diagnostics:
                warning = "warning: " if item["outcome"] == "unread" else ""
                fields = " ".join(f"{key}={value}" for key, value in item.items())
                stderr += f"antb1: Q0 try 1: {warning}{fields} attempt=1 trial=0 run=1\n".encode()
            i = driver.order.count(cell)
            driver.order.append(cell)
            times = {"AA": [1, 3], "AO": [2, 2], "OA": [2, 3], "OO": [8, 2], "auto": [1, 1], "off": [2, 2]}
            seconds = times[cell][(i - 1) % 2] if i else 99
            stdout = json.dumps(benchmark(seconds, 200)).encode()
        return subprocess.CompletedProcess(command, 0, stdout, stderr)

    monkeypatch.setattr(subprocess, "run", launch)
    return driver


def test_interaction_balances_positions_and_carryover_and_pairs_effects(interaction):
    report = kb.run(interaction.args)
    assert "secret" not in json.dumps(report)
    assert report["rounds"] == 8 and report["knobs"] == [GLOBAL, SHARING]
    [query] = report["queries"]
    assert query["outcome"] == "interaction"
    cells = {"AA", "AO", "OA", "OO"}
    assert set(interaction.profiles) == cells
    assert interaction.queries == ["default", "AA", "AO", "OA", "OO"]
    assert len(interaction.order) == 36 and set(interaction.order[:4]) == cells
    for offset in (4, 20):
        rows = [interaction.order[i : i + 4] for i in range(offset, offset + 16, 4)]
        assert all(set(row) == cells for row in rows)
        assert all(set(position) == cells for position in zip(*rows, strict=True))
        assert Counter(edge for row in rows for edge in pairwise(row)) == Counter(permutations(cells, 2))
    for cell in cells:
        arm = query["arms"][cell]
        assert query["reads"][cell] == {GLOBAL: "applied", SHARING: "applied"}
        assert len(arm["samples"]) == 8 and all(s["seconds"] != 99 for s in arm["samples"])
        assert arm["profile"]["key_filter"] == 1
        assert arm["profile"]["shared_rows"] == (7 if cell[1] == "A" else 0)
        assert arm["profile"]["shared_ns"] == (110 if cell[1] == "A" else 0)
        assert arm["profile"]["shared_fallbacks"] == (1 if cell[1] == "A" else 0)
        assert arm["profile"]["shared_window_fallbacks"] == 0
    effects = query["effects"]
    assert effects["probe_off_sharing_auto"]["delta_pct"] == pytest.approx(50)
    assert effects["probe_off_sharing_off"]["delta_pct"] == pytest.approx(150)
    assert effects["sharing_off_probe_auto"]["delta_pct"] == pytest.approx(100 / 3)
    assert effects["sharing_off_probe_off"]["delta_pct"] == pytest.approx(400 / 3)
    # Within-round interaction alternates between 100% and 0%. Dividing arm medians gives 100%.
    assert effects["interaction"] == {"delta_pct": 50, "quartiles_pct": [0, 100]}


@pytest.mark.parametrize(("unread", "controls"), [("auto", {"AA", "OA"}), ("off", {"AO", "OO"})])
def test_partial_interaction_retains_unread_control_cells(interaction, unread, controls):
    interaction.probe_unread = {unread}
    [query] = kb.run(interaction.args)["queries"]
    assert query["outcome"] == "partial"
    assert {cell for cell, reads in query["reads"].items() if reads[GLOBAL] == "unread"} == controls
    assert set(query["arms"]) == {"AA", "AO", "OA", "OO"}
    assert len(interaction.order) == 36


def test_interaction_skips_unused_sharing_then_measures_sharing_without_probe(interaction):
    interaction.args.queries.write_bytes(interaction.second + b"\n" + SQL + b"\n")
    interaction.probe_unread = {"auto", "off"}
    skipped, query = kb.run(interaction.args)["queries"]
    assert skipped["outcome"] == "no_sharing" and not skipped["arms"] and not skipped["effects"]
    assert all(r[SHARING] == "unread" for r in skipped["reads"].values())
    assert query["query"] == 2 and query["outcome"] == "sharing_only"
    assert interaction.queries == ["default", "auto", "off"]
    assert interaction.order == ["auto", "off"] + ["auto", "off", "off", "auto"] * 4
    assert query["reads"]["off"] == {SHARING: "applied"}
    assert set(query["arms"]) == {"auto", "off"}
    assert set(query["effects"]) == {"sharing_off_probe_auto"}
    assert query["effects"]["sharing_off_probe_auto"]["delta_pct"] == 100


@pytest.mark.parametrize(
    "fault", ["site", "global", "duplicate", "mismatch", "schema", "changed_query", "changed_bench", "missing_bench"]
)
def test_interaction_rejects_drift_with_redacted_cell(interaction, fault):
    interaction.probe_unread = {"off"}
    interaction.fault = fault
    cell = {"changed_query": "AO", "changed_bench": "AO", "missing_bench": "AA"}.get(fault, "OO")
    with pytest.raises(kb.MeasurementError, match=f"^Query 1: {cell}: ") as error:
        kb.run(interaction.args)
    assert "secret" not in str(error.value)
    if not fault.endswith("_bench"):
        assert not interaction.order


def test_interaction_requires_matching_probe_eligibility_at_fixed_sharing(interaction):
    interaction.fault = "probe"
    with pytest.raises(kb.MeasurementError, match="Inconsistent probe eligibility"):
        kb.run(interaction.args)
    assert not interaction.order


@pytest.mark.parametrize("rounds", [4, 6, 10])
def test_interaction_requires_complete_blocks(interaction, rounds):
    interaction.args.rounds = rounds
    with pytest.raises(kb.MeasurementError, match="multiple of four"):
        kb.run(interaction.args)
    assert not interaction.profiles
