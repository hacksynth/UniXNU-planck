#!/usr/bin/env python3
"""Build GopFramebuffer (NativeLegacyDisplay + NativeGOPPresenter) and AppleKeyStoreState for planck (21H461)."""
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/native-legacy-display'
OUT.mkdir(parents=True, exist_ok=True)
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))
sys.path.insert(0, str(Path(__file__).resolve().parent))
from native_prelink import macho, backed_offset, exports
from kernel_target import ARCH, IOS_VERSION, TRIPLE

if ARCH != 'arm64' or IOS_VERSION.split('.')[0] != '17':
    raise SystemExit('planck legacy display builder targets arm64 iPadOS 17 (21H461)')


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=120, **kw)


def require(v, why):
    if not v:
        raise SystemExit(why)


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def find_llvm_objcopy():
    for cand in (
        '/opt/unixnu-linux/llvm/bin/llvm-objcopy',
        '/opt/homebrew/opt/llvm/bin/llvm-objcopy',
        '/usr/local/opt/llvm/bin/llvm-objcopy',
        shutil.which('llvm-objcopy'),
    ):
        if cand and Path(cand).is_file():
            return str(cand)
    raise SystemExit('llvm-objcopy not found')


# Locate a 21H461 kernel image to verify all IOMobileGraphicsFamily & IOSurface
# addresses. Prefer the prelinked output of a previous build; in a clean tree
# (CI) it does not exist yet when archives run, so fall back to the decompressed
# original kernelcache fetched from the IPSW (out/ipsw/<build>/), which carries
# the same kext symbols at the same addresses.
_candidates = [Path(os.environ['UNIXNU_KERNELCACHE'])] if os.environ.get('UNIXNU_KERNELCACHE') else []
_candidates.append(ROOT.parent / 'kernel/kernel.macho')
_candidates += sorted(ROOT.parents[1].glob('ipsw/*/kernelcache.decompressed'))
candidate = next((p for p in _candidates if p.is_file()), None)
require(candidate is not None,
        'Expected prelinked 21H461 kernel or fetched kernelcache; tried: '
        + ', '.join(str(p) for p in _candidates))
old = candidate.read_bytes()
old_image = macho(old)


def _try_read(va, n):
    try:
        at = backed_offset(old_image['segments'], va, n, len(old))
        return old[at:at + n]
    except Exception:
        return None


# Prelinked kernel.macho uses --slide=-0x1000000; raw IPSW kernelcache.decompressed is unslid (+0x1000000).
va_bias = 0
for _cand_bias in (0, 0x1000000):
    _raw = _try_read(0xfffffff00577b324 + _cand_bias, 12)
    if _raw and len(_raw) == 12:
        _a, _b, _c = struct.unpack('<3I', _raw)
        if _a & 0x9f00001f == 0x90000008 and _b & 0xffc003ff == 0x91000108 and _c == 0x91004108:
            va_bias = _cand_bias
            break
names = {n: v - va_bias for v, group in exports(old, old_image).items() for n in group}


def read(va, n):
    at = backed_offset(old_image['segments'], va + va_bias, n, len(old))
    return old[at:at + n]


def read_ptrs(va, count):
    return tuple((v - va_bias if v else 0) for v in struct.unpack(f'<{count}Q', read(va, count * 8)))


def vptr(pc):
    a, b, c = struct.unpack('<3I', read(pc, 12))
    require(a & 0x9f00001f == 0x90000008 and b & 0xffc003ff == 0x91000108 and c == 0x91004108,
            f'Unexpected constructor ADRP/ADD/vptr header at {pc:#x}')
    imm = ((a >> 5) & 0x7ffff) * 4 + ((a >> 29) & 3)
    if imm & (1 << 20):
        imm -= 1 << 21
    return (pc & ~4095) + (imm << 12) + ((b >> 10) & 4095) + 16


def branch(pc):
    w = struct.unpack('<I', read(pc, 4))[0]
    require(w & 0xfc000000 == 0x94000000, f'Expected BL at {pc:#x}')
    val = w & 0x3ffffff
    return pc + 4 * (val - (1 << 26) if val & (1 << 25) else val)


base_vptr = vptr(0xfffffff00577b324)
service_vptr = vptr(0xfffffff00577b51c)
legacy_vptr = vptr(0xfffffff0057865d8)
require(branch(0xfffffff0057865fc) == 0xfffffff00577b510 and
        branch(0xfffffff00577b540) == 0xfffffff00577b318 and
        branch(0xfffffff005786630) == 0xfffffff00577b55c,
        'Legacy -> Service -> Framebuffer constructor/destructor chain mismatch')

legacy = read_ptrs(legacy_vptr, 358)
require(all(legacy) and read(legacy_vptr + 358 * 8, 24) == bytes(24),
        'Expected 358-slot IOMobileFramebufferLegacy vtable')
pure = [i for i, va in enumerate(legacy) if va == names['___cxa_pure_virtual']]
require(pure == [211, 213, 245, 246, 306, 307, 337, 338, 345], f'Unexpected abstract slots: {pure}')

# Generate OriginalLegacyFramebufferABI.h
header = '''// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];};
static constexpr unsigned kLegacyVsyncClients=5592;
static constexpr unsigned kRequestRect0=17,kRequestRect1=81,kRequestMasks=792,kRequestOptions=804,kRequestDims=816,kRequestSurfaces=2624;
#define NATIVE_LEGACY_LEAVES(LEAF) LEAF(211) LEAF(245) LEAF(246) LEAF(306) LEAF(307) LEAF(338) LEAF(345)
class IOMobileFramebufferLegacy : public IOService {
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[0x18a0-sizeof(IOService)];
public:
 void installBootDimensions(uint32_t width,uint32_t height) {
  *reinterpret_cast<uint32_t *>(reinterpret_cast<unsigned char *>(this)+5808)=width;
  *reinterpret_cast<uint32_t *>(reinterpret_cast<unsigned char *>(this)+5812)=height;
 }
 const OriginalLegacySwapRequest *pendingSwapRequest() const {
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+5480,sizeof(request));return request;
 }
 const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) const {
  if(!request)return nullptr;
  const OriginalLegacySwapRequest *next=nullptr;
  memcpy(&next,reinterpret_cast<const unsigned char *>(request)+2960,sizeof(next));return next;
 }
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+5472,8);memcpy(&head,self+5480,8);memcpy(&tail,self+5488,8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+2960,8);memcpy(&previous,bytes+2968,8);
  if(previous!=self+5480)return false;
  if(next) {
   const void *link=self+5480;
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+2968,&link,8);
  } else if(tail!=bytes+2960)return false;
  memcpy(self+5472,&request,8);
  if(next) {memcpy(self+5480,&next,8);}
  else {const void *empty=nullptr,*emptyTail=self+5480;memcpy(self+5480,&empty,8);memcpy(self+5488,&emptyTail,8);}
  return true;
 }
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
for i in range(168, 358):
    if i == 184:
        header += ' virtual bool isMainDisplay();\n'
    elif i == 188:
        header += ' virtual IOReturn getDotPitch(uint32_t *);\n'
    elif i == 213:
        header += ' virtual IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0;\n'
    elif i == 249:
        header += ' virtual void getDisplayDimensions(uint32_t *,uint32_t *);\n'
    elif i == 290:
        header += ' virtual void kickSwapQueue();\n'
    elif i == 296:
        header += ' virtual bool validateSwap(const OriginalLegacySwapRequest *);\n'
    elif i == 295:
        header += ' virtual void completeCurrentSwap();\n'
    elif i == 337:
        header += ' virtual IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0;\n'
    elif i == 288:
        header += ' virtual bool startHardware();\n'
    elif i == 354:
        header += ' virtual int applyStateRequest(OriginalLegacyStateRequest *,bool);\n'
    elif i == 301:
        header += ' virtual bool getRefreshAttributes(uint64_t *,bool);\n'
    elif i in pure:
        header += f' virtual __attribute__((noreturn)) void opaque{i}()=0;\n'
    else:
        header += f' virtual __attribute__((deprecated("Unclassified ABI: never call from source"))) void opaque{i}();\n'
header += '};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)==0x18a0,"Actual original instance extent");\n'
(OUT / 'OriginalLegacyFramebufferABI.h').write_text(header)

# Compile NativeLegacyDisplay.o
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeLegacyDisplay'], text=True), end='')
obj = OUT / 'NativeLegacyDisplay.o'
raw = obj.read_bytes()
image = macho(raw)
st = next(p for c, p, _ in image['commands'] if c == 2)
sy, count, strings, _ = struct.unpack_from('<4I', raw, st + 8)
symbols = []
for i in range(count):
    ix, kind, section, _, va = struct.unpack_from('<IBBHQ', raw, sy + i * 16)
    symbols.append((raw[strings + ix:raw.index(b'\0', strings + ix)].decode(), va, kind))
vtable = next(va for name, va, _ in symbols if name == '__ZTV19NativeLegacyDisplay')
relocations = {}
for segment in image['segments']:
    for sec in segment['sections']:
        if sec['va'] <= vtable < sec['va'] + sec['size']:
            ro, rc = struct.unpack_from('<2I', raw, sec['command_offset'] + 56)
            for i in range(rc):
                offset, bits = struct.unpack_from('<2I', raw, ro + i * 8)
                if bits >> 27 & 1 and bits >> 28 == 0 and bits >> 25 & 3 == 3:
                    relocations[sec['va'] + offset] = symbols[bits & 0xffffff][0]
compiled = [relocations.get(vtable + 16 + i * 8) for i in range(358)]
require(all(compiled) and vtable + 16 + 358 * 8 not in relocations, 'Exact 358-entry NativeLegacyDisplay vtable')

bindings = {
    '__ZN25IOMobileFramebufferLegacyC2EPK11OSMetaClass': 0xfffffff0057865cc,
    '__ZN25IOMobileFramebufferLegacyD2Ev': 0xfffffff005786618,
    '__ZN25IOMobileFramebufferLegacy10gMetaClassE': 0xfffffff006b35940,
    '__ZTV25IOMobileFramebufferLegacy': legacy_vptr - 16,
}
owned, native = [], []
for i, name in enumerate(compiled):
    expected = legacy[i]
    if name.startswith(('__ZN19NativeLegacyDisplay', '__ZNK19NativeLegacyDisplay')):
        owned.append(i)
    elif '25IOMobileFramebufferLegacy' in name:
        require(i not in pure, f'Unresolved abstract slot {i}')
        bindings[name] = expected
    else:
        require(i < 168 and names.get(name) == expected, f'Inherited base mismatch at slot {i}: {name}')
        native.append(i)
undefined = {n for n, _, k in symbols if k == 1 and 'IOMobileFramebufferLegacy' in n}
require(undefined == set(bindings), f'Binding mismatch: undef={undefined - set(bindings)} extra={set(bindings) - undefined}')

# IOSurface getters + vsync/refresh symbols (verified byte-for-byte against 21H461)
for name, address, field, wide in [
    ('descriptor', 0xfffffff004b9ead0, 48, True),
    ('width',      0xfffffff004b9ebbc, 88, True),
    ('height',     0xfffffff004b9ebc4, 96, True),
    ('stride',     0xfffffff004b9ebd4, 104, True),
    ('allocation', 0xfffffff004b9ebfc, 144, True),
    ('format',     0xfffffff004b9ebac, 128, False),
    ('planes',     0xfffffff004b9ebf4, 152, False),
]:
    expected = (0xf9400000 if wide else 0xb9400000) | ((field // (8 if wide else 4)) << 10)
    require(read(address, 8) == struct.pack('<2I', expected, 0xd65f03c0), f'IOSurface getter mismatch: {name}')
    bindings['_native_legacy_surface_' + name] = address

require(read(0xfffffff005796720, 16) == bytes.fromhex('ff0302d1fd7b07a9fdc30191a0831ff8'), 'vsync sender mismatch')
bindings['_native_legacy_vsync_notify'] = 0xfffffff005796720
require(read(0xfffffff00579ebb8, 16) == bytes.fromhex('ff0302d1fd7b07a9fdc30191a0031ff8'), 'setDisplayRefreshProperties mismatch')
bindings['_native_legacy_set_refresh_properties'] = 0xfffffff00579ebb8

# Generate OriginalPMGRABI.h, GuardedPMGRSlots.inc, and PlanckPlatformPower.cpp (ApplePMGR + ApplePMGRNub stub for AMFI)
pmgr_hdr = '''// Generated exact ApplePMGR storage/slot ABI for 21H461.
#pragma once
#include <IOKit/IOPMGR.h>
class ApplePMGR : public IOPMGR {
 OSDeclareAbstractStructors(ApplePMGR)
 unsigned char originalPrivate[0x4b8a8-sizeof(IOPMGR)];
public:
'''
pmgr_guards = ''
for i in range(177, 340):
    if i == 320:
        pmgr_hdr += ' virtual uint32_t readAon();\n'
    elif i == 321:
        pmgr_hdr += ' virtual void writeAon(uint64_t);\n'
    else:
        pmgr_hdr += f' virtual void opaque{i}() = 0;\n'
        pmgr_guards += f' void opaque{i}() override {{ planck_pmgr_unavailable({i}); }}\n'
pmgr_hdr += '};\nstatic_assert(sizeof(ApplePMGR)==0x4b8a8,"Original ApplePMGR storage");\n'
(OUT / 'OriginalPMGRABI.h').write_text(pmgr_hdr)
(OUT / 'GuardedPMGRSlots.inc').write_text(pmgr_guards)

pmgr_cpp = OUT / 'PlanckPlatformPower.cpp'
pmgr_cpp.write_text(r'''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Minimal ApplePMGR + ApplePMGRNub publication for 21H461 AMFI (no clocks/sleep/reset).
#include "OriginalPMGRABI.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
kern_return_t OSKextLoadKextWithIdentifier(const char *);
void planck_pmgr_static_init(void) __asm__("__GLOBAL__sub_I_PlanckPlatformPower.cpp");
IOService *planck_original_pmgr_nub_create(IORegistryEntry *, ApplePMGR *);
uint32_t planck_original_pmgr_nub_read(IOService *);
void planck_original_pmgr_nub_write(IOService *, uint64_t);
}

__attribute__((noreturn)) static void planck_pmgr_unavailable(unsigned slot) {
    panic("PlanckPlatformPower: unimplemented ApplePMGR slot %u", slot);
}

class PlanckPlatformPower : public ApplePMGR {
    OSDeclareDefaultStructors(PlanckPlatformPower)
public:
    void enableCPUCore(unsigned, uint64_t) override { planck_pmgr_unavailable(168); }
    void enableCPUCore(unsigned) override { planck_pmgr_unavailable(169); }
    void disableCPUCore(unsigned) override { planck_pmgr_unavailable(170); }
    void enableCPUCluster(unsigned) override { planck_pmgr_unavailable(171); }
    void disableCPUCluster(unsigned) override { planck_pmgr_unavailable(172); }
    void initCPUIdle(ml_processor_info_t *) override { planck_pmgr_unavailable(173); }
    void enterCPUIdle(UInt64 *) override { planck_pmgr_unavailable(174); }
    void exitCPUIdle(UInt64 *) override { planck_pmgr_unavailable(175); }
    void updateCPUIdle(UInt64 *) override { planck_pmgr_unavailable(176); }
#include "GuardedPMGRSlots.inc"
};
OSDefineMetaClassWithInit(PlanckPlatformPower, ApplePMGR, )
OSMetaClassConstructorInit(PlanckPlatformPower, ApplePMGR, )
OSDefineBasicStructors(PlanckPlatformPower, ApplePMGR)
void *PlanckPlatformPower::operator new(size_t size) { return OSObject::operator new(size); }
void PlanckPlatformPower::operator delete(void *memory, size_t size) { OSObject::operator delete(memory, size); }
static_assert(sizeof(PlanckPlatformPower) == 0x4b8a8, "Exact ApplePMGR storage");

static const OSMetaClass *pmgr_lookup(const char *text) {
    const OSSymbol *name = OSSymbol::withCString(text);
    const OSMetaClass *meta = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    return meta;
}

