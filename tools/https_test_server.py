#!/usr/bin/env python3
"""Local HTTPS test server for testhttps.elf.

Endpoints:
  /small  -> 200 "hello https"
  /large  -> 256 KiB, chunked + gzip
  /slow   -> sleeps 2 s, then returns a small body

Run it on a host reachable from the Pi (bind 0.0.0.0), e.g.:
  python3 tools/https_test_server.py \
      --cert testcerts/server.pem --key testcerts/server.key \
      --mismatch-cert testcerts/wrong.pem \
      --mismatch-key testcerts/wrong.key

Then on the Pi (copy ca.pem to the SD root as TESTCA.PEM):
  testhttps.elf https://<host-ip>:8443 TESTCA.PEM https://<host-ip>:8444/small
"""

import argparse
import gzip
import ssl
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

LARGE = (b"0123456789abcdef" * 16384)  # 256 KiB


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        if self.path.startswith("/slow"):
            time.sleep(2)

        if self.path.startswith("/large"):
            body = gzip.compress(LARGE)
            self.send_response(200)
            self.send_header("Content-Type", "text/plain")
            self.send_header("Content-Encoding", "gzip")
            self.send_header("Transfer-Encoding", "chunked")
            self.send_header("Connection", "close")
            self.end_headers()
            for i in range(0, len(body), 4096):
                chunk = body[i:i + 4096]
                self.wfile.write(("%x\r\n" % len(chunk)).encode() + chunk + b"\r\n")
            self.wfile.write(b"0\r\n\r\n")
            self.close_connection = True
            return

        body = b"hello https\n"
        self.send_response(200)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)
        self.close_connection = True

    def log_message(self, fmt, *args):
        print("[https-test] " + fmt % args, flush=True)


def serve(port, cert, key, label):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(certfile=cert, keyfile=key)
    httpd = ThreadingHTTPServer(("0.0.0.0", port), Handler)
    httpd.socket = ctx.wrap_socket(httpd.socket, server_side=True)
    print("[https-test] %s on 0.0.0.0:%d (%s)" % (label, port, cert), flush=True)
    httpd.serve_forever()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cert", required=True)
    ap.add_argument("--key", required=True)
    ap.add_argument("--port", type=int, default=8443)
    ap.add_argument("--mismatch-cert")
    ap.add_argument("--mismatch-key")
    ap.add_argument("--mismatch-port", type=int, default=8444)
    args = ap.parse_args()

    thread = threading.Thread(
        target=serve, args=(args.port, args.cert, args.key, "main"), daemon=True)
    thread.start()

    if args.mismatch_cert and args.mismatch_key:
        serve(args.mismatch_port, args.mismatch_cert, args.mismatch_key,
              "hostname-mismatch")
    else:
        print("[https-test] no mismatch server (test 2b will fail)", flush=True)
        while True:
            time.sleep(3600)


if __name__ == "__main__":
    main()
