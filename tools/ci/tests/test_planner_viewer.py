"""Exercise the standalone planner trace viewer with the lint environment's Node.js."""

import subprocess
from pathlib import Path


def test_planner_viewer():
    harness = Path(__file__).with_name("planner_viewer.mjs")
    result = subprocess.run(["node", str(harness)], capture_output=True, text=True, timeout=30)
    assert result.returncode == 0, result.stdout + result.stderr
