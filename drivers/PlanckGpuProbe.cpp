// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adreno 630 (SDM845/SDM850, HUAWEI MateBook E 2019 / planck) kernel GPU driver bring-up.
// Gated strictly by boot-arg `planck-gpu=<1..12>` (default 0 = completely inactive).
//
// Stage 1 (verified on hardware):
//   1: Read-only GCC, GPUCC, AOP cmd-db @ 0x85fe0000.
//   2: Enable GCC_GPU_CFG_AHB + GPU_CX_GDSC + SMMU @ 0x05040000 dump.
//   3: Enable GMU 200 MHz clocks + GMU/RSCC/PDC reset state dump.
//   4: SMMU v2 SID 5 (SMR[4] -> CB4) + PDC/RSCC init + a630_gmu.bin load + CM3 boot.
//   5: A630 GX rail on (OOB BOOT_SLUMBER) + SPTPRAC enable + GPU RBBM_STATUS.
//   6: A630 HFI v1 full startup handshake (INIT, FW_VERSION, PERF_TABLE, BW_TABLE, TEST).
//
// Stage 2 (full kernel GPU driver):
//   7: GPU SMMU context (CB0, ASID 1, SMR[0], SID 0) + MMU-500 ACTLR errata fix.
//   8: A630 hw_init (VBIF, 106-entry HWCG, UBWC 2.0, 32-entry CP_PROTECT, GMEM @ 16 MiB) +
//      a630_sqe.fw + Ring 0 + CP_ME_INIT + first GPU CP_MEM_WRITE (0xA630C0DE).
//   9: ZAP shader (qcdxkmsuc850.mbn, PAS 13 @ 0x8df5a000) + CP_SET_SECURE_MODE(0).
//  10: GPU IRQ (GIC_SPI 300 / INTID 332) attach + interrupt-driven fenced CP_NOP.
//  11: native_adreno_publish (A630 DeviceInfo) + full AGXDeviceUserClient IB self-test round.
//  12: Load IOGPUFamily + staged AGXAccelerator (IOAcceleratorES) registration for Metal.

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSSharedPtr.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

#include "AdrenoPM4.h"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoRing.h"
#include "NativeAdrenoCpInit.h"
#include "NativeAdrenoIrq.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoTimer.h"
#include "NativeAdrenoUserClient.h"
#include "PlanckA630Fw.h"

extern "C" {
uintptr_t ml_io_map(uintptr_t phys_addr, size_t size);
uint64_t kvtophys(uintptr_t addr);
boolean_t ml_set_interrupts_enabled(boolean_t enable);
int printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void delay(int usec);
extern uint64_t vm_first_phys;
extern uint64_t vm_last_phys;
extern kmod_info_t g_kernel_kmod_info;

IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router);

IOReturn native_adreno_publish(NativeAdrenoVm *, NativeAdrenoSubmit *, NativeAdrenoRing *,
                               const NativeAdrenoRingClock *, NativeAdrenoTimer *,
                               const NativeAdrenoAbiDeviceInfo *, uint32_t input_bits,
                               uint32_t output_bits);
IOService *native_adreno_published_service();
extern volatile uint32_t native_adreno_wc_enabled;
extern volatile uint32_t native_adreno_owned_coherent;
extern volatile uint32_t native_adreno_io_coherent;
extern volatile uint32_t native_adreno_cp_aperture[4];

void native_adreno_accelerator_static_init(void) __asm__("__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp");
IOService *native_adreno_accelerator_allocate(void);
unsigned native_adreno_accelerator_instance_size(void);

// Weak stubs for optional telemetry hooks referenced by generic Adreno630 objects
__attribute__((weak)) unsigned int native_pmap_user_mappings(unsigned int, void **, uint64_t *, char *) { return 0; }
__attribute__((weak)) int boot_log_export_put(uint32_t, uint32_t, uint32_t, const void *, uint32_t) { return 0; }
__attribute__((weak)) volatile uint32_t native_gpu_dcvs[15] = {};
}

namespace planck_gpu {

static inline uint32_t rd32(uintptr_t base, uint32_t byte_off) {
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + byte_off);
    __asm__ volatile("dmb ld" ::: "memory");
    return v;
}

