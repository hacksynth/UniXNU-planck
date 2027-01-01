#!/usr/bin/env python3
"""Build the planck board shim (sleep hook + UFS/xHCI IOBlockStorageDevices)."""
from pathlib import Path
import json
import subprocess

ROOT = Path(__file__).resolve().parents[1]
recipe = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
record = json.loads(recipe.read_text().strip().rstrip(','))

output = ROOT / 'build/planck-shim'
output.mkdir(parents=True, exist_ok=True)
source = output / 'PlanckShim.cpp'
object_file = output / 'PlanckShim.o'
archive = output / 'libPlanckShim.a'

source.write_text(r'''
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <sys/types.h>
#include <sys/param.h>
#ifndef NODEV
#define NODEV ((dev_t)-1)
#endif
#include <kern/startup.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBSD.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <libkern/c++/OSKext.h>
#include <libkern/crypto/sha2.h>
#include "PlanckUfsCore.h"

extern "C" {
void (*arm64_platform_sleep_hook)(unsigned int);
uintptr_t ml_io_map(uintptr_t phys_addr, size_t size);
uint64_t kvtophys(uintptr_t addr);
int printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void delay(int usec);
}

namespace {

static inline uint32_t mmio32(uintptr_t base, uint32_t off) {
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
    __asm__ volatile("dmb ld" ::: "memory");
    return v;
}

static inline void mmio32_w(uintptr_t base, uint32_t off, uint32_t v) {
    __asm__ volatile("dmb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(base + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline void mmio64_w(uintptr_t base, uint32_t off, uint64_t v) {
    mmio32_w(base, off, static_cast<uint32_t>(v));
    mmio32_w(base, off + 4, static_cast<uint32_t>(v >> 32));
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

static inline void dcache_ivac(const void *ptr, size_t len) {
    uintptr_t p = reinterpret_cast<uintptr_t>(ptr) & ~63ul;
    uintptr_t end = reinterpret_cast<uintptr_t>(ptr) + len;
    __asm__ volatile("dsb ish" ::: "memory");
    for (; p < end; p += 64) {
        __asm__ volatile("dc ivac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

struct Trb {
    uint64_t param;
    uint32_t status;
    uint32_t ctrl;
};
static_assert(sizeof(Trb) == 16, "TRB must be 16 bytes");

struct ErstEntry {
    uint64_t base;
    uint32_t size;
    uint32_t rsvd;
};

struct Ring {
    Trb *trbs;
    uint64_t phys;
    uint32_t size;
    uint32_t enq;
    uint32_t cycle;
};

static constexpr uint32_t kMaxSlots = 16;
static constexpr size_t kArenaSize = 512 * 1024;
static constexpr uint32_t kDataBufBytes = 65536;
static uint8_t g_xhci_arena[kArenaSize] __attribute__((aligned(4096)));

static constexpr uint32_t kOffDcbaa    = 0x00000;
static constexpr uint32_t kOffSpArr    = 0x01000;
static constexpr uint32_t kOffCmdRing  = 0x02000;
static constexpr uint32_t kOffEvtRing  = 0x03000;
static constexpr uint32_t kOffErst     = 0x04000;
static constexpr uint32_t kOffInCtx    = 0x05000;
static constexpr uint32_t kOffOutRing  = 0x06000;
static constexpr uint32_t kOffInRing   = 0x07000;
static constexpr uint32_t kOffHubRing  = 0x08000;
static constexpr uint32_t kOffCtrlBuf  = 0x09000;
static constexpr uint32_t kOffDataBuf  = 0x10000;
static constexpr uint32_t kOffDevCtx0  = 0x20000;
static constexpr uint32_t kOffEp0Ring0 = 0x30000;
static constexpr uint32_t kOffSpPages  = 0x40000;

struct XhciState {
    uintptr_t base;
    uintptr_t op;
    uintptr_t rt;
    uintptr_t db;
    uint32_t ctx_size;
    uint32_t max_ports;
    uint32_t max_slots;
    uint32_t max_scratch;

    uint8_t *arena_v;
    uint64_t arena_p;

    Ring cmd;
    Trb *evt_v;
    uint64_t evt_p;
    uint32_t evt_size;
    uint32_t evt_deq;
    uint32_t evt_cycle;

    Ring ep0[kMaxSlots + 1];
    Ring bulk_out;
    Ring bulk_in;
    uint32_t dci_out;
    uint32_t dci_in;
    uint32_t bot_slot;
    uint32_t bot_tag;

    uint64_t total_blocks;
    uint32_t block_size;
    char vendor[16];
    char product[24];
    bool ready;
};

static XhciState g_xhci = {};
static IOService *g_planck_block = nullptr;
static IOLock *g_xhci_gate = nullptr;
static uint64_t g_esp_lba = 0;
static IOService *g_planck_ufs_block = nullptr;

static inline uint32_t slot_dev_ctx_off(uint32_t slot) {
    return kOffDevCtx0 + (slot - 1) * 4096u;
}
static inline uint32_t slot_ep0_ring_off(uint32_t slot) {
    return kOffEp0Ring0 + (slot - 1) * 4096u;
}

static void ring_init(Ring *r, uint8_t *arena_v, uint64_t arena_p, uint32_t off, uint32_t size) {
    r->trbs = reinterpret_cast<Trb *>(arena_v + off);
    r->phys = arena_p + off;
    r->size = size;
    r->enq = 0;
    r->cycle = 1;
    memset(r->trbs, 0, size * sizeof(Trb));
}

static void ring_push(Ring *r, uint64_t param, uint32_t status, uint32_t ctrl) {
    if (r->enq == r->size - 1) {
        Trb *link = &r->trbs[r->enq];
        link->param = r->phys;
        link->status = 0;
        link->ctrl = (6u << 10) | (1u << 1) | r->cycle;
        dcache_civac(link, sizeof(Trb));
        r->enq = 0;
        r->cycle ^= 1u;
    }
    Trb *t = &r->trbs[r->enq];
    t->param = param;
    t->status = status;
    t->ctrl = (ctrl & ~1u) | r->cycle;
    dcache_civac(t, sizeof(Trb));
    r->enq++;
}

static inline void spin_us(uint32_t usec) {
    uint64_t deadline = 0;
    clock_interval_to_deadline(usec, kMicrosecondScale, &deadline);
    while (mach_absolute_time() < deadline) {
        __asm__ volatile("yield" ::: "memory");
    }
}

static uint8_t g_ufs_dma[PLANCK_UFS_DMA_BYTES] __attribute__((aligned(4096)));

struct UfsState {
    uintptr_t hc;
    uintptr_t smmu;
    uint8_t *dma;
    uint64_t dma_phys;
    uint32_t block_size;
    uint64_t total_blocks;
    IOLock *gate;
    uint32_t smmu_slot;
    uint32_t smmu_bank;
    bool ready;
    bool poisoned;
};

static UfsState g_ufs = {};

static bool ufs_wait_reg(uintptr_t base, uint32_t off, uint32_t mask,
                         uint32_t value, uint32_t timeout_ms) {
    uint64_t deadline = 0;
    clock_interval_to_deadline(timeout_ms, kMillisecondScale, &deadline);
    do {
        if ((mmio32(base, off) & mask) == value) return true;
        spin_us(10);
    } while (mach_absolute_time() < deadline);
    return false;
}

static uint32_t ufs_smmu_address_bits(uint32_t code) {
    switch (code) {
    case 0: return 32;
    case 1: return 36;
    case 2: return 40;
    case 3: return 42;
    case 4: return 44;
    case 5: return 48;
    default: return 0;
    }
}

static const char *ufs_smmu_bypass(UfsState *u, uint16_t stream, uint16_t mask) {
    uintptr_t smmu = u->smmu;
    uint32_t idr0 = mmio32(smmu, 0x20);
    uint32_t idr1 = mmio32(smmu, 0x24);
    uint32_t idr2 = mmio32(smmu, 0x28);
    uint32_t groups = idr0 & 0xffu;
    uint32_t banks = idr1 & 0xffu;
    uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    uint64_t dma = u->dma_phys;
    uint64_t bytes = PLANCK_UFS_DMA_BYTES;

    if (!(idr0 & (1u << 30)) || !(idr2 & (1u << 12))) {
        return "SMMU AArch64 stage 1 unsupported";
    }
    for (uint32_t shift = 0; shift <= 8; shift += 4) {
        uint32_t bits = ufs_smmu_address_bits((idr2 >> shift) & 0xfu);
        if (!bits || dma >= (1ull << bits) || bytes > (1ull << bits) - dma) {
            return "DMA exceeds SMMU address width";
        }
    }
    if ((idr1 >> 31) || !groups || pages > 128 || banks < 2 || banks > 128 ||
        (pages + banks) * 4096u > PLANCK_UFS_SMMU_SIZE) {
        return "unsupported SMMU geometry";
    }
    if (groups > 128) groups = 128;

    unsigned exact = 0xffffffffu;
    unsigned exact_count = 0;
    for (unsigned i = 0; i < groups; ++i) {
        uint32_t smr = mmio32(smmu, 0x800u + 4u * i);
        if (!(smr & 0x80000000u)) continue;
        uint32_t smr_id = smr & 0xffffu;
        uint32_t smr_mask = (smr >> 16) & 0x7fffu;
        if (smr_id == stream && smr_mask == mask) {
            exact = i;
            ++exact_count;
        } else if (((smr_id ^ stream) & ~(smr_mask | mask) & 0xffffu) == 0) {
            return "overlapping UFS stream mapping";
        }
    }
    if (exact_count > 1) return "conflicting UFS stream mapping";

    unsigned bank = 0xffffffffu;
    if (exact_count == 1) {
        uint32_t s2cr = mmio32(smmu, 0xc00u + 4u * exact);
        unsigned old_bank = s2cr & 0xffu;
        if (((s2cr >> 16) & 3u) == 0 && old_bank < banks) {
            bool shared = false;
            for (unsigned i = 0; i < groups; ++i) {
                if (i == exact) continue;
                uint32_t other_smr = mmio32(smmu, 0x800u + 4u * i);
                if (!(other_smr & 0x80000000u)) continue;
                uint32_t other_s2cr = mmio32(smmu, 0xc00u + 4u * i);
                if (((other_s2cr >> 16) & 3u) == 0 &&
                    (other_s2cr & 0xffu) == old_bank) {
                    shared = true;
                    break;
                }
            }
            if (!shared) {
                uintptr_t cb = smmu + (pages + old_bank) * 4096u;
                if (!(mmio32(cb, 0) & 1u)) {
                    bank = old_bank;
                }
            }
        }
    }
    if (bank == 0xffffffffu) {
        for (unsigned candidate = banks; candidate-- > 0;) {
            bool used = false;
            for (unsigned i = 0; i < groups; ++i) {
                if (i == exact) continue;
                uint32_t smr = mmio32(smmu, 0x800u + 4u * i);
                if (!(smr & 0x80000000u)) continue;
                uint32_t s2cr = mmio32(smmu, 0xc00u + 4u * i);
                if (((s2cr >> 16) & 3u) == 0 &&
                    (s2cr & 0xffu) == candidate) {
                    used = true;
                    break;
                }
            }
            if (!used) {
                uintptr_t cb = smmu + (pages + candidate) * 4096u;
                if (mmio32(cb, 0) & 1u) continue;
                bank = candidate;
                break;
            }
        }
    }
    if (bank == 0xffffffffu) return "no free context bank";

    unsigned slot = exact;
    if (slot == 0xffffffffu) {
        for (unsigned i = 0; i < groups; ++i) {
            if (!(mmio32(smmu, 0x800u + 4u * i) & 0x80000000u)) {
                slot = i;
                break;
            }
        }
    }
    if (slot == 0xffffffffu) return "no free stream-match group";

    uintptr_t cb = smmu + (pages + bank) * 4096u;
    if (mmio32(cb, 0) != 0) return "SMMU bypass disable readback";

    mmio32_w(smmu, 0x1800u + 4u * bank, 1);
    mmio32_w(smmu, 0x1000u + 4u * bank, 0x10000u);
    if (mmio32(smmu, 0x1800u + 4u * bank) != 1 ||
        mmio32(smmu, 0x1000u + 4u * bank) != 0x10000u ||
        mmio32(cb, 0) != 0) {
        return "SMMU VA64 bypass readback";
    }
    mmio32_w(smmu, 0xc00u + 4u * slot, bank);
    if (mmio32(smmu, 0xc00u + 4u * slot) != bank) {
        return "SMMU stream context readback";
    }
    mmio32_w(smmu, 0x800u + 4u * slot, planck_ufs_smr(stream, mask));
    if (mmio32(smmu, 0x800u + 4u * slot) != planck_ufs_smr(stream, mask) ||
        mmio32(smmu, 0xc00u + 4u * slot) != bank) {
        return "SMMU stream mapping readback";
    }
    u->smmu_slot = slot;
    u->smmu_bank = bank;
    return nullptr;
}

static bool ufs_stop_queue(UfsState *u) {
    uint32_t hce = mmio32(u->hc, 0x34);
    uint32_t hcs = mmio32(u->hc, 0x30);
    if (!(hce & 1u) || (hcs & 0x0fu) != 0x0fu) {
        printf("PlanckUfsBlock: controller not ready hce=0x%x hcs=0x%x\n", hce, hcs);
        return false;
    }
    if (mmio32(u->hc, 0x58) || mmio32(u->hc, 0x78)) {
        printf("PlanckUfsBlock: firmware request outstanding db=0x%x tm=0x%x\n",
               mmio32(u->hc, 0x58), mmio32(u->hc, 0x78));
        return false;
    }
    uint32_t interrupt = mmio32(u->hc, 0x20);
    if (interrupt & PLANCK_UFS_FATAL_STATUS) {
        printf("PlanckUfsBlock: controller error is=0x%x\n", interrupt);
        return false;
    }
    mmio32_w(u->hc, 0x24, 0);
    mmio32_w(u->hc, 0x60, 0);
    mmio32_w(u->hc, 0x80, 0);
    if (!ufs_wait_reg(u->hc, 0x60, 1, 0, 100) ||
        !ufs_wait_reg(u->hc, 0x80, 1, 0, 100)) {
        printf("PlanckUfsBlock: request list stop timeout\n");
        return false;
    }
    return true;
}

static bool ufs_start_queue(UfsState *u) {
    uint64_t utrl = u->dma_phys + PLANCK_UFS_UTR_LIST_OFFSET;
    uint64_t tm = u->dma_phys + PLANCK_UFS_TM_OFFSET;
    mmio32_w(u->hc, 0x50, static_cast<uint32_t>(utrl));
    mmio32_w(u->hc, 0x54, static_cast<uint32_t>(utrl >> 32));
    mmio32_w(u->hc, 0x70, static_cast<uint32_t>(tm));
    mmio32_w(u->hc, 0x74, static_cast<uint32_t>(tm >> 32));
    if (mmio32(u->hc, 0x50) != static_cast<uint32_t>(utrl) ||
        mmio32(u->hc, 0x54) != static_cast<uint32_t>(utrl >> 32) ||
        mmio32(u->hc, 0x70) != static_cast<uint32_t>(tm) ||
        mmio32(u->hc, 0x74) != static_cast<uint32_t>(tm >> 32)) {
        printf("PlanckUfsBlock: request list address rejected\n");
        return false;
    }
    uint32_t pending = mmio32(u->hc, 0x20);
    mmio32_w(u->hc, 0x20, pending);
    mmio32_w(u->hc, 0x60, 1);
    mmio32_w(u->hc, 0x80, 1);
    if (!ufs_wait_reg(u->hc, 0x60, 1, 1, 100) ||
        !ufs_wait_reg(u->hc, 0x80, 1, 1, 100) ||
        !ufs_wait_reg(u->hc, 0x30, 7, 7, 100)) {
        printf("PlanckUfsBlock: request list start timeout\n");
        return false;
    }
    return true;
}

static bool ufs_clear_ucd(UfsState *u) {
    if (u->poisoned || !u->hc || !u->dma) return false;
    if (mmio32(u->hc, 0x58) & 1u) {
        printf("PlanckUfsBlock: slot busy before command\n");
        return false;
    }
    if (mmio32(u->hc, 0x20) & PLANCK_UFS_FATAL_STATUS) {
        printf("PlanckUfsBlock: fatal status before command is=0x%x\n",
               mmio32(u->hc, 0x20));
        return false;
    }
    memset(u->dma + PLANCK_UFS_UCD_OFFSET, 0,
           PLANCK_UFS_RSP_OFFSET + 512u + 16u);
    memset(u->dma + PLANCK_UFS_UTR_LIST_OFFSET, 0, 32u);
    return true;
}

static IOReturn ufs_submit(UfsState *u, uint32_t direction, uint32_t data_bytes,
                           uint32_t timeout_us, uint32_t *ocs) {
    if (ocs) *ocs = 0x0f;
    if (!u->hc || !u->dma || !timeout_us || data_bytes > PLANCK_UFS_DATA_MAX ||
        (data_bytes & 3u) ||
        (data_bytes ? (direction != PLANCK_UFS_UTRD_DIR_TO_DEVICE &&
                       direction != PLANCK_UFS_UTRD_DIR_FROM_DEVICE)
                    : direction != PLANCK_UFS_UTRD_DIR_NONE)) {
        return kIOReturnBadArgument;
    }
    if (u->poisoned) return kIOReturnNotReady;
    if (mmio32(u->hc, 0x58) & 1u) {
        printf("PlanckUfsBlock: submit doorbell busy\n");
        u->poisoned = true;
        u->ready = false;
        return kIOReturnBusy;
    }
    uint32_t interrupt = mmio32(u->hc, 0x20);
    if (interrupt & PLANCK_UFS_FATAL_STATUS) {
        printf("PlanckUfsBlock: submit fatal status is=0x%x\n", interrupt);
        u->poisoned = true;
        u->ready = false;
        return kIOReturnIOError;
    }

    uint32_t *utrd = reinterpret_cast<uint32_t *>(
        u->dma + PLANCK_UFS_UTR_LIST_OFFSET);
    uint32_t *prdt = reinterpret_cast<uint32_t *>(
        u->dma + PLANCK_UFS_UCD_OFFSET + PLANCK_UFS_PRDT_OFFSET);
    planck_ufs_build_utrd(utrd, prdt,
                          u->dma_phys + PLANCK_UFS_UCD_OFFSET,
                          direction, data_bytes,
                          u->dma_phys + PLANCK_UFS_DATA_OFFSET);
    dcache_civac(utrd, 32);
    dcache_civac(u->dma + PLANCK_UFS_UCD_OFFSET,
                 PLANCK_UFS_RSP_OFFSET + 512u + 16u);
    if (data_bytes) {
        dcache_civac(u->dma + PLANCK_UFS_DATA_OFFSET, data_bytes);
    }

    mmio32_w(u->hc, 0x20, 1);
    mmio32_w(u->hc, 0x58, 1);

    uint64_t deadline = 0;
    clock_interval_to_deadline(timeout_us, kMicrosecondScale, &deadline);
    for (;;) {
        uint32_t doorbell = mmio32(u->hc, 0x58) & 1u;
        uint32_t status = mmio32(u->hc, 0x20);
        if (status & PLANCK_UFS_FATAL_STATUS) {
            printf("PlanckUfsBlock: fatal completion is=0x%x\n", status);
            u->poisoned = true;
            u->ready = false;
            return kIOReturnIOError;
        }
        if (!doorbell) {
            dcache_ivac(utrd, 32);
            uint32_t completed = planck_ufs_utrd_ocs(utrd);
            if (completed != 0x0f) {
                if (ocs) *ocs = completed;
                mmio32_w(u->hc, 0x20, 1);
                dcache_ivac(u->dma + PLANCK_UFS_UCD_OFFSET,
                            PLANCK_UFS_RSP_OFFSET + 512u);
                if (data_bytes) {
                    dcache_ivac(u->dma + PLANCK_UFS_DATA_OFFSET, data_bytes);
                }
                return completed == 0 ? kIOReturnSuccess : kIOReturnIOError;
            }
        }
        if (mach_absolute_time() >= deadline) {
            printf("PlanckUfsBlock: command timeout db=0x%x is=0x%x\n",
                   mmio32(u->hc, 0x58), mmio32(u->hc, 0x20));
            u->poisoned = true;
            u->ready = false;
            return kIOReturnTimeout;
        }
        spin_us(10);
    }
}

static IOReturn ufs_scsi(UfsState *u, uint8_t lun, const uint8_t *cdb,
                         uint32_t cdb_len, uint32_t direction,
                         uint32_t data_bytes, uint32_t timeout_us,
                         uint32_t *scsi_status) {
    if (scsi_status) *scsi_status = 0xffff;
    if (!cdb || !cdb_len || cdb_len > 16u ||
        data_bytes > PLANCK_UFS_DATA_MAX || (data_bytes & 3u) ||
        (data_bytes ? !direction : direction)) {
        return kIOReturnBadArgument;
    }
    if (!ufs_clear_ucd(u)) return kIOReturnNotReady;
    uint8_t *ucd = u->dma + PLANCK_UFS_UCD_OFFSET;
    ucd[0] = 0x01;
    ucd[1] = direction == PLANCK_UFS_UTRD_DIR_FROM_DEVICE ? 0x40 :
             direction == PLANCK_UFS_UTRD_DIR_TO_DEVICE ? 0x20 : 0x00;
    ucd[2] = lun;
    planck_ufs_put_be32(ucd + 12, data_bytes);
    memcpy(ucd + 16, cdb, cdb_len);
    uint32_t ocs = 0x0f;
    IOReturn result = ufs_submit(u, direction, data_bytes, timeout_us, &ocs);
    if (result != kIOReturnSuccess) return result;
    uint32_t status = 0;
    if (!planck_ufs_parse_scsi_response(ucd + PLANCK_UFS_RSP_OFFSET, lun,
                                        &status)) {
        printf("PlanckUfsBlock: invalid SCSI response type=0x%x tag=%u lun=%u\n",
               ucd[PLANCK_UFS_RSP_OFFSET], ucd[PLANCK_UFS_RSP_OFFSET + 3], lun);
        u->poisoned = true;
        u->ready = false;
        return kIOReturnIOError;
    }
    if (scsi_status) *scsi_status = status;
    return status ? kIOReturnIOError : kIOReturnSuccess;
}

static IOReturn ufs_nop(UfsState *u) {
    if (!ufs_clear_ucd(u)) return kIOReturnNotReady;
    uint8_t *ucd = u->dma + PLANCK_UFS_UCD_OFFSET;
    ucd[3] = 1;
    uint32_t ocs = 0x0f;
    IOReturn result = ufs_submit(u, PLANCK_UFS_UTRD_DIR_NONE, 0,
                                 200000, &ocs);
    if (result != kIOReturnSuccess) return result;
    const uint8_t *rsp = ucd + PLANCK_UFS_RSP_OFFSET;
    if (!planck_ufs_response_header_valid(rsp, 0x20, 1, 0) ||
        rsp[6] || rsp[7] || rsp[10] || rsp[11]) {
        return kIOReturnIOError;
    }
    return kIOReturnSuccess;
}

static IOReturn ufs_query_read(UfsState *u, uint8_t opcode, uint8_t idn,
                               uint32_t *value) {
    if (!value || (opcode != 3 && opcode != 5)) return kIOReturnBadArgument;
    if (!ufs_clear_ucd(u)) return kIOReturnNotReady;
    uint8_t *ucd = u->dma + PLANCK_UFS_UCD_OFFSET;
    ucd[0] = 0x16;
    ucd[3] = 1;
    ucd[5] = 1;
    ucd[12] = opcode;
    ucd[13] = idn;
    uint32_t ocs = 0x0f;
    IOReturn result = ufs_submit(u, PLANCK_UFS_UTRD_DIR_NONE, 0,
                                 200000, &ocs);
    if (result != kIOReturnSuccess) return result;
    const uint8_t *rsp = ucd + PLANCK_UFS_RSP_OFFSET;
    if (!planck_ufs_response_header_valid(rsp, 0x36, 1, 0) ||
        rsp[10] || rsp[11] || rsp[12] != opcode || rsp[13] != idn ||
        rsp[14] || rsp[15] || rsp[6]) {
        return kIOReturnIOError;
    }
    *value = planck_ufs_be32(rsp + 20);
    return kIOReturnSuccess;
}

static bool ufs_tur_ready(UfsState *u) {
    for (unsigned attempt = 0; attempt < 20; ++attempt) {
        uint8_t cdb[6];
        uint32_t status = 0xffff;
        planck_ufs_make_tur(cdb);
        if (ufs_scsi(u, 0, cdb, sizeof(cdb), PLANCK_UFS_UTRD_DIR_NONE,
                     0, 200000, &status) == kIOReturnSuccess) {
            return true;
        }
        if (u->poisoned) return false;
        spin_us(10000);
    }
    return false;
}

static bool ufs_bringup(UfsState *u) {
    memset(u, 0, sizeof(*u));
    printf("PlanckUfsBlock: early UFS bringup starting...\n");
    u->hc = ml_io_map(PLANCK_UFS_HC_BASE, PLANCK_UFS_HC_SIZE);
    u->smmu = ml_io_map(PLANCK_UFS_SMMU_BASE, PLANCK_UFS_SMMU_SIZE);
    if (!u->hc || !u->smmu) {
        printf("PlanckUfsBlock: MMIO map failed hc=%p smmu=%p\n",
               reinterpret_cast<void *>(u->hc),
               reinterpret_cast<void *>(u->smmu));
        return false;
    }
    u->dma = g_ufs_dma;
    u->dma_phys = kvtophys(reinterpret_cast<uintptr_t>(g_ufs_dma));
    if (!u->dma_phys || (u->dma_phys & 4095ull)) {
        printf("PlanckUfsBlock: DMA alignment invalid phys=0x%llx\n",
               static_cast<unsigned long long>(u->dma_phys));
        return false;
    }
    for (size_t off = 0; off < PLANCK_UFS_DMA_BYTES; off += 4096u) {
        if (kvtophys(reinterpret_cast<uintptr_t>(g_ufs_dma + off)) !=
            u->dma_phys + off) {
            printf("PlanckUfsBlock: DMA not contiguous at 0x%zx\n", off);
            return false;
        }
    }
    uint32_t cap = mmio32(u->hc, 0x00);
    if (!(cap & 0x01000000u) &&
        u->dma_phys + PLANCK_UFS_DMA_BYTES > 0x100000000ull) {
        printf("PlanckUfsBlock: DMA above 32-bit controller window\n");
        return false;
    }
    printf("PlanckUfsBlock: controller cap=0x%x ver=0x%x hcs=0x%x hce=0x%x dma=0x%llx\n",
           cap, mmio32(u->hc, 0x08), mmio32(u->hc, 0x30),
           mmio32(u->hc, 0x34), static_cast<unsigned long long>(u->dma_phys));
    memset(g_ufs_dma, 0, sizeof(g_ufs_dma));
    dcache_civac(g_ufs_dma, sizeof(g_ufs_dma));
    if (!ufs_stop_queue(u)) return false;
    const char *smmu_error = ufs_smmu_bypass(
        u, PLANCK_UFS_STREAM_ID, PLANCK_UFS_STREAM_MASK);
    if (smmu_error) {
        printf("PlanckUfsBlock: SMMU bypass failed: %s\n", smmu_error);
        return false;
    }
    printf("PlanckUfsBlock: SMMU bypass stream=0x%x mask=0x%x slot=%u bank=%u\n",
           PLANCK_UFS_STREAM_ID, PLANCK_UFS_STREAM_MASK,
           u->smmu_slot, u->smmu_bank);
    if (!ufs_start_queue(u)) return false;
    if (ufs_nop(u) != kIOReturnSuccess) {
        printf("PlanckUfsBlock: NOP OUT failed\n");
        return false;
    }
    uint32_t power = 0;
    IOReturn query = ufs_query_read(u, 0x03, 0x02, &power);
    printf("PlanckUfsBlock: power query result=0x%x power=0x%x\n",
           static_cast<unsigned>(query), power);
    if (query == kIOReturnSuccess && (power & 0xffu) != 0x11u) {
        uint8_t ssu[6];
        uint32_t status = 0xffff;
        planck_ufs_make_start_stop(ssu);
        IOReturn wake = ufs_scsi(u, 0xd0, ssu, sizeof(ssu),
                                 PLANCK_UFS_UTRD_DIR_NONE, 0,
                                 500000, &status);
        printf("PlanckUfsBlock: START STOP UNIT result=0x%x scsi=0x%x\n",
               static_cast<unsigned>(wake), status);
        if (wake != kIOReturnSuccess) return false;
        spin_us(50000);
    }
    if (!ufs_tur_ready(u)) {
        if (query != kIOReturnSuccess) {
            uint8_t ssu[6];
            uint32_t status = 0xffff;
            planck_ufs_make_start_stop(ssu);
            IOReturn wake = ufs_scsi(u, 0xd0, ssu, sizeof(ssu),
                                     PLANCK_UFS_UTRD_DIR_NONE, 0,
                                     500000, &status);
            printf("PlanckUfsBlock: fallback wake result=0x%x scsi=0x%x\n",
                   static_cast<unsigned>(wake), status);
            if (wake == kIOReturnSuccess) {
                spin_us(50000);
                if (ufs_tur_ready(u)) goto lun_ready;
            }
        }
        printf("PlanckUfsBlock: LUN 0 not ready\n");
        return false;
    }
lun_ready:
    {
        uint8_t cdb[10];
        uint32_t status = 0xffff;
        planck_ufs_make_read_capacity10(cdb);
        IOReturn capacity = ufs_scsi(
            u, 0, cdb, sizeof(cdb), PLANCK_UFS_UTRD_DIR_FROM_DEVICE,
            8, 500000, &status);
        if (capacity != kIOReturnSuccess) {
            printf("PlanckUfsBlock: READ CAPACITY failed result=0x%x scsi=0x%x\n",
                   static_cast<unsigned>(capacity), status);
            return false;
        }
        uint32_t block_size = 0;
        uint64_t blocks = planck_ufs_capacity_blocks(
            u->dma + PLANCK_UFS_DATA_OFFSET, &block_size);
        if (!blocks || (block_size != 512 && block_size != 4096)) {
            printf("PlanckUfsBlock: unsupported geometry blocks=%llu block=%u\n",
                   static_cast<unsigned long long>(blocks), block_size);
            return false;
        }
        u->block_size = block_size;
        u->total_blocks = blocks;
    }
    u->ready = true;
    printf("PlanckUfsBlock: READY blocks=%llu blkSz=%u (~%llu MiB)\n",
           static_cast<unsigned long long>(u->total_blocks), u->block_size,
           static_cast<unsigned long long>(
               (u->total_blocks * u->block_size) >> 20));
    return true;
}

extern "C" volatile int planck_screen_muted;
extern "C" volatile uint64_t native_legacy_gop_virtual;
extern "C" volatile uint32_t native_legacy_gop_width;
extern "C" volatile uint32_t native_legacy_gop_height;
extern "C" volatile uint64_t native_legacy_gop_bytes;
extern "C" volatile uint32_t planck_xhci_io_count;
extern "C" volatile uint32_t planck_xhci_io_inflight;
extern "C" volatile uint64_t planck_hb_last_abs;
extern "C" volatile uint32_t planck_hb_secs;
extern "C" volatile uint32_t planck_hb_in_gate;
extern "C" volatile uint32_t planck_gate_phase;
extern "C" void planck_draw_dot_at(uint32_t x0, uint32_t argb);

static inline void planck_draw_dot(uint32_t argb) { planck_draw_dot_at(8, argb); }
static inline void planck_draw_dot2(uint32_t argb) { planck_draw_dot_at(28, argb); }

static uint8_t g_bounce_pool[4][kDataBufBytes] __attribute__((aligned(4096)));
static volatile uint32_t g_bounce_used = 0;

static uint8_t *alloc_bounce_buf(size_t cap, int *pool_idx) {
    *pool_idx = -1;
    if (cap <= kDataBufBytes) {
        for (int i = 0; i < 4; ++i) {
            uint32_t bit = 1u << i;
            if ((__atomic_fetch_or(&g_bounce_used, bit, __ATOMIC_ACQ_REL) & bit) == 0) {
                *pool_idx = i;
                return g_bounce_pool[i];
            }
        }
    }
    return static_cast<uint8_t *>(IOMallocData(cap));
}

static void free_bounce_buf(uint8_t *buf, size_t cap, int pool_idx) {
    if (pool_idx >= 0) {
        __atomic_fetch_and(&g_bounce_used, ~(1u << pool_idx), __ATOMIC_RELEASE);
    } else if (buf) {
        IOFreeData(buf, cap);
    }
}

static bool poll_event(XhciState *x, uint32_t want_type, Trb *out, uint32_t timeout_ms) {
    uint64_t deadline = 0;
    clock_interval_to_deadline(timeout_ms, kMillisecondScale, &deadline);
    uint32_t skipped = 0, last_type = 0, polls = 0;
    for (;;) {
        Trb *e = &x->evt_v[x->evt_deq];
        dcache_civac(e, sizeof(Trb));
        uint32_t ctrl = e->ctrl;
        if ((ctrl & 1u) == x->evt_cycle) {
            Trb copy = *e;
            x->evt_deq++;
            if (x->evt_deq >= x->evt_size) {
                x->evt_deq = 0;
                x->evt_cycle ^= 1u;
            }
            uint64_t erdp = x->evt_p + static_cast<uint64_t>(x->evt_deq) * sizeof(Trb);
            mmio64_w(x->rt + 0x20, 0x18, erdp | (1ull << 3));
            uint32_t type = (copy.ctrl >> 10) & 0x3fu;
            if (type == want_type) {
                if (out) *out = copy;
                return true;
            }
            skipped++;
            last_type = type;
        }
        if ((++polls & 63u) == 0 && mach_absolute_time() >= deadline) {
            planck_screen_muted = 0;
            planck_draw_dot(0xffff0000u);
            printf("PlanckXhciBlock: poll_event timeout want=%u skip=%u last=%u sts=0x%08x p1=0x%08x deq=%u cyc=%u ectrl=0x%08x\n",
                   want_type, skipped, last_type, mmio32(x->op, 0x04), mmio32(x->op, 0x400),
                   x->evt_deq, x->evt_cycle, ctrl);
            return false;
        }
        __asm__ volatile("yield" ::: "memory");
    }
}

static bool xhci_cmd(XhciState *x, uint64_t param, uint32_t ctrl, Trb *out) {
    ring_push(&x->cmd, param, 0, ctrl);
    mmio32_w(x->db, 0, 0);
    if (!poll_event(x, 33, out, 1000)) {
        printf("PlanckXhciBlock: cmd timeout (ctrl=0x%08x sts=0x%08x)\n",
               ctrl, mmio32(x->op, 0x04));
        return false;
    }
    uint32_t cc = (out->status >> 24) & 0xffu;
    if (cc != 1) {
        printf("PlanckXhciBlock: cmd failed cc=%u ctrl=0x%08x\n", cc, ctrl);
        return false;
    }
    return true;
}

static bool xhci_ctrl_xfer(XhciState *x, uint32_t slot, uint8_t bmReq, uint8_t bReq,
                           uint16_t wVal, uint16_t wIdx, uint16_t wLen, void *buf) {
    Ring *ep0 = &x->ep0[slot];
    uint64_t setup = static_cast<uint64_t>(bmReq)
                   | (static_cast<uint64_t>(bReq) << 8)
                   | (static_cast<uint64_t>(wVal) << 16)
                   | (static_cast<uint64_t>(wIdx) << 32)
                   | (static_cast<uint64_t>(wLen) << 48);
    bool dir_in = (bmReq & 0x80u) != 0;
    uint32_t trt = (wLen == 0) ? 0u : (dir_in ? 3u : 2u);
    ring_push(ep0, setup, 8u, (2u << 10) | (1u << 6) | (trt << 16));

    if (wLen > 0) {
        uint8_t *cbuf = x->arena_v + kOffCtrlBuf;
        uint64_t cphys = x->arena_p + kOffCtrlBuf;
        if (!dir_in && buf) memcpy(cbuf, buf, wLen);
        else memset(cbuf, 0, wLen);
        dcache_civac(cbuf, wLen);
        ring_push(ep0, cphys, wLen, (3u << 10) | (dir_in ? (1u << 16) : 0u));
    }

    uint32_t status_dir = (wLen > 0 && dir_in) ? 0u : (1u << 16);
    ring_push(ep0, 0, 0, (4u << 10) | (1u << 5) | status_dir);
    mmio32_w(x->db, slot * 4, 1);

    Trb ev = {};
    if (!poll_event(x, 32, &ev, 1000)) return false;
    uint32_t cc = (ev.status >> 24) & 0xffu;
    if (cc != 1 && cc != 13) return false;
    if (wLen > 0 && dir_in && buf) {
        uint8_t *cbuf = x->arena_v + kOffCtrlBuf;
        dcache_civac(cbuf, wLen);
        memcpy(buf, cbuf, wLen);
    }
    return true;
}

static bool xhci_bulk(XhciState *x, bool dir_in, uint64_t phys, uint8_t *virt, uint32_t len) {
    Ring *r = dir_in ? &x->bulk_in : &x->bulk_out;
    uint32_t dci = dir_in ? x->dci_in : x->dci_out;
    dcache_civac(virt, len);
    ring_push(r, phys, len, (1u << 10) | (1u << 5));
    mmio32_w(x->db, x->bot_slot * 4, dci);
    Trb ev = {};
    if (!poll_event(x, 32, &ev, 5000)) {
        printf("PlanckXhciBlock: bulk %s timeout len=%u\n", dir_in ? "IN" : "OUT", len);
        return false;
    }
    uint32_t cc = (ev.status >> 24) & 0xffu;
    if (cc != 1 && cc != 13) {
        planck_screen_muted = 0;
        planck_draw_dot(0xffff0000u);
        printf("PlanckXhciBlock: bulk %s failed cc=%u rem=%u\n",
               dir_in ? "IN" : "OUT", cc, ev.status & 0xffffffu);
        return false;
    }
    if (dir_in) dcache_civac(virt, len);
    return true;
}

static volatile bool g_xhci_busy = false;

static int bot_scsi_direct(XhciState *x, const uint8_t *cdb, uint8_t cdb_len,
                           uint32_t data_len, bool dir_in) {
    g_xhci_busy = true;
    uint8_t *cbw = x->arena_v + kOffCtrlBuf;
    uint64_t cbw_p = x->arena_p + kOffCtrlBuf;
    memset(cbw, 0, 64);
    uint32_t tag = ++x->bot_tag;
    cbw[0] = 'U'; cbw[1] = 'S'; cbw[2] = 'B'; cbw[3] = 'C';
    memcpy(cbw + 4, &tag, 4);
    memcpy(cbw + 8, &data_len, 4);
    cbw[12] = dir_in ? 0x80u : 0x00u;
    cbw[13] = 0;
    cbw[14] = cdb_len;
    memcpy(cbw + 15, cdb, cdb_len);

    if (!xhci_bulk(x, false, cbw_p, cbw, 31)) { g_xhci_busy = false; return -1; }

    if (data_len > 0) {
        uint8_t *dbuf = x->arena_v + kOffDataBuf;
        uint64_t dphys = x->arena_p + kOffDataBuf;
        if (!xhci_bulk(x, dir_in, dphys, dbuf, data_len)) { g_xhci_busy = false; return -2; }
    }

    uint8_t *csw = x->arena_v + kOffCtrlBuf + 64;
    uint64_t csw_p = x->arena_p + kOffCtrlBuf + 64;
    memset(csw, 0, 32);
    if (!xhci_bulk(x, true, csw_p, csw, 13)) { g_xhci_busy = false; return -3; }
    g_xhci_busy = false;
    if (csw[0] != 'U' || csw[1] != 'S' || csw[2] != 'B' || csw[3] != 'S') return -4;
    return csw[12];
}

static int bot_scsi_buf(XhciState *x, const uint8_t *cdb, uint8_t cdb_len,
                        void *buf, uint32_t len, bool dir_in) {
    uint8_t *dbuf = x->arena_v + kOffDataBuf;
    if (len > 0) {
        if (!dir_in && buf) memcpy(dbuf, buf, len);
        else memset(dbuf, 0, len);
    }
    int st = bot_scsi_direct(x, cdb, cdb_len, len, dir_in);
    if (st == 0 && len > 0 && dir_in && buf) {
        memcpy(buf, dbuf, len);
    }
    return st;
}

static uint32_t address_device(XhciState *x, uint32_t root_port, uint32_t route,
                               uint32_t speed, uint32_t parent_slot, uint32_t parent_port) {
    Trb ev = {};
    if (!xhci_cmd(x, 0, (9u << 10), &ev)) return 0;
    uint32_t slot = (ev.ctrl >> 24) & 0xffu;
    if (slot == 0 || slot > kMaxSlots) return 0;

    uint64_t *dcbaa = reinterpret_cast<uint64_t *>(x->arena_v + kOffDcbaa);
    uint32_t dctx_off = slot_dev_ctx_off(slot);
    memset(x->arena_v + dctx_off, 0, 4096);
    dcbaa[slot] = x->arena_p + dctx_off;
    dcache_civac(&dcbaa[slot], 8);
    dcache_civac(x->arena_v + dctx_off, 4096);

    ring_init(&x->ep0[slot], x->arena_v, x->arena_p, slot_ep0_ring_off(slot), 64);

    uint32_t ep0_mps = (speed == 4 || speed == 5) ? 512u : (speed == 3 ? 64u : 8u);
    uint8_t *ictx = x->arena_v + kOffInCtx;
    memset(ictx, 0, 4096);
    uint32_t *icc = reinterpret_cast<uint32_t *>(ictx);
    icc[1] = (1u << 0) | (1u << 1);
    uint32_t *sctx = reinterpret_cast<uint32_t *>(ictx + x->ctx_size);
    sctx[0] = (1u << 27) | (speed << 20) | (route & 0xfffffu);
    sctx[1] = (root_port << 16);
    if (parent_slot && speed < 3) {
        sctx[2] = (parent_slot & 0xffu) | ((parent_port & 0xffu) << 8);
    }
    uint32_t *ep0c = reinterpret_cast<uint32_t *>(ictx + 2 * x->ctx_size);
    ep0c[1] = (3u << 1) | (4u << 3) | (ep0_mps << 16);
    uint64_t ep0_deq = x->ep0[slot].phys | 1ull;
    memcpy(&ep0c[2], &ep0_deq, 8);
    ep0c[4] = 8u;
    dcache_civac(ictx, 4096);

    if (!xhci_cmd(x, x->arena_p + kOffInCtx, (11u << 10) | (slot << 24), &ev)) return 0;
    spin_us(10000);
    return slot;
}

static bool attach_bot_device(XhciState *x, uint32_t slot, const uint8_t *cfg, uint16_t cfg_len) {
    uint8_t cfg_val = cfg[5];
    int bot_intf = -1, bot_alt = 0;
    uint8_t ep_in = 0, ep_out = 0;
    uint16_t mps_in = 512, mps_out = 512;
    uint8_t burst_in = 0, burst_out = 0;
    bool in_bot = false;
    uint8_t last_ep = 0;

    for (uint16_t off = 0; off + 2 <= cfg_len; ) {
        uint8_t blen = cfg[off], btype = cfg[off + 1];
        if (blen < 2 || off + blen > cfg_len) break;
        if (btype == 4 && blen >= 9) {
            if (cfg[off + 5] == 0x08 && cfg[off + 6] == 0x06 && cfg[off + 7] == 0x50 && bot_intf < 0) {
                in_bot = true;
                bot_intf = cfg[off + 2];
                bot_alt = cfg[off + 3];
            } else {
                in_bot = false;
            }
            last_ep = 0;
        } else if (btype == 5 && blen >= 7 && in_bot) {
            uint8_t addr = cfg[off + 2];
            uint8_t attr = cfg[off + 3] & 3u;
            uint16_t mps = (cfg[off + 4] | (cfg[off + 5] << 8)) & 0x7ffu;
            if (attr == 2) {
                if (addr & 0x80u) { ep_in = addr; mps_in = mps; }
                else { ep_out = addr; mps_out = mps; }
                last_ep = addr;
            }
        } else if (btype == 48 && blen >= 6 && in_bot && last_ep) {
            if (last_ep == ep_in) burst_in = cfg[off + 2];
            else if (last_ep == ep_out) burst_out = cfg[off + 2];
        }
        off += blen;
    }

    if (bot_intf < 0 || !ep_in || !ep_out) return false;
    if (!xhci_ctrl_xfer(x, slot, 0x00, 9, cfg_val, 0, 0, nullptr)) return false;
    if (bot_alt != 0) {
        if (!xhci_ctrl_xfer(x, slot, 0x01, 11, static_cast<uint16_t>(bot_alt),
                            static_cast<uint16_t>(bot_intf), 0, nullptr)) return false;
    }

    x->bot_slot = slot;
    x->dci_out = static_cast<uint32_t>(ep_out & 0xfu) * 2u;
    x->dci_in  = static_cast<uint32_t>(ep_in & 0xfu) * 2u + 1u;
    uint32_t max_dci = x->dci_in > x->dci_out ? x->dci_in : x->dci_out;

    ring_init(&x->bulk_out, x->arena_v, x->arena_p, kOffOutRing, 64);
    ring_init(&x->bulk_in,  x->arena_v, x->arena_p, kOffInRing,  64);

    uint8_t *ictx = x->arena_v + kOffInCtx;
    memset(ictx, 0, 4096);
    uint32_t *icc = reinterpret_cast<uint32_t *>(ictx);
    icc[1] = (1u << 0) | (1u << x->dci_out) | (1u << x->dci_in);
    uint32_t dctx_off = slot_dev_ctx_off(slot);
    dcache_civac(x->arena_v + dctx_off, x->ctx_size);
    uint32_t *sctx = reinterpret_cast<uint32_t *>(ictx + x->ctx_size);
    memcpy(sctx, x->arena_v + dctx_off, x->ctx_size);
    sctx[0] = (sctx[0] & ~(0x1fu << 27)) | (max_dci << 27);

    uint32_t *outc = reinterpret_cast<uint32_t *>(ictx + (1 + x->dci_out) * x->ctx_size);
    outc[1] = (3u << 1) | (2u << 3) | (static_cast<uint32_t>(burst_out) << 8)
            | (static_cast<uint32_t>(mps_out) << 16);
    uint64_t out_deq = x->bulk_out.phys | 1ull;
    memcpy(&outc[2], &out_deq, 8);
    outc[4] = 512u;

    uint32_t *inc = reinterpret_cast<uint32_t *>(ictx + (1 + x->dci_in) * x->ctx_size);
    inc[1] = (3u << 1) | (6u << 3) | (static_cast<uint32_t>(burst_in) << 8)
           | (static_cast<uint32_t>(mps_in) << 16);
    uint64_t in_deq = x->bulk_in.phys | 1ull;
    memcpy(&inc[2], &in_deq, 8);
    inc[4] = 512u;

    dcache_civac(ictx, 4096);
    Trb ev = {};
    if (!xhci_cmd(x, x->arena_p + kOffInCtx, (12u << 10) | (slot << 24), &ev)) return false;

    uint8_t cdb_inq[6] = {0x12, 0, 0, 0, 36, 0};
    uint8_t inq[36] = {};
    if (bot_scsi_buf(x, cdb_inq, 6, inq, 36, true) != 0) return false;
    memset(x->vendor, 0, sizeof(x->vendor));
    memset(x->product, 0, sizeof(x->product));
    memcpy(x->vendor, inq + 8, 8);
    memcpy(x->product, inq + 16, 16);

    for (int tries = 0; tries < 6; ++tries) {
        uint8_t cdb_tur[6] = {0x00, 0, 0, 0, 0, 0};
        if (bot_scsi_buf(x, cdb_tur, 6, nullptr, 0, false) == 0) break;
        uint8_t cdb_rs[6] = {0x03, 0, 0, 0, 18, 0};
        uint8_t sense[18] = {};
        bot_scsi_buf(x, cdb_rs, 6, sense, 18, true);
        spin_us(50000);
    }

    uint8_t cdb_cap[10] = {0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    uint8_t cap[8] = {};
    if (bot_scsi_buf(x, cdb_cap, 10, cap, 8, true) != 0) return false;
    uint32_t last_lba = (static_cast<uint32_t>(cap[0]) << 24)
                      | (static_cast<uint32_t>(cap[1]) << 16)
                      | (static_cast<uint32_t>(cap[2]) << 8)
                      | cap[3];
    uint32_t blk_sz   = (static_cast<uint32_t>(cap[4]) << 24)
                      | (static_cast<uint32_t>(cap[5]) << 16)
                      | (static_cast<uint32_t>(cap[6]) << 8)
                      | cap[7];
    if (blk_sz == 0 || blk_sz > 4096) return false;
    x->total_blocks = static_cast<uint64_t>(last_lba) + 1ull;
    x->block_size = blk_sz;
    x->ready = true;
    printf("PlanckXhciBlock: READY [%s %s] blocks=%llu blkSz=%u (~%llu MiB)\n",
           x->vendor, x->product,
           (unsigned long long)x->total_blocks, x->block_size,
           ((unsigned long long)x->total_blocks * x->block_size) >> 20);
    return true;
}

static bool enumerate_device(XhciState *x, uint32_t root_port, uint32_t route,
                             uint32_t speed, uint32_t parent_slot, uint32_t parent_port,
                             int depth) {
    uint32_t slot = address_device(x, root_port, route, speed, parent_slot, parent_port);
    if (!slot) return false;

    uint8_t dev_desc[18] = {};
    if (!xhci_ctrl_xfer(x, slot, 0x80, 6, 0x0100, 0, 18, dev_desc)) return false;

    uint8_t cfg_hdr[9] = {};
    if (!xhci_ctrl_xfer(x, slot, 0x80, 6, 0x0200, 0, 9, cfg_hdr)) return false;
    uint16_t cfg_len = cfg_hdr[2] | (cfg_hdr[3] << 8);
    if (cfg_len > 1024) cfg_len = 1024;
    uint8_t cfg[1024] = {};
    if (!xhci_ctrl_xfer(x, slot, 0x80, 6, 0x0200, 0, cfg_len, cfg)) return false;

    if (attach_bot_device(x, slot, cfg, cfg_len)) return true;

    if (dev_desc[4] == 0x09 && depth < 3) {
        uint8_t cfg_val = cfg[5];
        if (!xhci_ctrl_xfer(x, slot, 0x00, 9, cfg_val, 0, 0, nullptr)) return false;

        uint8_t hub_desc[9] = {};
        uint16_t htype = (speed >= 4) ? 0x2a00u : 0x2900u;
        if (!xhci_ctrl_xfer(x, slot, 0xA0, 6, htype, 0, 9, hub_desc)) return false;
        uint8_t nports = hub_desc[2];
        uint32_t pwr_ms = static_cast<uint32_t>(hub_desc[5]) * 2u + 100u;
        uint8_t ttt = (hub_desc[3] >> 5) & 3u;

        uint8_t intr_ep = 0, intr_iv = 12;
        uint16_t intr_mps = 1;
        for (uint16_t off = 0; off + 2 <= cfg_len; ) {
            uint8_t blen = cfg[off], btype = cfg[off + 1];
            if (blen < 2 || off + blen > cfg_len) break;
            if (btype == 5 && blen >= 7 && (cfg[off + 3] & 3u) == 3u && (cfg[off + 2] & 0x80u)) {
                intr_ep = cfg[off + 2];
                intr_mps = (cfg[off + 4] | (cfg[off + 5] << 8)) & 0x7ffu;
                intr_iv = cfg[off + 6];
                break;
            }
            off += blen;
        }
        uint32_t intr_dci = intr_ep ? (static_cast<uint32_t>(intr_ep & 0xfu) * 2u + 1u) : 0u;
        uint8_t *ictx = x->arena_v + kOffInCtx;
        memset(ictx, 0, 4096);
        uint32_t *icc = reinterpret_cast<uint32_t *>(ictx);
        icc[1] = (1u << 0) | (intr_dci ? (1u << intr_dci) : 0u);
        uint32_t dctx_off = slot_dev_ctx_off(slot);
        dcache_civac(x->arena_v + dctx_off, x->ctx_size);
        uint32_t *sctx = reinterpret_cast<uint32_t *>(ictx + x->ctx_size);
        memcpy(sctx, x->arena_v + dctx_off, x->ctx_size);
        uint32_t max_dci = intr_dci > 1 ? intr_dci : 1u;
        sctx[0] = (sctx[0] & ~(0x1fu << 27)) | (max_dci << 27) | (1u << 26);
        sctx[1] = (sctx[1] & ~(0xffu << 24)) | (static_cast<uint32_t>(nports) << 24);
        if (speed == 3) sctx[2] = (sctx[2] & ~(3u << 16)) | (static_cast<uint32_t>(ttt) << 16);
        if (intr_dci) {
            Ring hr = {};
            ring_init(&hr, x->arena_v, x->arena_p, kOffHubRing, 32);
            uint32_t *epc = reinterpret_cast<uint32_t *>(ictx + (1 + intr_dci) * x->ctx_size);
            uint32_t iv = intr_iv > 0 ? (intr_iv < 16 ? intr_iv : 10u) : 10u;
            epc[0] = (iv << 16);
            epc[1] = (3u << 1) | (7u << 3) | (static_cast<uint32_t>(intr_mps) << 16);
            uint64_t deq = hr.phys | 1ull;
            memcpy(&epc[2], &deq, 8);
            epc[4] = (static_cast<uint32_t>(intr_mps) << 16) | intr_mps;
        }
        dcache_civac(ictx, 4096);
        Trb ev = {};
        if (!xhci_cmd(x, x->arena_p + kOffInCtx, (12u << 10) | (slot << 24), &ev)) return false;

        if (speed >= 4) {
            xhci_ctrl_xfer(x, slot, 0x20, 12, static_cast<uint16_t>(depth), 0, 0, nullptr);
        }
        for (uint8_t hp = 1; hp <= nports; ++hp) {
            xhci_ctrl_xfer(x, slot, 0x23, 3, 8, hp, 0, nullptr);
        }
        spin_us(pwr_ms * 1000u);

        for (uint8_t hp = 1; hp <= nports; ++hp) {
            uint8_t pst[4] = {};
            if (!xhci_ctrl_xfer(x, slot, 0xA3, 0, 0, hp, 4, pst)) continue;
            uint16_t st = pst[0] | (pst[1] << 8);
            if (!(st & 1u)) continue;

            if (!xhci_ctrl_xfer(x, slot, 0x23, 3, 4, hp, 0, nullptr)) continue;
            for (int t = 0; t < 200; ++t) {
                spin_us(1000);
                if (!xhci_ctrl_xfer(x, slot, 0xA3, 0, 0, hp, 4, pst)) break;
                st = pst[0] | (pst[1] << 8);
                if (!(st & (1u << 4)) && (st & (1u << 1))) break;
            }
            xhci_ctrl_xfer(x, slot, 0x23, 1, 20, hp, 0, nullptr);
            xhci_ctrl_xfer(x, slot, 0x23, 1, 16, hp, 0, nullptr);
            spin_us(20000);

            if (!xhci_ctrl_xfer(x, slot, 0xA3, 0, 0, hp, 4, pst)) continue;
            st = pst[0] | (pst[1] << 8);
            if (!(st & (1u << 1))) continue;

            uint32_t cspd = (speed >= 4) ? 4u
                          : ((st & (1u << 10)) ? 3u : ((st & (1u << 9)) ? 2u : 1u));
            uint32_t croute = route | (static_cast<uint32_t>(hp & 0xfu) << (depth * 4));
            if (enumerate_device(x, root_port, croute, cspd, slot, hp, depth + 1)) return true;
        }
    }
    return false;
}

static bool xhci_bringup(XhciState *x) {
    memset(x, 0, sizeof(*x));
    x->base = ml_io_map(0x0a600000ul, 0xd000);
    if (!x->base) return false;

    uint32_t cap0  = mmio32(x->base, 0x00);
    uint32_t hcsp1 = mmio32(x->base, 0x04);
    uint32_t hcsp2 = mmio32(x->base, 0x08);
    uint32_t hccp1 = mmio32(x->base, 0x10);
    uint32_t dboff = mmio32(x->base, 0x14) & ~3u;
    uint32_t rtsoff = mmio32(x->base, 0x18) & ~0x1fu;

    x->op = x->base + (cap0 & 0xffu);
    x->db = x->base + dboff;
    x->rt = x->base + rtsoff;
    x->ctx_size = (hccp1 & (1u << 2)) ? 64u : 32u;
    x->max_slots = hcsp1 & 0xffu;
    x->max_ports = (hcsp1 >> 24) & 0xffu;
    x->max_scratch = (((hcsp2 >> 21) & 0x1fu) << 5) | ((hcsp2 >> 27) & 0x1fu);

    x->arena_v = g_xhci_arena;
    x->arena_p = kvtophys(reinterpret_cast<uintptr_t>(x->arena_v));
    if (!x->arena_p) return false;
    for (size_t off = 4096; off < kArenaSize; off += 4096) {
        if (kvtophys(reinterpret_cast<uintptr_t>(x->arena_v + off)) != x->arena_p + off) return false;
    }
    memset(x->arena_v, 0, kArenaSize);

    uint32_t cmd = mmio32(x->op, 0x00);
    if (cmd & 1u) {
        mmio32_w(x->op, 0x00, cmd & ~1u);
        for (int i = 0; i < 100 && !(mmio32(x->op, 0x04) & 1u); ++i) spin_us(1000);
    }
    mmio32_w(x->op, 0x00, (1u << 1));
    for (int i = 0; i < 500; ++i) {
        if (!(mmio32(x->op, 0x00) & 2u) && !(mmio32(x->op, 0x04) & (1u << 11))) break;
        spin_us(1000);
    }
    mmio32_w(x->op, 0x38, kMaxSlots);

    uint64_t *dcbaa = reinterpret_cast<uint64_t *>(x->arena_v + kOffDcbaa);
    if (x->max_scratch > 0) {
        uint32_t sp_n = x->max_scratch > 32 ? 32 : x->max_scratch;
        uint64_t *sp_arr = reinterpret_cast<uint64_t *>(x->arena_v + kOffSpArr);
        for (uint32_t i = 0; i < sp_n; ++i) {
            sp_arr[i] = x->arena_p + kOffSpPages + static_cast<uint64_t>(i) * 4096ull;
        }
        dcbaa[0] = x->arena_p + kOffSpArr;
    }
    mmio64_w(x->op, 0x30, x->arena_p + kOffDcbaa);

    ring_init(&x->cmd, x->arena_v, x->arena_p, kOffCmdRing, 64);
    mmio64_w(x->op, 0x18, x->cmd.phys | 1ull);

    x->evt_v = reinterpret_cast<Trb *>(x->arena_v + kOffEvtRing);
    x->evt_p = x->arena_p + kOffEvtRing;
    x->evt_size = 128;
    x->evt_deq = 0;
    x->evt_cycle = 1;
    ErstEntry *erst = reinterpret_cast<ErstEntry *>(x->arena_v + kOffErst);
    erst[0].base = x->evt_p;
    erst[0].size = x->evt_size;
    erst[0].rsvd = 0;

    dcache_civac(x->arena_v, kArenaSize);

    uintptr_t ir0 = x->rt + 0x20;
    mmio32_w(ir0, 0x00, 0);
    mmio32_w(ir0, 0x08, 1);
    mmio64_w(ir0, 0x18, x->evt_p);
    mmio64_w(ir0, 0x10, x->arena_p + kOffErst);

    mmio32_w(x->op, 0x00, 1u);
    for (int i = 0; i < 100 && (mmio32(x->op, 0x04) & 1u); ++i) spin_us(1000);

    spin_us(150000);
    for (uint32_t p = 1; p <= x->max_ports; ++p) {
        uint32_t p_off = 0x400 + (p - 1) * 0x10;
        uint32_t ps = mmio32(x->op, p_off);
        if (!(ps & 1u)) continue;
        if (!(ps & 2u)) {
            mmio32_w(x->op, p_off, 0x00000210u);
            for (int i = 0; i < 300; ++i) {
                ps = mmio32(x->op, p_off);
                if (!(ps & (1u << 4)) && (ps & 2u)) break;
                spin_us(1000);
            }
            mmio32_w(x->op, p_off, 0x00fe0200u);
            spin_us(20000);
            ps = mmio32(x->op, p_off);
        }
        if (!(ps & 2u)) continue;
        uint32_t speed = (ps >> 10) & 0xfu;
        if (enumerate_device(x, p, 0, speed, 0, 0, 0)) return true;
    }
    return false;
}

// =========================================================================
// Live USB-C BOOTLOG.TXT writer (writes directly to verified contiguous
// sectors of EFI/UniXNU/BOOTLOG.TXT on Part 1 FAT32 without modifying FAT)
// =========================================================================
static constexpr uint32_t kBootLogMaxBytes = 256 * 1024;
static char g_bootlog_buf[kBootLogMaxBytes] __attribute__((aligned(4096)));
static volatile uint32_t g_bootlog_len = 0;
static volatile uint32_t g_bootlog_flushed = 0;
static uint64_t g_bootlog_start_lba = 0;
static uint32_t g_bootlog_max_secs = 0;
static IOLock *g_bootlog_gate = nullptr;
static volatile bool g_bootlog_in_flush = false;
static uint64_t g_bootlog_last_flush_abs = 0;
static uint64_t g_bootlog_flush_interval_abs = 0;

static inline uint16_t rd_u16(const uint8_t *p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
static inline uint32_t rd_u32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8)
         | (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
static inline uint64_t rd_u64(const uint8_t *p) {
    return static_cast<uint64_t>(rd_u32(p)) | (static_cast<uint64_t>(rd_u32(p + 4)) << 32);
}

static bool xhci_rw_raw(XhciState *x, uint64_t lba, uint32_t nblks, void *buf, bool is_read) {
    if (!x || !x->ready || x->block_size != 512 || lba > 0xffffffffull || nblks == 0 || nblks > 128) return false;
    uint32_t bytes = nblks * 512u;
    uint8_t *dbuf = x->arena_v + kOffDataBuf;
    if (!is_read) memcpy(dbuf, buf, bytes);
    uint8_t cdb[10] = {
        static_cast<uint8_t>(is_read ? 0x28u : 0x2Au), 0,
        static_cast<uint8_t>((lba >> 24) & 0xffu),
        static_cast<uint8_t>((lba >> 16) & 0xffu),
        static_cast<uint8_t>((lba >> 8) & 0xffu),
        static_cast<uint8_t>(lba & 0xffu),
        0,
        static_cast<uint8_t>((nblks >> 8) & 0xffu),
        static_cast<uint8_t>(nblks & 0xffu), 0
    };
    if (bot_scsi_direct(x, cdb, 10, bytes, is_read) != 0) return false;
    if (is_read) memcpy(buf, dbuf, bytes);
    return true;
}

static uint32_t fat32_next_clus(XhciState *x, uint64_t fat_lba, uint32_t clus) {
    uint8_t sec[512];
    uint64_t lba = fat_lba + (static_cast<uint64_t>(clus) * 4u) / 512u;
    uint32_t off = (clus * 4u) % 512u;
    if (!xhci_rw_raw(x, lba, 1, sec, true)) return 0x0fffffffu;
    return rd_u32(sec + off) & 0x0fffffffu;
}

static bool fat32_find_entry(XhciState *x, uint64_t fat_lba, uint64_t data_lba,
                             uint32_t spc, uint32_t dir_clus, const char name11[11],
                             uint32_t *out_clus, uint32_t *out_size) {
    uint8_t sec[512];
    uint32_t clus = dir_clus;
    for (int hop = 0; hop < 32 && clus >= 2 && clus < 0x0ffffff8u; ++hop) {
        uint64_t clba = data_lba + static_cast<uint64_t>(clus - 2) * spc;
        for (uint32_t s = 0; s < spc; ++s) {
            if (!xhci_rw_raw(x, clba + s, 1, sec, true)) return false;
            for (uint32_t e = 0; e < 512; e += 32) {
                if (sec[e] == 0x00) return false;
                if (sec[e] == 0xE5 || (sec[e + 11] & 0x0Fu) == 0x0Fu) continue;
                if (memcmp(sec + e, name11, 11) == 0) {
                    *out_clus = (static_cast<uint32_t>(rd_u16(sec + e + 20)) << 16)
                              | static_cast<uint32_t>(rd_u16(sec + e + 26));
                    if (out_size) *out_size = rd_u32(sec + e + 28);
                    return true;
                }
            }
        }
        clus = fat32_next_clus(x, fat_lba, clus);
    }
    return false;
}

static void bootlog_flush_locked(bool force_sync) {
    if (!g_bootlog_start_lba || !g_xhci.ready || g_bootlog_in_flush) return;
    g_bootlog_in_flush = true;
    uint32_t cur = __atomic_load_n(&g_bootlog_len, __ATOMIC_ACQUIRE);
    uint32_t max_bytes = g_bootlog_max_secs * 512u;
    if (cur > max_bytes - 32u) cur = max_bytes - 32u;
    uint32_t prev = g_bootlog_flushed;
    if (cur > prev || (force_sync && prev == 0)) {
        uint32_t s_begin = prev / 512u;
        uint32_t tail_end = cur + 24u;
        if (tail_end > max_bytes) tail_end = max_bytes;
        uint32_t s_end = (tail_end + 511u) / 512u;
        if (s_end > g_bootlog_max_secs) s_end = g_bootlog_max_secs;
        // Write a clean end marker right after cur so old previous-boot text is clearly separated
        static const char kEndMark[24] = "\n--- BOOTLOG END ---\n  ";
        uint8_t sec_buf[4096];
        uint32_t s = s_begin;
        while (s < s_end) {
            uint32_t chunk = (s_end - s > 8u) ? 8u : (s_end - s);
            uint32_t off = s * 512u;
            uint32_t bytes = chunk * 512u;
            memset(sec_buf, ' ', bytes);
            if (off < cur) {
                uint32_t copy_n = (cur - off < bytes) ? (cur - off) : bytes;
                memcpy(sec_buf, g_bootlog_buf + off, copy_n);
            }
            if (cur >= off && cur < off + bytes) {
                uint32_t m_off = cur - off;
                uint32_t m_len = (bytes - m_off < 23u) ? (bytes - m_off) : 23u;
                memcpy(sec_buf + m_off, kEndMark, m_len);
                if (m_off + m_len < bytes) sec_buf[m_off + m_len] = '\n';
            }
            if (!xhci_rw_raw(&g_xhci, g_bootlog_start_lba + s, chunk, sec_buf, false)) break;
            s += chunk;
        }
        g_bootlog_flushed = cur;
        g_bootlog_last_flush_abs = mach_absolute_time();
    }
    g_bootlog_in_flush = false;
}

static void bootlog_locate_usb(XhciState *x) {
    if (!x || !x->ready || x->block_size != 512) return;
    uint8_t sec[512];
    if (!xhci_rw_raw(x, 1, 1, sec, true) || memcmp(sec, "EFI PART", 8) != 0) return;
    if (!xhci_rw_raw(x, 2, 1, sec, true)) return;
    uint64_t p1_lba = rd_u64(sec + 32);
    if (p1_lba == 0 || p1_lba > 1048576) return;

    if (!xhci_rw_raw(x, p1_lba, 1, sec, true)) return;
    uint16_t bps = rd_u16(sec + 11);
    uint32_t spc = sec[13];
    uint16_t rsvd = rd_u16(sec + 14);
    uint8_t nfats = sec[16];
    uint32_t fatsz = rd_u32(sec + 36);
    uint32_t root_clus = rd_u32(sec + 44);
    if (bps != 512 || spc == 0 || spc > 128 || nfats == 0 || fatsz == 0 || root_clus < 2) return;

    uint64_t fat_lba = p1_lba + rsvd;
    uint64_t data_lba = fat_lba + static_cast<uint64_t>(nfats) * fatsz;
    __atomic_store_n(&g_esp_lba, p1_lba, __ATOMIC_RELEASE);

    uint32_t efi_clus = 0, uni_clus = 0, log_clus = 0, log_size = 0;
    if (!fat32_find_entry(x, fat_lba, data_lba, spc, root_clus, "EFI        ", &efi_clus, nullptr)) return;
    if (!fat32_find_entry(x, fat_lba, data_lba, spc, efi_clus,  "UNIXNU     ", &uni_clus, nullptr)) return;
    if (!fat32_find_entry(x, fat_lba, data_lba, spc, uni_clus,  "BOOTLOG TXT", &log_clus, &log_size)) return;
    if (log_clus < 2 || log_size < 4096) return;

    uint64_t start_lba = data_lba + static_cast<uint64_t>(log_clus - 2) * spc;
    if (!xhci_rw_raw(x, start_lba, 1, sec, true)) return;
    if (memcmp(sec, "PLANCK_BOOTLOG_1", 16) != 0 && memcmp(sec, "=== PLANCK BOOT ", 16) != 0) {
        printf("PlanckBootLog: BOOTLOG.TXT magic mismatch, disabled\n");
        return;
    }

    uint32_t contig_clus = 1;
    uint32_t cur_c = log_clus;
    uint32_t max_clus = (kBootLogMaxBytes / (spc * 512u)) + 1u;
    while (contig_clus < max_clus) {
        uint32_t nxt = fat32_next_clus(x, fat_lba, cur_c);
        if (nxt != cur_c + 1u) break;
        cur_c = nxt;
        contig_clus++;
    }
    uint32_t max_secs = contig_clus * spc;
    uint32_t size_secs = log_size / 512u;
    if (max_secs > size_secs) max_secs = size_secs;
    if (max_secs > kBootLogMaxBytes / 512u) max_secs = kBootLogMaxBytes / 512u;
    if (max_secs < 8) return;

    clock_interval_to_absolutetime_interval(500, kMillisecondScale, &g_bootlog_flush_interval_abs);
    g_bootlog_start_lba = start_lba;
    g_bootlog_max_secs = max_secs;
    printf("PlanckBootLog: armed EFI/UniXNU/BOOTLOG.TXT @ LBA %llu (%u KiB)\n",
           (unsigned long long)start_lba, (max_secs * 512u) >> 10);
    bootlog_flush_locked(true);
}

extern "C" void planck_diag_heartbeat(uint32_t secs) __attribute__((weak_import));
extern "C" void planck_proc_dump(void) __attribute__((weak_import));
extern "C" void planck_dump_thread(void *tptr) __attribute__((weak_import));

struct ActiveIoSlot {
    void *volatile tid;
    uint64_t lba;
    uint32_t cnt;
    volatile uint32_t done;
    uint32_t dir;
    volatile uint32_t stage;
    uint32_t cap;
    uint64_t enter_abs;
};
static ActiveIoSlot g_active_io[16] = {};
static uint64_t g_stuck_warn_abs = 0;
static uint64_t g_stuck_panic_abs = 0;

static void planck_proc_dump_worker(void *, wait_result_t) {
    if (&planck_proc_dump) planck_proc_dump();
}

static void planck_bootlog_flusher(void *, wait_result_t) {
    uint32_t secs = 0;
    clock_interval_to_absolutetime_interval(15, kSecondScale, &g_stuck_warn_abs);
    clock_interval_to_absolutetime_interval(22, kSecondScale, &g_stuck_panic_abs);
    planck_hb_last_abs = mach_absolute_time();
    for (;;) {
        IOSleep(1000);
        ++secs;
        bool on_sec = true;
        planck_hb_secs = secs;
        planck_hb_last_abs = mach_absolute_time();
        uint32_t alive_col = (secs & 1u) ? 0xff00ff00u : 0xff00ffffu;
        planck_draw_dot(alive_col);
        if (on_sec) {
            uint64_t now = mach_absolute_time();
            int panic_slot = -1;
            uint32_t panic_age = 0;
            for (int si = 0; si < 16; ++si) {
                void *t = __atomic_load_n(&g_active_io[si].tid, __ATOMIC_ACQUIRE);
                if (!t) continue;
                uint64_t ent = g_active_io[si].enter_abs;
                if (now > ent && (now - ent) >= g_stuck_warn_abs) {
                    uint64_t ns = 0;
                    absolutetime_to_nanoseconds(now - ent, &ns);
                    uint32_t age_s = static_cast<uint32_t>(ns / 1000000000ull);
                    printf("PlanckIOStuck: slot=%d tid=%p lba=%llu cnt=%u done=%u dir=%u st=%u cap=%u age=%us\n",
                           si, t, (unsigned long long)g_active_io[si].lba, g_active_io[si].cnt,
                           g_active_io[si].done, g_active_io[si].dir, g_active_io[si].stage,
                           g_active_io[si].cap, age_s);
                    if (&planck_dump_thread) planck_dump_thread(t);
                    if ((now - ent) >= g_stuck_panic_abs && panic_slot < 0) {
                        panic_slot = si;
                        panic_age = age_s;
                    }
                }
            }
            if (panic_slot >= 0) {
                if (g_bootlog_gate && g_bootlog_start_lba && IOLockTryLock(g_bootlog_gate)) {
                    bootlog_flush_locked(true);
                    IOLockUnlock(g_bootlog_gate);
                }
                planck_screen_muted = 0;
                panic("PlanckIOStuck: inf=%u slot=%d lba=%llu cnt=%u done=%u dir=%u st=%u age=%us",
                      planck_xhci_io_inflight, panic_slot,
                      (unsigned long long)g_active_io[panic_slot].lba,
                      g_active_io[panic_slot].cnt, g_active_io[panic_slot].done,
                      g_active_io[panic_slot].dir, g_active_io[panic_slot].stage, panic_age);
            }
            if ((secs == 120 || secs == 210 || secs == 300) && &planck_proc_dump) {
                thread_t pt = nullptr;
                if (kernel_thread_start(planck_proc_dump_worker, nullptr, &pt) == KERN_SUCCESS) {
                    thread_deallocate(pt);
                }
            }
            if ((secs == 15 || secs == 60 || secs == 120 || secs == 180 ||
                 secs == 210 || (secs >= 240 && (secs % 60) == 0)) &&
                &planck_diag_heartbeat) {
                planck_diag_heartbeat(secs);
            }
        }
        if ((secs % 3u) == 0u && g_bootlog_gate && g_bootlog_start_lba &&
            __atomic_load_n(&g_bootlog_len, __ATOMIC_ACQUIRE) > g_bootlog_flushed) {
            planck_hb_in_gate = 1;
            if (IOLockTryLock(g_bootlog_gate)) {
                planck_draw_dot(0xffffff00u);
                planck_gate_phase = 3;
                planck_draw_dot2(0xff80c0ffu);
                bootlog_flush_locked(false);
                planck_gate_phase = 0;
                planck_draw_dot2(0xff000080u);
                IOLockUnlock(g_bootlog_gate);
                planck_hb_last_abs = mach_absolute_time();
                planck_draw_dot(alive_col);
            } else {
                // USB gate busy: show orange dot instead of blocking flusher/watchdog!
                planck_draw_dot(0xffff8000u);
            }
            planck_hb_in_gate = 0;
        }
    }
}

} // namespace

extern "C" volatile uint32_t planck_xhci_io_count = 0;
extern "C" volatile uint32_t planck_xhci_io_entered = 0;
extern "C" volatile uint32_t planck_xhci_io_inflight = 0;
extern "C" volatile uint32_t planck_xhci_io_stage = 0;
extern "C" volatile uint64_t planck_hb_last_abs = 0;
extern "C" volatile uint32_t planck_hb_secs = 0;
extern "C" volatile uint32_t planck_hb_in_gate = 0;
extern "C" volatile uint32_t planck_gate_phase = 0;

extern "C" void planck_draw_dot_at(uint32_t x0, uint32_t argb) {
    if (planck_screen_muted) return;
    uint64_t v = native_legacy_gop_virtual;
    uint32_t w = native_legacy_gop_width;
    uint32_t h = native_legacy_gop_height;
    uint64_t bytes = native_legacy_gop_bytes;
    if (!v || w < x0 + 24 || h < 64) return;
    uint32_t stride_px = static_cast<uint32_t>((bytes / h) / 4u);
    if (stride_px < w) stride_px = w;
    volatile uint32_t *fb = reinterpret_cast<volatile uint32_t *>(v);
    for (uint32_t y = 8; y < 24; ++y) {
        volatile uint32_t *row = fb + static_cast<uint64_t>(y) * stride_px;
        for (uint32_t x = x0; x < x0 + 16; ++x) {
            row[x] = argb;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

extern "C" void planck_bootlog_putc(char c, int in_debugger) {
    if (c == '\r' || c == '\0') return;
    if (__atomic_load_n(&g_bootlog_len, __ATOMIC_RELAXED) == 0) {
        static const char kHdr[] = "=== PLANCK BOOT LOG ===\n";
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&g_bootlog_len, &expected, sizeof(kHdr) - 1, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            memcpy(g_bootlog_buf, kHdr, sizeof(kHdr) - 1);
        }
    }
    uint32_t pos = __atomic_fetch_add(&g_bootlog_len, 1u, __ATOMIC_ACQ_REL);
    if (pos < kBootLogMaxBytes - 64u) {
        g_bootlog_buf[pos] = c;
    } else {
        __atomic_store_n(&g_bootlog_len, kBootLogMaxBytes - 64u, __ATOMIC_RELEASE);
    }
    if (c == '\n' && g_bootlog_start_lba && !g_bootlog_in_flush && !g_xhci_busy) {
        if (in_debugger || g_bootlog_gate == nullptr) {
            bootlog_flush_locked(in_debugger != 0);
        }
    }
}

class PlanckXhciBlock : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(PlanckXhciBlock)
    IOLock *gate = nullptr;
    XhciState *xhci = nullptr;

    IOReturn transferBlocks(uint64_t lba, uint32_t nblks, bool is_read) {
        if (lba > 0xffffffffull || nblks == 0 || nblks > 0xffffu) return kIOReturnBadArgument;
        uint8_t cdb[10] = {
            static_cast<uint8_t>(is_read ? 0x28u : 0x2Au),
            0,
            static_cast<uint8_t>((lba >> 24) & 0xffu),
            static_cast<uint8_t>((lba >> 16) & 0xffu),
            static_cast<uint8_t>((lba >> 8) & 0xffu),
            static_cast<uint8_t>(lba & 0xffu),
            0,
            static_cast<uint8_t>((nblks >> 8) & 0xffu),
            static_cast<uint8_t>(nblks & 0xffu),
            0
        };
        uint32_t bytes = nblks * xhci->block_size;
        for (int attempt = 0; attempt < 2; ++attempt) {
            int st = bot_scsi_direct(xhci, cdb, 10, bytes, is_read);
            if (st == 0) return kIOReturnSuccess;
            if (st == 1 && attempt == 0) {
                uint8_t rs[6] = {0x03, 0, 0, 0, 18, 0};
                uint8_t sense[18] = {};
                bot_scsi_buf(xhci, rs, 6, sense, 18, true);
                continue;
            }
            return kIOReturnIOError;
        }
        return kIOReturnIOError;
    }

public:
    bool start(IOService *provider) override {
        if (!IOBlockStorageDevice::start(provider)) return false;
        if (!g_xhci.ready) {
            printf("PlanckXhciBlock: start() skipped (no USB-C mass storage)\n");
            return false;
        }
        xhci = &g_xhci;
        g_planck_block = this;
        if (!g_xhci_gate) {
            g_xhci_gate = IOLockAlloc();
        }
        gate = g_xhci_gate;
        if (!gate) return false;
        g_bootlog_gate = gate;
        if (g_bootlog_start_lba) {
            thread_t thr = nullptr;
            if (kernel_thread_start(planck_bootlog_flusher, nullptr, &thr) == KERN_SUCCESS) {
                thread_deallocate(thr);
            }
        }
        setProperty("device-type", "Generic");
        OSReturn r_sf = OSKext::loadKextWithIdentifier(
            "com.apple.iokit.IOStorageFamily", false, false,
            kOSKextExcludeNone, kOSKextExcludeNone, nullptr);
        OSReturn r_apfs = OSKext::loadKextWithIdentifier(
            "com.apple.filesystems.apfs", false, false,
            kOSKextExcludeNone, kOSKextExcludeNone, nullptr);
        const OSSymbol *drvSym = OSSymbol::withCStringNoCopy("IOBlockStorageDriver");
        const OSMetaClass *drvMeta = drvSym ? OSMetaClass::getMetaClassWithName(drvSym) : nullptr;
        OSSafeReleaseNULL(drvSym);
        printf("PlanckXhciBlock: start() OK sf=0x%x apfs=0x%x cast=%p drv=%p\n",
               (unsigned)r_sf, (unsigned)r_apfs,
               this->metaCast("IOBlockStorageDevice"),
               drvMeta);
        SInt32 gen = 0;
        OSOrderedSet *matches = gIOCatalogue ? gIOCatalogue->findDrivers(this, &gen) : nullptr;
        printf("PlanckXhciBlock: findDrivers count=%u gen=%d\n",
               matches ? matches->getCount() : 0u, (int)gen);
        if (matches) {
            OSCollectionIterator *it = OSCollectionIterator::withCollection(matches);
            if (it) {
                while (OSDictionary *d = OSDynamicCast(OSDictionary, it->getNextObject())) {
                    OSString *cls = OSDynamicCast(OSString, d->getObject("IOClass"));
                    printf("PlanckXhciBlock:   cand IOClass=%s\n",
                           cls ? cls->getCStringNoCopy() : "?");
                }
                it->release();
            }
            matches->release();
        }
        registerService();
        return true;
    }

    void free() override {
        gate = nullptr;
        IOBlockStorageDevice::free();
    }

    IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
    IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
    UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
    char *getVendorString() override {
        static bool logged = false;
        if (!logged) {
            logged = true;
            printf("PlanckXhciBlock: acceptNewMedia -> getVendorString=[%s]\n", xhci->vendor);
        }
        return xhci->vendor[0] ? xhci->vendor : const_cast<char *>("PlanckUSB");
    }
    char *getProductString() override { return xhci->product[0] ? xhci->product : const_cast<char *>("USB-C Mass Storage"); }
    char *getRevisionString() override { return const_cast<char *>("1.0"); }
    char *getAdditionalDeviceInfoString() override { return const_cast<char *>("DWC3 xHCI BOT"); }
    IOReturn reportBlockSize(UInt64 *value) override {
        *value = xhci->block_size;
        printf("PlanckXhciBlock: reportBlockSize=%u\n", xhci->block_size);
        return kIOReturnSuccess;
    }
    IOReturn reportEjectability(bool *value) override {
        *value = false;
        printf("PlanckXhciBlock: reportEjectability=false\n");
        return kIOReturnSuccess;
    }
    IOReturn reportMaxValidBlock(UInt64 *value) override {
        *value = xhci->total_blocks - 1;
        printf("PlanckXhciBlock: reportMaxValidBlock=%llu\n", (unsigned long long)(xhci->total_blocks - 1));
        return kIOReturnSuccess;
    }
    IOReturn reportMediaState(bool *present, bool *changed) override {
        *present = xhci->ready;
        if (changed) *changed = false;
        printf("PlanckXhciBlock: reportMediaState present=%u\n", xhci->ready ? 1u : 0u);
        return kIOReturnSuccess;
    }
    IOReturn reportRemovability(bool *value) override {
        *value = false;
        printf("PlanckXhciBlock: reportRemovability=false\n");
        return kIOReturnSuccess;
    }
    IOReturn reportWriteProtection(bool *value) override {
        *value = false;
        printf("PlanckXhciBlock: reportWriteProtection=false\n");
        return kIOReturnSuccess;
    }
    IOReturn doSynchronizeCache() override {
        if (!xhci || !xhci->ready) return kIOReturnNotReady;
        IOLockLock(gate);
        planck_gate_phase = 2;
        planck_draw_dot2(0xffff00ffu);
        uint8_t cdb[10] = {0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        bot_scsi_direct(xhci, cdb, 10, 0, false);
        planck_gate_phase = 0;
        planck_draw_dot2(0xff000080u);
        IOLockUnlock(gate);
        return kIOReturnSuccess;
    }
    IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache(); }
    IOReturn getWriteCacheState(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }

    IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                              IOStorageAttributes *, IOStorageCompletion *completion) override {
        static uint32_t io_enter_count = 0;
        static uint32_t io_log_count = 0;
        uint32_t eidx = __atomic_add_fetch(&io_enter_count, 1u, __ATOMIC_RELAXED);
        planck_xhci_io_entered = eidx;
        __atomic_add_fetch(&planck_xhci_io_inflight, 1u, __ATOMIC_RELAXED);
        planck_xhci_io_stage = 1;
        if (eidx <= 6) {
            printf("PlanckXhciBlock: ENTER IO#%u dir=%u lba=%llu cnt=%llu len=%llu\n",
                   eidx, buffer ? (unsigned)buffer->getDirection() : 99u,
                   (unsigned long long)block, (unsigned long long)count,
                   buffer ? (unsigned long long)buffer->getLength() : 0ull);
        }
        if (!buffer || !completion || !completion->action || !count ||
            block >= xhci->total_blocks || count > xhci->total_blocks - block) {
            printf("PlanckXhciBlock: BADARG IO#%u buf=%p comp=%p act=%p\n",
                   eidx, buffer, completion, completion ? (void *)completion->action : nullptr);
            __atomic_sub_fetch(&planck_xhci_io_inflight, 1u, __ATOMIC_RELAXED);
            return kIOReturnBadArgument;
        }
        bool is_read = (buffer->getDirection() == kIODirectionIn);
        uint32_t bsz = xhci->block_size;
        uint64_t total_bytes = count * bsz;
        if (buffer->getLength() < total_bytes) {
            __atomic_sub_fetch(&planck_xhci_io_inflight, 1u, __ATOMIC_RELAXED);
            return kIOReturnBadArgument;
        }

        uint32_t max_blks = kDataBufBytes / bsz;
        uint8_t *dbuf = xhci->arena_v + kOffDataBuf;
        uint64_t done_blks = 0;
        IOReturn result = kIOReturnSuccess;
        size_t bounce_cap = (total_bytes < kDataBufBytes) ? static_cast<size_t>(total_bytes) : static_cast<size_t>(kDataBufBytes);
        ActiveIoSlot *aslot = nullptr;
        void *me = reinterpret_cast<void *>(current_thread());
        for (int si = 0; si < 16; ++si) {
            void *expect = nullptr;
            if (__atomic_compare_exchange_n(&g_active_io[si].tid, &expect, me, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                aslot = &g_active_io[si];
                aslot->lba = block;
                aslot->cnt = static_cast<uint32_t>(count);
                aslot->done = 0;
                aslot->dir = is_read ? 1u : 0u;
                aslot->stage = 1;
                aslot->cap = static_cast<uint32_t>(bounce_cap);
                aslot->enter_abs = mach_absolute_time();
                break;
            }
        }
        int bounce_pool_idx = -1;
        uint8_t *bounce = alloc_bounce_buf(bounce_cap, &bounce_pool_idx);

        while (done_blks < count) {
            uint32_t chunk = static_cast<uint32_t>((count - done_blks > max_blks) ? max_blks : (count - done_blks));
            uint32_t bytes = chunk * bsz;
            uint64_t off = done_blks * bsz;
            if (bounce) {
                if (!is_read) {
                    planck_xhci_io_stage = 2;
                    if (aslot) aslot->stage = 2;
                    if (buffer->readBytes(off, bounce, bytes) != bytes) {
                        result = kIOReturnIOError;
                        break;
                    }
                }
                planck_xhci_io_stage = 3;
                if (aslot) aslot->stage = 3;
                IOLockLock(gate);
                planck_gate_phase = 1;
                planck_xhci_io_stage = 4;
                if (aslot) aslot->stage = 4;
                planck_draw_dot2(0xffc000ffu);
                if (!is_read) memcpy(dbuf, bounce, bytes);
                result = transferBlocks(block + done_blks, chunk, is_read);
                if (is_read && result == kIOReturnSuccess) memcpy(bounce, dbuf, bytes);
                planck_gate_phase = 0;
                planck_draw_dot2(0xff000080u);
                IOLockUnlock(gate);
                if (result != kIOReturnSuccess) break;
                if (is_read) {
                    planck_xhci_io_stage = 5;
                    if (aslot) aslot->stage = 5;
                    if (buffer->writeBytes(off, bounce, bytes) != bytes) {
                        result = kIOReturnIOError;
                        break;
                    }
                }
            } else {
                planck_xhci_io_stage = 3;
                if (aslot) aslot->stage = 3;
                IOLockLock(gate);
                planck_gate_phase = 1;
                planck_xhci_io_stage = 4;
                if (aslot) aslot->stage = 4;
                planck_draw_dot2(0xffc000ffu);
                if (!is_read && buffer->readBytes(off, dbuf, bytes) != bytes) {
                    result = kIOReturnIOError;
                } else {
                    result = transferBlocks(block + done_blks, chunk, is_read);
                    if (is_read && result == kIOReturnSuccess && buffer->writeBytes(off, dbuf, bytes) != bytes) {
                        result = kIOReturnIOError;
                    }
                }
                planck_gate_phase = 0;
                planck_draw_dot2(0xff000080u);
                IOLockUnlock(gate);
                if (result != kIOReturnSuccess) break;
            }
            done_blks += chunk;
            if (aslot) aslot->done = static_cast<uint32_t>(done_blks);
        }
        planck_xhci_io_stage = 6;
        if (aslot) aslot->stage = 6;
        free_bounce_buf(bounce, bounce_cap, bounce_pool_idx);

        uint32_t idx = __atomic_add_fetch(&io_log_count, 1u, __ATOMIC_RELAXED);
        planck_xhci_io_count = idx;
        if (idx <= 8 || result != kIOReturnSuccess) {
            printf("PlanckXhciBlock: IO#%u %s lba=%llu cnt=%llu res=0x%x\n",
                   idx, is_read ? "R" : "W",
                   (unsigned long long)block, (unsigned long long)count,
                   (unsigned)result);
        }

        planck_xhci_io_stage = 7;
        if (aslot) aslot->stage = 7;
        completion->action(completion->target, completion->parameter, result, done_blks * bsz);
        planck_xhci_io_stage = 0;
        if (aslot) __atomic_store_n(&aslot->tid, nullptr, __ATOMIC_RELEASE);
        __atomic_sub_fetch(&planck_xhci_io_inflight, 1u, __ATOMIC_RELAXED);
        return kIOReturnSuccess;
    }
};

OSDefineMetaClassAndStructors(PlanckXhciBlock, IOBlockStorageDevice)

class PlanckUfsBlock : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(PlanckUfsBlock)
    IOLock *gate = nullptr;
    uint32_t io_count = 0;

public:
    bool start(IOService *provider) override {
        if (!IOBlockStorageDevice::start(provider)) return false;
        if (!g_ufs.ready || !g_ufs.total_blocks) {
            printf("PlanckUfsBlock: start() skipped (no internal UFS)\n");
            return false;
        }
        if (!g_ufs.gate) {
            g_ufs.gate = IOLockAlloc();
        }
        gate = g_ufs.gate;
        if (!gate) return false;
        g_planck_ufs_block = this;
        setProperty("device-type", "Generic");
        OSReturn r_sf = OSKext::loadKextWithIdentifier(
            "com.apple.iokit.IOStorageFamily", false, false,
            kOSKextExcludeNone, kOSKextExcludeNone, nullptr);
        OSReturn r_apfs = OSKext::loadKextWithIdentifier(
            "com.apple.filesystems.apfs", false, false,
            kOSKextExcludeNone, kOSKextExcludeNone, nullptr);
        printf("PlanckUfsBlock: start() OK sf=0x%x apfs=0x%x blocks=%llu blkSz=%u\n",
               (unsigned)r_sf, (unsigned)r_apfs,
               (unsigned long long)g_ufs.total_blocks, g_ufs.block_size);
        registerService();
        return true;
    }

    void free() override {
        if (g_planck_ufs_block == this) g_planck_ufs_block = nullptr;
        gate = nullptr;
        IOBlockStorageDevice::free();
    }

    IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
    IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
    UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
    char *getVendorString() override { return const_cast<char *>("Planck"); }
    char *getProductString() override { return const_cast<char *>("Internal UFS"); }
    char *getRevisionString() override { return const_cast<char *>("1.0"); }
    char *getAdditionalDeviceInfoString() override {
        return const_cast<char *>("SDM845 UFSHCI / SCSI LUN 0");
    }
    IOReturn reportBlockSize(UInt64 *value) override {
        *value = g_ufs.block_size;
        printf("PlanckUfsBlock: reportBlockSize=%u\n", g_ufs.block_size);
        return kIOReturnSuccess;
    }
    IOReturn reportEjectability(bool *value) override {
        *value = false;
        return kIOReturnSuccess;
    }
    IOReturn reportMaxValidBlock(UInt64 *value) override {
        *value = g_ufs.total_blocks ? g_ufs.total_blocks - 1 : 0;
        printf("PlanckUfsBlock: reportMaxValidBlock=%llu\n",
               (unsigned long long)*value);
        return kIOReturnSuccess;
    }
    IOReturn reportMediaState(bool *present, bool *changed) override {
        *present = g_ufs.ready;
        if (changed) *changed = false;
        printf("PlanckUfsBlock: reportMediaState present=%u\n",
               g_ufs.ready ? 1u : 0u);
        return kIOReturnSuccess;
    }
    IOReturn reportRemovability(bool *value) override {
        *value = false;
        return kIOReturnSuccess;
    }
    IOReturn reportWriteProtection(bool *value) override {
        *value = false;
        return kIOReturnSuccess;
    }
    IOReturn doSynchronizeCache() override {
        if (!g_ufs.ready || !gate) return kIOReturnNotReady;
        uint8_t cdb[10];
        uint32_t status = 0xffff;
        planck_ufs_make_sync_cache10(cdb);
        IOLockLock(gate);
        IOReturn result = ufs_scsi(&g_ufs, 0, cdb, sizeof(cdb),
                                   PLANCK_UFS_UTRD_DIR_NONE, 0,
                                   1000000, &status);
        IOLockUnlock(gate);
        return result;
    }
    IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override {
        return doSynchronizeCache();
    }
    IOReturn getWriteCacheState(bool *value) override {
        *value = false;
        return kIOReturnSuccess;
    }
    IOReturn setWriteCacheState(bool) override {
        return kIOReturnUnsupported;
    }

    IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block,
                              UInt64 count, IOStorageAttributes *,
                              IOStorageCompletion *completion) override {
        if (!buffer || !completion || !completion->action || !count ||
            !g_ufs.ready || !gate || !g_ufs.block_size ||
            block >= g_ufs.total_blocks ||
            count > g_ufs.total_blocks - block ||
            count > ~static_cast<UInt64>(0) / g_ufs.block_size) {
            return kIOReturnBadArgument;
        }
        UInt64 total_bytes = count * g_ufs.block_size;
        if (block > 0xffffffffull || buffer->getLength() < total_bytes) {
            return kIOReturnBadArgument;
        }
        bool is_read = (buffer->getDirection() == kIODirectionIn);
        uint32_t max_blocks = PLANCK_UFS_DATA_MAX / g_ufs.block_size;
        uint64_t done = 0;
        IOReturn result = kIOReturnSuccess;

        while (done < count) {
            UInt64 remaining = count - done;
            uint32_t blocks = remaining > max_blocks
                ? max_blocks : static_cast<uint32_t>(remaining);
            uint64_t lba = block + done;
            if (lba > 0xffffffffull || lba + blocks - 1 > 0xffffffffull) {
                result = kIOReturnBadArgument;
                break;
            }
            uint32_t data_bytes = blocks * g_ufs.block_size;
            size_t offset = static_cast<size_t>(
                done * static_cast<uint64_t>(g_ufs.block_size));
            uint8_t cdb[10];
            planck_ufs_make_rw10(cdb, !is_read, static_cast<uint32_t>(lba),
                                 static_cast<uint16_t>(blocks));
            IOLockLock(gate);
            if (!is_read &&
                buffer->readBytes(offset, g_ufs.dma + PLANCK_UFS_DATA_OFFSET,
                                  data_bytes) != data_bytes) {
                result = kIOReturnIOError;
                IOLockUnlock(gate);
                break;
            }
            uint32_t status = 0xffff;
            result = ufs_scsi(
                &g_ufs, 0, cdb, sizeof(cdb),
                is_read ? PLANCK_UFS_UTRD_DIR_FROM_DEVICE
                        : PLANCK_UFS_UTRD_DIR_TO_DEVICE,
                data_bytes, 1000000, &status);
            if (result == kIOReturnSuccess && is_read &&
                buffer->writeBytes(offset, g_ufs.dma + PLANCK_UFS_DATA_OFFSET,
                                   data_bytes) != data_bytes) {
                result = kIOReturnIOError;
            }
            IOLockUnlock(gate);
            if (result != kIOReturnSuccess) break;
            done += blocks;
        }

        ++io_count;
        if (io_count <= 8 || result != kIOReturnSuccess) {
            printf("PlanckUfsBlock: IO#%u %s lba=%llu cnt=%llu res=0x%x\n",
                   io_count, is_read ? "R" : "W",
                   (unsigned long long)block, (unsigned long long)count,
                   static_cast<unsigned>(result));
        }
        completion->action(completion->target, completion->parameter, result,
                           done * g_ufs.block_size);
        return kIOReturnSuccess;
    }
};

OSDefineMetaClassAndStructors(PlanckUfsBlock, IOBlockStorageDevice)

namespace {

static bool media_belongs_to_planck(IOService *media) {
    if (!media || (!g_planck_block && !g_planck_ufs_block)) return false;
    IOService *cur = media;
    for (int depth = 0; depth < 16 && cur; ++depth) {
        if (cur == g_planck_block || cur == g_planck_ufs_block) return true;
        cur = cur->getProvider();
    }
    return false;
}

static bool extract_media_bsd(IOService *media, dev_t *out_dev, char *path, size_t path_len, uint64_t *out_size) {
    if (!media) return false;
    OSString *name = OSDynamicCast(OSString, media->getProperty(kIOBSDNameKey));
    OSNumber *mjr  = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMajorKey));
    OSNumber *mnr  = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMinorKey));
    if (!name || !mjr || !mnr || !name->getLength()) return false;
    uint64_t major_v = mjr->unsigned64BitValue();
    uint64_t minor_v = mnr->unsigned64BitValue();
    if (major_v > 255 || minor_v > 0xffffff) return false;
    if (out_dev) *out_dev = makedev(static_cast<int>(major_v), static_cast<int>(minor_v));
    if (path && path_len >= 6) {
        if (name->getLength() + 6 > path_len) return false;
        snprintf(path, path_len, "/dev/%s", name->getCStringNoCopy());
    }
    if (out_size) {
        OSNumber *sz = OSDynamicCast(OSNumber, media->getProperty("Size"));
        *out_size = sz ? sz->unsigned64BitValue() : 0;
    }
    return true;
}

static IOService *find_media_by_dev(dev_t device) {
    if (device == NODEV) return nullptr;
    OSDictionary *matching = IOService::serviceMatching("IOMedia");
    if (!matching) return nullptr;
    OSIterator *it = IOService::getMatchingServices(matching);
    matching->release();
    if (!it) return nullptr;
    IOService *found = nullptr;
    while (OSObject *obj = it->getNextObject()) {
        IOService *media = OSDynamicCast(IOService, obj);
        if (!media) continue;
        dev_t d = NODEV;
        if (extract_media_bsd(media, &d, nullptr, 0, nullptr) && d == device) {
            media->retain();
            found = media;
            break;
        }
    }
    it->release();
    return found;
}

static IOService *wait_media_by_uuid(const char *uuid) {
    if (!uuid || strlen(uuid) != 36) return nullptr;
    OSDictionary *matching = IOService::serviceMatching("IOMedia");
    OSDictionary *props = OSDictionary::withCapacity(1);
    OSString *wanted = OSString::withCString(uuid);
    if (!matching || !props || !wanted) {
        OSSafeReleaseNULL(wanted);
        OSSafeReleaseNULL(props);
        OSSafeReleaseNULL(matching);
        return nullptr;
    }
    bool ready = props->setObject("UUID", wanted) && matching->setObject("IOPropertyMatch", props);
    wanted->release();
    props->release();
    IOService *media = ready ? IOService::waitForMatchingService(matching, 15000000000ULL) : nullptr;
    matching->release();
    return media;
}

static void planck_xhci_startup(void) {
    if (g_ufs.ready) {
        printf("PlanckXhciBlock: internal UFS ready; skipping early xHCI bringup\n");
        return;
    }
    printf("PlanckXhciBlock: early xHCI bringup starting...\n");
    if (!xhci_bringup(&g_xhci)) {
        printf("PlanckXhciBlock: early xHCI bringup found no mass storage\n");
    } else {
        if (!g_xhci_gate) {
            g_xhci_gate = IOLockAlloc();
        }
        g_bootlog_gate = g_xhci_gate;
        bootlog_locate_usb(&g_xhci);
    }
}

static void planck_ufs_startup(void) {
    if (!ufs_bringup(&g_ufs)) {
        printf("PlanckUfsBlock: internal UFS unavailable; continuing without it\n");
        return;
    }
    if (!g_ufs.gate) {
        g_ufs.gate = IOLockAlloc();
    }
    if (!g_ufs.gate) {
        printf("PlanckUfsBlock: gate allocation failed; disabling UFS\n");
        g_ufs.ready = false;
    }
}

STARTUP(EARLY_BOOT, STARTUP_RANK_LATE_NTH(0), planck_ufs_startup);
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, planck_xhci_startup);

} // namespace

extern "C" {

int planck_usb_esp_lba(uint64_t *lba) {
    uint64_t value;
    if (!lba || !g_xhci.ready) return 0;
    value = __atomic_load_n(&g_esp_lba, __ATOMIC_ACQUIRE);
    if (!value) return 0;
    *lba = value;
    return 1;
}

int planck_usb_read_esp(uint64_t rel_lba, uint32_t blocks, void *buffer) {
    uint64_t esp_lba;
    uint8_t *output = static_cast<uint8_t *>(buffer);
    uint32_t done = 0;

    if (!output || !blocks || !g_xhci.ready || !g_xhci_gate) return 0;
    esp_lba = __atomic_load_n(&g_esp_lba, __ATOMIC_ACQUIRE);
    if (!esp_lba || rel_lba > g_xhci.total_blocks ||
        blocks > g_xhci.total_blocks - rel_lba) {
        return 0;
    }
    IOLockLock(g_xhci_gate);
    while (done < blocks) {
        uint32_t chunk = blocks - done;
        if (chunk > 64u) chunk = 64u;
        if (!xhci_rw_raw(&g_xhci, esp_lba + rel_lba + done, chunk,
                         output + static_cast<size_t>(done) * 512u, true)) {
            IOLockUnlock(g_xhci_gate);
            return 0;
        }
        done += chunk;
    }
    IOLockUnlock(g_xhci_gate);
    return 1;
}

int native_verified_block_root_authorized(dev_t device) {
    IOService *media = find_media_by_dev(device);
    bool ok = media && media_belongs_to_planck(media);
    OSSafeReleaseNULL(media);
    return ok ? 1 : 0;
}

int native_verified_block_volume_device(const char *uuid, dev_t *device, char *path, size_t size) {
    if (!uuid || !device || !path || size < 6) return 0;
    *device = NODEV;
    path[0] = 0;
    IOService *media = wait_media_by_uuid(uuid);
    if (!media) {
        printf("PlanckXhciBlock: volume %s not found\n", uuid);
        return 0;
    }
    bool ok = media_belongs_to_planck(media) && extract_media_bsd(media, device, path, size, nullptr);
    OSSafeReleaseNULL(media);
    printf("PlanckXhciBlock: volume %s -> %s (ok=%u)\n", uuid, ok ? path : "?", ok ? 1u : 0u);
    return ok ? 1 : 0;
}

int native_verified_block_manifest_sha384(dev_t device, const char *uuid, uint8_t digest[48]) {
    if (!digest) return 0;
    memset(digest, 0, 48);
    if (!uuid || strlen(uuid) != 36) return 0;
    IOService *media = find_media_by_dev(device);
    bool ok = false;
    if (media && media_belongs_to_planck(media)) {
        OSString *id = OSDynamicCast(OSString, media->getProperty("UUID"));
        if (id && strcmp(id->getCStringNoCopy(), uuid) == 0) {
            SHA384_CTX ctx;
            SHA384_Init(&ctx);
            SHA384_Update(&ctx, uuid, 36);
            SHA384_Final(digest, &ctx);
            ok = true;
        }
    }
    OSSafeReleaseNULL(media);
    return ok ? 1 : 0;
}

int native_ram_block_volume_seed(const char *uuid, dev_t *device, char *path, size_t size,
                                 uint64_t *base, uint64_t *bytes, uint8_t digest[32]) {
    if (!uuid || !device || !path || size < 6 || !base || !bytes || !digest) return 0;
    *device = NODEV;
    path[0] = 0;
    *base = 0;
    *bytes = 0;
    memset(digest, 0, 32);
    IOService *media = wait_media_by_uuid(uuid);
    if (!media) {
        printf("PlanckXhciBlock: Data volume %s not found\n", uuid);
        return 0;
    }
    uint64_t sz = 0;
    bool ok = media_belongs_to_planck(media) && extract_media_bsd(media, device, path, size, &sz) && sz >= 4096;
    if (ok) {
        *bytes = sz & ~4095ull;
        SHA256_CTX ctx;
        SHA256_Init(&ctx);
        SHA256_Update(&ctx, uuid, strlen(uuid));
        SHA256_Final(digest, &ctx);
    }
    OSSafeReleaseNULL(media);
    printf("PlanckXhciBlock: Data volume %s -> %s size=%llu (ok=%u)\n",
           uuid, ok ? path : "?", (unsigned long long)*bytes, ok ? 1u : 0u);
    return ok ? 1 : 0;
}

} // extern "C"
''')

