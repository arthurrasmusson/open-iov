#!/usr/bin/env python3
"""Sample the emulated VRAM (BAR1) scene surface from gsp-phys-bar1.

The vid76 GUEST-WIT/SURFACE alias receipts put the GZDoom scene FBO at
va=0x120b99000 -> contiguous shadow run offset 0x15a0000 (1552x991, fmt
0xe6, RGBA8). This sampler preads that run from the host debugfs file at
intervals and writes raw frames + PNG/PPM previews + a manifest.

Usage: bar1_sampler.py <outdir> [--off 0x15a0000] [--w 1552] [--h 991]
                       [--interval 2] [--duration 600] [--tag vid120]
"""
import os, sys, time, struct, zlib

BAR1 = "/sys/kernel/debug/vgsp/gsp-phys-bar1"

def write_ppm(path, w, h, pix, bgra=False):
    rows = []
    for y in range(h):
        row = pix[y*w*4:(y+1)*w*4]
        rgb = bytearray(w*3)
        if bgra:
            rgb[0::3] = row[2::4]; rgb[1::3] = row[1::4]; rgb[2::3] = row[0::4]
        else:
            rgb[0::3] = row[0::4]; rgb[1::3] = row[1::4]; rgb[2::3] = row[2::4]
        rows.append(bytes(rgb))
    with open(path, "wb") as f:
        f.write(f"P6\n{w} {h}\n255\n".encode())
        f.write(b"".join(rows))

def stats(pix, step=997):
    n = 0; nz = 0; mn = 255; mx = 0; s = 0
    for b in pix[::step]:
        n += 1; s += b
        if b: nz += 1
        if b < mn: mn = b
        if b > mx: mx = b
    return nz, n, mn, mx, (s // max(n, 1))

def main():
    if len(sys.argv) < 2:
        print(__doc__); return 2
    out = sys.argv[1]; os.makedirs(out, exist_ok=True)
    off = 0x15a0000; w = 1552; h = 991; interval = 2.0; duration = 600.0
    tag = "bar1"
    a = sys.argv[2:]
    i = 0
    while i < len(a):
        if a[i] == "--off": off = int(a[i+1], 0); i += 2
        elif a[i] == "--w": w = int(a[i+1]); i += 2
        elif a[i] == "--h": h = int(a[i+1]); i += 2
        elif a[i] == "--interval": interval = float(a[i+1]); i += 2
        elif a[i] == "--duration": duration = float(a[i+1]); i += 2
        elif a[i] == "--tag": tag = a[i+1]; i += 2
        else: i += 1
    size = w*h*4
    try:
        fd = os.open(BAR1, os.O_RDONLY)
    except OSError as e:
        print(f"open {BAR1}: {e}"); return 1
    t0 = time.time(); n = 0
    man = open(os.path.join(out, "manifest.txt"), "w")
    while time.time() - t0 < duration:
        try:
            chunks = []
            done = 0
            while done < size:
                want = min(32768, size - done)
                c = os.pread(fd, want, off + done)
                if not c: break
                chunks.append(c); done += len(c)
            pix = b"".join(chunks)
        except OSError as e:
            print("pread:", e); break
        if len(pix) < size:
            print(f"short read {len(pix)}/{size} at off=0x{off:x}"); break
        nz, ns, mn, mx, mean = stats(pix)
        name = f"{tag}-{n:04d}"
        with open(os.path.join(out, name + ".rgba"), "wb") as f:
            f.write(pix)
        if nz > ns // 20:   # only preview frames with content
            write_ppm(os.path.join(out, name + ".ppm"), w, h, pix, bgra=False)
            write_ppm(os.path.join(out, name + "-bgra.ppm"), w, h, pix, bgra=True)
        man.write(f"{n} t={time.time()-t0:.2f} nz={nz}/{ns} min={mn} max={mx} mean={mean}\n")
        man.flush()
        print(f"frame {n} nz={nz}/{ns} min={mn} max={mx} mean={mean}", flush=True)
        n += 1
        time.sleep(interval)
    man.close(); os.close(fd)
    print(f"done {n} frames -> {out}")
    return 0

if __name__ == "__main__":
    sys.exit(main())
