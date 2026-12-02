#!/usr/bin/env python3
"""Interrupt a writer while an immutable data block exists but is still uncommitted."""

import errno
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time


def main():
    if not hasattr(os, "mkfifo"):
        return 77
    cli = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(prefix="stratum-crash-") as directory:
        root = Path(directory)
        database = root / "data"

        def run(*args, check=True):
            return subprocess.run([cli, *args, "--db", database], check=check,
                                  capture_output=True, text=True, timeout=5, cwd=root)

        run("sql", "CREATE TABLE events (id INT64)")
        run("sql", "INSERT INTO events VALUES (1)")

        def count():
            answer = run("sql", "--json", "SELECT COUNT(*) FROM events").stdout
            return json.loads(answer)["rows"][0][0]

        before = set((database / ".stratum-segments").glob("*.blk"))
        fifo = root / "input.fifo"
        os.mkfifo(fifo)
        writer = subprocess.Popen([cli, "import", "events", fifo, "--append", "--db", database],
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        fd = None
        try:
            deadline = time.monotonic() + 10
            while fd is None and time.monotonic() < deadline:
                if writer.poll() is not None:
                    raise RuntimeError(writer.communicate())
                try:
                    fd = os.open(fifo, os.O_WRONLY | os.O_NONBLOCK)
                except OSError as error:
                    if error.errno != errno.ENXIO:
                        raise
                    time.sleep(0.02)
            assert fd is not None, "writer never opened the FIFO"
            os.set_blocking(fd, True)
            with os.fdopen(fd, "wb", closefd=False) as pipe:
                pipe.write(b"id\n" + b"2\n" * 16384)
                pipe.flush()
                while not set((database / ".stratum-segments").glob("*.blk")) - before:
                    assert time.monotonic() < deadline, "writer never reached the durable block stage"
                    assert writer.poll() is None, writer.communicate()
                    time.sleep(0.02)
                assert count() == "1"
                busy = run("sql", "INSERT INTO events VALUES (3)", check=False)
                assert busy.returncode == 1 and "busy" in busy.stderr, busy.stderr
                writer.kill()
                writer.wait(timeout=5)
        finally:
            if writer.poll() is None:
                writer.kill()
            writer.communicate(timeout=5)
            if fd is not None:
                os.close(fd)

        assert count() == "1", "partial append became visible"
        run("sql", "INSERT INTO events VALUES (4)")
        assert count() == "2", "a recovered writer did not commit"
        run("verify")
        backup = root / "backup"
        run("backup", "backup")
        assert len(list((backup / ".stratum-segments").glob("*.blk"))) == 2, "backup included orphaned blocks"
        subprocess.run([cli, "verify", "--db", backup], check=True, timeout=5)
    return 0


if __name__ == "__main__":
    sys.exit(main())
