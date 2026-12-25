#!/usr/bin/env python3
"""Process crash tests for durable, non-contiguous segment checkpoints."""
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
from run_network_tests import FixtureHandler, M7_BODY, M7_CHANGED


def wait_checkpoint(db, process):
    deadline = time.monotonic() + 12
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise AssertionError(f"downloader exited early: {process.communicate()}")
        try:
            with closing(sqlite3.connect(str(db), timeout=0.2)) as connection:
                row = connection.execute(
                    "SELECT r.download_id,r.partial_path,r.total_bytes,r.durable_bytes,"
                    "s.segment_count,s.completed_mask FROM swiftget_recovery_v1 r "
                    "JOIN swiftget_segment_sets_v1 s ON r.download_id=s.download_id "
                    "WHERE r.phase=1"
                ).fetchone()
            if row and row[5] == 1:
                assert row[2:] == (len(M7_BODY), 0, 4, 1), row
                assert Path(row[1]).stat().st_size == len(M7_BODY)
                return row
        except (sqlite3.Error, FileNotFoundError):
            pass
        time.sleep(0.02)
    raise AssertionError("timed out waiting for durable segment")


def run_case(cli, base, name, env):
    with tempfile.TemporaryDirectory(prefix=f"swiftget-m9-café-{name}-") as temp:
        root = Path(temp)
        db = root / "history.db"
        output = root / "résultat-测试.bin"
        p = subprocess.Popen(
            [cli, "--database", str(db), "--segments", "4", "--retries", "0",
             f"{base}/m7/{name}", str(output)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
        try:
            row = wait_checkpoint(db, p)
            p.kill()
            p.communicate(timeout=5)
            assert p.returncode != 0
        finally:
            if p.poll() is None:
                p.kill()
                p.communicate(timeout=5)

        download_id, partial_name, *_ = row
        assert not output.exists()
        if name == "crash":
            # Poison an incomplete range. Recovery must overwrite it in full.
            with open(partial_name, "r+b") as f:
                f.seek((len(M7_BODY) + 3) // 4)
                f.write(b"X" * 65536)
                f.flush()
                os.fsync(f.fileno())

        # Different concurrency cap; the persisted four-range geometry must win.
        run = subprocess.run(
            [cli, "--database", str(db), "--segments", "2", "--retries", "0", "--recover"],
            capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=30, env=env)
        assert run.returncode == 0, f"{name}: {run.stdout}\n{run.stderr}"
        expected = M7_CHANGED if name == "crash-changed" else M7_BODY
        assert output.read_bytes() == expected, name
        with closing(sqlite3.connect(str(db))) as connection:
            assert connection.execute(
                "SELECT id, downloaded_bytes, total_bytes FROM downloads ORDER BY id"
            ).fetchall() == [(download_id, len(expected), len(expected))]
            for table in ("swiftget_recovery_v1", "swiftget_segment_sets_v1"):
                assert connection.execute(f"SELECT count(*) FROM {table}").fetchone() == (0,)
        assert not list(root.glob(".swiftget-part-*"))
        print(f"PASS: segmented crash recovery — {name}", flush=True)


def main():
    if len(sys.argv) != 2:
        print("Usage: test_segment_crash.py /path/to/swiftget-cli", file=sys.stderr)
        return 2
    cli = str(Path(sys.argv[1]).resolve())
    server = ThreadingHTTPServer(("127.0.0.1", 0), FixtureHandler)
    server.daemon_threads = True
    server.m5_lock = threading.Lock()
    server.m5_requests = {}
    server.pair_barrier = threading.Barrier(2)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    env = dict(os.environ, NO_PROXY="127.0.0.1,localhost", no_proxy="127.0.0.1,localhost")
    base = f"http://127.0.0.1:{server.server_port}"
    try:
        for name in ("crash", "crash-changed"):
            run_case(cli, base, name, env)
    finally:
        server.shutdown()
        server.server_close()
        thread.join()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
