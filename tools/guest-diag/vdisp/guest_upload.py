#!/usr/bin/env python3
"""guest_upload.py - POST a file from the guest to the host at 10.0.2.2."""
import http.client
import os
import sys


def main():
    host, port, path = sys.argv[1], int(sys.argv[2]), sys.argv[3]
    name = os.path.basename(path)
    n = os.path.getsize(path)
    conn = http.client.HTTPConnection(host, port, timeout=120)
    conn.putrequest('POST', '/' + name)
    conn.putheader('Content-Length', str(n))
    conn.endheaders()
    with open(path, 'rb') as f:
        while True:
            chunk = f.read(1 << 20)
            if not chunk:
                break
            conn.send(chunk)
    r = conn.getresponse()
    body = r.read().decode('utf-8', 'replace').strip()
    print('POST %s rc=%d %s' % (name, r.status, body))
    conn.close()


if __name__ == '__main__':
    main()
