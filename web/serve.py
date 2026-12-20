#!/usr/bin/env python3
"""Serve a vibempp web build locally: python3 serve.py [dir] [port]  (default: this folder, 8000)."""
import functools
import http.server
import os
import sys

root = sys.argv[1] if len(sys.argv) > 1 else os.path.dirname(os.path.abspath(__file__))
port = int(sys.argv[2]) if len(sys.argv) > 2 else 8000


class Handler(http.server.SimpleHTTPRequestHandler):
    extensions_map = {**http.server.SimpleHTTPRequestHandler.extensions_map, ".wasm": "application/wasm"}

    def end_headers(self):
        self.send_header("Cache-Control", "no-cache")  # always the latest build
        super().end_headers()


print(f"vibempp: http://localhost:{port}/  (serving {root})")
http.server.ThreadingHTTPServer(("127.0.0.1", port), functools.partial(Handler, directory=root)).serve_forever()
