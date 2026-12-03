#!/usr/bin/env python3
"""a083_inject.py - host-side runtime NVA083 class-DB injector.

The stock guest driver removes NVA083_GRID_DISPLAYLESS from its active class
DB (the GRID/displayless gate).  The DDX later scans the class list returned
by NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2 for 0xA083.  This tool locates the
active TU104 class DB in the guest RAM backing file and replaces one unused
class entry (NVA082) with 0xA083, without touching any guest driver file.

Default target: /dev/shm/vgpu-guest-ram (QEMU memory-backend-file).
"""
import argparse
import mmap
import struct
import sys

# TU104 active class DB as observed after engine/GRID deletions.
# The entry at index 25 is NVA082; 0xA083 is intentionally absent.
SEQ = [
    0xC365, 0x9067, 0x902D, 0x90F1, 0x844C, 0x9072, 0x90E7, 0x90E6,
    0x9074, 0x9096, 0xC076, 0xA06C, 0xA080, 0xA140, 0xC369, 0x0060,
    0x0040, 0x0070, 0x0073, 0x007D, 0x5080, 0x50A0, 0x503B, 0x503C,
    0xA081, 0xA082, 0xA084, 0xC371, 0xC372, 0xC570, 0xC573, 0xC57A,
    0xC57B, 0xC57D, 0xC57E, 0xC572, 0x00DE, 0xC597, 0xC46F, 0xC5C0,
    0xC5B5, 0xC461, 0xC36F, 0xC361,
]
# engDesc per class as laid down by the guest module (first occurrence).
ENG = {
    0xC365: 0xD334DF00, 0x9067: 0xF3E15500, 0x902D: 0xD334DF00,
    0x90F1: 0x899E4800, 0x844C: 0xCC4C3100, 0x9072: 0x95A6F500,
    0x90E7: 0x7EF3CB00, 0x90E6: 0x7EF3CB00, 0x9074: 0x95A6F500,
    0x9096: 0x7FAFF100, 0xC076: 0x95A6F500, 0xA06C: 0xF3E15500,
    0xA080: 0x7EF3CB00, 0xA140: 0xD334DF00, 0xC369: 0xD334DF00,
    0x0060: 0x7EF3CB00, 0x0040: 0x95A6F500, 0x0070: 0x899E4800,
    0x0073: 0x55952E00, 0x007D: 0x95A6F500, 0x5080: 0x95A6F500,
    0x50A0: 0x899E4800, 0x503B: 0xCC4C3100, 0x503C: 0xCC4C3100,
    0xA081: 0x7EF3CB00, 0xA082: 0x7EF3CB00, 0xA084: 0x7EF3CB00,
    0xC371: 0x55952E00, 0xC372: 0x55952E00, 0xC570: 0x55952E00,
    0xC573: 0x55952E00, 0xC57A: 0x55952E00, 0xC57B: 0x55952E00,
    0xC57D: 0x55952E00, 0xC57E: 0x55952E00, 0xC572: 0xB0236500,
    0x00DE: 0x7EF3CB00, 0xC597: 0xD334DF00, 0xC46F: 0xF3E15500,
    0xC5C0: 0xD334DF00, 0xC5B5: 0x793CEB00, 0xC461: 0x7EF3CB00,
    0xC36F: 0xF3E15500, 0xC361: 0x7EF3CB00,
}
PAT = b"".join(struct.pack("<II", c, ENG[c]) for c in SEQ[:8])
REPLACE_INDEX = 25  # NVA082 -> NVA083


