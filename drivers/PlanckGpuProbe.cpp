// SPDX-License-Identifier: BSD-2-Clause-Patent
// Stage 1 Adreno 630 (SDM845/SDM850, HUAWEI MateBook E 2019 / planck) hardware bring-up probe.
// Gated strictly by boot-arg `planck-gpu=<1..6>` (default 0 = completely inactive).
//
// Modes:
//   1: Read-only GCC, GPUCC (if AHB on), AOP cmd-db @ 0x85fe0000 (ARC levels + BCMs).
//   2: Mode 1 + enable GCC_GPU_CFG_AHB + GPU_CX_GDSC + SMMU @ 0x05040000 read-only dump.
//   3: Mode 2 + enable GMU 200 MHz clocks + GMU/RSCC/PDC reset state dump.
//   4: Mode 3 + SMMU v2 SID 5 context bank + PDC/RSCC init + a630_gmu.bin load + CM3 boot.
//   5: Mode 4 + A630 GX rail on (OOB BOOT_SLUMBER) + SPTPRAC enable + GPU RBBM_STATUS read.
//   6: Mode 5 + A630 HFI v1 full startup handshake (INIT, FW_VERSION, PERF_TABLE, BW_TABLE, TEST).

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <pexpert/pexpert.h>
#include "PlanckA630GmuFw.h"

extern "C" {
uintptr_t ml_io_map(uintptr_t phys_addr, size_t size);
uint64_t kvtophys(uintptr_t addr);
int printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void delay(int usec);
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

// ---------------------------------------------------------------------------
// SDM845 / SDM850 Physical Address Map (verified from sdm845.dtsi + gpucc/gcc-sdm845.c)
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

// GCC offsets (gcc-sdm845.c)
static constexpr uint32_t kGccDdrssGpuAxi    = 0x44038;
static constexpr uint32_t kGccGpll0Vote      = 0x52004; // bit 15 = gpll0_clk_src, bit 16 = gpll0_div_clk_src
static constexpr uint32_t kGccGpuCfgAhb      = 0x71004;
static constexpr uint32_t kGccGpuMemnocGfx   = 0x7100c;
static constexpr uint32_t kGccGpuSnocDvmGfx  = 0x71018;

// GPUCC offsets (gpucc-sdm845.c)
static constexpr uint32_t kGpuccPll1Mode     = 0x0100;
static constexpr uint32_t kGpuccGxGdscr      = 0x100c;
static constexpr uint32_t kGpuccCxGdscr      = 0x106c;
static constexpr uint32_t kGpuccCxGmuClk     = 0x1098;
static constexpr uint32_t kGpuccCxoClk       = 0x109c;
static constexpr uint32_t kGpuccGmuRcgr      = 0x1120; // CMD_RCGR=+0, CFG_RCGR=+4
static constexpr uint32_t kGpuccCxGdsHwCtrl  = 0x1540;

// GMU dword offsets relative to GMU base (0x0506a000 = GPU + 0x6a000 = 0x1a800 dwords)
static constexpr uint32_t kGmuGxSptpracPwrCtrl     = 0x0081; // 0x1a881 - 0x1a800
static constexpr uint32_t kGmuCm3ItcmStart         = 0x0c00; // 0x1b400 - 0x1a800
static constexpr uint32_t kGmuCm3DtcmStart         = 0x1c00; // 0x1c400 - 0x1a800
static constexpr uint32_t kGmuBootSlumberOpt       = 0x23f8; // 0x1cbf8 - 0x1a800
static constexpr uint32_t kGmuGxVoteIdx            = 0x23f9; // 0x1cbf9 - 0x1a800
static constexpr uint32_t kGmuMxVoteIdx            = 0x23fa; // 0x1cbfa - 0x1a800
static constexpr uint32_t kGmuCoreFwVersion        = 0x2bf8; // 0x1d3f8 - 0x1a800 (= DTCM + 0xff8)
static constexpr uint32_t kGmuIcacheConfig         = 0x4c00; // 0x1f400 - 0x1a800
static constexpr uint32_t kGmuDcacheConfig         = 0x4c01;
static constexpr uint32_t kGmuSysBusConfig         = 0x4c0f;
static constexpr uint32_t kGmuCm3Sysreset          = 0x5000; // 0x1f800 - 0x1a800
static constexpr uint32_t kGmuCm3BootConfig        = 0x5001;
static constexpr uint32_t kGmuCm3FwInitResult      = 0x501c;
static constexpr uint32_t kGmuCm3Cfg               = 0x502d;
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

// GMU IOVA assignments (inside 0x60001000..0x80000000 uncached range)
static constexpr uint32_t kIovaDebug               = 0x60004000u;
static constexpr uint32_t kIovaLog                 = 0x60008000u;
static constexpr uint32_t kIovaHfi                 = 0x6000c000u;

// Static page-aligned DMA buffers & 3-level 4K SMMU page tables (T0SZ=32 -> L1/L2/L3)
static uint64_t g_smmu_l1[512] __attribute__((aligned(4096)));
static uint64_t g_smmu_l2[512] __attribute__((aligned(4096)));
static uint64_t g_smmu_l3[512] __attribute__((aligned(4096)));
static uint8_t  g_gmu_debug[16384] __attribute__((aligned(4096)));
static uint8_t  g_gmu_log[16384]   __attribute__((aligned(4096)));
static uint8_t  g_gmu_hfi[16384]   __attribute__((aligned(4096)));

// Uncached IO aliases for the 4 pages of g_gmu_hfi (prevents any CPU/GMU cache line clobber!)
static uintptr_t g_hfi_io_page[4];

static inline uint32_t hfi_rd32(uint32_t byte_off) {
    return rd32(g_hfi_io_page[byte_off >> 12], byte_off & 0xfffu);
}

static inline void hfi_wr32(uint32_t byte_off, uint32_t val) {
    wr32(g_hfi_io_page[byte_off >> 12], byte_off & 0xfffu, val);
}

// ---------------------------------------------------------------------------
// AOP Command DB Parser
// ---------------------------------------------------------------------------
struct ArcTable {
    uint16_t vals[16];
    uint32_t count;
};

struct CmdDbInfo {
    bool valid;
    ArcTable gfx;
    ArcTable mx;
    ArcTable cx;
    uint32_t addr_sh0;
    uint32_t addr_mc0;
    uint32_t addr_acv;
    uint32_t addr_cn0;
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
    for (uint32_t i = 0; i < n; ++i) {
        out->vals[i] = cmddb_rd16(base, off + i * 2);
    }
    while (n > 0 && out->vals[n - 1] == 0) --n;
    out->count = n;
}

static void dump_arc(const char *label, const ArcTable &t) {
    printf("PlanckGpu: cmd-db %s(%u) =", label, t.count);
    for (uint32_t i = 0; i < t.count; ++i) {
        printf(" %u", static_cast<unsigned>(t.vals[i]));
    }
    printf("\n");
}

static CmdDbInfo parse_cmd_db(uintptr_t db_va) {
    CmdDbInfo info = {};
    uint32_t ver = rd32(db_va, 0);
    uint32_t magic = rd32(db_va, 4);
    printf("PlanckGpu: cmd-db @ 0x%lx ver=0x%x magic=0x%x\n",
           static_cast<unsigned long>(kPhysCmdDb), ver, magic);
    if (magic != 0x0c0330dbu) {
        return info;
    }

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

            if (id_equals(id, "gfx.lvl") && info.gfx.count == 0) {
                parse_arc_table(db_va, aux, len, &info.gfx);
            } else if (id_equals(id, "mx.lvl") && info.mx.count == 0) {
                parse_arc_table(db_va, aux, len, &info.mx);
            } else if (id_equals(id, "cx.lvl") && info.cx.count == 0) {
                parse_arc_table(db_va, aux, len, &info.cx);
            } else if (id_equals(id, "SH0")) {
                info.addr_sh0 = addr;
            } else if (id_equals(id, "MC0")) {
                info.addr_mc0 = addr;
            } else if (id_equals(id, "ACV")) {
                info.addr_acv = addr;
            } else if (id_equals(id, "CN0")) {
                info.addr_cn0 = addr;
            }
        }
    }

    dump_arc("gfx.lvl", info.gfx);
    dump_arc("mx.lvl", info.mx);
    dump_arc("cx.lvl", info.cx);
    printf("PlanckGpu: cmd-db BCM SH0=0x%x MC0=0x%x ACV=0x%x CN0=0x%x\n",
           info.addr_sh0, info.addr_mc0, info.addr_acv, info.addr_cn0);
    info.valid = (info.gfx.count > 0 && info.mx.count > 0 && info.cx.count > 0);
    return info;
}