static inline void wr32(uintptr_t base, uint32_t byte_off, uint32_t v) {
    __asm__ volatile("dmb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(base + byte_off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline void wr64(uintptr_t base, uint32_t byte_off, uint64_t v) {
    __asm__ volatile("dmb st" ::: "memory");
    *reinterpret_cast<volatile uint64_t *>(base + byte_off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline uint64_t rd64(uintptr_t base, uint32_t byte_off) {
    uint64_t v = *reinterpret_cast<volatile uint64_t *>(base + byte_off);
    __asm__ volatile("dmb ld" ::: "memory");
    return v;
}

static inline void dcache_civac(const void *ptr, size_t len) {
    uintptr_t p = reinterpret_cast<uintptr_t>(ptr) & ~63ul;
    uintptr_t end = reinterpret_cast<uintptr_t>(ptr) + len;
    __asm__ volatile("dsb ish" ::: "memory");
    for (; p < end; p += 64) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline uint32_t le32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

static inline uint16_t le16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

// ---------------------------------------------------------------------------
// SDM845 / SDM850 Physical Address Map (sdm845.dtsi + sdm850-huawei-matebook-e-2019.dts)
// ---------------------------------------------------------------------------
static constexpr uintptr_t kPhysGcc       = 0x00100000ul;
static constexpr size_t    kSizeGcc       = 0x00090000ul;
static constexpr uintptr_t kPhysGpu       = 0x05000000ul;
static constexpr size_t    kSizeGpu       = 0x00040000ul;
static constexpr uintptr_t kPhysSmmu      = 0x05040000ul;
static constexpr size_t    kSizeSmmu      = 0x00010000ul;
static constexpr uintptr_t kPhysGmu       = 0x0506a000ul;
static constexpr size_t    kSizeGmu       = 0x00030000ul; // RSCC at +0x23000
static constexpr uintptr_t kPhysGpucc     = 0x05090000ul;
static constexpr size_t    kSizeGpucc     = 0x00009000ul;
static constexpr uintptr_t kPhysPdc       = 0x0b280000ul;
static constexpr size_t    kSizePdc       = 0x00010000ul;
static constexpr uintptr_t kPhysPdcSeq    = 0x0b480000ul;
static constexpr size_t    kSizePdcSeq    = 0x00010000ul;
static constexpr uintptr_t kPhysCmdDb     = 0x85fe0000ul;
static constexpr size_t    kSizeCmdDb     = 0x00020000ul;
static constexpr uint64_t  kZapPhys       = 0x8df5a000ull; // sdm850-huawei-matebook-e-2019.dts zap_shader_region
static constexpr uint64_t  kZapBytes      = 0x00005000ull;
static constexpr uint32_t  kGpuPasId      = 13u;
static constexpr uint32_t  kGpuSpiIntid   = 32u + 300u;    // GIC_SPI 300 = INTID 332

// GCC offsets (gcc-sdm845.c)
static constexpr uint32_t kGccDdrssGpuAxi    = 0x44038;
static constexpr uint32_t kGccGpll0Vote      = 0x52004;
static constexpr uint32_t kGccGpuCfgAhb      = 0x71004;
static constexpr uint32_t kGccGpuMemnocGfx   = 0x7100c;
static constexpr uint32_t kGccGpuSnocDvmGfx  = 0x71018;

// GPUCC offsets (gpucc-sdm845.c)
static constexpr uint32_t kGpuccPll0Mode     = 0x0000;
static constexpr uint32_t kGpuccPll0LVal     = 0x0004;
static constexpr uint32_t kGpuccPll1Mode     = 0x0100;
static constexpr uint32_t kGpuccGxGdscr      = 0x100c;
static constexpr uint32_t kGpuccCxGdscr      = 0x106c;
static constexpr uint32_t kGpuccCxGmuClk     = 0x1098;
static constexpr uint32_t kGpuccCxoClk       = 0x109c;
static constexpr uint32_t kGpuccGmuRcgr      = 0x1120;
static constexpr uint32_t kGpuccCxGdsHwCtrl  = 0x1540;

// GMU dword offsets relative to GMU base (0x0506a000 = GPU + 0x1a800 dwords)
static constexpr uint32_t kGmuGxSptpracClkCtrl     = 0x0080; // 0x1a880 - 0x1a800
static constexpr uint32_t kGmuGxSptpracPwrCtrl     = 0x0081;
static constexpr uint32_t kGmuCm3ItcmStart         = 0x0c00;
static constexpr uint32_t kGmuCm3DtcmStart         = 0x1c00;
static constexpr uint32_t kGmuBootSlumberOpt       = 0x23f8;
static constexpr uint32_t kGmuGxVoteIdx            = 0x23f9;
static constexpr uint32_t kGmuMxVoteIdx            = 0x23fa;
static constexpr uint32_t kGmuDcvsAckOption        = 0x23fc;
static constexpr uint32_t kGmuDcvsPerfSetting      = 0x23fd;
static constexpr uint32_t kGmuDcvsBwSetting        = 0x23fe;
static constexpr uint32_t kGmuDcvsReturn           = 0x23ff;
static constexpr uint32_t kGmuCoreFwVersion        = 0x2bf8;
static constexpr uint32_t kGmuIcacheConfig         = 0x4c00;
static constexpr uint32_t kGmuDcacheConfig         = 0x4c01;
static constexpr uint32_t kGmuSysBusConfig         = 0x4c0f;
static constexpr uint32_t kGmuCm3Sysreset          = 0x5000;
static constexpr uint32_t kGmuCm3BootConfig        = 0x5001;
static constexpr uint32_t kGmuCm3FwInitResult      = 0x501c;
static constexpr uint32_t kGmuCm3Cfg               = 0x502d;
static constexpr uint32_t kGmuPwrCtrEnable         = 0x5040;
static constexpr uint32_t kGmuPwrCtrSelect0        = 0x5041;
static constexpr uint32_t kGmuPwrColInterFrameCtrl = 0x50c0;
static constexpr uint32_t kGmuSptpracPwrClkStatus  = 0x50d0;
static constexpr uint32_t kGmuRpmhCtrl             = 0x50e8;
static constexpr uint32_t kGmuRpmhPowerState       = 0x50ec;
static constexpr uint32_t kGmuPwrColCpMsg          = 0x5100;
static constexpr uint32_t kGmuPwrColCpResp         = 0x5101;
static constexpr uint32_t kGmuHfiCtrlStatus        = 0x5180;
static constexpr uint32_t kGmuHfiSfrAddr           = 0x5182;
static constexpr uint32_t kGmuHfiQtblInfo          = 0x5184;
static constexpr uint32_t kGmuHfiQtblAddr          = 0x5185;
static constexpr uint32_t kGmuHfiCtrlInit          = 0x5186;
static constexpr uint32_t kGmuGmu2HostIntrClr      = 0x5191;
static constexpr uint32_t kGmuGmu2HostIntrInfo     = 0x5192;
static constexpr uint32_t kGmuGmu2HostIntrMask     = 0x5193;
static constexpr uint32_t kGmuHost2GmuIntrSet      = 0x5194;
static constexpr uint32_t kGmuGeneral7             = 0x51cc;
static constexpr uint32_t kGmuAoHostIntrClr        = 0x9304;
static constexpr uint32_t kGmuAoHostIntrStatus     = 0x9305;
static constexpr uint32_t kGmuAoHostIntrMask       = 0x9306;
static constexpr uint32_t kGmuRsccControlReq       = 0x9307;
static constexpr uint32_t kGmuRsccControlAck       = 0x9308;
static constexpr uint32_t kGmuAoCgcModeCntl        = 0x9309;
static constexpr uint32_t kGmuAoCgcDelayCntl       = 0x930a;
static constexpr uint32_t kGmuAoCgcHystCntl        = 0x930b;
static constexpr uint32_t kGmuAoGpuCxBusyMask      = 0x930e;
static constexpr uint32_t kGmuAhbFenceRange0       = 0x9311;

// RSCC dword offsets relative to GMU + 0x23000
static constexpr uint32_t kRsccRscStatus0Drv0      = 0x004;
static constexpr uint32_t kRsccPdcSeqStartAddr     = 0x008;
static constexpr uint32_t kRsccPdcMatchValueLo     = 0x009;
static constexpr uint32_t kRsccPdcMatchValueHi     = 0x00a;
static constexpr uint32_t kRsccPdcSlaveIdDrv0      = 0x00b;
static constexpr uint32_t kRsccHiddenTcsCmd0Addr   = 0x00d;
static constexpr uint32_t kRsccHiddenTcsCmd0Data   = 0x00e;
static constexpr uint32_t kRsccOverrideStartAddr   = 0x100;
static constexpr uint32_t kRsccSeqBusyDrv0         = 0x101;
static constexpr uint32_t kRsccSeqMem0Drv0         = 0x180;

// PDC dword offsets relative to PDC base (0x0b280000)
static constexpr uint32_t kPdcGpuEnablePdc         = 0x1140;
static constexpr uint32_t kPdcGpuSeqStartAddr      = 0x1148;
static constexpr uint32_t kPdcGpuTcs1Control       = 0x1572;
static constexpr uint32_t kPdcGpuTcs1CmdEnable     = 0x1573;
static constexpr uint32_t kPdcGpuTcs1CmdWait       = 0x1574;
static constexpr uint32_t kPdcGpuTcs1Cmd0Msgid     = 0x1575;
static constexpr uint32_t kPdcGpuTcs1Cmd0Addr      = 0x1576;
static constexpr uint32_t kPdcGpuTcs1Cmd0Data      = 0x1577;
static constexpr uint32_t kPdcGpuTcs3Control       = 0x15d6;
static constexpr uint32_t kPdcGpuTcs3CmdEnable     = 0x15d7;
static constexpr uint32_t kPdcGpuTcs3CmdWait       = 0x15d8;
static constexpr uint32_t kPdcGpuTcs3Cmd0Msgid     = 0x15d9;
static constexpr uint32_t kPdcGpuTcs3Cmd0Addr      = 0x15da;
static constexpr uint32_t kPdcGpuTcs3Cmd0Data      = 0x15db;

// GPU dword offsets relative to GPU base (0x05000000)
static constexpr uint32_t kGpuRbbmStatus           = 0x0210;
static constexpr uint32_t kGpuRbbmStatus1          = 0x0211;
static constexpr uint32_t kGpuRbbmStatus2          = 0x0212;
static constexpr uint32_t kGpuRbbmStatus3          = 0x0213;

// GMU IOVA assignments
static constexpr uint32_t kIovaDebug               = 0x60004000u;
static constexpr uint32_t kIovaLog                 = 0x60008000u;
static constexpr uint32_t kIovaHfi                 = 0x6000c000u;

// Persistent driver state (retained for GPU lifetime)
static uintptr_t g_gpu_va  = 0;
static uintptr_t g_gmu_va  = 0;
static uintptr_t g_smmu_va = 0;

static uint64_t g_smmu_l1[512] __attribute__((aligned(4096)));
static uint64_t g_smmu_l2[512] __attribute__((aligned(4096)));
static uint64_t g_smmu_l3[512] __attribute__((aligned(4096)));
static uint8_t  g_gmu_debug[16384] __attribute__((aligned(4096)));
static uint8_t  g_gmu_log[16384]   __attribute__((aligned(4096)));
static uint8_t  g_gmu_hfi[16384]   __attribute__((aligned(4096)));
static uintptr_t g_hfi_io_page[4];

static NativeAdrenoGpuBuffer g_nb[GpuBufferCount];
static OSSharedPtr<IOMemoryMap> g_nb_maps[5];
static volatile uint8_t *g_nb_cpu[5];
static NativeAdrenoRing   *g_ring   = nullptr;
static NativeAdrenoCpInit *g_cpinit = nullptr;
static NativeAdrenoSubmit *g_submit = nullptr;
static NativeAdrenoTimer  *g_timer  = nullptr;
static IOBufferMemoryDescriptor *g_zap_meta = nullptr;

static volatile uint32_t g_irq_count  = 0;
static volatile uint32_t g_irq_seen   = 0;
static volatile uint32_t g_irq_last   = 0;
static volatile uint32_t g_irq_repeat = 0;
static volatile uint32_t g_irq_masked = 0;
static volatile bool     g_irq_attached = false;

static inline uint32_t hfi_rd32(uint32_t byte_off) {
    return rd32(g_hfi_io_page[byte_off >> 12], byte_off & 0xfffu);
}

static inline void hfi_wr32(uint32_t byte_off, uint32_t val) {
    wr32(g_hfi_io_page[byte_off >> 12], byte_off & 0xfffu, val);
}

static inline uint32_t gpu_rd(uint32_t dword) { return rd32(g_gpu_va, dword * 4u); }
static inline void     gpu_wr(uint32_t dword, uint32_t val) { wr32(g_gpu_va, dword * 4u, val); }
static inline void     gpu_wr64(uint32_t dword, uint64_t val) {
    gpu_wr(dword, static_cast<uint32_t>(val));
    gpu_wr(dword + 1u, static_cast<uint32_t>(val >> 32));
}

// ---------------------------------------------------------------------------
// NativeAdrenoRing / Timer IO + Cache + Clock Callbacks
// ---------------------------------------------------------------------------
static int na_write32(void *, uint32_t reg, uint32_t val) {
    if (!g_gpu_va || reg * 4u >= kSizeGpu) return 1;
    gpu_wr(reg, val);
    return 0;
}

static int na_read32(void *, uint32_t reg, uint32_t *val) {
    if (!g_gpu_va || !val || reg * 4u >= kSizeGpu) return 1;
    *val = gpu_rd(reg);
    return 0;
}

static int na_barrier(void *) {
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}

static int na_cache_publish(void *, const volatile uint32_t *, size_t) {
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}

static int na_cache_acquire(void *, volatile uint32_t *, size_t) {
    __asm__ volatile("dmb ld" ::: "memory");
    return 0;
}

static uint64_t na_now_us(void *) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ull;
}

static int na_idle(void *) {
    if (g_irq_attached) {
        const uint32_t before = __atomic_load_n(&g_irq_count, __ATOMIC_ACQUIRE);
        assert_wait_timeout(reinterpret_cast<event_t>(const_cast<uint32_t *>(&g_irq_count)),
                            THREAD_ABORTSAFE, 100, 1000u /* us -> ns */);
        if (__atomic_load_n(&g_irq_count, __ATOMIC_ACQUIRE) != before) {
            clear_wait(current_thread(), THREAD_AWAKENED);
            return 0;
        }
        const wait_result_t wr = thread_block(THREAD_CONTINUE_NULL);
        return (wr == THREAD_INTERRUPTED) ? 1 : 0;
    } else {
        delay(50);
    }
    return 0;
}

static const NativeAdrenoRingIo    g_rio    = { nullptr, na_write32, na_read32, na_barrier, nullptr, nullptr };
static const NativeAdrenoRingCache g_rcache = { nullptr, na_cache_publish, na_cache_acquire };
static const NativeAdrenoRingClock g_rclock = { nullptr, na_now_us, na_idle };
static const NativeAdrenoTimeIo    g_tio    = { nullptr, na_read32 };

// ---------------------------------------------------------------------------
// AOP Command DB Parser
// ---------------------------------------------------------------------------
struct ArcTable { uint16_t vals[16]; uint32_t count; };
struct CmdDbInfo {
    bool valid;
    ArcTable gfx, mx, cx;
    uint32_t addr_sh0, addr_mc0, addr_acv, addr_cn0;
};

static bool id_equals(const uint8_t id[8], const char *name) {
    for (unsigned i = 0; i < 8; ++i) {
        if (id[i] != static_cast<uint8_t>(name[i])) return false;
        if (name[i] == 0) return true;
    }
    return true;
}

static uint16_t cmddb_rd16(uintptr_t base, uint32_t off) {
    uint32_t w = rd32(base, off & ~3u);
    return static_cast<uint16_t>((off & 2u) ? (w >> 16) : (w & 0xffffu));
}

static void cmddb_copy_bytes(uintptr_t base, uint32_t off, uint8_t *dst, uint32_t len) {
    for (uint32_t i = 0; i < len; ++i) {
        uint32_t w = rd32(base, (off + i) & ~3u);
        dst[i] = static_cast<uint8_t>((w >> (((off + i) & 3u) * 8u)) & 0xffu);
    }
}

static void parse_arc_table(uintptr_t base, uint32_t off, uint32_t len, ArcTable *out) {
    out->count = 0;
    uint32_t n = len / 2;
    if (n > 16) n = 16;
    for (uint32_t i = 0; i < n; ++i) out->vals[i] = cmddb_rd16(base, off + i * 2);
    while (n > 0 && out->vals[n - 1] == 0) --n;
    out->count = n;
}

static CmdDbInfo parse_cmd_db(uintptr_t db_va) {
    CmdDbInfo info = {};
    uint32_t ver = rd32(db_va, 0);
    uint32_t magic = rd32(db_va, 4);
    printf("PlanckGpu: cmd-db @ 0x%lx ver=0x%x magic=0x%x\n",
           static_cast<unsigned long>(kPhysCmdDb), ver, magic);
    if (magic != 0x0c0330dbu) return info;

    static constexpr uint32_t kDataOff = 144;
    for (uint32_t s = 0; s < 8; ++s) {
        uint32_t rec = 8 + s * 16;
        uint16_t slv_id  = cmddb_rd16(db_va, rec + 0);
        uint16_t hdr_off = cmddb_rd16(db_va, rec + 2);
        uint16_t dat_off = cmddb_rd16(db_va, rec + 4);
        uint16_t cnt     = cmddb_rd16(db_va, rec + 6);
        if (!slv_id) break;
        uint32_t entries_at = kDataOff + hdr_off;
        if (entries_at + static_cast<uint32_t>(cnt) * 24u > kSizeCmdDb) break;

        for (uint32_t i = 0; i < cnt; ++i) {
            uint32_t e = entries_at + i * 24u;
            uint8_t id[8];
            cmddb_copy_bytes(db_va, e, id, 8);
            uint32_t addr = rd32(db_va, e + 16);
            uint16_t len  = cmddb_rd16(db_va, e + 20);
            uint16_t aoff = cmddb_rd16(db_va, e + 22);
            uint32_t aux  = kDataOff + dat_off + aoff;
            if (aux + len > kSizeCmdDb) continue;

            if (id_equals(id, "gfx.lvl") && info.gfx.count == 0) parse_arc_table(db_va, aux, len, &info.gfx);
            else if (id_equals(id, "mx.lvl") && info.mx.count == 0) parse_arc_table(db_va, aux, len, &info.mx);
            else if (id_equals(id, "cx.lvl") && info.cx.count == 0) parse_arc_table(db_va, aux, len, &info.cx);
            else if (id_equals(id, "SH0")) info.addr_sh0 = addr;
            else if (id_equals(id, "MC0")) info.addr_mc0 = addr;
            else if (id_equals(id, "ACV")) info.addr_acv = addr;
            else if (id_equals(id, "CN0")) info.addr_cn0 = addr;
        }
    }
    info.valid = (info.gfx.count > 0 && info.mx.count > 0 && info.cx.count > 0);
    return info;
}

static uint32_t arc_find_idx(const ArcTable &t, uint32_t level) {
    for (uint32_t i = 0; i < t.count; ++i) if (t.vals[i] >= level) return i;
    return t.count - 1u;
}

static uint32_t build_arc_vote(const ArcTable &pri, const ArcTable &sec, uint32_t level) {
    uint32_t pi = arc_find_idx(pri, level);
    uint32_t si = arc_find_idx(sec, pri.vals[pi]);
    return (static_cast<uint32_t>(pri.vals[pi]) << 16) | (si << 8) | pi;
}

// ---------------------------------------------------------------------------
// RCG2 Clock Update Helper
// ---------------------------------------------------------------------------
static bool rcg2_set(uintptr_t gpucc_va, uint32_t rcgr, uint32_t sel, uint32_t hid) {
    uint32_t cmd = rd32(gpucc_va, rcgr);
    wr32(gpucc_va, rcgr, cmd | (1u << 1));
    bool ok = false;
    for (int i = 0; i < 500; ++i) {
        cmd = rd32(gpucc_va, rcgr);
        if (!(cmd & (1u << 31))) { ok = true; break; }
        delay(1);
    }
    if (!ok) return false;
    uint32_t cfg = rd32(gpucc_va, rcgr + 4);
    cfg = (cfg & ~0x71fu) | ((sel & 7u) << 8) | (hid & 0x1fu);
    wr32(gpucc_va, rcgr + 4, cfg);
    cmd = rd32(gpucc_va, rcgr);
    wr32(gpucc_va, rcgr, cmd | 1u);
    ok = false;
    for (int i = 0; i < 500; ++i) {
        cmd = rd32(gpucc_va, rcgr);
        if (!(cmd & 1u)) { ok = true; break; }
        delay(1);
    }
    if (!ok) return false;
    wr32(gpucc_va, rcgr, cmd & ~(1u << 1));
    return true;
}

// ---------------------------------------------------------------------------
// SMMU v2 Helper for GMU SID 5 (SMR[4] -> CB4, leaving SMR[0] -> CB0 for GPU!)
// ---------------------------------------------------------------------------
static void map_smmu_4k_range(uint32_t iova_base, const void *kva_base, uint32_t pages) {
    static constexpr uint64_t kLeafFlags =
        (1ull << 10) | (2ull << 8) | (1ull << 6) | (0ull << 2) | 0x3ull;
    for (uint32_t p = 0; p < pages; ++p) {
        uint32_t va = iova_base + p * 4096u;
        uint32_t l3_idx = (va >> 12) & 0x1ffu;
        uint64_t pa = kvtophys(reinterpret_cast<uintptr_t>(kva_base) + p * 4096u);
        g_smmu_l3[l3_idx] = (pa & ~0xfffull) | kLeafFlags;
    }
}

static bool setup_gmu_smmu(uintptr_t smmu_va, uint32_t *out_cb_idx, uint32_t *out_cb_off) {
    uint32_t id0  = rd32(smmu_va, 0x020);
    uint32_t id1  = rd32(smmu_va, 0x024);
    uint32_t id2  = rd32(smmu_va, 0x028);

    uint32_t page_shift = (id1 >> 31) ? 16u : 12u;
    uint32_t num_pages  = 1u << (((id1 >> 28) & 7u) + 1u);
    uint32_t stride     = 1u << page_shift;
    uint32_t num_cb     = id1 & 0xffu;
    uint32_t num_smr    = id0 & 0xffu;
    bool exids          = ((id0 >> 8) & 1u) != 0;
    uint32_t pa_code    = (id2 >> 4) & 0xfu;

    if (num_cb < 2 || num_smr < 2 || 2u * num_pages * stride > kSizeSmmu) return false;

    memset(g_smmu_l1, 0, sizeof(g_smmu_l1));
    memset(g_smmu_l2, 0, sizeof(g_smmu_l2));
    memset(g_smmu_l3, 0, sizeof(g_smmu_l3));
    memset(g_gmu_debug, 0, sizeof(g_gmu_debug));
    memset(g_gmu_log, 0, sizeof(g_gmu_log));
    memset(g_gmu_hfi, 0, sizeof(g_gmu_hfi));

    uint64_t l1_pa = kvtophys(reinterpret_cast<uintptr_t>(g_smmu_l1));
    uint64_t l2_pa = kvtophys(reinterpret_cast<uintptr_t>(g_smmu_l2));
    uint64_t l3_pa = kvtophys(reinterpret_cast<uintptr_t>(g_smmu_l3));

    g_smmu_l1[1]     = (l2_pa & ~0xfffull) | 0x3ull;
    g_smmu_l2[0x100] = (l3_pa & ~0xfffull) | 0x3ull;
    map_smmu_4k_range(kIovaDebug, g_gmu_debug, 4);
    map_smmu_4k_range(kIovaLog,   g_gmu_log,   4);
    map_smmu_4k_range(kIovaHfi,   g_gmu_hfi,   4);

    dcache_civac(g_smmu_l1, sizeof(g_smmu_l1));
    dcache_civac(g_smmu_l2, sizeof(g_smmu_l2));
    dcache_civac(g_smmu_l3, sizeof(g_smmu_l3));
    dcache_civac(g_gmu_debug, sizeof(g_gmu_debug));
    dcache_civac(g_gmu_log, sizeof(g_gmu_log));
    dcache_civac(g_gmu_hfi, sizeof(g_gmu_hfi));

    for (uint32_t p = 0; p < 4; ++p) {
        uint64_t hfi_pa = kvtophys(reinterpret_cast<uintptr_t>(g_gmu_hfi) + p * 4096u);
        g_hfi_io_page[p] = ml_io_map(static_cast<uintptr_t>(hfi_pa), 4096);
        if (!g_hfi_io_page[p]) return false;
    }

    // Use top bank (CB4) & top SMR (SMR[4]) for GMU SID 5, leaving CB0 & SMR[0] free for GPU!
    uint32_t chosen_cb  = num_cb - 1u;
    uint32_t chosen_smr = num_smr - 1u;
    static constexpr uint32_t kGmuSid = 5u;
    uint32_t gr1    = stride;
    uint32_t cb_off = (num_pages + chosen_cb) * stride;
    uint32_t asid   = chosen_cb + 1u;

    wr32(smmu_va, cb_off + 0x00, 0);
    wr32(smmu_va, gr1 + 0x800 + chosen_cb * 4u, 1u);
    wr32(smmu_va, gr1 + chosen_cb * 4u, 0x1f300u);
    wr32(smmu_va, cb_off + 0x10, (7u << 15) | (1u << 4) | pa_code);
    wr32(smmu_va, cb_off + 0x30, (2u << 30) | 0x2000u | (64u - 32u) | (1u << 23));
    wr64(smmu_va, cb_off + 0x20, (static_cast<uint64_t>(asid) << 48) | (l1_pa & ~0xfffull));
    wr64(smmu_va, cb_off + 0x28, (static_cast<uint64_t>(asid) << 48));
    wr32(smmu_va, cb_off + 0x38, 0xff44u);
    wr32(smmu_va, cb_off + 0x3c, 0u);
    wr32(smmu_va, cb_off + 0x58, ~0u);
    wr32(smmu_va, cb_off + 0x618, 0u);
    wr32(smmu_va, cb_off + 0x7f0, ~0u);
    for (int i = 0; i < 1000 && (rd32(smmu_va, cb_off + 0x7f4) & 1u); ++i) delay(1);
    wr32(smmu_va, cb_off + 0x00, 0x1067u);

    uint32_t smr_val  = (exids ? 0u : (1u << 31)) | kGmuSid;
    uint32_t s2cr_val = (exids ? (1u << 10) : 0u) | chosen_cb;
    wr32(smmu_va, 0x800 + chosen_smr * 4u, smr_val);
    wr32(smmu_va, 0xc00 + chosen_smr * 4u, s2cr_val);

    uint32_t sctlr_rb = rd32(smmu_va, cb_off + 0x00);
    printf("PlanckGpu: [M4] GMU SMMU SID=%u -> CB%u SMR[%u]=0x%x S2CR=0x%x sctlr=0x%x\n",
           kGmuSid, chosen_cb, chosen_smr, smr_val, s2cr_val, sctlr_rb);
    *out_cb_idx = chosen_cb;
    *out_cb_off = cb_off;
    return (sctlr_rb & 1u) != 0;
}

// ---------------------------------------------------------------------------
// Legacy HFI v1 Queue Engine
// ---------------------------------------------------------------------------
static uint32_t g_hfi_seq = 0;

static void hfi_init_legacy() {
    hfi_wr32(0,  0u);
    hfi_wr32(4,  168u);
    hfi_wr32(8,  24u >> 2);
    hfi_wr32(12, 48u >> 2);
    hfi_wr32(16, 3u);
    hfi_wr32(20, 3u);
    static const uint32_t q_ids[3] = { 0u, 4u, 5u };
    for (uint32_t q = 0; q < 3; ++q) {
        uint32_t h = 24u + q * 48u;
        uint32_t q_iova = kIovaHfi + (q + 1u) * 4096u;
        hfi_wr32(h +  0, 1u);
        hfi_wr32(h +  4, q_iova);
        hfi_wr32(h +  8, (10u << 8) | q_ids[q]);
        hfi_wr32(h + 12, 4096u >> 2);
        hfi_wr32(h + 16, 0u);
        hfi_wr32(h + 20, 0u);
        hfi_wr32(h + 24, 1u);
        hfi_wr32(h + 28, 1u);
        hfi_wr32(h + 32, 1u);
        hfi_wr32(h + 36, 0u);
        hfi_wr32(h + 40, 0u);
        hfi_wr32(h + 44, 0u);
    }
    g_hfi_seq = 0;
}

static bool hfi_send_legacy(uintptr_t gmu_va, uint32_t id, uint32_t *words, uint32_t dwords,
                            uint32_t *resp_payload, uint32_t resp_max_words, uint32_t *out_err) {
    if (out_err) *out_err = 0;
    uint32_t seq = (++g_hfi_seq) % 0xfffu;
    if (seq == 0) seq = (++g_hfi_seq) % 0xfffu;
    words[0] = (seq << 20) | (0u << 16) | ((dwords & 0xffu) << 8) | (id & 0xffu);

    uint32_t cmd_hdr = 24u, cmd_sz = hfi_rd32(cmd_hdr + 12), widx = hfi_rd32(cmd_hdr + 44);
    for (uint32_t i = 0; i < dwords; ++i) {
        hfi_wr32(4096u + widx * 4u, words[i]);
        widx = (widx + 1u) % cmd_sz;
    }
    hfi_wr32(cmd_hdr + 44, widx);
    wr32(gmu_va, kGmuHost2GmuIntrSet * 4u, 1u);

    uint32_t resp_hdr = 24u + 48u, resp_sz = hfi_rd32(resp_hdr + 12);
    for (int tries = 0; tries < 5000; ++tries) {
        uint32_t info = rd32(gmu_va, kGmuGmu2HostIntrInfo * 4u);
        uint32_t r_ridx = hfi_rd32(resp_hdr + 40);
        uint32_t r_widx = hfi_rd32(resp_hdr + 44);
        if ((info & 1u) || (r_ridx != r_widx)) {
            if (info & 1u) wr32(gmu_va, kGmuGmu2HostIntrClr * 4u, 1u);
            while (r_ridx != r_widx) {
                uint32_t pkt_hdr = hfi_rd32(8192u + r_ridx * 4u);
                uint32_t pkt_id  = pkt_hdr & 0xffu;
                uint32_t pkt_dw  = (pkt_hdr >> 8) & 0xffu;
                if (pkt_dw == 0 || pkt_dw > 64) return false;
                uint32_t buf[64];
                for (uint32_t i = 0; i < pkt_dw; ++i) {
                    buf[i] = hfi_rd32(8192u + r_ridx * 4u);
                    r_ridx = (r_ridx + 1u) % resp_sz;
                }
                hfi_wr32(resp_hdr + 40, r_ridx);
                if (pkt_id == 100u) { r_widx = hfi_rd32(resp_hdr + 44); continue; }
                uint32_t ret_seq = (pkt_dw > 1) ? ((buf[1] >> 20) & 0xfffu) : 0u;
                uint32_t err     = (pkt_dw > 2) ? buf[2] : 0u;
                if (ret_seq == seq) {
                    if (out_err) *out_err = err;
                    if (resp_payload && resp_max_words > 0 && pkt_dw > 3) {
                        uint32_t n = pkt_dw - 3u;
                        if (n > resp_max_words) n = resp_max_words;
                        for (uint32_t k = 0; k < n; ++k) resp_payload[k] = buf[3 + k];
                    }
                    return (err == 0);
                }
                r_widx = hfi_rd32(resp_hdr + 44);
            }
        }
        delay(100);
    }
    return false;
}

// ---------------------------------------------------------------------------
// Stage 2: A630 HWCG (106 entries) + A630 CP_PROTECT (32 entries) + hw_init
// Verified verbatim against Linux mainline a6xx_catalog.c + a6xx_gpu.c + a6xx.xml
// ---------------------------------------------------------------------------
static const uint32_t kA630Hwcg[][2] = {
    {0x00b0, 0x22222222}, {0x00b1, 0x22222222}, {0x00b2, 0x22222222}, {0x00b3, 0x22222222}, // SP0..3 CNTL
    {0x00b4, 0x02022220}, {0x00b5, 0x02022220}, {0x00b6, 0x02022220}, {0x00b7, 0x02022220}, // SP0..3 CNTL2
    {0x00b8, 0x00000080}, {0x00b9, 0x00000080}, {0x00ba, 0x00000080}, {0x00bb, 0x00000080}, // SP0..3 DELAY
    {0x00bc, 0x0000f3cf}, {0x00bd, 0x0000f3cf}, {0x00be, 0x0000f3cf}, {0x00bf, 0x0000f3cf}, // SP0..3 HYST
    {0x00c0, 0x02222222}, {0x00c1, 0x02222222}, {0x00c2, 0x02222222}, {0x00c3, 0x02222222}, // TP0..3 CNTL
    {0x00c4, 0x22222222}, {0x00c5, 0x22222222}, {0x00c6, 0x22222222}, {0x00c7, 0x22222222}, // TP0..3 CNTL2
    {0x00c8, 0x22222222}, {0x00c9, 0x22222222}, {0x00ca, 0x22222222}, {0x00cb, 0x22222222}, // TP0..3 CNTL3
    {0x00cc, 0x00022222}, {0x00cd, 0x00022222}, {0x00ce, 0x00022222}, {0x00cf, 0x00022222}, // TP0..3 CNTL4
    {0x00e0, 0x77777777}, {0x00e1, 0x77777777}, {0x00e2, 0x77777777}, {0x00e3, 0x77777777}, // TP0..3 HYST
    {0x00e4, 0x77777777}, {0x00e5, 0x77777777}, {0x00e6, 0x77777777}, {0x00e7, 0x77777777}, // TP0..3 HYST2
    {0x00e8, 0x77777777}, {0x00e9, 0x77777777}, {0x00ea, 0x77777777}, {0x00eb, 0x77777777}, // TP0..3 HYST3
    {0x00ec, 0x00077777}, {0x00ed, 0x00077777}, {0x00ee, 0x00077777}, {0x00ef, 0x00077777}, // TP0..3 HYST4
    {0x00d0, 0x11111111}, {0x00d1, 0x11111111}, {0x00d2, 0x11111111}, {0x00d3, 0x11111111}, // TP0..3 DELAY
    {0x00d4, 0x11111111}, {0x00d5, 0x11111111}, {0x00d6, 0x11111111}, {0x00d7, 0x11111111}, // TP0..3 DELAY2
    {0x00d8, 0x11111111}, {0x00d9, 0x11111111}, {0x00da, 0x11111111}, {0x00db, 0x11111111}, // TP0..3 DELAY3
    {0x00dc, 0x00011111}, {0x00dd, 0x00011111}, {0x00de, 0x00011111}, {0x00df, 0x00011111}, // TP0..3 DELAY4
    {0x010b, 0x22222222}, {0x010c, 0x22222222}, {0x010d, 0x22222222}, {0x010e, 0x00222222}, // UCHE CNTL..4
    {0x0110, 0x00000004}, {0x010f, 0x00000002},                                             // UCHE HYST, DELAY
    {0x00f0, 0x22222222}, {0x00f1, 0x22222222}, {0x00f2, 0x22222222}, {0x00f3, 0x22222222}, // RB0..3 CNTL
    {0x00f4, 0x00002222}, {0x00f5, 0x00002222}, {0x00f6, 0x00002222}, {0x00f7, 0x00002222}, // RB0..3 CNTL2
    {0x00f8, 0x00002220}, {0x00f9, 0x00002220}, {0x00fa, 0x00002220}, {0x00fb, 0x00002220}, // CCU0..3 CNTL
    {0x0100, 0x00040f00}, {0x0101, 0x00040f00}, {0x0102, 0x00040f00}, {0x0103, 0x00040f00}, // RB_CCU0..3 HYST
    {0x0104, 0x05022022}, {0x0105, 0x00005555}, {0x0106, 0x00000011}, {0x0107, 0x00445044}, // RAC
    {0x0108, 0x04222222}, {0x0114, 0x00222222}, {0x0111, 0x00002222},                       // TSE_RAS_RBBM, GPC, VFD
    {0x010a, 0x00000000}, {0x0116, 0x04104004}, {0x0113, 0x00000000},                       // HYST
    {0x011c, 0x00000000}, {0x0109, 0x00004000}, {0x0115, 0x00000200}, {0x0112, 0x00002222}, // DELAY
    {0x0117, 0x00000002}, {0x011b, 0x00002222},                                             // HLSQ
    {0x0118, 0x00000222}, {0x0119, 0x00000111}, {0x011a, 0x00000555},                       // GMU_GX
};

static constexpr uint32_t prot_rdonly(uint32_t reg, uint32_t len) { return ((len & 0x3fffu) << 18) | (reg & 0x3ffffu); }
static constexpr uint32_t prot_nordwr(uint32_t reg, uint32_t len) { return (1u << 31) | prot_rdonly(reg, len); }

static constexpr uint32_t kA630Protect[32] = {
    prot_rdonly(0x00000, 0x04ff), prot_rdonly(0x00501, 0x0005), prot_rdonly(0x0050b, 0x02f4), prot_nordwr(0x0050e, 0x0000),
    prot_nordwr(0x00510, 0x0000), prot_nordwr(0x00534, 0x0000), prot_nordwr(0x00800, 0x0082), prot_nordwr(0x008a0, 0x0008),
    prot_nordwr(0x008ab, 0x0024), prot_rdonly(0x008de, 0x00ae), prot_nordwr(0x00900, 0x004d), prot_nordwr(0x0098d, 0x0272),
    prot_nordwr(0x00e00, 0x0001), prot_nordwr(0x00e03, 0x000c), prot_nordwr(0x03c00, 0x00c3), prot_rdonly(0x03cc4, 0x1fff),
    prot_nordwr(0x08630, 0x01cf), prot_nordwr(0x08e00, 0x0000), prot_nordwr(0x08e08, 0x0000), prot_nordwr(0x08e50, 0x001f),
    prot_nordwr(0x09624, 0x01db), prot_nordwr(0x09e70, 0x0001), prot_nordwr(0x09e78, 0x0187), prot_nordwr(0x0a630, 0x01cf),
    prot_nordwr(0x0ae02, 0x0000), prot_nordwr(0x0ae50, 0x032f), prot_nordwr(0x0b604, 0x0000), prot_nordwr(0x0be02, 0x0001),
    prot_nordwr(0x0be20, 0x17df), prot_nordwr(0x0f000, 0x0bff), prot_rdonly(0x0fc00, 0x1fff), prot_nordwr(0x11c00, 0x0000),
};

static bool gmu_oob_gpu_set(uintptr_t gmu_va) {
    // A630 legacy GMU_OOB_GPU_SET: set=16, ack=24, clear=24
    wr32(gmu_va, kGmuHost2GmuIntrSet * 4u, 1u << 16);
    bool ok = false;
    for (int i = 0; i < 100; ++i) {
        if (rd32(gmu_va, kGmuGmu2HostIntrInfo * 4u) & (1u << 24)) { ok = true; break; }
        delay(100);
    }
    wr32(gmu_va, kGmuGmu2HostIntrClr * 4u, 1u << 24);
    return ok;
}

static void a630_set_hwcg(uintptr_t gmu_va) {
    unsigned on = 1;
    PE_parse_boot_argn("planck-gpu-hwcg", &on, sizeof(on));
    wr32(gmu_va, kGmuAoCgcModeCntl  * 4u, on ? 0x00020202u : 0u);
    wr32(gmu_va, kGmuAoCgcDelayCntl * 4u, on ? 0x00010111u : 0u);
    wr32(gmu_va, kGmuAoCgcHystCntl  * 4u, on ? 0x00005555u : 0u);

    uint32_t sptp = rd32(gmu_va, kGmuGxSptpracClkCtrl * 4u);
    wr32(gmu_va, kGmuGxSptpracClkCtrl * 4u, sptp & ~1u);
    for (const auto &r : kA630Hwcg) gpu_wr(r[0], on ? r[1] : 0u);
    sptp = rd32(gmu_va, kGmuGxSptpracClkCtrl * 4u);
    wr32(gmu_va, kGmuGxSptpracClkCtrl * 4u, sptp | 1u);
    gpu_wr(0x00ae, on ? 0x8aa8aa02u : 0u); // A630 RBBM_CLOCK_CNTL
}

static void a630_hw_init(uintptr_t gmu_va) {
    gpu_wr(0xf803, 0);                        // RBBM_SECVID_TSB_CNTL
    gpu_wr64(0xf800, 0); gpu_wr(0xf802, 0);   // TSB_TRUSTED_BASE, _SIZE

    static const uint32_t kAddrMode[] = {
        0x842, 0xc01, 0x8601, 0x8e05, 0x9e01, 0xbe05, 0xa601, 0x9601, 0xe00, 0xae01, 0xb601, 0xf810
    };
    for (uint32_t reg : kAddrMode) gpu_wr(reg, 1u);

    a630_set_hwcg(gmu_va);

    // A630 VBIF (not GBIF!)
    gpu_wr(0x0010, 0x3u);        // RBBM_VBIF_CLIENT_QOS_CNTL
    gpu_wr(0x302a, 0x00000009u); // VBIF_GATE_OFF_WRREQ_EN

    gpu_wr(0x050b, 0xffffffffu); // RBBM_PERFCTR_GPU_BUSY_MASKED
    gpu_wr64(0x0e05, 0x0001ffffffffffc0ull); // UCHE_WRITE_RANGE_MAX
    gpu_wr64(0x0e09, 0x0001fffffffff000ull); // UCHE_TRAP_BASE
    gpu_wr64(0x0e07, 0x0001fffffffff000ull); // UCHE_WRITE_THRU_BASE

    // GMEM 1 MiB at 16 MiB (0x01000000..0x010fffff): clear of NativeAdreno kernel BOs at 0x100000..0x302fff
    gpu_wr64(0x0e0b, 0x01000000ull);
    gpu_wr64(0x0e0d, 0x01000000ull + 0x100000ull - 1ull);

    gpu_wr(0x0e18, 0x804u);      // UCHE_FILTER_CNTL
    gpu_wr(0x0e17, 0x4u);        // UCHE_CACHE_WAYS
    gpu_wr(0x08c2, 0x010000c0u); // A630 CP_ROQ_THRESHOLDS_2
    gpu_wr(0x08c1, 0x8040362cu); // A630 CP_ROQ_THRESHOLDS_1
    gpu_wr(0x08c3, 128u);        // CP_MEM_POOL_SIZE
    gpu_wr(0x9e00, 0x00180000u); // A630 PC_DBG_ECO_CNTL (prim_fifo_threshold)
    gpu_wr(0x098d, 1u);          // CP_AHB_CNTL
    gpu_wr(0x0500, 1u);          // RBBM_PERFCTR_CNTL
    gpu_wr(0x08d0, 0u);          // CP_PERFCTR_CP_SEL(0)

    // A630 UBWC 2.0 (highest_bank_bit=15 -> hbb_lo=2, macrotile_mode=0)
    gpu_wr(0x8e08, 0x4u);        // RB_NC_MODE_CNTL
    gpu_wr(0xb604, 0x4u);        // TPL1_NC_MODE_CNTL
    gpu_wr(0xae02, 0x4u);        // SP_NC_MODE_CNTL
    gpu_wr(0x0e01, 2u << 21);    // UCHE_MODE_CNTL
    gpu_wr(0x0534, 0u);          // RBBM_NC_MODE_CNTL

    gpu_wr(0x001f, (1u << 30) | 0x1fffffu); // RBBM_INTERFACE_HANG_INT_CNTL
    gpu_wr(0x0e19, (1u << 7) | 1u);         // UCHE_CLIENT_PF

    // GMU busy counter
    wr32(gmu_va, kGmuAoGpuCxBusyMask * 4u, 0xff000000u);
    uint32_t sel = rd32(gmu_va, kGmuPwrCtrSelect0 * 4u);
    wr32(gmu_va, kGmuPwrCtrSelect0 * 4u, (sel & ~0xffu) | (1u << 5));
    wr32(gmu_va, kGmuPwrCtrEnable * 4u, 1u);

    // A630 CP_PROTECT (32 entries: 0..30 + slot 31 infinite)
    gpu_wr(0x084f, (1u << 0) | (1u << 1) | (1u << 3));
    for (uint32_t i = 0; i < 32; ++i) gpu_wr(0x0850 + i, kA630Protect[i]);

    gpu_wr(0x0038, NativeAdrenoIrq::maskA6xx()); // RBBM_INT_0_MASK = 0x03d0e242
}

// ---------------------------------------------------------------------------
// Stage 2 M9: QCOM SCM SMC + ZAP Shader (qcdxkmsuc850.mbn, PAS 13 @ 0x8df5a000)
// ---------------------------------------------------------------------------
struct ScmRes { int64_t a0; uint64_t a1; uint32_t resumes; };

static ScmRes scm_call(uint64_t fn, uint64_t arginfo, uint64_t p0, uint64_t p1, uint64_t p2, uint64_t p3 = 0) {
    const boolean_t was = ml_set_interrupts_enabled(FALSE);
    ScmRes out{ -1000, 0, 0 };
    uint64_t first = fn, a6 = 0;
    for (uint32_t resume = 0, busy = 0; resume < 10000; ) {
        register uint64_t x0 asm("x0") = first;
        register uint64_t x1 asm("x1") = arginfo;
        register uint64_t x2 asm("x2") = p0;
        register uint64_t x3 asm("x3") = p1;
        register uint64_t x4 asm("x4") = p2;
        register uint64_t x5 asm("x5") = p3;
        register uint64_t x6 asm("x6") = a6;
        register uint64_t x7 asm("x7") = 0;
        asm volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                     :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
        if (x0 == 1) { first = 1; a6 = x6; ++resume; continue; }
        if (static_cast<int64_t>(x0) == -12 && busy++ < 20) { first = fn; a6 = 0; delay(30000); continue; }
        out = { static_cast<int64_t>(x0), x1, resume };
        break;
    }
    ml_set_interrupts_enabled(was);
    return out;
}

static constexpr uint64_t scm_pil(uint32_t cmd) { return 0x42000000ull | (0x02ull << 8) | cmd; }
static constexpr uint64_t scm_mp(uint32_t cmd)  { return 0x42000000ull | (0x0cull << 8) | cmd; }

static void scm_set_gpu_smmu_aperture(uint32_t cb) {
    // Linux qcom_scm_set_gpu_smmu_aperture: QCOM_SCM_SVC_MP(0x0c), QCOM_SCM_MP_CP_SMMU_APERTURE_ID(0x1b)
    // Probe-only for now: keep native_adreno_cp_aperture[0]=0 (tableMode=1) until
    // NativeAdrenoRing::emitA6xxPrologue() emits CP_SMMU_TABLE_UPDATE on generation_ == 6.
    ScmRes r = scm_call(scm_mp(0x1b), 4u, 0xffff0000ull | (cb & 0xffu),
                        0xffffffffull, 0xffffffffull, 0xffffffffull);
    native_adreno_cp_aperture[1] = static_cast<uint32_t>(r.a0);
    printf("PlanckGpu: [M11] CP SMMU aperture(cb=%u) -> a0=%lld a1=0x%llx resumes=%u (probe-only, tableMode=1)\n",
           cb, static_cast<long long>(r.a0), static_cast<unsigned long long>(r.a1), r.resumes);
}

static bool zap_load() {
#if !PLANCK_HAVE_A630_ZAP_FW
    printf("PlanckGpu: [M9] SKIP qcdxkmsuc850.mbn not embedded\n");
    return false;
#else
    if (kZapPhys + kZapBytes > vm_first_phys && kZapPhys < vm_last_phys) {
        printf("PlanckGpu: [M9] FAIL ZAP phys 0x%llx overlaps XNU RAM [0x%llx..0x%llx]\n",
               static_cast<unsigned long long>(kZapPhys),
               static_cast<unsigned long long>(vm_first_phys),
               static_cast<unsigned long long>(vm_last_phys));
        return false;
    }
    const uint8_t *fw = kPlanckA630ZapFw;
    const uint64_t size = sizeof(kPlanckA630ZapFw);
    if (size < 52 || fw[0] != 0x7f || fw[1] != 'E' || fw[2] != 'L' || fw[3] != 'F' || fw[4] != 1) return false;
    const uint32_t phoff = le32(fw + 28);
    const unsigned phent = le16(fw + 42), phnum = le16(fw + 44);
    if (phent != 32 || phnum < 2 || phnum > 16 || phoff + uint64_t(phnum) * 32 > size) return false;
    auto ph = [&](unsigned i, unsigned f) { return le32(fw + phoff + i * 32 + f * 4); };

    unsigned hash = 0;
    for (unsigned i = 1; i < phnum && !hash; ++i) if (((ph(i, 6) >> 24) & 7u) == 2u) hash = i;
    if (!hash) { printf("PlanckGpu: [M9] FAIL no hash phdr\n"); return false; }

    uint64_t lo = ~0ull, hi = 0;
    bool relocate = false;
    for (unsigned i = 0; i < phnum; ++i) {
        if (ph(i, 0) != 1 || ((ph(i, 6) >> 24) & 7u) == 2u || !ph(i, 5)) continue;
        if (ph(i, 6) & (1u << 27)) relocate = true;
        lo = lo < ph(i, 3) ? lo : ph(i, 3);
        uint64_t end = (uint64_t(ph(i, 3)) + ph(i, 5) + 0xfffu) & ~0xfffull;
        hi = hi > end ? hi : end;
    }
    if (lo >= hi || hi - lo > kZapBytes) {
        printf("PlanckGpu: [M9] FAIL ZAP span 0x%llx > 0x%llx\n",
               static_cast<unsigned long long>(hi - lo), static_cast<unsigned long long>(kZapBytes));
        return false;
    }

    const uint64_t ehdr = ph(0, 4), hashBytes = ph(hash, 4), hashOff = ph(hash, 1);
    const size_t metaBytes = size_t((ehdr + hashBytes + 0xfffu) & ~0xfffull);
    g_zap_meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        metaBytes, 0xFFFFFFF000ULL);
    if (!g_zap_meta || g_zap_meta->prepare() != kIOReturnSuccess) return false;
    uint8_t *meta = static_cast<uint8_t *>(g_zap_meta->getBytesNoCopy());
    const uint64_t metaPhys = g_zap_meta->getPhysicalSegment(0, nullptr);
    memcpy(meta, fw, size_t(ehdr));
    memcpy(meta + ehdr, fw + hashOff, size_t(hashBytes));
    dcache_civac(meta, metaBytes);

    printf("PlanckGpu: [M9] ZAP init_image pas=%u meta=0x%llx span=0x%llx reloc=%u\n",
           kGpuPasId, static_cast<unsigned long long>(metaPhys),
           static_cast<unsigned long long>(hi - lo), relocate ? 1u : 0u);
    ScmRes r = scm_call(scm_pil(0x01), 2u | (2u << 6), kGpuPasId, metaPhys, 0);
    printf("PlanckGpu: [M9]   init_image -> a0=%lld a1=0x%llx resumes=%u\n",
           static_cast<long long>(r.a0), static_cast<unsigned long long>(r.a1), r.resumes);
    if (r.a0 || r.a1) return false;

    if (relocate) {
        r = scm_call(scm_pil(0x02), 3u, kGpuPasId, kZapPhys, hi - lo);
        printf("PlanckGpu: [M9]   mem_setup(0x%llx, 0x%llx) -> a0=%lld a1=0x%llx\n",
               static_cast<unsigned long long>(kZapPhys), static_cast<unsigned long long>(hi - lo),
               static_cast<long long>(r.a0), static_cast<unsigned long long>(r.a1));
        if (r.a0 || r.a1) return false;
    }

    uintptr_t zap_va = ml_io_map(static_cast<uintptr_t>(kZapPhys), static_cast<size_t>(kZapBytes));
    if (!zap_va) return false;
    volatile uint8_t *region = reinterpret_cast<volatile uint8_t *>(zap_va);
    const uint64_t base = relocate ? lo : kZapPhys;
    for (unsigned i = 0; i < phnum; ++i) {
        if (ph(i, 0) != 1 || ((ph(i, 6) >> 24) & 7u) == 2u || !ph(i, 5)) continue;
        uint64_t at = uint64_t(ph(i, 3)) - base, file = ph(i, 4), mem = ph(i, 5), off = ph(i, 1);
        for (uint64_t b = 0; b < file; ++b) region[at + b] = fw[off + b];
        for (uint64_t b = file; b < mem; ++b) region[at + b] = 0;
    }
    __asm__ volatile("dsb sy" ::: "memory");

    r = scm_call(scm_pil(0x05), 1u, kGpuPasId, 0, 0);
    printf("PlanckGpu: [M9]   auth_and_reset -> a0=%lld a1=0x%llx resumes=%u\n",
           static_cast<long long>(r.a0), static_cast<unsigned long long>(r.a1), r.resumes);
    return (r.a0 == 0 && r.a1 == 0);
#endif
}

// ---------------------------------------------------------------------------
// Stage 2 M10: GPU Interrupt Handler (GIC_SPI 300 / INTID 332)
// ---------------------------------------------------------------------------
static void gpu_irq(void *) {
    uint32_t st = gpu_rd(0x201);
    if (st) gpu_wr(0x037, st);
    g_irq_repeat = (st == g_irq_last && !(st & (1u << 20))) ? (g_irq_repeat + 1u) : 0u;
    g_irq_last = st;
    g_irq_seen = g_irq_seen | st;
    g_irq_count = g_irq_count + 1u;
    if (g_irq_repeat > 100000u) {
        gpu_wr(0x038, 0u);
        g_irq_masked = 1u;
    }
    thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&g_irq_count)));
}

