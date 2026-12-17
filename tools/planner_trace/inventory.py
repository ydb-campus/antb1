"""Audit the planner decision inventory and optionally count rule hits in a local JSONL export."""

from __future__ import annotations

import argparse
import json
import re
from dataclasses import asdict, dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DOCUMENT = "docs/planner-decision-inventory.md"
NAME = r"[a-z][a-z0-9_]*"
KEY = rf"{NAME}\.{NAME}"
STATES = ("covered", "partial", "silent")


@dataclass(frozen=True)
class Site:
    site: str
    source: str
    rules: tuple[str, ...]
    status: str
    decision: str


@dataclass(frozen=True)
class Step:
    step: int
    rule: str
    sites: tuple[str, ...]


def rows(document: str, heading: str):
    """Read only the named Markdown tables. The first four cells use plain identifiers."""
    active = False
    for number, line in enumerate(document.splitlines(), start=1):
        if not line.startswith("|"):
            active = False
            continue
        if line.startswith(f"| {heading} |"):
            active = True
        elif active and not line.startswith("| ---"):
            if not line.endswith("|"):
                raise ValueError(f"{DOCUMENT}:{number} missing closing pipe")
            yield number, [cell.strip() for cell in line[1:-1].split("|")]


def read_sites(document: str) -> dict[str, Site]:
    sites = {}
    for number, fields in rows(document, "Site"):
        if len(fields) != 5:
            raise ValueError(f"{DOCUMENT}:{number} expected five cells")
        key, source, rules, status, decision = fields
        if not re.fullmatch(KEY, key) or key in sites:
            raise ValueError(f"{DOCUMENT}:{number} invalid or duplicate site {key}")
        labels = () if rules == "-" else tuple(rules.split())
        if status not in STATES or not decision or (status == "silent") != (not labels):
            raise ValueError(f"{key} needs a description and a valid state. Only silent sites use '-'")
        if len(set(labels)) != len(labels) or not all(re.fullmatch(KEY, label) for label in labels):
            raise ValueError(f"{key} has invalid or duplicate rules")
        sites[key] = Site(key, source, labels, status, decision)
    return sites


def read_steps(document: str, sites: dict[str, Site]) -> list[Step]:
    steps = []
    for number, fields in rows(document, "Step"):
        if len(fields) != 3 or not fields[0].isdigit():
            raise ValueError(f"{DOCUMENT}:{number} invalid step row")
        ordinal, rule, names = fields
        links = () if names == "-" else tuple(names.split())
        if not names or len(set(links)) != len(links) or not set(links) <= sites.keys():
            raise ValueError(f"Step {ordinal} needs distinct known site IDs, got {names}")
        steps.append(Step(int(ordinal), rule, links))
    return steps