static uint32_t arc_find_idx(const ArcTable &t, uint32_t level, bool clamp) {
    for (uint32_t i = 0; i < t.count; ++i) {
        if (t.vals[i] >= level) return i;
    }
    return clamp ? (t.count - 1u) : (t.count - 1u);
}

static uint32_t build_arc_vote(const ArcTable &pri, const ArcTable &sec, uint32_t level) {
    uint32_t pi = arc_find_idx(pri, level, true);
    uint32_t si = arc_find_idx(sec, pri.vals[pi], true);
    return (static_cast<uint32_t>(pri.vals[pi]) << 16) | (si << 8) | pi;
}

// ---------------------------------------------------------------------------
// RCG2 Clock Update Helper
// ---------------------------------------------------------------------------
static bool rcg2_set(uintptr_t gpucc_va, uint32_t rcgr, uint32_t sel, uint32_t hid) {
    uint32_t cmd = rd32(gpucc_va, rcgr);
    wr32(gpucc_va, rcgr, cmd | (1u << 1)); // ROOT_EN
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
    wr32(gpucc_va, rcgr, cmd | 1u); // CMD_UPDATE
    ok = false;
    for (int i = 0; i < 500; ++i) {
        cmd = rd32(gpucc_va, rcgr);
        if (!(cmd & 1u)) { ok = true; break; }
        delay(1);
    }
    if (!ok) return false;

    wr32(gpucc_va, rcgr, cmd & ~(1u << 1)); // drop ROOT_EN
    return true;
}

// ---------------------------------------------------------------------------
// SMMU v2 Helper for GMU SID 5 (4K Stage-1 AArch64, T0SZ=32 -> L1/L2/L3)
// ---------------------------------------------------------------------------
static void map_smmu_4k_range(uint32_t iova_base, const void *kva_base, uint32_t pages) {
    // 0x6000xxxx -> L1[1] (0x40000000..0x7fffffff), L2[0x100] (0x60000000..0x601fffff)
    static constexpr uint64_t kLeafFlags =
        (1ull << 10) | // AF
        (2ull << 8)  | // SH = Outer Shareable
        (1ull << 6)  | // AP[2:1] = RW EL0/EL1
        (0ull << 2)  | // AttrIndx = 0 (MAIR0[7:0] = 0x44 Normal Non-Cacheable)
        0x3ull;        // Page descriptor

    for (uint32_t p = 0; p < pages; ++p) {
        uint32_t va = iova_base + p * 4096u;
        uint32_t l3_idx = (va >> 12) & 0x1ffu;
        uint64_t pa = kvtophys(reinterpret_cast<uintptr_t>(kva_base) + p * 4096u);
        g_smmu_l3[l3_idx] = (pa & ~0xfffull) | kLeafFlags;
    }
}