extern "C" void planck_pmgr_probe(void) {
    static bool ran = false;
    if (ran) return;
    ran = true;
    kern_return_t rc = OSKextLoadKextWithIdentifier("com.apple.driver.ApplePMGR");
    if (rc) { printf("PlanckPMGR: load ApplePMGR failed 0x%x\n", (unsigned)rc); return; }
    const OSMetaClass *parent = pmgr_lookup("ApplePMGR");
    const OSMetaClass *nubMeta = pmgr_lookup("ApplePMGRNub");
    if (!parent || parent != &ApplePMGR::gMetaClass || parent->getClassSize() != 0x4b8a8 ||
        !nubMeta || nubMeta->getClassSize() != 0x740) {
        printf("PlanckPMGR: meta mismatch parent=%p nub=%p\n", parent, nubMeta);
        return;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { printf("PlanckPMGR: preModLoad failed\n"); return; }
    planck_pmgr_static_init();
    rc = OSMetaClass::postModLoad(handle);
    if (rc) { printf("PlanckPMGR: postModLoad failed 0x%x\n", (unsigned)rc); return; }
    PlanckPlatformPower *provider = new PlanckPlatformPower;
    IORegistryEntry *desc = new IORegistryEntry;
    IOService *nub = nullptr;
    IOService *platform = IOService::getPlatform();
    if (provider && desc && platform && provider->init() && desc->init()) {
        desc->setName("planck-platform-power");
        nub = planck_original_pmgr_nub_create(desc, provider);
        if (nub && nub->getMetaClass() == nubMeta && provider->metaCast("ApplePMGR")) {
            if (provider->attach(platform) && provider->start(platform)) {
                if (nub->attach(provider) && nub->start(provider)) {
                    provider->registerService(kIOServiceSynchronous);
                    nub->registerService(kIOServiceSynchronous);
                    OSSafeReleaseNULL(desc);
                    printf("PlanckPMGR: ApplePMGR + ApplePMGRNub published!\n");
                    return;
                }
                nub->detach(provider);
                provider->stop(platform);
            }
            provider->detach(platform);
        }
    }
    OSSafeReleaseNULL(nub);
    OSSafeReleaseNULL(desc);
    OSSafeReleaseNULL(provider);
    printf("PlanckPMGR: failed to publish ApplePMGRNub\n");
}
''')

r_pmgr = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
pmgr_cmd, pmgr_args, pi = [], r_pmgr['arguments'], 0
pmgr_obj = OUT / 'PlanckPlatformPower.o'
while pi < len(pmgr_args):
    v = pmgr_args[pi]
    if v == r_pmgr['file']:
        pmgr_cmd.append(str(pmgr_cpp))
    elif v == '-o':
        pmgr_cmd += ['-o', str(pmgr_obj)]
        pi += 1
    elif v == '-Xclang' and pi + 1 < len(pmgr_args) and pmgr_args[pi + 1].startswith('-W'):
        pi += 1
    elif not v.startswith('-W'):
        pmgr_cmd.append(v)
    pi += 1
pmgr_cmd += ['-Wall', '-Wextra', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier',
             '-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
             '-mgeneral-regs-only', '-I', str(OUT), '-I', str(ROOT / '.cache/xnu-work/osfmk')]
run(pmgr_cmd, cwd=r_pmgr['directory'])

pmgr_raw = pmgr_obj.read_bytes()
pmgr_img = macho(pmgr_raw)
pmgr_st = next(p for c, p, _ in pmgr_img['commands'] if c == 2)
psy, pcount, pstrings, _ = struct.unpack_from('<4I', pmgr_raw, pmgr_st + 8)
psymbols = []
for idx in range(pcount):
    ix, kind, section, _, va = struct.unpack_from('<IBBHQ', pmgr_raw, psy + idx * 16)
    psymbols.append((pmgr_raw[pstrings + ix:pmgr_raw.index(b'\0', pstrings + ix)].decode(), va, kind))
pvtable = next(va for name, va, _ in psymbols if name == '__ZTV19PlanckPlatformPower')
prelocs = {}
for seg in pmgr_img['segments']:
    for sec in seg['sections']:
        if sec['va'] <= pvtable < sec['va'] + sec['size']:
            ro, rc_cnt = struct.unpack_from('<2I', pmgr_raw, sec['command_offset'] + 56)
            for idx in range(rc_cnt):
                off, bits = struct.unpack_from('<2I', pmgr_raw, ro + idx * 8)
                if bits >> 27 & 1 and bits >> 28 == 0 and bits >> 25 & 3 == 3:
                    prelocs[sec['va'] + off] = psymbols[bits & 0xffffff][0]
pentries = [prelocs.get(pvtable + 16 + idx * 8) for idx in range(340)]
require(all(pentries) and pvtable + 16 + 340 * 8 not in prelocs, 'Exact 340-entry PlanckPlatformPower vtable')
bindings.update({
    '__ZN9ApplePMGRC2EPK11OSMetaClass': 0xfffffff0049f003c,
    '__ZN9ApplePMGRD2Ev': 0xfffffff0049f019c,
    '__ZN9ApplePMGR10gMetaClassE': 0xfffffff006adf490,
    '_planck_original_pmgr_nub_create': 0xfffffff004a22568,
    '_planck_original_pmgr_nub_read': 0xfffffff004a24adc,
    '_planck_original_pmgr_nub_write': 0xfffffff004a230ec,
})
for slot in (320, 321):
    name = pentries[slot]
    require('9ApplePMGR' in name, f'Expected ApplePMGR AON method at slot {slot}: {name}')
    bindings[name] = read_ptrs(0xfffffff005ce26d8 + slot * 8, 1)[0]

# Generate OriginalHidDeviceABI.h and PlanckHidInput.cpp (virtual IOHIDDevice under IOHIDResource for 21H461)
hid_vptr = 0xfffffff005d045c0
hid_methods = read_ptrs(hid_vptr, 207)
require(hid_methods[181] == 0xfffffff004add0c4 and
        read(0xfffffff004ad94f8, 16) == bytes.fromhex('fd7bbfa9fd0300912bd90094489100f0'),
        'Exact 21H461 IOHIDDevice ABI check')
hid_hdr = '''// Generated exact IOHIDDevice ABI for 21H461.
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
class IOHIDDevice : public IOService {
 OSDeclareAbstractStructors(IOHIDDevice)
 unsigned char originalPrivate[0xd0-sizeof(IOService)];
public:
 using IOService::setProperty;
 IOReturn Dispatch(IORPC) override;
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 bool setProperty(const OSSymbol *,OSObject *) override;
 bool willTerminate(IOService *,IOOptionBits) override;
 IOReturn configureReport(IOReportChannelList *,IOReportConfigureAction,void *,void *) override;
 IOReturn updateReport(IOReportChannelList *,IOReportUpdateAction,void *,void *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 bool handleOpen(IOService *,IOOptionBits,void *) override;
 void handleClose(IOService *,IOOptionBits) override;
 bool handleIsOpen(const IOService *) const override;
 bool matchPropertyTable(OSDictionary *,SInt32 *) override;
 IOReturn message(UInt32,IOService *,void *) override;
 IOReturn newUserClient(task_t,void *,UInt32,OSDictionary *,IOUserClient **) override;
'''
for hi in range(168, 207):
    if hi == 171:
        hid_hdr += ' virtual OSString *newTransportString() const;\n'
    elif hi == 173:
        hid_hdr += ' virtual OSString *newProductString() const;\n'
    elif hi == 180:
        hid_hdr += ' virtual IOReturn newReportDescriptor(IOMemoryDescriptor **) const=0;\n'
    elif hi == 181:
        hid_hdr += ' virtual IOReturn handleReport(IOMemoryDescriptor *,unsigned,IOOptionBits);\n'
    else:
        hid_hdr += f' virtual __attribute__((deprecated("Unqualified HID slot"))) void opaque{hi}();\n'
hid_hdr += '};\nstatic_assert(sizeof(IOHIDDevice)==0xd0,"Original IOHIDDevice size");\n'
(OUT / 'OriginalHidDeviceABI.h').write_text(hid_hdr)

hid_cpp = OUT / 'PlanckHidInput.cpp'
hid_cpp.write_text(r'''// Virtual IOHIDDevice (Keyboard + Consumer Control + 10-finger Touch Screen)
// published under IOHIDResource for backboardd, matching kernel IOHIDEventDriver.
#include "OriginalHidDeviceABI.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <kern/thread.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" {
void planck_hid_static_init(void) __asm__("__GLOBAL__sub_I_PlanckHidInput.cpp");
int printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
uintptr_t ml_io_map(uintptr_t phys_addr, size_t size);
extern volatile uint32_t native_legacy_retirement_calls;
extern volatile uint32_t native_legacy_swap_validation_calls;
}

// Report 1: Boot Keyboard + Report 2: Consumer (Menu/Home, Power, Vol+, Vol-) inside Keyboard collection
// so kernel IOHIDEventDriver matches cleanly with HIDDefaultBehavior=true.
// Report 3: 10-finger Touch Screen Digitizer (0..32767 normalized coordinates).
#define PLANCK_FINGER_DESC \
    0x09,0x22,0xa1,0x02, \
    0x09,0x42,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x01,0x81,0x02, \
    0x09,0x47,0x81,0x02, \
    0x75,0x06,0x95,0x01,0x81,0x03, \
    0x09,0x51,0x75,0x08,0x95,0x01,0x15,0x00,0x26,0xff,0x00,0x81,0x02, \
    0x05,0x01,0x09,0x30,0x15,0x00,0x26,0xff,0x7f,0x75,0x10,0x95,0x01,0x81,0x02, \
    0x09,0x31,0x81,0x02, \
    0x05,0x0d,0xc0,

static const uint8_t kPlanckHidReportDescriptor[] = {
    // Keyboard Application Collection (Usage Page 0x01, Usage 0x06)
    0x05,0x01,0x09,0x06,0xa1,0x01,
      0x85,0x01,
      0x05,0x07,0x19,0xe0,0x29,0xe7,0x15,0x00,0x25,0x01,
      0x75,0x01,0x95,0x08,0x81,0x02,
      0x75,0x08,0x95,0x01,0x81,0x03,
      0x19,0x00,0x29,0x65,0x15,0x00,0x25,0x65,
      0x75,0x08,0x95,0x06,0x81,0x00,
    0xc0,
    // Consumer Control Application Collection (Usage Page 0x0C, Usage 0x01)
    // Report 2: bit0=Menu/Home(0x40), bit1=Power(0x30), bit2=Vol+(0xE9), bit3=Vol-(0xEA)
    0x05,0x0c,0x09,0x01,0xa1,0x01,
      0x85,0x02,0x05,0x0c,0x09,0x40,0x09,0x30,0x09,0xe9,0x09,0xea,
      0x15,0x00,0x25,0x01,
      0x75,0x01,0x95,0x04,0x81,0x02,
      0x75,0x04,0x95,0x01,0x81,0x03,
    0xc0,
    // Touch Screen Digitizer Application Collection (Usage Page 0x0D, Usage 0x04)
    0x05,0x0d,0x09,0x04,0xa1,0x01,
      0x85,0x03,
      PLANCK_FINGER_DESC PLANCK_FINGER_DESC PLANCK_FINGER_DESC PLANCK_FINGER_DESC PLANCK_FINGER_DESC
      PLANCK_FINGER_DESC PLANCK_FINGER_DESC PLANCK_FINGER_DESC PLANCK_FINGER_DESC PLANCK_FINGER_DESC
      0x09,0x54,0x75,0x08,0x95,0x01,0x15,0x00,0x26,0xff,0x00,0x81,0x02,
    0xc0
};
#define PLANCK_TOUCH_FINGERS 10

// Wrap IOHIDEventDriver::dispatchEvent (slot 198 on 21H461 IOHIDFamily-2031.120.4)
// to stamp kIOHIDDigitizerEventFromEdgeTip (0x800) on contacts starting near a screen edge,
// which SpringBoard's SBHomeGesturePanGestureRecognizer requires for bottom-edge swipe-up unlock.
namespace planck_edge {
enum { kSlots = 256, kDispatch = 198, kGetType = 18, kGetInteger = 23, kSetInteger = 24, kGetFixed = 25, kContacts = 256 };
enum : uint32_t {
    kDigitizer = 11,
    kX = 0xB0000, kY = 0xB0001,
    kTransType = 0xB0004, kIndex = 0xB0005, kIdentity = 0xB0006,
    kMask = 0xB0007, kRange = 0xB0008, kTouch = 0xB0009,
    kDispInt = 0xB0015,
    kMaskTouch = 2, kFromEdgeTip = 0x800
};
// 48 panel pixels on planck 2160x1440 in normalized IOFixed (0..65536) coordinates.
static const int32_t kEdgeX = 48 * 65536 / 2160;
static const int32_t kEdgeY = 48 * 65536 / 1440;
static uintptr_t g_vtable_copy[kSlots];
static uintptr_t g_original_dispatch = 0;
static bool g_from_edge[kContacts];
static volatile uint32_t g_installed = 0;
static volatile uint32_t g_contacts_begun = 0;
static volatile uint32_t g_contacts_edge = 0;
static volatile uint32_t g_dispatch_total = 0;
static volatile uint32_t g_trace_real = 0;
static volatile uint32_t g_trace_boot_logs = 0;
static volatile uint32_t g_trace_real_logs = 0;

template <typename R, typename... A>
static R vcall(void *object, unsigned slot, A... args) {
    return reinterpret_cast<R (*)(void *, A...)>((*reinterpret_cast<uintptr_t **>(object))[slot])(object, args...);
}

static bool mark(void *child) {
    if (vcall<uint32_t, IOOptionBits>(child, kGetType, 0) != kDigitizer) return false;
    const uint32_t index = static_cast<uint32_t>(vcall<int32_t, uint32_t, IOOptionBits>(child, kGetInteger, kIndex, 0));
    if (index >= kContacts) return false;
    const uint32_t mask = static_cast<uint32_t>(vcall<int32_t, uint32_t, IOOptionBits>(child, kGetInteger, kMask, 0));
    const bool touch = vcall<int32_t, uint32_t, IOOptionBits>(child, kGetInteger, kTouch, 0) != 0;
    if ((mask & kMaskTouch) && touch) {
        const int32_t x = vcall<int32_t, uint32_t, IOOptionBits>(child, kGetFixed, kX, 0);
        const int32_t y = vcall<int32_t, uint32_t, IOOptionBits>(child, kGetFixed, kY, 0);
        g_from_edge[index] = (x < kEdgeX || x > 65536 - kEdgeX || y < kEdgeY || y > 65536 - kEdgeY);
        g_contacts_begun = g_contacts_begun + 1;
        if (g_from_edge[index]) g_contacts_edge = g_contacts_edge + 1;
    }
    const bool edged = g_from_edge[index];
    if (edged) {
        vcall<void, uint32_t, int32_t, IOOptionBits>(child, kSetInteger, kMask, static_cast<int32_t>(mask | kFromEdgeTip), 0);
    }
    if (!touch && (mask & kMaskTouch)) g_from_edge[index] = false;
    return edged;
}

static void dispatch(IOService *self, OSObject *event, IOOptionBits options) {
    if (event && vcall<uint32_t, IOOptionBits>(event, kGetType, 0) == kDigitizer) {
        g_dispatch_total = g_dispatch_total + 1;
        OSArray *children = *reinterpret_cast<OSArray **>(reinterpret_cast<uint8_t *>(event) + 24);
        unsigned nch = 0;
        if (children && OSDynamicCast(OSArray, children) && children->getCount()) {
            nch = children->getCount();
            bool any = false;
            for (unsigned i = 0; i < nch; ++i) {
                OSObject *child = children->getObject(i);
                if (child && child->metaCast("IOHIDEvent")) any |= mark(child);
            }
            if (any) {
                const uint32_t mask = static_cast<uint32_t>(vcall<int32_t, uint32_t, IOOptionBits>(event, kGetInteger, kMask, 0));
                vcall<void, uint32_t, int32_t, IOOptionBits>(event, kSetInteger, kMask, static_cast<int32_t>(mask | kFromEdgeTip), 0);
            }
        } else if (!children) {
            mark(event);
        }
        bool do_log = false;
        if (g_trace_real) {
            if (g_trace_real_logs < 16u) { g_trace_real_logs = g_trace_real_logs + 1; do_log = true; }
        } else if (g_trace_boot_logs < 4u) {
            g_trace_boot_logs = g_trace_boot_logs + 1;
            do_log = true;
        }
        if (do_log) {
            const uint32_t pm = static_cast<uint32_t>(vcall<int32_t, uint32_t, IOOptionBits>(event, kGetInteger, kMask, 0));
            const int32_t pr = vcall<int32_t, uint32_t, IOOptionBits>(event, kGetInteger, kRange, 0);
            const int32_t pt = vcall<int32_t, uint32_t, IOOptionBits>(event, kGetInteger, kTouch, 0);
            const int32_t ptt = vcall<int32_t, uint32_t, IOOptionBits>(event, kGetInteger, kTransType, 0);
            const int32_t pdi = vcall<int32_t, uint32_t, IOOptionBits>(event, kGetInteger, kDispInt, 0);
            printf("PlanckEdge: #%u nch=%u p(m=0x%x r=%d t=%d tt=%d di=%d)",
                   g_dispatch_total, nch, pm, pr, pt, ptt, pdi);
            if (children && OSDynamicCast(OSArray, children)) {
                unsigned show = nch < 3u ? nch : 3u;
                for (unsigned i = 0; i < show; ++i) {
                    OSObject *ch = children->getObject(i);
                    if (!ch || !ch->metaCast("IOHIDEvent")) continue;
                    const uint32_t ct = vcall<uint32_t, IOOptionBits>(ch, kGetType, 0);
                    if (ct != kDigitizer) {
                        printf(" c%u(type=%u)", i, ct);
                        continue;
                    }
                    const uint32_t ci = static_cast<uint32_t>(vcall<int32_t, uint32_t, IOOptionBits>(ch, kGetInteger, kIndex, 0));
                    const uint32_t cm = static_cast<uint32_t>(vcall<int32_t, uint32_t, IOOptionBits>(ch, kGetInteger, kMask, 0));
                    const int32_t cr = vcall<int32_t, uint32_t, IOOptionBits>(ch, kGetInteger, kRange, 0);
                    const int32_t cto = vcall<int32_t, uint32_t, IOOptionBits>(ch, kGetInteger, kTouch, 0);
                    const int32_t ctt = vcall<int32_t, uint32_t, IOOptionBits>(ch, kGetInteger, kTransType, 0);
                    const int32_t cx = vcall<int32_t, uint32_t, IOOptionBits>(ch, kGetFixed, kX, 0);
                    const int32_t cy = vcall<int32_t, uint32_t, IOOptionBits>(ch, kGetFixed, kY, 0);
                    printf(" c%u(idx=%u m=0x%x r=%d t=%d tt=%d xy=%d,%d)", i, ci, cm, cr, cto, ctt, cx, cy);
                }
            }
            printf("\n");
        }
    }
    reinterpret_cast<void (*)(IOService *, OSObject *, IOOptionBits)>(g_original_dispatch)(self, event, options);
}

static void install(IORegistryEntry *driver) {
    if (g_original_dispatch || !driver) return;
    uintptr_t *table = *reinterpret_cast<uintptr_t **>(driver);
    memcpy(g_vtable_copy, table, kSlots * sizeof(uintptr_t));
    g_original_dispatch = g_vtable_copy[kDispatch];
    g_vtable_copy[kDispatch] = reinterpret_cast<uintptr_t>(&dispatch);
    __asm__ volatile("dmb ish" ::: "memory");
    *reinterpret_cast<uintptr_t **>(driver) = g_vtable_copy;
    g_installed = 1;
}
} // namespace planck_edge

// SDM850 (HUAWEI MateBook E 2019 / planck) QUPv3 SE5 (i2c5 @ 0x00894000) polled FIFO
// I2C-HID touchscreen driver (hid@5d, hid-descr-addr=0x0001, TLMM EAST GPIO 125 active-low INT).
namespace planck_touch {
static constexpr uint8_t kI2cAddr = 0x5d;
static constexpr uint16_t kHidDescReg = 0x0001;

// GENI SE5 register offsets
static constexpr uint32_t kGeniForceDefault = 0x020;
static constexpr uint32_t kGeniOutputCtrl   = 0x024;
static constexpr uint32_t kGeniCgcCtrl      = 0x028;
static constexpr uint32_t kGeniStatus       = 0x040;
static constexpr uint32_t kGeniSerMClkCfg   = 0x048;
static constexpr uint32_t kGeniFwRevRo      = 0x068;
static constexpr uint32_t kGeniClkSel       = 0x07c;
static constexpr uint32_t kGeniByteGran     = 0x254;
static constexpr uint32_t kGeniDmaModeEn    = 0x258;
static constexpr uint32_t kGeniTxPack0      = 0x260;
static constexpr uint32_t kGeniTxPack1      = 0x264;
static constexpr uint32_t kI2cTxLen         = 0x26c;
static constexpr uint32_t kI2cRxLen         = 0x270;
static constexpr uint32_t kI2cSclCounters   = 0x278;
static constexpr uint32_t kGeniRxPack0      = 0x284;
static constexpr uint32_t kGeniRxPack1      = 0x288;
static constexpr uint32_t kGeniMCmd0        = 0x600;
static constexpr uint32_t kGeniMCmdCtrl     = 0x604;
static constexpr uint32_t kGeniMIrqStatus   = 0x610;
static constexpr uint32_t kGeniMIrqEn       = 0x614;
static constexpr uint32_t kGeniMIrqClear    = 0x618;
static constexpr uint32_t kGeniTxFifo       = 0x700;
static constexpr uint32_t kGeniRxFifo       = 0x780;
static constexpr uint32_t kGeniTxFifoStat   = 0x800;
static constexpr uint32_t kGeniRxFifoStat   = 0x804;
static constexpr uint32_t kGeniTxWm         = 0x80c;
static constexpr uint32_t kGeniRxWm         = 0x810;
static constexpr uint32_t kGeniRxRfrWm      = 0x814;
static constexpr uint32_t kGeniIos          = 0x908;
static constexpr uint32_t kGeniGsiEvEn      = 0xe18;
static constexpr uint32_t kGeniIrqEn        = 0xe1c;

static constexpr uint32_t kMIrqDone     = (1u << 0);
static constexpr uint32_t kMIrqCancel   = (1u << 4);
static constexpr uint32_t kMIrqAbort    = (1u << 5);
static constexpr uint32_t kMIrqErrMask  = (1u << 1) | (1u << 2) | (1u << 3) | (1u << 10) | (1u << 12) | (1u << 13);

struct FingerField {
    uint16_t tip_bit, tip_size;
    uint16_t id_bit, id_size;
    uint16_t x_bit, x_size;
    uint16_t y_bit, y_size;
    int32_t x_min, x_max;
    int32_t y_min, y_max;
};

struct ParsedLayout {
    bool valid;
    bool has_rid;
    uint8_t touch_rid;
    uint8_t num_slots;
    uint16_t cc_bit, cc_size;
    uint8_t mode_rid;
    uint16_t mode_bit, mode_size, mode_total_bits;
    uint8_t sw_rid;
    uint16_t sw_bit, sw_size, btn_sw_bit, btn_sw_size, sw_total_bits;
    FingerField slots[PLANCK_TOUCH_FINGERS];
};

static uintptr_t g_se = 0;
static uintptr_t g_gpio125 = 0;
static bool g_ready = false;
static uint16_t g_max_in_len = 0;
static uint32_t g_rot = 0;
static uint32_t g_ev_count = 0;
static uint32_t g_i2c_err_count = 0;
static uint32_t g_poll_count = 0;
static uint32_t g_int_count = 0;
static uint32_t g_raw_count = 0;
static uint32_t g_stat_prints = 0;
static ParsedLayout g_layout;
static uint8_t g_rdesc[2048];
static uint8_t g_pkt[512];

// Multi-packet hybrid frame accumulator
static uint8_t g_expect_contacts = 0;
static uint8_t g_accum_slots = 0;
static uint8_t g_accum_down = 0;
static int g_accum_ids[PLANCK_TOUCH_FINGERS];
static uint16_t g_accum_x[PLANCK_TOUCH_FINGERS];
static uint16_t g_accum_y[PLANCK_TOUCH_FINGERS];

static inline uint32_t rd32(uintptr_t addr) {
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(addr);
    __asm__ volatile("dmb ld" ::: "memory");
    return v;
}
static inline void wr32(uintptr_t addr, uint32_t val) {
    __asm__ volatile("dmb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(addr) = val;
}
static inline uint64_t now_ticks(void) {
    uint64_t v;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(v));
    return v;
}
static inline uint64_t tick_freq(void) {
    uint64_t f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f ? f : 19200000ULL;
}
static void spin_us(uint32_t us) {
    uint64_t start = now_ticks();
    uint64_t delta = (tick_freq() * us) / 1000000ULL;
    while (now_ticks() - start < delta) {
        __asm__ volatile("yield");
    }
}
static bool int_asserted(void) {
    return g_gpio125 && ((rd32(g_gpio125 + 4) & 1u) == 0u);
}

static void geni_cancel(void) {
    wr32(g_se + kGeniTxWm, 0u);
    wr32(g_se + kGeniMCmdCtrl, 4u); // M_GENI_CMD_CANCEL
    uint64_t dl = now_ticks() + (tick_freq() * 10ULL) / 1000ULL;
    while (now_ticks() < dl) {
        uint32_t st = rd32(g_se + kGeniMIrqStatus);
        if (st & (kMIrqCancel | kMIrqDone)) {
            wr32(g_se + kGeniMIrqClear, st);
            return;
        }
        __asm__ volatile("yield");
    }
    wr32(g_se + kGeniMCmdCtrl, 2u); // M_GENI_CMD_ABORT
    dl = now_ticks() + (tick_freq() * 10ULL) / 1000ULL;
    while (now_ticks() < dl) {
        uint32_t st = rd32(g_se + kGeniMIrqStatus);
        if (st & kMIrqAbort) {
            wr32(g_se + kGeniMIrqClear, st);
            return;
        }
        __asm__ volatile("yield");
    }
    wr32(g_se + kGeniMIrqClear, 0xffffffffu);
}

static int geni_tx(uint8_t addr, const uint8_t *buf, uint32_t len, bool stretch) {
    wr32(g_se + kGeniMIrqClear, 0xffffffffu);
    wr32(g_se + kI2cTxLen, len);
    uint32_t m_param = (static_cast<uint32_t>(addr & 0x7fu) << 9) | (stretch ? 4u : 0u);
    wr32(g_se + kGeniMCmd0, (1u << 27) | m_param); // I2C_WRITE

    uint32_t sent = 0;
    uint64_t dl = now_ticks() + (tick_freq() * 30ULL) / 1000ULL;
    while (now_ticks() < dl) {
        while (sent < len && (rd32(g_se + kGeniTxFifoStat) & 0xfffffffu) < 12u) {
            uint32_t w = 0;
            for (uint32_t p = 0; p < 4 && sent < len; ++p) {
                w |= static_cast<uint32_t>(buf[sent++]) << (p * 8);
            }
            wr32(g_se + kGeniTxFifo, w);
        }
        uint32_t st = rd32(g_se + kGeniMIrqStatus);
        if (st) wr32(g_se + kGeniMIrqClear, st);
        if (st & kMIrqErrMask) {
            geni_cancel();
            return -static_cast<int>(st);
        }
        if (st & kMIrqDone) {
            return 0;
        }
        __asm__ volatile("yield");
    }
    geni_cancel();
    return -1;
}

static int geni_rx(uint8_t addr, uint8_t *out, uint32_t len) {
    wr32(g_se + kGeniMIrqClear, 0xffffffffu);
    wr32(g_se + kI2cRxLen, len);
    uint32_t m_param = static_cast<uint32_t>(addr & 0x7fu) << 9;
    wr32(g_se + kGeniMCmd0, (2u << 27) | m_param); // I2C_READ

    uint32_t got = 0;
    uint64_t dl = now_ticks() + (tick_freq() * 60ULL) / 1000ULL;
    while (now_ticks() < dl) {
        uint32_t rxc = rd32(g_se + kGeniRxFifoStat) & 0x1ffffffu;
        if (rxc > 16u) rxc = 16u;
        while (rxc--) {
            uint32_t w = rd32(g_se + kGeniRxFifo);
            for (uint32_t p = 0; p < 4 && got < len; ++p) {
                out[got++] = static_cast<uint8_t>(w & 0xffu);
                w >>= 8;
            }
        }
        uint32_t st = rd32(g_se + kGeniMIrqStatus);
        if (st) wr32(g_se + kGeniMIrqClear, st);
        if (st & kMIrqErrMask) {
            geni_cancel();
            return -static_cast<int>(st);
        }
        if (st & kMIrqDone) {
            // Drain any remaining bytes in RX FIFO.
            rxc = rd32(g_se + kGeniRxFifoStat) & 0x1ffffffu;
            if (rxc > 16u) rxc = 16u;
            while (rxc--) {
                uint32_t w = rd32(g_se + kGeniRxFifo);
                for (uint32_t p = 0; p < 4 && got < len; ++p) {
                    out[got++] = static_cast<uint8_t>(w & 0xffu);
                    w >>= 8;
                }
            }
            return (got == len) ? 0 : -2;
        }
        __asm__ volatile("yield");
    }
    geni_cancel();
    return -1;
}

static int i2c_write_read(uint8_t addr, const uint8_t *tx, uint32_t tx_len, uint8_t *rx, uint32_t rx_len) {
    int rc = geni_tx(addr, tx, tx_len, true);
    if (rc != 0) return rc;
    return geni_rx(addr, rx, rx_len);
}

static uint32_t extract_bits(const uint8_t *data, uint32_t byte_len, uint16_t bit_off, uint16_t bit_len) {
    if (!bit_len || bit_len > 32) return 0;
    uint32_t v = 0;
    for (uint16_t i = 0; i < bit_len; ++i) {
        uint32_t b = static_cast<uint32_t>(bit_off + i);
        uint32_t bi = b >> 3;
        if (bi >= byte_len) break;
        if ((data[bi] >> (b & 7u)) & 1u) v |= (1u << i);
    }
    return v;
}

static int32_t sign_extend(uint32_t val, uint8_t bytes) {
    if (bytes == 1) return static_cast<int8_t>(val);
    if (bytes == 2) return static_cast<int16_t>(val);
    return static_cast<int32_t>(val);
}

// Parse standard HID Report Descriptor to locate Touch Screen (0x0D/0x04) finger bitfields.
static bool parse_rdesc(const uint8_t *desc, uint16_t len, ParsedLayout *out) {
    memset(out, 0, sizeof(*out));
    struct GlobalState {
        uint32_t usage_page;
        int32_t log_min;
        int32_t log_max;
        uint32_t rep_size;
        uint32_t rep_count;
        uint8_t rep_id;
    };
    GlobalState g = {};
    GlobalState gstack[4] = {};
    unsigned gsp = 0;

    uint32_t usages[32];
    unsigned n_usages = 0;
    uint32_t u_min = 0, u_max = 0;
    bool has_range = false;

    int depth = 0;
    int ts_depth = -1;
    int finger_depth = -1;
    uint16_t bit_off_by_rid[256];
    uint16_t feat_bit_by_rid[256];
    memset(bit_off_by_rid, 0, sizeof(bit_off_by_rid));
    memset(feat_bit_by_rid, 0, sizeof(feat_bit_by_rid));

    FingerField cur_f = {};
    bool cur_f_active = false;

    uint16_t pos = 0;
    while (pos < len) {
        uint8_t hdr = desc[pos++];
        if (hdr == 0xfe) { // Long item
            if (pos + 2 > len) break;
            uint8_t dsz = desc[pos];
            pos = static_cast<uint16_t>(pos + 2 + dsz);
            continue;
        }
        uint8_t sz = hdr & 3u;
        if (sz == 3u) sz = 4u;
        uint8_t type = (hdr >> 2) & 3u;
        uint8_t tag = (hdr >> 4) & 0xfu;
        if (pos + sz > len) break;
        uint32_t uval = 0;
        for (uint8_t k = 0; k < sz; ++k) uval |= static_cast<uint32_t>(desc[pos + k]) << (k * 8);
        int32_t sval = sign_extend(uval, sz);
        pos = static_cast<uint16_t>(pos + sz);

        if (type == 1) { // Global
            switch (tag) {
                case 0: g.usage_page = uval; break;
                case 1: g.log_min = sval; break;
                case 2: g.log_max = (sval < g.log_min) ? static_cast<int32_t>(uval) : sval; break;
                case 7: g.rep_size = uval; break;
                case 8: g.rep_id = static_cast<uint8_t>(uval & 0xffu); out->has_rid = true; break;
                case 9: g.rep_count = uval; break;
                case 10: if (gsp < 4) gstack[gsp++] = g; break;
                case 11: if (gsp > 0) g = gstack[--gsp]; break;
                default: break;
            }
        } else if (type == 2) { // Local
            switch (tag) {
                case 0: {
                    uint32_t full = (sz == 4) ? uval : ((g.usage_page << 16) | (uval & 0xffffu));
                    if (n_usages < 32) usages[n_usages++] = full;
                    break;
                }
                case 1:
                    u_min = (sz == 4) ? uval : ((g.usage_page << 16) | (uval & 0xffffu));
                    has_range = true;
                    break;
                case 2:
                    u_max = (sz == 4) ? uval : ((g.usage_page << 16) | (uval & 0xffffu));
                    has_range = true;
                    break;
                default: break;
            }
        } else if (type == 0) { // Main
            if (tag == 10) { // Collection
                uint32_t cu = n_usages ? usages[0] : (has_range ? u_min : 0u);
                uint16_t cup = static_cast<uint16_t>(cu >> 16);
                uint16_t cuid = static_cast<uint16_t>(cu & 0xffffu);
                depth++;
                if (ts_depth < 0 && uval == 1u && cup == 0x0du && cuid == 0x04u) {
                    ts_depth = depth;
                } else if (ts_depth > 0 && finger_depth < 0 && cup == 0x0du && cuid == 0x22u) {
                    finger_depth = depth;
                    memset(&cur_f, 0, sizeof(cur_f));
                    cur_f_active = true;
                }
            } else if (tag == 12) { // End Collection
                if (depth == finger_depth && cur_f_active) {
                    if (cur_f.x_size > 0 && cur_f.y_size > 0 && out->num_slots < PLANCK_TOUCH_FINGERS) {
                        out->slots[out->num_slots++] = cur_f;
                    }
                    cur_f_active = false;
                    finger_depth = -1;
                }
                if (depth == ts_depth) {
                    ts_depth = -1;
                }
                if (depth > 0) depth--;
            } else if (tag == 8) { // Input
                uint16_t boff = bit_off_by_rid[g.rep_id];
                bool is_data = (uval & 1u) == 0u;
                if (ts_depth > 0 && is_data && g.rep_size > 0 && g.rep_count > 0) {
                    if (out->touch_rid == 0 && out->has_rid && (finger_depth > 0 || (n_usages && usages[0] == 0x000d0054u))) {
                        out->touch_rid = g.rep_id;
                    }
                    if (!out->has_rid || g.rep_id == out->touch_rid) {
                        for (uint32_t i = 0; i < g.rep_count; ++i) {
                            uint32_t fu = 0;
                            if (has_range) {
                                fu = u_min + i;
                                if (fu > u_max) fu = u_max;
                            } else if (n_usages > 0) {
                                fu = usages[(i < n_usages) ? i : (n_usages - 1)];
                            }
                            uint16_t fup = static_cast<uint16_t>(fu >> 16);
                            uint16_t fuid = static_cast<uint16_t>(fu & 0xffffu);
                            uint16_t cur_bit = static_cast<uint16_t>(boff + i * g.rep_size);
                            if (cur_f_active) {
                                if (fup == 0x0du && fuid == 0x42u && !cur_f.tip_size) {
                                    cur_f.tip_bit = cur_bit; cur_f.tip_size = static_cast<uint16_t>(g.rep_size);
                                } else if (fup == 0x0du && fuid == 0x51u && !cur_f.id_size) {
                                    cur_f.id_bit = cur_bit; cur_f.id_size = static_cast<uint16_t>(g.rep_size);
                                } else if (fup == 0x01u && fuid == 0x30u && !cur_f.x_size) {
                                    cur_f.x_bit = cur_bit; cur_f.x_size = static_cast<uint16_t>(g.rep_size);
                                    cur_f.x_min = g.log_min; cur_f.x_max = g.log_max;
                                } else if (fup == 0x01u && fuid == 0x31u && !cur_f.y_size) {
                                    cur_f.y_bit = cur_bit; cur_f.y_size = static_cast<uint16_t>(g.rep_size);
                                    cur_f.y_min = g.log_min; cur_f.y_max = g.log_max;
                                }
                            }
                            if (fup == 0x0du && fuid == 0x54u && !out->cc_size) {
                                out->cc_bit = cur_bit; out->cc_size = static_cast<uint16_t>(g.rep_size);
                            }
                        }
                    }
                }
                bit_off_by_rid[g.rep_id] = static_cast<uint16_t>(boff + g.rep_size * g.rep_count);
            } else if (tag == 11) { // Feature
                uint16_t fboff = feat_bit_by_rid[g.rep_id];
                bool is_data = (uval & 1u) == 0u;
                if (is_data && g.rep_size > 0 && g.rep_count > 0) {
                    for (uint32_t i = 0; i < g.rep_count; ++i) {
                        uint32_t fu = 0;
                        if (has_range) {
                            fu = u_min + i;
                            if (fu > u_max) fu = u_max;
                        } else if (n_usages > 0) {
                            fu = usages[(i < n_usages) ? i : (n_usages - 1)];
                        }
                        uint16_t fup = static_cast<uint16_t>(fu >> 16);
                        uint16_t fuid = static_cast<uint16_t>(fu & 0xffffu);
                        uint16_t cur_bit = static_cast<uint16_t>(fboff + i * g.rep_size);
                        if (fup == 0x0du && fuid == 0x52u && !out->mode_size) {
                            out->mode_rid = g.rep_id;
                            out->mode_bit = cur_bit;
                            out->mode_size = static_cast<uint16_t>(g.rep_size);
                        } else if (fup == 0x0du && fuid == 0x57u && !out->sw_size) {
                            out->sw_rid = g.rep_id;
                            out->sw_bit = cur_bit;
                            out->sw_size = static_cast<uint16_t>(g.rep_size);
                        } else if (fup == 0x0du && fuid == 0x58u && !out->btn_sw_size) {
                            out->btn_sw_bit = cur_bit;
                            out->btn_sw_size = static_cast<uint16_t>(g.rep_size);
                        }
                    }
                }
                feat_bit_by_rid[g.rep_id] = static_cast<uint16_t>(fboff + g.rep_size * g.rep_count);
            }
            // Clear local state after every Main item.
            n_usages = 0;
            u_min = u_max = 0;
            has_range = false;
        }
    }
    if (out->mode_size) out->mode_total_bits = feat_bit_by_rid[out->mode_rid];
    if (out->sw_size) out->sw_total_bits = feat_bit_by_rid[out->sw_rid];
    out->valid = (out->num_slots > 0 && out->slots[0].x_max > out->slots[0].x_min && out->slots[0].y_max > out->slots[0].y_min);
    return out->valid;
}

static void set_bits(uint8_t *buf, uint16_t byte_cap, uint16_t bit_off, uint16_t bit_len, uint32_t val) {
    for (uint16_t i = 0; i < bit_len && i < 32; ++i) {
        uint16_t b = static_cast<uint16_t>(bit_off + i);
        uint16_t bi = b >> 3;
        if (bi >= byte_cap) break;
        if ((val >> i) & 1u) buf[bi] |= static_cast<uint8_t>(1u << (b & 7u));
        else buf[bi] &= static_cast<uint8_t>(~(1u << (b & 7u)));
    }
}

static int i2c_hid_set_feature(uint16_t cmd_reg, uint16_t data_reg, uint8_t rid, const uint8_t *payload, uint16_t plen) {
    uint8_t buf[64];
    if (plen > 48) return -1;
    uint32_t n = 0;
    buf[n++] = static_cast<uint8_t>(cmd_reg & 0xffu);
    buf[n++] = static_cast<uint8_t>(cmd_reg >> 8);
    if (rid < 0x0fu) {
        buf[n++] = static_cast<uint8_t>((0x03u << 4) | rid); // report_type=Feature(3)
        buf[n++] = 0x03u; // I2C_HID_OPCODE_SET_REPORT
    } else {
        buf[n++] = static_cast<uint8_t>((0x03u << 4) | 0x0fu);
        buf[n++] = 0x03u;
        buf[n++] = rid;
    }
    buf[n++] = static_cast<uint8_t>(data_reg & 0xffu);
    buf[n++] = static_cast<uint8_t>(data_reg >> 8);
    uint16_t rep_total = static_cast<uint16_t>(2u + (rid ? 1u : 0u) + plen);
    buf[n++] = static_cast<uint8_t>(rep_total & 0xffu);
    buf[n++] = static_cast<uint8_t>(rep_total >> 8);
    if (rid) buf[n++] = rid;
    for (uint16_t i = 0; i < plen; ++i) buf[n++] = payload[i];
    return geni_tx(kI2cAddr, buf, n, false);
}

static uint16_t norm_coord(int32_t val, int32_t lo, int32_t hi) {
    if (hi <= lo) return 0;
    if (val < lo) val = lo;
    if (val > hi) val = hi;
    return static_cast<uint16_t>((static_cast<int64_t>(val - lo) * 32767LL) / static_cast<int64_t>(hi - lo));
}

static bool init(void) {
    unsigned en = 1;
    PE_parse_boot_argn("planck-touch", &en, sizeof(en));
    if (en == 0) {
        printf("PlanckTouch: disabled via planck-touch=0\n");
        return false;
    }
    PE_parse_boot_argn("planck-touch-rot", &g_rot, sizeof(g_rot));

    // 1. Ensure GCC clocks for QUPv3 Wrap0 + SE5 are voted ON.
    uintptr_t gcc_vote = ml_io_map(0x00152000ul, 0x1000);
    uintptr_t gcc_qup  = ml_io_map(0x00117000ul, 0x1000);
    if (!gcc_vote || !gcc_qup) {
        printf("PlanckTouch: GCC map failed\n");
        return false;
    }
    uint32_t vote0 = rd32(gcc_vote + 0x00cu);
    uint32_t need_vote = (1u << 6) | (1u << 7) | (1u << 15);
    if ((vote0 & need_vote) != need_vote) {
        wr32(gcc_vote + 0x00cu, vote0 | need_vote);
        spin_us(100);
    }
    uint32_t s5_halt = rd32(gcc_qup + 0x620u);
    if (s5_halt & (1u << 31)) {
        uint32_t cmd_rcgr = rd32(gcc_qup + 0x624u);
        if (cmd_rcgr & (1u << 31)) {
            wr32(gcc_qup + 0x628u, 0u); // XO 19.2 MHz bypass
            wr32(gcc_qup + 0x624u, 1u); // UPDATE
            spin_us(200);
        }
        for (int t = 0; t < 20 && (rd32(gcc_qup + 0x620u) & (1u << 31)); ++t) spin_us(100);
        s5_halt = rd32(gcc_qup + 0x620u);
    }

    // 2. Map TLMM EAST GPIO 85/86 (qup5 I2C) and GPIO 125 (INT active-low).
    uintptr_t gpio85 = ml_io_map(0x03555000ul, 0x1000);
    uintptr_t gpio86 = ml_io_map(0x03556000ul, 0x1000);
    g_gpio125 = ml_io_map(0x0357D000ul, 0x1000);
    if (!gpio85 || !gpio86 || !g_gpio125) {
        printf("PlanckTouch: TLMM map failed\n");
        return false;
    }
    uint32_t c85 = rd32(gpio85), c86 = rd32(gpio86), c125 = rd32(g_gpio125);
    if (((c85 >> 2) & 0xfu) != 1u) wr32(gpio85, (1u << 2) | 3u);
    if (((c86 >> 2) & 0xfu) != 1u) wr32(gpio86, (1u << 2) | 3u);
    if (((c125 >> 2) & 0xfu) != 0u || (c125 & (1u << 9))) wr32(g_gpio125, 3u);

    // 3. Map GENI SE5 (i2c5 @ 0x00894000).
    g_se = ml_io_map(0x00894000ul, 0x4000);
    if (!g_se) {
        printf("PlanckTouch: SE5 map failed\n");
        return false;
    }
    uint32_t fw = rd32(g_se + kGeniFwRevRo);
    uint32_t proto = (fw >> 8) & 0xffu;
    uint32_t ios = rd32(g_se + kGeniIos);
    uint32_t clk_cfg = rd32(g_se + kGeniSerMClkCfg);
    uint32_t scl = rd32(g_se + kI2cSclCounters);
    printf("PlanckTouch: GCC vote=0x%x->0x%x s5_halt=0x%x fw=0x%x proto=%u ios=0x%x clk=0x%x scl=0x%x g125=%u\n",
           vote0, rd32(gcc_vote + 0x00cu), s5_halt, fw, proto, ios, clk_cfg, scl, rd32(g_gpio125 + 4) & 1u);
    if (proto != 3u) {
        printf("PlanckTouch: SE5 proto %u != I2C(3), aborting\n", proto);
        return false;
    }

    if (rd32(g_se + kGeniStatus) & 1u) {
        geni_cancel();
    }
    wr32(g_se + kGeniGsiEvEn, 0u);
    wr32(g_se + kGeniIrqEn, 0u); // Polled mode: never fire GIC SPI 606
    wr32(g_se + kGeniDmaModeEn, 0u);
    wr32(g_se + kGeniCgcCtrl, rd32(g_se + kGeniCgcCtrl) | 0x7fu);
    wr32(g_se + kGeniOutputCtrl, 0x7fu);
    wr32(g_se + kGeniForceDefault, 1u);
    wr32(g_se + kGeniTxPack0, 0x0007f8feu);
    wr32(g_se + kGeniTxPack1, 0x000ffefeu);
    wr32(g_se + kGeniRxPack0, 0x0007f8feu);
    wr32(g_se + kGeniRxPack1, 0x000ffefeu);
    wr32(g_se + kGeniByteGran, 0u);
    wr32(g_se + kGeniRxWm, 1u);
    wr32(g_se + kGeniRxRfrWm, 15u);
    if ((clk_cfg & 1u) == 0u || scl == 0u) {
        wr32(g_se + kGeniClkSel, 0u);
        wr32(g_se + kGeniSerMClkCfg, (4u << 4) | 1u);
        wr32(g_se + kI2cSclCounters, (5u << 20) | (11u << 10) | 22u);
    }
    wr32(g_se + kGeniMIrqClear, 0xffffffffu);
    wr32(g_se + kGeniMIrqEn, 0x4c007e3fu);

    // 4. Read 30-byte I2C-HID Descriptor from reg 0x0001.
    uint8_t dreg[2] = { static_cast<uint8_t>(kHidDescReg & 0xffu), static_cast<uint8_t>(kHidDescReg >> 8) };
    uint8_t hdesc[30];
    memset(hdesc, 0, sizeof(hdesc));
    int rc = i2c_write_read(kI2cAddr, dreg, 2, hdesc, sizeof(hdesc));
    if (rc != 0) {
        printf("PlanckTouch: HID desc read failed rc=%d (ios=0x%x)\n", rc, rd32(g_se + kGeniIos));
        return false;
    }
    uint16_t desc_len = static_cast<uint16_t>(hdesc[0] | (hdesc[1] << 8));
    uint16_t bcd_ver  = static_cast<uint16_t>(hdesc[2] | (hdesc[3] << 8));
    uint16_t rdesc_len = static_cast<uint16_t>(hdesc[4] | (hdesc[5] << 8));
    uint16_t rdesc_reg = static_cast<uint16_t>(hdesc[6] | (hdesc[7] << 8));
    uint16_t in_reg    = static_cast<uint16_t>(hdesc[8] | (hdesc[9] << 8));
    uint16_t max_in    = static_cast<uint16_t>(hdesc[10] | (hdesc[11] << 8));
    uint16_t cmd_reg   = static_cast<uint16_t>(hdesc[16] | (hdesc[17] << 8));
    uint16_t data_reg  = static_cast<uint16_t>(hdesc[18] | (hdesc[19] << 8));
    uint16_t vid       = static_cast<uint16_t>(hdesc[20] | (hdesc[21] << 8));
    uint16_t pid       = static_cast<uint16_t>(hdesc[22] | (hdesc[23] << 8));
    printf("PlanckTouch: I2C-HID desc len=%u ver=0x%04x rdesc=%u@0x%x in=0x%x(max=%u) cmd=0x%x data=0x%x vid=0x%04x pid=0x%04x\n",
           desc_len, bcd_ver, rdesc_len, rdesc_reg, in_reg, max_in, cmd_reg, data_reg, vid, pid);
    if (desc_len != 30 || rdesc_len == 0 || rdesc_len > sizeof(g_rdesc) || max_in < 4 || max_in > sizeof(g_pkt)) {
        printf("PlanckTouch: invalid I2C-HID descriptor\n");
        return false;
    }
    g_max_in_len = max_in;

    // 5. SET_POWER(ON) + RESET per I2C-HID 1.0 spec.
    uint8_t pwr_on[4] = { static_cast<uint8_t>(cmd_reg & 0xffu), static_cast<uint8_t>(cmd_reg >> 8), 0x00u, 0x08u };
    rc = geni_tx(kI2cAddr, pwr_on, sizeof(pwr_on), false);
    spin_us(5000);
    uint8_t rst_cmd[4] = { static_cast<uint8_t>(cmd_reg & 0xffu), static_cast<uint8_t>(cmd_reg >> 8), 0x00u, 0x01u };
    int rst_rc = geni_tx(kI2cAddr, rst_cmd, sizeof(rst_cmd), false);
    // Wait up to 150ms for RESET sentinel (GPIO 125 low -> 2-byte 0x0000 read).
    bool saw_int = false;
    for (int w = 0; w < 150; ++w) {
        if (int_asserted()) { saw_int = true; break; }
        spin_us(1000);
    }
    if (saw_int) {
        uint8_t sentinel[2] = { 0xff, 0xff };
        int s_rc = geni_rx(kI2cAddr, sentinel, 2);
        printf("PlanckTouch: power=%d reset=%d sentinel rc=%d [%02x %02x]\n",
               rc, rst_rc, s_rc, sentinel[0], sentinel[1]);
    } else {
        printf("PlanckTouch: power=%d reset=%d (no reset INT within 150ms)\n", rc, rst_rc);
    }
    // Per Linux i2c_hid_hwreset: send SET_POWER(ON) again AFTER reset.
    int pwr2_rc = geni_tx(kI2cAddr, pwr_on, sizeof(pwr_on), false);
    spin_us(5000);
    printf("PlanckTouch: post-reset SET_POWER(ON) rc=%d g125=%u\n", pwr2_rc, rd32(g_gpio125 + 4) & 1u);

    // 6. Read HID Report Descriptor and parse Touch Screen bitfields.
    uint8_t rreg[2] = { static_cast<uint8_t>(rdesc_reg & 0xffu), static_cast<uint8_t>(rdesc_reg >> 8) };
    memset(g_rdesc, 0, rdesc_len);
    rc = i2c_write_read(kI2cAddr, rreg, 2, g_rdesc, rdesc_len);
    if (rc != 0) {
        printf("PlanckTouch: rdesc read failed rc=%d\n", rc);
        return false;
    }
    if (!parse_rdesc(g_rdesc, rdesc_len, &g_layout)) {
        printf("PlanckTouch: rdesc parse failed (slots=%u); first 32B:", g_layout.num_slots);
        for (uint16_t i = 0; i < 32 && i < rdesc_len; ++i) printf(" %02x", g_rdesc[i]);
        printf("\n");
        return false;
    }
    printf("PlanckTouch: READY! rid=%u(has=%u) slots=%u x=[%d..%d]@%u/%u y=[%d..%d]@%u/%u tip=@%u/%u id=@%u/%u cc=@%u/%u rot=%u\n",
           g_layout.touch_rid, g_layout.has_rid ? 1u : 0u, g_layout.num_slots,
           g_layout.slots[0].x_min, g_layout.slots[0].x_max, g_layout.slots[0].x_bit, g_layout.slots[0].x_size,
           g_layout.slots[0].y_min, g_layout.slots[0].y_max, g_layout.slots[0].y_bit, g_layout.slots[0].y_size,
           g_layout.slots[0].tip_bit, g_layout.slots[0].tip_size,
           g_layout.slots[0].id_bit, g_layout.slots[0].id_size,
           g_layout.cc_bit, g_layout.cc_size, g_rot);

    // 7. Send hid-multitouch Feature Reports: Input Mode = MT_INPUTMODE_TOUCHSCREEN (0x02)
    //    and Surface/Button Switch = 1 if declared in the report descriptor.
    printf("PlanckTouch: feat mode(rid=%u bit=%u/%u tot=%u) sw(rid=%u bit=%u/%u btn=%u/%u tot=%u)\n",
           g_layout.mode_rid, g_layout.mode_bit, g_layout.mode_size, g_layout.mode_total_bits,
           g_layout.sw_rid, g_layout.sw_bit, g_layout.sw_size, g_layout.btn_sw_bit, g_layout.btn_sw_size, g_layout.sw_total_bits);
    if (g_layout.mode_size > 0 && g_layout.mode_total_bits > 0) {
        uint16_t plen = static_cast<uint16_t>((g_layout.mode_total_bits + 7u) / 8u);
        uint8_t fbuf[32];
        memset(fbuf, 0, sizeof(fbuf));
        set_bits(fbuf, sizeof(fbuf), g_layout.mode_bit, g_layout.mode_size, 0x02u); // MT_INPUTMODE_TOUCHSCREEN
        int frc = i2c_hid_set_feature(cmd_reg, data_reg, g_layout.mode_rid, fbuf, plen);
        printf("PlanckTouch: SET_FEATURE InputMode(rid=%u, val=2, len=%u) rc=%d\n", g_layout.mode_rid, plen, frc);
        spin_us(5000);
    }
    if (g_layout.sw_size > 0 && g_layout.sw_total_bits > 0) {
        uint16_t plen = static_cast<uint16_t>((g_layout.sw_total_bits + 7u) / 8u);
        uint8_t fbuf[32];
        memset(fbuf, 0, sizeof(fbuf));
        set_bits(fbuf, sizeof(fbuf), g_layout.sw_bit, g_layout.sw_size, 1u);
        if (g_layout.btn_sw_size > 0) set_bits(fbuf, sizeof(fbuf), g_layout.btn_sw_bit, g_layout.btn_sw_size, 1u);
        int frc = i2c_hid_set_feature(cmd_reg, data_reg, g_layout.sw_rid, fbuf, plen);
        printf("PlanckTouch: SET_FEATURE SurfaceSwitch(rid=%u, len=%u) rc=%d\n", g_layout.sw_rid, plen, frc);
        spin_us(5000);
    }

    // Drain any stale pending packets.
    for (int d = 0; d < 4 && int_asserted(); ++d) {
        (void)geni_rx(kI2cAddr, g_pkt, g_max_in_len);
    }
    g_ready = true;
    return true;
}

// Poll one packet if INT asserted. Returns true when a complete contact frame is ready in out_* arrays.
static bool poll_frame(uint8_t *out_count, int *out_ids, uint16_t *out_x, uint16_t *out_y) {
    if (!g_ready || !int_asserted()) return false;
    g_int_count++;
    int rc = geni_rx(kI2cAddr, g_pkt, g_max_in_len);
    if (rc != 0) {
        if (++g_i2c_err_count <= 8) printf("PlanckTouch: rx err=%d (cnt=%u)\n", rc, g_i2c_err_count);
        return false;
    }
    uint16_t pkt_len = static_cast<uint16_t>(g_pkt[0] | (g_pkt[1] << 8));
    g_raw_count++;
    if (g_raw_count <= 16) {
        printf("PlanckTouch: raw #%u len=%u b=[", g_raw_count, pkt_len);
        uint16_t show = (g_max_in_len < 12) ? g_max_in_len : 12;
        for (uint16_t k = 0; k < show; ++k) printf("%s%02x", k ? " " : "", g_pkt[k]);
        printf("] cc=%u\n", (pkt_len >= 34) ? g_pkt[33] : 0u);
    }
    if (pkt_len < 3 || pkt_len > g_max_in_len) return false;

    const uint8_t *payload = g_pkt + 2;
    uint32_t plen = static_cast<uint32_t>(pkt_len - 2);
    if (g_layout.has_rid) {
        if (payload[0] != g_layout.touch_rid) return false;
        payload++;
        plen--;
    }

    uint32_t cc = g_layout.cc_size ? extract_bits(payload, plen, g_layout.cc_bit, g_layout.cc_size) : 0u;
    if (g_layout.cc_size) {
        if (cc > 0) {
            g_expect_contacts = static_cast<uint8_t>(cc > PLANCK_TOUCH_FINGERS ? PLANCK_TOUCH_FINGERS : cc);
            g_accum_slots = 0;
            g_accum_down = 0;
        }
        if (g_expect_contacts == 0) {
            *out_count = 0;
            return true;
        }
    } else {
        g_expect_contacts = g_layout.num_slots;
        g_accum_slots = 0;
        g_accum_down = 0;
    }

    uint8_t scan_limit = g_layout.num_slots;
    if (g_expect_contacts > g_layout.num_slots) {
        uint8_t rem = static_cast<uint8_t>(g_expect_contacts - g_accum_slots);
        if (rem < scan_limit) scan_limit = rem;
    }
    for (uint8_t si = 0; si < scan_limit; ++si) {
        const FingerField &f = g_layout.slots[si];
        uint32_t tip = f.tip_size ? extract_bits(payload, plen, f.tip_bit, f.tip_size) : 1u;
        uint32_t cid = f.id_size ? extract_bits(payload, plen, f.id_bit, f.id_size) : static_cast<uint32_t>(g_accum_slots + 1);
        int32_t rx = static_cast<int32_t>(extract_bits(payload, plen, f.x_bit, f.x_size));
        int32_t ry = static_cast<int32_t>(extract_bits(payload, plen, f.y_bit, f.y_size));
        g_accum_slots++;
        if (tip && g_accum_down < PLANCK_TOUCH_FINGERS) {
            uint16_t nx = norm_coord(rx, f.x_min, f.x_max);
            uint16_t ny = norm_coord(ry, f.y_min, f.y_max);
            if (g_rot & 1u) { uint16_t t = nx; nx = ny; ny = t; }
            if (g_rot & 2u) nx = static_cast<uint16_t>(32767u - nx);
            if (g_rot & 4u) ny = static_cast<uint16_t>(32767u - ny);
            g_accum_ids[g_accum_down] = static_cast<int>(cid & 0xffu);
            g_accum_x[g_accum_down] = nx;
            g_accum_y[g_accum_down] = ny;
            g_accum_down++;
        }
    }

    if (g_accum_slots < g_expect_contacts) return false; // Wait for continuation packet in hybrid mode

    *out_count = g_accum_down;
    for (uint8_t i = 0; i < g_accum_down; ++i) {
        out_ids[i] = g_accum_ids[i];
        out_x[i] = g_accum_x[i];
        out_y[i] = g_accum_y[i];
    }
    g_expect_contacts = 0;
    return true;
}
} // namespace planck_touch

// SDM850 (MateBook E 2019 / planck) SPMI PMIC Arbiter v5 hardware button reader:
//   core   = 0x0c440000 (VERSION@0x0, FEATURES@0x4, APID->PPID map @ 0x900 + 4*apid)
//   cnfg   = 0x0c40a000 (APID owner table @ 0x700 + 4*apid)
//   obsrvr = 0x0e600000 (EE=0 read-only observer channels @ 0x80 * apid)
//   chnls  = 0x0c600000 (RW channels @ 0x10000 * apid, used only if APPS owns PON)
// Buttons from sdm850-huawei-matebook-e-2019.dts + pm8998.dtsi:
//   Power    : pm8998_pon   (SID 0, periph 0x08 -> PPID 0x008) reg 0x10 bit 0 (active high)
//   Vol Down : pm8998_pon   (SID 0, periph 0x08 -> PPID 0x008) reg 0x10 bit 1 (active high)
//   Vol Up   : pm8998_gpios pin 6 (SID 0, periph 0xc5 -> PPID 0x0c5) reg 0x10 bit 0 (active low)
namespace planck_spmi {
static uintptr_t g_core = 0;
static uintptr_t g_cnfg = 0;
static uintptr_t g_obsrvr = 0;
static uintptr_t g_pon_rw = 0;
static int g_pon_apid = -1;
static int g_volup_apid = -1;
static uint8_t g_pon_owner = 0xffu;
static uint8_t g_volup_owner = 0xffu;
static uint8_t g_pon_rev2 = 1u;
static bool g_pon_ok = false;
static bool g_volup_ok = false;
static bool g_volup_seen_high = false;

static bool read_byte(int apid, uint8_t reg, uint8_t *out) {
    using namespace planck_touch;
    if (!g_obsrvr || !out || apid < 0 || apid >= 512) return false;
    uintptr_t ch = g_obsrvr + static_cast<uintptr_t>(apid) * 0x80ul;
    uint32_t cmd = (1u << 27) | (static_cast<uint32_t>(reg) << 4); // PMIC_ARB_OP_EXT_READL, bc=0
    wr32(ch + 0x00u, cmd);
    uint64_t dl = now_ticks() + (tick_freq() / 1000ULL) + 1ULL; // 1ms timeout
    while (now_ticks() < dl) {
        uint32_t st = rd32(ch + 0x08u);
        if (st & 1u) {
            if (st & 0x0eu) return false; // FAILURE / DENIED / DROPPED
            *out = static_cast<uint8_t>(rd32(ch + 0x18u) & 0xffu);
            return true;
        }
        __asm__ volatile("yield");
    }
    return false;
}

static bool write_pon_byte(uint8_t reg, uint8_t val) {
    using namespace planck_touch;
    if (!g_pon_rw || g_pon_owner != 0u) return false;
    wr32(g_pon_rw + 0x10u, static_cast<uint32_t>(val)); // PMIC_ARB_WDATA0
    uint32_t cmd = (0u << 27) | (static_cast<uint32_t>(reg) << 4); // PMIC_ARB_OP_EXT_WRITEL, bc=0
    wr32(g_pon_rw + 0x00u, cmd);
    uint64_t dl = now_ticks() + (tick_freq() / 1000ULL) + 1ULL;
    while (now_ticks() < dl) {
        uint32_t st = rd32(g_pon_rw + 0x08u);
        if (st & 1u) return (st & 0x0eu) == 0u;
        __asm__ volatile("yield");
    }
    return false;
}

static bool init(void) {
    using namespace planck_touch;
    g_core = ml_io_map(0x0c440000ul, 0x2000ul);
    g_cnfg = ml_io_map(0x0c40a000ul, 0x1000ul);
    g_obsrvr = ml_io_map(0x0e600000ul, 0x10000ul);
    if (!g_core || !g_cnfg || !g_obsrvr) {
        printf("PlanckBtn: SPMI map failed\n");
        return false;
    }
    uint32_t ver = rd32(g_core + 0x0000u);
    uint32_t apid_count = rd32(g_core + 0x0004u) & 0x7ffu;
    if (ver < 0x50000000u || ver >= 0x70000000u) {
        printf("PlanckBtn: unexpected SPMI ver=0x%x\n", ver);
        return false;
    }
    if (apid_count == 0u || apid_count > 512u) apid_count = 512u;
    for (uint32_t i = 0; i < apid_count; ++i) {
        uint32_t v = rd32(g_core + 0x900u + 4u * i);
        if (!v) continue;
        uint16_t ppid = static_cast<uint16_t>((v >> 8) & 0xfffu);
        uint8_t owner = static_cast<uint8_t>(rd32(g_cnfg + 0x700u + 4u * i) & 0x7u);
        if (ppid == 0x008u && (g_pon_apid < 0 || owner == 0u)) {
            g_pon_apid = static_cast<int>(i);
            g_pon_owner = owner;
        } else if (ppid == 0x0c5u && (g_volup_apid < 0 || owner == 0u)) {
            g_volup_apid = static_cast<int>(i);
            g_volup_owner = owner;
        }
    }
    uint8_t pon_rev = 0, pon_type = 0, pon_sub = 0, pon_rt = 0, pon_c1 = 0, pon_c2 = 0;
    bool pon_rd = false;
    if (g_pon_apid >= 0) {
        pon_rd = read_byte(g_pon_apid, 0x04u, &pon_type) && read_byte(g_pon_apid, 0x10u, &pon_rt);
        read_byte(g_pon_apid, 0x01u, &pon_rev);
        read_byte(g_pon_apid, 0x05u, &pon_sub);
        read_byte(g_pon_apid, 0x5au, &pon_c1);
        read_byte(g_pon_apid, 0x5bu, &pon_c2);
        g_pon_rev2 = pon_rev;
        g_pon_ok = pon_rd && (pon_type == 0x01u);
        if (g_pon_ok && g_pon_owner == 0u) {
            g_pon_rw = ml_io_map(0x0c600000ul + static_cast<uintptr_t>(g_pon_apid) * 0x10000ul, 0x1000ul);
        }
    }
    uint8_t vu_type = 0, vu_en = 0, vu_rt = 0;
    bool vu_rd = false;
    if (g_volup_apid >= 0) {
        vu_rd = read_byte(g_volup_apid, 0x04u, &vu_type) &&
                read_byte(g_volup_apid, 0x46u, &vu_en) &&
                read_byte(g_volup_apid, 0x10u, &vu_rt);
        g_volup_ok = vu_rd && (vu_type == 0x10u) && ((vu_en & 0x80u) != 0u);
        g_volup_seen_high = g_volup_ok && ((vu_rt & 0x01u) != 0u);
    }
    printf("PlanckBtn: SPMI ver=0x%x apids=%u pon(apid=%d ee=%u t=0x%x s=0x%x r=0x%x rt=0x%x ctl=0x%x/0x%x ok=%u) volup(apid=%d ee=%u t=0x%x en=0x%x rt=0x%x ok=%u)\n",
           ver, apid_count, g_pon_apid, g_pon_owner, pon_type, pon_sub, pon_rev, pon_rt, pon_c1, pon_c2,
           g_pon_ok ? 1u : 0u, g_volup_apid, g_volup_owner, vu_type, vu_en, vu_rt, g_volup_ok ? 1u : 0u);
    return g_pon_ok || g_volup_ok;
}

static uint8_t poll_mask(void) {
    uint8_t mask = 0;
    if (g_pon_ok) {
        uint8_t rt = 0;
        if (read_byte(g_pon_apid, 0x10u, &rt)) {
            if (rt & 0x01u) mask |= 0x02u; // bit1 = Power (0x30)
            if (rt & 0x02u) mask |= 0x08u; // bit3 = Vol-  (0xEA)
        }
    }
    if (g_volup_ok) {
        uint8_t rt = 0;
        if (read_byte(g_volup_apid, 0x10u, &rt)) {
            if (rt & 0x01u) {
                g_volup_seen_high = true;
            } else if (g_volup_seen_high) {
                mask |= 0x04u; // bit2 = Vol+ (0xE9), active low
            }
        }
    }
    return mask;
}
} // namespace planck_spmi

extern "C" void planck_spmi_prepare_ps_hold(int shutdown) {
    using namespace planck_spmi;
    using namespace planck_touch;
    if (!g_pon_ok || !g_pon_rw || g_pon_owner != 0u) {
        printf("PlanckPower: PS_HOLD skip (ok=%u rw=%p ee=%u)\n",
               g_pon_ok ? 1u : 0u, reinterpret_cast<void *>(g_pon_rw), g_pon_owner);
        return;
    }
    const uint8_t en_reg = (g_pon_rev2 == 0u) ? 0x5au : 0x5bu;
    uint8_t en_v = 0, ctl_v = 0;
    bool r1 = read_byte(g_pon_apid, en_reg, &en_v);
    bool w1 = r1 && write_pon_byte(en_reg, static_cast<uint8_t>(en_v & ~0x80u));
    spin_us(500);
    bool r2 = read_byte(g_pon_apid, 0x5au, &ctl_v);
    uint8_t new_ctl = static_cast<uint8_t>((ctl_v & ~0x0fu) | (shutdown ? 4u : 7u));
    bool w2 = r2 && write_pon_byte(0x5au, new_ctl);
    bool r3 = read_byte(g_pon_apid, en_reg, &en_v);
    bool w3 = r3 && write_pon_byte(en_reg, static_cast<uint8_t>(en_v | 0x80u));
    printf("PlanckPower: PS_HOLD en_reg=0x%x ctl=0x%x->0x%x ok=%u/%u/%u\n",
           en_reg, ctl_v, new_ctl, w1 ? 1u : 0u, w2 ? 1u : 0u, w3 ? 1u : 0u);
}

class PlanckHidInput : public IOHIDDevice {
    OSDeclareDefaultStructors(PlanckHidInput)
    IOWorkLoop *inputLoop = nullptr;
    IOTimerEventSource *timer = nullptr;
    IOTimerEventSource *touchTimer = nullptr;
    IORegistryEntry *cachedDriver = nullptr;
    bool touchInited = false;
    bool touchReady = false;
    bool btnInited = false;
    bool btnReady = false;
    uint8_t homeBit = 0;
    uint8_t hwBtnMask = 0;
    uint8_t btnRawPrev = 0;
    uint8_t btnStable = 0;
    uint32_t btnPollDiv = 0;
    uint32_t btnEvCount = 0;
    int prevIds[PLANCK_TOUCH_FINGERS] = { -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 };
    uint16_t prevX[PLANCK_TOUCH_FINGERS] = {};
    uint16_t prevY[PLANCK_TOUCH_FINGERS] = {};
    bool unlockEnabled = true;
    bool unlockDone = false;
    uint32_t readySinceTicks = 0;
    uint32_t stableTicks = 0;
    uint32_t lastObservedRetire = 0;
    uint32_t cycleNum = 0;
    uint32_t cycleStartRetire = 0;
    // State machine: 0=wait lockscreen, 1=home down, 2=home up, 3=swipe samples 0..20, 4=tip up, 5=check result
    uint32_t phase = 0;
    uint32_t swipeStep = 0;
    IOReturn lastHomeDown = kIOReturnSuccess;
    IOReturn lastHomeUp = kIOReturnSuccess;
    IOReturn lastSwipeRc = kIOReturnSuccess;

    static IORegistryEntry *findEventDriver(IORegistryEntry *parent, unsigned depth) {
        if (!depth || !parent) return nullptr;
        OSIterator *it = parent->getChildIterator(gIOServicePlane);
        if (!it) return nullptr;
        IORegistryEntry *found = nullptr;
        while (OSObject *child = it->getNextObject()) {
            IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, child);
            if (!entry) continue;
            if (entry->metaCast("IOHIDEventDriver")) { found = entry; break; }
            found = findEventDriver(entry, depth - 1);
            if (found) break;
        }
        it->release();
        return found;
    }

    static bool hasDigitizerPair(IORegistryEntry *driver) {
        OSObject *pObj = driver->copyProperty("PrimaryUsagePage");
        OSObject *uObj = driver->copyProperty("PrimaryUsage");
        OSNumber *page = OSDynamicCast(OSNumber, pObj);
        OSNumber *usage = OSDynamicCast(OSNumber, uObj);
        bool ok = page && usage && page->unsigned32BitValue() == 0x0d && usage->unsigned32BitValue() == 4;
        OSSafeReleaseNULL(uObj);
        OSSafeReleaseNULL(pObj);
        return ok;
    }

    static void publishDigitizer(IORegistryEntry *driver, IORegistryEntry *dev = nullptr) {
        driver->setProperty("Built-In", kOSBooleanTrue);
        driver->setProperty("DisplayIntegrated", kOSBooleanTrue);
        driver->setProperty("DigitizerCollectionDispatch", kOSBooleanTrue);
        driver->setProperty("PrimaryUsagePage", static_cast<unsigned long long>(0x0d), 32);
        driver->setProperty("PrimaryUsage", static_cast<unsigned long long>(4), 32);
        if (IORegistryEntry *iface = driver->getParentEntry(gIOServicePlane)) {
            iface->setProperty("Built-In", kOSBooleanTrue);
            iface->setProperty("DisplayIntegrated", kOSBooleanTrue);
            iface->setProperty("DigitizerCollectionDispatch", kOSBooleanTrue);
            iface->setProperty("PrimaryUsagePage", static_cast<unsigned long long>(0x0d), 32);
            iface->setProperty("PrimaryUsage", static_cast<unsigned long long>(4), 32);
        }
        if (dev) {
            dev->setProperty("PrimaryUsagePage", static_cast<unsigned long long>(0x0d), 32);
            dev->setProperty("PrimaryUsage", static_cast<unsigned long long>(4), 32);
        }
    }

    static uint32_t readU32Prop(IORegistryEntry *e, const char *key) {
        OSObject *o = e ? e->copyProperty(key) : nullptr;
        OSNumber *n = OSDynamicCast(OSNumber, o);
        uint32_t v = n ? n->unsigned32BitValue() : 0xffffffffu;
        OSSafeReleaseNULL(o);
        return v;
    }

    static int readBoolProp(IORegistryEntry *e, const char *key) {
        OSObject *o = e ? e->copyProperty(key) : nullptr;
        OSBoolean *b = OSDynamicCast(OSBoolean, o);
        int v = b ? (b->isTrue() ? 1 : 0) : -1;
        OSSafeReleaseNULL(o);
        return v;
    }

    static void dumpDriverState(IORegistryEntry *driver) {
        if (!driver) return;
        IORegistryEntry *iface = driver->getParentEntry(gIOServicePlane);
        printf("PlanckHID: live drv(pp=0x%x pu=%u bi=%d di=%d dcd=%d) iface(pp=0x%x pu=%u bi=%d di=%d) clients=[",
               readU32Prop(driver, "PrimaryUsagePage"), readU32Prop(driver, "PrimaryUsage"),
               readBoolProp(driver, "Built-In"), readBoolProp(driver, "DisplayIntegrated"),
               readBoolProp(driver, "DigitizerCollectionDispatch"),
               readU32Prop(iface, "PrimaryUsagePage"), readU32Prop(iface, "PrimaryUsage"),
               readBoolProp(iface, "Built-In"), readBoolProp(iface, "DisplayIntegrated"));
        OSIterator *it = driver->getChildIterator(gIOServicePlane);
        unsigned n = 0;
        if (it) {
            while (OSObject *child = it->getNextObject()) {
                const OSMetaClass *mc = child->getMetaClass();
                printf("%s%s", n ? "," : "", mc ? mc->getClassName() : "?");
                n++;
            }
            it->release();
        }
        printf("](%u)\n", n);
    }

    IOReturn sendBytes(const uint8_t *bytes, size_t len) {
        IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::withBytes(bytes, len, kIODirectionNone);
        if (!buf) return kIOReturnNoMemory;
        IOReturn rc = handleReport(buf, 0, 0);
        buf->release();
        return rc;
    }

    IOReturn sendSingleTouch(bool tipDown, uint16_t x, uint16_t y) {
        uint8_t report[1 + PLANCK_TOUCH_FINGERS * 6 + 1];
        memset(report, 0, sizeof(report));
        report[0] = 3;
        report[1] = tipDown ? 3u : 2u; // bit0=TipSwitch, bit1=TouchValid
        report[2] = 1u;                // Contact Identifier = 1
        report[3] = static_cast<uint8_t>(x & 0xffu);
        report[4] = static_cast<uint8_t>((x >> 8) & 0xffu);
        report[5] = static_cast<uint8_t>(y & 0xffu);
        report[6] = static_cast<uint8_t>((y >> 8) & 0xffu);
        for (unsigned s = 1; s < PLANCK_TOUCH_FINGERS; ++s) {
            report[1 + s * 6 + 1] = static_cast<uint8_t>(200u + s);
        }
        report[1 + PLANCK_TOUCH_FINGERS * 6] = 1u; // Contact Count = 1
        return sendBytes(report, sizeof(report));
    }

    IOReturn sendMultiTouch(uint8_t count, const int *ids, const uint16_t *xs, const uint16_t *ys) {
        uint8_t report[1 + PLANCK_TOUCH_FINGERS * 6 + 1];
        memset(report, 0, sizeof(report));
        report[0] = 3;
        unsigned slot = 0;
        int nextIds[PLANCK_TOUCH_FINGERS];
        uint16_t nextX[PLANCK_TOUCH_FINGERS], nextY[PLANCK_TOUCH_FINGERS];

        // Emit explicit tip-up (f[0]=2) for any previously active contact that lifted.
        for (unsigned j = 0; j < PLANCK_TOUCH_FINGERS; ++j) {
            const int pid = prevIds[j];
            if (pid < 0) continue;
            bool kept = false;
            for (unsigned i = 0; i < count && !kept; ++i) kept = (ids[i] == pid);
            if (kept || slot >= PLANCK_TOUCH_FINGERS) continue;
            uint8_t *f = report + 1 + slot * 6;
            f[0] = 2u; // Tip=0, Valid=1
            f[1] = static_cast<uint8_t>(pid & 0xff);
            f[2] = static_cast<uint8_t>(prevX[j] & 0xffu);
            f[3] = static_cast<uint8_t>((prevX[j] >> 8) & 0xffu);
            f[4] = static_cast<uint8_t>(prevY[j] & 0xffu);
            f[5] = static_cast<uint8_t>((prevY[j] >> 8) & 0xffu);
            slot++;
        }

        unsigned downCount = 0;
        for (unsigned pass = 0; pass < 2; ++pass) {
            for (unsigned i = 0; i < count && slot < PLANCK_TOUCH_FINGERS; ++i) {
                if (ids[i] < 0) continue;
                bool dup = false;
                for (unsigned k = 0; k < downCount && !dup; ++k) dup = (nextIds[k] == ids[i]);
                if (dup) continue;
                bool wasDown = false;
                for (unsigned j = 0; j < PLANCK_TOUCH_FINGERS && !wasDown; ++j) wasDown = (prevIds[j] == ids[i]);
                if (wasDown != (pass == 0)) continue;
                uint8_t *f = report + 1 + slot * 6;
                f[0] = 3u; // Tip=1, Valid=1
                f[1] = static_cast<uint8_t>(ids[i] & 0xff);
                f[2] = static_cast<uint8_t>(xs[i] & 0xffu);
                f[3] = static_cast<uint8_t>((xs[i] >> 8) & 0xffu);
                f[4] = static_cast<uint8_t>(ys[i] & 0xffu);
                f[5] = static_cast<uint8_t>((ys[i] >> 8) & 0xffu);
                nextIds[downCount] = ids[i];
                nextX[downCount] = xs[i];
                nextY[downCount] = ys[i];
                slot++;
                downCount++;
            }
        }
        if (slot == 0) return kIOReturnSuccess;
        // Distinct Contact Identifiers on unused slots so IOHIDEventDriver never aliases them to ID 0.
        for (unsigned s = slot; s < PLANCK_TOUCH_FINGERS; ++s) {
            report[1 + s * 6 + 1] = static_cast<uint8_t>(200u + s);
        }
        report[1 + PLANCK_TOUCH_FINGERS * 6] = static_cast<uint8_t>(slot);
        IOReturn rc = sendBytes(report, sizeof(report));
        if (rc == kIOReturnSuccess) {
            for (unsigned j = 0; j < PLANCK_TOUCH_FINGERS; ++j) {
                prevIds[j] = (j < downCount) ? nextIds[j] : -1;
                if (j < downCount) { prevX[j] = nextX[j]; prevY[j] = nextY[j]; }
            }
        }
        return rc;
    }

    static void touchTick(OSObject *owner, IOTimerEventSource *source) {
        PlanckHidInput *self = OSDynamicCast(PlanckHidInput, owner);
        if (!self || !source) return;
        if (!self->cachedDriver) {
            source->setTimeoutMS(100);
            return;
        }
        if (!self->touchInited) {
            self->touchInited = true;
            self->touchReady = planck_touch::init();
        }
        if (!self->btnInited) {
            self->btnInited = true;
            self->btnReady = planck_spmi::init();
        }
        if (!self->touchReady && !self->btnReady) {
            return;
        }
        if (self->btnReady && ((self->btnPollDiv++ % 3u) == 0u)) {
            uint8_t raw = planck_spmi::poll_mask();
            if (raw == self->btnRawPrev) {
                if (self->btnStable < 2u) self->btnStable++;
            } else {
                self->btnRawPrev = raw;
                self->btnStable = 1u;
            }
            if (self->btnStable >= 2u && raw != self->hwBtnMask) {
                self->hwBtnMask = raw;
                if (raw != 0u) self->unlockDone = true;
                uint8_t rep[2] = { 2u, static_cast<uint8_t>(self->homeBit | self->hwBtnMask) };
                IOReturn brc = self->sendBytes(rep, sizeof(rep));
                self->btnEvCount++;
                if (self->btnEvCount <= 40u || (self->btnEvCount % 20u) == 0u) {
                    printf("PlanckBtn: ev #%u mask=0x%x (pwr=%u vol+=%u vol-=%u) rc=0x%x\n",
                           self->btnEvCount, raw, (raw >> 1) & 1u, (raw >> 2) & 1u, (raw >> 3) & 1u,
                           (unsigned)brc);
                }
            }
        }
        if (!self->touchReady) {
            source->setTimeoutMS(16);
            return;
        }
        planck_touch::g_poll_count++;
        if ((planck_touch::g_poll_count % 1500u) == 0u && planck_touch::g_stat_prints < 12u) {
            planck_touch::g_stat_prints++;
            printf("PlanckTouch: stat polls=%u ints=%u raw=%u evs=%u g125=%u ios=0x%x\n",
                   planck_touch::g_poll_count, planck_touch::g_int_count, planck_touch::g_raw_count,
                   planck_touch::g_ev_count, planck_touch::rd32(planck_touch::g_gpio125 + 4) & 1u,
                   planck_touch::rd32(planck_touch::g_se + planck_touch::kGeniIos));
        }
        for (int burst = 0; burst < 4 && planck_touch::int_asserted(); ++burst) {
            uint8_t n = 0;
            int ids[PLANCK_TOUCH_FINGERS];
            uint16_t xs[PLANCK_TOUCH_FINGERS], ys[PLANCK_TOUCH_FINGERS];
            if (planck_touch::poll_frame(&n, ids, xs, ys)) {
                if (!planck_edge::g_trace_real) {
                    planck_edge::g_trace_real = 1;
                    dumpDriverState(self->cachedDriver);
                }
                if (n > 0) self->unlockDone = true; // Real user touch cancels synthetic unlock
                IOReturn rc = self->sendMultiTouch(n, ids, xs, ys);
                planck_touch::g_ev_count++;
                if (planck_touch::g_ev_count <= 6 || (planck_touch::g_ev_count % 200) == 0) {
                    printf("PlanckTouch: ev #%u n=%u f0=(id=%d x=%u y=%u) rc=0x%x edge=%u/%u swap=%u\n",
                           planck_touch::g_ev_count, n, n ? ids[0] : -1,
                           n ? xs[0] : 0u, n ? ys[0] : 0u, (unsigned)rc,
                           planck_edge::g_contacts_edge, planck_edge::g_contacts_begun,
                           native_legacy_swap_validation_calls);
                }
            }
        }
        source->setTimeoutMS(8);
    }

    static void tick(OSObject *owner, IOTimerEventSource *source) {
        PlanckHidInput *self = OSDynamicCast(PlanckHidInput, owner);
        if (!self || !source) return;

        if (!self->cachedDriver) {
            IORegistryEntry *drv = findEventDriver(self, 4);
            if (!drv) {
                source->setTimeoutMS(250);
                return;
            }
            self->cachedDriver = drv;
            publishDigitizer(drv, self);
            planck_edge::install(drv);
            printf("PlanckHID: IOHIDEventDriver attached (%p), digitizer+edge ready!\n", drv);
        } else if (!hasDigitizerPair(self->cachedDriver)) {
            publishDigitizer(self->cachedDriver, self);
            printf("PlanckHID: re-published digitizer usage pair on %p\n", self->cachedDriver);
        }

        if (!self->unlockEnabled || self->unlockDone) {
            source->setTimeoutMS(2000);
            return;
        }

        const uint32_t ret = native_legacy_retirement_calls;
        if (self->phase == 0) {
            // Wait until Lock Screen has started rendering (past Apple logo frames 0..3 + PosterBoard #4).
            if (ret < 5) {
                source->setTimeoutMS(500);
                return;
            }
            if (self->readySinceTicks == 0) {
                self->lastObservedRetire = ret;
                self->readySinceTicks = 1;
                self->stableTicks = 0;
                printf("PlanckHID: Lock Screen detected (retire=%u), waiting to settle...\n", ret);
                source->setTimeoutMS(500);
                return;
            }
            self->readySinceTicks++;
            if (ret != self->lastObservedRetire) {
                self->lastObservedRetire = ret;
                self->stableTicks = 0;
            } else {
                self->stableTicks++;
            }
            // Start after 3s of no new frames (6 x 500ms) or 8s max (16 x 500ms) since retire >= 5.
            if (self->stableTicks < 6 && self->readySinceTicks < 16) {
                source->setTimeoutMS(500);
                return;
            }
            self->cycleNum++;
            self->cycleStartRetire = ret;
            self->phase = 1;
            source->setTimeoutMS(50);
            return;
        }

        if (self->phase == 1) {
            self->homeBit = 1u;
            const uint8_t down[2] = { 2, static_cast<uint8_t>(self->homeBit | self->hwBtnMask) };
            self->lastHomeDown = self->sendBytes(down, sizeof(down));
            self->phase = 2;
            source->setTimeoutMS(100);
            return;
        }

        if (self->phase == 2) {
            self->homeBit = 0u;
            const uint8_t up[2] = { 2, static_cast<uint8_t>(self->homeBit | self->hwBtnMask) };
            self->lastHomeUp = self->sendBytes(up, sizeof(up));
            self->swipeStep = 0;
            self->lastSwipeRc = kIOReturnSuccess;
            self->phase = 3;
            source->setTimeoutMS(400);
            return;
        }

        if (self->phase == 3) {
            // 21 samples x 20ms from bottom edge (y=32500) upward to y=6500 along center x=16384.
            const uint16_t y = static_cast<uint16_t>(32500u - self->swipeStep * 1300u);
            IOReturn rc = self->sendSingleTouch(true, 16384u, y);
            if (rc != kIOReturnSuccess) self->lastSwipeRc = rc;
            self->swipeStep++;
            if (self->swipeStep < 21) {
                source->setTimeoutMS(20);
            } else {
                self->phase = 4;
                source->setTimeoutMS(20);
            }
            return;
        }

        if (self->phase == 4) {
            IOReturn rc = self->sendSingleTouch(false, 16384u, 6500u);
            if (rc != kIOReturnSuccess) self->lastSwipeRc = rc;
            printf("PlanckHID: unlock cycle #%u sent (home=0x%x/0x%x swipe=0x%x edge=%u/%u retire=%u)\n",
                   self->cycleNum, (unsigned)self->lastHomeDown, (unsigned)self->lastHomeUp,
                   (unsigned)self->lastSwipeRc, planck_edge::g_contacts_edge, planck_edge::g_contacts_begun, ret);
            self->phase = 5;
            source->setTimeoutMS(5000);
            return;
        }

        // Phase 5: verify frame delta 5s after gesture.
        const uint32_t delta = (ret >= self->cycleStartRetire) ? (ret - self->cycleStartRetire) : 0u;
        printf("PlanckHID: cycle #%u result delta=%u frames (retire=%u->%u)\n",
               self->cycleNum, delta, self->cycleStartRetire, ret);
        if (delta >= 8 || self->cycleNum >= 6) {
            self->unlockDone = true;
            printf("PlanckHID: auto-unlock finished (cycles=%u, retire=%u)\n", self->cycleNum, ret);
            source->setTimeoutMS(2000);
            return;
        }
        self->cycleNum++;
        self->cycleStartRetire = ret;
        self->phase = 1;
        source->setTimeoutMS(2000);
    }

public:
    bool init(OSDictionary *properties = nullptr) override {
        return IOHIDDevice::init(properties);
    }
    bool start(IOService *provider) override {
        unsigned en = 1;
        PE_parse_boot_argn("planck-unlock", &en, sizeof(en));
        unlockEnabled = (en != 0);
        setProperty("HIDDefaultBehavior", kOSBooleanTrue);
        setProperty("Built-In", kOSBooleanTrue);
        setProperty("DisplayIntegrated", kOSBooleanTrue);
        setProperty("DigitizerCollectionDispatch", kOSBooleanTrue);
        setProperty("Transport", "Virtual");
        setProperty("Product", "Planck Virtual HID");
        if (!IOHIDDevice::start(provider)) return false;
        inputLoop = IOWorkLoop::workLoop();
        if (inputLoop) {
            timer = IOTimerEventSource::timerEventSource(this, &PlanckHidInput::tick);
            if (timer && inputLoop->addEventSource(timer) == kIOReturnSuccess) {
                timer->setTimeoutMS(250);
            } else {
                OSSafeReleaseNULL(timer);
            }
            touchTimer = IOTimerEventSource::timerEventSource(this, &PlanckHidInput::touchTick);
            if (touchTimer && inputLoop->addEventSource(touchTimer) == kIOReturnSuccess) {
                touchTimer->setTimeoutMS(500);
            } else {
                OSSafeReleaseNULL(touchTimer);
            }
        }
        return true;
    }
    OSString *newTransportString() const override {
        return OSString::withCString("Virtual");
    }
    OSString *newProductString() const override {
        return OSString::withCString("Planck Virtual HID");
    }
    IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override {
        if (!descriptor) return kIOReturnBadArgument;
        IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::withBytes(
            kPlanckHidReportDescriptor, sizeof(kPlanckHidReportDescriptor), kIODirectionNone);
        if (!buf) return kIOReturnNoMemory;
        *descriptor = buf;
        return kIOReturnSuccess;
    }
};

OSDefineMetaClassAndStructors(PlanckHidInput, IOHIDDevice)

// SDM850 (HUAWEI MateBook E 2019 / planck) Embedded Controller battery driver:
// QUPv3 SE7 (i2c7 @ 0x0089C000), TLMM SOUTH GPIO 93/94 (func 3 = qup7), EC @ 0x76.
// Protocol from New-Wheat/Linux-for-HUAWEI-MateBook-E-2019 (huawei-planck-ec.c & huawei-planck-battery.c):
//   read_common(cmd): SMBus write [0x21, cmd], then read block from reg [0x21].
//   0x80 (26B): design_cap@4, design_volt@6, volt_now@16, curr_now@18(s16), full_cap@20, cap_now@22, cycles@24
//   0xdd (1B):  state (bit0=discharging, bit1=charging)
//   0xdb (1B):  online (bit0=ac_online, bit1=bat_present)
namespace planck_ec {
static constexpr uint8_t kEcAddr = 0x76;
static constexpr uint8_t kRegCommon = 0x21;
static uintptr_t g_se7 = 0;
static bool g_ec_ready = false;

static void se7_cancel(void) {
    using namespace planck_touch;
    wr32(g_se7 + kGeniTxWm, 0u);
    wr32(g_se7 + kGeniMCmdCtrl, 4u);
    uint64_t dl = now_ticks() + (tick_freq() * 10ULL) / 1000ULL;
    while (now_ticks() < dl) {
        uint32_t st = rd32(g_se7 + kGeniMIrqStatus);
        if (st & (kMIrqCancel | kMIrqDone)) { wr32(g_se7 + kGeniMIrqClear, st); return; }
        __asm__ volatile("yield");
    }
    wr32(g_se7 + kGeniMCmdCtrl, 2u);
    dl = now_ticks() + (tick_freq() * 10ULL) / 1000ULL;
    while (now_ticks() < dl) {
        uint32_t st = rd32(g_se7 + kGeniMIrqStatus);
        if (st & kMIrqAbort) { wr32(g_se7 + kGeniMIrqClear, st); return; }
        __asm__ volatile("yield");
    }
    wr32(g_se7 + kGeniMIrqClear, 0xffffffffu);
}

static int se7_tx(uint8_t addr, const uint8_t *buf, uint32_t len, bool stretch) {
    using namespace planck_touch;
    wr32(g_se7 + kGeniMIrqClear, 0xffffffffu);
    wr32(g_se7 + kI2cTxLen, len);
    uint32_t m_param = (static_cast<uint32_t>(addr & 0x7fu) << 9) | (stretch ? 4u : 0u);
    wr32(g_se7 + kGeniMCmd0, (1u << 27) | m_param);
    uint32_t sent = 0;
    uint64_t dl = now_ticks() + (tick_freq() * 30ULL) / 1000ULL;
    while (now_ticks() < dl) {
        while (sent < len && (rd32(g_se7 + kGeniTxFifoStat) & 0xfffffffu) < 12u) {
            uint32_t w = 0;
            for (uint32_t p = 0; p < 4 && sent < len; ++p) w |= static_cast<uint32_t>(buf[sent++]) << (p * 8);
            wr32(g_se7 + kGeniTxFifo, w);
        }
        uint32_t st = rd32(g_se7 + kGeniMIrqStatus);
        if (st) wr32(g_se7 + kGeniMIrqClear, st);
        if (st & kMIrqErrMask) { se7_cancel(); return -static_cast<int>(st); }
        if (st & kMIrqDone) return 0;
        __asm__ volatile("yield");
    }
    se7_cancel();
    return -1;
}

static int se7_rx(uint8_t addr, uint8_t *out, uint32_t len) {
    using namespace planck_touch;
    wr32(g_se7 + kGeniMIrqClear, 0xffffffffu);
    wr32(g_se7 + kI2cRxLen, len);
    uint32_t m_param = static_cast<uint32_t>(addr & 0x7fu) << 9;
    wr32(g_se7 + kGeniMCmd0, (2u << 27) | m_param);
    uint32_t got = 0;
    uint64_t dl = now_ticks() + (tick_freq() * 60ULL) / 1000ULL;
    while (now_ticks() < dl) {
        uint32_t rxc = rd32(g_se7 + kGeniRxFifoStat) & 0x1ffffffu;
        if (rxc > 16u) rxc = 16u;
        while (rxc--) {
            uint32_t w = rd32(g_se7 + kGeniRxFifo);
            for (uint32_t p = 0; p < 4 && got < len; ++p) { out[got++] = static_cast<uint8_t>(w & 0xffu); w >>= 8; }
        }
        uint32_t st = rd32(g_se7 + kGeniMIrqStatus);
        if (st) wr32(g_se7 + kGeniMIrqClear, st);
        if (st & kMIrqErrMask) { se7_cancel(); return -static_cast<int>(st); }
        if (st & kMIrqDone) {
            rxc = rd32(g_se7 + kGeniRxFifoStat) & 0x1ffffffu;
            if (rxc > 16u) rxc = 16u;
            while (rxc--) {
                uint32_t w = rd32(g_se7 + kGeniRxFifo);
                for (uint32_t p = 0; p < 4 && got < len; ++p) { out[got++] = static_cast<uint8_t>(w & 0xffu); w >>= 8; }
            }
            return (got == len) ? 0 : -2;
        }
        __asm__ volatile("yield");
    }
    se7_cancel();
    return -1;
}

static int read_common(uint8_t cmd, uint8_t *out, uint32_t len) {
    if (!g_ec_ready) return -1;
    IOSleep(15); // EC requires ~13ms spacing between SMBus transfers to avoid NACK
    uint8_t req[2] = { kRegCommon, cmd };
    int rc = se7_tx(kEcAddr, req, 2, false);
    if (rc != 0) return rc;
    uint8_t reg = kRegCommon;
    rc = se7_tx(kEcAddr, &reg, 1, true);
    if (rc != 0) return rc;
    return se7_rx(kEcAddr, out, len);
}

static bool init(void) {
    using namespace planck_touch;
    uintptr_t gcc_vote = ml_io_map(0x00152000ul, 0x1000);
    uintptr_t gcc_s7   = ml_io_map(0x00117000ul, 0x1000);
    if (!gcc_vote || !gcc_s7) return false;
    uint32_t vote0 = rd32(gcc_vote + 0x00cu);
    uint32_t need = (1u << 6) | (1u << 7) | (1u << 17); // WRAP0 M_AHB, S_AHB, S7
    if ((vote0 & need) != need) {
        wr32(gcc_vote + 0x00cu, vote0 | need);
        spin_us(1000);
    }
    uint32_t s7_halt = rd32(gcc_s7 + 0x880u);
    if (s7_halt & 0x80000000u) {
        printf("PlanckBat: GCC S7 clock halted (vote=0x%x halt=0x%x)\n", rd32(gcc_vote + 0x00cu), s7_halt);
        return false;
    }
    // TLMM SOUTH (0x03D00000): GPIO 93/94 func 3 = qup7
    uintptr_t gpio93 = ml_io_map(0x03D5D000ul, 0x1000);
    uintptr_t gpio94 = ml_io_map(0x03D5E000ul, 0x1000);
    if (!gpio93 || !gpio94) return false;
    uint32_t c93 = rd32(gpio93), c94 = rd32(gpio94);
    if (((c93 >> 2) & 0xfu) != 3u) wr32(gpio93, (3u << 2) | 0u);
    if (((c94 >> 2) & 0xfu) != 3u) wr32(gpio94, (3u << 2) | 0u);

    g_se7 = ml_io_map(0x0089C000ul, 0x4000);
    if (!g_se7) return false;
    uint32_t fw = rd32(g_se7 + kGeniFwRevRo);
    uint32_t proto = (fw >> 8) & 0xffu;
    uint32_t ios = rd32(g_se7 + kGeniIos);
    uint32_t clk_cfg = rd32(g_se7 + kGeniSerMClkCfg);
    uint32_t scl = rd32(g_se7 + kI2cSclCounters);
    printf("PlanckBat: SE7 vote=0x%x s7_halt=0x%x fw=0x%x proto=%u ios=0x%x clk=0x%x scl=0x%x\n",
           rd32(gcc_vote + 0x00cu), s7_halt, fw, proto, ios, clk_cfg, scl);
    if (proto != 3u) return false;

    if (rd32(g_se7 + kGeniStatus) & 1u) se7_cancel();
    wr32(g_se7 + kGeniGsiEvEn, 0u);
    wr32(g_se7 + kGeniIrqEn, 0u);
    wr32(g_se7 + kGeniDmaModeEn, 0u);
    wr32(g_se7 + kGeniCgcCtrl, rd32(g_se7 + kGeniCgcCtrl) | 0x7fu);
    wr32(g_se7 + kGeniOutputCtrl, 0x7fu);
    wr32(g_se7 + kGeniForceDefault, 1u);
    wr32(g_se7 + kGeniTxPack0, 0x0007f8feu);
    wr32(g_se7 + kGeniTxPack1, 0x000ffefeu);
    wr32(g_se7 + kGeniRxPack0, 0x0007f8feu);
    wr32(g_se7 + kGeniRxPack1, 0x000ffefeu);
    wr32(g_se7 + kGeniByteGran, 0u);
    wr32(g_se7 + kGeniRxWm, 1u);
    wr32(g_se7 + kGeniRxRfrWm, 15u);
    if ((clk_cfg & 1u) == 0u || scl == 0u) {
        wr32(g_se7 + kGeniClkSel, 0u);
        wr32(g_se7 + kGeniSerMClkCfg, (4u << 4) | 1u);
        wr32(g_se7 + kI2cSclCounters, (5u << 20) | (11u << 10) | 22u);
    }
    wr32(g_se7 + kGeniMIrqClear, 0xffffffffu);
    wr32(g_se7 + kGeniMIrqEn, 0x4c007e3fu);
    g_ec_ready = true;
    return true;
}

struct BatSample {
    uint16_t design_cap, design_volt, volt_now, full_cap, cap_now, cycles;
    int16_t curr_now;
    uint8_t state, online;
    uint32_t pct;
    bool ac_online, charging, full, installed;
};

static inline uint16_t le16(const uint8_t *p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }

static bool sample(BatSample *out) {
    uint8_t raw[26];
    uint8_t st = 0, on = 0;
    int rc0 = read_common(0x80u, raw, sizeof(raw));
    if (rc0 != 0) {
        printf("PlanckBat: EC cmd 0x80 failed rc=%d\n", rc0);
        return false;
    }
    int rc1 = read_common(0xddu, &st, 1);
    int rc2 = read_common(0xdbu, &on, 1);
    if (rc1 != 0 || rc2 != 0) {
        printf("PlanckBat: EC state/online failed rc1=%d rc2=%d\n", rc1, rc2);
        return false;
    }
    out->design_cap  = le16(raw + 4);
    out->design_volt = le16(raw + 6);
    out->volt_now    = le16(raw + 16);
    out->curr_now    = static_cast<int16_t>(le16(raw + 18));
    out->full_cap    = le16(raw + 20);
    out->cap_now     = le16(raw + 22);
    out->cycles      = le16(raw + 24);
    out->state       = st;
    out->online      = on;
    uint32_t denom = out->full_cap ? out->full_cap : (out->design_cap ? out->design_cap : 1u);
    uint32_t pct = (static_cast<uint32_t>(out->cap_now) * 100u) / denom;
    if (pct > 100u) pct = 100u;
    if (pct == 0u && out->volt_now > 3000u) pct = 1u;
    out->pct       = pct;
    out->ac_online = (on & 0x01u) != 0;
    out->installed = (on & 0x02u) != 0 || out->volt_now > 3000u;
    out->full      = (out->cap_now >= denom && denom > 0) || pct >= 100u;
    out->charging  = ((st & 0x02u) != 0) && !out->full;
    return true;
}
} // namespace planck_ec

namespace planck_osm {
static inline uint32_t rd32(uintptr_t a) {
    uint32_t v = *reinterpret_cast<const volatile uint32_t *>(a);
    __asm__ volatile("dmb ld" ::: "memory");
    return v;
}
static inline void wr32(uintptr_t a, uint32_t v) {
    __asm__ volatile("dmb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(a) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}
static void boost_domain(unsigned dom, uint64_t phys) {
    uintptr_t base = static_cast<uintptr_t>(ml_io_map(static_cast<vm_offset_t>(phys), 0x1400u));
    if (!base) {
        printf("PlanckOSM[%u]: ml_io_map(0x%llx) failed\n", dom, (unsigned long long)phys);
        return;
    }
    uint32_t en = rd32(base + 0x000u);
    if ((en & 1u) == 0u) {
        printf("PlanckOSM[%u]: disabled (en=0x%x)\n", dom, en);
        return;
    }
    uint32_t cur_idx = rd32(base + 0x920u) & 0xffu;

    uint32_t lut_khz[40] = {};
    uint32_t prev_khz = 0;
    uint32_t entries = 0;
    uint32_t best_idx = cur_idx, best_khz = 0;
    uint32_t all_idx = cur_idx, all_khz = 0;
    for (uint32_t i = 0; i < 40u; ++i) {
        uint32_t data = rd32(base + 0x110u + i * 32u);
        uint32_t src = (data >> 30) & 3u;
        uint32_t lval = data & 0xffu;
        uint32_t core_cnt = (data >> 16) & 7u;
        uint32_t khz = src ? (lval * 19200u) : 300000u;
        if (i > 0 && khz == prev_khz) break;
        lut_khz[i] = khz;
        entries = i + 1u;
        if (khz > best_khz) {
            best_khz = khz;
            best_idx = i;
        }
        if (core_cnt != 1u && khz > all_khz) {
            all_khz = khz;
            all_idx = i;
        }
        prev_khz = khz;
    }
    uint32_t cur_mhz = (cur_idx < entries) ? (lut_khz[cur_idx] / 1000u) : 0u;
    if (entries > 0 && best_idx != cur_idx) {
        wr32(base + 0x920u, best_idx);
        IOSleep(5);
    }
    uint32_t after_idx = rd32(base + 0x920u) & 0xffu;
    uint32_t now_mhz = (after_idx < entries) ? (lut_khz[after_idx] / 1000u) : 0u;
    printf("PlanckOSM[%u]: en=0x%x n=%u before=idx%u(%uMHz) set=idx%u(%uMHz all=idx%u/%uMHz) after=idx%u(%uMHz)\n",
           dom, en, entries, cur_idx, cur_mhz, best_idx, best_khz / 1000u, all_idx, all_khz / 1000u, after_idx, now_mhz);
}
static void boost_all() {
    uint32_t en = 1;
    PE_parse_boot_argn("planck-osm", &en, sizeof(en));
    if (!en) return;
    boost_domain(0, 0x17d43000ull); // LITTLE cluster (CPU 0-3, Cortex-A55)
    boost_domain(1, 0x17d45800ull); // BIG cluster (CPU 4-7, Cortex-A75)
}
} // namespace planck_osm

class PlanckBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(PlanckBattery)
    uint32_t lastPct = 999u;
    bool lastAc = false;
    bool lastChg = false;
    uint32_t pollLogs = 0;

public:
    void applySample(const planck_ec::BatSample &s, bool fromEc) {
        setBatteryInstalled(s.installed);
        setExternalConnected(s.ac_online);
        setExternalChargeCapable(s.ac_online);
        setIsCharging(s.charging);
        setCurrentCapacity(s.pct);
        setMaxCapacity(100u);
        setVoltage(s.volt_now);
        setAmperage(s.curr_now);
        setCycleCount(s.cycles);
        setAtWarnLevel(s.pct <= 20u);
        setAtCriticalLevel(s.pct <= 5u);
        setTimeRemaining(s.charging ? 60 : (s.pct * 4));
        setProperty("FullyCharged", s.full ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("AppleRawCurrentCapacity", static_cast<unsigned long long>(s.cap_now), 32);
        setProperty("AppleRawMaxCapacity", static_cast<unsigned long long>(s.full_cap), 32);
        setProperty("DesignCapacity", static_cast<unsigned long long>(s.design_cap), 32);
        setProperty("InstantAmperage", static_cast<unsigned long long>(static_cast<int64_t>(s.curr_now)), 32);
        setProperty("Temperature", static_cast<unsigned long long>(2980u), 32);
        setProperty("NominalChargeCapacity", static_cast<unsigned long long>(s.full_cap), 32);
        setProperty("BatteryInstalled", s.installed ? kOSBooleanTrue : kOSBooleanFalse);
        updateStatus();
        if (pollLogs < 6u || s.pct != lastPct || s.ac_online != lastAc || s.charging != lastChg) {
            pollLogs++;
            lastPct = s.pct;
            lastAc = s.ac_online;
            lastChg = s.charging;
            printf("PlanckBat: %s pct=%u%% (%u/%umAh des=%u) V=%umV I=%dmA cyc=%u st=0x%x on=0x%x ac=%u chg=%u full=%u\n",
                   fromEc ? "EC" : "FALLBACK", s.pct, s.cap_now, s.full_cap, s.design_cap,
                   s.volt_now, (int)s.curr_now, s.cycles, s.state, s.online,
                   s.ac_online ? 1u : 0u, s.charging ? 1u : 0u, s.full ? 1u : 0u);
        }
    }

    static void pollWorker(void *arg, wait_result_t) {
        PlanckBattery *self = static_cast<PlanckBattery *>(arg);
        planck_osm::boost_all();
        bool ecOk = planck_ec::init();
        planck_ec::BatSample s;
        if (ecOk && planck_ec::sample(&s)) {
            self->applySample(s, true);
        } else {
            // Graceful fallback so status bar battery icon still works if EC NACKs
            memset(&s, 0, sizeof(s));
            s.design_cap = 4740; s.design_volt = 7640; s.volt_now = 7800;
            s.full_cap = 4500; s.cap_now = 3600; s.cycles = 1;
            s.pct = 80; s.installed = true; s.ac_online = true; s.charging = false; s.full = false;
            self->applySample(s, false);
        }
        extern void planck_gpu_probe_boot(void) __asm__("_planck_gpu_probe_boot");
        planck_gpu_probe_boot();
        for (;;) {
            IOSleep(10000);
            if (!ecOk) continue;
            if (planck_ec::sample(&s)) {
                self->applySample(s, true);
            }
        }
    }
};

OSDefineMetaClassAndStructors(PlanckBattery, IOPMPowerSource)

extern "C" void planck_hid_input_probe(void) {
    static bool done = false;
    if (done) return;
    done = true;
    OSDictionary *match = IOService::serviceMatching("IOHIDResource");
    IOService *resource = match ? IOService::waitForMatchingService(match, 5000000000ULL) : nullptr;
    OSSafeReleaseNULL(match);
    if (!resource) {
        printf("PlanckHID: IOHIDResource not found\n");
        return;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { OSSafeReleaseNULL(resource); return; }
    planck_hid_static_init();
    int meta_rc = OSMetaClass::postModLoad(handle);
    if (meta_rc) {
        printf("PlanckHID: postModLoad failed (%d)\n", meta_rc);
        OSSafeReleaseNULL(resource);
        return;
    }
    // Publish PlanckBattery (IOPMPowerSource backed by real Huawei EC on i2c7 @ 0x76)
    if (IOService *resRoot = IOService::getResourceService()) {
        PlanckBattery *bat = new PlanckBattery;
        if (bat && bat->init() && bat->attach(resRoot)) {
            bat->setName("PlanckBattery");
            planck_ec::BatSample initS;
            memset(&initS, 0, sizeof(initS));
            initS.design_cap = 4740; initS.design_volt = 7640; initS.volt_now = 7800;
            initS.full_cap = 4500; initS.cap_now = 3600; initS.cycles = 1;
            initS.pct = 80; initS.installed = true; initS.ac_online = true;
            bat->applySample(initS, false);
            bat->registerService();
            thread_t bthr = nullptr;
            if (kernel_thread_start(&PlanckBattery::pollWorker, bat, &bthr) == KERN_SUCCESS) {
                thread_deallocate(bthr);
            }
        } else if (bat) {
            bat->release();
        }
    }
    IOService *dev = new PlanckHidInput;
    bool ok = dev && dev->metaCast("IOHIDDevice") && dev->init() && dev->attach(resource) && dev->start(resource);
    if (ok) {
        printf("PlanckHID: PlanckHidInput (Kbd+Consumer+Digitizer) published under IOHIDResource!\n");
    } else {
        printf("PlanckHID: PlanckHidInput publish failed (dev=%p)\n", dev);
        if (dev) { dev->detach(resource); dev->release(); }
    }
    OSSafeReleaseNULL(resource);
}
''')

hid_cmd, hid_args, hi_i = [], r_pmgr['arguments'], 0
hid_obj = OUT / 'PlanckHidInput.o'
while hi_i < len(hid_args):
    v = hid_args[hi_i]
    if v == r_pmgr['file']:
        hid_cmd.append(str(hid_cpp))
    elif v == '-o':
        hid_cmd += ['-o', str(hid_obj)]
        hi_i += 1
    elif v == '-Xclang' and hi_i + 1 < len(hid_args) and hid_args[hi_i + 1].startswith('-W'):
        hi_i += 1
    elif not v.startswith('-W'):
        hid_cmd.append(v)
    hi_i += 1
hid_cmd += ['-Wall', '-Wextra', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier',
            '-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
            '-mgeneral-regs-only', '-I', str(OUT), '-I', str(ROOT / '.cache/xnu-work/osfmk')]
run(hid_cmd, cwd=r_pmgr['directory'])

hid_raw = hid_obj.read_bytes()
hid_img = macho(hid_raw)
hid_st = next(p for c, p, _ in hid_img['commands'] if c == 2)
hsy, hcount, hstrings, _ = struct.unpack_from('<4I', hid_raw, hid_st + 8)
hsymbols = []
for idx in range(hcount):
    ix, kind, section, _, va = struct.unpack_from('<IBBHQ', hid_raw, hsy + idx * 16)
    hsymbols.append((hid_raw[hstrings + ix:hid_raw.index(b'\0', hstrings + ix)].decode(), va, kind))
hvtable = next(va for name, va, _ in hsymbols if name == '__ZTV14PlanckHidInput')
hrelocs = {}
for seg in hid_img['segments']:
    for sec in seg['sections']:
        if sec['va'] <= hvtable < sec['va'] + sec['size']:
            ro, rc_cnt = struct.unpack_from('<2I', hid_raw, sec['command_offset'] + 56)
            for idx in range(rc_cnt):
                off, bits = struct.unpack_from('<2I', hid_raw, ro + idx * 8)
                if bits >> 27 & 1 and bits >> 28 == 0 and bits >> 25 & 3 == 3:
                    hrelocs[sec['va'] + off] = hsymbols[bits & 0xffffff][0]
hentries = [hrelocs.get(hvtable + 16 + idx * 8) for idx in range(207)]
require(all(hentries) and hvtable + 16 + 207 * 8 not in hrelocs, 'Exact 207-entry PlanckHidInput vtable')
bindings.update({
    '__ZN11IOHIDDeviceC2EPK11OSMetaClass': 0xfffffff004ad94f8,
    '__ZN11IOHIDDeviceD2Ev': 0xfffffff004ad9518,
    '__ZN11IOHIDDevice10gMetaClassE': 0xfffffff006ae6fa0,
    '__ZTV11IOHIDDevice': hid_vptr - 16,
    '__ZN11IOHIDDevice4initEP12OSDictionary': hid_methods[14],
    '__ZN11IOHIDDevice5startEP9IOService': hid_methods[86],
})
for idx, name in enumerate(hentries):
    if '11IOHIDDevice' in name:
        bindings[name] = hid_methods[idx]
hid_late = OUT / 'PlanckHidInput.late.o'

asm = OUT / 'original-bindings.S'
asm.write_text(''.join(f'.globl {name}\n.set {name}, {va:#x}\n' for name, va in sorted(bindings.items())))
sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', asm, '-o', OUT / 'original-bindings.o'])

objcopy = find_llvm_objcopy()
late = OUT / 'NativeLegacyDisplay.late.o'
run([objcopy, '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_NativeLegacyDisplay.cpp', obj, late])
pmgr_late = OUT / 'PlanckPlatformPower.late.o'
run([objcopy, '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_PlanckPlatformPower.cpp', pmgr_obj, pmgr_late])
run([objcopy, '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_PlanckHidInput.cpp', hid_obj, hid_late])

# Build NativeGOPPresenter + NativeKeyStoreEvents (late-staged)
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeGOPPresenter'], text=True), end='')
gop = ROOT / 'build/native-gop-presenter'
gop_late = gop / 'NativeGOPPresenter.late.o'
run([objcopy, '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_NativeGOPPresenter.cpp', gop / 'NativeGOPPresenter.o', gop_late])

print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeKeyStoreEvents'], text=True), end='')
keyevents = ROOT / 'build/apple-key-store-state'
keyevents_late = keyevents / 'NativeKeyStoreEvents.late.o'
run([objcopy, '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_NativeKeyStoreEvents.cpp',
     keyevents / 'NativeKeyStoreEvents.o', keyevents_late])

# Write clean board-specific PlanckDisplayProbe.cpp (GopFramebuffer + AppleKeyStoreState lifecycle)
probe_cpp = OUT / 'PlanckDisplayProbe.cpp'
probe_cpp.write_text(r'''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Planck (MateBook E 2019) GOP display + AppleKeyStoreState lifecycle driver.
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSData.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <sys/proc.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <machine/machine_routines.h>

extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void native_legacy_display_static_init(void) __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" void native_gop_presenter_static_init(void) __asm__("__GLOBAL__sub_I_NativeGOPPresenter.cpp");
extern "C" IOService *native_gop_presenter_create(void);
extern "C" bool native_gop_gpu_offer(IOService *, void *, IOMemoryDescriptor *, uint64_t, uint32_t, uint32_t, uint32_t);
extern "C" void native_gop_presenter_set_source(IOService *, IOService *);
extern "C" void native_keyevents_static_init(void) __asm__("__GLOBAL__sub_I_NativeKeyStoreEvents.cpp");
extern "C" IOService *native_keyevents_allocate(void);

static IOService *pendingLegacyDisplay;
static IOService *activeLegacyDisplay;
static IOService *activeGOPNub;
static IOService *gpuHandoffPresenter;
static IORegistryEntry *unitScaleChosen;
static bool unitScaleAdded, unitRotationAdded;

static void finishUnitScalePolicy(bool keep) {
    if (unitScaleChosen && !keep) {
        if (unitScaleAdded) unitScaleChosen->removeProperty("display-scale");
        if (unitRotationAdded) unitScaleChosen->removeProperty("display-rotation");
    }
    OSSafeReleaseNULL(unitScaleChosen);
    unitScaleAdded = false;
    unitRotationAdded = false;
}

static bool publishOrMatchWord(IORegistryEntry *entry, const char *key, uint32_t value, bool &added) {
    OSObject *previous = entry->getProperty(key);
    if (previous) {
        OSData *data = OSDynamicCast(OSData, previous);
        uint32_t word = 0;
        if (!data || data->getLength() != sizeof(word)) return false;
        memcpy(&word, data->getBytesNoCopy(), sizeof(word));
        return word == value;
    }
    OSData *data = OSData::withBytes(&value, sizeof(value));
    bool result = data && entry->setProperty(key, data);
    OSSafeReleaseNULL(data);
    added = result;
    return result;
}

extern "C" {
volatile uint32_t native_legacy_stage;
volatile int native_legacy_meta_status = -1;
volatile uint32_t native_legacy_init_result, native_legacy_start_result, native_legacy_probe_match;
volatile uint32_t native_legacy_parent_match, native_legacy_object_size, native_legacy_released;
volatile uint64_t native_legacy_object, native_legacy_nub, native_legacy_workloop;
volatile uint32_t native_legacy_guard_slot;
volatile uint64_t native_legacy_guard_object, native_legacy_guard_caller;
volatile int native_legacy_surface_status = -1;
volatile uint32_t native_legacy_surface_found;
volatile uint64_t native_legacy_video_base, native_legacy_video_bytes;
volatile uint64_t native_legacy_gop_map, native_legacy_gop_virtual, native_legacy_gop_physical, native_legacy_gop_bytes;
volatile uint32_t native_legacy_gop_width, native_legacy_gop_height;
volatile uint32_t native_legacy_registration_calls, native_legacy_properties_length;
volatile uint32_t native_legacy_dt_attached;
volatile int native_legacy_unit_scale_status = -1;
volatile uint32_t native_legacy_unit_scale_calls, native_legacy_chosen_scale, native_legacy_chosen_rotation;
volatile uint32_t native_legacy_pm_stage, native_legacy_pm_calls, native_legacy_pm_callbacks, native_legacy_pm_ordinal;
volatile int native_legacy_pm_status = -1;
volatile uint32_t native_legacy_swap_validation_calls, native_legacy_swap_validation_result, native_legacy_swap_validation_reason;
volatile uint64_t native_legacy_swap_request, native_legacy_swap_surface;
volatile uint32_t native_legacy_transfer_calls;
volatile int native_legacy_transfer_status = -1;
volatile uint64_t native_legacy_transfer_bytes, native_legacy_transfer_request;
volatile uint32_t native_legacy_retirement_calls, native_legacy_retired_generation, native_legacy_presented_generation, native_legacy_retired_frames;
volatile uint64_t native_legacy_retired_current, native_legacy_retired_pending;
volatile uint32_t native_legacy_client_calls, native_legacy_client_type;
volatile int native_legacy_client_pid, native_legacy_client_status = -1;
volatile uint64_t native_legacy_client_task, native_legacy_client_object;
volatile uint32_t native_legacy_frame_count;
volatile uint32_t native_legacy_gpu_fallbacks, native_legacy_gpu_last_status;
volatile uint64_t native_legacy_copy_n;
uint64_t *native_legacy_vsync_ring;
volatile uint32_t native_legacy_vsync_count;

extern kern_return_t OSKextLoadKextWithIdentifier(const char *);

bool native_legacy_prepare_scanout(void) { return true; }
void native_legacy_display_checkpoint(void) {
    IOLog("PlanckDisplay: stage=%u meta=%d init=%u surf=%d/%u probe=%u start=%u dt=%u scale=%d\n",
          native_legacy_stage, native_legacy_meta_status, native_legacy_init_result,
          native_legacy_surface_status, native_legacy_surface_found, native_legacy_probe_match,
          native_legacy_start_result, native_legacy_dt_attached, native_legacy_unit_scale_status);
}
void native_legacy_gop_mapping_checkpoint(void) {}
void native_legacy_client_checkpoint(void) {}
void native_legacy_pm_observed(unsigned stage, IOReturn status, unsigned long ordinal) {
    native_legacy_pm_stage = stage; native_legacy_pm_status = status;
    native_legacy_pm_ordinal = (uint32_t)ordinal;
    uint32_t n = native_legacy_pm_calls;
    native_legacy_pm_calls = n + 1;
    if (stage == 3) native_legacy_pm_callbacks = native_legacy_pm_callbacks + 1;
    if (n < 24) printf("PlanckDisplay: pm #%u stage=%u status=0x%x ord=%lu\n", n, stage, (unsigned)status, ordinal);
}
void native_legacy_surface_rejected(uint64_t w, uint64_t h, uint32_t fmt, uint32_t planes, uint64_t stride, uint64_t alloc, uint64_t mem) {
    static uint32_t rej_n = 0;
    uint32_t n = rej_n++;
    if (n < 16) printf("PlanckDisplay: surf REJ #%u %llux%llu fmt=0x%x planes=%u stride=%llu alloc=%llu mem=%llu\n",
                       n, w, h, fmt, planes, stride, alloc, mem);
}
void native_legacy_frame_observed(unsigned kind, uint64_t count, uint64_t minx, uint64_t miny, uint64_t maxx, uint64_t maxy) {
    uint32_t n = native_legacy_frame_count;
    native_legacy_frame_count = n + 1;
    if (n < 8) printf("planck-fb: frame %u kind %u: %llu lit (%llu,%llu)-(%llu,%llu)\n", n, kind, count, minx, miny, maxx, maxy);
}
void native_legacy_frame_colors_observed(const uint32_t *, const uint64_t *, uint64_t) {}
void native_legacy_swap_stage(unsigned) {}
void native_legacy_vsync_observed(unsigned kind, unsigned) {
    if (kind == 1 || kind == 2 || kind == 3) {
        native_legacy_vsync_count = native_legacy_vsync_count + 1;
    }
}
void vc_progress_set(boolean_t enable, uint32_t vc_delay);

volatile int planck_screen_muted = 0;

void native_legacy_swap_validation_observed(bool accepted, unsigned reason, const void *request, const void *surface) {
    uint32_t n = native_legacy_swap_validation_calls;
    native_legacy_swap_validation_calls = n + 1;
    native_legacy_swap_validation_result = accepted;
    native_legacy_swap_validation_reason = reason;
    native_legacy_swap_request = (uintptr_t)request;
    native_legacy_swap_surface = (uintptr_t)surface;
    if (accepted && !planck_screen_muted) {
        printf("PlanckDisplay: muting screen console for iPadOS (BOOTLOG stays active)!\n");
        vc_progress_set(FALSE, 0);
        planck_screen_muted = 1;
    }
    static uint32_t rej_logged = 0;
    if (n < 6 || (!accepted && rej_logged < 16)) {
        if (!accepted) rej_logged++;
        printf("PlanckDisplay: swap #%u acc=%u reason=%u surf=%llx\n",
               n, accepted ? 1u : 0u, reason, (uint64_t)(uintptr_t)surface);
    }
}
volatile uint64_t native_legacy_copy_ticks_total = 0;
volatile uint64_t native_legacy_copy_ticks_last = 0;
volatile uint64_t native_legacy_copy_ticks_max = 0;
void native_legacy_copy_timing_observed(uint64_t ticks, uint64_t) {
    native_legacy_copy_n = native_legacy_copy_n + 1;
    native_legacy_copy_ticks_total = native_legacy_copy_ticks_total + ticks;
    native_legacy_copy_ticks_last = ticks;
    if (ticks > native_legacy_copy_ticks_max) native_legacy_copy_ticks_max = ticks;
}
void native_legacy_transfer_observed(IOReturn status, const void *request, uint64_t bytes) {
    uint32_t n = native_legacy_transfer_calls;
    native_legacy_transfer_calls = n + 1;
    native_legacy_transfer_status = status;
    native_legacy_transfer_request = (uintptr_t)request;
    native_legacy_transfer_bytes = bytes;
    if (n < 6 || status != kIOReturnSuccess) {
        printf("PlanckDisplay: xfer #%u status=0x%x bytes=%llu\n", n, (unsigned)status, bytes);
    }
}
bool native_legacy_gpu_offer(void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height, uint32_t format) {
    return gpuHandoffPresenter && native_gop_gpu_offer(gpuHandoffPresenter, display, memory, stride, width, height, format);
}
void native_legacy_gpu_fallback_observed(int status) {
    native_legacy_gpu_last_status = (uint32_t)status;
    native_legacy_gpu_fallbacks = native_legacy_gpu_fallbacks + 1;
}
void native_legacy_retirement_observed(IOService *display) {
    const unsigned char *bytes = reinterpret_cast<const unsigned char *>(display);
    uint64_t current = 0, pending = 0; uint32_t completed = 0, presented = 0, frames = 0;
    memcpy(&current, bytes + 5472, 8); memcpy(&pending, bytes + 5480, 8);
    memcpy(&completed, bytes + 5820, 4); memcpy(&presented, bytes + 5824, 4); memcpy(&frames, bytes + 252, 4);
    native_legacy_retired_current = current; native_legacy_retired_pending = pending;
    native_legacy_retired_generation = completed; native_legacy_presented_generation = presented;
    native_legacy_retired_frames = frames;
    uint32_t n = native_legacy_retirement_calls;
    native_legacy_retirement_calls = n + 1;
    if (n < 6) {
        printf("PlanckDisplay: retire #%u comp=%u pres=%u frames=%u\n", n, completed, presented, frames);
    }
}
void native_legacy_registration_observed(IOService *) {
    native_legacy_registration_calls = native_legacy_registration_calls + 1;
}
void native_legacy_client_enter(task_t task, uint32_t type) {
    native_legacy_client_calls = native_legacy_client_calls + 1;
    native_legacy_client_task = (uintptr_t)task;
    native_legacy_client_type = type;
    native_legacy_client_pid = task ? proc_pid((proc_t)get_bsdtask_info(task)) : 0;
}
void native_legacy_client_observed(IOReturn status, IOUserClient *client) {
    native_legacy_client_status = status;
    native_legacy_client_object = (uintptr_t)client;
    if (native_legacy_client_calls <= 16) {
        const char *cls = client ? client->getMetaClass()->getClassName() : "null";
        printf("PlanckDisplay: client #%u pid=%d type=%u status=0x%x cls=%s\n",
               native_legacy_client_calls, native_legacy_client_pid, native_legacy_client_type,
               (unsigned)status, cls);
    }
}
bool native_legacy_gop_mapping_observed(IOService *object, IOMemoryMap *mapping, uint32_t width, uint32_t height) {
    if ((uintptr_t)object != native_legacy_object) panic("NativeLegacyDisplay: wrong mapping owner");
    native_legacy_gop_map = (uintptr_t)mapping;
    native_legacy_gop_virtual = mapping->getVirtualAddress();
    native_legacy_gop_physical = mapping->getPhysicalAddress();
    native_legacy_gop_bytes = mapping->getLength();
    native_legacy_gop_width = width;
    native_legacy_gop_height = height;
    unsigned enabled = 0; PE_parse_boot_argn("offline-legacy-unit-scale", &enabled, sizeof(enabled));
    if (!enabled) return true;
    native_legacy_unit_scale_calls = native_legacy_unit_scale_calls + 1;
    native_legacy_unit_scale_status = 1;
    unsigned phase = 0; PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
    PE_Video video = {};
    if (enabled < 1 || enabled > 3 || phase != 4 || unitScaleChosen || PE_current_console(&video) ||
        video.v_width != width || video.v_height != height || video.v_rotate ||
        mapping->getPhysicalAddress() != video.v_baseAddr) return false;
    unitScaleChosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!unitScaleChosen || !publishOrMatchWord(unitScaleChosen, "display-scale", enabled, unitScaleAdded) ||
        !publishOrMatchWord(unitScaleChosen, "display-rotation", video.v_rotate, unitRotationAdded)) {
        finishUnitScalePolicy(false); return false;
    }
    native_legacy_chosen_scale = enabled;
    native_legacy_chosen_rotation = video.v_rotate;
    native_legacy_unit_scale_status = 0;
    return true;
}
__attribute__((noreturn, noinline)) void native_legacy_backend_guard(unsigned slot, void *object, void *caller) {
    native_legacy_guard_slot = slot;
    native_legacy_guard_object = (uintptr_t)object;
    native_legacy_guard_caller = (uintptr_t)caller;
    panic("NativeLegacyDisplay: leaf=%u caller=%llx stage=%u PM=%u swap=%u/%u copy=%08x",
          slot, (uint64_t)(uintptr_t)caller, native_legacy_stage, native_legacy_pm_stage,
          native_legacy_swap_validation_result, native_legacy_swap_validation_reason,
          (unsigned)native_legacy_transfer_status);
}

// Optional GPU/DPU weak_import hooks not defined by Adreno630
volatile uint32_t native_ufs_dpu_state = 0;
uint32_t native_ufs_dpu_map(unsigned, const uint64_t *, unsigned) { return 0; }
bool native_adreno_surface_fence(uint64_t, uint64_t, uint64_t, void *) { return false; }
void native_adreno_register_display_wake(void (*)(void *), void *) {}
void native_adreno_arm_display_watch(uint32_t, uint32_t, uint32_t, bool) {}
void native_adreno_disarm_display_watch(void) {}

extern unsigned long gPhysBase;
extern unsigned long gPhysSize;
extern vm_offset_t ml_static_ptovirt(vm_offset_t paddr);

// Hand off /chosen/memory-map/GpuAddon (loaded by DarwinBoot from kernel.macho.gpuaddon)
// to kern_exec.c native_gpu_addon_prepare() when boot-arg gpu-addon=1 is active.
int native_ram_block_gpu_addon(const uint8_t **data, uint64_t *bytes) {
    if (!data || !bytes) return 0;
    *data = nullptr;
    *bytes = 0;
    IORegistryEntry *map = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
    if (!map) return 0;
    OSData *range = OSDynamicCast(OSData, map->getProperty("GpuAddon"));
    uint64_t physical = 0, size = 0;
    if (range && range->getLength() == 16) {
        memcpy(&physical, range->getBytesNoCopy(), 8);
        memcpy(&size, static_cast<const uint8_t *>(range->getBytesNoCopy()) + 8, 8);
    }
    map->release();
    if (!size || size > (UINT64_C(64) << 20) || (physical & 4095) ||
        physical < gPhysBase || size > gPhysSize || physical - gPhysBase > gPhysSize - size) {
        if (size) {
            printf("PlanckGpuAddon: reject phys=0x%llx size=%llu (phys=[0x%lx,+0x%lx])\n",
                   (unsigned long long)physical, (unsigned long long)size, gPhysBase, gPhysSize);
        }
        return 0;
    }
    *data = reinterpret_cast<const uint8_t *>(ml_static_ptovirt(static_cast<vm_offset_t>(physical)));
    if (!*data) return 0;
    *bytes = size;
    printf("PlanckGpuAddon: handoff phys=0x%llx size=%llu va=%p\n",
           (unsigned long long)physical, (unsigned long long)size, *data);
    return 1;
}

// AppleKeyStoreState callbacks
volatile uint32_t native_keyevents_stage, native_keyevents_refused_opens;
volatile int native_keyevents_status = -1;
volatile uint64_t native_keyevents_service;
volatile uint32_t native_aks_opens, native_aks_calls;

void native_keyevents_open_refused(void) { native_keyevents_refused_opens = native_keyevents_refused_opens + 1; }
bool native_aks_state_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        unsigned v = 0;
        cached = PE_parse_boot_argn("aks", &v, sizeof(v)) && v == 1;
    }
    return cached == 1;
}
uint32_t native_aks_lock_state(void) {
    static int cached = -1;
    if (cached < 0) {
        unsigned v = 0;
        if (!PE_parse_boot_argn("aks-sls", &v, sizeof(v)) || v > 7) v = 0;
        cached = (int)v;
    }
    return (uint32_t)cached;
}
size_t native_aks_device_id(uint8_t *out, size_t capacity) {
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    size_t n = 0;
    if (id && id->getLength() >= 8 && id->getLength() <= capacity) {
        const uint8_t *bytes = static_cast<const uint8_t *>(id->getBytesNoCopy());
        bool nonzero = false;
        for (unsigned i = 0; i < id->getLength(); ++i) { out[i] = bytes[i]; nonzero |= bytes[i] != 0; }
        if (nonzero) n = id->getLength();
    }
    if (chosen) chosen->release();
    return n;
}
void native_aks_opened(void) {
    uint32_t n = native_aks_opens;
    native_aks_opens = n + 1;
    if (n < 8) printf("PlanckKeyStore: client open #%u\n", n);
}
void native_aks_call(uint32_t, int32_t) { native_aks_calls = native_aks_calls + 1; }

static void planck_keystore_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("offline-key-events", &enabled, sizeof(enabled)) || enabled != 1 || native_keyevents_stage) return;
    native_keyevents_stage = 1;
    const OSSymbol *name = OSSymbol::withCString("AppleKeyStore");
    bool absent = name && !OSMetaClass::getMetaClassWithName(name);
    OSSafeReleaseNULL(name);
    if (!absent) return;
    IOService *provider = IOService::getResourceService();
    if (!provider) return;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return;
    native_keyevents_static_init();
    native_keyevents_status = OSMetaClass::postModLoad(handle);
    if (native_keyevents_status) return;
    native_keyevents_stage = 2;
    IOService *service = native_keyevents_allocate();
    bool ok = service && service->init() && service->attach(provider) && service->start(provider);
    if (!ok) {
        if (service) service->release();
        native_keyevents_status = kIOReturnError;
        return;
    }
    native_keyevents_service = (uintptr_t)service;
    native_keyevents_status = kIOReturnSuccess;
    native_keyevents_stage = 3;
    printf("PlanckKeyStore: AppleKeyStore started (aks=%u sls=%u)\n",
           native_aks_state_enabled() ? 1u : 0u, native_aks_lock_state());
}

