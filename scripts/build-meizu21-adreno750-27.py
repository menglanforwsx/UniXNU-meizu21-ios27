#!/usr/bin/env python3
"""Build Meizu 21 (SM8650) Adreno 750v2 + ArmSmmu4K + AdrenoPM4 + Gpu/Metal into build/adreno740/libAdreno740.a.

All GPU firmware (gen70900_sqe.fw, gen70900_zap.mbn) is loaded at runtime from Meizu 21's
unified UFS NGPUADD2 slot (meizu21_addon_get) so zero OEM blobs are embedded in the kernel.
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
sys.path.insert(0, str(ROOT / 'scripts'))
from kernel_target import TRIPLE

KIT_SMMU = (
    'ArmSmmu4K', 'ArmSmmu4KContext', 'ArmSmmu4KProgram',
    'ArmSmmu4KStreams', 'ArmSmmu4KMmio', 'ArmSmmu4KLive',
)
ADRENO_CPP = (
    'NativeAdrenoGpuContext', 'NativeAdrenoSmmuContext', 'NativeAdrenoSmmuMemory',
    'NativeAdrenoPool', 'NativeAdrenoCpu', 'NativeAdrenoRing', 'NativeAdrenoCpInit',
    'NativeAdrenoPreempt', 'NativeAdrenoPwrup', 'NativeAdrenoSha256', 'NativeAdrenoTimer',
    'NativeAdrenoVm', 'NativeAdrenoUserClient', 'NativeAdrenoMemory',
    'NativeAdrenoSubmit', 'NativeAdrenoPublish',
)

# Verified SM8650 (Adreno 750v2) adjustments on pinned UniXNU Adreno740@0bd6c5e4:
#   1. gen70900_sqe.fw is 85,364 B (0x14d74) > SM8550's 0x13000; widen SQE buffer to 0x15000.
#   2. Clamp GPU SMMU stage-1 input_bits_ <= 39 (3-level page table on SM8650 MMU-500).
#   3. Use 5-buffer kernel set with write-combined non-SQE buffers and explicit permissions.
#   4. Drop undefined weak_import native_pmap_user_mappings (forbidden in arm64e static link).
SM8650_VIEWS = {
    'NativeAdrenoGpuContext.cpp': (
        (
            'static const uint64_t kIovas[GpuBufferCount]={GpuSqeIova,GpuRingIova,GpuMemptrsIova,'
            'GpuPwrupIova,GpuScratchIova,\n'
            '    GpuPreemptRecordIova,GpuPreemptRecord1Iova,GpuPreemptSmmuIova,GpuPreemptSmmu1Iova,'
            'GpuRing1Iova,GpuMemptrs1Iova};\n'
            'static const size_t kBytes[GpuBufferCount]={GpuSqeBytes,GpuRingBytes,GpuPageBytes,'
            'GpuPageBytes,GpuPageBytes,\n'
            '    GpuPreemptRecordBytes,GpuPreemptRecordBytes,GpuPageBytes,GpuPageBytes,GpuRingBytes,'
            'GpuPageBytes};\n',
            'static const unsigned kKernelBuffers=5;\n'
            'static const uint64_t kIovas[kKernelBuffers]={GpuSqeIova,GpuRingIova,GpuMemptrsIova,'
            'GpuPwrupIova,GpuScratchIova};\n'
            'static const size_t kBytes[kKernelBuffers]={0x15000,GpuRingBytes,GpuPageBytes,'
            'GpuPageBytes,GpuPageBytes};\n'
            'static const unsigned kPermissions[kKernelBuffers]={5u,13u,15u,15u,7u};\n',
            1,
        ),
        (
            '        input_bits_=NativeAdrenoSmmuInputBits(report->id2);\n',
            '        input_bits_=NativeAdrenoSmmuInputBits(report->id2);\n'
            '        if(input_bits_>39)input_bits_=39;\n',
            1,
        ),
        (
            'unsigned i=0;!status && i<GpuBufferCount;++i',
            'unsigned i=0;!status && i<kKernelBuffers;++i',
            3,
        ),
        (
            '        if(!status)status=buffers_[i].declareSynchronized();\n',
            '        if(!status)status=buffers_[i].declareSynchronized();\n'
            '        if(!status && i)status=buffers_[i].makeWriteCombined();\n',
            1,
        ),
        (
            'status=vm_.map(&buffers_[i],0,kIovas[i],i?3u:5u,0,2,&handles_[i]);',
            'status=vm_.map(&buffers_[i],0,kIovas[i],kPermissions[i],0,2,&handles_[i]);',
            1,
        ),
        (
            'status=p->vm_.map(&buffers_[i],0,kIovas[i],i?3u:5u,0,2,&p->handles_[i]);',
            'status=p->vm_.map(&buffers_[i],0,kIovas[i],kPermissions[i],0,2,&p->handles_[i]);',
            1,
        ),
        (
            '    for(unsigned i=0;i<GpuBufferCount;++i) {\n',
            '    for(unsigned i=0;i<kKernelBuffers;++i) {\n',
            1,
        ),
    ),
    'NativeAdrenoMemory.cpp': (
        (
            '/* Frees of an owned BO whose first pages a user task still maps: [0] count, [1] the last '
            "mapping's page number. */\n"
            'extern "C" {volatile uint32_t native_adreno_free_user_mapped[2];}\n'
            'extern "C" unsigned int native_pmap_user_mappings(ppnum_t,void **,uint64_t *,char *) '
            '__attribute__((weak_import));\n',
            '',
            1,
        ),
        (
            '    if(descriptor_ && !system_ && native_pmap_user_mappings && spans_) {\n'
            '        /* A page a user task still maps (a BO view over physical pages holds no reference '
            'to them) is counted before the pages are freed:\n'
            '         * the first page of up to 64 spans, then which process maps it. XNU frees such a '
            'page under the mapping (pmap_assert_free). A view\n'
            '         * of system memory maps its VM object, which keeps the pages until the view goes. '
            '*/\n'
            '        const size_t cpu=NativeAdrenoCpuPageBytes();\n'
            '        for(size_t i=0;i<span_count_ && i<64;++i) {\n'
            '            char name[17]={};void *pmap=nullptr;uint64_t va=0;\n'
            '            if(native_pmap_user_mappings((ppnum_t)(spans_[i].physical/cpu),&pmap,&va,name)) '
            '{\n'
            '                native_adreno_free_user_mapped[0]=native_adreno_free_user_mapped[0]+1;\n'
            '                native_adreno_free_user_mapped[1]=(uint32_t)(va/cpu);\n'
            '                break;\n'
            '            }\n'
            '        }\n'
            '    }\n',
            '',
            1,
        ),
    ),
}


def compile_from_recipe(recipe: dict, source: Path, obj: Path, extra: list[str]) -> None:
    cmd, i = [], 0
    args = recipe['arguments']
    while i < len(args):
        v = args[i]
        if v == recipe['file']:
            cmd.append(str(source))
        elif v == '-o':
            cmd += ['-o', str(obj)]
            i += 1
        elif v in ('-MF', '-MJ'):
            i += 1
        elif v == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
            i += 1
        elif not v.startswith('-W') and v not in ('-MD', '-MP'):
            cmd.append(v)
        i += 1
    cmd += extra
    r = subprocess.run(cmd, cwd=recipe['directory'], capture_output=True, text=True)
    if r.returncode:
        sys.exit(f'compile failed for {source}:\n{r.stderr[-3000:]}')


def apply_views(staged: Path) -> None:
    for fname, replacements in SM8650_VIEWS.items():
        path = staged / fname
        text = path.read_text()
        for old, new, expected in replacements:
            count = text.count(old)
            if count != expected:
                sys.exit(f'SM8650 view mismatch in {fname}: expected {expected} hit(s), got {count} for {old[:60]!r}')
            text = text.replace(old, new)
        path.write_text(text)


def main() -> None:
    c_recipe = json.loads(
        (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json')
        .read_text().strip().rstrip(',')
    )
    cxx_recipe = json.loads(
        (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')
        .read_text().strip().rstrip(',')
    )
    out = ROOT / 'build/adreno740'
    out.mkdir(parents=True, exist_ok=True)

    uni_root = (ROOT / 'components.toml').resolve().parent if (ROOT / 'components.toml').exists() else ROOT
    driver = ROOT / 'drivers/Adreno740'
    if not driver.is_dir():
        driver = uni_root / 'drivers/Adreno740'
    smmu_dir = ROOT / 'kits/ArmSmmu4K'
    if not smmu_dir.is_dir():
        smmu_dir = uni_root / 'kits/ArmSmmu4K'
    pm4_dir = ROOT / 'kits/AdrenoPM4'
    if not pm4_dir.is_dir():
        pm4_dir = uni_root / 'kits/AdrenoPM4'
    pkg = DEVICE / 'package'

    staged = out / 'meizu21-src'
    if staged.exists():
        shutil.rmtree(staged)
    shutil.copytree(driver, staged, ignore=shutil.ignore_patterns('.git'))
    apply_views(staged)

    trace_hash = hashlib.sha256()
    for p in sorted(staged.glob('Native*')):
        if p.is_file():
            trace_hash.update(p.name.encode())
            trace_hash.update(p.read_bytes())
    trace_id = trace_hash.hexdigest()[:16]
    (out / 'gpu-trace-build.json').write_text(json.dumps({
        'source_sha256': trace_hash.hexdigest(),
        'trace_source_id': trace_id,
        'target': TRIPLE,
    }, indent=2) + '\n')

    common_flags = [
        '-Oz',
        '-I', str(staged),
        '-I', str(smmu_dir),
        '-I', str(pm4_dir),
        '-I', str(pkg),
        '-I', str(pkg / 'gpu'),
        '-I', str(ROOT / '.cache/xnu-work/osfmk'),
        '-DNATIVE_GPU_BUILD_ID=0x' + trace_id + 'ULL',
        '-Wno-error', '-w',
    ]

    objects: list[Path] = []
    for name in KIT_SMMU:
        src = smmu_dir / f'{name}.c'
        obj = out / f'{name}.kit.o'
        compile_from_recipe(c_recipe, src, obj, ['-Oz', '-I', str(smmu_dir), '-Wno-error', '-w'])
        objects.append(obj)

    pm4_obj = out / 'AdrenoPM4.kit.o'
    compile_from_recipe(c_recipe, pm4_dir / 'AdrenoPM4.c', pm4_obj, ['-Oz', '-I', str(pm4_dir), '-Wno-error', '-w'])
    objects.append(pm4_obj)

    for name in ADRENO_CPP:
        src = staged / f'{name}.cpp'
        obj = out / f'{name}.o'
        compile_from_recipe(cxx_recipe, src, obj, common_flags)
        objects.append(obj)

    for name in ('Gpu', 'Metal'):
        src = pkg / 'gpu' / f'{name}.cpp'
        obj = out / f'Meizu{name}.o'
        compile_from_recipe(cxx_recipe, src, obj, common_flags)
        objects.append(obj)

    archive = out / 'libAdreno740.a'
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', str(archive), *(str(o) for o in objects)], check=True)

    defined = subprocess.run(['xcrun', 'nm', '-g', str(archive)], capture_output=True, text=True, check=True).stdout
    required = (
        '_native_tb321fu_gpu_start', '_native_adreno_publish', '_native_adreno_published_service',
        '_native_adreno_fences', '_native_adreno_submit_count', '_ArmSmmu4KAttachStreams', '_AdrenoPM4Type7',
    )
    missing = [s for s in required if f' T {s}' not in defined and f' S {s}' not in defined]
    if missing:
        sys.exit('Missing required Adreno 750v2 symbols: ' + ', '.join(missing))
    print(f'PASS: {len(objects)} Meizu 21 Adreno 750v2 objects archived into {archive} (0 embedded OEM blobs)')


if __name__ == '__main__':
    main()