static bool setup_gmu_smmu(uintptr_t smmu_va, uint32_t *out_cb_idx, uint32_t *out_cb_off) {
    uint32_t scr0 = rd32(smmu_va, 0x000);
    uint32_t id0  = rd32(smmu_va, 0x020);
    uint32_t id1  = rd32(smmu_va, 0x024);
    uint32_t id2  = rd32(smmu_va, 0x028);

    uint32_t page_shift = (id1 >> 31) ? 16u : 12u;
    uint32_t num_pages  = 1u << (((id1 >> 28) & 7u) + 1u);
    uint32_t stride     = 1u << page_shift;
    uint32_t num_cb     = id1 & 0xffu;
    uint32_t num_s2     = (id1 >> 16) & 0xffu;
    uint32_t num_smr    = id0 & 0xffu;
    bool exids          = ((id0 >> 8) & 1u) != 0;
    uint32_t pa_code    = (id2 >> 4) & 0xfu;

    if (num_cb == 0 || num_smr == 0 || 2u * num_pages * stride > kSizeSmmu) {
        printf("PlanckGpu: SMMU geometry unsupported (pages=%u stride=0x%x cb=%u smr=%u)\n",
               num_pages, stride, num_cb, num_smr);
        return false;
    }

    // Prepare GMU DMA buffers & 3-level 4K page table
    memset(g_smmu_l1, 0, sizeof(g_smmu_l1));
    memset(g_smmu_l2, 0, sizeof(g_smmu_l2));
    memset(g_smmu_l3, 0, sizeof(g_smmu_l3));
    memset(g_gmu_debug, 0, sizeof(g_gmu_debug));
    memset(g_gmu_log, 0, sizeof(g_gmu_log));
    memset(g_gmu_hfi, 0, sizeof(g_gmu_hfi));

    uint64_t l1_pa = kvtophys(reinterpret_cast<uintptr_t>(g_smmu_l1));
    uint64_t l2_pa = kvtophys(reinterpret_cast<uintptr_t>(g_smmu_l2));
    uint64_t l3_pa = kvtophys(reinterpret_cast<uintptr_t>(g_smmu_l3));

    g_smmu_l1[1]     = (l2_pa & ~0xfffull) | 0x3ull; // 0x4000_0000 .. 0x7fff_ffff
    g_smmu_l2[0x100] = (l3_pa & ~0xfffull) | 0x3ull; // 0x6000_0000 .. 0x601f_ffff
    map_smmu_4k_range(kIovaDebug, g_gmu_debug, 4);
    map_smmu_4k_range(kIovaLog,   g_gmu_log,   4);
    map_smmu_4k_range(kIovaHfi,   g_gmu_hfi,   4);

    // Clean & invalidate every page from CPU D-cache before handing to SMMU / uncached IO alias
    dcache_civac(g_smmu_l1, sizeof(g_smmu_l1));
    dcache_civac(g_smmu_l2, sizeof(g_smmu_l2));
    dcache_civac(g_smmu_l3, sizeof(g_smmu_l3));
    dcache_civac(g_gmu_debug, sizeof(g_gmu_debug));
    dcache_civac(g_gmu_log, sizeof(g_gmu_log));
    dcache_civac(g_gmu_hfi, sizeof(g_gmu_hfi));

    for (uint32_t p = 0; p < 4; ++p) {
        uint64_t hfi_pa = kvtophys(reinterpret_cast<uintptr_t>(g_gmu_hfi) + p * 4096u);
        g_hfi_io_page[p] = ml_io_map(static_cast<uintptr_t>(hfi_pa), 4096);
        if (!g_hfi_io_page[p]) {
            printf("PlanckGpu: ml_io_map failed for HFI page %u (pa=0x%llx)\n",
                   p, static_cast<unsigned long long>(hfi_pa));
            return false;
        }
    }

    // Pick a free context bank (search from top down so we don't collide with GPU CB 0)
    int chosen_cb = -1;
    for (int cb = static_cast<int>(num_cb) - 1; cb >= static_cast<int>(num_s2); --cb) {
        uint32_t cb_off = (num_pages + static_cast<uint32_t>(cb)) * stride;
        uint32_t sctlr = rd32(smmu_va, cb_off);
        if ((sctlr & 1u) == 0) {
            chosen_cb = cb;
            break;
        }
    }
    if (chosen_cb < 0) {
        printf("PlanckGpu: no free SMMU context bank (s2=%u num_cb=%u)\n", num_s2, num_cb);
        return false;
    }

    // Pick an SMR slot (reuse existing SID 5 if present, else pick first invalid slot)
    static constexpr uint32_t kGmuSid = 5u;
    int chosen_smr = -1;
    for (uint32_t i = 0; i < num_smr; ++i) {
        uint32_t smr  = rd32(smmu_va, 0x800 + i * 4u);
        uint32_t s2cr = rd32(smmu_va, 0xc00 + i * 4u);
        bool is_valid = exids ? ((s2cr & (1u << 10)) != 0) : ((smr & (1u << 31)) != 0);
        if (is_valid && (smr & 0xffffu) == kGmuSid) {
            chosen_smr = static_cast<int>(i);
            break;
        }
        if (!is_valid && chosen_smr < 0) {
            chosen_smr = static_cast<int>(i);
        }
    }
    if (chosen_smr < 0) {
        printf("PlanckGpu: no free SMMU SMR slot (num_smr=%u)\n", num_smr);
        return false;
    }

    uint32_t gr1 = stride;
    uint32_t cb_off = (num_pages + static_cast<uint32_t>(chosen_cb)) * stride;
    uint32_t asid = static_cast<uint32_t>(chosen_cb + 1);

    // Program context bank (matches ArmSmmu4KProgram.c + ArmSmmu4KContext.c)
    wr32(smmu_va, cb_off + 0x00, 0); // SCTLR = 0
    wr32(smmu_va, gr1 + 0x800 + static_cast<uint32_t>(chosen_cb) * 4u, 1u); // CBA2R = AArch64
    wr32(smmu_va, gr1 + static_cast<uint32_t>(chosen_cb) * 4u, 0x1f300u);   // CBAR = S1 trans, S2 bypass
    uint32_t tcr2 = (7u << 15) | (1u << 4) | pa_code;                       // SEP=7, AS=16b, PASIZE
    uint32_t tcr  = (2u << 30) | 0x2000u | (64u - 32u) | (1u << 23);        // TG1=4K, TG0=4K, non-coherent walk, T0SZ=32, EPD1=1
    wr32(smmu_va, cb_off + 0x10, tcr2);
    wr32(smmu_va, cb_off + 0x30, tcr);
    wr64(smmu_va, cb_off + 0x20, (static_cast<uint64_t>(asid) << 48) | (l1_pa & ~0xfffull)); // TTBR0
    wr64(smmu_va, cb_off + 0x28, (static_cast<uint64_t>(asid) << 48));                       // TTBR1
    wr32(smmu_va, cb_off + 0x38, 0xff44u); // MAIR0: attr0=0x44 NC, attr1=0xff WBWA
    wr32(smmu_va, cb_off + 0x3c, 0u);      // MAIR1
    wr32(smmu_va, cb_off + 0x58, ~0u);     // clear FSR

    // TLBIALL + TLBSYNC
    wr32(smmu_va, cb_off + 0x618, 0u);
    wr32(smmu_va, cb_off + 0x7f0, ~0u);
    for (int i = 0; i < 1000; ++i) {
        if ((rd32(smmu_va, cb_off + 0x7f4) & 1u) == 0) break;
        delay(1);
    }

    // Enable CB (M=1, TRE=1, AFE=1, CFIE=1, CFRE=1, ASIDPNE=1)
    wr32(smmu_va, cb_off + 0x00, 0x1067u);
    uint32_t sctlr_rb = rd32(smmu_va, cb_off + 0x00);

    // Program SMR + S2CR for SID 5 -> CB chosen_cb
    uint32_t smr_val  = (exids ? 0u : (1u << 31)) | kGmuSid;
    uint32_t s2cr_val = (exids ? (1u << 10) : 0u) | static_cast<uint32_t>(chosen_cb);
    wr32(smmu_va, 0x800 + static_cast<uint32_t>(chosen_smr) * 4u, smr_val);
    wr32(smmu_va, 0xc00 + static_cast<uint32_t>(chosen_smr) * 4u, s2cr_val);

    // Ensure global SMMU is enabled (CLIENTPD=0), keeping unmatched streams in bypass (USFCFG=0) if we enable it
    if (scr0 & 1u) {
        uint32_t new_scr0 = (scr0 & ~1u) | (1u << 1) | (1u << 2) | (exids ? (1u << 3) : 0u);
        wr32(smmu_va, 0x000, new_scr0);
    }
    uint32_t scr0_after = rd32(smmu_va, 0x000);

    printf("PlanckGpu: SMMU SID=%u -> CB%d(off=0x%x) SMR[%d]=0x%x S2CR=0x%x sctlr=0x%x scr0=0x%x->0x%x l1=0x%llx\n",
           kGmuSid, chosen_cb, cb_off, chosen_smr,
           rd32(smmu_va, 0x800 + static_cast<uint32_t>(chosen_smr) * 4u),
           rd32(smmu_va, 0xc00 + static_cast<uint32_t>(chosen_smr) * 4u),
           sctlr_rb, scr0, scr0_after, static_cast<unsigned long long>(l1_pa));

    *out_cb_idx = static_cast<uint32_t>(chosen_cb);
    *out_cb_off = cb_off;
    return (sctlr_rb & 1u) != 0;
}