void planck_spmi_prepare_ps_hold(int shutdown);
void planck_bootlog_putc(char c, int in_debugger);

static int planck_halt_restart(unsigned int type) {
    if (type != kPEHaltCPU && type != kPEUPSDelayHaltCPU &&
        type != kPERestartCPU && type != kPEPanicRestartCPU) {
        return 0;
    }
    const bool is_halt = (type == kPEHaltCPU || type == kPEUPSDelayHaltCPU);
    planck_screen_muted = 0;
    printf("PlanckPower: haltRestart type=%u (%s)\n", type, is_halt ? "POWER_OFF" : "RESET");
    planck_spmi_prepare_ps_hold(is_halt ? 1 : 0);
    planck_bootlog_putc('\n', 1);
    // Let USB-C SSD commit the flushed BOOTLOG.TXT sectors before PSCI cuts power.
    uint64_t freq = 19200000ULL, t0 = 0, t1 = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    if (!freq) freq = 19200000ULL;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t0));
    do {
        __asm__ volatile("yield");
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t1));
    } while (t1 - t0 < freq / 50ULL);
    const uint64_t fid = is_halt ? 0x84000008ULL : 0x84000009ULL; // PSCI SYSTEM_OFF / SYSTEM_RESET
    register uint64_t x0 __asm__("x0") = fid;
    register uint64_t x1 __asm__("x1") = 0;
    register uint64_t x2 __asm__("x2") = 0;
    register uint64_t x3 __asm__("x3") = 0;
    __asm__ volatile("smc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    printf("PlanckPower: PSCI 0x%llx returned 0x%llx\n",
           (unsigned long long)fid, (unsigned long long)x0);
    planck_bootlog_putc('\n', 1);
    for (;;) { __asm__ volatile("wfe"); }
}

