"""Drive the standalone optimizer debugger through a real pseudo-terminal."""

import errno
import os
import subprocess
import sys
import termios
from contextlib import ExitStack
from pathlib import Path
from unittest.mock import patch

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
    output = bytearray()
    sent = False
    # Close the parent's slave immediately after spawning and the master before waiting for the child.
    with ExitStack() as stack:
        master, slave = os.openpty()
        try:
            try:
                termios.tcsetwinsize(slave, (32, 160))
                process = stack.enter_context(
                    subprocess.Popen(command, stdin=slave, stdout=slave, stderr=slave, env=env)
                )
            finally:
                os.close(slave)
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


def check_startup_cleanup() -> None:
    for operation in ("termios.tcsetwinsize", "subprocess.Popen"):
        descriptors = os.openpty()
        with patch("os.openpty", return_value=descriptors), patch(operation, side_effect=FileNotFoundError):
            try:
                run("unused", "unused")
            except FileNotFoundError:
                pass
            else:
                raise AssertionError(f"{operation} failure was lost")
        for fd in descriptors:
            try:
                os.fstat(fd)
            except OSError as error:
                if error.errno != errno.EBADF:
                    raise
            else:
                raise AssertionError(f"{operation} failure leaked descriptor {fd}")


def main() -> None:
    check_startup_cleanup()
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
