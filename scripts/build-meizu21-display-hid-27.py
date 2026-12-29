#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build Stage 3A archives for Meizu 21 (M2461 / SM8650) on V57AP iOS 27.0.1 (24A446):
  1. build/native-legacy-display/libNativeLegacyDisplay.late.a
       - GopFramebuffer (NativeLegacyDisplay + NativeGOPPresenter) PAC-verified against V57AP 24A446
       - SoftwareAES (NativeAES) PAC-verified against V57AP 24A446
       - AppleKeyStoreState (NativeKeyStoreEvents + KeyStoreProbe)
       - MeizuBacklight (DSI0 0x0ae94000 DCS 0x51 inverted DBV 0..4095)
       - LegacyDisplayProbe + LegacyDisplaySupport27
  2. build/meizu21-hid/libMeizu21Hid.a
       - ShengHidInput (NativeHidInput) PAC-verified against V57AP 24A446 IOHIDDevice
       - FuxiHidButtons (Consumer Control Power/Vol+/Vol-) PAC-verified against V57AP 24A446 IOHIDEventService
       - MeizuGoodixTouch (Berlin-D 10-point SPI touch over TLMM GPIOs 48..51/161/162)
       - MeizuButtonProbe (SPMI Arbiter v7 read-only observer for PMK8550 PON + PM8550 GPIO6)
       - HidInputProbe
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys

ROOT = Path.cwd().resolve()
DEVICE = Path(os.environ.get('UNIXNU_DEVICE') or Path(__file__).resolve().parents[1]).resolve()
sys.path.insert(0, str(ROOT / 'scripts'))
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))

from kernel_target import ARCH, IOS_VERSION, TRIPLE

_parser = argparse.ArgumentParser(add_help=False)
_parser.add_argument('--pagesize', default=os.environ.get('UNIXNU_PAGE_SIZE') or '16384')
_cli_args, _ = _parser.parse_known_args()
PAGE_SIZE = int(_cli_args.pagesize)
if PAGE_SIZE not in (4096, 16384):
    raise SystemExit(f'Unsupported --pagesize {PAGE_SIZE}')

BUILD = os.environ.get('UNIXNU_IPSW_BUILD') or '24A446'
if ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27' or BUILD != '24A446':
    raise SystemExit(f'Meizu 21 Stage 3A builder supports arm64e iOS 27 (24A446), got {ARCH} {IOS_VERSION} {BUILD}')

OUT_DISP = ROOT / 'build/native-legacy-display'
OUT_HID = ROOT / 'build/meizu21-hid'
OUT_DISP.mkdir(parents=True, exist_ok=True)
OUT_HID.mkdir(parents=True, exist_ok=True)
OBJ = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
ABI_DIR = DEVICE / 'scripts/abi'

LD_ABI = json.loads((ABI_DIR / 'legacy-display-24A446-v57ap.json').read_text())
AES_ABI = json.loads((ABI_DIR / 'software-aes-24A446-v57ap.json').read_text())
HID_ABI = json.loads((ABI_DIR / 'hid-device-24A446-v57ap.json').read_text())
HID_EVT_ABI = json.loads((ABI_DIR / 'hid-event-service-24A446-v57ap.json').read_text())

BASE = LD_ABI.get('base_slots', 168)
SLIDE = int(LD_ABI['collection_slide'], 16)
PURE_TARGET = int(LD_ABI['pure_target'], 16)


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=600, **kw)


def require(cond, msg):
    if not cond:
        raise SystemExit(msg)


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def discriminator(name):
    """clang ptrauth_string_discriminator: SipHash-2-4 with fixed key, mod 0xffff + 1."""
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask  # noqa: E731
    key = bytes([0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79, 0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4])
    k0, k1 = struct.unpack('<2Q', key)
    v = [0x736f6d6570736575 ^ k0, 0x646f72616e646f6d ^ k1, 0x6c7967656e657261 ^ k0, 0x7465646279746573 ^ k1]

    def rounds(n):
        for _ in range(n):
            v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)

    data = name.encode()
    full = len(data) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from('<Q', data, i)[0]
        v[3] ^= m; rounds(2); v[0] ^= m
    b = (len(data) << 56) & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xff; rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xffff + 1


