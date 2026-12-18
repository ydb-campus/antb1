"""Exercise the local benchmark analysis on small synthetic reports, without invoking binaries."""

import itertools
from argparse import Namespace
from collections import Counter
from pathlib import Path

import pytest

from tools.planner_trace import measure


def test_each_mode_occupies_each_position_and_follows_every_other_mode():
    arms = range(len(measure.MODES))
    assert all(sorted(order) == list(arms) for order in measure.ORDERS)
    assert all(sorted(column) == list(arms) for column in zip(*measure.ORDERS, strict=True))
    pairs = Counter(pair for order in measure.ORDERS for pair in itertools.pairwise(order))
    assert pairs == Counter(itertools.permutations(arms, 2))


def test_measurement_excludes_each_warmup_and_keeps_counters():
    def attempt(n):
        return {"bind_ns": n, "search_ns": n // 2, "execute_ns": n, "pairs": 42, "retried": False}

    times = [[99, 2, 1, 3], [99, 5, 6, 4]]
    stats = [[attempt(n * 1000000) for n in row] for row in times]
    report = {"result": times, "antb1": {"failed": [], "plan_stats": stats}}
    ms, counters = measure.summarize(report, 2, 4)
    assert ms == {"total": 7000, "bind": 7, "search": 3.5, "execute": 7}
    assert counters == [[{"pairs": 42, "retried": False}] * 4] * 2
    with pytest.raises(ValueError, match="Incomplete tries"):
        measure.summarize(report, 2, 5)
    report["antb1"]["failed"].append({"query": 0})
    with pytest.raises(ValueError, match="Incomplete benchmark"):
        measure.summarize(report, 2, 4)


def test_changes_use_the_control_from_the_same_round():
    rows = [{"control": {"total": c}, "off": {"total": t}} for c, t in [(2, 3), (10, 5), (1, 3), (8, 8)]]
    assert measure.distribution(rows, "off", "total") == [4, -12.5, 25, 87.5]
    rows[0]["control"]["total"] = 0
    assert measure.distribution(rows, "off", "total") == [4, None, None, None]


def test_local_binary_names_do_not_search_path(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    for name in ("before", "after"):
        Path(name).touch()
    args = Namespace(
        control=Path("before"), candidate=Path("before"), edge=Path("t"), clickbench=None, rounds=4, tries=2
    )
    with pytest.raises(ValueError, match="different binaries"):
        measure.run(args, tmp_path)
    args.candidate = Path("after")

    def launch(command, **_kwargs):
        assert command[0] == (tmp_path / "before").resolve()
        raise OSError("checked local binary")

    monkeypatch.setattr(measure.subprocess, "run", launch)
    with pytest.raises(OSError, match="checked local binary"):
        measure.run(args, tmp_path)