void native_legacy_display_probe(void) {
    PE_halt_restart = planck_halt_restart;
    if (native_legacy_stage) return;
    native_legacy_stage = 1;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { native_legacy_display_checkpoint(); return; }
    native_legacy_display_static_init();
    native_gop_presenter_static_init();
    native_legacy_meta_status = OSMetaClass::postModLoad(handle);
    if (native_legacy_meta_status) { native_legacy_display_checkpoint(); return; }
    PE_Video video = {};
    native_legacy_stage = 2;
    if (PE_current_console(&video) || !video.v_baseAddr || !video.v_width || !video.v_height || video.v_depth != 32 ||
        video.v_rotate || video.v_width > 16384 || video.v_height > 16384 || video.v_rowBytes < video.v_width * 4 ||
        video.v_rowBytes > UINT64_MAX / video.v_height) {
        native_legacy_display_checkpoint();
        return;
    }
    IOService *display = native_legacy_display_allocate();
    native_legacy_object = (uintptr_t)display;
    if (!display) { native_legacy_display_checkpoint(); return; }
    native_legacy_object_size = display->getMetaClass()->getClassSize();
    native_legacy_parent_match = (display->metaCast("IOMobileFramebufferLegacy") &&
                                  display->metaCast("IOMobileFramebuffer") &&
                                  display->metaCast("IOService"));
    native_legacy_stage = 3;
    native_legacy_init_result = display->init();
    unsigned phase = 1; PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
    if (native_legacy_init_result && (phase == 2 || phase == 3 || phase == 4)) {
        pendingLegacyDisplay = display;
        return;
    }
    native_legacy_stage = 7; display->release(); native_legacy_released = 1; native_legacy_stage = 8;
    native_legacy_display_checkpoint();
}