# Scan the trace API rather than guessing which C++ conditions are planner choices.
# Registrations with new dynamic labels need an explicit mapping here.
CALL = re.compile(r"(?:->|\.)\s*(?:Decision|Summary|Search)\s*\(")
# Profile observations are collected in workers and forwarded by the session.
# Attribute them to the literal call site, never to the generic delivery loop.
CHOICE = re.compile(r"\bTraceChoice\s*\(\s*[^,;]+,\s*")
SUMMARY = re.compile(r"\bSummary\s*\(")
ARGUMENTS = re.compile(rf'\s*"({NAME})"\s*,\s*(?:"({NAME})"|rule)\s*,')
COMMENT_OR_STRING = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:[^"\\]|\\.)*"', re.DOTALL)


def source_labels(path: str, source: str) -> set[str]:
    labels = set()
    for call in CHOICE.finditer(source):
        if path == "exec/include/antb1/exec/profile.h" and source.startswith("std::string_view phase", call.end()):
            continue  # the wrapper definition
        args = ARGUMENTS.match(source, call.end())
        if not args or not args[2]:
            line = source.count("\n", 0, call.start()) + 1
            raise ValueError(f"{path}:{line} unrecognized operator trace dispatch")
        labels.add(f"{args[1]}.{args[2]}")
    recorder = path == "plan/planner_trace.cc"
    calls = SUMMARY if recorder else CALL
    for call in calls.finditer(source):
        if recorder and re.match(r"\s*(?:std::string_view\s+)?phase\s*,", source[call.end() :]):
            continue  # the Summary definition and forwarding Summary(phase, rule, ...)
        args = ARGUMENTS.match(source, call.end())
        if args and args[2]:
            labels.add(f"{args[1]}.{args[2]}")
            continue
        if args and path == "plan/unnesting.cc" and args[1] == "unnest":
            labels.update("unnest." + name for name in re.findall(r'\bRecord\(\s*"(\w+)"', source))
            continue
        if args and path == "plan/optimizer.cc" and args[1] == "rewrite":
            # TraceRewrite forwards a literal. ReassociatePreservedJoins chooses by join kind.
            context = source[source.rfind("\n}", 0, call.start()) + 1 : call.start()]
            if re.search(r"\bvoid\s+TraceRewrite\s*\(", context):
                labels.update(
                    "rewrite." + name for name in re.findall(r'\bTraceRewrite\([^,]+,[^,]+,\s*"(\w+)"', source)
                )
                continue
            choice = re.search(r"std::string_view\s+rule\s*=\s*([^;]+);", context)
            if choice:
                labels.update("rewrite." + name for name in re.findall(r'"(\w+)"', choice[1]))
                continue
        line = source.count("\n", 0, call.start()) + 1
        raise ValueError(f"{path}:{line} unrecognized trace dispatch")
    if recorder:
        for phase, rule in re.findall(r'event\.phase\s*=\s*"(\w+)";\s*event\.rule\s*=\s*"(\w+)";', source):
            labels.add(f"{phase}.{rule}")
    return labels


def step_names(recorder: str) -> list[str]:
    table = re.search(r"\bkSteps\s*\{([^}]+)\}", recorder)
    if not table or not table[1].lstrip().startswith('""'):
        raise ValueError("Missing kSteps or its zero sentinel")
    return re.findall(r'"(\w+)"', table[1])


def totals(sites: list[Site]) -> dict[str, dict[str, int]]:
    counts = {}
    for item in sites:
        group = counts.setdefault(item.site.split(".")[0], dict.fromkeys(STATES, 0))
        group[item.status] += 1
    return counts


@dataclass
class Inventory:
    sites: list[Site]
    steps: list[Step]
    recorder: list[str]


def audit(document: str, sources: dict[str, str]) -> Inventory:
    sites = read_sites(document)
    steps = read_steps(document, sites)
    declared = set()
    for item in sites.values():
        path, _, anchor = item.source.partition("#")
        if path not in sources or not re.fullmatch(r"\w+", anchor) or not re.search(rf"\b{anchor}\b", sources[path]):
            raise ValueError(f"{item.site} missing source or anchor {item.source}")
        declared.update((path, label) for label in item.rules)
    recorder = []
    for number, fields in rows(document, "Recorder"):
        if len(fields) != 3 or not re.fullmatch(KEY, fields[1]) or fields[1] in recorder:
            raise ValueError(f"{DOCUMENT}:{number} invalid recorder row")
        if not re.fullmatch(r"\w+", fields[0]) or not re.search(rf"\b{fields[0]}\b", sources["plan/planner_trace.cc"]):
            raise ValueError(f"{DOCUMENT}:{number} missing recorder anchor")
        recorder.append(fields[1])
        declared.add(("plan/planner_trace.cc", fields[1]))
    emitted = {(path, label) for path, code in sources.items() for label in source_labels(path, code)}
    if declared != emitted:
        missing = sorted(emitted - declared)
        stale = sorted(declared - emitted)
        raise ValueError(f"Unlisted source rules {missing}. Stale inventory rules {stale}")
    expected = list(enumerate(step_names(sources["plan/planner_trace.cc"]), start=1))
    if not expected or [(s.step, s.rule) for s in steps] != expected:
        raise ValueError("Step numbers and rule names must match kSteps in plan/planner_trace.cc in order")
    optimizer = sources["plan/optimizer.cc"]
    starts = [int(n) for n in re.findall(r"\bbegin\(\s*(\d+)\s*,", optimizer)]
    # The final step is defined in a shared resolution helper above the first pass.
    if "const auto resolve =" in optimizer and starts:
        starts.append(starts.pop(0))
    if starts != [s.step for s in steps]:
        raise ValueError("Step numbers must match begin calls in OptimizeBoundPlan in order")
    result = Inventory(list(sites.values()), steps, recorder)
    summary = {}
    for number, fields in rows(document, "Area"):
        if len(fields) != 4 or fields[0] in summary or not all(n.isdigit() for n in fields[1:]):
            raise ValueError(f"{DOCUMENT}:{number} invalid area counts")
        summary[fields[0]] = {state: int(fields[i]) for i, state in enumerate(STATES, start=1)}
    expected_counts = totals(result.sites)
    if not sites or summary != expected_counts:
        raise ValueError(f"Update area counts in {DOCUMENT} to {expected_counts}")
    return result


def load() -> Inventory:
    base = ROOT / "src"
    sources = {}
    for path in sorted(base.rglob("*")):
        if path.suffix not in {".cc", ".h"} or "tests" in path.parts:
            continue
        code = path.read_text(encoding="utf-8")
        sources[path.relative_to(base).as_posix()] = COMMENT_OR_STRING.sub(
            lambda m: " " if m[0].startswith("/") else m[0], code
        )
    return audit((ROOT / DOCUMENT).read_text(encoding="utf-8"), sources)


def observations(book: Inventory, lines) -> dict:
    """Count known labels, never copying user-supplied text into output or diagnostics."""
    hits = dict.fromkeys(sorted({rule for site in book.sites for rule in site.rules} | set(book.recorder)), 0)
    passes = {entry.step: entry.rule for entry in book.steps}
    visits = dict.fromkeys(passes, 0)
    skipped = dict.fromkeys(passes, 0)
    previous = None
    finished = gap = False
    last = tries = incomplete = unknown = 0
    for number, line in enumerate(lines, start=1):
        try:
            event = json.loads(line)
            if not isinstance(event, dict) or type(event["version"]) is not int or event["version"] != 1:
                raise ValueError
            identity = (event["query_id"], event["try_id"])
            ordinal = event["event_id"]
            if not all(type(value) is int and value > 0 for value in (*identity, ordinal)):
                raise ValueError
            phase, rule = event["phase"], event["rule"]
            if not isinstance(phase, str) or not isinstance(rule, str):
                raise ValueError
            label = f"{phase}.{rule}"
            if identity != previous or (ordinal == 1 and label == "statement.start"):
                incomplete += int(previous is not None and (gap or not finished))
                tries += 1
                previous = identity
                last = 0
                gap = label != "statement.start"
                finished = False
            gap |= finished or ordinal != last + 1 or (ordinal > 1 and label == "statement.start")
            last = ordinal
            finished = label == "statement.finish"
            if finished:
                dropped = event["evidence"]["dropped"]
                if type(dropped) is not int or dropped < 0:
                    raise ValueError
                gap |= dropped != 0
            if label in hits:
                hits[label] += 1
            elif phase == "logical" and type(event["step"]) is int and passes.get(event["step"]) == rule:
                visits[event["step"]] += 1
                skipped[event["step"]] += int(event["outcome"] == "skipped")
            else:
                unknown += 1
        except (ValueError, KeyError, TypeError) as error:
            raise ValueError(f"Expected schema v1 JSONL at line {number}") from error
    if not tries:
        raise ValueError("Empty trace")
    incomplete += int(gap or not finished)
    return {
        "tries": tries,
        "incomplete": incomplete,
        "unknown": unknown,
        "rules": hits,
        "pass_events": visits,
        "pass_skips": skipped,
    }


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--json", action="store_true", help="Export the inventory and counts as JSON")
    parser.add_argument("--gaps", action="store_true", help="List partial and silent sites only")
    parser.add_argument("--trace", type=Path, help="Count known rules and pass visits in a schema v1 file")
    args = parser.parse_args()
    try:
        book = load()
        recorded = None
        if args.trace:
            with args.trace.open(encoding="utf-8") as stream:
                recorded = observations(book, stream)
    except OSError:
        parser.error("Cannot read the inventory, sources or trace")
    except UnicodeError:
        parser.error("Expected UTF-8 input")
    except ValueError as error:
        parser.error(str(error))

    counts = totals(book.sites)
    selected = [s for s in book.sites if not args.gaps or s.status != "covered"]
    if args.json:
        report = asdict(Inventory(selected, book.steps, book.recorder))
        print(json.dumps({**report, "areas": counts, "observed": recorded}))
        return
    print(f"{len(book.sites)} sites, {len(book.steps)} logical steps")
    print(f"{'Area':12} {'Covered':>8} {'Partial':>8} {'Silent':>8}")
    for area, values in counts.items():
        print(f"{area:12} {values['covered']:8} {values['partial']:8} {values['silent']:8}")
    print(f"{'Total':12}" + "".join(f"{sum(area[state] for area in counts.values()):9}" for state in STATES))
    if args.gaps:
        for site in selected:
            print(site.site, site.status, site.source, site.decision, sep="\t")
    if recorded:
        print(f"Tries {recorded['tries']}, incomplete {recorded['incomplete']}, unknown events {recorded['unknown']}")
        for rule, hits in recorded["rules"].items():
            print(f"{hits:8} {rule}")
        for entry in book.steps:
            visits, skips = recorded["pass_events"][entry.step], recorded["pass_skips"][entry.step]
            print(f"{visits:8} logical.{entry.rule} (step {entry.step}, {skips} skipped)")


if __name__ == "__main__":
    main()