def macho(data):
    magic, cpu, _, _, count = struct.unpack_from('<5I', data)
    require(magic == 0xfeedfacf and cpu == 0x100000c, 'expected arm64e Mach-O object')
    commands, segments, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from('<2I', data, offset)
        commands.append((command, offset, size))
        if command == 0x19:
            nsects = struct.unpack_from('<I', data, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                va, length, fileoff = struct.unpack_from('<QQI', data, at + 32)
                sections.append({'name': data[at:at + 16].rstrip(b'\0').decode(), 'va': va, 'size': length,
                                 'fileoff': fileoff, 'command_offset': at})
            segments.append({'sections': sections})
        offset += size
    return {'commands': commands, 'segments': segments}


def object_symbols(data):
    commands = macho(data)['commands']
    st = next(p for c, p, _ in commands if c == 2)
    sy, count, strings, _ = struct.unpack_from('<4I', data, st + 8)
    found = []
    for i in range(count):
        ix, kind, _, _, va = struct.unpack_from('<IBBHQ', data, sy + i * 16)
        found.append((data[strings + ix:data.index(b'\0', strings + ix)].decode(), va, kind))
    return found


def object_vtable(data, found, name, count):
    va = next(v for n, v, _ in found if n == name)
    entries = {}
    for segment in macho(data)['segments']:
        for sec in segment['sections']:
            if sec['va'] <= va < sec['va'] + sec['size']:
                ro, rc = struct.unpack_from('<2I', data, sec['command_offset'] + 56)
                for i in range(rc):
                    offset, bits = struct.unpack_from('<2I', data, ro + i * 8)
                    if (bits >> 27) & 1 and ((bits >> 25) & 3) == 3 and (bits >> 28) == 11:
                        entries[sec['va'] + offset] = (
                            found[bits & 0xffffff][0],
                            struct.unpack_from('<Q', data, sec['fileoff'] + offset)[0],
                        )
    return [entries.get(va + 16 + i * 8) for i in range(count)]


def _globalize_macho64_symbol(obj_path: Path, sym_name: str) -> None:
    """Promote a local Mach-O 64-bit symbol to external when Linux llvm-objcopy lacks --globalize-symbol."""
    data = bytearray(obj_path.read_bytes())
    magic, _, _, _, ncmds = struct.unpack_from('<5I', data, 0)
    require(magic == 0xfeedfacf, f'{obj_path}: not 64-bit Mach-O')
    symtab_off = dysymtab_off = None
    sections = []
    off = 32
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<2I', data, off)
        if cmd == 0x2:
            symtab_off = off
        elif cmd == 0xb:
            dysymtab_off = off
        elif cmd == 0x19:
            nsects = struct.unpack_from('<I', data, off + 64)[0]
            for i in range(nsects):
                s = off + 72 + i * 80
                reloff, nreloc = struct.unpack_from('<2I', data, s + 56)
                sections.append((reloff, nreloc))
        off += cmdsize
    require(symtab_off is not None, f'{obj_path}: missing LC_SYMTAB')
    symoff, nsyms, stroff, _ = struct.unpack_from('<4I', data, symtab_off + 8)
    entries = []
    target_idx = None
    for i in range(nsyms):
        base = symoff + i * 16
        n_strx, n_type, n_sect, n_desc, n_value = struct.unpack_from('<IBBHQ', data, base)
        end = data.index(b'\x00', stroff + n_strx)
        name = data[stroff + n_strx:end].decode('utf-8', errors='replace')
        entries.append([n_strx, n_type, n_sect, n_desc, n_value])
        if name == sym_name or name == '_' + sym_name:
            target_idx = i
    require(target_idx is not None, f'{obj_path}: symbol {sym_name} not found')
    if entries[target_idx][1] & 0x01:
        return
    entries[target_idx][1] |= 0x01
    if dysymtab_off is not None:
        ilocalsym, nlocalsym, iextdefsym, nextdefsym, iundefsym, nundefsym = struct.unpack_from(
            '<6I', data, dysymtab_off + 8
        )
        if ilocalsym <= target_idx < ilocalsym + nlocalsym:
            new_idx = ilocalsym + nlocalsym - 1
            perm = list(range(nsyms))
            item = entries.pop(target_idx)
            entries.insert(new_idx, item)
            p = perm.pop(target_idx)
            perm.insert(new_idx, p)
            old_to_new = {old: new for new, old in enumerate(perm)}
            for i, ent in enumerate(entries):
                struct.pack_into('<IBBHQ', data, symoff + i * 16, *ent)
            struct.pack_into(
                '<6I', data, dysymtab_off + 8,
                ilocalsym, nlocalsym - 1, new_idx, nextdefsym + 1, iundefsym, nundefsym
            )
            for reloff, nreloc in sections:
                for r in range(nreloc):
                    rbase = reloff + r * 8
                    r_addr, r_val = struct.unpack_from('<2I', data, rbase)
                    if (r_val >> 27) & 1:
                        old_sym = r_val & 0xffffff
                        if old_sym in old_to_new:
                            r_val = (r_val & ~0xffffff) | old_to_new[old_sym]
                            struct.pack_into('<2I', data, rbase, r_addr, r_val)
            indirectsymoff, nindirectsyms = struct.unpack_from('<2I', data, dysymtab_off + 56)
            for k in range(nindirectsyms):
                ioff = indirectsymoff + k * 4
                idx = struct.unpack_from('<I', data, ioff)[0]
                if idx < nsyms and idx in old_to_new:
                    struct.pack_into('<I', data, ioff, old_to_new[idx])
            obj_path.write_bytes(data)
            return
    struct.pack_into('<IBBHQ', data, symoff + target_idx * 16, *entries[target_idx])
    obj_path.write_bytes(data)


def strip_mod_init(objcopy: Path, src_obj: Path, dst_obj: Path, stem_file: str) -> None:
    sym = f'__GLOBAL__sub_I_{stem_file}'
    res = subprocess.run(
        [str(objcopy), '--remove-section=__DATA,__mod_init_func', f'--globalize-symbol={sym}', str(src_obj), str(dst_obj)],
        capture_output=True, text=True,
    )
    if res.returncode == 0:
        return
    run([objcopy, '--remove-section=__DATA,__mod_init_func', src_obj, dst_obj])
    _globalize_macho64_symbol(dst_obj, sym)


def find_objcopy() -> Path:
    for name in ('llvm-objcopy', 'llvm-objcopy-18', 'llvm-objcopy-20'):
        found = shutil.which(name)
        if found:
            return Path(found)
    if os.environ.get('CROSS_CLANG'):
        cand = Path(os.environ['CROSS_CLANG']).parent / 'llvm-objcopy'
        if cand.is_file():
            return cand
    return Path(run(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin/llvm-objcopy'


def compile_from_record(rec, src, dst, extra=(), is_cpp=True):
    cmd, args, i = [], rec['arguments'], 0
    while i < len(args):
        value = args[i]
        if value == rec['file']:
            cmd.append(str(src))
        elif value == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif value in ('-MF', '-MT', '-MJ'):
            i += 1
        elif value == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W'):
            cmd.append(value)
        i += 1
    cmd += ['-Oz', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-mgeneral-regs-only',
            '-Wno-missing-designated-field-initializers']
    if is_cpp:
        cmd += ['-Wno-c99-designator', '-Wno-reorder-init-list',
                '-Wno-deprecated-enum-enum-conversion', '-Wno-unnecessary-virtual-specifier']
    cmd += ['-I', str(ROOT / '.cache/xnu-work/osfmk'), *[str(x) for x in extra]]
    run(cmd, cwd=rec['directory'])


def emit_display_archive(cxx_rec, ios_sdk: Path, objcopy: Path) -> None:
    slots = [(int(t, 16), int(d, 16)) for t, d in LD_ABI['slots']]
    D, R = LD_ABI['display'], LD_ABI['request']
    PROTOTYPES = {
        'isMainDisplay': 'bool isMainDisplay()',
        'getDotPitch': 'IOReturn getDotPitch(uint32_t *)',
        'supportedFrameInfo': 'IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0',
        'getDisplayDimensions': 'void getDisplayDimensions(uint32_t *,uint32_t *)',
        'startHardware': 'bool startHardware()',
        'kickSwapQueue': 'void kickSwapQueue()',
        'completeCurrentSwap': 'void completeCurrentSwap()',
        'validateSwap': 'bool validateSwap(const OriginalLegacySwapRequest *)',
        'getRefreshAttributes': 'bool getRefreshAttributes(uint64_t *,bool)',
        'collectCompletionReports': 'IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0',
        'applyStateRequest': 'int applyStateRequest(OriginalLegacyStateRequest *,bool)',
        'cancelSwapsAfterTimeout': 'bool cancelSwapsAfterTimeout()',
        'create_default_fb_surface': 'void create_default_fb_surface()',
        'protectionBits': 'uint64_t protectionBits()',
    }
    by_slot = {slot: name for name, slot in LD_ABI['methods'].items()}
    pure = {i for i, (t, _) in enumerate(slots) if t == PURE_TARGET}
    renames = []
    for base, (name, suffix) in LD_ABI['names'].items():
        mangled = f'_ZN25IOMobileFramebufferLegacy{len(name)}{name}{suffix}'
        slot = LD_ABI['methods'].get(base) or int(base[len('opaque'):])
        require(discriminator(mangled) == slots[slot][1], f'Reviewed name {name} matches diversity of slot {slot}')
        renames.append(f'#define {base} {name}\n')
    leaves = ' '.join(f'LEAF({i})' for i in LD_ABI['leaves'])
    prot_def = '#define NATIVE_LEGACY_PROTECTION_BITS 1\n' if 'protectionBits' in LD_ABI['methods'] else ''

    header = f'''// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
extern "C" OSObject *native_legacy_default_surface_create(OSObject *,uint32_t,uint32_t);
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {{uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];}};
static constexpr unsigned kLegacyVsyncClients={D['vsync_clients']};
static constexpr unsigned kRequestRect0={R['rect0']},kRequestRect1={R['rect1']},kRequestMasks={R['masks']},kRequestOptions={R['options']},kRequestDims={R['dims']},kRequestSurfaces={R['surfaces']},kRequestNext={R['next']};
#define NATIVE_LEGACY_LEAVES(LEAF) {leaves}
#define NATIVE_LEGACY_DEFAULT_SURFACE 1
#define NATIVE_LEGACY_CANCEL_SWAPS 1
{prot_def}static constexpr unsigned kLegacyDefaultSurface={D['default_surface']};
{''.join(renames)}class IOMobileFramebufferLegacy : public IOService {{
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[{LD_ABI['instance_size']}-sizeof(IOService)];
public:
 bool installDefaultSurface(uint32_t width,uint32_t height) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  OSObject *root=nullptr,*surface=nullptr;
  memcpy(&surface,self+kLegacyDefaultSurface,sizeof(surface));
  if(surface)return true;
  memcpy(&root,self+{D['surface_root']},sizeof(root));
  if(!root)return false;
  surface=native_legacy_default_surface_create(root,width,height);
  if(!surface)return false;
  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));
  return true;
 }}
 void installBootDimensions(uint32_t width,uint32_t height) {{
  memcpy(reinterpret_cast<unsigned char *>(this)+{D['width']},&width,4);memcpy(reinterpret_cast<unsigned char *>(this)+{D['height']},&height,4);
 }}
 const OriginalLegacySwapRequest *pendingSwapRequest() const {{
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{D['head']},sizeof(request));return request;
 }}
 const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) const {{
  if(!request)return nullptr;
  const OriginalLegacySwapRequest *next=nullptr;
  memcpy(&next,reinterpret_cast<const unsigned char *>(request)+kRequestNext,sizeof(next));return next;
 }}
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+{D['current']},8);memcpy(&head,self+{D['head']},8);memcpy(&tail,self+{D['tail']},8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+{R['next']},8);memcpy(&previous,bytes+{R['prev']},8);
  if(previous!=self+{D['head']})return false;
  if(next) {{
   const void *link=self+{D['head']};
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+{R['prev']},&link,8);
  }} else if(tail!=bytes+{R['next']})return false;
  memcpy(self+{D['current']},&request,8);
  if(next) {{memcpy(self+{D['head']},&next,8);}}
  else {{const void *empty=nullptr,*emptyTail=self+{D['head']};memcpy(self+{D['head']},&empty,8);memcpy(self+{D['tail']},&emptyTail,8);}}
  return true;
 }}
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
'''
    for i in range(BASE, len(slots)):
        if i in by_slot:
            header += f' virtual {PROTOTYPES[by_slot[i]]};\n'
        elif i in pure:
            header += f' virtual __attribute__((noreturn)) void opaque{i}()=0;\n'
        else:
            header += f' virtual __attribute__((deprecated("Unclassified ABI"))) void opaque{i}();\n'
    header += f'}};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)=={LD_ABI["instance_size"]},"Actual original instance extent");\n'
    (OUT_DISP / 'OriginalLegacyFramebufferABI.h').write_text(header)

    obj = OUT_DISP / 'NativeLegacyDisplay.o'
    compile_from_record(cxx_rec, ROOT / 'drivers/GopFramebuffer/NativeLegacyDisplay.cpp', obj, extra=['-I', OUT_DISP])
    raw = obj.read_bytes()
    symbols = object_symbols(raw)
    compiled = object_vtable(raw, symbols, '__ZTV19NativeLegacyDisplay', len(slots) + 1)
    require(all(compiled[:len(slots)]) and not compiled[len(slots)], f'Exact {len(slots)}-entry vtable')
    for i, (name, word) in enumerate(compiled[:len(slots)]):
        require((word >> 63) and ((word >> 48) & 1) and (((word >> 49) & 3) == 0) and (((word >> 32) & 0xffff) == slots[i][1]),
                f'Slot {i} ({name}) diversity mismatch')

    family = range(*(int(x, 16) for x in LD_ABI['family_text']))
    bindings = {name: int(va, 16) + SLIDE for name, va in LD_ABI['bindings'].items()}
    owned, native = [], []
    for i, (name, _) in enumerate(compiled[:len(slots)]):
        if name.startswith(('__ZN19NativeLegacyDisplay', '__ZNK19NativeLegacyDisplay')):
            owned.append(i)
        elif '25IOMobileFramebufferLegacy' in name:
            require(i not in pure, f'Unresolved abstract slot {i}')
            require(bindings.get(name, slots[i][0] + SLIDE) == slots[i][0] + SLIDE, f'Address conflict for {name}')
            bindings[name] = slots[i][0] + SLIDE
        else:
            require(i < BASE and slots[i][0] not in family, f'Unexpected inherited slot {i} ({name})')
            native.append(i)
    require(pure <= set(owned), 'Every abstract slot must be implemented')
    undefined = {n for n, _, k in symbols if k == 1 and 'IOMobileFramebufferLegacy' in n}
    require(undefined <= set(bindings), f'Unbound imports: {sorted(undefined - set(bindings))}')

    DATA = {'__ZN25IOMobileFramebufferLegacy10gMetaClassE', '__ZTV25IOMobileFramebufferLegacy'}
    text, addresses = '.text\n.p2align 2\n', ''
    for name, va in sorted(bindings.items()):
        if name in DATA:
            addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
        else:
            addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
            text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
    (OUT_DISP / 'original-bindings.S').write_text(text)
    (OUT_DISP / 'original-addresses.S').write_text(addresses)
    for stem in ('original-bindings', 'original-addresses'):
        run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', ios_sdk, '-c',
             OUT_DISP / f'{stem}.S', '-o', OUT_DISP / f'{stem}.o'])
    disp_late = OUT_DISP / 'NativeLegacyDisplay.late.o'
    strip_mod_init(objcopy, obj, disp_late, 'NativeLegacyDisplay.cpp')

    pkg = DEVICE / 'package'
    compile_from_record(cxx_rec, pkg / 'LegacyDisplayProbe.cpp', OUT_DISP / 'LegacyDisplayProbe.o', extra=['-I', pkg])
    compile_from_record(cxx_rec, pkg / 'NetworkStackProbe.cpp', OUT_DISP / 'NetworkStackProbe.o', extra=['-I', pkg])
    netstack_late = OUT_DISP / 'NetworkStackProbe.late.o'
    strip_mod_init(objcopy, OUT_DISP / 'NetworkStackProbe.o', netstack_late, 'NetworkStackProbe.cpp')
    compile_from_record(cxx_rec, pkg / 'MeizuBacklight.cpp', OUT_DISP / 'MeizuBacklight.o', extra=['-I', pkg])
    compile_from_record(cxx_rec, pkg / 'KeyStoreProbe.cpp', OUT_DISP / 'KeyStoreProbe.o',
                        extra=['-I', pkg, '-I', ROOT / 'drivers/AppleKeyStoreState'])

    page_align_mask = PAGE_SIZE - 1
    support = OUT_DISP / 'LegacyDisplaySupport27.cpp'
    support.write_text(f'''// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" OSObject *native_legacy_surface_create(OSObject *,void *,OSDictionary *);
extern "C" IOReturn native_legacy_surface_allocate(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" void meizu_backlight_display_power(bool on);
extern "C" IOReturn sheng_backlight_set_level(int32_t level_q16);
extern "C" OSObject *native_legacy_surface_copy_value(OSObject *, const char *, uint32_t *) {{return nullptr;}}
extern "C" OSObject *native_legacy_default_surface_create(OSObject *root,uint32_t width,uint32_t height) {{
    if(!root || !width || !height || width>16384 || height>16384)return nullptr;
    const uint64_t stride=(uint64_t(width)*4+127)&~uint64_t(127);
    const uint64_t bytes=(stride*height+{page_align_mask}ULL)&~uint64_t({page_align_mask}ULL);
    OSDictionary *properties=OSDictionary::withCapacity(6);
    if(!properties)return nullptr;
    const char *keys[]={{"IOSurfaceWidth","IOSurfaceHeight","IOSurfaceBytesPerRow",
                        "IOSurfaceBytesPerElement","IOSurfacePixelFormat","IOSurfaceAllocSize"}};
    const uint64_t values[]={{width,height,stride,4,0x42475241,bytes}};
    bool valid=true;
    for(unsigned i=0;i<6 && valid;++i) {{
        OSNumber *number=OSNumber::withNumber(values[i],64);
        valid=number && properties->setObject(keys[i],number);
        if(number)number->release();
    }}
    OSObject *surface=valid?native_legacy_surface_create(root,nullptr,properties):nullptr;
    properties->release();
    if(!surface)return nullptr;
    IOReturn status=native_legacy_surface_allocate(surface);
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
    valid=status==kIOReturnSuccess && memory && memory->getLength()>=bytes &&
          native_legacy_surface_width(surface)==width && native_legacy_surface_height(surface)==height &&
          native_legacy_surface_stride(surface)==stride && native_legacy_surface_format(surface)==0x42475241 &&
          native_legacy_surface_planes(surface)==0;
    if(!valid){{surface->release();return nullptr;}}
    return surface;
}}
extern "C" uint64_t native_legacy_surface_allocation(OSObject *surface) {{
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);return memory?memory->getLength():0;
}}
extern "C" const unsigned native_legacy_request_layout[6]={{{R['rect0']},{R['rect1']},{R['masks']},{R['options']},{R['dims']},{R['surfaces']}}};
extern "C" {{
char boot_progress_ext[8][48];
char boot_progress_ext_wide[2][112];
volatile int32_t native_keyboard_hid_stats[6];
void sheng_display_standby_notify(bool off) {{ meizu_backlight_display_power(!off); }}
bool sheng_display_standby_mmio_ready(void) {{ return true; }}
bool sheng_display_standby_wait_awake(void) {{ return true; }}
int boot_progress_prepare_scanout(void) {{ return 1; }}
void boot_progress_cancel_scanout(void) {{}}
void boot_progress_stage(const char *) {{}}
int boot_progress_pulse_anchor(uintptr_t,uint64_t,unsigned,unsigned,unsigned) {{ return 0; }}
int boot_log_export_put(uint32_t,uint32_t,uint32_t,const void *,uint32_t) {{ return -1; }}
kern_return_t iokit_physical_descriptor_close_notify(IOMemoryDescriptor *,void (*)(void *),void *) {{ return KERN_NOT_SUPPORTED; }}
// Strong stubs for optional DPU/display-wait/sched weak imports (Adreno740 provides native_adreno_* and native_gpu_trace_*).
void sheng_gpu_note_display_wait(void) {{}}
void sheng_sched_note_gpu_client_thread(void) {{}}
bool native_dpu_ubwc_ready(void) {{ return false; }}
void native_dpu_set_scanout_slot(unsigned,uint64_t) {{}}
bool native_dpu_retain_ubwc_companion(uint64_t,IOMemoryDescriptor **,uint32_t *,uint32_t *,uint32_t *,uint32_t *) {{ return false; }}
bool native_dpu_query_ubwc_surface(uint64_t,uint32_t *,uint32_t *,uint32_t *,uint32_t *) {{ return false; }}
bool native_dpu_ubwc_companion_matches(uint64_t,const IOMemoryDescriptor *,bool) {{ return false; }}
IOReturn qcom_dsi_backlight_set_level(int32_t level_q16) {{ return sheng_backlight_set_level(level_q16); }}
IOReturn qcom_dsi_backlight_set_nits(int32_t) {{ return kIOReturnUnsupported; }}
int sheng_dpu_vblank_register(void (*)(void *),void *) {{ return -1; }}
void sheng_dpu_vblank_arm(bool) {{}}
uint64_t sheng_dpu_vblank_last_abs(void) {{ return 0; }}
}}
''')
    compile_from_record(cxx_rec, support, OUT_DISP / 'LegacyDisplaySupport27.o')

    keyevents = ROOT / 'build/apple-key-store-state'
    keyevents.mkdir(parents=True, exist_ok=True)
    compile_from_record(cxx_rec, ROOT / 'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp',
                        keyevents / 'NativeKeyStoreEvents.o')
    keyevents_late = keyevents / 'NativeKeyStoreEvents.late.o'
    strip_mod_init(objcopy, keyevents / 'NativeKeyStoreEvents.o', keyevents_late, 'NativeKeyStoreEvents.cpp')

    gop = ROOT / 'build/native-gop-presenter'
    gop.mkdir(parents=True, exist_ok=True)
    compile_from_record(cxx_rec, ROOT / 'drivers/GopFramebuffer/NativeGOPPresenter.cpp',
                        gop / 'NativeGOPPresenter.o')
    gop_late = gop / 'NativeGOPPresenter.late.o'
    strip_mod_init(objcopy, gop / 'NativeGOPPresenter.o', gop_late, 'NativeGOPPresenter.cpp')

    # SoftwareAES (IOAESAccelerator) for V57AP 24A446
    aes_out = OUT_DISP / 'software-aes'
    aes_out.mkdir(parents=True, exist_ok=True)
    require(AES_ABI['kernelcache_sha256'] == LD_ABI['kernelcache_sha256'], 'AES fixture mismatch')
    compile_from_record(cxx_rec, ROOT / 'drivers/SoftwareAES/NativeAES.cpp', aes_out / 'NativeAES.o',
                        extra=['-DNATIVE_AES_DARWIN26=1'])
    aes_raw = (aes_out / 'NativeAES.o').read_bytes()
    aes_found = object_symbols(aes_raw)
    aes_slots = [(int(t, 16), int(d, 16)) for t, d in AES_ABI['slots']]
    aes_pure = int(AES_ABI['pure_target'], 16)
    aes_bindings = {n: int(v, 16) + SLIDE for n, v in AES_ABI['bindings'].items()}
    aes_entries = object_vtable(aes_raw, aes_found, '__ZTV9NativeAES', len(aes_slots) + 1)
    require(all(aes_entries[:len(aes_slots)]) and not aes_entries[len(aes_slots)], 'NativeAES vtable count mismatch')
    aes_family = ('19IOCryptoAccelerator', '16IOAESAccelerator')
    for i, (name, word) in enumerate(aes_entries[:len(aes_slots)]):
        require((word >> 63) and ((word >> 48) & 1) and (((word >> 49) & 3) == 0) and (((word >> 32) & 0xffff) == aes_slots[i][1]),
                f'NativeAES slot {i} diversity mismatch')
        if name.startswith(('__ZN9NativeAES', '__ZNK9NativeAES')):
            continue
        if any(c in name for c in aes_family):
            require(aes_slots[i][0] != aes_pure, f'NativeAES abstract slot {i}')
            require(aes_bindings.setdefault(name, aes_slots[i][0] + SLIDE) == aes_slots[i][0] + SLIDE, f'AES bind conflict {name}')
    aes_used = {n for n, _, k in aes_found if k == 1 and any(c in n for c in aes_family)}
    aes_used |= {e[0] for e in aes_entries[:len(aes_slots)] if not e[0].startswith(('__ZN9NativeAES', '__ZNK9NativeAES')) and any(c in e[0] for c in aes_family)}
    require(aes_used <= set(aes_bindings), f'Unbound AES imports: {sorted(aes_used - set(aes_bindings))}')
    aes_text, aes_addr = '.text\n.p2align 2\n', ''
    for name in sorted(aes_used):
        va = aes_bindings[name]
        if name.endswith('10gMetaClassE') or name.startswith('__ZTV'):
            aes_addr += f'.globl {name}\n.set {name}, {va:#x}\n'
        else:
            aes_addr += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
            aes_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
    (aes_out / 'aes-bindings.S').write_text(aes_text)
    (aes_out / 'aes-addresses.S').write_text(aes_addr)
    for stem in ('aes-bindings', 'aes-addresses'):
        run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', ios_sdk, '-c',
             aes_out / f'{stem}.S', '-o', aes_out / f'{stem}.o'])
    aes_late = aes_out / 'NativeAES.late.o'
    strip_mod_init(objcopy, aes_out / 'NativeAES.o', aes_late, 'NativeAES.cpp')
    compile_from_record(cxx_rec, pkg / 'SoftwareAesProbe.cpp', aes_out / 'SoftwareAesProbe.o')

    archive = OUT_DISP / 'libNativeLegacyDisplay.late.a'
    archive.unlink(missing_ok=True)
    run(['xcrun', 'ar', 'rcs', archive,
         disp_late, OUT_DISP / 'original-bindings.o', OUT_DISP / 'original-addresses.o',
         OUT_DISP / 'LegacyDisplayProbe.o', netstack_late, OUT_DISP / 'LegacyDisplaySupport27.o',
         OUT_DISP / 'MeizuBacklight.o', gop_late,
         OUT_DISP / 'KeyStoreProbe.o', keyevents_late,
         aes_late, aes_out / 'aes-bindings.o', aes_out / 'aes-addresses.o', aes_out / 'SoftwareAesProbe.o'])
    disp_sources = [
        ROOT / 'drivers/GopFramebuffer/NativeLegacyDisplay.cpp',
        ROOT / 'drivers/GopFramebuffer/NativeGOPPresenter.cpp',
        ROOT / 'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp',
        ROOT / 'drivers/SoftwareAES/NativeAES.cpp',
        pkg / 'LegacyDisplayProbe.cpp',
        pkg / 'MeizuBacklight.cpp',
        pkg / 'MeizuBacklightProtocol.h',
        pkg / 'KeyStoreProbe.cpp',
        pkg / 'AksDiagExport.h',
        pkg / 'SoftwareAesProbe.cpp',
        ABI_DIR / 'legacy-display-24A446-v57ap.json',
        ABI_DIR / 'software-aes-24A446-v57ap.json',
        Path(__file__).resolve(),
    ]
    def _rel(p: Path) -> str:
        try:
            return str(p.relative_to(ROOT))
        except ValueError:
            return str(p)
    (OUT_DISP / 'build-report.json').write_text(json.dumps({
        'page_size': PAGE_SIZE,
        'archive_sha256': sha(archive),
        'compiled_object_sha256': sha(obj),
        'kernelcache_sha256': LD_ABI['kernelcache_sha256'],
        'source_sha256': {_rel(p): sha(p) for p in disp_sources if p.is_file()},
    }, indent=2) + '\n')
    print(f'Built {archive} ({len(owned)} owned display slots, {len(aes_used)} AES bindings)')


