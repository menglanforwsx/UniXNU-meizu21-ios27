#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Assemble local Meizu 21 (M2461 / SM8650) Stage 3B OEM firmware into an NGPUADD2 addon.

Never commits or ships proprietary vendor binaries: reads owner-pulled firmware from
--vendor-fw (e.g. F:\\unixnu-ios27\\inputs\\vendor-fw), verifies SHA-256 against the
device manifest, builds WCN7850 board-2.bin (bdwlan_m2461.elf + regdb_m2461.bin),
optionally merges a cloud-built NativeMetal/userspace NGPUADD2 addon, and emits a
validated NGPUADD2 container.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys
import zlib
from pathlib import Path

ADDON_MAGIC = b"NGPUADD2"
ATH12K_BOARD_MAGIC = b"QCA-ATH12K-BOARD\x00"
ATH12K_BD_IE_BOARD = 0
ATH12K_BD_IE_REGDB = 1
ATH12K_BD_IE_NAME = 0
ATH12K_BD_IE_DATA = 1

DEFAULT_BOARD_NAME = (
    "bus=pci,vendor=17cb,device=1107,subsystem-vendor=17cb,subsystem-device=1107,"
    "qmi-chip-id=2,qmi-board-id=255"
)
DEFAULT_REGDB_NAME = "bus=pci"

# Exact pins from Meizu 21 (M2461, Flyme 12.6.0.0A) live partition extraction.
MEIZU21_PINS = {
    "gpu/gmu_gen70900.bin": (78588, "9685f62c42543befcaee68d25355e16bf55cdb0d573bddcc9f6633f59eec3f72"),
    "gpu/gen70900_sqe.fw": (85364, "f756bafe5f69a87161c7c53385386374a791861a574c244e845baba677993842"),
    "gpu/gen70900_zap.mbn": (12088, "708678531be893356bec70c7a75ccd4a85215378ecd7017564a16b3a325fab52"),
    "wifi/amss20.bin": (6340672, "8ffc3e90ee1c3630955f02fe224ede6430540c75cea7bf150664543edca48be6"),
    "wifi/phy_ucode20.elf": (299660, "a618dcbe4905efbda7a6fe6f41da9a36d57821856b6d3ab536f65f5a40508740"),
    "wifi/bdwlan_m2461.elf": (88836, "3a67ea2258dcef24202b2dea28b194a90d77a19573731c6ad76a12e2a7cd2f0b"),
    "wifi/regdb_m2461.bin": (24278, "751d450ce3f0846407d977e0d6dfefd4c6e3a340625f739172d889954338fc78"),
    "wifi/qdss_trace_config_v2.cfg": (4913, "03f1d8ed729048597cab8668ea3bb44d4b40750431c89ca5f532170efe2d55b1"),
    "bt/hmtbtfw20.tlv": (275100, "b59239462407238305da5fcac0cbb23c3fe6cff72f779c51204d1c6dede6b700"),
    "bt/hmtnv20_m2461.bin": (9304, "5809227b0d34dca3651ca935bc1fd39c0981e7b318d934880e81382d5ca73f51"),
}


def pad4(data: bytes) -> bytes:
    rem = len(data) % 4
    return data if rem == 0 else data + b"\x00" * (4 - rem)


def pad8(data: bytes) -> bytes:
    rem = len(data) % 8
    return data if rem == 0 else data + b"\x00" * (8 - rem)


def fw_ie(ie_id: int, data: bytes) -> bytes:
    return struct.pack("<II", ie_id, len(data)) + pad4(data)


def assemble_board2(bdf: bytes, regdb: bytes, board_name: str = DEFAULT_BOARD_NAME,
                    regdb_name: str = DEFAULT_REGDB_NAME) -> bytes:
    board_ie = fw_ie(
        ATH12K_BD_IE_BOARD,
        fw_ie(ATH12K_BD_IE_NAME, board_name.encode("ascii")) + fw_ie(ATH12K_BD_IE_DATA, bdf),
    )
    regdb_ie = fw_ie(
        ATH12K_BD_IE_REGDB,
        fw_ie(ATH12K_BD_IE_NAME, regdb_name.encode("ascii")) + fw_ie(ATH12K_BD_IE_DATA, regdb),
    )
    return pad4(ATH12K_BOARD_MAGIC) + board_ie + regdb_ie


def read_addon(data: bytes) -> list[tuple[str, int, bytes]]:
    if len(data) < 24 or data[:8] != ADDON_MAGIC:
        raise ValueError("Invalid NGPUADD2 magic")
    count, _, total = struct.unpack_from("<IIQ", data, 8)
    if total != len(data):
        raise ValueError(f"NGPUADD2 size mismatch: header {total} != actual {len(data)}")
    at = 24
    entries = []
    for _ in range(count):
        plen, mode, size, packed = struct.unpack_from("<IIQQ", data, at)
        at += 24
        name = data[at:at + plen - 1].decode("utf-8")
        at += (plen + 7) & ~7
        body = zlib.decompress(data[at:at + packed])
        if len(body) != size:
            raise ValueError(f"Entry {name} size mismatch: {len(body)} != {size}")
        at += (packed + 7) & ~7
        entries.append((name, mode, body))
    if at != len(data):
        raise ValueError("Trailing bytes in NGPUADD2")
    return entries


