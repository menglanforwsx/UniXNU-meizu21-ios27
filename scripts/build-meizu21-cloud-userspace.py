#!/usr/bin/env python3
"""Build Meizu 21 Stage 3B cloud userspace addon (NGPUADD2) + owner-trust.bundle on macOS 26.

Contains ZERO proprietary OEM firmware blobs (those are merged locally via make-meizu21-addon.py):
  - NativeAdrenoMetal.bundle (--target ios27 --pagesize 16384) + addons/NativeAdrenoMetal.publish
  - unixnu-wpa_supplicant + etc/wifi/wpa_supplicant.conf + daemons/org.unixnu.wifi.supplicant.plist
  - BlueTool + patched bluetoothd + QcaBTType0.dylib + QcaBluetooth.runtime
  - Merged 16 KiB-signed System/Library/xpc/launchd.plist + xpc/launchd.plist.sig
  - owner-trust.bundle (Apple IPSW trustcaches + Stage 3B owner CDHashes)
"""
from __future__ import annotations

import argparse
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

DEVICE = Path(__file__).resolve().parents[1]


def run(*cmd, **kw):
    return subprocess.run([str(x) for x in cmd], check=True, **kw)


@contextmanager
def os_mount(dmg: Path, work: Path):
    mp_base = work / 'os-mnt'
    mp_base.mkdir(parents=True, exist_ok=True)
    out = subprocess.check_output([
        'hdiutil', 'attach', '-readonly', '-nobrowse', '-noautoopen', '-plist',
        '-mountroot', str(mp_base), str(dmg),
    ])
    info = plistlib.loads(out)
    device = None
    actual = None
    for item in info.get('system-entities', []):
        if item.get('dev-entry') and not device:
            device = item['dev-entry']
        mp = item.get('mount-point')
        if mp and (Path(mp) / 'sbin/launchd').is_file():
            actual = Path(mp)
            break
    if not actual or not device:
        raise SystemExit(f'Could not find sbin/launchd inside mounted OS image {dmg}')
    try:
        yield actual
    finally:
        subprocess.run(['hdiutil', 'detach', device], check=False)


def ensure_pagesize_signed(path: Path, pagesize: int) -> None:
    detail = subprocess.run(
        ['codesign', '--display', '--verbose=4', str(path)],
        check=True, capture_output=True, text=True,
    ).stderr
    if not re.search(rf'^Page size={pagesize}$', detail, re.M):
        run('codesign', '--force', '--sign', '-', '--pagesize', str(pagesize),
            '--preserve-metadata=identifier,entitlements,flags', path)
        detail = subprocess.run(
            ['codesign', '--display', '--verbose=4', str(path)],
            check=True, capture_output=True, text=True,
        ).stderr
    run('codesign', '--verify', '--strict', path)
    if not re.search(rf'^Page size={pagesize}$', detail, re.M):
        raise SystemExit(f'{path} is not signed with {pagesize}-byte pages')


def bundle_cdhash(path: Path, detached: Path | None = None) -> str:
    opts = ['--detached', str(detached)] if detached else []
    run('codesign', '--verify', '--strict', *opts, path)
    detail = subprocess.run(
        ['codesign', '--display', '--verbose=4', *opts, str(path)],
        check=True, capture_output=True, text=True,
    ).stderr
    m = re.search(r'^CDHash=([0-9a-f]{40})$', detail, re.M)
    if not m:
        raise SystemExit(f'No CDHash reported for {path}')
    return m.group(1)