def bind_hid_abi(obj_vtable_pairs, abi, base_token, data_syms, stem_prefix, ios_sdk: Path, skip_syms=()):
    slide = int(abi['collection_slide'], 16)
    slots = [(int(t, 16), int(d, 16)) for t, d in abi['slots']]
    pure = {i for i, (t, _) in enumerate(slots) if t == PURE_TARGET}
    bindings = {n: int(v, 16) + slide for n, v in abi['bindings'].items()}
    by_div = {}
    for i, (_, d) in enumerate(slots):
        by_div.setdefault(d, []).append(i)
    slot_of, parsed = {}, []
    for obj_path, expected_vt in obj_vtable_pairs:
        raw = obj_path.read_bytes()
        found = object_symbols(raw)
        for i, entry in enumerate(object_vtable(raw, found, expected_vt, len(slots))):
            if entry and base_token in entry[0]:
                require(slot_of.setdefault(entry[0], i) == i, f'{entry[0]}: slot mismatch')
        parsed.append((obj_path, expected_vt, raw, found))
    for _, _, _, found in parsed:
        for name in sorted({n for n, _, k in found if k == 1 and base_token in n} - set(bindings)):
            if name in slot_of:
                slot = slot_of[name]
            else:
                matches = by_div.get(discriminator(name[1:]), [])
                require(len(matches) == 1, f'{name}: expected unique {base_token} slot')
                slot = matches[0]
            require(slot not in pure, f'{name}: abstract slot')
            bindings[name] = slots[slot][0] + slide
    for _, expected_vt, raw, found in parsed:
        entries = object_vtable(raw, found, expected_vt, len(slots))
        require(all(entries), f'{expected_vt}: incomplete vtable')
        for i, (name, word) in enumerate(entries):
            require((word >> 63) and ((word >> 48) & 1) and (((word >> 49) & 3) == 0) and (((word >> 32) & 0xffff) == slots[i][1]),
                    f'{expected_vt} slot {i} ({name}) diversity mismatch')
            if base_token in name:
                require(bindings.get(name) == slots[i][0] + slide, f'{expected_vt} slot {i} address mismatch')
    asm_text, asm_addr = '.text\n.p2align 2\n', ''
    for name, va in sorted(bindings.items()):
        if name in skip_syms:
            continue
        if name in data_syms:
            asm_addr += f'.globl {name}\n.set {name}, {va:#x}\n'
        else:
            asm_addr += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
            asm_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
    (OUT_HID / f'{stem_prefix}-bindings.S').write_text(asm_text)
    (OUT_HID / f'{stem_prefix}-addresses.S').write_text(asm_addr)
    objs = []
    for suffix in ('bindings', 'addresses'):
        stem = f'{stem_prefix}-{suffix}'
        run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', ios_sdk, '-c',
             OUT_HID / f'{stem}.S', '-o', OUT_HID / f'{stem}.o'])
        objs.append(OUT_HID / f'{stem}.o')
    return bindings, objs