void planck_pmgr_probe(void);
void planck_hid_input_probe(void);

void native_legacy_display_late_probe(void) {
    PE_halt_restart = planck_halt_restart;
    planck_pmgr_probe();
    planck_keystore_probe();
    {
        kern_return_t hid_rc = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
        kern_return_t drv_rc = (hid_rc == KERN_SUCCESS)
            ? OSKext::loadKextWithIdentifier("com.apple.iokit.IOHIDEventDriver",
                  true, false, kOSKextExcludeNone, kOSKextExcludeNone, nullptr)
            : hid_rc;
        printf("PlanckHID: IOHIDFamily=%d IOHIDEventDriver=%d\n", (int)hid_rc, (int)drv_rc);
        if (hid_rc == KERN_SUCCESS) {
            planck_hid_input_probe();
        }
    }
    IOService *display = pendingLegacyDisplay;
    if (!display) { native_legacy_display_checkpoint(); return; }
    pendingLegacyDisplay = nullptr;
    native_legacy_surface_status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface");
    OSDictionary *matching = OSDictionary::withCapacity(1);
    {
        const OSObject *snames[] = { OSString::withCString("IOCoreSurfaceRoot"), OSString::withCString("IOSurfaceRoot") };
        OSArray *list = (snames[0] && snames[1]) ? OSArray::withObjects(snames, 2) : nullptr;
        if (!matching || !list || !matching->setObject(gIONameMatchKey, list)) OSSafeReleaseNULL(matching);
        OSSafeReleaseNULL(list);
        for (const OSObject *n : snames) if (n) n->release();
    }
    IOService *surface = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
    native_legacy_surface_found = surface != nullptr;
    OSSafeReleaseNULL(surface);
    OSSafeReleaseNULL(matching);
    PE_Video video = {};
    if (!native_legacy_surface_status && native_legacy_surface_found && !PE_current_console(&video) &&
        video.v_baseAddr && video.v_width && video.v_height && video.v_depth == 32 && !video.v_rotate &&
        video.v_width <= 16384 && video.v_height <= 16384 && video.v_rowBytes >= video.v_width * 4 &&
        video.v_rowBytes <= UINT64_MAX / video.v_height) {
        native_legacy_video_base = video.v_baseAddr;
        native_legacy_video_bytes = video.v_rowBytes * video.v_height;
        native_legacy_stage = 4;
        IOService *nub = new IOService;
        native_legacy_nub = (uintptr_t)nub;
        bool nubAttached = false, nubStarted = false, attached = false, started = false, dtAttached = false;
        IORegistryEntry *displayTreeParent = nullptr;
        IOService *parent = IOService::getResourceService();
        IODeviceMemory *memory = IODeviceMemory::withRange(video.v_baseAddr, video.v_rowBytes * video.v_height);
        OSArray *ranges = OSArray::withCapacity(1);
        if (nub && memory && ranges && parent && nub->init()) {
            ranges->setObject(memory);
            nub->setDeviceMemory(ranges);
            nub->setName("NativeGOPFramebuffer");
            nubAttached = nub->attach(parent);
            if (nubAttached) nubStarted = nub->start(parent);
            if (nubStarted) {
                unsigned phase = 0; PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
                if (phase == 4) {
                    displayTreeParent = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
                    const char type[] = "display-subsystem";
                    OSData *data = OSData::withBytes(type, sizeof(type));
                    if (displayTreeParent && data && nub->setProperty("device_type", data)) {
                        nub->setName("gop-display", gIODTPlane);
                        dtAttached = nub->attachToParent(displayTreeParent, gIODTPlane);
                    }
                    OSSafeReleaseNULL(data);
                    native_legacy_dt_attached = dtAttached;
                }
                SInt32 score = 0;
                native_legacy_probe_match = (phase != 4 || dtAttached) && display->probe(nub, &score) == display;
                if (native_legacy_probe_match) attached = display->attach(nub);
                if (attached) {
                    native_legacy_stage = 5;
                    started = display->start(nub);
                    native_legacy_start_result = started;
                }
                if (started && phase == 4) {
                    activeLegacyDisplay = display;
                    activeGOPNub = nub;
                    native_legacy_stage = 10;
                    {
                        unsigned gpu = 0;
                        PE_parse_boot_argn("fb-gpu", &gpu, sizeof(gpu));
                        if (gpu == 1) {
                            IOService *handoff = native_gop_presenter_create();
                            IOService *home = IOService::getResourceService();
                            bool handoffAttached = false;
                            if (handoff && home) native_gop_presenter_set_source(handoff, nub);
                            if (handoff && home && handoff->init() && (handoffAttached = handoff->attach(home)) && handoff->start(home)) {
                                gpuHandoffPresenter = handoff;
                            } else {
                                if (handoffAttached) handoff->detach(home);
                                OSSafeReleaseNULL(handoff);
                            }
                            printf("PlanckDisplay: NativeGOPPresenter (fb-gpu=1) attached=%u\n", gpuHandoffPresenter ? 1u : 0u);
                        }
                    }
                    finishUnitScalePolicy(true);
                    OSSafeReleaseNULL(displayTreeParent);
                    printf("PlanckDisplay: GOP %lux%lu published via NativeLegacyDisplay!\n",
                           video.v_width, video.v_height);
                    native_legacy_display_checkpoint();
                    return;
                }
            }
        }
        native_legacy_stage = 6;
        finishUnitScalePolicy(false);
        if (started) display->stop(nub);
        if (attached) display->detach(nub);
        if (dtAttached) nub->detachFromParent(displayTreeParent, gIODTPlane);
        if (nubStarted) nub->stop(parent);
        if (nubAttached) nub->detach(parent);
        OSSafeReleaseNULL(ranges);
        OSSafeReleaseNULL(memory);
        OSSafeReleaseNULL(nub);
        OSSafeReleaseNULL(displayTreeParent);
    }
    native_legacy_stage = 7; display->release(); native_legacy_released = 1; native_legacy_stage = 8;
    native_legacy_display_checkpoint();
}
}
''')

# Compile PlanckDisplayProbe.cpp using XNU's IOPlatformExpert.cpo.json recipe
r = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
cmd, args, i = [], r['arguments'], 0
probe_obj = OUT / 'PlanckDisplayProbe.o'
while i < len(args):
    v = args[i]
    if v == r['file']:
        cmd.append(str(probe_cpp))
    elif v == '-o':
        cmd += ['-o', str(probe_obj)]
        i += 1
    elif v == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
        i += 1
    elif not v.startswith('-W'):
        cmd.append(v)
    i += 1
cmd += ['-Wall', '-Wextra', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier',
        '-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
        '-mgeneral-regs-only', '-I', str(ROOT / '.cache/xnu-work/osfmk')]
run(cmd, cwd=r['directory'])

# Compile PlanckProcProbe.c using XNU's osfmk startup.o.json recipe
proc_c = OUT / 'PlanckProcProbe.c'
proc_c.write_text(r'''
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/processor.h>
#include <kern/simple_lock.h>
#include <machine/machine_routines.h>
#include <arm/thread.h>
#include <vm/vm_map.h>
#include <vm/pmap.h>
#include <string.h>
#include <kern/misc_protos.h>

