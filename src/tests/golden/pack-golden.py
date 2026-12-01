#!/usr/bin/env python3
# pack-golden.py — turns the output of make-golden.sh into the files kept in
# the repository (testdata/golden/pools/ of the userzfs repository).
#
#   pack-golden.py OUTDIR [POOLSDIR]
#
# Each vdev image (vdevs/NAME.img.xz) becomes vdevs/NAME.uzs: a gzip stream of
#   u64 LE   image size in bytes
#   records: u64 LE offset, u64 LE length, `length` bytes   (non-zero extents)
#   end:     u64 LE 0xFFFFFFFFFFFFFFFF
# Extents are found at 64 KiB granularity; everything else reads as zero.
# The text files (zdb-config.txt, *.tsv, *.sha256, made-by.txt) are copied.
# Only the Python standard library is used (lzma, gzip).

import gzip
import lzma
import os
import shutil
import struct
import sys

CHUNK = 64 * 1024


def pack(src_xz, dst):
    with lzma.open(src_xz, "rb") as f, gzip.open(dst, "wb", compresslevel=9) as out:
        data_size = 0
        header_pos = None
        # The size is known only at the end; buffer extents per run instead.
        extents = []
        off = 0
        run_start, run = None, bytearray()
        while True:
            block = f.read(CHUNK)
            if not block:
                break
            if block.count(0) != len(block):
                if run_start is None:
                    run_start = off
                run += block
            elif run_start is not None:
                extents.append((run_start, bytes(run)))
                run_start, run = None, bytearray()
            off += len(block)
        if run_start is not None:
            extents.append((run_start, bytes(run)))
        out.write(struct.pack("<Q", off))
        for start, payload in extents:
            out.write(struct.pack("<QQ", start, len(payload)))
            out.write(payload)
        out.write(struct.pack("<Q", 0xFFFFFFFFFFFFFFFF))
    return off, sum(len(p) for _, p in extents)


def main():
    if len(sys.argv) not in (2, 3):
        print(__doc__ or "usage: pack-golden.py OUTDIR [POOLSDIR]", file=sys.stderr)
        sys.exit(2)
    src = sys.argv[1]
    dst = sys.argv[2] if len(sys.argv) == 3 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "testdata", "golden", "pools")
    os.makedirs(dst, exist_ok=True)
    for pool in sorted(os.listdir(src)):
        pdir = os.path.join(src, pool)
        if not os.path.isdir(pdir):
            continue
        qdir = os.path.join(dst, pool)
        os.makedirs(os.path.join(qdir, "vdevs"), exist_ok=True)
        for name in sorted(os.listdir(pdir)):
            if name != "vdevs":
                shutil.copyfile(os.path.join(pdir, name), os.path.join(qdir, name))
        for v in sorted(os.listdir(os.path.join(pdir, "vdevs"))):
            if not v.endswith(".img.xz"):
                continue
            out = os.path.join(qdir, "vdevs", v[:-len(".img.xz")] + ".uzs")
            size, used = pack(os.path.join(pdir, "vdevs", v), out)
            print("%-10s %-8s %5d MiB image, %6.1f MiB data, %6.1f MiB packed"
                  % (pool, v[:-7], size >> 20, used / 1048576, os.path.getsize(out) / 1048576))


if __name__ == "__main__":
    main()
