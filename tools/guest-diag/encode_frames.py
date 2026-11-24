#!/usr/bin/env python3
"""Assemble sampled VRAM frames into a 60 fps H.264 video.

Reads <dir>/manifest.txt (index t=... nz=... mean=...), picks frames with
content, dedupes identical frames, builds an ffmpeg concat list with each
distinct frame's real duration, and encodes 60 fps with a caption.

Usage: encode_frames.py <dir> <out.mp4> [--tag vid125]
"""
import os, sys, subprocess

def main():
    if len(sys.argv) < 3:
        print(__doc__); return 2
    d, out = sys.argv[1], sys.argv[2]
    tag = "vid"
    if "--tag" in sys.argv: tag = sys.argv[sys.argv.index("--tag")+1]
    man = os.path.join(d, "manifest.txt")
    frames = []
    for line in open(man):
        p = line.split()
        if not p: continue
        idx = int(p[0]); nz = 0; mean = 0; t = 0.0
        for tok in p[1:]:
            if tok.startswith("nz="):
                a = tok[3:].split("/"); nz = int(a[0])
            elif tok.startswith("mean="): mean = int(tok[5:])
            elif tok.startswith("t="): t = float(tok[2:])
        frames.append((idx, t, nz, mean))
    # content frames
    cand = [f for f in frames if f[2] > 0]
    if not cand:
        print(f"no content frames in {man}"); return 1
    # choose the sharper of RGBA/BGRA preview by file size (both exist for content)
    picks = []
    seen = set()
    for idx, t, nz, mean in cand:
        base = os.path.join(d, f"{tag}-{idx:04d}")
        ppm = base + ".ppm"
        if not os.path.exists(ppm):
            ppm = base + "-bgra.ppm"
        if not os.path.exists(ppm):
            continue
        data = open(ppm, "rb").read()
        h = hash(data)
        if h in seen:
            continue
        seen.add(h)
        picks.append((base + ".ppm", t))
    if not picks:
        print("no decodable frames"); return 1
    # durations from timestamps (natural speed), clamp
    lines = []
    for i, (p, t) in enumerate(picks):
        if i + 1 < len(picks):
            dur = max(0.02, min(5.0, picks[i+1][1] - t))
        else:
            dur = 2.0
        lines.append(f"file '{p}'\nduration {dur:.3f}\n")
    # repeat last for a hold
    lines.append(f"file '{picks[-1][0]}'\n")
    lst = os.path.join(d, "concat.txt")
    open(lst, "w").write("".join(lines))
    cap = ("GZDoom 4.14.2 - Freedoom MAP01 - native OpenGL on the open-iov vGPU "
           "(guest NVIDIA 570.144) - scene FBO sampled on the host")
    filt = (f"scale=1280:-2,pad=1280:720:(ow-iw)/2:(oh-ih)/2:black,"
            f"drawtext=text='{cap}':fontsize=18:fontcolor=white:box=1:boxcolor=black@0.6:"
            f"x=10:y=10")
    cmd = ["ffmpeg", "-y", "-hide_banner", "-loglevel", "warning",
           "-f", "concat", "-safe", "0", "-i", lst,
           "-vf", filt, "-r", "60", "-c:v", "libx264", "-preset", "ultrafast",
           "-crf", "20", "-pix_fmt", "yuv420p", "-movflags", "+faststart", out]
    print("picks:", len(picks), "->", out)
    rc = subprocess.call(cmd)
    print("ffmpeg rc=", rc)
    return rc

if __name__ == "__main__":
    sys.exit(main())
