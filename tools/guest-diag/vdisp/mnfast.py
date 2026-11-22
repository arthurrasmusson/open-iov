#!/usr/bin/env python3
"""mnfast.py - fast nvClip screens[0].modeNum sampler (guest side).

Samples the NVIDIA X driver's nvClip shared area (the GL client's mode-switch
completion word) every INTERVAL ms for COUNT samples and prints one
"MODE <n>" line per sample plus a summary line.  Stdlib only.

Usage: mnfast.py [count=150] [interval_ms=5]
"""
import os
import re
import struct
import sys
import time

NVCLIP_TARGET_RE = re.compile(r'(?:^|/)\.nvidia_drv\.[^/]*$|memfd:.*nvidia_drv')
SIZE_EXACT = 0x245000
SIZE_MIN = 0x80000
SIZE_MAX = 0x800000


def find_candidate():
    best = None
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
            if not NVCLIP_TARGET_RE.search(target):
                continue
            if not (SIZE_MIN <= st.st_size <= SIZE_MAX):
                continue
            try:
                f = os.open(p, os.O_RDONLY)
                blob = os.pread(f, 12, 0)
                os.close(f)
            except OSError:
                continue
            if len(blob) < 12:
                continue
            grabbed, token, mode = struct.unpack_from('<III', blob, 0)
            if mode > 0xFFFF:
                continue
            key = (1 if st.st_size == SIZE_EXACT else 0, token != 0, pid)
            if best is None or key > best[0]:
                best = (key, pid, st.st_size, token, mode)
    return best


def main():
    count = int(sys.argv[1]) if len(sys.argv) > 1 else 150
    interval = (float(sys.argv[2]) if len(sys.argv) > 2 else 5.0) / 1000.0
    vals = []
    for i in range(count):
        c = find_candidate()
        if c is None:
            print('MODE_NONE %d' % i)
        else:
            _, pid, size, token, mode = c
            vals.append(mode)
            print('MODE %d pid=%d size=0x%x token=0x%x' % (mode, pid, size, token))
        sys.stdout.flush()
        time.sleep(interval)
    if vals:
        print('MODE_SUMMARY n=%d min=%d max=%d first=%d last=%d'
              % (len(vals), min(vals), max(vals), vals[0], vals[-1]))
    else:
        print('MODE_SUMMARY none')


if __name__ == '__main__':
    main()
