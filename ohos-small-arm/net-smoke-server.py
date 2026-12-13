#!/usr/bin/env python3
"""Deterministic HTTP and HTTPS endpoints for Cybermode's QEMU network tests."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import ssl
import threading

HERE = Path(__file__).resolve().parent
FIXTURES = HERE / "test-fixtures"


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"

    def do_GET(self):
        if self.path == "/cybermode-probe":
            body = b"CYBERMODE_NET_OK\n"
        elif self.path == "/cybermode-https":
            body = b"CYBERMODE_HTTPS_OK\nLIGHTWEIGHT TEXT SAMPLE\n"
        else:
            self.send_error(404)
            return
        self.send_response(200)
        self.send_header("Content-Type", "text/plain; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, fmt, *args):
        return


def serve_https():
    server = ThreadingHTTPServer(("0.0.0.0", 18443), Handler)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.minimum_version = ssl.TLSVersion.TLSv1_2
    context.load_cert_chain(
        certfile=FIXTURES / "test-server-cert.pem",
        keyfile=FIXTURES / "test-server-key.pem",
    )
    server.socket = context.wrap_socket(server.socket, server_side=True)
    server.serve_forever()


def main():
    tls_thread = threading.Thread(target=serve_https, name="cybermode-https", daemon=True)
    tls_thread.start()
    ThreadingHTTPServer(("0.0.0.0", 18080), Handler).serve_forever()


if __name__ == "__main__":
    main()
