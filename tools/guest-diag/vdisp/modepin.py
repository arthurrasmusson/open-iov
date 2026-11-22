#!/usr/bin/env python3
"""modepin.py - diagnostic: hold nvClip screens[0].modeNum at an even value.

Usage: modepin.py [seconds=10] [value=2]
Writes the value every 1 ms through /proc/<Xorg>/fd/<nvClip fd>.
"""
import os
import re
import struct
import sys
import time

NVCLIP_TARGET_RE = re.compile(r'(?:^|/)\.nvidia_drv\.[^/]*$|memfd:.*nvidia_drv')
SIZE_MIN, SIZE_MAX = 0x80000, 0x800000


def find():
    for name in os.listdir('/proc'):
        if not name.isdigit():
            continue
        pid = int(name)
        try:
            comm = open('/proc/%d/comm' % pid, 'rb').read().decode().strip()
        except OSError:
            continue
        if comm not in ('Xorg', 'X'):
            continue
        fd_dir = '/proc/%d/fd' % pid
        try:
            fds = os.listdir(fd_dir)
        except OSError:
            continue
        for fd in fds:
            if not fd.isdigit():
                continue
            p = os.path.join(fd_dir, fd)
            try:
                target = os.readlink(p)
                st = os.stat(p)
            except OSError:
                continue
            if NVCLIP_TARGET_RE.search(target) and SIZE_MIN <= st.st_size <= SIZE_MAX:
                try:
                    f = os.open(p, os.O_RDWR)
                except OSError:
                    continue
                return f, pid, int(fd), st.st_size
    return None, 0, 0, 0


def main():
    secs = float(sys.argv[1]) if len(sys.argv) > 1 else 10.0
    val = int(sys.argv[2], 0) if len(sys.argv) > 2 else 2
    f, pid, fd, size = find()
    if f is None:
        print('MODEPIN no-nvclip')
        return 3
    print('MODEPIN pid=%d fd=%d size=0x%x value=%d secs=%g'
          % (pid, fd, size, val, secs))
    blob = struct.pack('<I', val)
    t0 = time.monotonic()
    n = 0
    while time.monotonic() - t0 < secs:
        try:
            os.pwrite(f, blob, 0x8)
        except OSError as e:
            print('MODEPIN write-error %s' % e)
            break
        n += 1
        time.sleep(0.001)
    os.close(f)
    print('MODEPIN writes=%d' % n)
    return 0


if __name__ == '__main__':
    sys.exit(main())
