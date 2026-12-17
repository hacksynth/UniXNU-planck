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
    for cand in ('/opt/unixnu-linux/llvm/bin/llvm-objcopy', shutil.which('llvm-objcopy')):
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
names = {n: v for v, group in exports(old, old_image).items() for n in group}


def read(va, n):
    at = backed_offset(old_image['segments'], va, n, len(old))
    return old[at:at + n]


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

legacy = struct.unpack('<358Q', read(legacy_vptr, 358 * 8))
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
    bindings[name] = struct.unpack_from('<Q', read(0xfffffff005ce26d8 + slot * 8, 8))[0]

# Generate OriginalHidDeviceABI.h and PlanckHidInput.cpp (virtual IOHIDDevice under IOHIDResource for 21H461)
hid_vptr = 0xfffffff005d045c0
hid_methods = struct.unpack('<207Q', read(hid_vptr, 207 * 8))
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
hid_cpp.write_text(r'''// Virtual IOHIDDevice (Consumer Control Home + Keyboard) published under IOHIDResource for backboardd.
#include "OriginalHidDeviceABI.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSString.h>
#include <mach/kmod.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" {
void planck_hid_static_init(void) __asm__("__GLOBAL__sub_I_PlanckHidInput.cpp");
int printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
}

static const uint8_t kPlanckHidReportDescriptor[] = {
    0x05, 0x0C,       // Usage Page (Consumer)
    0x09, 0x01,       // Usage (Consumer Control)
    0xA1, 0x01,       // Collection (Application)
    0x85, 0x01,       //   Report ID (1)
    0x15, 0x00,       //   Logical Minimum (0)
    0x25, 0x01,       //   Logical Maximum (1)
    0x75, 0x01,       //   Report Size (1)
    0x95, 0x04,       //   Report Count (4)
    0x09, 0x40,       //   Usage (Menu / Home)
    0x09, 0x30,       //   Usage (Power)
    0x09, 0xE9,       //   Usage (Volume Increment)
    0x09, 0xEA,       //   Usage (Volume Decrement)
    0x81, 0x02,       //   Input (Data,Var,Abs)
    0x75, 0x04,       //   Report Size (4)
    0x95, 0x01,       //   Report Count (1)
    0x81, 0x03,       //   Input (Const,Var,Abs)
    0xC0,             // End Collection
    0x05, 0x01,       // Usage Page (Generic Desktop)
    0x09, 0x06,       // Usage (Keyboard)
    0xA1, 0x01,       // Collection (Application)
    0x85, 0x02,       //   Report ID (2)
    0x05, 0x07,       //   Usage Page (Keyboard/Keypad)
    0x19, 0xE0,       //   Usage Minimum (Left Control)
    0x29, 0xE7,       //   Usage Maximum (Right GUI)
    0x15, 0x00,       //   Logical Minimum (0)
    0x25, 0x01,       //   Logical Maximum (1)
    0x75, 0x01,       //   Report Size (1)
    0x95, 0x08,       //   Report Count (8)
    0x81, 0x02,       //   Input (Data,Var,Abs)
    0x95, 0x01,       //   Report Count (1)
    0x75, 0x08,       //   Report Size (8)
    0x81, 0x01,       //   Input (Const)
    0x95, 0x06,       //   Report Count (6)
    0x75, 0x08,       //   Report Size (8)
    0x15, 0x00,       //   Logical Minimum (0)
    0x25, 0x65,       //   Logical Maximum (101)
    0x05, 0x07,       //   Usage Page (Keyboard/Keypad)
    0x19, 0x00,       //   Usage Minimum (0)
    0x29, 0x65,       //   Usage Maximum (101)
    0x81, 0x00,       //   Input (Data,Array)
    0xC0              // End Collection
};

class PlanckHidInput : public IOHIDDevice {
    OSDeclareDefaultStructors(PlanckHidInput)
public:
    bool init(OSDictionary *properties = nullptr) override {
        return IOHIDDevice::init(properties);
    }
    bool start(IOService *provider) override {
        setProperty("Built-In", kOSBooleanTrue);
        setProperty("Transport", "Virtual");
        setProperty("Product", "Planck Virtual HID");
        return IOHIDDevice::start(provider);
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
            kPlanckHidReportDescriptor, sizeof(kPlanckHidReportDescriptor), kIODirectionOut);
        if (!buf) return kIOReturnNoMemory;
        *descriptor = buf;
        return kIOReturnSuccess;
    }
};

OSDefineMetaClassAndStructors(PlanckHidInput, IOHIDDevice)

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
    IOService *dev = new PlanckHidInput;
    bool ok = dev && dev->metaCast("IOHIDDevice") && dev->init() && dev->attach(resource) && dev->start(resource);
    if (ok) {
        printf("PlanckHID: PlanckHidInput (IOHIDDevice) published under IOHIDResource!\n");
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
    if (n < 8) printf("PlanckDisplay: pm #%u stage=%u status=0x%x ord=%lu\n", n, stage, (unsigned)status, ordinal);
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
    if (n < 24 || (!accepted && rej_logged < 32)) {
        if (!accepted) rej_logged++;
        printf("PlanckDisplay: swap #%u acc=%u reason=%u surf=%llx\n",
               n, accepted ? 1u : 0u, reason, (uint64_t)(uintptr_t)surface);
    }
}
void native_legacy_copy_timing_observed(uint64_t, uint64_t) {
    native_legacy_copy_n = native_legacy_copy_n + 1;
}
void native_legacy_transfer_observed(IOReturn status, const void *request, uint64_t bytes) {
    uint32_t n = native_legacy_transfer_calls;
    native_legacy_transfer_calls = n + 1;
    native_legacy_transfer_status = status;
    native_legacy_transfer_request = (uintptr_t)request;
    native_legacy_transfer_bytes = bytes;
    if (n < 16 || (n % 60) == 0 || status != kIOReturnSuccess) {
        if (n < 16 || (n % 60) == 0 || n < 32) {
            printf("PlanckDisplay: xfer #%u status=0x%x bytes=%llu\n", n, (unsigned)status, bytes);
        }
    }
}
bool native_legacy_gpu_offer(void *, IOMemoryDescriptor *, uint64_t, uint32_t, uint32_t, uint32_t) { return false; }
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
    if (n < 16 || (n % 60) == 0) {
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

// Optional GPU/DPU weak_import hooks (absent on CPU-rendered planck GOP)
volatile uint32_t native_ufs_dpu_state = 0;
uint32_t native_ufs_dpu_map(unsigned, const uint64_t *, unsigned) { return 0; }
bool native_adreno_fences(uint32_t *, uint32_t *) { return false; }
bool native_adreno_fences_detail(uint32_t *, uint32_t *, uint32_t *) { return false; }
bool native_adreno_surface_fence(uint64_t, uint64_t, uint64_t, void *) { return false; }
void native_adreno_register_display_wake(void (*)(void *), void *) {}
void native_adreno_arm_display_watch(uint32_t, uint32_t, uint32_t, bool) {}
void native_adreno_disarm_display_watch(void) {}
int native_gpu_trace_enabled(void) { return 0; }
void native_gpu_trace_record(uint32_t, uint32_t, const uint64_t *, uint32_t) {}
int native_ram_block_gpu_addon(const uint8_t **, uint64_t *) { return 0; }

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

void native_legacy_display_probe(void) {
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
#include <kern/simple_lock.h>
#include <machine/machine_routines.h>
#include <arm/thread.h>
#include <string.h>
#include <kern/misc_protos.h>

struct proc; typedef struct proc *proc_t;
extern char *proc_best_name(proc_t);
extern int proc_pid(proc_t);
extern task_t proc_task(proc_t);
extern void proc_iterate(unsigned, int (*)(proc_t, void *), void *, int (*)(proc_t, void *), void *);
#define PROC_RETURNED 0
#define PROC_ALLPROCLIST (1U << 0)
#define PROC_NOWAITTRANS (1U << 2)

static const char *const kTargets[] = {
    "launchd", "backboardd", "SpringBoard", "PreBoard", "runningboardd",
    "lsd", "keybagd", "cfprefsd", "containermanagerd", "com.apple.datami",
    "securityd", "datamigrator"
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
        thread_unlock(thread);
        ml_set_interrupts_enabled(irq);
    }
    task_unlock(task);
    printf("PlanckProc: %s[%d] n=%u r=%u w=%u b=%u s=%x/%d W0=%llx C0=%llx U0=%llx R=%llx/%llx +0x%x\n",
           name ? name : "?", pid, total, running, waiting, busy, st0, pri0,
           (unsigned long long)w0, (unsigned long long)c0, (unsigned long long)u0,
           (unsigned long long)run_pc, (unsigned long long)run_lr, slide);
    return PROC_RETURNED;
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
run(['xcrun', 'ar', 'rcs', archive, late, pmgr_late, hid_late, OUT / 'original-bindings.o', probe_obj, proc_obj, gop_late, keyevents_late])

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