def merge_launchd_cache(source: Path, daemons: Path, dest: Path, job_overrides: dict | None = None) -> dict:
    original = plistlib.loads(source.read_bytes())
    merged = plistlib.loads(source.read_bytes())
    jobs = merged['LaunchDaemons']
    added = []
    for p in sorted(daemons.glob('*.plist')):
        job = plistlib.loads(p.read_bytes())
        key = '/System/Library/LaunchDaemons/' + p.name
        jobs[key] = job
        added.append(key)
    allowed = {'UserName', 'EnableTransactions', 'EnablePressuredExit', 'ThrottleInterval'}
    for label, changes in (job_overrides or {}).items():
        matches = [jobs[k] for k, j in original['LaunchDaemons'].items() if j.get('Label') == label]
        if len(matches) != 1 or not isinstance(changes, dict) or not (set(changes) <= allowed):
            raise SystemExit(f'Unexpected launchd override for {label}: {changes}')
        matches[0].update(changes)
    dest.parent.mkdir(parents=True, exist_ok=True)
    dest.write_bytes(plistlib.dumps(merged, fmt=plistlib.FMT_XML, sort_keys=False))
    run('plutil', '-convert', 'binary1', dest)
    return {'original_jobs': len(original['LaunchDaemons']), 'added_jobs': added}