// ---------------------------------------------------------------------------
// Stage 2 M11: Full User-Client Self-Test Round (IB1 + 3x CP_MEM_WRITE)
// ---------------------------------------------------------------------------
static IOReturn uc_call(IOUserClient *uc, uint32_t method, const void *in, void *out) {
    IOExternalMethodArguments a{};
    a.version = kIOExternalMethodArgumentsCurrentVersion;
    a.selector = method;
    size_t is = NativeAdrenoUserClient::inputSize(method);
    size_t os = NativeAdrenoUserClient::outputSize(method);
    a.structureInput = is ? in : nullptr;
    a.structureInputSize = static_cast<uint32_t>(is);
    a.structureOutput = os ? out : nullptr;
    a.structureOutputSize = static_cast<uint32_t>(os);
    return uc->externalMethod(method, &a, nullptr, nullptr, nullptr);
}

static bool uc_selftest(IOService *svc, const NativeAdrenoAbiDeviceInfo &expected) {
    IOUserClient *uc = nullptr;
    IOReturn rc = svc->newUserClient(kernel_task, nullptr, 0x4147u /* NativeAdrenoPluginOpenType */, nullptr, &uc);
    if (rc != kIOReturnSuccess || !uc) {
        printf("PlanckGpu: [M11] uc open failed rc=0x%x\n", static_cast<unsigned>(rc));
        return false;
    }
    NativeAdrenoAbiParams params{};
    NativeAdrenoAbiDeviceInfo info{};
    rc = uc_call(uc, NativeAdrenoMethodQuery, nullptr, &params);
    IOReturn rc2 = uc_call(uc, NativeAdrenoMethodGetDeviceInfo, nullptr, &info);
    printf("PlanckGpu: [M11] uc query rc=0x%x(abi=%u flags=0x%x in=%u out=%u) devinfo rc=0x%x(chip=0x%x flags=0x%x gmem=0x%x@0x%llx hbb=%u)\n",
           static_cast<unsigned>(rc), params.abi_version, params.flags, params.input_bits, params.output_bits,
           static_cast<unsigned>(rc2), info.chip_id, info.flags, info.gmem_bytes,
           static_cast<unsigned long long>(info.gmem_base), info.highest_bank_bit);

    NativeAdrenoAbiBoAlloc alloc{ 4096, 12, 0 };
    NativeAdrenoAbiBoAllocReply ib{}, tgt{};
    bool ok = (rc == kIOReturnSuccess && rc2 == kIOReturnSuccess &&
               info.chip_id == expected.chip_id &&
               uc_call(uc, NativeAdrenoMethodBoAlloc, &alloc, &ib) == kIOReturnSuccess &&
               uc_call(uc, NativeAdrenoMethodBoAlloc, &alloc, &tgt) == kIOReturnSuccess);

    const uint64_t ib_iova  = 0x20004000ull;
    const uint64_t tgt_iova = 0x20005000ull;
    NativeAdrenoAbiBoMap m_ib{ ib.handle, ib_iova, 1, 0, 2, 0 };
    NativeAdrenoAbiBoMap m_tgt{ tgt.handle, tgt_iova, 3, 0, 2, 0 };
    NativeAdrenoAbiBoMapReply mr{};
    NativeAdrenoAbiBoCpuMap cm_ib{ ib.handle }, cm_tgt{ tgt.handle };
    NativeAdrenoAbiBoCpuMapReply cr_ib{}, cr_tgt{};

    if (ok) {
        ok = (uc_call(uc, NativeAdrenoMethodBoMap, &m_ib, &mr) == kIOReturnSuccess &&
              uc_call(uc, NativeAdrenoMethodBoMap, &m_tgt, &mr) == kIOReturnSuccess &&
              uc_call(uc, NativeAdrenoMethodBoCpuMap, &cm_ib, &cr_ib) == kIOReturnSuccess &&
              uc_call(uc, NativeAdrenoMethodBoCpuMap, &cm_tgt, &cr_tgt) == kIOReturnSuccess);
    }

    IOMemoryDescriptor *desc[2] = {};
    IOMemoryMap *maps[2] = {};
    if (ok) {
        const uint32_t toks[2] = { cr_ib.token, cr_tgt.token };
        for (int i = 0; i < 2; ++i) {
            IOOptionBits opt = 0;
            if (uc->clientMemoryForType(toks[i], &opt, &desc[i]) != kIOReturnSuccess || !desc[i]) { ok = false; break; }
            maps[i] = desc[i]->createMappingInTask(kernel_task, 0, opt);
            if (!maps[i]) { ok = false; break; }
        }
    }

    int matched = 0;
    if (ok) {
        volatile uint32_t *iw = reinterpret_cast<volatile uint32_t *>(maps[0]->getVirtualAddress());
        volatile uint32_t *tw = reinterpret_cast<volatile uint32_t *>(maps[1]->getVirtualAddress());
        for (uint32_t i = 0; i < 16; ++i) tw[i] = 0xdeadbeefu;
        const uint32_t vals[3] = { 0x0badc0deu, 0xfeed0630u, 0x600d0630u };
        uint32_t words[12] = {};
        bool built = true;
        for (unsigned i = 0; i < 3; ++i) {
            built = built && (AdrenoPM4Type7(0x3d, 3, &words[i * 4]) == AdrenoPM4Success);
            words[i * 4 + 1] = static_cast<uint32_t>(tgt_iova + i * 4);
            words[i * 4 + 2] = static_cast<uint32_t>((tgt_iova + i * 4) >> 32);
            words[i * 4 + 3] = vals[i];
        }
        for (unsigned i = 0; i < 12; ++i) iw[i] = words[i];
        __asm__ volatile("dsb sy" ::: "memory");

        NativeAdrenoAbiSubmit sub{};
        sub.buffer_count = 1;
        sub.buffers[0] = { ib.handle, ib_iova, sizeof(words) };
        NativeAdrenoAbiSubmitReply sr{};
        IOReturn s_rc = built ? uc_call(uc, NativeAdrenoMethodSubmit, &sub, &sr) : kIOReturnError;
        IOReturn w_rc = kIOReturnNotReady;
        if (s_rc == kIOReturnSuccess) {
            NativeAdrenoAbiWaitFence wf{ sr.fence, 1000000000ull };
            w_rc = uc_call(uc, NativeAdrenoMethodWaitFence, &wf, nullptr);
        }
        __asm__ volatile("dsb sy" ::: "memory");
        matched = (tw[0] == vals[0]) + (tw[1] == vals[1]) + (tw[2] == vals[2]);
        NativeAdrenoAbiTimestamp ts{};
        (void)uc_call(uc, NativeAdrenoMethodGetTimestamp, nullptr, &ts);
        printf("PlanckGpu: [M11] IB selftest submit=0x%x(fence=%llu) wait=0x%x matched=%d/3 tgt=[0x%x,0x%x,0x%x] ts=%llu\n",
               static_cast<unsigned>(s_rc), static_cast<unsigned long long>(sr.fence),
               static_cast<unsigned>(w_rc), matched, tw[0], tw[1], tw[2],
               static_cast<unsigned long long>(ts.ticks));
        ok = (s_rc == kIOReturnSuccess && w_rc == kIOReturnSuccess && matched == 3);
    }

    for (int i = 0; i < 2; ++i) {
        if (maps[i]) maps[i]->release();
        if (desc[i]) desc[i]->release();
    }
    uc->clientClose();
    uc->release();
    return ok;
}