arguments = record['arguments']
command = []
index = 0
while index < len(arguments):
    value = arguments[index]
    if value == record['file']:
        command.append(str(source))
    elif value == '-o':
        command.extend(['-o', str(object_file)])
        index += 1
    elif value == '-Xclang' and index + 1 < len(arguments) and arguments[index + 1].startswith('-W'):
        index += 1
    elif not value.startswith('-W'):
        command.append(value)
    index += 1

command.extend([
    '-Wall', '-Wextra', '-Wno-unused-parameter',
    '-Wno-c99-designator', '-Wno-reorder-init-list',
    '-Wno-deprecated-enum-enum-conversion', '-Wno-unnecessary-virtual-specifier',
    '-mgeneral-regs-only',
    '-I', str(ROOT / '.cache/xnu-work/osfmk'),
    '-I', str(ROOT / 'build/storage-abi/include'),
    '-I', str(ROOT / 'drivers/PlanckUfs'),
])

subprocess.run(command, cwd=record['directory'], check=True)

# Bind undefined IOBlockStorageDevice symbols to the pinned 21H461 prelinked
# com.apple.iokit.IOStorageFamily addresses (slide = -0x1000000).
STORAGE_BINDINGS = {
    '__ZTV20IOBlockStorageDevice': 0xfffffff005cb44c0,
    '__ZN20IOBlockStorageDevice10gMetaClassE': 0xfffffff006add1d0,
    '__ZN20IOBlockStorageDeviceC2EPK11OSMetaClass': 0xfffffff00496ed98,
    '__ZN20IOBlockStorageDeviceD2Ev': 0xfffffff00496edb8,
    '__ZN20IOBlockStorageDevice4initEP12OSDictionary': 0xfffffff00496ee30,
    '__ZNK20IOBlockStorageDevice11getPropertyEPK8OSSymbol': 0xfffffff00496ee88,
    '__ZN20IOBlockStorageDevice13setPropertiesEP8OSObject': 0xfffffff00496ef38,
    '__ZN20IOBlockStorageDevice18getWriteCacheStateEPb': 0xfffffff00496f038,
    '__ZN20IOBlockStorageDevice18setWriteCacheStateEb': 0xfffffff00496f044,
    '__ZN20IOBlockStorageDevice11requestIdleEv': 0xfffffff00496f050,
    '__ZN20IOBlockStorageDevice7doUnmapEP26IOBlockStorageDeviceExtentjj': 0xfffffff00496f05c,
    '__ZN20IOBlockStorageDevice13doSetPriorityEP26IOBlockStorageDeviceExtentjh': 0xfffffff00496f068,
    '__ZN20IOBlockStorageDevice18doSynchronizeCacheEv': 0xfffffff00496f074,
    '__ZN20IOBlockStorageDevice13doSynchronizeEyyj': 0xfffffff00496f080,
    '__ZN20IOBlockStorageDevice20doGetProvisionStatusEyyPjP35IOBlockStorageProvisionDeviceExtenty': 0xfffffff00496f08c,
}

undef_out = subprocess.check_output(['xcrun', 'nm', '-u', str(object_file)], text=True)
needed = sorted({line.strip() for line in undef_out.splitlines() if 'IOBlockStorageDevice' in line})
missing = [sym for sym in needed if sym not in STORAGE_BINDINGS]
if missing:
    raise SystemExit(f'Missing IOBlockStorageDevice bindings: {missing}')

target = next(v for v in record['arguments'] if v.startswith('--target='))
asm_file = output / 'StorageBindings.S'
bind_obj = output / 'StorageBindings.o'
asm_file.write_text(''.join(
    f'.globl {sym}\n.set {sym}, {STORAGE_BINDINGS[sym]:#x}\n' for sym in needed
))
subprocess.run([
    record['arguments'][0], target, '-c', str(asm_file), '-o', str(bind_obj),
], check=True)

archive.unlink(missing_ok=True)
subprocess.run(['xcrun', 'ar', 'rcs', archive, object_file, bind_obj], check=True)
print(f'planck shim: {archive} ({len(needed)} storage bindings)')
