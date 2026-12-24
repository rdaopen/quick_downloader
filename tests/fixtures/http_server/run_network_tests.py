#!/usr/bin/env python3
"""Run the C integration tests against a disposable loopback HTTP server."""

from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
import subprocess
import sys
import threading
import time
from urllib.parse import urlsplit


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

    def do_GET(self):
        path = urlsplit(self.path).path
        try:
            if path == "/ok":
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