// ---------------------------------------------------------------------------
// Legacy HFI v1 Queue Engine (A630: queue IDs 0, 4, 5; NO 4-dword padding!)
// ---------------------------------------------------------------------------
static uint32_t g_hfi_seq = 0;

static void hfi_init_legacy() {
    // Queue Table Header (6 dwords @ offset 0)
    // Followed by 3 Queue Headers (12 dwords = 48 bytes each @ offsets 24, 72, 120)
    // Total table bytes = 24 + 3 * 48 = 168 bytes
    hfi_wr32(0,  0u);          // version = 0
    hfi_wr32(4,  168u);        // size in bytes (matches a6xx_hfi.c: table_size = sizeof(*table) + 3*sizeof(*hdr))
    hfi_wr32(8,  24u >> 2);    // qhdr0_offset in dwords (6)
    hfi_wr32(12, 48u >> 2);    // qhdr_size in dwords (12)
    hfi_wr32(16, 3u);          // num_queues
    hfi_wr32(20, 3u);          // active_queues

    static const uint32_t q_ids[3] = { 0u, 4u, 5u }; // legacy: cmd=0, resp=4, dbg=5
    for (uint32_t q = 0; q < 3; ++q) {
        uint32_t h = 24u + q * 48u;
        uint32_t q_iova = kIovaHfi + (q + 1u) * 4096u;
        hfi_wr32(h +  0, 1u);               // status = active
        hfi_wr32(h +  4, q_iova);           // iova
        hfi_wr32(h +  8, (10u << 8) | q_ids[q]); // type
        hfi_wr32(h + 12, 4096u >> 2);       // size in dwords (1024)
        hfi_wr32(h + 16, 0u);               // msg_size
        hfi_wr32(h + 20, 0u);               // dropped
        hfi_wr32(h + 24, 1u);               // rx_watermark
        hfi_wr32(h + 28, 1u);               // tx_watermark
        hfi_wr32(h + 32, 1u);               // rx_request
        hfi_wr32(h + 36, 0u);               // tx_request
        hfi_wr32(h + 40, 0u);               // read_index
        hfi_wr32(h + 44, 0u);               // write_index
    }
    g_hfi_seq = 0;
}

static bool hfi_send_legacy(uintptr_t gmu_va, uint32_t id, uint32_t *words, uint32_t dwords,
                            uint32_t *resp_payload, uint32_t resp_max_words, uint32_t *out_err) {
    if (out_err) *out_err = 0;
    uint32_t seq = (++g_hfi_seq) % 0xfffu;
    if (seq == 0) seq = (++g_hfi_seq) % 0xfffu;
    words[0] = (seq << 20) | (0u << 16) | ((dwords & 0xffu) << 8) | (id & 0xffu);

    // Command queue = Queue 0 (header @ 24, data @ 4096)
    uint32_t cmd_hdr = 24u;
    uint32_t cmd_sz  = hfi_rd32(cmd_hdr + 12); // 1024 dwords
    uint32_t widx    = hfi_rd32(cmd_hdr + 44);
    for (uint32_t i = 0; i < dwords; ++i) {
        hfi_wr32(4096u + widx * 4u, words[i]);
        widx = (widx + 1u) % cmd_sz;
    }
    hfi_wr32(cmd_hdr + 44, widx);

    // Ring GMU HFI doorbell
    wr32(gmu_va, kGmuHost2GmuIntrSet * 4u, 1u);

    // Wait for MSGQ interrupt (up to 500 ms)
    uint32_t resp_hdr = 24u + 48u; // Queue 1 header @ 72, data @ 8192
    uint32_t resp_sz  = hfi_rd32(resp_hdr + 12);

    for (int tries = 0; tries < 5000; ++tries) {
        uint32_t info = rd32(gmu_va, kGmuGmu2HostIntrInfo * 4u);
        uint32_t r_ridx = hfi_rd32(resp_hdr + 40);
        uint32_t r_widx = hfi_rd32(resp_hdr + 44);
        if ((info & 1u) || (r_ridx != r_widx)) {
            if (info & 1u) {
                wr32(gmu_va, kGmuGmu2HostIntrClr * 4u, 1u);
            }
            while (r_ridx != r_widx) {
                uint32_t pkt_hdr = hfi_rd32(8192u + r_ridx * 4u);
                uint32_t pkt_id  = pkt_hdr & 0xffu;
                uint32_t pkt_dw  = (pkt_hdr >> 8) & 0xffu;
                if (pkt_dw == 0 || pkt_dw > 64) {
                    printf("PlanckGpu: HFI corrupt resp hdr=0x%x\n", pkt_hdr);
                    return false;
                }
                uint32_t buf[64];
                for (uint32_t i = 0; i < pkt_dw; ++i) {
                    buf[i] = hfi_rd32(8192u + r_ridx * 4u);
                    r_ridx = (r_ridx + 1u) % resp_sz;
                }
                hfi_wr32(resp_hdr + 40, r_ridx);

                if (pkt_id == 100u) { // HFI_F2H_MSG_ERROR
                    printf("PlanckGpu: HFI GMU_ERROR code=%u p0=0x%x p1=0x%x\n",
                           pkt_dw > 1 ? buf[1] : 0u,
                           pkt_dw > 2 ? buf[2] : 0u,
                           pkt_dw > 3 ? buf[3] : 0u);
                    r_widx = hfi_rd32(resp_hdr + 44);
                    continue;
                }
                uint32_t ret_hdr = (pkt_dw > 1) ? buf[1] : 0u;
                uint32_t ret_seq = (ret_hdr >> 20) & 0xfffu;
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
                printf("PlanckGpu: HFI skip resp id=%u ret_seq=%u want=%u\n", pkt_id, ret_seq, seq);
                r_widx = hfi_rd32(resp_hdr + 44);
            }
        }
        delay(100);
    }
    printf("PlanckGpu: HFI timeout id=%u seq=%u intr=0x%x ao=0x%x\n",
           id, seq, rd32(gmu_va, kGmuGmu2HostIntrInfo * 4u),
           rd32(gmu_va, kGmuAoHostIntrStatus * 4u));
    return false;
}

// ---------------------------------------------------------------------------
// Main Staged Probe Entrypoint
// ---------------------------------------------------------------------------
static void dump_smmu_faults(uintptr_t smmu_va, uint32_t cb_off) {
    printf("PlanckGpu: SMMU sGFSR=0x%x sGFSYNR0=0x%x CB_FSR=0x%x CB_FAR=0x%llx CB_FSYNR0=0x%x\n",
           rd32(smmu_va, 0x048), rd32(smmu_va, 0x050),
           rd32(smmu_va, cb_off + 0x58),
           static_cast<unsigned long long>(rd64(smmu_va, cb_off + 0x60)),
           rd32(smmu_va, cb_off + 0x68));
}