def addon_hashes(addon_path: Path, work: Path) -> list[str]:
    data = addon_path.read_bytes()
    if data[:8] != b'NGPUADD2' or len(data) < 24 or struct.unpack_from('<Q', data, 16)[0] != len(data):
        raise SystemExit('Invalid NGPUADD2 addon')
    at, execs = 24, []
    for _ in range(struct.unpack_from('<I', data, 8)[0]):
        nlen, mode, size, plen = struct.unpack_from('<IIQQ', data, at)
        at += 24
        name = data[at:at + nlen - 1].decode()
        at += (nlen + 7) & ~7
        body = zlib.decompress(data[at:at + plen])
        at += (plen + 7) & ~7
        if len(body) != size:
            raise SystemExit(f'Size mismatch for {name}')
        out = work / name
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_bytes(body)
        out.chmod(mode & 0o777)
        if body[:4] in (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe', b'\xca\xfe\xba\xbf'):
            execs.append(out)
    hashes = [bundle_cdhash(e) for e in execs]
    cache = work / 'xpc/launchd.plist'
    if cache.is_file():
        hashes.append(bundle_cdhash(cache, cache.with_suffix('.plist.sig')))
    return sorted(set(hashes))


def locate_os_dmg(unixnu: Path, os_profile: str) -> tuple[Path, list[Path]]:
    # Use UniXNU's official Ipsw helper to extract/locate OS DMG and Apple IPSW trustcaches.
    sys.path.insert(0, str(unixnu / 'scripts'))
    from unixnu.cli import parser as cli_parser
    from unixnu.config import Context
    from unixnu.ipsw import Ipsw

    cli = cli_parser().parse_args(['build', 'kernel', '--os', os_profile, '-D', str(DEVICE)])
    ctx = Context(cli)
    source = Ipsw(ctx)
    os_dmg = Path(source.disk_image('OS')).resolve()
    trusts = [Path(source.extract(name)).resolve() for name in ('StaticTrustCache', 'Cryptex1,SystemTrustCache')]
    try:
        trusts.append(Path(source.extract('Cryptex1,AppTrustCache')).resolve())
    except Exception:
        pass
    return os_dmg, trusts


def find_component(unixnu: Path, name: str) -> Path:
    for c in (unixnu / 'drivers' / name, DEVICE / 'drivers' / name):
        if c.is_dir():
            return c.resolve()
    hits = sorted((unixnu / 'out/feeds').glob(f'{name}-*'))
    if hits:
        return hits[0].resolve()
    raise SystemExit(f'Component {name} not found under {unixnu}')


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--unixnu', type=Path, required=True)
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--os-profile', default='ios-27.0.1-24A446-v57ap')
    ap.add_argument('--pagesize', type=int, default=16384, choices=(4096, 16384))
    ap.add_argument('--skip-metal', action='store_true',
                    help='Skip building NativeAdrenoMetal.bundle (when merging an already-built Metal addon locally)')
    ap.add_argument('--extra-cdhash', action='append', default=[],
                    help='Additional 40-hex CDHash(es) to include in owner-trust.bundle (e.g. prebuilt NativeAdrenoMetal)')
    args = ap.parse_args()

    unixnu = args.unixnu.resolve()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    os_dmg, trust_modules = locate_os_dmg(unixnu, args.os_profile)
    print(f'OS DMG: {os_dmg} ({os_dmg.stat().st_size} B), trust modules: {len(trust_modules)}')

    nm_dir = None if args.skip_metal else find_component(unixnu, 'NativeMetal')
    ath_dir = find_component(unixnu, 'Ath12kWifi')
    qbt_dir = find_component(unixnu, 'QcaBluetooth')

    with tempfile.TemporaryDirectory(prefix='meizu21-userspace-', dir=out) as td:
        work = Path(td)
        addon = out / 'meizu21-cloud-userspace-addon.bin'
        addon.unlink(missing_ok=True)

        # 1. NativeAdrenoMetal.bundle (ios27, 16 KiB signed) — or empty seed when --skip-metal is passed
        if args.skip_metal:
            addon.write_bytes(b'NGPUADD2' + struct.pack('<IIQ', 0, 0, 24))
        else:
            plugin_dir = unixnu / 'build/native-metal-plugin-ios27'
            bundle = plugin_dir / 'NativeAdrenoMetal.bundle'
            run(sys.executable, unixnu / 'scripts/build-native-metal-plugin.py',
                '--target', 'ios27', '--out', bundle, '--pagesize', str(args.pagesize),
                '--source', nm_dir, cwd=unixnu)
            cand = work / 'metal-addon.bin'
            run(sys.executable, unixnu / 'scripts/make-gpu-addon.py', '--publish', '--no-daemon', cand,
                cwd=unixnu, env=dict(os.environ, ADRENO_PLUGIN_DIR=str(plugin_dir)))
            cand.replace(addon)

        # 2. Wi-Fi userspace (unixnu-wpa_supplicant + launchd plist; NO OEM firmware blobs!)
        wifi_stage = work / 'wifi'
        for d in ('bin', 'etc/wifi', 'daemons'):
            (wifi_stage / d).mkdir(parents=True, exist_ok=True)
        run('bash', ath_dir / 'tools/fetch-sources.sh')
        run(sys.executable, ath_dir / 'tools/build-supplicant.py', '--target', 'ios')
        sup = wifi_stage / 'bin/unixnu-wpa_supplicant'
        shutil.copy2(ath_dir / 'out/wpa-ios/bin/wpa_supplicant', sup)
        sup.chmod(0o755)
        ent = wifi_stage / 'entitlements.plist'
        ent.write_bytes(plistlib.dumps({'com.apple.private.security.no-container': True}))
        run('codesign', '--force', '--sign', '-', '--pagesize', str(args.pagesize),
            '--identifier', 'org.unixnu.wifi.supplicant', '--entitlements', ent, sup)
        (wifi_stage / 'etc/wifi/wpa_supplicant.conf').write_text(
            '# Networks arrive from the native Wi-Fi control channel.\nap_scan=1\n'
        )
        (wifi_stage / 'daemons/org.unixnu.wifi.supplicant.plist').write_bytes(plistlib.dumps({
            'Label': 'org.unixnu.wifi.supplicant',
            'ProgramArguments': ['/usr/libexec/unixnu-wpa_supplicant', '-Dsheng', '-ien0',
                                 '-c/private/var/ngpu/etc/wifi/wpa_supplicant.conf', '-q', '-s'],
            'RunAtLoad': True,
            'KeepAlive': True,
            'ThrottleInterval': 3,
            'UserName': 'root',
            'Umask': 0o77,
            'ProcessType': 'Interactive',
        }))

        # 3. Bluetooth userspace (BlueTool + patched bluetoothd + QcaBTType0.dylib) + merged launchd.plist
        bt_stage = work / 'bt-userland'
        qbt_script = qbt_dir / 'tools/build-userland.py'
        with os_mount(os_dmg, work) as mount:
            cmd = [
                sys.executable, qbt_script, bt_stage,
                '--bluetoothd', mount / 'usr/sbin/bluetoothd', '--os', 'ios27',
            ]
            if '--pagesize' in qbt_script.read_text():
                cmd += ['--pagesize', str(args.pagesize)]
            run(*cmd, env=dict(os.environ, UNIXNU_PAGE_SIZE=str(args.pagesize)))
            bt_report = json.loads((bt_stage / 'report.json').read_text())
            for rel in ('bin/BlueTool', 'bin/bluetoothd', 'lib/QcaBTType0.dylib'):
                p = bt_stage / rel
                ensure_pagesize_signed(p, args.pagesize)
                if rel in bt_report.get('files', {}):
                    bt_report['files'][rel]['sha256'] = hashlib.sha256(p.read_bytes()).hexdigest()
            marker = {
                'native_input_sha256': bt_report['native_input_sha256'],
                'files': {k: v['sha256'] for k, v in bt_report['files'].items()},
            }
            (bt_stage / 'bin/QcaBluetooth.runtime').write_text(json.dumps(marker, sort_keys=True) + '\n')

            xpc_dir = work / 'xpc'
            xpc_dir.mkdir(exist_ok=True)
            cache_report = merge_launchd_cache(
                mount / 'System/Library/xpc/launchd.plist',
                wifi_stage / 'daemons',
                xpc_dir / 'launchd.plist',
                bt_report.get('launchd_job_overrides'),
            )
            run('codesign', '--force', '--sign', '-', '--pagesize', str(args.pagesize),
                '--digest-algorithm', 'sha256', '--identifier', 'org.unixnu.meizu21.launchd-cache',
                '--detached', xpc_dir / 'launchd.plist.sig', xpc_dir / 'launchd.plist')

        cand2 = work / 'combined-addon.bin'
        run(sys.executable, unixnu / 'scripts/addon-add-dir.py', addon, cand2,
            'wifi-bin', wifi_stage / 'bin',
            'etc/wifi', wifi_stage / 'etc/wifi',
            'daemons', wifi_stage / 'daemons',
            'bluetooth-bin', bt_stage / 'bin',
            'bluetooth-lib', bt_stage / 'lib',
            'xpc', xpc_dir, cwd=unixnu)
        cand2.replace(addon)

        # 4. Owner trustcache (Apple IPSW trustcaches + all owner Mach-O & launchd.plist CDHashes)
        hashes = sorted(set(addon_hashes(addon, work / 'verify')) | {h.strip().lower() for h in args.extra_cdhash if h.strip()})
        apple_trust = work / 'apple-trust.bundle'
        run(sys.executable, unixnu / 'scripts/bundle-ipsw-trust.py', apple_trust, *trust_modules, cwd=unixnu)
        owner_trust = out / 'owner-trust.bundle'
        run(sys.executable, unixnu / 'scripts/trust-append-module.py', apple_trust, owner_trust, *hashes, cwd=unixnu)

        summary = {
            'addon_bytes': addon.stat().st_size,
            'addon_sha256': hashlib.sha256(addon.read_bytes()).hexdigest(),
            'owner_trust_bytes': owner_trust.stat().st_size,
            'owner_trust_sha256': hashlib.sha256(owner_trust.read_bytes()).hexdigest(),
            'owner_cdhashes': hashes,
            'launchd_cache': cache_report,
            'pagesize': args.pagesize,
        }
        (out / 'meizu21-cloud-userspace.json').write_text(json.dumps(summary, indent=2) + '\n')
        print(f'PASS: cloud userspace addon ({summary["addon_bytes"]} B) + owner-trust.bundle ({len(hashes)} CDHashes)')


if __name__ == '__main__':
    main()
