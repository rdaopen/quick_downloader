#!/usr/bin/env python3
"""Manual GTK integration test server, bound only to loopback."""
import argparse
import threading
from http.server import ThreadingHTTPServer
from run_network_tests import FixtureHandler


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=0, help="0 selects an available port")
    args = parser.parse_args()
    with ThreadingHTTPServer(("127.0.0.1", args.port), FixtureHandler) as server:
        server.daemon_threads = True
        server.pair_barrier = threading.Barrier(2)
        server.m5_lock = threading.Lock()
        server.m5_requests = {}
        base = f"http://127.0.0.1:{server.server_port}"
        print(f"SwiftGet test server: {base}", flush=True)
        for path in ("/ok", "/m7/parallel", "/m7/retry", "/m7/pause", "/m7/ignore-range", "/missing"):
            print(f"  {base}{path}", flush=True)
        print("Use unique destination filenames. Ctrl+C stops the server.", flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()