// ---------------------------------------------------------------------------
// Stage 2 M12: Load IOGPUFamily + Register AGXAccelerator (IOAcceleratorES)
// ---------------------------------------------------------------------------
// Hardware 2-way IO-coherence probe (CPU dirty write -> GPU CP_MEM_TO_MEM read,
// and GPU CP_MEM_WRITE -> CPU cached read without cache maintenance) through an
// IOMMU_CACHE (writeback=1, shareability=3) mapping on Adreno 630.
static bool coherence_probe(NativeAdrenoVm *vm, unsigned output_bits) {
    NativeAdrenoMemory mem;
    if (mem.allocate(4096, output_bits, true, 4096) != kIOReturnSuccess ||
        !mem.mapping() || !mem.spanCount()) {
        printf("PlanckGpu: [M11] COH probe alloc failed\n");
        return false;
    }
    const uint64_t pa = mem.spans()[0].physical;
    volatile uint32_t *cached = reinterpret_cast<volatile uint32_t *>(mem.mapping());
    cached[0] = 0x11110630u;
    cached[1] = 0x22220630u;
    cached[2] = 0x33330630u;
    __asm__ volatile("dsb ish" ::: "memory");

    // Map into GPU SMMU as Write-Back Inner-Shareable (IOMMU_CACHE); vm->map cleans
    // initial values to DRAM while native_adreno_io_coherent is still 0.
    constexpr uint64_t kCohIova = 0x18000000ull;
    uint64_t mh = 0;
    IOReturn mrc = vm->map(&mem, 0, kCohIova, 3u, 1u, 3u, &mh);
    if (mrc != kIOReturnSuccess) {
        printf("PlanckGpu: [M11] COH probe map failed rc=0x%x\n", static_cast<unsigned>(mrc));
        mem.release();
        return false;
    }

    // Create an uncached DRAM view strictly for diagnostic comparison after the test.
    IOMemoryMap *uc_map = nullptr;
    volatile uint32_t *dram = nullptr;
    if (IODeviceMemory *dm = IODeviceMemory::withRange(pa, 4096)) {
        uc_map = dm->map(kIOMapAnywhere | kIOMapWriteCombineCache);
        dm->release();
        if (uc_map) dram = reinterpret_cast<volatile uint32_t *>(uc_map->getVirtualAddress());
    }

    // Warm clean cache line for cached[2], then dirty cached[0] in CPU L1 without cleaning.
    volatile uint32_t warm = cached[2];
    (void)warm;
    cached[0] = 0xCAFE0630u;
    __asm__ volatile("dsb ish" ::: "memory");

    // Direct ring submit: CP_MEM_TO_MEM (copy [0] -> [1]) + CP_MEM_WRITE (0xBEEF0630 -> [2]).
    uint32_t pkts[10] = {};
    bool built = (AdrenoPM4Type7(0x73, 5, &pkts[0]) == AdrenoPM4Success &&
                  AdrenoPM4Type7(0x3d, 3, &pkts[6]) == AdrenoPM4Success);
    pkts[1] = 0u;
    pkts[2] = static_cast<uint32_t>(kCohIova + 4u);
    pkts[3] = static_cast<uint32_t>((kCohIova + 4u) >> 32);
    pkts[4] = static_cast<uint32_t>(kCohIova + 0u);
    pkts[5] = static_cast<uint32_t>((kCohIova + 0u) >> 32);
    pkts[7] = static_cast<uint32_t>(kCohIova + 8u);
    pkts[8] = static_cast<uint32_t>((kCohIova + 8u) >> 32);
    pkts[9] = 0xBEEF0630u;

    uint32_t fence = 0, seen = 0;
    IOReturn src = built ? g_ring->submit(pkts, 10, &fence) : kIOReturnError;
    IOReturn wrc = (src == kIOReturnSuccess) ? g_ring->wait(fence, &g_rclock, 200000, &seen) : src;
    __asm__ volatile("dmb ish" ::: "memory");

    const uint32_t c1 = cached[1];
    const uint32_t c2 = cached[2];
    const uint32_t d0 = dram ? dram[0] : 0u;
    const uint32_t d1 = dram ? dram[1] : 0u;
    const uint32_t d2 = dram ? dram[2] : 0u;
    const bool ok = (wrc == kIOReturnSuccess && c1 == 0xCAFE0630u && c2 == 0xBEEF0630u);

    printf("PlanckGpu: [M11] COH probe rc=0x%x/0x%x c1=0x%x(want 0xcafe0630) c2=0x%x(want 0xbeef0630) dram=[0x%x,0x%x,0x%x] -> %s\n",
           static_cast<unsigned>(src), static_cast<unsigned>(wrc),
           c1, c2, d0, d1, d2, ok ? "COHERENT" : "NON-COHERENT");

    if (uc_map) uc_map->release();
    (void)vm->unmap(mh);
    (void)mem.release();
    return ok;
}

