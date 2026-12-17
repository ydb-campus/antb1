"""Audit the real planner inventory and exercise drift detection with small synthetic examples."""

import json
import sys

import pytest

from tools.planner_trace import inventory

DOCUMENT = """
| Area | Covered | Partial | Silent |
| --- | --- | --- | --- |
| test | 1 | 0 | 1 |

| Recorder | Rules | Meaning |
| --- | --- | --- |
| Start | statement.start | Start |
| Finish | statement.finish | Finish |

| Step | Logical rule | Related sites |
| --- | --- | --- |
| 1 | prune | test.choice |
| 2 | prune | - |

| Site | Source | Rules | Status | Decision and remaining gap |
| --- | --- | --- | --- | --- |
| test.choice | plan/example.cc#Choose | example.choose | covered | Reports the choice. |
| test.other | plan/example.cc#Other | - | silent | No reason for skipping. |
"""

SOURCES = {
    "plan/planner_trace.cc": """
        constexpr auto kSteps{"", "prune", "prune"};
        void Start() { Summary("statement", "start", ok, "requested"); }
        void Finish() { event.phase = "statement"; event.rule = "finish"; }
    """,
    "plan/optimizer.cc": "begin(1, root); begin(2, root);",
    "plan/example.cc": """
        void Choose() { trace->Decision(
            "example", "choose", ok, "reason"); }
        void Other() {}
    """,
}


def test_planner_decision_inventory():
    inventory.load()


@pytest.mark.parametrize(
    ("before", "after", "problem"),
    [
        ("test.other", "test.choice", "duplicate site"),
        ("test.choice |\n| 2", "test.absent |\n| 2", "known site"),
        ("plan/example.cc#Other", "plan/example.cc#Missing", "missing source"),
        ("example.choose", "example.stale", "Stale inventory"),
        ("- | silent", "- | covered", "Only silent"),
        ("| 2 | prune", "| 2 | scan", "Step numbers"),
        ("| test | 1 |", "| test | 2 |", "area counts"),
        ("No reason for skipping.", "", "description"),
    ],
)
def test_invalid_inventory(before, after, problem):
    with pytest.raises(ValueError, match=problem):
        inventory.audit(DOCUMENT.replace(before, after), SOURCES)


def test_added_or_moved_emission_and_pass_removal():
    with pytest.raises(ValueError, match=r"example\.new"):
        inventory.audit(DOCUMENT, {**SOURCES, "exec/new.h": 'trace.Search("example", "new", ok, "added");'})
    with pytest.raises(ValueError, match=r"exec/moved\.cc"):
        inventory.audit(DOCUMENT, {**SOURCES, "exec/moved.cc": SOURCES["plan/example.cc"]})
    for starts in (
        "begin(1, root);",
        "begin(2, root); begin(1, root);",
        "begin(1, root); begin(1, root); begin(2, root);",
    ):
        with pytest.raises(ValueError, match="begin calls"):
            inventory.audit(DOCUMENT, {**SOURCES, "plan/optimizer.cc": starts})


def test_operator_decisions_are_registered_at_the_call_site():
    source = 'TraceChoice(profile(), "runtime", "retry", outcome, reason);'
    assert inventory.source_labels("exec/task.cc", source) == {"runtime.retry"}
    with pytest.raises(ValueError, match="unrecognized operator trace dispatch"):
        inventory.source_labels("exec/task.cc", source.replace('"retry"', "rule"))