def emit_hid_archive(cxx_rec, macos_sdk: Path, ios_sdk: Path, objcopy: Path) -> None:
    pkg = DEVICE / 'package'
    hid_refer = (ROOT / 'refer/IOHIDFamily').resolve()
    sheng_hid_dir = (ROOT / 'drivers/ShengHidInput').resolve()
    require((hid_refer / 'IOHIDFamily/IOHIDDevice.h').is_file(), f'missing {hid_refer}')
    require((sheng_hid_dir / 'NativeHidInput.cpp').is_file(), f'missing {sheng_hid_dir}')

    include = OUT_HID / 'headers/include'
    if include.exists():
        shutil.rmtree(include)
    for src_dir, rel in ((hid_refer / 'IOHIDFamily', 'IOKit/hid'),
                         (hid_refer / 'IOHIDSystem/IOKit/hidsystem', 'IOKit/hidsystem')):
        dst = include / rel
        dst.mkdir(parents=True, exist_ok=True)
        for h in sorted(src_dir.glob('*.h')):
            shutil.copyfile(h, dst / h.name)
    for tc in (macos_sdk / 'usr/include/TargetConditionals.h', ROOT / '.cache/fakeroot/usr/include/TargetConditionals.h'):
        if tc.is_file():
            shutil.copyfile(tc, include / 'TargetConditionals.h')
            break
    (include / 'IOKit/hid/IOHIDEventTypes.h').write_text(
        '#ifndef _IOKIT_HID_IOHIDEVENTTYPES_H\n'
        '#define _IOKIT_HID_IOHIDEVENTTYPES_H\n'
        '#include <stdint.h>\n'
        'typedef uint32_t IOHIDEventType;\n'
        'typedef uint32_t IOHIDEventField;\n'
        'typedef uint32_t IOHIDEventOptionBits;\n'
        'typedef uint8_t IOHIDEventPhaseBits;\n'
        'typedef uint32_t IOHIDEventTimestampType;\n'
        'typedef uint32_t IOHIDBiometricEventType;\n'
        'typedef uint32_t IOHIDDigitizerTransducerType;\n'
        'typedef uint32_t IOHIDUnicodeEncodingType;\n'
        'typedef uint32_t IOHIDGenericGestureType;\n'
        'typedef uint32_t IOHIDMotionType;\n'
        'typedef uint32_t IOHIDMotionPath;\n'
        'typedef uint32_t IOHIDPowerType;\n'
        'typedef uint32_t IOHIDPowerSubType;\n'
        'typedef uint32_t IOHIDProximityDetectionMask;\n'
        'typedef double IOHIDDouble;\n'
        'typedef double IOHIDFloat;\n'
        'enum {\n'
        '    kIOHIDEventTypeNULL = 0,\n'
        '    kIOHIDEventTypeAmbientLightSensor = 12,\n'
        '    kIOHIDEventTypeTemperature = 15,\n'
        '};\n'
        'enum {\n'
        '    kIOHIDEventOptionNone = 0,\n'
        '    kIOHIDEventOptionContinuousTime = (1u << 23),\n'
        '};\n'
        '#endif\n'
    )
    sdk_kernel = macos_sdk / 'System/Library/Frameworks/Kernel.framework/Versions/A/Headers'
    gfx_hdr = include / 'IOKit/graphics/IOGraphicsTypes.h'
    if not (sdk_kernel / 'IOKit/graphics/IOGraphicsTypes.h').is_file() and not gfx_hdr.is_file():
        gfx_hdr.parent.mkdir(parents=True, exist_ok=True)
        gfx_hdr.write_text('#pragma once\n#include <stdint.h>\ntypedef int32_t IOFixed;\ntypedef struct IOGPoint { int16_t x; int16_t y; } IOGPoint;\ntypedef struct IOGBounds { int16_t minx; int16_t maxx; int16_t miny; int16_t maxy; } IOGBounds;\ntypedef struct IOGSize { int16_t width; int16_t height; } IOGSize;\n')

    # Tune edge gesture threshold to Meizu 21 1080x2340 portrait geometry (~48px X, ~72px Y).
    nhi_text = (sheng_hid_dir / 'NativeHidInput.cpp').read_text()
    old_edge = 'static const int32_t kEdgeX=48*65536/3048,kEdgeY=48*65536/2032;'
    new_edge = 'static const int32_t kEdgeX=48*65536/1080,kEdgeY=72*65536/2340;'
    require(old_edge in nhi_text, 'NativeHidInput.cpp missing expected edge threshold line')
    staged_nhi = OUT_HID / 'NativeHidInput.cpp'
    staged_nhi.write_text(nhi_text.replace(old_edge, new_edge, 1))

    qsh_dir = None
    for cand in (DEVICE / 'drivers/QcomQshSensors', ROOT / 'drivers/QcomQshSensors', ROOT / 'refer/QcomQshSensors'):
        if (cand / 'QcomQshHidService.cpp').is_file():
            qsh_dir = cand.resolve()
            break
    if qsh_dir is None and (ROOT / 'out/feeds').is_dir():
        hits = sorted((ROOT / 'out/feeds').glob('QcomQshSensors-*'))
        if hits and (hits[0] / 'QcomQshHidService.cpp').is_file():
            qsh_dir = hits[0].resolve()
    require(qsh_dir is not None, 'missing drivers/QcomQshSensors checkout')

    hid_inc = ['-DNATIVE_HID_SOURCE_API=1', '-Wno-deprecated-declarations', '-I', include, '-idirafter', sdk_kernel]
    nhi_obj = OUT_HID / 'NativeHidInput.o'
    btn_obj = OUT_HID / 'FuxiHidButtons.o'
    qsh_hid_obj = OUT_HID / 'QcomQshHidService.o'
    spu_obj = OUT_HID / 'FuxiSpuClient.o'
    compile_from_record(cxx_rec, staged_nhi, nhi_obj, extra=hid_inc)
    compile_from_record(cxx_rec, pkg / 'FuxiHidButtons.cpp', btn_obj, extra=hid_inc)
    compile_from_record(cxx_rec, qsh_dir / 'QcomQshHidService.cpp', qsh_hid_obj,
                        extra=[*hid_inc, '-I', qsh_dir, '-I', pkg])
    compile_from_record(cxx_rec, qsh_dir / 'FuxiSpuClient.cpp', spu_obj,
                        extra=['-I', qsh_dir, '-I', pkg, '-Wno-error', '-w'])

    hid_bindings, hid_bind_objs = bind_hid_abi(
        [(nhi_obj, '__ZTV14NativeHidInput'), (qsh_hid_obj, '__ZTV19QcomQshSensorDevice')],
        HID_ABI, '11IOHIDDevice',
        {'__ZN11IOHIDDevice10gMetaClassE', '__ZTV11IOHIDDevice'},
        'hid', ios_sdk,
    )
    evt_bindings, evt_bind_objs = bind_hid_abi(
        [(btn_obj, '__ZTV14FuxiHidButtons'), (qsh_hid_obj, '__ZTV20QcomQshAlsHidService')],
        HID_EVT_ABI, '17IOHIDEventService',
        {'__ZN17IOHIDEventService10gMetaClassE', '__ZTV17IOHIDEventService'},
        'hid-event', ios_sdk,
        skip_syms=set(hid_bindings),
    )

    nhi_late = OUT_HID / 'NativeHidInput.late.o'
    btn_late = OUT_HID / 'FuxiHidButtons.late.o'
    qsh_hid_late = OUT_HID / 'QcomQshHidService.late.o'
    spu_late = OUT_HID / 'FuxiSpuClient.late.o'
    strip_mod_init(objcopy, nhi_obj, nhi_late, 'NativeHidInput.cpp')
    strip_mod_init(objcopy, btn_obj, btn_late, 'FuxiHidButtons.cpp')
    strip_mod_init(objcopy, qsh_hid_obj, qsh_hid_late, 'QcomQshHidService.cpp')
    strip_mod_init(objcopy, spu_obj, spu_late, 'FuxiSpuClient.cpp')

    compile_from_record(cxx_rec, pkg / 'HidInputProbe.cpp', OUT_HID / 'HidInputProbe.o', extra=['-I', pkg])
    compile_from_record(cxx_rec, pkg / 'MeizuGoodixTouch.cpp', OUT_HID / 'MeizuGoodixTouch.o', extra=['-I', pkg])
    compile_from_record(cxx_rec, pkg / 'MeizuButtonProbe.cpp', OUT_HID / 'MeizuButtonProbe.o', extra=['-I', pkg])

    archive = OUT_HID / 'libMeizu21Hid.a'
    archive.unlink(missing_ok=True)
    run(['xcrun', 'ar', 'rcs', archive,
         nhi_late, *hid_bind_objs, btn_late, qsh_hid_late, spu_late, *evt_bind_objs,
         OUT_HID / 'HidInputProbe.o', OUT_HID / 'MeizuGoodixTouch.o', OUT_HID / 'MeizuButtonProbe.o'])
    print(f'Built {archive} ({len(hid_bindings)} IOHIDDevice + {len(evt_bindings)} IOHIDEventService bindings)')


def main():
    cxx_rec = json.loads((OBJ / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
    ios_sdk = Path(run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip())
    macos_sdk = Path(run(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip())
    objcopy = find_objcopy()
    emit_display_archive(cxx_rec, ios_sdk, objcopy)
    emit_hid_archive(cxx_rec, macos_sdk, ios_sdk, objcopy)


if __name__ == '__main__':
    main()