extern volatile uint32_t armcpu_core_timer[8];
extern volatile uint32_t armcpu_core_sgi[8];
__attribute__((weak)) volatile uint32_t armcpu_core_irq_phase[8] = {0};
__attribute__((weak)) volatile uint32_t armcpu_core_irq_id[8] = {0};
extern volatile uint32_t armcpu_smp_step[8];
extern volatile uint32_t armcpu_smp_fail[8];
extern volatile int32_t armcpu_smp_psci_rc[8];
__attribute__((weak)) volatile uint32_t native_legacy_swapstat[16] = {0};
__attribute__((weak)) volatile uint64_t native_legacy_swap_timeouts = 0;
__attribute__((weak)) volatile uint32_t native_legacy_copy_n = 0;
__attribute__((weak)) volatile uint64_t native_legacy_copy_ticks_total = 0;
__attribute__((weak)) volatile uint64_t native_legacy_copy_ticks_last = 0;
__attribute__((weak)) volatile uint64_t native_legacy_copy_ticks_max = 0;
__attribute__((weak)) volatile uint64_t native_gop_gpu_offers = 0;
__attribute__((weak)) volatile uint64_t native_gop_gpu_completions = 0;
__attribute__((weak)) volatile uint64_t native_gop_gpu_failures = 0;
__attribute__((weak)) volatile uint32_t native_legacy_gpu_fallbacks = 0;
__attribute__((weak)) volatile uint32_t native_legacy_gpu_last_status = 0;
__attribute__((weak)) volatile int native_gpu_addon_files = -1;
__attribute__((weak)) volatile int native_gpu_addon_written = 0;
__attribute__((weak)) volatile int native_gpu_addon_same = 0;
__attribute__((weak)) volatile int native_gpu_addon_failed = 0;
__attribute__((weak)) volatile int native_gpu_addon_error = 0;
__attribute__((weak)) volatile int native_gpu_addon_stage = 0;
__attribute__((weak)) volatile int native_gpu_addon_status = -1;
__attribute__((weak)) volatile int native_gpu_addon2_stage = 0;
__attribute__((weak)) volatile int native_gpu_addon2_status = -1;
extern bool native_adreno_fences(uint32_t *submitted, uint32_t *retired) __attribute__((weak_import));
struct PlanckAdrenoMetalDiagView {
    uint32_t opens, busy, bad, closes, reports, property_reads, foreign_opens, foreign_type, name_reads, calls, last_selector, last_status, ext_entries, ext_selector, ext_status, ext_in, ext_out, tunnel_calls, probes, sel_bits[8], mb_maps, mb_calls, marks_total, marks[16], chk_macf, chk_res, chk_type, type_pass_lo, type_pass_hi, attach_status, inflight, inflight_since_calls, forced_unmaps;
    char opener[3][17];
    char reader[3][17];
    char name_reader[17];
    char starter[3][17];
    char report[64];
    char report2[64];
    uint32_t grants;
};
struct PlanckAdrenoClientTextView { char name[20]; char text[64]; };
struct PlanckAdrenoClientRecView { char name[20]; uint32_t opens, refused, closes, slot, peak_mib, last_refusal; };
extern struct PlanckAdrenoMetalDiagView native_adreno_metal_diag __attribute__((weak_import));
extern struct PlanckAdrenoClientTextView native_adreno_client_text[8] __attribute__((weak_import));
extern struct PlanckAdrenoClientRecView native_adreno_client_log[16] __attribute__((weak_import));
extern volatile uint32_t native_adreno_mount_fail[12] __attribute__((weak_import));
extern volatile uint32_t native_adreno_table_switches[8] __attribute__((weak_import));
extern volatile uint32_t planck_adreno_method_counts[24] __attribute__((weak_import));
extern volatile uint32_t planck_adreno_handoff_counts[8] __attribute__((weak_import));
extern volatile uint64_t native_adreno_handoff_fail[6] __attribute__((weak_import));
extern volatile uint32_t native_adreno_pass_count __attribute__((weak_import));
extern volatile uint32_t native_adreno_pipe_count __attribute__((weak_import));
extern char native_adreno_metal_rows[48][96] __attribute__((weak_import));
extern volatile uint32_t native_adreno_metal_rows_seq __attribute__((weak_import));
extern volatile uint32_t native_adreno_fence_wait[8] __attribute__((weak_import));
extern volatile uint32_t native_adreno_unstick[15] __attribute__((weak_import));
extern volatile uint32_t native_adreno_stall[24] __attribute__((weak_import));
extern volatile uint32_t native_adreno_stall_mem[59] __attribute__((weak_import));
extern volatile uint32_t native_adreno_ring_pos[4] __attribute__((weak_import));

