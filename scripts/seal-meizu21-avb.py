#!/usr/bin/env python3
"""Seal a Meizu 21 boot image into a full 96 MiB partition preserving stock AVB metadata.

Meizu 21 ABL requires the original 96 MiB (0x6000000) boot partition layout with its
stock Flyme 12.6.0.0A embedded AVB vbmeta and 64-byte AVBf footer intact (device must
still be bootloader-unlocked; this never signs or bypasses verified boot).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys
from pathlib import Path

PARTITION_BYTES = 0x6000000


def inspect_metadata(partition: bytes, verify_rsa: bool = True) -> dict:
    if len(partition) != PARTITION_BYTES:
        raise ValueError(f'Expected {PARTITION_BYTES} byte boot partition, got {len(partition)}')
    magic, major, minor, original_bytes, offset, size = struct.unpack_from(
        '>4sIIQQQ', partition, len(partition) - 64
    )
    if magic != b'AVBf' or major != 1:
        raise ValueError('Missing original AVB footer (AVBf v1)')
    if not (original_bytes <= offset and offset + size <= len(partition) - 64):
        raise ValueError('AVB metadata extent is outside boot partition')
    metadata = partition[offset:offset + size]
    if metadata[:4] != b'AVB0' or len(metadata) < 256:
        raise ValueError('AVB footer points to invalid or overwritten AVB0 metadata')
    auth_bytes, aux_bytes, algorithm = struct.unpack_from('>QQI', metadata, 12)
    if 256 + auth_bytes + aux_bytes != size:
        raise ValueError('AVB0 header sizes do not match footer vbmeta size')
    rsa_verified = False
    if verify_rsa:
        if algorithm != 2:
            raise ValueError(f'Expected SHA256_RSA4096 (algorithm=2), got {algorithm}')
        hash_offset, hash_bytes, sig_offset, sig_bytes, key_offset, key_bytes = struct.unpack_from(
            '>6Q', metadata, 32
        )
        auth = metadata[256:256 + auth_bytes]
        aux = metadata[256 + auth_bytes:]
        digest = hashlib.sha256(metadata[:256] + aux).digest()
        if hash_bytes != 32 or auth[hash_offset:hash_offset + hash_bytes] != digest:
            raise ValueError('Embedded vbmeta SHA-256 mismatch')
        key = aux[key_offset:key_offset + key_bytes]
        bits = struct.unpack_from('>I', key)[0]
        if bits != 4096 or sig_bytes != bits // 8 or key_bytes != 8 + bits // 4:
            raise ValueError('Embedded vbmeta public key shape differs from RSA-4096')
        modulus = int.from_bytes(key[8:8 + bits // 8], 'big')
        signature = int.from_bytes(auth[sig_offset:sig_offset + sig_bytes], 'big')
        recovered = pow(signature, 65537, modulus).to_bytes(bits // 8, 'big')
        trailer = bytes.fromhex('3031300d060960864801650304020105000420') + digest
        expected = b'\0\1' + b'\xff' * (sig_bytes - len(trailer) - 3) + b'\0' + trailer
        if recovered != expected:
            raise ValueError('Embedded vbmeta RSA-4096 signature check failed')
        rsa_verified = True
    return {
        'original_image_bytes': original_bytes,
        'vbmeta_offset': offset,
        'vbmeta_bytes': size,
        'vbmeta_sha256': hashlib.sha256(metadata).hexdigest(),
        'embedded_metadata_signature_verified': rsa_verified,
        'replacement_kernel_signed': False,
    }


def seal_partition(image: bytes, stock: bytes, expected_stock_sha256: str | None = None,
                   verify_rsa: bool = True) -> tuple[bytes, dict]:
    stock_sha = hashlib.sha256(stock).hexdigest()
    if expected_stock_sha256 and stock_sha != expected_stock_sha256.lower():
        raise ValueError(f'Stock boot SHA-256 mismatch: {stock_sha} != {expected_stock_sha256}')
    report = inspect_metadata(stock, verify_rsa=verify_rsa)
    offset, size = report['vbmeta_offset'], report['vbmeta_bytes']
    if image[:8] != b'ANDROID!':
        raise ValueError('Replacement image is missing ANDROID! boot magic')
    if len(image) > offset:
        raise ValueError(f'Replacement boot image ({len(image)} B) overlaps stock vbmeta at {offset:#x}')
    result = bytearray(PARTITION_BYTES)
    result[:len(image)] = image
    result[offset:offset + size] = stock[offset:offset + size]
    result[-64:] = stock[-64:]
    assert inspect_metadata(bytes(result), verify_rsa=verify_rsa) == report
    report.update(
        partition_bytes=len(result),
        boot_prefix_bytes=len(image),
        stock_boot_sha256=stock_sha,
        boot_prefix_sha256=hashlib.sha256(image).hexdigest(),
    )
    return bytes(result), report


def _self_test() -> None:
    stock = bytearray(PARTITION_BYTES)
    vb_off, vb_size = PARTITION_BYTES - 0x2000, 0x1000
    auth_bytes, aux_bytes = 0x200, vb_size - 256 - 0x200
    struct.pack_into('>4s', stock, vb_off, b'AVB0')
    struct.pack_into('>QQI', stock, vb_off + 12, auth_bytes, aux_bytes, 2)
    struct.pack_into('>4sIIQQQ', stock, PARTITION_BYTES - 64, b'AVBf', 1, 0, vb_off - 0x1000, vb_off, vb_size)
    boot = b'ANDROID!' + b'\x55' * 4088
    sealed, rep = seal_partition(boot, bytes(stock), verify_rsa=False)
    assert len(sealed) == PARTITION_BYTES
    assert sealed[:len(boot)] == boot
    assert sealed[vb_off:vb_off + vb_size] == stock[vb_off:vb_off + vb_size]
    assert sealed[-64:] == stock[-64:]
    assert rep['boot_prefix_bytes'] == len(boot)
    try:
        seal_partition(b'ANDROID!' + b'\x00' * vb_off, bytes(stock), verify_rsa=False)
    except ValueError:
        pass
    else:
        raise AssertionError('Expected overlap ValueError')
    print('seal-meizu21-avb self-test: PASS')


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--image', type=Path, help='Input Android v4 boot.img')
    ap.add_argument('--stock', type=Path, help='Own-phone 96 MiB Flyme 12.6.0.0A boot.img backup')
    ap.add_argument('--output', type=Path, help='Output sealed 96 MiB boot.img')
    ap.add_argument('--expected-stock-sha256', help='Optional SHA-256 pin for the stock boot backup')
    ap.add_argument('--self-test', action='store_true', help='Run built-in structural self-test')
    args = ap.parse_args()
    if args.self_test:
        _self_test()
        return 0
    if not (args.image and args.stock and args.output):
        ap.error('--image, --stock, and --output are required (or pass --self-test)')
    sealed, report = seal_partition(
        args.image.read_bytes(), args.stock.read_bytes(), args.expected_stock_sha256
    )
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(sealed)
    args.output.with_suffix('.avb.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2))
    return 0


if __name__ == '__main__':
    sys.exit(main())
