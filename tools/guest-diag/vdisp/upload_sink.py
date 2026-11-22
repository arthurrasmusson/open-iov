#!/usr/bin/env python3
"""upload_sink.py - receive POSTed files from the guest on 10.0.2.2.

Usage: upload_sink.py <bind-port> <dest-dir> [expected-name ...]
Writes each POST body to <dest-dir>/<basename of path>, prints
"UPLOAD <name> <bytes> <sha256>" per file, exits 0.
"""
import hashlib
import http.server
import os
import socketserver
import sys
import threading


class Handler(http.server.BaseHTTPRequestHandler):
    dest = '.'

    def do_POST(self):
        name = os.path.basename(self.path) or 'upload.bin'
        path = os.path.join(self.dest, name)
        n = int(self.headers.get('Content-Length', '0') or 0)
        h = hashlib.sha256()
        got = 0
        with open(path, 'wb') as f:
            while got < n:
                chunk = self.rfile.read(min(1 << 20, n - got))
                if not chunk:
                    break
                f.write(chunk)
                h.update(chunk)
                got += len(chunk)
        print('UPLOAD %s %d %s' % (name, got, h.hexdigest()), flush=True)
        self.send_response(200)
        self.end_headers()
        self.wfile.write(b'ok\n')

    def log_message(self, *a):
        pass


def main():
    port = int(sys.argv[1])
    dest = sys.argv[2]
    os.makedirs(dest, exist_ok=True)
    Handler.dest = dest
    socketserver.TCPServer.allow_reuse_address = True
    srv = socketserver.TCPServer(('0.0.0.0', port), Handler)
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    print('SINK ready on %d -> %s' % (port, dest), flush=True)
    try:
        while True:
            line = sys.stdin.readline()
            if not line or line.strip() == 'quit':
                break
    finally:
        srv.shutdown()


if __name__ == '__main__':
    main()