def test_wrapper_rules_require_the_forwarding_edge():
    record = 'correlation.Record("rollback", false, reason);'
    assert not inventory.source_labels("plan/unnesting.cc", record)
    assert inventory.source_labels("plan/unnesting.cc", 'trace->Decision("unnest", rule, ok, reason);' + record) == {
        "unnest.rollback"
    }
    source = """
void TraceRewrite(PlannerTrace* trace, Node node, Name rule) {
  trace->Decision("rewrite", rule, ok, reason);
}
void ReassociatePreservedJoins() {
  TraceRewrite(trace, node, "test", state, reason);
  std::string_view rule = anti ? "a" : "b";
  trace->Decision("rewrite", rule, ok, reason);
}
"""
    assert inventory.source_labels("plan/optimizer.cc", source) == {"rewrite.test", "rewrite.a", "rewrite.b"}
    assert inventory.source_labels(
        "plan/optimizer.cc", source.replace('trace->Decision("rewrite", rule, ok, reason);', "", 1)
    ) == {"rewrite.a", "rewrite.b"}


@pytest.mark.parametrize("dispatch", ["rule", "RuleFor(kind)", 'on ? "enabled" : "disabled"'])
def test_unknown_dispatch_fails_closed(dispatch):
    with pytest.raises(ValueError, match="unrecognized trace dispatch"):
        inventory.source_labels("plan/example.cc", f'trace->Decision("example", {dispatch}, ok, reason);')


def record(n, label, *, attempt=1, **fields):
    phase, rule = label.split(".")
    return json.dumps(dict(version=1, query_id=1, try_id=attempt, event_id=n, phase=phase, rule=rule, **fields))


def test_observations_distinguish_repeated_passes_and_skips():
    book = inventory.audit(DOCUMENT, SOURCES)
    events = [
        record(1, "statement.start"),
        record(2, "logical.prune", step=1, outcome="skipped"),
        record(3, "example.choose"),
        record(4, "logical.prune", step=2, outcome="applied"),
        record(5, "statement.finish", evidence={"dropped": 0}),
        record(1, "statement.start", attempt=2),
        record(2, "future.private", attempt=2),
        record(3, "statement.finish", attempt=2, evidence={"dropped": 5}),
        record(1, "statement.start", attempt=3),
    ]
    seen = inventory.observations(book, events)
    assert seen["tries"] == 3
    assert seen["incomplete"] == 2
    assert seen["unknown"] == 1
    assert seen["rules"]["example.choose"] == 1
    assert seen["pass_events"] == {1: 1, 2: 1}
    assert seen["pass_skips"] == {1: 1, 2: 0}
    assert "private" not in json.dumps(seen)


def test_reused_try_identity_and_duplicate_finish():
    book = inventory.audit(DOCUMENT, SOURCES)
    start = record(1, "statement.start")
    finish = record(2, "statement.finish", evidence={"dropped": 0})
    seen = inventory.observations(book, [start, finish, start, finish, start, finish, finish])
    assert seen["tries"] == 3
    assert seen["incomplete"] == 1


@pytest.mark.parametrize("line", ['{"private":', '{"version": 2}', "null", "{}"])
def test_bad_event_does_not_echo_input(line):
    with pytest.raises(ValueError, match=r"^Expected schema v1 JSONL at line 1$"):
        inventory.observations(inventory.audit(DOCUMENT, SOURCES), [line])


def test_report_cli(monkeypatch, capsys, tmp_path):
    book = inventory.audit(DOCUMENT, SOURCES)
    monkeypatch.setattr(inventory, "load", lambda: book)
    trace = tmp_path / "synthetic.jsonl"
    trace.write_text(record(1, "statement.start") + "\n" + record(3, "statement.finish", evidence={"dropped": 0}))
    monkeypatch.setattr(sys, "argv", ["inventory.py", "--trace", str(trace), "--json"])
    inventory.main()
    report = json.loads(capsys.readouterr().out)
    assert report["areas"]["test"] == {"covered": 1, "partial": 0, "silent": 1}
    assert report["observed"]["incomplete"] == 1
    assert report["observed"]["rules"]["example.choose"] == 0
    monkeypatch.setattr(sys, "argv", ["inventory.py", "--gaps"])
    inventory.main()
    text = capsys.readouterr().out
    assert "test.other" in text
    assert "test.choice" not in text
