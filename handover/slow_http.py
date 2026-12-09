#!/usr/bin/env python3
"""Serves one file slowly, so that Telegram downloads a URL video for 20-60 s (sendVideo by URL stays in flight).

Usage: slow_http.py <file> <port> [bytes per second]
The URL is http://<public IPv4 address>.nip.io/video.mp4?anything; query strings are ignored, so the harness can make
each URL unique. Telegram's servers download the file, so the port must be reachable from the Internet, and the URL
must have a host name on port 80: Telegram didn't download a URL with an IP address and gave up after about 15 s
(docs/hot-handover/evidence/live-2026-12-07). Serve on port 80, or forward port 80 of the public host to the port.
"""
import http.server
import os
import sys
import time

PATH, PORT = sys.argv[1], int(sys.argv[2])
RATE = int(sys.argv[3]) if len(sys.argv) > 3 else 100000


class Handler(http.server.BaseHTTPRequestHandler):
    def do_HEAD(self):
        self.send_headers()

    def do_GET(self):
        self.send_headers()
        start = time.time()
        sent = 0
        with open(PATH, 'rb') as f:
            while True:
                chunk = f.read(16384)
                if not chunk:
                    break
                self.wfile.write(chunk)
                sent += len(chunk)
                delay = sent / RATE - (time.time() - start)
                if delay > 0:
                    time.sleep(delay)
        self.log_message('sent %d bytes in %.1f s', sent, time.time() - start)

    def send_headers(self):
        self.send_response(200)
        self.send_header('Content-Type', 'video/mp4')
        self.send_header('Content-Length', str(os.path.getsize(PATH)))
        self.end_headers()


http.server.ThreadingHTTPServer(('', PORT), Handler).serve_forever()