def build_addon(entries: list[tuple[str, int, bytes]]) -> tuple[bytes, list[dict]]:
    body = bytearray()
    report = []
    seen = set()
    for name, mode, data in entries:
        if name in seen:
            raise ValueError(f"Duplicate addon entry: {name}")
        seen.add(name)
        encoded = name.encode("utf-8") + b"\x00"
        if len(encoded) > 160 or name.startswith("/") or ".." in Path(name).parts:
            raise ValueError(f"Unsafe addon path: {name}")
        packed = zlib.compress(data, 9)
        body += struct.pack("<IIQQ", len(encoded), mode, len(data), len(packed))
        body += pad8(encoded) + pad8(packed)
        report.append({
            "path": name,
            "mode": oct(mode),
            "bytes": len(data),
            "compressed_bytes": len(packed),
            "sha256": hashlib.sha256(data).hexdigest(),
        })
    total = 24 + len(body)
    blob = ADDON_MAGIC + struct.pack("<IIQ", len(entries), 0, total) + bytes(body)
    # Round-trip self-check on every build.
    parsed = read_addon(blob)
    assert [(n, m, len(b)) for n, m, b in parsed] == [(n, m, len(b)) for n, m, b in entries]
    return blob, report


def load_verified(vendor_fw: Path, rel: str, verify_pins: bool = True) -> bytes:
    path = vendor_fw / rel
    if not path.is_file():
        raise SystemExit(f"Missing local Meizu 21 vendor firmware: {path}")
    data = path.read_bytes()
    if verify_pins and rel in MEIZU21_PINS:
        want_bytes, want_sha = MEIZU21_PINS[rel]
        got_sha = hashlib.sha256(data).hexdigest()
        if len(data) != want_bytes or got_sha != want_sha:
            raise SystemExit(
                f"Firmware pin mismatch for {rel}: got {len(data)} B sha256={got_sha}, "
                f"want {want_bytes} B sha256={want_sha}"
            )
    return data


def _self_test() -> None:
    b2 = assemble_board2(b"\x7fELF" + b"\x11" * 64, b"\x22" * 32)
    assert b2.startswith(ATH12K_BOARD_MAGIC)
    entries = [
        ("firmware/gmu_gen70900.bin", 0o644, b"\xaa" * 256),
        ("firmware/ath12k/WCN7850/hw2.0/board-2.bin", 0o644, b2),
        ("firmware/qca/hmtnv20.bin", 0o644, b"\xbb" * 128),
    ]
    blob, rep = build_addon(entries)
    assert len(rep) == 3 and read_addon(blob)[1][2] == b2
    print("make-meizu21-addon self-test: PASS")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--vendor-fw", type=Path, help="Local owner-extracted vendor-fw directory")
    ap.add_argument("--output", type=Path, help="Output NGPUADD2 .bin path")
    ap.add_argument("--merge-addon", type=Path, action="append", default=[],
                    help="Optional NGPUADD2 addon to merge (e.g. NativeAdrenoMetal + userspace)")
    ap.add_argument("--skip-wifi", action="store_true", help="Exclude WCN7850 Wi-Fi blobs")
    ap.add_argument("--skip-bt", action="store_true", help="Exclude WCN7850 BT blobs")
    ap.add_argument("--skip-gpu", action="store_true", help="Exclude Adreno 750v2 GPU blobs")
    ap.add_argument("--no-pin-check", action="store_true", help="Allow non-Flyme-12.6.0.0A vendor blobs")
    ap.add_argument("--self-test", action="store_true", help="Run structural self-test and exit")
    args = ap.parse_args()

    if args.self_test:
        _self_test()
        return 0
    if not (args.vendor_fw and args.output):
        ap.error("--vendor-fw and --output are required (or pass --self-test)")

    verify = not args.no_pin_check
    entries: dict[str, tuple[int, bytes]] = {}
    for extra in args.merge_addon:
        for name, mode, data in read_addon(extra.read_bytes()):
            entries[name] = (mode, data)

    if not args.skip_gpu:
        entries["firmware/gmu_gen70900.bin"] = (0o644, load_verified(args.vendor_fw, "gpu/gmu_gen70900.bin", verify))
        entries["firmware/gen70900_sqe.fw"] = (0o644, load_verified(args.vendor_fw, "gpu/gen70900_sqe.fw", verify))
        entries["firmware/gen70900_zap.mbn"] = (0o644, load_verified(args.vendor_fw, "gpu/gen70900_zap.mbn", verify))

    if not args.skip_bt:
        entries["firmware/qca/hmtbtfw20.tlv"] = (0o644, load_verified(args.vendor_fw, "bt/hmtbtfw20.tlv", verify))
        entries["firmware/qca/hmtnv20.bin"] = (0o644, load_verified(args.vendor_fw, "bt/hmtnv20_m2461.bin", verify))

    if not args.skip_wifi:
        amss = load_verified(args.vendor_fw, "wifi/amss20.bin", verify)
        m3 = load_verified(args.vendor_fw, "wifi/phy_ucode20.elf", verify)
        bdf = load_verified(args.vendor_fw, "wifi/bdwlan_m2461.elf", verify)
        regdb = load_verified(args.vendor_fw, "wifi/regdb_m2461.bin", verify)
        qdss = load_verified(args.vendor_fw, "wifi/qdss_trace_config_v2.cfg", verify)
        board2 = assemble_board2(bdf, regdb)
        entries["firmware/ath12k/WCN7850/hw2.0/amss.bin"] = (0o644, amss)
        entries["firmware/ath12k/WCN7850/hw2.0/m3.bin"] = (0o644, m3)
        entries["firmware/ath12k/WCN7850/hw2.0/board-2.bin"] = (0o644, board2)
        entries["firmware/ath12k/WCN7850/hw2.0/qdss_cfg.bin"] = (0o644, qdss)

    ordered = [(name, mode, data) for name, (mode, data) in sorted(entries.items())]
    blob, report = build_addon(ordered)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(blob)
    summary = {
        "output": str(args.output),
        "addon_bytes": len(blob),
        "addon_sha256": hashlib.sha256(blob).hexdigest(),
        "file_count": len(report),
        "files": report,
    }
    args.output.with_suffix(".json").write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps(summary, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
