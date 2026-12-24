#!/usr/bin/env python3
"""Run the C integration tests against a disposable loopback HTTP server."""

from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
import hashlib
import subprocess
import sys
import threading
import time
from urllib.parse import urlsplit

M7_SIZE = 8 * 1024 * 1024 + 37
M7_ETAG = '"m7-v1"'
M7_CHANGED_ETAG = '"m7-v2"'

def m7_payload():
    pages = (M7_SIZE + 65535) // 65536
    data = b"".join(
        hashlib.sha256(i.to_bytes(8, "little")).digest() * 2048
        for i in range(pages)
    )
    return data[:M7_SIZE]

M7_BODY = m7_payload()
M7_CHANGED = bytes(x ^ 0xA5 for x in M7_BODY)


class FixtureHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_args):
        pass

    def send_fixture(self, status, body, **headers):
        self.send_response(status)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        for key, value in headers.items():
            self.send_header(key.replace("_", "-"), value)
        self.end_headers()
        self.close_connection = True
        if body:
            self.wfile.write(body)
            self.wfile.flush()

    def range_fixture(self, name):
        original = b"A" * 65536 + b"B" * 65536
        changed = b"C" * len(original)
        end = len(original) - 1
        range_value = self.headers.get("Range")
        etag = '"m5-original"'
        with self.server.m5_lock:
            state = self.server.m5_requests.setdefault(name, {"full": 0, "ranges": 0})
            if range_value:
                state["ranges"] += 1
            else:
                state["full"] += 1
            full_count = state["full"]
            range_count = state["ranges"]

        if range_value:
            if not range_value.startswith("bytes=") or not range_value.endswith("-"):
                self.send_fixture(416, b"invalid range")
                return
            try:
                start = int(range_value[6:-1])
            except ValueError:
                self.send_fixture(416, b"invalid range")
                return
            if not 0 < start < len(original) or self.headers.get("If-Range") != etag:
                self.send_fixture(416, b"invalid range")
                return
            if name == "changed":
                self.send_fixture(200, changed, ETag='"m5-changed"')
            elif name == "ignored":
                self.send_fixture(200, original, ETag=etag)
            elif name == "bad":
                self.send_fixture(206, original[start:], ETag=etag,
                                  Content_Range=f"bytes {start - 1}-{end}/{len(original)}")
            elif name == "no-etag":
                self.send_fixture(400, b"no valid validator")
            else:
                self.send_fixture(206, original[start:], ETag=etag,
                                  Content_Range=f"bytes {start}-{end}/{len(original)}")
            return

        if name == "valid" and full_count > 1:
            self.send_fixture(409, b"test expected a valid range, not a fresh GET")
            return
        body = changed if name == "changed" and range_count > 0 else original
        if full_count > 1:
            headers = {} if name == "no-etag" else {"ETag": '"m5-changed"' if body == changed else etag}
            self.send_fixture(200, body, **headers)
            return
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        if name != "no-etag":
            self.send_header("ETag", etag)
        self.end_headers()
        self.close_connection = True
        self.wfile.write(body[:65536])
        self.wfile.flush()
        time.sleep(1.5)
        self.wfile.write(body[65536:])
        self.wfile.flush()

    def crash_fixture(self, name):
        original = b"A" * 65536 + b"B" * 65536
        changed = b"C" * len(original)
        etag = '"m6-original"'
        range_value = self.headers.get("Range")
        with self.server.m5_lock:
            key = "crash:" + name
            state = self.server.m5_requests.setdefault(key, {"full": 0, "ranges": 0})
            if range_value:
                state["ranges"] += 1
            else:
                state["full"] += 1
            full_count = state["full"]
            range_count = state["ranges"]
        if range_value:
            if name in ("missing", "short", "no-etag", "replaced"):
                self.send_fixture(400, b"expected a clean restart")
                return
            try:
                if not range_value.startswith("bytes=") or not range_value.endswith("-"):
                    raise ValueError()
                start = int(range_value[6:-1])
                if not 0 < start <= 65536 or self.headers.get("If-Range") != etag:
                    raise ValueError()
            except ValueError:
                self.send_fixture(416, b"invalid range")
                return
            if name == "changed":
                self.send_fixture(200, changed, ETag='"m6-changed"')
            else:
                self.send_fixture(206, original[start:], ETag=etag,
                                  Content_Range=f"bytes {start}-{len(original)-1}/{len(original)}")
            return
        if full_count > 1:
            if name == "valid":
                self.send_fixture(409, b"recovery should resume the durable prefix")
                return
            body = changed if name == "changed" and range_count else original
            headers = {} if name == "no-etag" else {
                "ETag": '"m6-changed"' if body == changed else etag}
            self.send_fixture(200, body, **headers)
            return
        self.send_response(200)
        self.send_header("Content-Length", str(len(original)))
        self.send_header("Connection", "close")
        if name != "no-etag":
            self.send_header("ETag", etag)
        self.end_headers()
        self.close_connection = True
        self.wfile.write(original[:65536])
        self.wfile.flush()
        time.sleep(6)
        self.wfile.write(original[65536:])
        self.wfile.flush()

    def segment_fixture(self, name):
        value = self.headers.get("Range")
        condition = self.headers.get("If-Range")
        with self.server.m5_lock:
            if not hasattr(self.server, "m7_requests"):
                self.server.m7_requests = {}
            state = self.server.m7_requests.setdefault(name, {
                "probes": 0, "ranges": {}, "full": 0,
                "barrier": threading.Barrier(4)
            })
            if value == "bytes=0-0":
                state["probes"] += 1
                probe_number = state["probes"]
                if condition is None and probe_number > 1:
                    state["ranges"] = {}
            elif not value:
                state["full"] += 1

        if not value:
            if name in ("parallel", "retry", "pause", "crash"):
                self.send_fixture(409, b"test expected validated segmented requests")
                return
            data = M7_CHANGED if name in ("changed", "crash-changed") else M7_BODY
            etag = M7_CHANGED_ETAG if data is M7_CHANGED else M7_ETAG
            self.send_fixture(200, data, ETag=etag)
            return

        if value == "bytes=0-0":
            if name == "ignore-probe":
                self.send_fixture(200, M7_BODY, ETag=M7_ETAG)
            elif name == "crash-changed" and probe_number > 1 and condition is not None:
                self.send_fixture(200, M7_CHANGED, ETag=M7_CHANGED_ETAG)
            elif name == "no-etag":
                self.send_fixture(206, M7_BODY[:1], Content_Range=f"bytes 0-0/{M7_SIZE}")
            else:
                self.send_fixture(206, M7_BODY[:1],
                                  Content_Range=f"bytes 0-0/{M7_SIZE}", ETag=M7_ETAG)
            return

        try:
            begin, end = map(int, value[6:].split("-"))
            if not value.startswith("bytes=") or not 0 <= begin <= end < M7_SIZE:
                raise ValueError()
        except (ValueError, AttributeError):
            self.send_fixture(416, b"bad range")
            return
        if condition != M7_ETAG:
            self.send_fixture(412, b"missing If-Range")
            return

        with self.server.m5_lock:
            attempt = state["ranges"].get(begin, 0) + 1
            state["ranges"][begin] = attempt

        if name == "parallel":
            try:
                state["barrier"].wait(timeout=4)
            except threading.BrokenBarrierError:
                self.send_fixture(503, b"ranges did not overlap")
                return
        if name == "changed":
            self.send_fixture(200, M7_CHANGED, ETag=M7_CHANGED_ETAG)
            return
        if name == "ignore-range":
            self.send_fixture(200, M7_BODY, ETag=M7_ETAG)
            return
        if name == "bad-range":
            # Wrong start at unchanged length: client must reject before writing.
            wrong = begin + 1
            self.send_fixture(206, M7_BODY[begin:end + 1], ETag=M7_ETAG,
                              Content_Range=f"bytes {wrong}-{end}/{M7_SIZE}")
            return

        data = M7_BODY[begin:end + 1]
        if name == "retry":
            # Exactly one segment is interrupted after receiving actual bytes.
            # Repeating a successful segment is not allowed by this fixture.
            if begin != 0 and begin == (M7_SIZE + 3) // 4:
                if attempt == 1:
                    self.send_response(206)
                    self.send_header("Content-Length", str(len(data)))
                    self.send_header("Content-Range", f"bytes {begin}-{end}/{M7_SIZE}")
                    self.send_header("ETag", M7_ETAG)
                    self.send_header("Connection", "close")
                    self.end_headers()
                    self.close_connection = True
                    self.wfile.write(data[:65536])
                    self.wfile.flush()
                    return
                if attempt > 2:
                    self.send_fixture(409, b"retry exceeded")
                    return
            elif attempt > 1:
                self.send_fixture(409, b"successful segment was repeated")
                return

        if name in ("pause", "crash", "crash-changed", "cancel"):
            if begin == 0 and attempt > 1:
                self.send_fixture(409, b"durable segment repeated")
                return
            if begin != 0 and attempt == 1:
                self.send_response(206)
                self.send_header("Content-Length", str(len(data)))
                self.send_header("Content-Range", f"bytes {begin}-{end}/{M7_SIZE}")
                self.send_header("ETag", M7_ETAG)
                self.send_header("Connection", "close")
                self.end_headers()
                self.close_connection = True
                self.wfile.write(data[:32768])
                self.wfile.flush()
                time.sleep(6)
                self.wfile.write(data[32768:])
                self.wfile.flush()
                return

        self.send_fixture(206, data, ETag=M7_ETAG,
                          Content_Range=f"bytes {begin}-{end}/{M7_SIZE}")

    def do_GET(self):
        path = urlsplit(self.path).path
        try:
            if path.startswith("/m7/"):
                self.segment_fixture(path[4:])
            elif path.startswith("/m6/crash-"):
                self.crash_fixture(path[len("/m6/crash-"):])
            elif path.startswith("/m5/range-"):
                self.range_fixture(path[len("/m5/range-"):])
            elif path in ("/m5/retry", "/m5/retry-exhausted", "/m5/manual-retry"):
                with self.server.m5_lock:
                    count = self.server.m5_requests.get(path, 0) + 1
                    self.server.m5_requests[path] = count
                if count == 1 or path.endswith("exhausted"):
                    self.send_fixture(503, b"temporary failure")
                else:
                    self.send_fixture(200, b"swiftget-fixture\n")
            elif path == "/ok":
                self.send_fixture(200, b"swiftget-fixture\n")
            elif path == "/binary":
                self.send_fixture(200, bytes(range(256)) * (4 * 1024 * 1024 // 256))
            elif path == "/empty":
                self.send_fixture(200, b"")
            elif path == "/unknown":
                self.send_response(200)
                self.send_header("Connection", "close")
                self.end_headers()
                self.close_connection = True
                self.wfile.write(b"unknown-size\n")
                self.wfile.flush()
            elif path == "/partial":
                self.send_fixture(206, b"partial", Content_Range="bytes 0-6/100")
            elif path == "/truncated":
                self.send_response(200)
                self.send_header("Content-Length", "100")
                self.send_header("Connection", "close")
                self.end_headers()
                self.close_connection = True
                self.wfile.write(b"short")
                self.wfile.flush()
            elif path == "/encoded":
                self.send_fixture(200, b"fixture", Content_Encoding="gzip")
            elif path == "/redirect":
                self.send_fixture(302, b"redirect-page", Location="/ok")
            elif path == "/blocked-redirect":
                self.send_fixture(302, b"", Location="file:///fixture")
            elif path == "/pair":
                try:
                    self.server.pair_barrier.wait(timeout=3)
                except threading.BrokenBarrierError:
                    self.send_fixture(503, b"requests did not overlap")
                else:
                    self.send_fixture(200, b"parallel-ok\n")
            elif path == "/slow":
                time.sleep(1)
                self.send_fixture(200, b"late")
            elif path == "/drip":
                self.send_response(200)
                self.send_header("Content-Length", "10")
                self.send_header("Connection", "close")
                self.end_headers()
                self.close_connection = True
                self.wfile.write(b"first")
                self.wfile.flush()
                time.sleep(2)
                self.wfile.write(b"final")
                self.wfile.flush()
            else:
                self.send_fixture(404, b"missing")
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
            # Expected after the client cancels or times out.
            pass


def main():
    if len(sys.argv) < 2:
        print("Usage: run_network_tests.py [test command and arguments]", file=sys.stderr)
        return 2

    server = ThreadingHTTPServer(("127.0.0.1", 0), FixtureHandler)
    server.daemon_threads = True
    server.pair_barrier = threading.Barrier(2)
    server.m5_lock = threading.Lock()
    server.m5_requests = {}
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()

    env = os.environ.copy()
    env["SWIFTGET_TEST_BASE_URL"] = f"http://127.0.0.1:{server.server_port}"
    # Keep the tests deterministic even on machines configured with proxies.
    env["NO_PROXY"] = "127.0.0.1,localhost"
    env["no_proxy"] = env["NO_PROXY"]

    try:
        return subprocess.run(sys.argv[1:], env=env, timeout=90, check=False).returncode
    except subprocess.TimeoutExpired:
        print("Networking test command timed out.", file=sys.stderr)
        return 1
    finally:
        server.shutdown()
        server.server_close()
        thread.join()


if __name__ == "__main__":
    raise SystemExit(main())