void run_probe(uint32_t mode) {
    printf("PlanckGpu: === Adreno 630 Stage 1 probe start (mode=%u, gmu_fw=%u bytes) ===\n",
           mode, static_cast<unsigned>(sizeof(kPlanckA630GmuFw)));

    uintptr_t gcc_va   = ml_io_map(kPhysGcc,   kSizeGcc);
    uintptr_t gpucc_va = ml_io_map(kPhysGpucc, kSizeGpucc);
    uintptr_t db_va    = ml_io_map(kPhysCmdDb, kSizeCmdDb);
    if (!gcc_va || !gpucc_va || !db_va) {
        printf("PlanckGpu: failed to map GCC/GPUCC/cmd-db\n");
        return;
    }

    // ---- Mode 1: Read-only GCC + cmd-db + GPUCC ----
    uint32_t cfg_ahb  = rd32(gcc_va, kGccGpuCfgAhb);
    uint32_t memnoc   = rd32(gcc_va, kGccGpuMemnocGfx);
    uint32_t snoc_dvm = rd32(gcc_va, kGccGpuSnocDvmGfx);
    uint32_t ddr_axi  = rd32(gcc_va, kGccDdrssGpuAxi);
    uint32_t gpll0_v  = rd32(gcc_va, kGccGpll0Vote);
    printf("PlanckGpu: [M1] GCC cfg_ahb=0x%x memnoc=0x%x dvm=0x%x axi=0x%x gpll0_vote=0x%x\n",
           cfg_ahb, memnoc, snoc_dvm, ddr_axi, gpll0_v);

    CmdDbInfo db = parse_cmd_db(db_va);

    if (cfg_ahb & 1u) {
        printf("PlanckGpu: [M1] GPUCC cx_gdscr=0x%x cx_hwctrl=0x%x gx_gdscr=0x%x cx_gmu=0x%x cxo=0x%x rcgr=0x%x/0x%x pll1=0x%x\n",
               rd32(gpucc_va, kGpuccCxGdscr), rd32(gpucc_va, kGpuccCxGdsHwCtrl),
               rd32(gpucc_va, kGpuccGxGdscr), rd32(gpucc_va, kGpuccCxGmuClk),
               rd32(gpucc_va, kGpuccCxoClk), rd32(gpucc_va, kGpuccGmuRcgr),
               rd32(gpucc_va, kGpuccGmuRcgr + 4), rd32(gpucc_va, kGpuccPll1Mode));
    } else {
        printf("PlanckGpu: [M1] GPUCC skipped (gcc_gpu_cfg_ahb_clk disabled)\n");
    }
    if (mode < 2) return;

    // ---- Mode 2: Enable GCC_GPU_CFG_AHB + GPU_CX_GDSC + SMMU read-only dump ----
    if (!(cfg_ahb & 1u)) {
        wr32(gcc_va, kGccGpuCfgAhb, cfg_ahb | 1u);
        delay(5);
        cfg_ahb = rd32(gcc_va, kGccGpuCfgAhb);
    }
    uint32_t cx_gdscr = rd32(gpucc_va, kGpuccCxGdscr);
    uint32_t cx_hwctrl = rd32(gpucc_va, kGpuccCxGdsHwCtrl);
    if (!(cx_gdscr & (1u << 31))) {
        wr32(gpucc_va, kGpuccCxGdscr, cx_gdscr & ~1u); // clear SW_COLLAPSE
        delay(1);
        for (int i = 0; i < 500; ++i) {
            cx_hwctrl = rd32(gpucc_va, kGpuccCxGdsHwCtrl);
            if (cx_hwctrl & (1u << 31)) break;
            delay(10);
        }
        cx_gdscr = rd32(gpucc_va, kGpuccCxGdscr);
    }
    // Enable GCC GPU bus clocks (required for Adreno SMMU)
    wr32(gcc_va, kGccGpuMemnocGfx,  rd32(gcc_va, kGccGpuMemnocGfx)  | 1u);
    wr32(gcc_va, kGccDdrssGpuAxi,   rd32(gcc_va, kGccDdrssGpuAxi)   | 1u);
    wr32(gcc_va, kGccGpuSnocDvmGfx, rd32(gcc_va, kGccGpuSnocDvmGfx) | 1u);
    delay(10);

    printf("PlanckGpu: [M2] cfg_ahb=0x%x cx_gdscr=0x%x cx_hwctrl=0x%x gx_gdscr=0x%x memnoc=0x%x axi=0x%x\n",
           cfg_ahb, cx_gdscr, cx_hwctrl, rd32(gpucc_va, kGpuccGxGdscr),
           rd32(gcc_va, kGccGpuMemnocGfx), rd32(gcc_va, kGccDdrssGpuAxi));
    if (!(cx_gdscr & (1u << 31)) && !(cx_hwctrl & (1u << 31))) {
        printf("PlanckGpu: [M2] FAIL gpu_cx_gdsc did not power on\n");
        return;
    }

    uintptr_t smmu_va = ml_io_map(kPhysSmmu, kSizeSmmu);
    if (!smmu_va) {
        printf("PlanckGpu: [M2] failed to map SMMU\n");
        return;
    }
    uint32_t scr0 = rd32(smmu_va, 0x000);
    uint32_t id0  = rd32(smmu_va, 0x020);
    uint32_t id1  = rd32(smmu_va, 0x024);
    uint32_t id2  = rd32(smmu_va, 0x028);
    uint32_t gfsr = rd32(smmu_va, 0x048);
    uint32_t nsmr = id0 & 0xffu;
    uint32_t ncb  = id1 & 0xffu;
    bool exids    = ((id0 >> 8) & 1u) != 0;
    printf("PlanckGpu: [M2] SMMU sCR0=0x%x IDR0=0x%x(smr=%u exids=%u) IDR1=0x%x(cb=%u pg64k=%u npg=%u) IDR2=0x%x gfsr=0x%x\n",
           scr0, id0, nsmr, exids ? 1u : 0u, id1, ncb, (id1 >> 31) & 1u,
           1u << (((id1 >> 28) & 7u) + 1u), id2, gfsr);
    uint32_t smr_valid = 0;
    for (uint32_t i = 0; i < nsmr && i < 64; ++i) {
        uint32_t smr  = rd32(smmu_va, 0x800 + i * 4u);
        uint32_t s2cr = rd32(smmu_va, 0xc00 + i * 4u);
        bool v = exids ? ((s2cr & (1u << 10)) != 0) : ((smr & (1u << 31)) != 0);
        if (v) {
            if (smr_valid < 8) {
                printf("PlanckGpu: [M2]   SMR[%u]=0x%x S2CR=0x%x\n", i, smr, s2cr);
            }
            ++smr_valid;
        }
    }
    printf("PlanckGpu: [M2] SMMU valid_smrs=%u\n", smr_valid);
    if (mode < 3) return;

    // ---- Mode 3: Enable GMU 200 MHz clocks + inspect GMU/RSCC/PDC ----
    wr32(gcc_va, kGccGpll0Vote, rd32(gcc_va, kGccGpll0Vote) | (1u << 15) | (1u << 16));
    delay(10);
    bool rcg_ok = rcg2_set(gpucc_va, kGpuccGmuRcgr, 6u /* GPLL0_OUT_MAIN_DIV */, 2u /* div 1.5 -> 200 MHz */);
    uint32_t cx_gmu = rd32(gpucc_va, kGpuccCxGmuClk);
    cx_gmu = (cx_gmu & ~0xff0u) | (0xfu << 8) | (0xfu << 4); // wake=0xf, sleep=0xf
    wr32(gpucc_va, kGpuccCxGmuClk, cx_gmu | 1u);
    wr32(gpucc_va, kGpuccCxoClk, rd32(gpucc_va, kGpuccCxoClk) | 1u);
    bool gmu_clk_ok = false;
    for (int i = 0; i < 500; ++i) {
        cx_gmu = rd32(gpucc_va, kGpuccCxGmuClk);
        if ((cx_gmu & (1u << 31)) == 0) { gmu_clk_ok = true; break; }
        delay(1);
    }
    printf("PlanckGpu: [M3] rcg_ok=%u gmu_clk_ok=%u vote=0x%x rcgr=0x%x/0x%x cx_gmu=0x%x cxo=0x%x\n",
           rcg_ok ? 1u : 0u, gmu_clk_ok ? 1u : 0u,
           rd32(gcc_va, kGccGpll0Vote), rd32(gpucc_va, kGpuccGmuRcgr),
           rd32(gpucc_va, kGpuccGmuRcgr + 4), cx_gmu, rd32(gpucc_va, kGpuccCxoClk));
    if (!rcg_ok || !gmu_clk_ok) {
        printf("PlanckGpu: [M3] FAIL GMU clock did not start\n");
        return;
    }

    uintptr_t gmu_va    = ml_io_map(kPhysGmu,    kSizeGmu);
    uintptr_t rscc_va   = gmu_va ? (gmu_va + 0x23000ul) : 0;
    uintptr_t pdc_va    = ml_io_map(kPhysPdc,    kSizePdc);
    uintptr_t pdcseq_va = ml_io_map(kPhysPdcSeq, kSizePdcSeq);
    uintptr_t gpu_va    = ml_io_map(kPhysGpu,    kSizeGpu);
    if (!gmu_va || !pdc_va || !pdcseq_va || !gpu_va) {
        printf("PlanckGpu: [M3] failed to map GMU/PDC/GPU\n");
        return;
    }

    printf("PlanckGpu: [M3] GMU sysreset=0x%x rscc_busy=0x%x hfi_st=0x%x sptprac=0x%x ao_intr=0x%x pdc_en=0x%x\n",
           rd32(gmu_va, kGmuCm3Sysreset * 4u),
           rd32(rscc_va, kRsccSeqBusyDrv0 * 4u),
           rd32(gmu_va, kGmuHfiCtrlStatus * 4u),
           rd32(gmu_va, kGmuSptpracPwrClkStatus * 4u),
           rd32(gmu_va, kGmuAoHostIntrStatus * 4u),
           rd32(pdc_va, kPdcGpuEnablePdc * 4u));
    if (mode < 4) return;

    // ---- Mode 4: SMMU SID 5 + PDC/RSCC init + a630_gmu.bin load + CM3 boot ----
    uint32_t cb_idx = 0, cb_off = 0;
    if (!setup_gmu_smmu(smmu_va, &cb_idx, &cb_off)) {
        printf("PlanckGpu: [M4] FAIL SMMU setup\n");
        return;
    }

    // Initialize HFI queue structures in uncached HFI memory before releasing GMU
    hfi_init_legacy();

    // Clear and mask GMU AO + GMU2HOST interrupts
    wr32(gmu_va, kGmuAoHostIntrClr * 4u, ~0u);
    wr32(gmu_va, kGmuAoHostIntrMask * 4u, ~0x29u);
    wr32(gmu_va, kGmuGmu2HostIntrClr * 4u, ~0u);

    // a6xx_gmu_rpmh_init (A630: RSCC uCode + PDC seq uCode + PDC TCS1/TCS3 with offset 0x30080)
    wr32(rscc_va, kRsccRscStatus0Drv0 * 4u, 1u << 24); // disable SDE clock gating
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

    // A630 RSCC sequencer uCode
    static const uint32_t kA630RsccSeq[5] = {
        0xa7a506a0u, 0xa1e6a6e7u, 0xa2e081e1u, 0xe9a982e2u, 0x0020e8a8u
    };
    for (uint32_t i = 0; i < 5; ++i) {
        wr32(rscc_va, (kRsccSeqMem0Drv0 + i) * 4u, kA630RsccSeq[i]);
    }

    // A630 PDC sequencer uCode @ 0x0b480000
    static const uint32_t kA630PdcSeq[5] = {
        0xfebea1e1u, 0xa5a4a3a2u, 0x8382a6e0u, 0xbce3e284u, 0x002081fcu
    };
    for (uint32_t i = 0; i < 5; ++i) {
        wr32(pdcseq_va, i * 4u, kA630PdcSeq[i]);
    }

    // A630 PDC TCS1 (sleep) & TCS3 (wake) @ 0x0b280000 (pdc_address_offset = 0x30080)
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

    // a6xx_rpmh_stop (non-fatal if timed out, matching Linux)
    wr32(gmu_va, kGmuRsccControlReq * 4u, 1u);
    bool rsc_stop_ok = false;
    for (int i = 0; i < 100; ++i) {
        if (rd32(rscc_va, kRsccRscStatus0Drv0 * 4u) & (1u << 16)) { rsc_stop_ok = true; break; }
        delay(100);
    }
    wr32(gmu_va, kGmuRsccControlReq * 4u, 0u);

    // a6xx_gmu_fw_start (cold): TCM retention + a6xx_rpmh_start
    wr32(gmu_va, kGmuGeneral7 * 4u, 1u);
    wr32(gmu_va, kGmuRsccControlReq * 4u, 1u << 1);
    bool rsc_ack_ok = false, rsc_idle_ok = false;
    for (int i = 0; i < 100; ++i) {
        if (rd32(gmu_va, kGmuRsccControlAck * 4u) & (1u << 1)) { rsc_ack_ok = true; break; }
        delay(100);
    }
    for (int i = 0; i < 100 && rsc_ack_ok; ++i) {
        if (rd32(rscc_va, kRsccSeqBusyDrv0 * 4u) == 0) { rsc_idle_ok = true; break; }
        delay(100);
    }
    wr32(gmu_va, kGmuRsccControlReq * 4u, 0u);
    printf("PlanckGpu: [M4] RPMh rsc_stop=%u rsc_ack=%u rsc_idle=%u\n",
           rsc_stop_ok ? 1u : 0u, rsc_ack_ok ? 1u : 0u, rsc_idle_ok ? 1u : 0u);
    if (!rsc_ack_ok || !rsc_idle_ok) {
        printf("PlanckGpu: [M4] FAIL RSCC wakeup (ack=0x%x busy=0x%x ao=0x%x)\n",
               rd32(gmu_va, kGmuRsccControlAck * 4u),
               rd32(rscc_va, kRsccSeqBusyDrv0 * 4u),
               rd32(gmu_va, kGmuAoHostIntrStatus * 4u));
        return;
    }

    // Load a630_gmu.bin (raw 32 KiB) directly into GMU ITCM+DTCM
#if !PLANCK_HAVE_A630_GMU_FW
    printf("PlanckGpu: [M4] SKIP a630_gmu.bin not embedded in this build\n");
    return;
#else
    const uint32_t fw_words = sizeof(kPlanckA630GmuFw) / 4u;
    for (uint32_t i = 0; i < fw_words; ++i) {
        uint32_t w = static_cast<uint32_t>(kPlanckA630GmuFw[i * 4 + 0]) |
                    (static_cast<uint32_t>(kPlanckA630GmuFw[i * 4 + 1]) << 8) |
                    (static_cast<uint32_t>(kPlanckA630GmuFw[i * 4 + 2]) << 16) |
                    (static_cast<uint32_t>(kPlanckA630GmuFw[i * 4 + 3]) << 24);
        wr32(gmu_va, (kGmuCm3ItcmStart + i) * 4u, w);
    }
    uint32_t rb0 = rd32(gmu_va, kGmuCm3ItcmStart * 4u);
    uint32_t rb1 = rd32(gmu_va, (kGmuCm3ItcmStart + 1) * 4u);
    printf("PlanckGpu: [M4] loaded a630_gmu.bin (%u words) rb=[0x%x, 0x%x]\n", fw_words, rb0, rb1);
#endif

    // Boot registers + a6xx_gmu_power_config (idle_level = ACTIVE)
    static constexpr uint32_t kChipIdA630 = 0x06030002u;
    uint32_t gmu_chipid = (kChipIdA630 & 0xffff0000u) |
                         ((kChipIdA630 << 4) & 0xf000u) |
                         ((kChipIdA630 << 8) & 0x0f00u);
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

    // a6xx_gmu_start
    uint32_t fw_ver = rd32(gmu_va, kGmuCoreFwVersion * 4u);
    uint32_t ready_mask = (fw_ver <= 0x20010004u) ? 0xffffffffu : 0x1ffu;
    uint32_t ready_val  = (fw_ver <= 0x20010004u) ? 0xbabefaceu : 0x100u;

    wr32(gmu_va, kGmuCm3Sysreset * 4u, 1u);
    wr32(gmu_va, kGmuPwrColCpResp * 4u, 0u);
    wr32(gmu_va, kGmuCm3Sysreset * 4u, 0u);

    uint32_t init_res = 0;
    bool cm3_ok = false;
    for (int i = 0; i < 1000; ++i) {
        init_res = rd32(gmu_va, kGmuCm3FwInitResult * 4u);
        if ((init_res & ready_mask) == ready_val) { cm3_ok = true; break; }
        delay(100);
    }
    printf("PlanckGpu: [M4] CM3 boot ok=%u fw_ver=0x%x init_res=0x%x (want 0x%x) ao=0x%x intr=0x%x\n",
           cm3_ok ? 1u : 0u, fw_ver, init_res, ready_val,
           rd32(gmu_va, kGmuAoHostIntrStatus * 4u),
           rd32(gmu_va, kGmuGmu2HostIntrInfo * 4u));
    if (!cm3_ok) {
        dump_smmu_faults(smmu_va, cb_off);
        wr32(gmu_va, kGmuCm3Sysreset * 4u, 1u); // hold back in reset on failure
        return;
    }
    if (mode < 5) return;

    // ---- Mode 5: A630 GX rail on (OOB BOOT_SLUMBER) + SPTPRAC enable + GPU RBBM_STATUS ----
    if (!db.valid) {
        printf("PlanckGpu: [M5] FAIL cmd-db invalid, cannot compute ARC votes\n");
        return;
    }

    // SDM845/SDM850 GPU OPPs (sdm845.dtsi, index 0 = off)
    static const uint32_t kGpuFreqKhz[8] = {
        0u, 257000u, 342000u, 414000u, 520000u, 596000u, 675000u, 710000u
    };
    static const uint32_t kGpuLvl[8] = {
        0u, 64u, 128u, 192u, 256u, 320u, 384u, 416u
    };
    static const uint32_t kGmuFreqKhz[3] = { 0u, 200000u, 400000u };
    static const uint32_t kGmuLvl[3]     = { 0u, 48u, 128u };

    uint32_t gx_votes[8];
    uint32_t cx_votes[3];
    for (uint32_t i = 0; i < 8; ++i) gx_votes[i] = build_arc_vote(db.gfx, db.mx, kGpuLvl[i]);
    for (uint32_t i = 0; i < 3; ++i) cx_votes[i] = build_arc_vote(db.cx,  db.mx, kGmuLvl[i]);

    // a6xx_gmu_gfx_rail_on: use highest OPP vote (index 7)
    uint32_t boot_vote = gx_votes[7];
    wr32(gmu_va, kGmuBootSlumberOpt * 4u, 0u);
    wr32(gmu_va, kGmuGxVoteIdx * 4u, boot_vote & 0xffu);
    wr32(gmu_va, kGmuMxVoteIdx * 4u, (boot_vote >> 8) & 0xffu);

    // OOB GMU_OOB_BOOT_SLUMBER: legacy set=22, ack=30, clear=30
    wr32(gmu_va, kGmuHost2GmuIntrSet * 4u, 1u << 22);
    bool oob_ok = false;
    uint32_t oob_info = 0;
    for (int i = 0; i < 100; ++i) {
        oob_info = rd32(gmu_va, kGmuGmu2HostIntrInfo * 4u);
        if (oob_info & (1u << 30)) { oob_ok = true; break; }
        delay(100);
    }
    wr32(gmu_va, kGmuGmu2HostIntrClr * 4u, 1u << 30);

    // a6xx_sptprac_enable
    bool sptp_ok = false;
    uint32_t sptp_st = 0;
    if (oob_ok) {
        wr32(gmu_va, kGmuGxSptpracPwrCtrl * 4u, 0x778000u);
        for (int i = 0; i < 100; ++i) {
            sptp_st = rd32(gmu_va, kGmuSptpracPwrClkStatus * 4u);
            if ((sptp_st & 0x38u) == 0x28u) { sptp_ok = true; break; }
            delay(10);
        }
    }
    uint32_t gx_gdscr = rd32(gpucc_va, kGpuccGxGdscr);
    printf("PlanckGpu: [M5] boot_vote=0x%x oob_ok=%u(info=0x%x) sptp_ok=%u(st=0x%x) gx_gdscr=0x%x rpmh_st=0x%x\n",
           boot_vote, oob_ok ? 1u : 0u, oob_info, sptp_ok ? 1u : 0u, sptp_st, gx_gdscr,
           rd32(gmu_va, kGmuRpmhPowerState * 4u));

    if (oob_ok && (sptp_st & 0xc0u) == 0) {
        uint32_t rbbm0 = rd32(gpu_va, kGpuRbbmStatus  * 4u);
        uint32_t rbbm1 = rd32(gpu_va, kGpuRbbmStatus1 * 4u);
        uint32_t rbbm2 = rd32(gpu_va, kGpuRbbmStatus2 * 4u);
        uint32_t rbbm3 = rd32(gpu_va, kGpuRbbmStatus3 * 4u);
        printf("PlanckGpu: [M5] GX ONLINE! RBBM_STATUS=[0x%x, 0x%x, 0x%x, 0x%x]\n",
               rbbm0, rbbm1, rbbm2, rbbm3);
    } else {
        printf("PlanckGpu: [M5] FAIL GX did not come online\n");
        dump_smmu_faults(smmu_va, cb_off);
        return;
    }
    if (mode < 6) return;

    // ---- Mode 6: A630 HFI v1 Full Handshake ----
    wr32(gmu_va, kGmuHfiCtrlInit * 4u, 1u);
    bool hfi_up = false;
    for (int i = 0; i < 100; ++i) {
        if (rd32(gmu_va, kGmuHfiCtrlStatus * 4u) & 1u) { hfi_up = true; break; }
        delay(100);
    }
    printf("PlanckGpu: [M6] HFI ctrl_status=0x%x up=%u\n",
           rd32(gmu_va, kGmuHfiCtrlStatus * 4u), hfi_up ? 1u : 0u);
    if (!hfi_up) {
        dump_smmu_faults(smmu_va, cb_off);
        return;
    }

    uint32_t err = 0;

    // 1) HFI_H2F_MSG_INIT (id=0, 5 dwords)
    uint32_t msg_init[5] = { 0u, 0u, kIovaDebug, 16384u, 1u /* GMU_COLD_BOOT */ };
    if (!hfi_send_legacy(gmu_va, 0u, msg_init, 5u, nullptr, 0u, &err)) {
        printf("PlanckGpu: [M6] FAIL HFI_INIT err=%u\n", err);
        dump_smmu_faults(smmu_va, cb_off);
        return;
    }
    printf("PlanckGpu: [M6] HFI_INIT OK\n");

    // 2) HFI_H2F_MSG_FW_VERSION (id=1, 2 dwords)
    uint32_t msg_ver[2] = { 0u, (1u << 28) | (1u << 19) | (1u << 17) };
    uint32_t fw_resp[4] = {};
    if (!hfi_send_legacy(gmu_va, 1u, msg_ver, 2u, fw_resp, 4u, &err)) {
        printf("PlanckGpu: [M6] FAIL HFI_FW_VERSION err=%u\n", err);
        return;
    }
    printf("PlanckGpu: [M6] HFI_FW_VERSION OK resp=0x%x\n", fw_resp[0]);

    // 3) HFI_H2F_MSG_PERF_TABLE v1 (id=4: hdr + 2 counts + 16*(vote,freq) + 4*(vote,freq) = 43 dwords)
    uint32_t msg_perf[43];
    memset(msg_perf, 0, sizeof(msg_perf));
    msg_perf[1] = 8u; // num_gpu_levels
    msg_perf[2] = 3u; // num_gmu_levels
    for (uint32_t i = 0; i < 8; ++i) {
        msg_perf[3 + i * 2 + 0] = gx_votes[i];
        msg_perf[3 + i * 2 + 1] = kGpuFreqKhz[i];
    }
    for (uint32_t i = 0; i < 3; ++i) {
        msg_perf[35 + i * 2 + 0] = cx_votes[i];
        msg_perf[35 + i * 2 + 1] = kGmuFreqKhz[i];
    }
    if (!hfi_send_legacy(gmu_va, 4u, msg_perf, 43u, nullptr, 0u, &err)) {
        printf("PlanckGpu: [M6] FAIL HFI_PERF_TABLE err=%u\n", err);
        return;
    }
    printf("PlanckGpu: [M6] HFI_PERF_TABLE OK\n");

    // 4) HFI_H2F_MSG_BW_TABLE (id=3: a6xx_build_bw_table, 160 dwords)
    uint32_t msg_bw[160];
    memset(msg_bw, 0, sizeof(msg_bw));
    msg_bw[1] = 1u;    // bw_level_num
    msg_bw[2] = 3u;    // cnoc_cmds_num
    msg_bw[3] = 3u;    // ddr_cmds_num
    msg_bw[4] = 0x05u; // cnoc_wait_bitmask
    msg_bw[5] = 0x07u; // ddr_wait_bitmask
    // cnoc_cmds_addrs[0..5] @ [6..11]
    msg_bw[6] = 0x50034u;
    msg_bw[7] = 0x5007cu;
    msg_bw[8] = 0x5004cu;
    // cnoc_cmds_data[0][0..5] @ [12..17]
    msg_bw[12] = 0x40000000u;
    msg_bw[13] = 0x00000000u;
    msg_bw[14] = 0x40000000u;
    // cnoc_cmds_data[1][0..5] @ [18..23]
    msg_bw[18] = 0x60000001u;
    msg_bw[19] = 0x20000001u;
    msg_bw[20] = 0x60000001u;
    // ddr_cmds_addrs[0..7] @ [24..31]
    msg_bw[24] = 0x50000u;
    msg_bw[25] = 0x5005cu;
    msg_bw[26] = 0x5000cu;
    // ddr_cmds_data[0][0..7] @ [32..39]
    msg_bw[32] = 0x40000000u;
    msg_bw[33] = 0x40000000u;
    msg_bw[34] = 0x40000000u;
    if (!hfi_send_legacy(gmu_va, 3u, msg_bw, 160u, nullptr, 0u, &err)) {
        printf("PlanckGpu: [M6] FAIL HFI_BW_TABLE err=%u\n", err);
        return;
    }
    printf("PlanckGpu: [M6] HFI_BW_TABLE OK\n");

    // 5) HFI_H2F_MSG_TEST (id=5, 1 dword)
    uint32_t msg_test[1] = { 0u };
    bool test_ok = hfi_send_legacy(gmu_va, 5u, msg_test, 1u, nullptr, 0u, &err);
    printf("PlanckGpu: [M6] HFI_TEST ok=%u err=%u\n", test_ok ? 1u : 0u, err);

    // Final health check
    wr32(gmu_va, kGmuGmu2HostIntrClr * 4u, ~0u);
    wr32(gmu_va, kGmuGmu2HostIntrMask * 4u, ~(1u << 23));
    printf("PlanckGpu: === STAGE 1 COMPLETE! sptprac=0x%x gx_gdscr=0x%x rbbm=0x%x ao=0x%x smmu_fsr=0x%x ===\n",
           rd32(gmu_va, kGmuSptpracPwrClkStatus * 4u),
           rd32(gpucc_va, kGpuccGxGdscr),
           rd32(gpu_va, kGpuRbbmStatus * 4u),
           rd32(gmu_va, kGmuAoHostIntrStatus * 4u),
           rd32(smmu_va, cb_off + 0x58));
}

} // namespace planck_gpu

extern "C" void planck_gpu_probe_boot(void) {
    uint32_t mode = 0;
    if (PE_parse_boot_argn("planck-gpu", &mode, sizeof(mode)) && mode > 0) {
        planck_gpu::run_probe(mode);
    }
}