extern unsigned long gPhysBase;
extern unsigned long gPhysSize;
extern pmap_paddr_t avail_start;
extern pmap_paddr_t avail_end;
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
static vm_offset_t planck_gicr_va = 0;
static uint32_t planck_prev_tmr[8] = {0};
static int planck_have_prev_tmr = 0;

static uint32_t planck_rd32(vm_offset_t addr) {
    uint32_t v = *(const volatile uint32_t *)(uintptr_t)addr;
    __asm__ volatile("dmb ld" ::: "memory");
    return v;
}

static uint32_t planck_read_user_u32(task_t tk, uint64_t va) {
    if (!tk || !va || (va & 3ULL)) return 0;
    vm_map_t map = get_task_map(tk);
    if (!map) return 0;
    pmap_t pm = vm_map_pmap(map);
    if (!pm) return 0;
    ppnum_t ppn = pmap_find_phys(pm, (addr64_t)va);
    if (!ppn) return 0;
    pmap_paddr_t pa = ptoa(ppn) | (pmap_paddr_t)(va & PAGE_MASK);
    return *(const volatile uint32_t *)(uintptr_t)phystokv(pa);
}

static int planck_read_user_u64(task_t tk, uint64_t va, uint64_t *out) {
    if (!tk || !va || (va & 7ULL) || !out) return 0;
    vm_map_t map = get_task_map(tk);
    if (!map) return 0;
    pmap_t pm = vm_map_pmap(map);
    if (!pm) return 0;
    ppnum_t ppn = pmap_find_phys(pm, (addr64_t)va);
    if (!ppn) return 0;
    pmap_paddr_t pa = ptoa(ppn) | (pmap_paddr_t)(va & PAGE_MASK);
    *out = *(const volatile uint64_t *)(uintptr_t)phystokv(pa);
    return 1;
}

static void planck_print_gpu_methods(const char *tag) {
    if (&native_adreno_metal_diag == NULL) return;
    printf("%s: m1..18=[%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u] ho=[%u,%u,%u,%u] hofail=%llu(0x%llx) notes=%u/%u\n",
           tag,
           planck_adreno_method_counts[1], planck_adreno_method_counts[2],
           planck_adreno_method_counts[3], planck_adreno_method_counts[4],
           planck_adreno_method_counts[5], planck_adreno_method_counts[6],
           planck_adreno_method_counts[7], planck_adreno_method_counts[8],
           planck_adreno_method_counts[9], planck_adreno_method_counts[10],
           planck_adreno_method_counts[11], planck_adreno_method_counts[12],
           planck_adreno_method_counts[13], planck_adreno_method_counts[14],
           planck_adreno_method_counts[15], planck_adreno_method_counts[16],
           planck_adreno_method_counts[17], planck_adreno_method_counts[18],
           planck_adreno_handoff_counts[0], planck_adreno_handoff_counts[1],
           planck_adreno_handoff_counts[2], planck_adreno_handoff_counts[3],
           (unsigned long long)native_adreno_handoff_fail[0],
           (unsigned long long)native_adreno_handoff_fail[5],
           native_adreno_pass_count, native_adreno_pipe_count);
}

struct proc; typedef struct proc *proc_t;
extern char *proc_best_name(proc_t);
extern int proc_pid(proc_t);
extern task_t proc_task(proc_t);
extern void *get_bsdtask_info(task_t);
extern void proc_iterate(unsigned, int (*)(proc_t, void *), void *, int (*)(proc_t, void *), void *);
#define PROC_RETURNED 0
#define PROC_ALLPROCLIST (1U << 0)
#define PROC_NOWAITTRANS (1U << 2)

static const char *const kTargets[] = {
    "launchd", "backboardd", "SpringBoard", "PreBoard", "runningboardd",
    "lsd", "keybagd", "cfprefsd", "containermanagerd", "com.apple.datami",
    "securityd", "datamigrator", "Spotlight", "InputUI", "kbd"
};

struct PlanckThrSnap {
    unsigned idx;
    unsigned flags;
    int pri;
    int last_cpu;
    int chosen_cpu;
    unsigned active;
    uint64_t tid;
    uint64_t w;
    uint64_t c;
    uint64_t kpc;
    uint64_t klr;
    uint64_t kslr;
    uint64_t bt[4];
    uint64_t upc;
    uint64_t ulr;
    uint64_t ux0;
    uint64_t ux1;
};

static int planck_proc_filter(proc_t p, void *arg) {
    (void)arg;
    const char *name = proc_best_name(p);
    if (!name) return 0;
    for (unsigned i = 0; i < sizeof(kTargets) / sizeof(kTargets[0]); ++i) {
        if (!strcmp(name, kTargets[i])) return 1;
    }
    return 0;
}