def gpa(off):
    # pc-q35 guest layout: low RAM 0..3 GiB at file offset 0; high RAM at
    # GPA 4 GiB maps to file offset 3 GiB.
    return off if off < 0xC0000000 else off + 0x40000000


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ram", default="/dev/shm/vgpu-guest-ram")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--all", action="store_true",
                    help="patch every matching class DB copy")
    ap.add_argument("--window", action="store_true",
                    help="scan the low-RAM class-DB window first (fast)")
    ap.add_argument("--index", type=int, default=REPLACE_INDEX)
    ap.add_argument("--vgpu-gate2", action="store_true",
                    help="remove NV04_DISPLAY_COMMON (0x73) by replacing its "
                         "record with NVA082, and replace the index-25 NVA082 "
                         "record with NVA083 so A083 inherits the ENG_GPU "
                         "descriptor instead of the display engine's")
    ap.add_argument("--vgpu-gate", action="store_true",
                    help="replace the NV04_DISPLAY_COMMON (0x73) record with "
                         "NVA083 instead of the index-25 NVA082 record; the "
                         "DDX tries the physical display HAL first when 0x73 "
                         "is present and only scans for 0xA083 when it is not")
    args = ap.parse_args()

    fd = open(args.ram, "r+b")
    mm = mmap.mmap(fd.fileno(), 0)
    hits = []
    pos = 0
    if args.window:
        while True:
            i = mm.find(PAT, pos, 0xA0000000)
            if i < 0:
                break
            hits.append(i)
            pos = i + 1
        if not hits:
            pos = 0
    while True:
        i = mm.find(PAT, pos)
        if i < 0:
            break
        if i not in hits:
            hits.append(i)
        pos = i + 1
    print(f"active class DB copies: {len(hits)} " +
          " ".join(f"file=0x{x:x} gpa=0x{gpa(x):x}" for x in hits))
    if not hits:
        print("no match: guest driver not loaded or layout changed", file=sys.stderr)
        return 2
    n = 0
    for i in hits:
        if n and not args.all:
            break
        if args.vgpu_gate2:
            off73 = None
            for j in range(len(SEQ)):
                o = i + j * 8
                if struct.unpack("<I", mm[o:o + 4])[0] == 0x00000073:
                    off73 = o
                    break
            off25 = i + args.index * 8
            old25 = struct.unpack("<I", mm[off25:off25 + 4])[0]
            if off73 is None:
                print(f"skip file=0x{i:x}: no NV04_DISPLAY_COMMON record")
                continue
            if old25 not in (0xA082, 0xA083):
                print(f"skip file=0x{i:x}: index {args.index} is 0x{old25:08x}")
                continue
            print(f"inject vgpu-gate2 file=0x{i:x}: 0x73 slot -> NVA082, "
                  f"index-{args.index} 0x{old25:08x} -> NVA083")
            if not args.dry_run:
                mm[off73:off73 + 4] = struct.pack("<I", 0xA082)
                mm[off25:off25 + 4] = struct.pack("<I", 0xA083)
                mm.flush()
            n += 1
            continue
        if args.vgpu_gate:
            off = None
            for j in range(len(SEQ)):
                o = i + j * 8
                if struct.unpack("<I", mm[o:o + 4])[0] == 0x00000073:
                    off = o
                    break
            if off is None:
                print(f"skip file=0x{i:x}: no NV04_DISPLAY_COMMON record")
                continue
            old = struct.unpack("<I", mm[off:off + 4])[0]
            if old == 0xA083:
                print(f"already injected at file=0x{off:x}")
                continue
            print(f"inject NVA083 at file=0x{off:x} gpa=0x{gpa(off):x} "
                  f"(was 0x{old:08x}, display-common slot)")
            if not args.dry_run:
                mm[off:off + 4] = struct.pack("<I", 0xA083)
                mm.flush()
            n += 1
            continue
        off = i + args.index * 8
        old = struct.unpack("<I", mm[off:off + 4])[0]
        if old == 0xA083:
            print(f"already injected at file=0x{off:x}")
            continue
        if old != 0xA082:
            print(f"skip file=0x{off:x}: expected NVA082, found 0x{old:08x}")
            continue
        print(f"inject NVA083 at file=0x{off:x} gpa=0x{gpa(off):x} "
              f"(was 0x{old:08x})")
        if not args.dry_run:
            mm[off:off + 4] = struct.pack("<I", 0xA083)
            mm.flush()
        n += 1
    mm.close()
    fd.close()
    return 0 if n or args.dry_run else 1


if __name__ == "__main__":
    sys.exit(main())