static bool register_metal_accelerator() {
    kern_return_t kr = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
    if (kr != KERN_SUCCESS) {
        printf("PlanckGpu: [M12] FAIL load IOGPUFamily kr=0x%x\n", static_cast<unsigned>(kr));
        return false;
    }
    const OSSymbol *sym = OSSymbol::withCString("IOAcceleratorES");
    const OSMetaClass *parent = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
    OSSafeReleaseNULL(sym);
    if (!parent || parent->getClassSize() != 136) {
        printf("PlanckGpu: [M12] FAIL IOAcceleratorES parent=%p sz=%u\n",
               parent, parent ? parent->getClassSize() : 0u);
        return false;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { printf("PlanckGpu: [M12] FAIL preModLoad\n"); return false; }
    native_adreno_accelerator_static_init();
    IOReturn post = OSMetaClass::postModLoad(handle);
    if (post != kIOReturnSuccess || native_adreno_accelerator_instance_size() != 136) {
        printf("PlanckGpu: [M12] FAIL postModLoad=0x%x sz=%u\n",
               static_cast<unsigned>(post), native_adreno_accelerator_instance_size());
        return false;
    }
    IOService *accel = native_adreno_accelerator_allocate();
    if (!accel || !accel->init()) {
        if (accel) accel->release();
        printf("PlanckGpu: [M12] FAIL AGXAccelerator alloc/init\n");
        return false;
    }
    accel->setProperty("MetalPluginName", "NativeAdrenoMetal");
    accel->setProperty("MetalPluginClassName", "NativeAdrenoMetalDevice");
    accel->setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
    // Grant every Metal client (apps, wallpaper poster extensions, widgets, compositor)
    // access to AGXDeviceUserClient in place of the Apple-specific sandbox profile verdict.
    accel->setProperty("NativeSandboxGrantProcess", "*");
    if (!accel->attach(IOService::getPlatform())) {
        accel->release();
        printf("PlanckGpu: [M12] FAIL AGXAccelerator attach\n");
        return false;
    }
    accel->registerService();
    printf("PlanckGpu: [M12] AGXAccelerator (IOAcceleratorES, size=136) REGISTERED!\n");
    return true;
}

// ---------------------------------------------------------------------------
// Main Staged Bring-up (M1 .. M12)
// ---------------------------------------------------------------------------
void run_probe(uint32_t mode) {
    printf("PlanckGpu: === Adreno 630 bring-up start (mode=%u, gmu=%u sqe=%u zap=%u) ===\n",
           mode,
           static_cast<unsigned>(PLANCK_HAVE_A630_GMU_FW ? sizeof(kPlanckA630GmuFw) : 0u),
           static_cast<unsigned>(PLANCK_HAVE_A630_SQE_FW ? sizeof(kPlanckA630SqeFw) : 0u),
           static_cast<unsigned>(PLANCK_HAVE_A630_ZAP_FW ? sizeof(kPlanckA630ZapFw) : 0u));

    uintptr_t gcc_va   = ml_io_map(kPhysGcc,   kSizeGcc);
    uintptr_t gpucc_va = ml_io_map(kPhysGpucc, kSizeGpucc);
    uintptr_t db_va    = ml_io_map(kPhysCmdDb, kSizeCmdDb);
    if (!gcc_va || !gpucc_va || !db_va) { printf("PlanckGpu: map GCC/GPUCC/cmd-db failed\n"); return; }

    // ---- M1 ----
    uint32_t cfg_ahb = rd32(gcc_va, kGccGpuCfgAhb);
    CmdDbInfo db = parse_cmd_db(db_va);
    printf("PlanckGpu: [M1] cfg_ahb=0x%x db_ok=%u\n", cfg_ahb, db.valid ? 1u : 0u);
    if (mode < 2) return;

    // ---- M2 ----
    if (!(cfg_ahb & 1u)) { wr32(gcc_va, kGccGpuCfgAhb, cfg_ahb | 1u); delay(5); }
    uint32_t cx_gdscr = rd32(gpucc_va, kGpuccCxGdscr);
    uint32_t cx_hwctrl = rd32(gpucc_va, kGpuccCxGdsHwCtrl);
    if (!(cx_gdscr & (1u << 31))) {
        wr32(gpucc_va, kGpuccCxGdscr, cx_gdscr & ~1u);
        delay(1);
        for (int i = 0; i < 500; ++i) {
            cx_hwctrl = rd32(gpucc_va, kGpuccCxGdsHwCtrl);
            if (cx_hwctrl & (1u << 31)) break;
            delay(10);
        }
        cx_gdscr = rd32(gpucc_va, kGpuccCxGdscr);
    }
    wr32(gcc_va, kGccGpuMemnocGfx,  rd32(gcc_va, kGccGpuMemnocGfx)  | 1u);
    wr32(gcc_va, kGccDdrssGpuAxi,   rd32(gcc_va, kGccDdrssGpuAxi)   | 1u);
    wr32(gcc_va, kGccGpuSnocDvmGfx, rd32(gcc_va, kGccGpuSnocDvmGfx) | 1u);
    delay(10);
    if (!(cx_gdscr & (1u << 31)) && !(cx_hwctrl & (1u << 31))) {
        printf("PlanckGpu: [M2] FAIL gpu_cx_gdsc\n");
        return;
    }

    uintptr_t smmu_va = ml_io_map(kPhysSmmu, kSizeSmmu);
    if (!smmu_va) return;
    g_smmu_va = smmu_va;
    printf("PlanckGpu: [M2] cx_gdscr=0x%x SMMU sCR0=0x%x IDR0=0x%x IDR1=0x%x IDR2=0x%x\n",
           cx_gdscr, rd32(smmu_va, 0), rd32(smmu_va, 0x20), rd32(smmu_va, 0x24), rd32(smmu_va, 0x28));
    if (mode < 3) return;

    // ---- M3 ----
    wr32(gcc_va, kGccGpll0Vote, rd32(gcc_va, kGccGpll0Vote) | (1u << 15) | (1u << 16));
    delay(10);
    bool rcg_ok = rcg2_set(gpucc_va, kGpuccGmuRcgr, 6u, 2u);
    uint32_t cx_gmu = rd32(gpucc_va, kGpuccCxGmuClk);
    cx_gmu = (cx_gmu & ~0xff0u) | (0xfu << 8) | (0xfu << 4);
    wr32(gpucc_va, kGpuccCxGmuClk, cx_gmu | 1u);
    wr32(gpucc_va, kGpuccCxoClk, rd32(gpucc_va, kGpuccCxoClk) | 1u);
    bool gmu_clk_ok = false;
    for (int i = 0; i < 500; ++i) {
        if ((rd32(gpucc_va, kGpuccCxGmuClk) & (1u << 31)) == 0) { gmu_clk_ok = true; break; }
        delay(1);
    }
    if (!rcg_ok || !gmu_clk_ok) { printf("PlanckGpu: [M3] FAIL GMU clock\n"); return; }

    uintptr_t gmu_va    = ml_io_map(kPhysGmu,    kSizeGmu);
    uintptr_t rscc_va   = gmu_va ? (gmu_va + 0x23000ul) : 0;
    uintptr_t pdc_va    = ml_io_map(kPhysPdc,    kSizePdc);
    uintptr_t pdcseq_va = ml_io_map(kPhysPdcSeq, kSizePdcSeq);
    uintptr_t gpu_va    = ml_io_map(kPhysGpu,    kSizeGpu);
    if (!gmu_va || !pdc_va || !pdcseq_va || !gpu_va) return;
    g_gmu_va = gmu_va;
    g_gpu_va = gpu_va;
    if (mode < 4) return;

    // ---- M4: GMU SMMU (SMR[4] -> CB4) + PDC/RSCC + a630_gmu.bin + CM3 ----
#if !PLANCK_HAVE_A630_GMU_FW
    printf("PlanckGpu: [M4] SKIP a630_gmu.bin not embedded\n");
    return;
#else
    uint32_t cb_idx = 0, cb_off = 0;
    if (!setup_gmu_smmu(smmu_va, &cb_idx, &cb_off)) { printf("PlanckGpu: [M4] FAIL GMU SMMU\n"); return; }
    hfi_init_legacy();

    wr32(gmu_va, kGmuAoHostIntrClr * 4u, ~0u);
    wr32(gmu_va, kGmuAoHostIntrMask * 4u, ~0x29u);
    wr32(gmu_va, kGmuGmu2HostIntrClr * 4u, ~0u);

    wr32(rscc_va, kRsccRscStatus0Drv0 * 4u, 1u << 24);
    wr32(rscc_va, kRsccPdcSlaveIdDrv0 * 4u, 1u);
    wr32(rscc_va, (kRsccHiddenTcsCmd0Data + 0) * 4u, 0u);
    wr32(rscc_va, (kRsccHiddenTcsCmd0Addr + 0) * 4u, 0u);
    wr32(rscc_va, (kRsccHiddenTcsCmd0Data + 2) * 4u, 0u);
    wr32(rscc_va, (kRsccHiddenTcsCmd0Addr + 2) * 4u, 0u);
    wr32(rscc_va, (kRsccHiddenTcsCmd0Data + 4) * 4u, 0x80000000u);
    wr32(rscc_va, (kRsccHiddenTcsCmd0Addr + 4) * 4u, 0u);
    wr32(rscc_va, kRsccOverrideStartAddr * 4u, 0u);
    wr32(rscc_va, kRsccPdcSeqStartAddr * 4u, 0x4520u);
    wr32(rscc_va, kRsccPdcMatchValueLo * 4u, 0x4510u);
    wr32(rscc_va, kRsccPdcMatchValueHi * 4u, 0x4514u);

    static const uint32_t kA630RsccSeq[5] = { 0xa7a506a0u, 0xa1e6a6e7u, 0xa2e081e1u, 0xe9a982e2u, 0x0020e8a8u };
    for (uint32_t i = 0; i < 5; ++i) wr32(rscc_va, (kRsccSeqMem0Drv0 + i) * 4u, kA630RsccSeq[i]);

    static const uint32_t kA630PdcSeq[5] = { 0xfebea1e1u, 0xa5a4a3a2u, 0x8382a6e0u, 0xbce3e284u, 0x002081fcu };
    for (uint32_t i = 0; i < 5; ++i) wr32(pdcseq_va, i * 4u, kA630PdcSeq[i]);

    static constexpr uint32_t kPdcAddrOff = 0x30080u;
    wr32(pdc_va, kPdcGpuTcs1CmdEnable * 4u, 7u);
    wr32(pdc_va, kPdcGpuTcs1CmdWait * 4u, 0u);
    wr32(pdc_va, kPdcGpuTcs1Control * 4u, 0u);
    wr32(pdc_va, (kPdcGpuTcs1Cmd0Msgid + 0) * 4u, 0x10108u);
    wr32(pdc_va, (kPdcGpuTcs1Cmd0Addr  + 0) * 4u, 0x30010u);
    wr32(pdc_va, (kPdcGpuTcs1Cmd0Data  + 0) * 4u, 1u);
    wr32(pdc_va, (kPdcGpuTcs1Cmd0Msgid + 4) * 4u, 0x10108u);
    wr32(pdc_va, (kPdcGpuTcs1Cmd0Addr  + 4) * 4u, 0x30000u);
    wr32(pdc_va, (kPdcGpuTcs1Cmd0Data  + 4) * 4u, 0u);
    wr32(pdc_va, (kPdcGpuTcs1Cmd0Msgid + 8) * 4u, 0x10108u);
    wr32(pdc_va, (kPdcGpuTcs1Cmd0Addr  + 8) * 4u, kPdcAddrOff);
    wr32(pdc_va, (kPdcGpuTcs1Cmd0Data  + 8) * 4u, 0u);

    wr32(pdc_va, kPdcGpuTcs3CmdEnable * 4u, 7u);
    wr32(pdc_va, kPdcGpuTcs3CmdWait * 4u, 0u);
    wr32(pdc_va, kPdcGpuTcs3Control * 4u, 0u);
    wr32(pdc_va, (kPdcGpuTcs3Cmd0Msgid + 0) * 4u, 0x10108u);
    wr32(pdc_va, (kPdcGpuTcs3Cmd0Addr  + 0) * 4u, 0x30010u);
    wr32(pdc_va, (kPdcGpuTcs3Cmd0Data  + 0) * 4u, 2u);
    wr32(pdc_va, (kPdcGpuTcs3Cmd0Msgid + 4) * 4u, 0x10108u);
    wr32(pdc_va, (kPdcGpuTcs3Cmd0Addr  + 4) * 4u, 0x30000u);
    wr32(pdc_va, (kPdcGpuTcs3Cmd0Data  + 4) * 4u, 3u);
    wr32(pdc_va, (kPdcGpuTcs3Cmd0Msgid + 8) * 4u, 0x10108u);
    wr32(pdc_va, (kPdcGpuTcs3Cmd0Addr  + 8) * 4u, kPdcAddrOff);
    wr32(pdc_va, (kPdcGpuTcs3Cmd0Data  + 8) * 4u, 3u);
    wr32(pdc_va, kPdcGpuSeqStartAddr * 4u, 0u);
    wr32(pdc_va, kPdcGpuEnablePdc * 4u, 0x80000001u);

    wr32(gmu_va, kGmuRsccControlReq * 4u, 1u);
    for (int i = 0; i < 100 && !(rd32(rscc_va, kRsccRscStatus0Drv0 * 4u) & (1u << 16)); ++i) delay(100);
    wr32(gmu_va, kGmuRsccControlReq * 4u, 0u);

    wr32(gmu_va, kGmuGeneral7 * 4u, 1u);
    wr32(gmu_va, kGmuRsccControlReq * 4u, 1u << 1);
    bool rsc_ok = false;
    for (int i = 0; i < 100; ++i) {
        if (rd32(gmu_va, kGmuRsccControlAck * 4u) & (1u << 1)) { rsc_ok = true; break; }
        delay(100);
    }
    for (int i = 0; i < 100 && rsc_ok && rd32(rscc_va, kRsccSeqBusyDrv0 * 4u) != 0; ++i) delay(100);
    wr32(gmu_va, kGmuRsccControlReq * 4u, 0u);
    if (!rsc_ok) { printf("PlanckGpu: [M4] FAIL RSCC wakeup\n"); return; }

    for (uint32_t i = 0; i < sizeof(kPlanckA630GmuFw) / 4u; ++i) {
        wr32(gmu_va, (kGmuCm3ItcmStart + i) * 4u, le32(kPlanckA630GmuFw + i * 4u));
    }

    static constexpr uint32_t kChipIdA630 = 0x06030002u;
    uint32_t gmu_chipid = (kChipIdA630 & 0xffff0000u) | ((kChipIdA630 << 4) & 0xf000u) | ((kChipIdA630 << 8) & 0x0f00u);
    wr32(gmu_va, kGmuCm3FwInitResult * 4u, 0u);
    wr32(gmu_va, kGmuCm3BootConfig * 4u, 0x02u);
    wr32(gmu_va, kGmuHfiQtblAddr * 4u, kIovaHfi);
    wr32(gmu_va, kGmuHfiQtblInfo * 4u, 1u);
    wr32(gmu_va, kGmuAhbFenceRange0 * 4u, (1u << 31) | (0xau << 18) | 0xa0u);
    wr32(gmu_va, kGmuCm3Cfg * 4u, 0x4052u);
    wr32(gmu_va, kGmuHfiSfrAddr * 4u, gmu_chipid);
    wr32(gmu_va, kGmuPwrColCpMsg * 4u, kIovaLog | (16384u / 4096u - 1u));
    wr32(gmu_va, kGmuSysBusConfig * 4u, 1u);
    wr32(gmu_va, kGmuIcacheConfig * 4u, 1u);
    wr32(gmu_va, kGmuDcacheConfig * 4u, 1u);
    wr32(gmu_va, kGmuPwrColInterFrameCtrl * 4u, 0x9c40400u);
    wr32(gmu_va, kGmuRpmhCtrl * 4u, rd32(gmu_va, kGmuRpmhCtrl * 4u) | 0x00000f11u);

    uint32_t fw_ver = rd32(gmu_va, kGmuCoreFwVersion * 4u);
    uint32_t ready_mask = (fw_ver <= 0x20010004u) ? 0xffffffffu : 0x1ffu;
    uint32_t ready_val  = (fw_ver <= 0x20010004u) ? 0xbabefaceu : 0x100u;
    wr32(gmu_va, kGmuCm3Sysreset * 4u, 1u);
    wr32(gmu_va, kGmuPwrColCpResp * 4u, 0u);
    wr32(gmu_va, kGmuCm3Sysreset * 4u, 0u);

    bool cm3_ok = false;
    for (int i = 0; i < 1000; ++i) {
        if ((rd32(gmu_va, kGmuCm3FwInitResult * 4u) & ready_mask) == ready_val) { cm3_ok = true; break; }
        delay(100);
    }
    printf("PlanckGpu: [M4] CM3 boot ok=%u init_res=0x%x\n", cm3_ok ? 1u : 0u, rd32(gmu_va, kGmuCm3FwInitResult * 4u));
    if (!cm3_ok) { wr32(gmu_va, kGmuCm3Sysreset * 4u, 1u); return; }
    if (mode < 5) return;

    // ---- M5: GX rail on + SPTPRAC ----
    if (!db.valid) return;
    static const uint32_t kGpuFreqKhz[8] = { 0u, 257000u, 342000u, 414000u, 520000u, 596000u, 675000u, 710000u };
    static const uint32_t kGpuLvl[8]     = { 0u, 64u, 128u, 192u, 256u, 320u, 384u, 416u };
    static const uint32_t kGmuFreqKhz[3] = { 0u, 200000u, 400000u };
    static const uint32_t kGmuLvl[3]     = { 0u, 48u, 128u };
    uint32_t gx_votes[8], cx_votes[3];
    for (uint32_t i = 0; i < 8; ++i) gx_votes[i] = build_arc_vote(db.gfx, db.mx, kGpuLvl[i]);
    for (uint32_t i = 0; i < 3; ++i) cx_votes[i] = build_arc_vote(db.cx,  db.mx, kGmuLvl[i]);

    wr32(gmu_va, kGmuBootSlumberOpt * 4u, 0u);
    wr32(gmu_va, kGmuGxVoteIdx * 4u, gx_votes[7] & 0xffu);
    wr32(gmu_va, kGmuMxVoteIdx * 4u, (gx_votes[7] >> 8) & 0xffu);
    wr32(gmu_va, kGmuHost2GmuIntrSet * 4u, 1u << 22);
    bool oob_ok = false;
    for (int i = 0; i < 100; ++i) {
        if (rd32(gmu_va, kGmuGmu2HostIntrInfo * 4u) & (1u << 30)) { oob_ok = true; break; }
        delay(100);
    }
    wr32(gmu_va, kGmuGmu2HostIntrClr * 4u, 1u << 30);
    if (!oob_ok) { printf("PlanckGpu: [M5] FAIL OOB_BOOT_SLUMBER\n"); return; }

    wr32(gmu_va, kGmuGxSptpracPwrCtrl * 4u, 0x778000u);
    uint32_t sptp_st = 0;
    for (int i = 0; i < 100; ++i) {
        sptp_st = rd32(gmu_va, kGmuSptpracPwrClkStatus * 4u);
        if ((sptp_st & 0x38u) == 0x28u) break;
        delay(10);
    }
    printf("PlanckGpu: [M5] GX ONLINE sptprac=0x%x rbbm=0x%x\n", sptp_st, gpu_rd(kGpuRbbmStatus));
    if (mode < 6) return;

    // ---- M6: HFI v1 Handshake ----
    wr32(gmu_va, kGmuHfiCtrlInit * 4u, 1u);
    bool hfi_up = false;
    for (int i = 0; i < 100; ++i) {
        if (rd32(gmu_va, kGmuHfiCtrlStatus * 4u) & 1u) { hfi_up = true; break; }
        delay(100);
    }
    if (!hfi_up) { printf("PlanckGpu: [M6] FAIL HFI_CTRL_STATUS\n"); return; }

    uint32_t err = 0;
    uint32_t msg_init[5] = { 0u, 0u, kIovaDebug, 16384u, 1u };
    uint32_t msg_ver[2]  = { 0u, (1u << 28) | (1u << 19) | (1u << 17) };
    uint32_t fw_resp[4]  = {};
    uint32_t msg_perf[43]; memset(msg_perf, 0, sizeof(msg_perf));
    msg_perf[1] = 8u; msg_perf[2] = 3u;
    for (uint32_t i = 0; i < 8; ++i) { msg_perf[3 + i * 2] = gx_votes[i]; msg_perf[3 + i * 2 + 1] = kGpuFreqKhz[i]; }
    for (uint32_t i = 0; i < 3; ++i) { msg_perf[35 + i * 2] = cx_votes[i]; msg_perf[35 + i * 2 + 1] = kGmuFreqKhz[i]; }
    uint32_t msg_bw[160]; memset(msg_bw, 0, sizeof(msg_bw));
    msg_bw[1] = 1u; msg_bw[2] = 3u; msg_bw[3] = 3u; msg_bw[4] = 0x05u; msg_bw[5] = 0x07u;
    msg_bw[6] = 0x50034u; msg_bw[7] = 0x5007cu; msg_bw[8] = 0x5004cu;
    msg_bw[12] = 0x40000000u; msg_bw[13] = 0x00000000u; msg_bw[14] = 0x40000000u;
    msg_bw[18] = 0x60000001u; msg_bw[19] = 0x20000001u; msg_bw[20] = 0x60000001u;
    msg_bw[24] = 0x50000u; msg_bw[25] = 0x5005cu; msg_bw[26] = 0x5000cu;
    msg_bw[32] = 0x40000000u; msg_bw[33] = 0x40000000u; msg_bw[34] = 0x40000000u;
    uint32_t msg_test[1] = { 0u };

    if (!hfi_send_legacy(gmu_va, 0u, msg_init, 5u, nullptr, 0u, &err) ||
        !hfi_send_legacy(gmu_va, 1u, msg_ver, 2u, fw_resp, 4u, &err) ||
        !hfi_send_legacy(gmu_va, 4u, msg_perf, 43u, nullptr, 0u, &err) ||
        !hfi_send_legacy(gmu_va, 3u, msg_bw, 160u, nullptr, 0u, &err) ||
        !hfi_send_legacy(gmu_va, 5u, msg_test, 1u, nullptr, 0u, &err)) {
        printf("PlanckGpu: [M6] FAIL HFI v1 err=%u\n", err);
        return;
    }
    wr32(gmu_va, kGmuGmu2HostIntrClr * 4u, ~0u);
    wr32(gmu_va, kGmuGmu2HostIntrMask * 4u, ~(1u << 23));
    printf("PlanckGpu: [M6] HFI v1 OK (fw=0x%x)\n", fw_resp[0]);

    // Explicitly vote A630 GMU DCVS performance level (default 7 = 710 MHz) and read back GPUCC PLL0.
    {
        unsigned perf_idx = 7u;
        PE_parse_boot_argn("planck-gpu-perf", &perf_idx, sizeof(perf_idx));
        if (perf_idx < 1u) perf_idx = 1u;
        if (perf_idx > 7u) perf_idx = 7u;
        uint32_t pll_before = rd32(gpucc_va, kGpuccPll0LVal) & 0xffu;
        wr32(gmu_va, kGmuDcvsAckOption * 4u, 0u);
        wr32(gmu_va, kGmuDcvsPerfSetting * 4u, ((3u & 0xfu) << 28) | perf_idx);
        wr32(gmu_va, kGmuDcvsBwSetting * 4u, 0xffu);
        wr32(gmu_va, kGmuHost2GmuIntrSet * 4u, 1u << 23);
        bool dcvs_ack = false;
        for (int i = 0; i < 200; ++i) {
            if (rd32(gmu_va, kGmuGmu2HostIntrInfo * 4u) & (1u << 31)) { dcvs_ack = true; break; }
            delay(100);
        }
        wr32(gmu_va, kGmuGmu2HostIntrClr * 4u, 1u << 31);
        uint32_t dcvs_ret = rd32(gmu_va, kGmuDcvsReturn * 4u);
        uint32_t pll_after = rd32(gpucc_va, kGpuccPll0LVal) & 0xffu;
        printf("PlanckGpu: [M6] DCVS perf=%u(%ukHz) ack=%u ret=0x%x pll0_l=%u->%u(~%uMHz)\n",
               perf_idx, kGpuFreqKhz[perf_idx], dcvs_ack ? 1u : 0u, dcvs_ret,
               pll_before, pll_after, (pll_after * 192u) / 10u);
    }
    if (mode < 7) return;

    // ---- M7: GPU SMMU Context (CB0, ASID 1, SMR[0], SID 0) ----
    unsigned wc = 1;
    PE_parse_boot_argn("planck-gpu-wc", &wc, sizeof(wc));
    native_adreno_wc_enabled = wc ? 1u : 0u;
    native_adreno_owned_coherent = 0u;

    // Normalize unused SMR[0]/S2CR[0] to exact FAULT (0x00020000) for ArmSmmu4KStreams
    uint32_t smr0  = rd32(smmu_va, 0x800);
    uint32_t s2cr0 = rd32(smmu_va, 0xc00);
    printf("PlanckGpu: [M7] pre-norm SMR[0]=0x%x S2CR[0]=0x%x\n", smr0, s2cr0);
    if ((smr0 & (1u << 31)) == 0 || (s2cr0 & (3u << 16)) == (2u << 16)) {
        wr32(smmu_va, 0x800, 0u);
        wr32(smmu_va, 0xc00, 0x00020000u);
    }

    const unsigned gpu_slots[1] = { 0u };
    const unsigned gpu_sids[1]  = { 0u };
    NativeAdrenoGmuContextReport gpu_ctx{};
    IOReturn ctx_rc = NativeAdrenoGpuContextBringupRoutes(
        reinterpret_cast<volatile uint8_t *>(smmu_va), kSizeSmmu,
        /*bank=*/0u, /*asid=*/1u, gpu_slots, gpu_sids, 1u, nullptr, &gpu_ctx);

    // ARM MMU-500 errata 841119/826419: clear CB0 ACTLR.CPRE (bit 1) + TLBIALL + TLBSYNC
    uint32_t id1 = rd32(smmu_va, 0x24);
    uint32_t cb0_off = (1u << (((id1 >> 28) & 7u) + 1u)) * (1u << ((id1 >> 31) ? 16u : 12u));
    uint32_t actlr = 0;
    if (ctx_rc == kIOReturnSuccess) {
        actlr = rd32(smmu_va, cb0_off + 0x04);
        wr32(smmu_va, cb0_off + 0x04, actlr & ~2u);
        wr32(smmu_va, cb0_off + 0x618, 0u);
        wr32(smmu_va, cb0_off + 0x7f0, 0u);
        for (int i = 0; i < 1000 && (rd32(smmu_va, cb0_off + 0x7f4) & 1u); ++i) delay(1);
    }
    printf("PlanckGpu: [M7] GPUCTX rc=0x%x step=%u prog=%u route=%u routes=%u in=%u out=%u ttbr0=0x%llx actlr=0x%x\n",
           static_cast<unsigned>(ctx_rc), gpu_ctx.step, gpu_ctx.program_status, gpu_ctx.route_status,
           gpu_ctx.routes_verified, NativeAdrenoGpuContextInputBits(), gpu_ctx.output_bits,
           static_cast<unsigned long long>(gpu_ctx.ttbr0), actlr);
    if (ctx_rc != kIOReturnSuccess) return;
    if (mode < 8) return;

    // ---- M8: A630 hw_init + a630_sqe.fw + Ring 0 + CP_ME_INIT + CP_MEM_WRITE ----
#if !PLANCK_HAVE_A630_SQE_FW
    printf("PlanckGpu: [M8] SKIP a630_sqe.fw not embedded\n");
    return;
#else
    bool oob_gpu = gmu_oob_gpu_set(gmu_va);
    printf("PlanckGpu: [M8] OOB_GPU_SET=%u\n", oob_gpu ? 1u : 0u);

    if (NativeAdrenoGpuContextBuffers(g_nb) != kIOReturnSuccess) {
        printf("PlanckGpu: [M8] FAIL NativeAdrenoGpuContextBuffers\n");
        return;
    }
    for (unsigned i = 0; i < 5; ++i) {
        IODeviceMemory *m = IODeviceMemory::withRange(g_nb[i].physical, g_nb[i].bytes);
        if (m) {
            g_nb_maps[i] = OSSharedPtr<IOMemoryMap>(m->map(kIOMapAnywhere | kIOMapWriteCombineCache), OSNoRetain);
            m->release();
        }
        if (!g_nb_maps[i]) { printf("PlanckGpu: [M8] FAIL map kernel BO %u\n", i); return; }
        g_nb_cpu[i] = reinterpret_cast<volatile uint8_t *>(g_nb_maps[i]->getVirtualAddress());
    }

    // Load a630_sqe.fw (skip 4-byte header word, matching Linux adreno_fw_create_bo)
    const uint32_t sqe_bytes = sizeof(kPlanckA630SqeFw) - 4u;
    if (sqe_bytes > g_nb[0].bytes) { printf("PlanckGpu: [M8] FAIL sqe too large\n"); return; }
    for (uint32_t i = 0; i < sqe_bytes; ++i) g_nb_cpu[0][i] = kPlanckA630SqeFw[4 + i];
    __asm__ volatile("dsb sy" ::: "memory");

    a630_hw_init(gmu_va);
    gpu_wr64(0x0830, g_nb[0].iova); // CP_SQE_INSTR_BASE

    g_ring = new NativeAdrenoRing;
    g_cpinit = new NativeAdrenoCpInit;
    if (!g_ring || !g_cpinit || g_ring->setGeneration(6) != kIOReturnSuccess) {
        printf("PlanckGpu: [M8] FAIL ring alloc/gen6\n");
        return;
    }
    IOReturn r_rc = g_ring->attach(&g_rio, &g_rcache,
                                   const_cast<uint8_t *>(g_nb_cpu[1]), g_nb[1].bytes, g_nb[1].iova,
                                   const_cast<uint8_t *>(g_nb_cpu[2]), g_nb[2].bytes, g_nb[2].iova);
    if (r_rc != kIOReturnSuccess) { printf("PlanckGpu: [M8] FAIL ring attach 0x%x\n", static_cast<unsigned>(r_rc)); return; }

    gpu_wr(0x0808, 1u); // CP_SQE_CNTL: start SQE microcode!

    NativeAdrenoCpInitConfig cp_cfg{ g_nb[0].iova, 0, 1 };
    cp_cfg.generation = 6;
    uint32_t fence = 0, seen = 0;
    IOReturn ci_rc = g_cpinit->run(&g_rio, g_ring, &cp_cfg, &fence);
    IOReturn cw_rc = (ci_rc == kIOReturnSuccess) ? g_ring->wait(fence, &g_rclock, 200000, &seen) : ci_rc;

    volatile uint32_t *scratch = reinterpret_cast<volatile uint32_t *>(g_nb_cpu[4]);
    scratch[0] = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t mw_words[4] = {};
    IOReturn mw_rc = kIOReturnNotReady;
    if (cw_rc == kIOReturnSuccess && AdrenoPM4Type7(0x3d, 3, &mw_words[0]) == AdrenoPM4Success) {
        mw_words[1] = static_cast<uint32_t>(g_nb[4].iova);
        mw_words[2] = static_cast<uint32_t>(g_nb[4].iova >> 32);
        mw_words[3] = 0xA630C0DEu;
        if (g_ring->submit(mw_words, 4, &fence) == kIOReturnSuccess) {
            mw_rc = g_ring->wait(fence, &g_rclock, 200000, &seen);
        }
    }
    __asm__ volatile("dmb ld" ::: "memory");
    uint32_t marker = scratch[0];
    printf("PlanckGpu: [M8] CP sqe=%uB init=0x%x wait=0x%x(f=%u) memwr=0x%x marker=0x%08x rbbm=0x%x rptr=%x/%x hwflt=0x%x cpint=0x%x cb0fsr=0x%x\n",
           sqe_bytes, static_cast<unsigned>(ci_rc), static_cast<unsigned>(cw_rc), seen,
           static_cast<unsigned>(mw_rc), marker, gpu_rd(0x210), gpu_rd(0x806), gpu_rd(0x807),
           gpu_rd(0x821), gpu_rd(0x823), rd32(smmu_va, cb0_off + 0x58));
    if (mw_rc != kIOReturnSuccess || marker != 0xA630C0DEu) return;
    if (mode < 9) return;

    // ---- M9: ZAP Shader + CP_SET_SECURE_MODE(0) ----
    unsigned zap_mode = 1; // 1=PAS13+secure0, 0=secure0 only, 2=skip both
    PE_parse_boot_argn("planck-gpu-zap", &zap_mode, sizeof(zap_mode));
    printf("PlanckGpu: [M9] zap_mode=%u trust_cntl_before=0x%x\n", zap_mode, gpu_rd(0xf400));
    if (zap_mode == 1) {
        if (!zap_load()) {
            printf("PlanckGpu: [M9] FAIL zap_load\n");
            return;
        }
    }
    if (zap_mode == 0 || zap_mode == 1) {
        uint32_t sec_words[2] = {};
        if (AdrenoPM4Type7(0x66, 1, &sec_words[0]) != AdrenoPM4Success ||
            g_ring->submit(sec_words, 2, &fence) != kIOReturnSuccess) {
            printf("PlanckGpu: [M9] FAIL CP_SET_SECURE_MODE submit\n");
            return;
        }
        IOReturn sw_rc = g_ring->wait(fence, &g_rclock, 200000, &seen);
        printf("PlanckGpu: [M9] CP_SET_SECURE_MODE(0) wait=0x%x trust_cntl_after=0x%x\n",
               static_cast<unsigned>(sw_rc), gpu_rd(0xf400));
        if (sw_rc != kIOReturnSuccess) return;
    }
    if (mode < 10) return;

    // ---- M10: GPU IRQ (GIC_SPI 300 / INTID 332) ----
    uint32_t irq_rb = 0;
    uint64_t irq_router = ~0ull;
    IOReturn irq_rc = armcpu_spi_attach(kGpuSpiIntid, false, gpu_irq, nullptr, &irq_rb, &irq_router);
    g_irq_attached = (irq_rc == kIOReturnSuccess);
    delay(20000);
    uint32_t cnt_before = g_irq_count;
    uint32_t nop = 0;
    bool nop_ok = (AdrenoPM4Type7(0x10, 0, &nop) == AdrenoPM4Success &&
                   g_ring->submit(&nop, 1, &fence) == kIOReturnSuccess &&
                   g_ring->wait(fence, &g_rclock, 200000, &seen) == kIOReturnSuccess);
    delay(20000);
    printf("PlanckGpu: [M10] IRQ(intid=%u) rc=0x%x rb=0x%x router=0x%llx cnt=%u->%u nop=%u seen=0x%x\n",
           kGpuSpiIntid, static_cast<unsigned>(irq_rc), irq_rb,
           static_cast<unsigned long long>(irq_router), cnt_before, g_irq_count,
           nop_ok ? 1u : 0u, g_irq_seen);
    if (!g_irq_attached || !nop_ok) return;
    if (mode < 11) return;

    // ---- M11: IO-coherence probe + native_adreno_publish (A630 DeviceInfo) + UserClient IB Self-Test ----
    NativeAdrenoVm *vm = NativeAdrenoGpuContextVm();
    g_submit = new NativeAdrenoSubmit;
    g_timer  = new NativeAdrenoTimer;
    if (!vm || !g_submit || !g_timer) { printf("PlanckGpu: [M11] alloc submit/timer failed\n"); return; }

    unsigned coh_arg = 1; // 1=auto via HW probe, 2=force on, 0=off
    PE_parse_boot_argn("planck-gpu-coh", &coh_arg, sizeof(coh_arg));
    bool coh_hw = (coh_arg == 1) ? coherence_probe(vm, gpu_ctx.output_bits) : false;
    bool coh_on = (coh_arg == 2) || (coh_arg == 1 && coh_hw);
    native_adreno_io_coherent = coh_on ? 1u : 0u;
    // Keep owned BOs coherent when HW IO-coherence passed (CPU WB + GPU WB-ISH):
    // Turnip requires NativeAdrenoParamsOwnedCoherent to advertise VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
    // which metal2vulkan requires during Vulkan device selection. Override with gpu-owned-coherent=0.
    unsigned owned_coh = 1;
    PE_parse_boot_argn("gpu-owned-coherent", &owned_coh, sizeof(owned_coh));
    native_adreno_owned_coherent = (coh_on && owned_coh) ? 1u : 0u;

    const uint32_t gpu_input_bits = NativeAdrenoGpuContextInputBits();
    const uint64_t client_va_size = (gpu_input_bits > 32u && gpu_input_bits <= 48u)
        ? ((UINT64_C(1) << gpu_input_bits) - GpuClientVaStart) : 0ull;

    static NativeAdrenoAbiDeviceInfo kA630DevInfo = {
        0x06030002u,            // chip_id: Adreno 630 rev 2 (Turnip GPU id 630)
        0x00100000u,            // gmem_bytes: 1 MiB
        0x01000000ull,          // gmem_base: 16 MiB (matches UCHE_GMEM_RANGE_MIN)
        0x0001fffffffff000ull,  // uche_trap_base
        GpuClientVaStart,       // va_start (matches per-process client window)
        0ull,                   // va_size (populated from gpu_input_bits below)
        15u,                    // highest_bank_bit (SDM845/850)
        6u,                     // ubwc_swizzle (lvl2+lvl3)
        0u,                     // macrotile_mode (4-channel on A630)
        2u,                     // ubwc_version (UBWC 2.0)
        NativeAdrenoDeviceClientIova,
        0u
    };
    kA630DevInfo.va_size = client_va_size;
    kA630DevInfo.flags = NativeAdrenoDeviceClientIova | (coh_on ? NativeAdrenoDeviceCachedCoherent : 0u);
    printf("PlanckGpu: [M11] coh_arg=%u hw=%u -> io_coherent=%u owned_coherent=%u dev_flags=0x%x va=[0x%llx,+0x%llx]\n",
           coh_arg, coh_hw ? 1u : 0u, native_adreno_io_coherent, native_adreno_owned_coherent, kA630DevInfo.flags,
           static_cast<unsigned long long>(kA630DevInfo.va_start),
           static_cast<unsigned long long>(kA630DevInfo.va_size));

    scm_set_gpu_smmu_aperture(0u);

    IOReturn sub_rc = g_submit->attach(vm, g_ring);
    IOReturn tim_rc = g_timer->attach(&g_tio, NativeAdrenoTimeCp);
    IOReturn pub_rc = native_adreno_publish(vm, g_submit, g_ring, &g_rclock,
                                            tim_rc == kIOReturnSuccess ? g_timer : nullptr,
                                            &kA630DevInfo,
                                            gpu_input_bits, gpu_ctx.output_bits);
    printf("PlanckGpu: [M11] publish sub=0x%x tim=0x%x pub=0x%x\n",
           static_cast<unsigned>(sub_rc), static_cast<unsigned>(tim_rc), static_cast<unsigned>(pub_rc));
    if (sub_rc != kIOReturnSuccess || pub_rc != kIOReturnSuccess) return;

    IOService *svc = native_adreno_published_service();
    if (svc) {
        bool uc_ok = uc_selftest(svc, kA630DevInfo);
        printf("PlanckGpu: [M11] uc_selftest=%s\n", uc_ok ? "PASS" : "FAIL");
    }
    if (mode < 12) return;

    // ---- M12: Register AGXAccelerator (IOAcceleratorES / IOGPUFamily) ----
    if (register_metal_accelerator()) {
        printf("PlanckGpu: === STAGE 2 COMPLETE! Adreno 630 kernel driver + IOGPUFamily READY ===\n");
    }
#endif // PLANCK_HAVE_A630_SQE_FW
#endif // PLANCK_HAVE_A630_GMU_FW
}

} // namespace planck_gpu

extern "C" void planck_gpu_probe_boot(void) {
    uint32_t mode = 0;
    if (PE_parse_boot_argn("planck-gpu", &mode, sizeof(mode)) && mode > 0) {
        planck_gpu::run_probe(mode);
    }
}
