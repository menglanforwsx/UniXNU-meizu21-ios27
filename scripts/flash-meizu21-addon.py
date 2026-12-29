#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Flash a unified Meizu 21 Stage 3B NGPUADD2 addon to userdata offset 16.0 GiB (LBA +4194304).

Uses a single Android sparse image with:
  - CHUNK_TYPE_DONT_CARE (0xCAC3): skips the first 4,194,304 blocks (16.0 GiB, preserving userdata-root.img!)
  - CHUNK_TYPE_RAW       (0xCAC1): writes the NGPUADD2 blob at [16.00 .. 16.06 GiB)
  (and leaves the 430 GiB persistent APFS Data volume at [30.75 .. 460.75 GiB) completely untouched!).
"""
from __future__ import annotations
import argparse
import hashlib
import os
import pathlib
import struct
import subprocess
import sys
import tempfile

BLOCK_SIZE = 4096
SLOT_OFFSET_BLOCKS = 4194304  # 16.0 GiB
SLOT_MAX_BYTES = 48 << 20     # 48 MiB
SPARSE_MAGIC = 0xED26FF3A
CHUNK_RAW = 0xCAC1
CHUNK_DONT_CARE = 0xCAC3


def build_sparse(addon_bytes: bytes, out_path: pathlib.Path) -> tuple[int, int]:
    if len(addon_bytes) < 24 or addon_bytes[:8] != b'NGPUADD2':
        raise SystemExit('Input is not a valid NGPUADD2 addon')
    if len(addon_bytes) > SLOT_MAX_BYTES:
        raise SystemExit(f'Addon {len(addon_bytes)} B exceeds 48 MiB slot ceiling')
    total_decl = struct.unpack_from('<Q', addon_bytes, 16)[0]
    if total_decl != len(addon_bytes):
        raise SystemExit(f'NGPUADD2 length mismatch: header={total_decl}, file={len(addon_bytes)}')

    padded_len = (len(addon_bytes) + BLOCK_SIZE - 1) & ~(BLOCK_SIZE - 1)
    raw_blocks = padded_len // BLOCK_SIZE
    total_blocks = SLOT_OFFSET_BLOCKS + raw_blocks

    # Sparse header (28 B) + 2 chunk headers (12 B each) + padded raw payload
    hdr = struct.pack('<IHHHHIIII', SPARSE_MAGIC, 1, 0, 28, 12, BLOCK_SIZE, total_blocks, 2, 0)
    c_skip = struct.pack('<HHII', CHUNK_DONT_CARE, 0, SLOT_OFFSET_BLOCKS, 12)
    c_raw = struct.pack('<HHII', CHUNK_RAW, 0, raw_blocks, 12 + padded_len)

    with out_path.open('wb') as f:
        f.write(hdr)
        f.write(c_skip)
        f.write(c_raw)
        f.write(addon_bytes)
        if padded_len > len(addon_bytes):
            f.write(b'\x00' * (padded_len - len(addon_bytes)))
    return raw_blocks, total_blocks


def main() -> None:
    ap = argparse.ArgumentParser(description='Flash NGPUADD2 addon to Meizu 21 userdata+16GiB slot')
    ap.add_argument('--addon', required=True, type=pathlib.Path)
    ap.add_argument('--fastboot', default='fastboot', help='Path to fastboot executable')
    ap.add_argument('--sparse-out', type=pathlib.Path, help='Optional output sparse path (skips flashing when --dry-run)')
    ap.add_argument('--dry-run', action='store_true', help='Validate and build sparse image without invoking fastboot')
    args = ap.parse_args()

    data = args.addon.read_bytes()
    sha = hashlib.sha256(data).hexdigest()
    count = struct.unpack_from('<I', data, 8)[0]

    tmp_dir = None
    if args.sparse_out:
        sparse_path = args.sparse_out
    else:
        tmp_dir = tempfile.TemporaryDirectory(prefix='meizu21-addon-sparse-')
        sparse_path = pathlib.Path(tmp_dir.name) / 'meizu21-addon.simg'

    try:
        raw_blocks, total_blocks = build_sparse(data, sparse_path)
        print(f'NGPUADD2 verified: {len(data)} B ({count} entries, {raw_blocks} blocks @ LBA +{SLOT_OFFSET_BLOCKS}, sha256={sha[:16]}...)')
        if args.dry_run:
            print(f'DRY-RUN sparse written: {sparse_path} ({sparse_path.stat().st_size} B, total_blocks={total_blocks})')
            return

        slot_out = subprocess.check_output([args.fastboot, 'getvar', 'current-slot'], stderr=subprocess.STDOUT, text=True)
        print(slot_out.strip())
        if 'current-slot: a' not in slot_out:
            raise SystemExit('Refusing flash: current-slot is not a')
        subprocess.run([args.fastboot, 'flash', 'userdata', str(sparse_path)], check=True)
        print('MEIZU21_ADDON_FLASH_OK')
    finally:
        if tmp_dir is not None:
            tmp_dir.cleanup()


if __name__ == '__main__':
    main()