static int planck_proc_inspect(proc_t p, void *arg) {
    (void)arg;
    const char *name = proc_best_name(p);
    int pid = proc_pid(p);
    task_t task = proc_task(p);
    if (!task || !task_lock_try(task)) {
        printf("PlanckProc: %s[%d] task busy/null\n", name ? name : "?", pid);
        return PROC_RETURNED;
    }
    unsigned total = (unsigned)task->thread_count;
    unsigned slide = task->task_shared_region_slide;
    unsigned running = 0, waiting = 0, busy = 0, count = 0;
    unsigned st0 = 0; int pri0 = 0;
    uint64_t w0 = 0, c0 = 0, u0 = 0;
    uint64_t run_pc = 0, run_lr = 0;
    int dump_all = (name && (!strcmp(name, "containermanagerd") || !strcmp(name, "SpringBoard") || !strcmp(name, "backboardd")));
    struct PlanckThrSnap snaps[24];
    unsigned nsnaps = 0;
    thread_t thread;
    queue_iterate(&task->threads, thread, thread_t, task_threads) {
        if (count++ >= 64) break;
        bool irq = ml_set_interrupts_enabled(false);
        if (!simple_lock_try(&thread->sched_lock, &thread_lck_grp)) {
            ++busy; ml_set_interrupts_enabled(irq); continue;
        }
        unsigned flags = (unsigned)thread->state;
        running += (flags & TH_RUN) != 0;
        waiting += (flags & TH_WAIT) != 0;
        if ((flags & TH_RUN) && !run_pc && thread->machine.upcb) {
            run_pc = (uint64_t)get_saved_state_pc(thread->machine.upcb);
            run_lr = (uint64_t)get_saved_state_lr(thread->machine.upcb);
        }
        if (count == 1) {
            st0 = flags; pri0 = thread->sched_pri;
            w0 = (uint64_t)thread->wait_event;
            c0 = (uint64_t)thread->continuation;
            if (thread->machine.upcb) u0 = (uint64_t)get_saved_state_pc(thread->machine.upcb);
        }
        if ((dump_all || (flags & TH_RUN)) && nsnaps < 24) {
            struct PlanckThrSnap *s = &snaps[nsnaps++];
            memset(s, 0, sizeof(*s));
            s->idx = count - 1;
            s->flags = flags;
            s->pri = thread->sched_pri;
            processor_t lp = thread->last_processor;
            processor_t cp = thread->chosen_processor;
            s->last_cpu = lp ? lp->cpu_id : -1;
            s->chosen_cpu = cp ? cp->cpu_id : -1;
            s->active = (lp && lp->active_thread == thread) ? 1u : 0u;
            s->tid = thread->thread_id;
            s->w = (uint64_t)thread->wait_event;
            s->c = (uint64_t)thread->continuation;
            if (thread->machine.kpcb) {
                s->kpc = (uint64_t)get_saved_state_pc(thread->machine.kpcb);
                s->klr = (uint64_t)get_saved_state_lr(thread->machine.kpcb);
            }
            vm_offset_t kstk = thread->kernel_stack;
            if (kstk) {
                thread_kernel_state_t kst = thread_get_kernel_state(thread);
                s->kslr = kst->machine.ss.lr;
                uint64_t fp = kst->machine.ss.fp;
                vm_offset_t ktop = kstk + kernel_stack_size;
                for (unsigned bi = 0; bi < 4; ++bi) {
                    if (fp < kstk || fp + 16 > ktop || (fp & 7ULL) != 0) break;
                    const uint64_t *frame = (const uint64_t *)(uintptr_t)fp;
                    uint64_t next_fp = frame[0];
                    s->bt[bi] = frame[1];
                    if (next_fp <= fp) break;
                    fp = next_fp;
                }
            }
            if (thread->machine.upcb) {
                s->upc = (uint64_t)get_saved_state_pc(thread->machine.upcb);
                s->ulr = (uint64_t)get_saved_state_lr(thread->machine.upcb);
                s->ux0 = (uint64_t)get_saved_state_reg(thread->machine.upcb, 0);
                s->ux1 = (uint64_t)get_saved_state_reg(thread->machine.upcb, 1);
            }
        }
        thread_unlock(thread);
        ml_set_interrupts_enabled(irq);
    }
    task_unlock(task);
    printf("PlanckProc: %s[%d] n=%u r=%u w=%u b=%u s=%x/%d W0=%llx C0=%llx U0=%llx R=%llx/%llx +0x%x\n",
           name ? name : "?", pid, total, running, waiting, busy, st0, pri0,
           (unsigned long long)w0, (unsigned long long)c0, (unsigned long long)u0,
           (unsigned long long)run_pc, (unsigned long long)run_lr, slide);
    for (unsigned si = 0; si < nsnaps; ++si) {
        const struct PlanckThrSnap *s = &snaps[si];
        printf("  PlanckThr: %s[%d] T%u tid=%llu st=%x pri=%d cpu=%d/%d act=%u W=%llx C=%llx kpc=%llx klr=%llx kslr=%llx bt=%llx,%llx,%llx,%llx upc=%llx ulr=%llx x0=%llx x1=%llx\n",
               name ? name : "?", pid, s->idx, (unsigned long long)s->tid,
               s->flags, s->pri, s->last_cpu, s->chosen_cpu, s->active,
               (unsigned long long)s->w, (unsigned long long)s->c,
               (unsigned long long)s->kpc, (unsigned long long)s->klr,
               (unsigned long long)s->kslr,
               (unsigned long long)s->bt[0], (unsigned long long)s->bt[1],
               (unsigned long long)s->bt[2], (unsigned long long)s->bt[3],
               (unsigned long long)s->upc, (unsigned long long)s->ulr,
               (unsigned long long)s->ux0, (unsigned long long)s->ux1);
    }
    return PROC_RETURNED;
}

void planck_log_exit_detail(void *proc_ptr, int rv) {
    proc_t p = (proc_t)proc_ptr;
    const char *name = p ? proc_best_name(p) : "?";
    int pid = p ? proc_pid(p) : 0;
    task_t tk = p ? proc_task(p) : NULL;
    thread_t cur = current_thread();
    uint64_t upc = 0, ulr = 0, ufp = 0, x0 = 0, x1 = 0, x2 = 0, x3 = 0;
    unsigned slide = tk ? tk->task_shared_region_slide : 0;
    uint64_t ubt[8] = {0};
    unsigned nbt = 0;
    if (cur && cur->machine.upcb) {
        upc = (uint64_t)get_saved_state_pc(cur->machine.upcb);
        ulr = (uint64_t)get_saved_state_lr(cur->machine.upcb);
        ufp = (uint64_t)get_saved_state_reg(cur->machine.upcb, 29);
        x0 = (uint64_t)get_saved_state_reg(cur->machine.upcb, 0);
        x1 = (uint64_t)get_saved_state_reg(cur->machine.upcb, 1);
        x2 = (uint64_t)get_saved_state_reg(cur->machine.upcb, 2);
        x3 = (uint64_t)get_saved_state_reg(cur->machine.upcb, 3);
        uint64_t fp = ufp;
        for (unsigned bi = 0; bi < 8 && tk; ++bi) {
            if (fp < 0x100000000ULL || (fp & 7ULL)) break;
            uint64_t next_fp = 0, lr = 0;
            if (!planck_read_user_u64(tk, fp, &next_fp) ||
                !planck_read_user_u64(tk, fp + 8ULL, &lr)) break;
            ubt[nbt++] = lr;
            if (next_fp <= fp || (next_fp - fp) > 0x100000ULL) break;
            fp = next_fp;
        }
    }
    printf("PlanckExitDetail: %s[%d] rv=0x%x slide=0x%x tid=%llu upc=%llx ulr=%llx ufp=%llx x0=%llx x1=%llx x2=%llx x3=%llx\n",
           name ? name : "?", pid, rv, slide,
           cur ? (unsigned long long)cur->thread_id : 0ULL,
           (unsigned long long)upc, (unsigned long long)ulr, (unsigned long long)ufp,
           (unsigned long long)x0, (unsigned long long)x1,
           (unsigned long long)x2, (unsigned long long)x3);
    if (nbt > 0) {
        printf("PlanckExitBT:");
        for (unsigned bi = 0; bi < nbt; ++bi) {
            printf(" %llx", (unsigned long long)ubt[bi]);
        }
        printf("\n");
    }
    planck_print_gpu_methods("PlanckExitGpu");
}

void planck_dump_thread(void *tptr) {
    thread_t t = (thread_t)tptr;
    if (!t) return;
    bool irq = ml_set_interrupts_enabled(false);
    if (!simple_lock_try(&t->sched_lock, &thread_lck_grp)) {
        ml_set_interrupts_enabled(irq);
        printf("PlanckIOStuckThread: tid=%p sched_lock busy\n", tptr);
        return;
    }
    unsigned st = (unsigned)t->state;
    int pri = t->sched_pri;
    uint64_t wev = (uint64_t)t->wait_event;
    uint64_t cont = (uint64_t)t->continuation;
    uint64_t kpc = t->machine.kpcb ? (uint64_t)get_saved_state_pc(t->machine.kpcb) : 0;
    uint64_t klr = t->machine.kpcb ? (uint64_t)get_saved_state_lr(t->machine.kpcb) : 0;
    uint64_t upc = t->machine.upcb ? (uint64_t)get_saved_state_pc(t->machine.upcb) : 0;
    thread_unlock(t);
    ml_set_interrupts_enabled(irq);
    printf("PlanckIOStuckThread: tid=%p state=0x%x pri=%d W=%llx C=%llx kpc=%llx klr=%llx upc=%llx\n",
           tptr, st, pri, (unsigned long long)wev, (unsigned long long)cont,
           (unsigned long long)kpc, (unsigned long long)klr, (unsigned long long)upc);
}

void planck_proc_dump(void) {
    static volatile uint32_t dump_busy = 0;
    if (__atomic_exchange_n(&dump_busy, 1, __ATOMIC_ACQUIRE)) return;
    printf("PlanckProc: === snapshot begin ===\n");
    printf("PlanckMem: phys=0x%llx+0x%llx avail=[0x%llx..0x%llx]\n",
           (unsigned long long)gPhysBase, (unsigned long long)gPhysSize,
           (unsigned long long)avail_start, (unsigned long long)avail_end);
    printf("PlanckCores: tmr=[%u,%u,%u,%u,%u,%u,%u,%u] sgi=[%u,%u,%u,%u,%u,%u,%u,%u]\n",
           armcpu_core_timer[0], armcpu_core_timer[1], armcpu_core_timer[2], armcpu_core_timer[3],
           armcpu_core_timer[4], armcpu_core_timer[5], armcpu_core_timer[6], armcpu_core_timer[7],
           armcpu_core_sgi[0], armcpu_core_sgi[1], armcpu_core_sgi[2], armcpu_core_sgi[3],
           armcpu_core_sgi[4], armcpu_core_sgi[5], armcpu_core_sgi[6], armcpu_core_sgi[7]);
    printf("PlanckIrq: ph=[%u,%u,%u,%u,%u,%u,%u,%u] id=[%u,%u,%u,%u,%u,%u,%u,%u]\n",
           armcpu_core_irq_phase[0], armcpu_core_irq_phase[1], armcpu_core_irq_phase[2], armcpu_core_irq_phase[3],
           armcpu_core_irq_phase[4], armcpu_core_irq_phase[5], armcpu_core_irq_phase[6], armcpu_core_irq_phase[7],
           armcpu_core_irq_id[0], armcpu_core_irq_id[1], armcpu_core_irq_id[2], armcpu_core_irq_id[3],
           armcpu_core_irq_id[4], armcpu_core_irq_id[5], armcpu_core_irq_id[6], armcpu_core_irq_id[7]);
    if (!planck_gicr_va) {
        planck_gicr_va = ml_io_map(0x17a60000ul, 0x100000ul);
    }
    if (planck_gicr_va) {
        printf("PlanckGicr:");
        for (int c = 0; c < 8; ++c) {
            vm_offset_t rd = planck_gicr_va + (vm_offset_t)c * 0x20000ul;
            vm_offset_t sgi = rd + 0x10000ul;
            uint32_t w = planck_rd32(rd + 0x14ul);
            uint32_t en = planck_rd32(sgi + 0x100ul);
            uint32_t p = planck_rd32(sgi + 0x200ul);
            uint32_t a = planck_rd32(sgi + 0x300ul);
            printf(" %d(%x/%x/%x/%x)", c, w, en, p, a);
        }
        printf("\n");
    }
    printf("PlanckSmp: step=[%u,%u,%u,%u,%u,%u,%u,%u] fail=[%u,%u,%u,%u,%u,%u,%u,%u] psci=[%d,%d,%d,%d,%d,%d,%d,%d]\n",
           armcpu_smp_step[0], armcpu_smp_step[1], armcpu_smp_step[2], armcpu_smp_step[3],
           armcpu_smp_step[4], armcpu_smp_step[5], armcpu_smp_step[6], armcpu_smp_step[7],
           armcpu_smp_fail[0], armcpu_smp_fail[1], armcpu_smp_fail[2], armcpu_smp_fail[3],
           armcpu_smp_fail[4], armcpu_smp_fail[5], armcpu_smp_fail[6], armcpu_smp_fail[7],
           armcpu_smp_psci_rc[0], armcpu_smp_psci_rc[1], armcpu_smp_psci_rc[2], armcpu_smp_psci_rc[3],
           armcpu_smp_psci_rc[4], armcpu_smp_psci_rc[5], armcpu_smp_psci_rc[6], armcpu_smp_psci_rc[7]);
    printf("PlanckCpu:");
    for (int c = 0; c < 8; ++c) {
        processor_t pr = processor_array[c];
        if (!pr) {
            printf(" %d:null", c);
        } else {
            thread_t at = pr->active_thread;
            printf(" %d:s%d/%llu", c, (int)pr->state, at ? (unsigned long long)at->thread_id : 0ULL);
        }
    }
    printf("\n");
    for (int c = 0; c < 8; ++c) {
        processor_t pr = processor_array[c];
        if (!pr || !pr->active_thread || pr->state == 0) continue;
        thread_t at = pr->active_thread;
        task_t tk = get_threadtask(at);
        proc_t bp = tk ? (proc_t)get_bsdtask_info(tk) : NULL;
        const char *bn = bp ? proc_best_name(bp) : "kernel";
        uint64_t kpc = at->machine.kpcb ? (uint64_t)get_saved_state_pc(at->machine.kpcb) : 0ULL;
        uint64_t upc = at->machine.upcb ? (uint64_t)get_saved_state_pc(at->machine.upcb) : 0ULL;
        uint64_t kslr = at->kernel_stack ? thread_get_kernel_state(at)->machine.ss.lr : 0ULL;
        int frozen = (planck_have_prev_tmr && armcpu_core_timer[c] == planck_prev_tmr[c] && armcpu_core_timer[c] > 0);
        printf("  PlanckCpuAct[%d]%s: %s[%d] tid=%llu st=%x pri=%d kpc=%llx kslr=%llx upc=%llx",
               c, frozen ? "*FRZ*" : "", bn ? bn : "?", bp ? proc_pid(bp) : 0, (unsigned long long)at->thread_id,
               (unsigned)at->state, at->sched_pri, (unsigned long long)kpc,
               (unsigned long long)kslr, (unsigned long long)upc);
        if (frozen && upc && tk) {
            uint32_t i0 = planck_read_user_u32(tk, upc - 4ULL);
            uint32_t i1 = planck_read_user_u32(tk, upc);
            uint32_t i2 = planck_read_user_u32(tk, upc + 4ULL);
            uint32_t i3 = planck_read_user_u32(tk, upc + 8ULL);
            printf(" insn=[%08x >%08x< %08x %08x]", i0, i1, i2, i3);
        }
        printf("\n");
    }
    for (int c = 0; c < 8; ++c) planck_prev_tmr[c] = armcpu_core_timer[c];
    planck_have_prev_tmr = 1;
    {
        uint32_t cn = native_legacy_copy_n;
        uint64_t avg_ms = cn ? ((native_legacy_copy_ticks_total / cn) / 19200ULL) : 0ULL;
        uint64_t last_ms = native_legacy_copy_ticks_last / 19200ULL;
        uint64_t max_ms = native_legacy_copy_ticks_max / 19200ULL;
        printf("PlanckDispStat: to=%llu st=[%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u] maxq=%u copy(n=%u avg=%llums last=%llums max=%llums) gpufb(off=%llu comp=%llu fail=%llu fb=%u/0x%x)\n",
               (unsigned long long)native_legacy_swap_timeouts,
               native_legacy_swapstat[0], native_legacy_swapstat[1], native_legacy_swapstat[2], native_legacy_swapstat[3],
               native_legacy_swapstat[4], native_legacy_swapstat[5], native_legacy_swapstat[6], native_legacy_swapstat[7],
               native_legacy_swapstat[8], native_legacy_swapstat[9], native_legacy_swapstat[10], native_legacy_swapstat[11],
               native_legacy_swapstat[15], cn, (unsigned long long)avg_ms,
               (unsigned long long)last_ms, (unsigned long long)max_ms,
               (unsigned long long)native_gop_gpu_offers, (unsigned long long)native_gop_gpu_completions,
               (unsigned long long)native_gop_gpu_failures, native_legacy_gpu_fallbacks, native_legacy_gpu_last_status);
        if (native_gpu_addon_files >= 0 || native_gpu_addon_stage > 0) {
            uint32_t sub = 0, ret = 0;
            bool have_f = (&native_adreno_fences != NULL) && native_adreno_fences(&sub, &ret);
            printf("PlanckGpuAddon: files=%d wr=%d same=%d fail=%d err=%d ext=%d/%d daem=%d/%d fences=%u/%u(%d)\n",
                   native_gpu_addon_files, native_gpu_addon_written, native_gpu_addon_same,
                   native_gpu_addon_failed, native_gpu_addon_error,
                   native_gpu_addon_stage, native_gpu_addon_status,
                   native_gpu_addon2_stage, native_gpu_addon2_status,
                   sub, ret, have_f ? 1 : 0);
            if (&native_adreno_metal_diag != NULL) {
                const struct PlanckAdrenoMetalDiagView *d = &native_adreno_metal_diag;
                printf("PlanckMetalDiag: opens=%u busy=%u bad=%u closes=%u grants=%u foreign=%u(0x%x) names=%u calls=%u(sel=%u st=0x%x) marks=%u\n",
                       d->opens, d->busy, d->bad, d->closes, d->grants, d->foreign_opens, d->foreign_type,
                       d->name_reads, d->calls, d->last_selector, d->last_status, d->marks_total);
                printf("PlanckMetalDiag: starter=[%s,%s] opener=[%s,%s] rpt=[%.63s] rpt2=[%.63s]\n",
                       d->starter[0], d->starter[1], d->opener[0], d->opener[1], d->report, d->report2);
                if (&native_adreno_mount_fail != NULL && &native_adreno_table_switches != NULL) {
                    printf("PlanckMetalDiag: mfail=[%u,0x%x,cnt=%u] tblsw=[%u,%u,cr=%u,des=%u,live=%u,rc=0x%x,st=%u]\n",
                           native_adreno_mount_fail[0], native_adreno_mount_fail[1], native_adreno_mount_fail[3],
                           native_adreno_table_switches[0], native_adreno_table_switches[1],
                           native_adreno_table_switches[2], native_adreno_table_switches[3],
                           native_adreno_table_switches[4], native_adreno_table_switches[6],
                           native_adreno_table_switches[7]);
                }
                if (&native_adreno_client_text != NULL) {
                    for (unsigned ci = 0; ci < 8; ++ci) {
                        if (native_adreno_client_text[ci].name[0]) {
                            printf("PlanckMetalCli[%u]: %s -> %.63s\n", ci,
                                   native_adreno_client_text[ci].name, native_adreno_client_text[ci].text);
                        }
                    }
                }
                if (&native_adreno_client_log != NULL) {
                    printf("PlanckMetalClients:");
                    for (unsigned ci = 0; ci < 16; ++ci) {
                        if (native_adreno_client_log[ci].name[0]) {
                            printf(" %s(%u/%u/%u,%uM,0x%x)",
                                   native_adreno_client_log[ci].name,
                                   native_adreno_client_log[ci].opens,
                                   native_adreno_client_log[ci].refused,
                                   native_adreno_client_log[ci].closes,
                                   native_adreno_client_log[ci].peak_mib,
                                   native_adreno_client_log[ci].last_refusal);
                        }
                    }
                    printf("\n");
                }
                planck_print_gpu_methods("PlanckMetalOps");
                if (&native_adreno_fence_wait != NULL && &native_adreno_stall != NULL &&
                    &native_adreno_stall_mem != NULL && &native_adreno_ring_pos != NULL) {
                    printf("PlanckMetalStall: fw=[%u,to=%u,f=%u,obs=%u,sub=%u,done=%u] rpos=[%x/%x sub=%u cmp=%u] st=[f=%u,n=%u,rbbm=%x,int=%x,flt=%x,rp=%x/%x] smmu=[fsr=%x,far=%x%08x,fsy=%x]\n",
                           native_adreno_fence_wait[0], native_adreno_fence_wait[1],
                           native_adreno_fence_wait[2], native_adreno_fence_wait[3],
                           native_adreno_fence_wait[4], native_adreno_fence_wait[5],
                           native_adreno_ring_pos[0], native_adreno_ring_pos[1],
                           native_adreno_ring_pos[2], native_adreno_ring_pos[3],
                           native_adreno_stall[0], native_adreno_stall[1],
                           native_adreno_stall[2], native_adreno_stall[6],
                           native_adreno_stall[7], native_adreno_stall[10],
                           native_adreno_stall[11],
                           native_adreno_stall_mem[0], native_adreno_stall_mem[2],
                           native_adreno_stall_mem[1], native_adreno_stall_mem[3]);
                }
                if (&native_adreno_metal_rows_seq != NULL && native_adreno_metal_rows_seq > 0) {
                    for (unsigned ri = 0; ri < 48; ++ri) {
                        if (native_adreno_metal_rows[ri][0]) {
                            printf("PlanckMetalRow[%u]: %.95s\n", ri, native_adreno_metal_rows[ri]);
                        }
                    }
                }
            }
        }
    }
    proc_iterate(PROC_ALLPROCLIST | PROC_NOWAITTRANS, planck_proc_inspect, NULL, planck_proc_filter, NULL);
    printf("PlanckProc: === snapshot end ===\n");
    __atomic_store_n(&dump_busy, 0, __ATOMIC_RELEASE);
}
''')
pr = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json').read_text().strip().rstrip(','))
pcmd, pargs, pj = [], pr['arguments'], 0
proc_obj = OUT / 'PlanckProcProbe.o'
while pj < len(pargs):
    v = pargs[pj]
    if v == pr['file']:
        pcmd.append(str(proc_c))
    elif v in ('-o', '-MF', '-MT', '-MJ'):
        if v == '-o':
            pcmd += ['-o', str(proc_obj)]
        pj += 1
    elif v == '-Xclang' and pj + 1 < len(pargs) and pargs[pj + 1].startswith('-W'):
        pj += 1
    elif not v.startswith('-W'):
        pcmd.append(v)
    pj += 1
pcmd += ['-Wall', '-Wextra', '-Wno-unused-parameter', '-mgeneral-regs-only', '-I', str(ROOT / '.cache/xnu-work/osfmk')]
run(pcmd, cwd=pr['directory'])

archive = OUT / 'libNativeLegacyDisplay.late.a'
archive.unlink(missing_ok=True)
ar_cmd = ['xcrun', 'ar'] if shutil.which('xcrun') else [shutil.which('llvm-ar') or shutil.which('ar') or 'ar']
run([*ar_cmd, 'rcs', archive, late, pmgr_late, hid_late, OUT / 'original-bindings.o', probe_obj, proc_obj, gop_late, keyevents_late])

sources = [
    ROOT / 'drivers/GopFramebuffer/NativeLegacyDisplay.cpp',
    ROOT / 'drivers/GopFramebuffer/NativeLegacyRequest.h',
    ROOT / 'drivers/GopFramebuffer/NativeGOPPresenter.cpp',
    ROOT / 'drivers/GopFramebuffer/NativeGOPWire.h',
    ROOT / 'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp',
]
(OUT / 'build-report.json').write_text(json.dumps(dict(
    source_sha256={str(p.relative_to(ROOT)): sha(p) for p in sources},
    generated_abi_sha256=sha(OUT / 'OriginalLegacyFramebufferABI.h'),
    compiled_object_sha256=sha(obj),
    late_object_sha256=sha(late),
    archive_sha256=sha(archive),
    bindings={n: hex(v) for n, v in bindings.items()},
    virtual_entries=358,
    owned_entries=owned,
), indent=2) + '\n')
print(f'planck display: {archive} ({len(bindings)} bindings)')
