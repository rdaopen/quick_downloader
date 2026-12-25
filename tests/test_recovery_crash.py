#!/usr/bin/env python3
"""Real process-restart integration tests for M6 on POSIX.

A local fixture sends a prefix and stalls. Wait for SQLite's synced checkpoint
(not the UI progress), kill the manager, and launch a new process on the same
database. No external network requests are used.
"""
import os
from contextlib import closing
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
from http.server import ThreadingHTTPServer

sys.path.insert(0, str(Path(__file__).resolve().parent / "fixtures" / "http_server"))
from run_network_tests import FixtureHandler

ORIGINAL = b"A" * 65536 + b"B" * 65536
CHANGED = b"C" * len(ORIGINAL)


def checkpoint(db, process, require_durable):
    deadline = time.monotonic() + 12
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise AssertionError(f"downloader exited early: {process.communicate()}")
        if db.exists():
            try:
                with closing(sqlite3.connect(str(db), timeout=0.2)) as connection:
                    row = connection.execute(
                        "SELECT download_id,partial_path,durable_bytes,total_bytes,phase "
                        "FROM swiftget_recovery_v1"
                    ).fetchone()
                if row and row[1] and row[4] == 1:
                    path = Path(row[1])
                    if path.is_file() and path.stat().st_size > 0:
                        if not require_durable or 0 < row[2] <= 65536:
                            return row
            except (sqlite3.Error, FileNotFoundError):
                pass
        time.sleep(0.02)
    raise AssertionError("timed out waiting for a synced checkpoint")


def run_case(cli, base, name, env):
    with tempfile.TemporaryDirectory(prefix=f"swiftget-m9-café-{name}-") as temp:
        root = Path(temp)
        db = root / "history.db"
        output = root / "résultat-测试.bin"
        p = subprocess.Popen([cli, "--database", str(db), "--retries", "0",
                              f"{base}/m6/crash-{name}", str(output)],
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
        try:
            row = checkpoint(db, p, name != "no-etag")
            p.kill()
            p.communicate(timeout=5)
            assert p.returncode != 0
        finally:
            if p.poll() is None:
                p.kill()
                p.communicate(timeout=5)

        download_id, partial_name, durable, total, phase = row
        partial = Path(partial_name)
        assert phase == 1 and not output.exists()
        if name == "valid":
            assert 0 < durable < total
            # Deliberately append bytes not justified by the synced journal.
            # The writer must discard them before requesting the remaining range.
            with open(partial, "ab") as f:
                f.write(b"X" * 1024)
                f.flush()
                os.fsync(f.fileno())
        elif name == "missing":
            partial.unlink()
        elif name == "short":
            with open(partial, "r+b") as f:
                f.truncate(durable - 1)
        elif name == "replaced":
            partial.unlink()
            # A symlink/replacement must never be followed or removed.
            target = root / "unrelated.txt"
            target.write_bytes(b"unrelated user file")
            try:
                partial.symlink_to(target)
            except OSError:
                # Windows may prohibit symlink creation without Developer Mode.
                # A non-regular replacement directory must also remain untouched.
                partial.mkdir()
                (partial / "marker").write_bytes(b"keep")

        run = subprocess.run([cli, "--database", str(db), "--retries", "0", "--recover"],
                             text=True, encoding="utf-8", errors="replace", capture_output=True, timeout=25, env=env)
        assert run.returncode == 0, f"{name}: {run.stdout}\n{run.stderr}"
        expected = CHANGED if name == "changed" else ORIGINAL
        assert output.read_bytes() == expected, f"{name}: output bytes differ"

        with closing(sqlite3.connect(str(db))) as connection:
            records = connection.execute(
                "SELECT id,downloaded_bytes,total_bytes FROM downloads ORDER BY id"
            ).fetchall()
            assert records == [(download_id, len(expected), len(expected))], records
            assert connection.execute(
                "SELECT count(*) FROM swiftget_recovery_v1"
            ).fetchone() == (0,)
        if name == "replaced":
            assert target.read_bytes() == b"unrelated user file"
            if partial.is_symlink():
                partial.unlink()
            else:
                assert (partial / "marker").read_bytes() == b"keep"
                (partial / "marker").unlink()
                partial.rmdir()
        assert not list(root.glob(".swiftget-part-*"))
        print(f"PASS: crash recovery — {name}", flush=True)


def main():
    if len(sys.argv) != 2:
        print("Usage: test_recovery_crash.py /path/to/swiftget-cli", file=sys.stderr)
        return 2
    cli = str(Path(sys.argv[1]).resolve())
    server = ThreadingHTTPServer(("127.0.0.1", 0), FixtureHandler)
    server.daemon_threads = True
    server.pair_barrier = threading.Barrier(2)
    server.m5_lock = threading.Lock()
    server.m5_requests = {}
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    env = os.environ.copy()
    env["NO_PROXY"] = env["no_proxy"] = "127.0.0.1,localhost"
    base = f"http://127.0.0.1:{server.server_port}"
    try:
        for name in ("valid", "changed", "missing", "short", "no-etag", "replaced"):
            run_case(cli, base, name, env)
    finally:
        server.shutdown()
        server.server_close()
        thread.join()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
