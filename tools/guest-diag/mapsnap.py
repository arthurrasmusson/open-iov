#!/usr/bin/env python3
# mapsnap.py - sample a guest process's mappings and their first/last guest
# PFNs while the GL readback runs. Host-side diagnostic for r21 (the
# low-aperture destination visibility question).
import os
import sys
import time

pid = int(sys.argv[1])
dur = float(sys.argv[2]) if len(sys.argv) > 2 else 40.0
out = sys.argv[3] if len(sys.argv) > 3 else "/tmp/mapsnap.log"
end = time.time() + dur
pm = "/proc/%d/pagemap" % pid

def pfn(va):
    try:
        with open(pm, "rb") as f:
            f.seek((va // 4096) * 8)
            b = f.read(8)
        e = int.from_bytes(b, "little")
        if not (e & (1 << 63)):
            return "-"
        return "%x" % (e & ((1 << 55) - 1))
    except Exception:
        return "?"

with open(out, "w") as o:
    o.write("mapsnap pid=%d start=%.3f\n" % (pid, time.time()))
    while time.time() < end:
        if not os.path.isdir("/proc/%d" % pid):
            o.write("gone %.3f\n" % time.time())
            break
        try:
            lines = open("/proc/%d/maps" % pid).read().splitlines()
        except Exception:
            time.sleep(0.2)
            continue
        t = time.time()
        o.write("== %.3f %d maps\n" % (t, len(lines)))
        for ln in lines:
            p = ln.split()
            if not p:
                continue
            rng = p[0].split("-")
            lo = int(rng[0], 16)
            hi = int(rng[1], 16)
            name = p[-1] if len(p) >= 6 else ""
            o.write("%s %s-%s f=%s l=%s %s\n" %
                    (p[1], rng[0], rng[1], pfn(lo), pfn(hi - 4096), name))
        o.flush()
        time.sleep(0.25)
    o.write("done %.3f\n" % time.time())
