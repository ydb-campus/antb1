"""Drive the standalone optimizer debugger through a real pseudo-terminal."""

import errno
import os
import subprocess
import sys
import termios
from pathlib import Path

KEYS = (
    b"\x1b[21~]"  # F10, next change
    b"k\x1b[B\x1b[D\r"  # Set metadata_count=off
    b"r\x1b[B\r[]"  # First divergence, previous, next
    b"r\rr\x1b[A\r\x11"  # Selected pass, beginning, Ctrl+Q
)
RESTORE = b"\x1b[?1002l\x1b[?1006l\x1b[0m\x1b[?2004l\x1b[?25h\x1b[?1049l"


def run(binary: str, fixture: str) -> bytearray:
    command = [binary, "tui", "--threads", "1", "--table", f"edge={fixture}", "-c", "SELECT COUNT(*) FROM edge"]
    env = {**os.environ, "TERM": "xterm-256color", "NO_COLOR": "1"}
    master, slave = os.openpty()
    termios.tcsetwinsize(slave, (32, 160))
    output = bytearray()
    sent = False
    with subprocess.Popen(command, stdin=slave, stdout=slave, stderr=slave, env=env) as process:
        os.close(slave)
        try:
            while True:
                try:
                    data = os.read(master, 16384)
                except OSError as error:
                    if error.errno == errno.EIO:  # Linux signals the last slave closing this way.
                        break
                    raise
                if not data:
                    break
                output.extend(data)
                # Wait until raw mode is active, then queue all keys and drain every redraw.
                if not sent and b"> SQL" in output:
                    if os.write(master, KEYS) != len(KEYS):
                        raise AssertionError("short write to terminal")
                    sent = True
        finally:
            os.close(master)
    if process.returncode or not output.endswith(RESTORE):
        raise AssertionError(f"unclean terminal exit ({process.returncode}): {output[-512:]!r}")
    return output


def main() -> None:
    override = os.environ.get("ANTB1_CLI_UNDER_TEST")
    if override and (os.environ.get("ANTB1_UPDATE_GOLDENS") == "1" or not Path(override).is_absolute()):
        raise ValueError("ANTB1_CLI_UNDER_TEST requires an absolute path and no golden updates")
    frames = iter(run(override or sys.argv[1], sys.argv[2]).split(b"\x1b[2J"))

    def expect(*parts: bytes) -> None:
        for frame in frames:
            if all(part in frame for part in parts):
                return
        raise AssertionError(f"missing debugger frame with {parts!r}")

    expect(b"L0 initial", b"Aggregate")
    expect(b"L5 metadata_count", b"RowCount table=edge")
    expect(b"Settings saved", b"RowCount table=edge")
    expect(b"Restart planning", b"First divergence")
    expect(b"First divergence", b"L5 metadata_count", b"Aggregate")
    expect(b"L0 initial")
    expect(b"L5 metadata_count", b"Aggregate")
    expect(b"Selected pass", b"L5 metadata_count", b"Aggregate")
    expect(b"L0 initial", b"Aggregate")


if __name__ == "__main__":
    main()
