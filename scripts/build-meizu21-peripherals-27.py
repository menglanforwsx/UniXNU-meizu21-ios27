#!/usr/bin/env python3
"""Build Meizu 21 Stage 3B peripherals into build/meizu21-peripherals/libMeizu21Peripherals.a:
  - UFS NGPUADD2 slot loader (MeizuAddonUfs.cpp + MeizuAddon.c)
  - Meizu 21 8-rail WCN7850 PMU + shared RSC/SMMU locks (MeizuWcnPmu.c + MeizuWcnPower.cpp)
  - SM8650 ADSP + GLINK/QRTR/GPR/AudioReach + Dual CS35L43 + NativeIOA2Audio (V57AP 24A446)
  - WCN7850 PCIe0 Wi-Fi + AWDL (WifiProbe/WifiNet/WifiAwdl/MhiBoot/Ath12kWifi)
  - WCN7850 QUP2 SE6 FIFO Bluetooth (BluetoothProbe/QcaBluetooth UART.SK)
"""
from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path.cwd().resolve()
DEVICE = Path(os.environ.get('UNIXNU_DEVICE') or Path(__file__).resolve().parents[1]).resolve()
OUT = ROOT / 'build/meizu21-peripherals'
OUT.mkdir(parents=True, exist_ok=True)
sys.path.insert(0, str(ROOT / 'scripts'))
from kernel_target import TRIPLE


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], **kw)


