#!/usr/bin/env python3
"""
Extract the GB20B (DGX Spark GB10, 10de:2e12) GSP-FMC + bootloader bundle
from the host's installed NVIDIA OpenRM nv-kernel.o_binary into
/lib/firmware/nvidia/<version>/gb20b_boot_bundle.bin for vgsp.ko.
"""
import hashlib
import os
import struct
import subprocess
import sys
import zlib

DEFAULT_VER = "580.178.04"
MAGIC = 0x31424746  # "FGB1"


def find_symbol(obj_path, sym_name):
    out = subprocess.check_output(["readelf", "-s", "-W", obj_path], text=True)
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 8 and parts[7] == sym_name:
            val = int(parts[1], 16)
            sz_s = parts[2]
            sz = int(sz_s, 16) if sz_s.startswith("0x") else int(sz_s)
            shndx = int(parts[6])
            return val, sz, shndx
    raise RuntimeError(f"symbol not found: {sym_name}")


def section_file_offset(obj_path, shndx):
    out = subprocess.check_output(["readelf", "-S", "-W", obj_path], text=True)
    tag = f"[{shndx:2d}]"
    for line in out.splitlines():
        if tag in line:
            parts = line.split()
            idx = parts.index("PROGBITS")
            return int(parts[idx + 2], 16)
    raise RuntimeError(f"section {shndx} not found")


def main():
    ver = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_VER
    obj_path = (
        sys.argv[2]
        if len(sys.argv) > 2
        else f"/usr/src/nvidia-{ver}/nvidia/nv-kernel.o_binary"
    )
    out_path = (
        sys.argv[3]
        if len(sys.argv) > 3
        else f"/lib/firmware/nvidia/{ver}/gb20b_boot_bundle.bin"
    )

    data = open(obj_path, "rb").read()
    sym_names = {
        "fmc_img": "kgspBinArchiveGspRmFmcGfwProdSigned_GB20B_BINDATA_LABEL_UCODE_IMAGE_data",
        "fmc_hash": "kgspBinArchiveGspRmFmcGfwProdSigned_GB20B_BINDATA_LABEL_UCODE_HASH_data",
        "fmc_sig": "kgspBinArchiveGspRmFmcGfwProdSigned_GB20B_BINDATA_LABEL_UCODE_SIG_data",
        "fmc_pkey": "kgspBinArchiveGspRmFmcGfwProdSigned_GB20B_BINDATA_LABEL_UCODE_PKEY_data",
        "boot_img": "kgspBinArchiveGspRmBoot_GB20B_BINDATA_LABEL_UCODE_IMAGE_PROD_data",
        "boot_desc": "kgspBinArchiveGspRmBoot_GB20B_BINDATA_LABEL_UCODE_DESC_PROD_data",
    }

    blobs = {}
    sh_cache = {}
    for key, sname in sym_names.items():
        val, sz, shndx = find_symbol(obj_path, sname)
        if shndx not in sh_cache:
            sh_cache[shndx] = section_file_offset(obj_path, shndx)
        off = sh_cache[shndx] + val
        blobs[key] = data[off : off + sz]

    if hashlib.sha384(blobs["fmc_img"]).digest() != blobs["fmc_hash"]:
        raise RuntimeError("SHA-384 mismatch between fmc_img and fmc_hash")

    desc = zlib.decompress(blobs["boot_desc"][:-8], -15)
    words = struct.unpack(f"<{len(desc) // 4}I", desc)
    manifest_off, data_off, code_off, app_ver = (
        words[8],
        words[10],
        words[12],
        words[1],
    )

    hdr = struct.pack(
        "<8I",
        MAGIC,
        2,
        len(blobs["fmc_img"]),
        len(blobs["boot_img"]),
        code_off,
        data_off,
        manifest_off,
        app_ver,
    )
    bundle = (
        hdr
        + blobs["fmc_hash"]
        + blobs["fmc_sig"]
        + blobs["fmc_pkey"]
        + blobs["fmc_img"]
        + blobs["boot_img"]
    )
    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(bundle)
    print(
        f"wrote {out_path}: {len(bundle)} B "
        f"(fmc=0x{len(blobs['fmc_img']):x} boot=0x{len(blobs['boot_img']):x} "
        f"code=0x{code_off:x} data=0x{data_off:x} man=0x{manifest_off:x} "
        f"sha256={hashlib.sha256(bundle).hexdigest()[:16]})"
    )


if __name__ == "__main__":
    main()
