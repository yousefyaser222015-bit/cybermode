#!/usr/bin/env python3
"""Deterministic host endpoint for the Cybermode QEMU networking smoke test."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path != "/cybermode-probe":
            self.send_error(404)
            return
        body = b"CYBERMODE_NET_OK\n"
        self.send_response(200)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, fmt, *args):
        return


ThreadingHTTPServer(("0.0.0.0", 18080), Handler).serve_forever()