def find_objcopy() -> Path:
    for c in (
        shutil.which('llvm-objcopy'),
        '/opt/homebrew/opt/llvm/bin/llvm-objcopy',
        '/usr/local/opt/llvm/bin/llvm-objcopy',
    ):
        if c and Path(c).is_file():
            return Path(c)
    if shutil.which('brew'):
        p = Path(run(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin/llvm-objcopy'
        if p.is_file():
            return p
    sys.exit('llvm-objcopy not found')


def resolve_driver(name: str) -> Path:
    for cand in (ROOT / 'drivers' / name, DEVICE / 'drivers' / name):
        if cand.is_dir():
            return cand.resolve()
    feeds = ROOT / 'out/feeds'
    if feeds.is_dir():
        hits = sorted(feeds.glob(f'{name}-*'))
        if hits:
            return hits[0].resolve()
    sys.exit(f'Cannot locate component driver {name}')


def load_recipe(path: Path) -> dict:
    return json.loads(path.read_text().strip().rstrip(','))


def compile_from_record(rec: dict, src: Path, dst: Path, extra=(), emit_asm: bool = False) -> None:
    cmd, i = [], 0
    args = rec['arguments']
    while i < len(args):
        v = args[i]
        if v == rec['file']:
            cmd.append(str(src))
        elif v == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif v in ('-MF', '-MJ'):
            i += 1
        elif v == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
            i += 1
        elif emit_asm and v == '-c':
            cmd.append('-S')
        elif not v.startswith('-W') and v not in ('-MD', '-MP'):
            cmd.append(v)
        i += 1
    cmd += [
        '-Oz', '-mgeneral-regs-only',
        '-I', str(ROOT / '.cache/xnu-work/osfmk'),
        '-Wno-error', '-w',
        *(str(x) for x in extra),
    ]
    r = subprocess.run(cmd, cwd=rec['directory'], capture_output=True, text=True)
    if r.returncode:
        sys.exit(f'compile failed for {src}:\n{r.stderr[-3000:]}')


def strip_mod_init(objcopy: Path, src_obj: Path, dst_obj: Path, stem_file: str) -> None:
    run([
        objcopy,
        '--remove-section=__DATA,__mod_init_func',
        f'--globalize-symbol=__GLOBAL__sub_I_{stem_file}',
        src_obj, dst_obj,
    ])


def main() -> None:
    objcopy = find_objcopy()
    ios_sdk = Path(run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip())
    cxx_rec = load_recipe(ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')
    c_rec = load_recipe(ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json')
    bsd_rec = load_recipe(ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/kern_exec.o.json')

    pkg = DEVICE / 'package'
    ioa2_dir = resolve_driver('NativeIOA2Audio')
    wifi_dir = resolve_driver('Ath12kWifi')
    qbt_dir = resolve_driver('QcaBluetooth')
    qsh_dir = resolve_driver('QcomQshSensors')

    objects: list[Path] = []

    # 1. UFS NGPUADD2 loader + Meizu 21 8-rail WCN7850 PMU + shared locks
    for src, rec in (
        (pkg / 'MeizuAddonUfs.cpp', cxx_rec),
        (pkg / 'MeizuAddon.c', bsd_rec),
        (pkg / 'MeizuWcnPmu.c', c_rec),
        (pkg / 'MeizuWcnPower.cpp', cxx_rec),
    ):
        obj = OUT / (src.stem + '.o')
        compile_from_record(rec, src, obj, extra=['-I', pkg])
        objects.append(obj)

    # 2. SM8650 ADSP + shared Qualcomm IPC / FAT / GENI I2C / AudioReach C cores
    adsp_inc = ['-I', pkg]
    compile_from_record(cxx_rec, pkg / 'AdspProbe.cpp', OUT / 'AdspProbe.o', extra=adsp_inc)
    compile_from_record(bsd_rec, pkg / 'AdspFirmware.c', OUT / 'AdspFirmware.o', extra=adsp_inc)
    objects += [OUT / 'AdspProbe.o', OUT / 'AdspFirmware.o']
    for name in (
        'FatVolume.c', 'QcomGlink.c', 'QcomMdt.c', 'QcomQmp.c', 'QcomQrtr.c',
        'QcomRpmh.c', 'QcomSmem.c', 'QcomSmp2p.c', 'ShengQrtr.c',
        'GeniI2c.c', 'ShengGpr.c', 'ShengAudioReach.c', 'MeizuCs35l43.c',
    ):
        obj = OUT / (Path(name).stem + '.o')
        compile_from_record(c_rec, pkg / name, obj, extra=adsp_inc)
        objects.append(obj)

    # 3. NativeIOA2Audio (V57AP 24A446) + AudioProbe (Dual CS35L43 + SM8650 SEC_MI2S)
    ioa2_out = OUT / 'native-ioa2-audio'
    ioa2_out.mkdir(parents=True, exist_ok=True)
    compile_from_record(c_rec, ioa2_dir / 'src/NativeIOA2Core.c', ioa2_out / 'NativeIOA2Core.o',
                        extra=['-I', ioa2_dir / 'include'])
    compile_from_record(cxx_rec, ioa2_dir / 'src/NativeIOA2Audio.cpp', ioa2_out / 'NativeIOA2Audio.raw.s',
                        extra=['-I', ioa2_dir / 'include'], emit_asm=True)
    patch_cmd = [
        sys.executable, str(ioa2_dir / 'scripts/patch_ioa2_asm.py'),
        '--abi', 'ios27-24A446-v57ap',
        '--in', str(ioa2_out / 'NativeIOA2Audio.raw.s'),
        '--out', str(ioa2_out / 'NativeIOA2Audio.s'),
    ]
    kc_env = os.environ.get('UNIXNU_KERNELCACHE_DECOMPRESSED')
    if kc_env and Path(kc_env).is_file():
        patch_cmd += ['--kernelcache', kc_env]
    run(patch_cmd)
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', ios_sdk, '-c',
         ioa2_out / 'NativeIOA2Audio.s', '-o', ioa2_out / 'NativeIOA2Audio.late.o'])
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', ios_sdk, '-c',
         ioa2_dir / 'abi/ios27-24A446-v57ap/IOAudio2Bindings.S', '-o', ioa2_out / 'IOAudio2Bindings.o'])
    compile_from_record(cxx_rec, pkg / 'AudioProbe.cpp', OUT / 'AudioProbe.o',
                        extra=['-I', pkg, '-I', ioa2_dir / 'include'])
    objects += [
        ioa2_out / 'NativeIOA2Core.o',
        ioa2_out / 'NativeIOA2Audio.late.o',
        ioa2_out / 'IOAudio2Bindings.o',
        OUT / 'AudioProbe.o',
    ]

    # 4. WCN7850 Wi-Fi (PCIe0 + Ath12kWifi + AWDL)
    wifi_inc = ['-I', pkg, '-I', wifi_dir / 'include']
    compile_from_record(cxx_rec, pkg / 'WifiProbe.cpp', OUT / 'WifiProbe.o', extra=wifi_inc)
    compile_from_record(cxx_rec, pkg / 'WifiNet.cpp', OUT / 'WifiNet.o', extra=wifi_inc)
    strip_mod_init(objcopy, OUT / 'WifiNet.o', OUT / 'WifiNet.late.o', 'WifiNet.cpp')
    compile_from_record(cxx_rec, pkg / 'WifiAwdl.cpp', OUT / 'WifiAwdl.o', extra=wifi_inc)
    compile_from_record(c_rec, pkg / 'MhiBoot.c', OUT / 'MhiBoot.o', extra=wifi_inc)
    compile_from_record(c_rec, pkg / 'FuxiWifiGlue.c', OUT / 'FuxiWifiGlue.o', extra=wifi_inc)
    compile_from_record(bsd_rec, pkg / 'WifiFirmware.c', OUT / 'WifiFirmware.o', extra=wifi_inc)
    objects += [
        OUT / 'WifiProbe.o', OUT / 'WifiNet.late.o', OUT / 'WifiAwdl.o',
        OUT / 'MhiBoot.o', OUT / 'FuxiWifiGlue.o', OUT / 'WifiFirmware.o',
    ]
    ath_lines = run([sys.executable, str(DEVICE / 'scripts/build-ath12k-wifi.py'),
                     str(wifi_dir), str(OUT / 'ath12k-wifi')], text=True).splitlines()
    objects += [Path(line.split(' ', 1)[1]) for line in ath_lines if line.startswith('OBJ ')]

    # 5. WCN7850 Bluetooth (QUP2 SE6 FIFO + QcaBluetooth UART.SK)
    qbt_out = OUT / 'qca-bluetooth'
    qbt_out.mkdir(parents=True, exist_ok=True)
    run([sys.executable, str(qbt_dir / 'tools/prepare-linux.py')])
    qbt_inc = [
        '-I', pkg, '-I', qbt_dir / 'include', '-I', qbt_dir / 'src',
        '-I', qbt_dir / 'shim', '-I', qbt_dir / 'out/linux',
        '-Wno-sign-compare',
    ]
    for rel in ('src/qbt_core.c', 'src/qbt_linux.c', 'src/qbt_geni.c', 'src/qbt_transport.c', 'out/linux/btqca.c'):
        src = qbt_dir / rel
        obj = qbt_out / (src.stem + '.o')
        compile_from_record(bsd_rec, src, obj, extra=qbt_inc)
        objects.append(obj)
    compile_from_record(cxx_rec, pkg / 'BluetoothProbe.cpp', OUT / 'BluetoothProbe.o', extra=qbt_inc)
    compile_from_record(bsd_rec, pkg / 'BluetoothFirmware.c', OUT / 'BluetoothFirmware.o', extra=qbt_inc)
    objects += [OUT / 'BluetoothProbe.o', OUT / 'BluetoothFirmware.o']

    # 6. Stage 3C: Battery (PMIC GLINK battmgr), ICS RT6010 Haptics, TSENS Thermal + 4-domain EPSS DVFS
    compile_from_record(c_rec, pkg / 'MeizuBattmgr.c', OUT / 'MeizuBattmgr.o', extra=adsp_inc)
    compile_from_record(cxx_rec, pkg / 'MeizuBattery.cpp', OUT / 'MeizuBattery.o', extra=adsp_inc)
    strip_mod_init(objcopy, OUT / 'MeizuBattery.o', OUT / 'MeizuBattery.late.o', 'MeizuBattery.cpp')
    compile_from_record(cxx_rec, pkg / 'BatteryProbe.cpp', OUT / 'BatteryProbe.o', extra=adsp_inc)
    compile_from_record(c_rec, pkg / 'MeizuRt6010.c', OUT / 'MeizuRt6010.o', extra=adsp_inc)
    compile_from_record(cxx_rec, pkg / 'MeizuHapticsProbe.cpp', OUT / 'MeizuHapticsProbe.o',
                        extra=['-I', pkg, '-I', ioa2_dir / 'include'])
    compile_from_record(c_rec, pkg / 'MeizuThermalDvfs.c', OUT / 'MeizuThermalDvfs.o', extra=adsp_inc)
    compile_from_record(cxx_rec, pkg / 'MeizuPowerProbe.cpp', OUT / 'MeizuPowerProbe.o', extra=adsp_inc)
    objects += [
        OUT / 'MeizuBattmgr.o', OUT / 'MeizuBattery.late.o', OUT / 'BatteryProbe.o',
        OUT / 'MeizuRt6010.o', OUT / 'MeizuHapticsProbe.o',
        OUT / 'MeizuThermalDvfs.o', OUT / 'MeizuPowerProbe.o',
    ]

    # 7. Stage 3D: SM8650 QSH/SSC Sensors (FastRPC + QRTR + Compass + ALS/Prox/Accel/Gyro/Orient)
    qsh_out = OUT / 'qcom-qsh-sensors'
    qsh_out.mkdir(parents=True, exist_ok=True)
    rpc_src = (qsh_dir / 'FuxiSensorsRpc.cpp').read_text()
    old_arena = 'constexpr uint64_t kArenaPa = 0xd0800000ULL;'
    new_arena = 'constexpr uint64_t kArenaPa = 0xd5800000ULL; /* Meizu 21 D230 DRAM 3 (0xd5100000..0xd8000000) */'
    old_streams = 'constexpr uint16_t kStreams[] = {0x1004u, 0x1084u, 0x1064u};'
    new_streams = 'constexpr uint16_t kStreams[] = {0x1004u, 0x1084u, 0x1044u, 0x1064u}; /* Meizu 21 cb11 */'
    if rpc_src.count(old_arena) != 1 or rpc_src.count(old_streams) != 1:
        sys.exit('FuxiSensorsRpc.cpp SM8650 arena/stream patch mismatch')
    staged_rpc = qsh_out / 'FuxiSensorsRpc.cpp'
    staged_rpc.write_text(rpc_src.replace(old_arena, new_arena, 1).replace(old_streams, new_streams, 1))

    qsh_inc = ['-I', pkg, '-I', qsh_dir]
    compile_from_record(cxx_rec, staged_rpc, qsh_out / 'FuxiSensorsRpc.o', extra=qsh_inc)
    compile_from_record(bsd_rec, qsh_dir / 'fuxi_sensors.c', qsh_out / 'fuxi_sensors.o', extra=qsh_inc)
    objects += [qsh_out / 'FuxiSensorsRpc.o', qsh_out / 'fuxi_sensors.o']
    for name in (
        'SensorsRpc.c', 'SensorsPack.c', 'SensorsSsc.c', 'SensorsPb.c',
        'SensorsCore.c', 'SensorsFixed.c', 'SensorsOrient.c', 'SensorsHid.c',
        'SensorsCompass.c', 'FuxiSensorsHidLog.c',
    ):
        obj = qsh_out / (Path(name).stem + '.o')
        compile_from_record(c_rec, qsh_dir / name, obj, extra=qsh_inc)
        objects.append(obj)

    archive = OUT / 'libMeizu21Peripherals.a'
    archive.unlink(missing_ok=True)
    run(['xcrun', 'ar', 'rcs', archive, *objects])
    (OUT / 'build-report.json').write_text(json.dumps({
        'objects': len(objects),
        'archive_sha256': hashlib.sha256(archive.read_bytes()).hexdigest(),
    }, indent=2) + '\n')
    print(f'PASS: {len(objects)} Meizu 21 Stage 3B peripheral objects archived into {archive}')


if __name__ == '__main__':
    main()
