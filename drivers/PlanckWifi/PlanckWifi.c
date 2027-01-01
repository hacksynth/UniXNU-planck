#include "PlanckWifiCore.h"

#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOLib.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

extern int printf(const char *format, ...)
    __attribute__((format(printf, 1, 2)));
extern void delay(int microseconds);
extern void clock_get_uptime(uint64_t *result);
extern void absolutetime_to_nanoseconds(uint64_t abstime,
    uint64_t *nanoseconds);
extern void FlushPoC_DcacheRegion(vm_offset_t address, size_t length);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t address,
    vm_size_t length, uint32_t flags);
extern void ml_io_unmap(vm_offset_t address, vm_size_t length);
extern void *IOMallocContiguous(vm_size_t size, vm_size_t alignment,
    uint64_t *physical_address);
extern void IOFreeContiguous(void *address, vm_size_t size);

extern int planck_usb_esp_lba(uint64_t *lba);
extern int planck_usb_read_esp(uint64_t lba, uint32_t blocks, void *buffer);

#define PLAN_WIFI_WRITE_WAIT_MS 5000u
#define PLAN_WIFI_BOOT_WAIT_MS 5000u
#define PLAN_WIFI_SMP2P_WAIT_MS 10000u
#define PLAN_WIFI_FIRMWARE_CHUNK 65536u
#define PLAN_WIFI_W3_GLINK_WAIT_MS 10000u
#define PLAN_WIFI_W3_WLFW_TIMEOUT_MS 10000u
#define PLAN_WIFI_W3_MAX_LOOP 120000u
#define PLAN_WIFI_W3_SERVICE_TAIL_MS 2000u
#define PLAN_WIFI_W3_LOCAL_INTENTS 8u
#define PLAN_WIFI_W3_LOCAL_RESERVED 2u
#define PLAN_WIFI_W3_LOCAL_INTENT_BYTES 4096u
#define PLAN_WIFI_W3_PENDING_SLOTS 8u
#define PLAN_WIFI_W3_QRTR_BYTES \
	(PLANCK_WIFI_QRTR_HEADER_SIZE + 8192u)
#define PLAN_WIFI_W3_WLFW_MSG_BYTES \
	(PLANCK_WIFI_QMI_HEADER_SIZE + 64u + PLANCK_WIFI_WLFW_MAX_DATA)
#define PLAN_WIFI_W3_WLFW_RESP_BYTES 2048u
#define PLAN_WIFI_W3_RMTFS_REPLY_BYTES 128u
#define PLAN_WIFI_W3_BDF_MAX (512u * 1024u)
#define PLAN_WIFI_W3_QRTR_PORT_RMTFS 0x4000u
#define PLAN_WIFI_W3_QRTR_PORT_WLFW 0x4001u

#define PLAN_WIFI_MMIO_FLAGS 7u
#define PLAN_WIFI_RAM_FLAGS 2u
#define PLAN_WIFI_WCOMB_FLAGS 6u

struct planck_wifi_thread_state {
	uint32_t mode;
};

struct planck_smc_result {
	int64_t x0;
	uint64_t x1;
	uint64_t x6;
};

struct planck_smem_mapping {
	uintptr_t base;
};

struct planck_w3_efs_reader {
	const struct planck_fat32_fs *fs;
	struct planck_fat32_file file;
	struct planck_fat32_stream stream;
	uint8_t stream_valid;
};

struct planck_wifi_map {
	uintptr_t smem;
	uintptr_t smmu;
	uintptr_t gcc;
	uintptr_t cmd_db;
	uintptr_t rsc;
	uintptr_t q6ss;
	uintptr_t rmb;
	uintptr_t aoss;
	uintptr_t pdc;
	uintptr_t apcs;
	uintptr_t rmtfs;
	uint8_t *metadata_work;
	uint64_t metadata_work_pa;
};

struct planck_owner_state {
	uint8_t local;
	uint8_t remote;
};

enum planck_w3_phase {
	PLAN_W3_IDLE = 0,
	PLAN_W3_WAIT_RESPONSE,
	PLAN_W3_WAIT_MSA_READY,
	PLAN_W3_WAIT_FW_READY,
	PLAN_W3_DONE,
	PLAN_W3_FAILED,
};

struct planck_w3_state {
	struct planck_wifi_map *maps;
	struct planck_wifi_glink glink;
	struct planck_wifi_glink_io glink_io;
	uint8_t intents[PLAN_WIFI_W3_LOCAL_INTENTS]
	    [PLAN_WIFI_W3_LOCAL_INTENT_BYTES];
	uint8_t *intent_pointers[PLAN_WIFI_W3_LOCAL_INTENTS];
	uint32_t intent_sizes[PLAN_WIFI_W3_LOCAL_INTENTS];
	uint8_t pending[PLAN_WIFI_W3_PENDING_SLOTS]
	    [PLAN_WIFI_W3_QRTR_BYTES];
	uint32_t pending_length[PLAN_WIFI_W3_PENDING_SLOTS];
	uint32_t pending_wait[PLAN_WIFI_W3_PENDING_SLOTS];
	size_t pending_count;
	uint8_t qrtr[PLAN_WIFI_W3_QRTR_BYTES];
	uint8_t wlfw_message[PLAN_WIFI_W3_WLFW_MSG_BYTES];
	uint8_t wlfw_response[PLAN_WIFI_W3_WLFW_RESP_BYTES];
	uint32_t wlfw_response_length;
	uint8_t rmtfs_reply[PLAN_WIFI_W3_RMTFS_REPLY_BYTES];
	struct planck_wifi_rmtfs rmtfs;
	struct planck_w3_efs_reader
	    efs_readers[PLANCK_WIFI_RMTFS_MAX_FILES];
	size_t efs_reader_count;
	const uint8_t *bdf;
	uint32_t bdf_bytes;
	uint32_t bdf_offset;
	uint32_t bdf_segment;
	uint32_t modem_node;
	uint32_t wlfw_node;
	uint32_t wlfw_port;
	uint16_t wlfw_transaction;
	uint16_t wlfw_want_id;
	uint16_t wlfw_want_transaction;
	uint32_t wlfw_wait;
	uint32_t glink_wait;
	uint32_t qrtr_transmit;
	uint32_t qrtr_receive;
	uint32_t qrtr_servers;
	uint32_t wlfw_requests;
	uint32_t wlfw_responses;
	uint32_t wlfw_errors;
	uint8_t phase;
	uint8_t wlfw_known;
	uint8_t response_ready;
	uint8_t msa_ready_indication;
	uint8_t fw_ready_indication;
	uint8_t hello_sent;
	uint8_t wlfw_registered;
	uint8_t wlfw_host_cap_unsupported;
	uint8_t wlfw_failed;
};

static struct planck_w3_state planck_w3;

#define PLAN_WIFI_W4_CE_MAP_BASE \
	(PLANCK_WIFI_WLAN_BASE + PLANCK_WIFI_CE_OFFSET)
#define PLAN_WIFI_W4_CE_MAP_BYTES 0x0000d000u
#define PLAN_WIFI_W4_CE_WRAPPER_OFFSET 0x0000c000u
#define PLAN_WIFI_W4_SHADOW_MAP_BASE \
	(PLANCK_WIFI_WLAN_BASE + 0x00032000u)
#define PLAN_WIFI_W4_SHADOW_MAP_BYTES 0x00001000u
#define PLAN_WIFI_W4_POOL_FLAGS 6u
#define PLAN_WIFI_W4_TABLES_ALLOC 0x00007000u
#define PLAN_WIFI_W4_TABLE_FLUSH_BYTES 0x00006000u
#define PLAN_WIFI_W4_HTC_READY_TIMEOUT_MS 2000u
#define PLAN_WIFI_W4_HTC_CONNECT_TIMEOUT_MS 1000u
#define PLAN_WIFI_W4_SERVICE_READY_TIMEOUT_MS 5000u
#define PLAN_WIFI_W4_WMI_READY_TIMEOUT_MS 5000u
#define PLAN_WIFI_W4_HTT_VERSION_TIMEOUT_MS 1000u
#define PLAN_WIFI_W4_WMI_CREDIT_TIMEOUT_MS 5000u
#define PLAN_WIFI_W4_SCAN_DELAY_MS 100u
#define PLAN_WIFI_W4_SCAN_TIMEOUT_MS 15000u
#define PLAN_WIFI_W4_MAX_LOOP_MS 120000u
#define PLAN_WIFI_W4_WMI_TX_BYTES 1200u
#define PLAN_WIFI_W4_WMI_EVENT_SLOTS 12u
#define PLAN_WIFI_W4_BSS_SLOTS 64u
#define PLAN_WIFI_W4_EP_COUNT PLANCK_WIFI_HTC_MAX_ENDPOINTS
#define PLAN_WIFI_W4_CE_COUNT PLANCK_WIFI_CE_COUNT

enum planck_w4_phase {
	PLAN_W4_IDLE = 0,
	PLAN_W4_WAIT_READY,
	PLAN_W4_CONNECT_HTT,
	PLAN_W4_CONNECT_WMI,
	PLAN_W4_WAIT_SERVICE_READY,
	PLAN_W4_WAIT_WMI_READY,
	PLAN_W4_HTT_VERSION,
	PLAN_W4_WMI_COMMANDS,
	PLAN_W4_SCAN_DELAY,
	PLAN_W4_SCAN_RUN,
	PLAN_W4_DONE,
	PLAN_W4_FAILED,
};

struct planck_w4_ring {
	uint32_t n;
	uint32_t mask;
	uint32_t sw;
	uint32_t write;
	uint32_t hw;
	uint8_t *desc;
	uint32_t desc_iova;
	uint8_t *buf;
	uint32_t buf_iova;
};

struct planck_w4_ep {
	uint16_t service;
	uint16_t max_len;
	uint8_t ul;
	uint8_t dl;
	uint8_t flow;
	uint8_t seq;
	uint32_t rx;
	uint32_t tx;
};

struct planck_w4_state {
	struct planck_w3_state *w3;
	uint8_t started;
	uint8_t failed;
	uint8_t done;
	uint8_t phase;
	uint8_t smmu_active;
	uint8_t ce_up;
	uint8_t wmi_init_built;
	uint8_t htc_ready;
	uint8_t svc_rdy_seen;
	uint8_t svc_avail_seen;
	uint8_t rdy_seen;
	uint8_t htt_version;
	uint8_t htt_major;
	uint8_t htt_minor;
	uint8_t rx_full_reorder;
	uint8_t ack_rssi;
	uint8_t extend_address;
	uint8_t mac[6];
	uint64_t started_ms;
	uint64_t phase_started_ms;
	uint64_t summary_ms;
	uint64_t wmi_wait_ms;
	uintptr_t smmu;
	uint32_t gr1_offset;
	uint32_t cb_base;
	uint32_t smr_index;
	uint32_t cb_index;
	uint32_t orig_smr;
	uint32_t orig_s2cr;
	uint32_t orig_cbar;
	uint32_t orig_cba2r;
	uint8_t *tables_alloc;
	uint64_t tables_pa;
	struct planck_wifi_smmu_tables *tables;
	uint8_t *pool_alloc;
	uint64_t pool_pa;
	uint8_t *pool;
	uint32_t used;
	uintptr_t regs_map;
	uintptr_t shadow_map;
	uintptr_t pool_map;
	uint8_t *regs;
	uint8_t *shadow;
	uint32_t rri_iova;
	volatile uint32_t *rri;
	struct planck_w4_ring src[PLAN_WIFI_W4_CE_COUNT];
	struct planck_w4_ring dst[PLAN_WIFI_W4_CE_COUNT];
	uint32_t ce_rx[PLAN_WIFI_W4_CE_COUNT];
	uint32_t ce_tx[PLAN_WIFI_W4_CE_COUNT];
	uint32_t ce_done[PLAN_WIFI_W4_CE_COUNT];
	uint32_t ce_bad;
	uint32_t ce_polls;
	struct planck_w4_ep ep[PLAN_WIFI_W4_EP_COUNT];
	int32_t credits[PLAN_WIFI_W4_EP_COUNT];
	uint8_t ctl_buf[256];
	uint32_t ctl_len;
	uint8_t ctl_new;
	uint8_t svc_rdy[2048];
	uint32_t svc_rdy_len;
	uint8_t svc_avail[256];
	uint32_t svc_avail_len;
	uint8_t rdy[512];
	uint32_t rdy_len;
	uint16_t credit_count;
	uint16_t credit_size;
	uint16_t alt_credit_size;
	uint8_t max_eps;
	uint8_t bundle;
	int32_t total_credits;
	int htc_htt;
	int htc_wmi;
	uint32_t wmi_events;
	uint32_t htt_messages;
	uint32_t log_messages;
	uint32_t unsolicited;
	uint32_t dropped;
	uint32_t wmi_last;
	uint32_t wmi_last_len;
	uint32_t wmi_ids[PLAN_WIFI_W4_WMI_EVENT_SLOTS];
	uint32_t wmi_counts[PLAN_WIFI_W4_WMI_EVENT_SLOTS];
	struct planck_wifi_wmi_mem_chunk
	    chunks[PLANCK_WIFI_WMI_MAX_CHUNKS];
	uint32_t chunk_count;
	uint32_t wmi_init_len;
	uint32_t wmi_step;
	uint8_t wmi_tx[PLAN_WIFI_W4_WMI_TX_BYTES];
	uint8_t htc_tx[PLANCK_WIFI_HTC_MAX_TX_BYTES];
	uint8_t *htt_ring;
	uint32_t htt_ring_iova;
	uint8_t *htt_index;
	uint32_t htt_index_iova;
	uint8_t *htt_buffers;
	uint32_t htt_buffers_iova;
	uint8_t *htt_frag;
	uint32_t htt_frag_iova;
	uint32_t htt_types[32];
	uint32_t scan_number;
	uint32_t scan_started;
	uint32_t scan_completed;
	uint32_t scan_reason;
	uint32_t scan_events;
	uint32_t scan_channels;
	uint32_t scan_last_type;
	uint32_t scan_last_mhz;
	uint32_t scan_bad;
	uint32_t mgmt_frames;
	uint32_t beacons;
	uint32_t band2;
	uint32_t band5;
	uint32_t best_snr;
	uint32_t bss_count;
	uint32_t bss_hash[PLAN_WIFI_W4_BSS_SLOTS];
	uint32_t chan_infos;
	int32_t noise_low;
	int32_t noise_high;
	uint32_t busy_most;
	uint32_t wmi_errors;
	uint32_t htc_errors;
};

static struct planck_w4_state planck_w4;

static int
planck_wifi_log(const char *message)
{
	printf("PlanckWifi: %s\n", message);
	return 0;
}

static inline uint32_t
planck_mmio_read32(uintptr_t base, uint32_t offset)
{
	uint32_t value = __atomic_load_n(
	    (volatile uint32_t *)(base + offset), __ATOMIC_ACQUIRE);
#if defined(__arm64__) || defined(__aarch64__)
	__asm__ volatile("dmb ld" ::: "memory");
#else
	__asm__ volatile("" ::: "memory");
#endif
	return value;
}

static inline void
planck_mmio_write32(uintptr_t base, uint32_t offset, uint32_t value)
{
#if defined(__arm64__) || defined(__aarch64__)
	__asm__ volatile("dmb st" ::: "memory");
#endif
	__atomic_store_n((volatile uint32_t *)(base + offset), value,
	    __ATOMIC_RELEASE);
#if defined(__arm64__) || defined(__aarch64__)
	__asm__ volatile("dsb sy" ::: "memory");
#endif
}

static void *
planck_wifi_map_register(uintptr_t *slot, uint64_t physical,
	uint32_t size, uint32_t flags)
{
	uintptr_t mapped = ml_io_map_unmappable((vm_offset_t)physical,
	    (vm_size_t)size, flags);

	if (mapped == 0u) {
		return NULL;
	}
	*slot = mapped;
	return (void *)mapped;
}

static int
planck_wifi_wait_bits(uintptr_t base, uint32_t offset, uint32_t mask,
	uint32_t expected, uint32_t timeout_ms)
{
	uint32_t elapsed;

	for (elapsed = 0u; elapsed < timeout_ms; elapsed++) {
		uint32_t value = planck_mmio_read32(base, offset);

		if ((value & mask) == expected) {
			return 0;
		}
		IOSleep(1);
	}
	return -1;
}

static int
planck_wifi_smem_read(void *context, uint32_t offset, void *destination,
	uint32_t bytes)
{
	const struct planck_smem_mapping *mapping = context;
	uint8_t *output = destination;
	uint32_t index = 0u;

	if (mapping == NULL || mapping->base == 0u ||
	    destination == NULL || offset > PLANCK_WIFI_SMEM_SIZE ||
	    bytes > PLANCK_WIFI_SMEM_SIZE - offset) {
		return -1;
	}
	while (index < bytes) {
		uint32_t at = offset + index;
		uint32_t word = planck_mmio_read32(mapping->base,
		    at & ~3u);
		uint32_t lane = at & 3u;

		while (index < bytes && lane < 4u) {
			output[index++] = (uint8_t)(word >> (8u * lane));
			lane++;
		}
	}
	return 0;
}

static int
planck_wifi_esp_read_blocks(uint64_t lba, uint32_t blocks, void *buffer)
{
	uint32_t done = 0u;

	while (done < blocks) {
		uint32_t chunk = blocks - done;

		if (chunk > 64u) {
			chunk = 64u;
		}
		if (!planck_usb_read_esp(lba + done, chunk,
		    (uint8_t *)buffer + done * 512u)) {
			return -1;
		}
		done += chunk;
	}
	return 0;
}

static int
planck_wifi_esp_block_read(void *context, uint64_t lba, uint32_t blocks,
	void *buffer)
{
	(void)context;
	return planck_wifi_esp_read_blocks(lba, blocks, buffer);
}

static struct planck_smc_result
planck_wifi_smc_once(uint64_t function, uint64_t arginfo, uint64_t arg0,
	uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t session)
{
	struct planck_smc_result result;

#if defined(__arm64__)
	{
		register uint64_t x0 __asm__("x0") = function;
		register uint64_t x1 __asm__("x1") = arginfo;
		register uint64_t x2 __asm__("x2") = arg0;
		register uint64_t x3 __asm__("x3") = arg1;
		register uint64_t x4 __asm__("x4") = arg2;
		register uint64_t x5 __asm__("x5") = arg3;
		register uint64_t x6 __asm__("x6") = session;

		__asm__ volatile("smc #0"
		    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4),
		    "+r"(x5), "+r"(x6)
		    :
		    : "x7", "x8", "x9", "x10", "x11", "x12", "x13",
		    "x14", "x15", "x16", "x17", "memory");
		result.x0 = (int64_t)x0;
		result.x1 = x1;
		result.x6 = x6;
	}
#else
	(void)function;
	(void)arginfo;
	(void)arg0;
	(void)arg1;
	(void)arg2;
	(void)arg3;
	(void)session;
	result.x0 = -1;
	result.x1 = 0u;
	result.x6 = 0u;
#endif
	return result;
}

static struct planck_smc_result
planck_wifi_scm_call(const struct planck_scm_call *call)
{
	struct planck_smc_result result;
	uint32_t busy;

	result.x0 = PLANCK_WIFI_SCM_BUSY;
	result.x1 = 0u;
	result.x6 = 0u;
	for (busy = 0u; busy < 20u; busy++) {
		uint64_t function = call->function;
		uint64_t session = 0u;
		uint32_t resumes = 0u;

		for (;;) {
			result = planck_wifi_smc_once(function,
			    call->arginfo, call->args[0], call->args[1],
			    call->args[2], call->args[3], session);
			if (result.x0 != PLANCK_WIFI_SCM_INTERRUPTED) {
				break;
			}
			if (++resumes > 200000u) {
				break;
			}
			function = PLANCK_WIFI_SCM_INTERRUPTED;
			session = result.x6;
		}
		if (result.x0 != PLANCK_WIFI_SCM_BUSY) {
			break;
		}
		IOSleep(30);
	}
	return result;
}

static int
planck_wifi_assign_range(struct planck_wifi_map *maps,
	struct planck_owner_state *state, uint64_t address, uint64_t size,
	uint8_t local, uint8_t remote, int force)
{
	struct planck_scm_vmperm owners[2];
	struct planck_scm_call call;
	struct planck_smc_result result;
	uint32_t source_vmids[2];
	size_t source_count = 0u;
	size_t owner_count = 0u;
	int status;

	if (state->local == local && state->remote == remote && !force) {
		return 0;
	}
	if (state->local) {
		source_vmids[source_count++] = PLANCK_WIFI_VMID_HLOS;
	}
	if (state->remote) {
		source_vmids[source_count++] = PLANCK_WIFI_VMID_MSS_MSA;
	}
	if (local) {
		owners[owner_count].vmid = PLANCK_WIFI_VMID_HLOS;
		owners[owner_count].permission = PLANCK_WIFI_SCM_PERM_RWX;
		owner_count++;
	}
	if (remote) {
		owners[owner_count].vmid = PLANCK_WIFI_VMID_MSS_MSA;
		owners[owner_count].permission = PLANCK_WIFI_SCM_PERM_RW;
		owner_count++;
	}
	if (source_count == 0u || owner_count == 0u ||
	    maps->metadata_work == NULL ||
	    maps->metadata_work_pa == 0u ||
	    maps->metadata_work_pa > 0xffffffffull) {
		return -1;
	}
	status = planck_scm_assign_metadata_transition(maps->metadata_work,
	    maps->metadata_work_pa, address, size, source_vmids,
	    source_count, owners, owner_count, &call);
	if (status != PLANCK_WIFI_OK) {
		printf("PlanckWifi: scm metadata=%d\n", status);
		return -1;
	}
	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)maps->metadata_work,
	    4096u);
	result = planck_wifi_scm_call(&call);
	if (result.x0 != 0) {
		printf("PlanckWifi: scm assign x0=%lld x1=%llu\n",
		    (long long)result.x0, (unsigned long long)result.x1);
		return -1;
	}
	state->local = local;
	state->remote = remote;
	return 0;
}

static int
planck_wifi_allocate_contiguous(uint32_t bytes, void **memory,
	uint64_t *physical)
{
	uint32_t attempt;

	*memory = NULL;
	*physical = 0u;
	for (attempt = 0u; attempt < 16u; attempt++) {
		uint64_t candidate = 0u;
		void *buffer = IOMallocContiguous(bytes, 4096u,
		    &candidate);

		if (buffer == NULL || candidate == 0u) {
			return -1;
		}
		if (candidate <= 0xffffffffull &&
		    candidate <= UINT64_MAX - bytes) {
			memset(buffer, 0, bytes);
			*memory = buffer;
			*physical = candidate;
			return 0;
		}
		IOFreeContiguous(buffer, bytes);
	}
	return -1;
}

static int
planck_wifi_allocate_metadata_work(struct planck_wifi_map *maps)
{
	return planck_wifi_allocate_contiguous(4096u,
	    (void **)&maps->metadata_work, &maps->metadata_work_pa);
}

static int
planck_wifi_probe_smmu(struct planck_wifi_map *maps)
{
	uint8_t *global;
	uint32_t id0;
	uint32_t id1;
	uint32_t smr_count;
	uint32_t context_count;
	uint32_t index;
	uint32_t matching = 0xffffffffu;
	uint32_t current = 0u;

	if (planck_wifi_map_register(&maps->smmu,
	    PLANCK_WIFI_APPS_SMMU_BASE, PLANCK_WIFI_APPS_SMMU_SIZE,
	    PLAN_WIFI_MMIO_FLAGS) == NULL) {
		return -1;
	}
	global = (uint8_t *)(maps->smmu +
	    PLANCK_WIFI_APPS_SMMU_GR0_OFFSET);
	id0 = planck_mmio_read32((uintptr_t)global, 0x20u);
	id1 = planck_mmio_read32((uintptr_t)global, 0x24u);
	smr_count = id0 & 0xffu;
	context_count = id1 & 0xffu;
	if (smr_count > 128u) {
		smr_count = 128u;
	}
	for (index = 0u; index < smr_count; index++) {
		uint32_t smr = planck_mmio_read32((uintptr_t)global,
		    0x800u + index * 4u);

		if ((smr & 0xffffu) == PLANCK_WIFI_WLAN_SID &&
		    ((smr >> 16) & 0xffffu) ==
		    PLANCK_WIFI_WLAN_SID_MASK) {
			matching = index;
			current = planck_mmio_read32((uintptr_t)global,
			    0xc00u + index * 4u);
			break;
		}
	}
	printf("PlanckWifi: smmu id0=%08x id1=%08x contexts=%u "
	    "wlansmr=%d s2cr=%08x\n", id0, id1, context_count,
	    matching == 0xffffffffu ? -1 : (int)matching, current);
	return 0;
}

static int
planck_wifi_prepare_clocks(struct planck_wifi_map *maps, uint32_t mode)
{
	static const struct {
		uint32_t offset;
		uint32_t mask;
	} enables[] = {
		{ 0x52004u, (1u << 17) },
		{ 0x8a000u, 1u },
		{ 0x8a154u, 1u },
		{ 0x52004u, (1u << 10) },
		{ 0x8a150u, 1u },
		{ 0x8a004u, 1u },
		{ 0x52004u, (1u << 13) },
	};
	uint32_t index;

	if (planck_wifi_map_register(&maps->gcc, PLANCK_WIFI_GCC_BASE,
	    PLANCK_WIFI_GCC_SIZE, PLAN_WIFI_MMIO_FLAGS) == NULL) {
		return -1;
	}
	if (mode < 2u) {
		printf("PlanckWifi: gcc cfg=%08x mem=%08x snoc=%08x "
		    "mfab=%08x q6memnoc=%08x\n",
		    planck_mmio_read32(maps->gcc, 0x8a000u),
		    planck_mmio_read32(maps->gcc, 0x52004u),
		    planck_mmio_read32(maps->gcc, 0x8a150u),
		    planck_mmio_read32(maps->gcc, 0x8a004u),
		    planck_mmio_read32(maps->gcc, 0x8a154u));
		return 0;
	}
	for (index = 0u;
	    index < sizeof(enables) / sizeof(enables[0]);
	    index++) {
		uint32_t value = planck_mmio_read32(maps->gcc,
		    enables[index].offset);

		planck_mmio_write32(maps->gcc, enables[index].offset,
		    value | enables[index].mask);
	}
	IOSleep(5);
	if ((planck_mmio_read32(maps->gcc, 0x8a000u) & 2u) == 0u &&
	    planck_wifi_wait_bits(maps->gcc, 0x8a000u, 1u << 31, 0u,
	    200u) != 0) {
		printf("PlanckWifi: gcc mss cfg halt timeout\n");
		return -1;
	}
	if (planck_wifi_wait_bits(maps->gcc, 0x8a150u, 1u << 31, 0u,
	    200u) != 0) {
		printf("PlanckWifi: gcc mss snoc halt timeout\n");
		return -1;
	}
	printf("PlanckWifi: gcc enabled cfg=%08x mem=%08x snoc=%08x "
	    "mfab=%08x q6memnoc=%08x\n",
	    planck_mmio_read32(maps->gcc, 0x8a000u),
	    planck_mmio_read32(maps->gcc, 0x52004u),
	    planck_mmio_read32(maps->gcc, 0x8a150u),
	    planck_mmio_read32(maps->gcc, 0x8a004u),
	    planck_mmio_read32(maps->gcc, 0x8a154u));
	return 0;
}

static int
planck_wifi_rpmh_tcs_idle(struct planck_wifi_map *maps, uint32_t tcs)
{
	uint32_t elapsed;

	for (elapsed = 0u; elapsed < 100u; elapsed++) {
		if (planck_mmio_read32(maps->rsc,
		    tcs + PLANCK_WIFI_RSC_STATUS) != 0u) {
			return 0;
		}
		IOSleep(1);
	}
	return -1;
}

static int
planck_wifi_rpmh_wait_commands(struct planck_wifi_map *maps, uint32_t tcs,
	uint32_t count)
{
	uint32_t elapsed;

	for (elapsed = 0u; elapsed < 500u; elapsed++) {
		uint32_t complete = 0u;
		uint32_t index;

		for (index = 0u; index < count; index++) {
			uint32_t status = planck_mmio_read32(maps->rsc,
			    tcs + PLANCK_WIFI_RSC_CMD_STATUS +
			    index * PLANCK_WIFI_RSC_CMD_STRIDE);

			if ((status & (PLANCK_WIFI_RSC_CMD_ISSUED |
			    PLANCK_WIFI_RSC_CMD_COMPL)) ==
			    (PLANCK_WIFI_RSC_CMD_ISSUED |
			    PLANCK_WIFI_RSC_CMD_COMPL)) {
				complete++;
			}
		}
		if (complete == count) {
			return 0;
		}
		IOSleep(1);
	}
	return -1;
}

static int
planck_wifi_rpmh_send_batch(struct planck_wifi_map *maps, uint32_t tcs,
	const struct planck_rpmh_command *commands, uint32_t count)
{
	uint32_t irq_base = PLANCK_WIFI_RSC_TCS_BASE;
	uint32_t irq_bit = 1u << PLANCK_WIFI_RSC_TCS_ID;
	uint32_t irq_enable;
	uint32_t control;
	uint32_t mask;
	uint32_t index;
	int status;

	if (count == 0u || count > PLANCK_WIFI_RSC_MAX_CMDS) {
		return -1;
	}
	if (planck_wifi_rpmh_tcs_idle(maps, tcs) != 0) {
		printf("PlanckWifi: rpmh tcs busy status=%08x\n",
		    planck_mmio_read32(maps->rsc,
		    tcs + PLANCK_WIFI_RSC_STATUS));
		return -1;
	}
	mask = (1u << count) - 1u;
	irq_enable = planck_mmio_read32(maps->rsc,
	    irq_base + PLANCK_WIFI_RSC_IRQ_ENABLE);
	planck_mmio_write32(maps->rsc,
	    irq_base + PLANCK_WIFI_RSC_IRQ_CLEAR, irq_bit);
	control = planck_mmio_read32(maps->rsc,
	    tcs + PLANCK_WIFI_RSC_CONTROL);
	planck_mmio_write32(maps->rsc, tcs + PLANCK_WIFI_RSC_CONTROL,
	    control & ~PLANCK_WIFI_RSC_AMC_TRIGGER);
	planck_mmio_write32(maps->rsc, tcs + PLANCK_WIFI_RSC_CONTROL,
	    control & ~(PLANCK_WIFI_RSC_AMC_TRIGGER |
	    PLANCK_WIFI_RSC_AMC_ENABLE));
	for (index = 0u; index < count; index++) {
		uint32_t command = tcs + PLANCK_WIFI_RSC_CMD_MSGID +
		    index * PLANCK_WIFI_RSC_CMD_STRIDE;

		planck_mmio_write32(maps->rsc, command,
		    PLANCK_WIFI_RSC_WRITE_WAIT_MSGID);
		planck_mmio_write32(maps->rsc, command + 4u,
		    commands[index].address);
		planck_mmio_write32(maps->rsc, command + 8u,
		    commands[index].data);
	}
	planck_mmio_write32(maps->rsc,
	    tcs + PLANCK_WIFI_RSC_WAIT_FOR_CMPL, mask);
	planck_mmio_write32(maps->rsc,
	    tcs + PLANCK_WIFI_RSC_CMD_ENABLE, mask);
	planck_mmio_write32(maps->rsc,
	    irq_base + PLANCK_WIFI_RSC_IRQ_ENABLE, irq_enable | irq_bit);
	planck_mmio_write32(maps->rsc, tcs + PLANCK_WIFI_RSC_CONTROL,
	    PLANCK_WIFI_RSC_AMC_ENABLE);
	planck_mmio_write32(maps->rsc, tcs + PLANCK_WIFI_RSC_CONTROL,
	    PLANCK_WIFI_RSC_AMC_ENABLE | PLANCK_WIFI_RSC_AMC_TRIGGER);
	status = planck_wifi_rpmh_wait_commands(maps, tcs, count);
	if (status != 0) {
		printf("PlanckWifi: rpmh command timeout status=%08x\n",
		    planck_mmio_read32(maps->rsc,
		    tcs + PLANCK_WIFI_RSC_CMD_STATUS));
	}
	control = planck_mmio_read32(maps->rsc,
	    tcs + PLANCK_WIFI_RSC_CONTROL);
	planck_mmio_write32(maps->rsc, tcs + PLANCK_WIFI_RSC_CONTROL,
	    control & ~PLANCK_WIFI_RSC_AMC_TRIGGER);
	planck_mmio_write32(maps->rsc, tcs + PLANCK_WIFI_RSC_CONTROL,
	    control & ~(PLANCK_WIFI_RSC_AMC_TRIGGER |
	    PLANCK_WIFI_RSC_AMC_ENABLE));
	planck_mmio_write32(maps->rsc, tcs + PLANCK_WIFI_RSC_CMD_ENABLE, 0u);
	planck_mmio_write32(maps->rsc,
	    tcs + PLANCK_WIFI_RSC_WAIT_FOR_CMPL, 0u);
	planck_mmio_write32(maps->rsc,
	    irq_base + PLANCK_WIFI_RSC_IRQ_CLEAR, irq_bit);
	planck_mmio_write32(maps->rsc,
	    irq_base + PLANCK_WIFI_RSC_IRQ_ENABLE, irq_enable);
	return status;
}

static int
planck_wifi_program_rpmh(struct planck_wifi_map *maps)
{
	struct planck_cmd_db db;
	struct planck_rpmh_command commands[PLANCK_WIFI_RPMH_MODEM_COMMANDS];
	size_t count = 0u;
	uint32_t config;
	uint32_t ncpt;
	uint32_t tcs;
	uint32_t index;
	size_t offset;
	int result;

	if (planck_wifi_map_register(&maps->cmd_db,
	    PLANCK_WIFI_CMD_DB_BASE, PLANCK_WIFI_CMD_DB_SIZE,
	    PLAN_WIFI_MMIO_FLAGS) == NULL) {
		return -1;
	}
	result = planck_cmd_db_init((const uint8_t *)maps->cmd_db,
	    PLANCK_WIFI_CMD_DB_SIZE, &db);
	if (result != PLANCK_WIFI_OK) {
		printf("PlanckWifi: cmd-db init=%d\n", result);
		return -1;
	}
	result = planck_rpmh_build_modem_batch(&db, commands,
	    sizeof(commands) / sizeof(commands[0]), &count);
	if (result != PLANCK_WIFI_OK || count == 0u ||
	    count > PLANCK_WIFI_RPMH_MODEM_COMMANDS) {
		printf("PlanckWifi: cmd-db batch=%d count=%u\n", result,
		    (unsigned)count);
		return -1;
	}
	for (index = 0u; index < (uint32_t)count; index++) {
		printf("PlanckWifi: rpmh[%u] %05x=%u\n", (unsigned)index,
		    commands[index].address, commands[index].data);
	}
	if (planck_wifi_map_register(&maps->rsc, PLANCK_WIFI_RSC_BASE,
	    PLANCK_WIFI_RSC_SIZE, PLAN_WIFI_MMIO_FLAGS) == NULL) {
		return -1;
	}
	tcs = PLANCK_WIFI_RSC_TCS_BASE +
	    PLANCK_WIFI_RSC_TCS_ID * PLANCK_WIFI_RSC_TCS_STRIDE;
	config = planck_mmio_read32(maps->rsc, PLANCK_WIFI_RSC_CONFIG);
	ncpt = (config >> PLANCK_WIFI_RSC_NCPT_SHIFT) &
	    PLANCK_WIFI_RSC_NCPT_MASK;
	printf("PlanckWifi: rpmh config=%08x ncpt=%u\n", config,
	    (unsigned)ncpt);
	if (ncpt == 0u || ncpt > PLANCK_WIFI_RSC_MAX_CMDS) {
		ncpt = PLANCK_WIFI_RSC_MAX_CMDS;
	}
	for (offset = 0u; offset < count; offset += ncpt) {
		uint32_t batch = (uint32_t)(count - offset);

		if (batch > ncpt) {
			batch = ncpt;
		}
		if (planck_wifi_rpmh_send_batch(maps, tcs,
		    commands + offset, batch) != 0) {
			printf("PlanckWifi: rpmh batch offset=%u size=%u "
			    "failed\n", (unsigned)offset, batch);
			return -1;
		}
	}
	return 0;
}

static int
planck_wifi_read_stream_exact(const struct planck_fat32_fs *fs,
	const struct planck_fat32_file *file, uint32_t offset,
	void *destination, uint32_t bytes)
{
	struct planck_fat32_stream stream;
	uint32_t total = 0u;
	int status;

	if (offset > file->bytes || bytes > file->bytes - offset) {
		return PLANCK_WIFI_BOUNDS;
	}
	status = planck_fat32_stream_open(&stream, fs, file);
	if (status != PLANCK_WIFI_OK) {
		return status;
	}
	status = planck_fat32_stream_seek(&stream, offset);
	if (status != PLANCK_WIFI_OK) {
		return status;
	}
	while (total < bytes) {
		uint32_t got = 0u;
		uint32_t request = bytes - total;

		if (request > PLAN_WIFI_FIRMWARE_CHUNK) {
			request = PLAN_WIFI_FIRMWARE_CHUNK;
		}
		status = planck_fat32_stream_read(&stream,
		    (uint8_t *)destination + total, request, &got);
		if (status != PLANCK_WIFI_OK || got == 0u) {
			return status != PLANCK_WIFI_OK ?
			    status : PLANCK_WIFI_IO;
		}
		total += got;
	}
	return PLANCK_WIFI_OK;
}

static int
planck_w3_efs_read_sector(void *context, uint32_t sector, uint8_t *buffer)
{
	struct planck_w3_efs_reader *reader = context;
	uint64_t offset;
	uint32_t available;
	uint32_t total = 0u;
	int status;

	if (reader == NULL || reader->fs == NULL || buffer == NULL) {
		return -1;
	}
	offset = (uint64_t)sector * PLANCK_WIFI_RMTFS_SECTOR_BYTES;
	if (offset >= reader->file.bytes) {
		return -1;
	}
	available = reader->file.bytes - (uint32_t)offset;
	if (available > PLANCK_WIFI_RMTFS_SECTOR_BYTES) {
		available = PLANCK_WIFI_RMTFS_SECTOR_BYTES;
	}
	memset(buffer, 0, PLANCK_WIFI_RMTFS_SECTOR_BYTES);
	if (reader->stream_valid == 0u) {
		status = planck_fat32_stream_open(&reader->stream,
		    reader->fs, &reader->file);
		if (status != PLANCK_WIFI_OK) {
			return -1;
		}
		reader->stream_valid = 1u;
	}
	if (reader->stream.position != (uint32_t)offset) {
		status = planck_fat32_stream_seek(&reader->stream,
		    (uint32_t)offset);
		if (status != PLANCK_WIFI_OK) {
			reader->stream_valid = 0u;
			return -1;
		}
	}
	while (total < available) {
		uint32_t got = 0u;

		status = planck_fat32_stream_read(&reader->stream,
		    buffer + total, available - total, &got);
		if (status != PLANCK_WIFI_OK || got == 0u) {
			reader->stream_valid = 0u;
			return -1;
		}
		total += got;
	}
	return 0;
}

static int
planck_wifi_read_elf_header(const struct planck_fat32_fs *fs,
	const struct planck_fat32_file *file, uint8_t *buffer, size_t capacity,
	uint32_t *length)
{
	uint32_t bytes = file->bytes < capacity ?
	    file->bytes : (uint32_t)capacity;
	int status;

	if (bytes < 52u) {
		return PLANCK_WIFI_FORMAT;
	}
	status = planck_wifi_read_stream_exact(fs, file, 0u, buffer, bytes);
	if (status != PLANCK_WIFI_OK) {
		return status;
	}
	*length = bytes;
	return PLANCK_WIFI_OK;
}

static int
planck_wifi_wait_usb(uint64_t *esp_lba)
{
	uint32_t elapsed;

	for (elapsed = 0u; elapsed < 30000u; elapsed += 100u) {
		if (planck_usb_esp_lba(esp_lba) && *esp_lba != 0u) {
			return 0;
		}
		IOSleep(100);
	}
	return -1;
}

static int
planck_wifi_boot_mba(struct planck_wifi_map *maps,
	const struct planck_fat32_fs *fs,
	const struct planck_fat32_file *mba_file)
{
	uint8_t *mapped;
	uint32_t copied = 0u;
	struct planck_fat32_stream stream;
	struct planck_owner_state mba_owners = { 1u, 0u };
	struct planck_owner_state mpss_owners = { 1u, 0u };
	int status;

	if (mba_file->bytes == 0u || mba_file->bytes > PLANCK_WIFI_MBA_SIZE) {
		return -1;
	}
	{
		uintptr_t mba_mapping;

		mapped = planck_wifi_map_register(&mba_mapping,
		    PLANCK_WIFI_MBA_BASE, PLANCK_WIFI_MBA_SIZE,
		    PLAN_WIFI_RAM_FLAGS);
		if (mapped == NULL) {
			return -1;
		}
		memset(mapped, 0, PLANCK_WIFI_MBA_SIZE);
		status = planck_fat32_stream_open(&stream, fs, mba_file);
		if (status != PLANCK_WIFI_OK) {
			ml_io_unmap((vm_offset_t)(uintptr_t)mapped,
			    PLANCK_WIFI_MBA_SIZE);
			return -1;
		}
		while (copied < mba_file->bytes) {
			uint32_t got = 0u;
			uint32_t request = mba_file->bytes - copied;

			if (request > PLAN_WIFI_FIRMWARE_CHUNK) {
				request = PLAN_WIFI_FIRMWARE_CHUNK;
			}
			status = planck_fat32_stream_read(&stream,
			    mapped + copied, request, &got);
			if (status != PLANCK_WIFI_OK || got == 0u) {
				ml_io_unmap((vm_offset_t)(uintptr_t)mapped,
				    PLANCK_WIFI_MBA_SIZE);
				return -1;
			}
			copied += got;
		}
		FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)mapped,
		    PLANCK_WIFI_MBA_SIZE);
		ml_io_unmap((vm_offset_t)(uintptr_t)mapped,
		    PLANCK_WIFI_MBA_SIZE);
	}
	if (planck_wifi_assign_range(maps, &mpss_owners,
	    PLANCK_WIFI_MPSS_BASE, PLANCK_WIFI_MPSS_SIZE, 0u, 1u, 1) != 0 ||
	    planck_wifi_assign_range(maps, &mba_owners,
	    PLANCK_WIFI_MBA_BASE, PLANCK_WIFI_MBA_SIZE, 0u, 1u, 1) != 0) {
		return -1;
	}
	return 0;
}

static int
planck_wifi_reset_and_release(struct planck_wifi_map *maps)
{
	uint32_t value;

	if (planck_wifi_map_register(&maps->q6ss,
	    PLANCK_WIFI_Q6SS_BASE, PLANCK_WIFI_Q6SS_SIZE,
	    PLAN_WIFI_MMIO_FLAGS) == NULL ||
	    planck_wifi_map_register(&maps->rmb,
	    PLANCK_WIFI_RMB_BASE, PLANCK_WIFI_RMB_SIZE,
	    PLAN_WIFI_MMIO_FLAGS) == NULL ||
	    planck_wifi_map_register(&maps->aoss,
	    PLANCK_WIFI_AOSS_RESET_BASE, PLANCK_WIFI_AOSS_RESET_SIZE,
	    PLAN_WIFI_MMIO_FLAGS) == NULL ||
	    planck_wifi_map_register(&maps->pdc,
	    PLANCK_WIFI_PDC_RESET_BASE, PLANCK_WIFI_PDC_RESET_SIZE,
	    PLAN_WIFI_MMIO_FLAGS) == NULL) {
		return -1;
	}
	planck_mmio_write32(maps->rmb, PLANCK_WIFI_RMB_MBA_IMAGE,
	    PLANCK_WIFI_MBA_BASE);
	value = planck_mmio_read32(maps->pdc,
	    PLANCK_WIFI_PDC_MODEM_RESET);
	planck_mmio_write32(maps->pdc, PLANCK_WIFI_PDC_MODEM_RESET,
	    value | PLANCK_WIFI_PDC_MODEM_RESET_BIT);
	planck_mmio_write32(maps->rmb, PLANCK_WIFI_RMB_ALT_RESET, 1u);
	planck_mmio_write32(maps->aoss, PLANCK_WIFI_AOSS_MSS_RESET, 1u);
	delay(250);
	planck_mmio_write32(maps->aoss, PLANCK_WIFI_AOSS_MSS_RESET, 0u);
	delay(250);
	planck_mmio_write32(maps->rmb, PLANCK_WIFI_RMB_ALT_RESET, 0u);
	value = planck_mmio_read32(maps->pdc,
	    PLANCK_WIFI_PDC_MODEM_RESET);
	planck_mmio_write32(maps->pdc, PLANCK_WIFI_PDC_MODEM_RESET,
	    value & ~PLANCK_WIFI_PDC_MODEM_RESET_BIT);
	value = planck_mmio_read32(maps->q6ss, 0x3cu);
	planck_mmio_write32(maps->q6ss, 0x3cu, value | 1u);
	if (planck_wifi_wait_bits(maps->q6ss, 0x3cu, 1u << 31,
	    0u, 2u) != 0) {
		return -1;
	}
	planck_mmio_write32(maps->q6ss, 0x400u, 1u);
	planck_mmio_write32(maps->q6ss, 0x404u, 1u);
	if (planck_wifi_wait_bits(maps->rmb,
	    PLANCK_WIFI_RMB_MSS_STATUS, 1u, 1u,
	    PLAN_WIFI_BOOT_WAIT_MS) != 0) {
		return -1;
	}
	for (value = 0u; value < PLAN_WIFI_BOOT_WAIT_MS; value++) {
		uint32_t pbl_status = planck_mmio_read32(maps->rmb,
		    PLANCK_WIFI_RMB_PBL_STATUS);

		if (pbl_status != 0u) {
			if (pbl_status != 1u) {
				printf("PlanckWifi: PBL status=%08x\n",
				    pbl_status);
				return -1;
			}
			break;
		}
		IOSleep(1);
	}
	if (value >= PLAN_WIFI_BOOT_WAIT_MS) {
		printf("PlanckWifi: PBL timeout\n");
		return -1;
	}
	for (value = 0u; value < PLAN_WIFI_BOOT_WAIT_MS; value++) {
		uint32_t mba_status = planck_mmio_read32(maps->rmb,
		    PLANCK_WIFI_RMB_STATUS);

		if (mba_status != 0u) {
			if (mba_status != 1u && mba_status != 2u) {
				printf("PlanckWifi: MBA status=%08x\n",
				    mba_status);
				return -1;
			}
			return 0;
		}
		IOSleep(1);
	}
	printf("PlanckWifi: MBA boot timeout\n");
	return -1;
}

static int
planck_wifi_load_mpss(struct planck_wifi_map *maps,
	const struct planck_fat32_fs *fs,
	const struct planck_fat32_file *mpss_file)
{
	uint8_t header_bytes[4096];
	uint32_t header_length = 0u;
	struct planck_elf32_image image;
	struct planck_owner_state mpss_owners = { 0u, 1u };
	struct planck_owner_state metadata_owners = { 1u, 0u };
	struct planck_owner_state mba_owners = { 0u, 1u };
	struct planck_smp2p_state smp2p;
	struct planck_smem_mapping smem_mapping;
	struct planck_smem_reader smem_reader;
	struct planck_smem_layout smem_layout;
	struct planck_smem_item smp2p_item;
	uint8_t *metadata = NULL;
	uint64_t metadata_pa = 0u;
	uint32_t total_memory = 0u;
	uint32_t index;
	int status;

	status = planck_wifi_read_elf_header(fs, mpss_file,
	    header_bytes, sizeof(header_bytes), &header_length);
	if (status != PLANCK_WIFI_OK) {
		return -1;
	}
	status = planck_elf32_parse(header_bytes, header_length,
	    mpss_file->bytes, &image);
	if (status != PLANCK_WIFI_OK ||
	    image.metadata_bytes > PLANCK_WIFI_METADATA_BYTES) {
		printf("PlanckWifi: mpss elf=%d metadata=%u\n", status,
		    (unsigned)image.metadata_bytes);
		return -1;
	}
	if (planck_wifi_allocate_contiguous(PLANCK_WIFI_METADATA_BYTES,
	    (void **)&metadata, &metadata_pa) != 0) {
		return -1;
	}
	status = planck_wifi_read_stream_exact(fs, mpss_file, 0u,
	    metadata, image.header_file_bytes);
	if (status != PLANCK_WIFI_OK) {
		goto fail;
	}
	status = planck_wifi_read_stream_exact(fs, mpss_file,
	    image.hash_offset, metadata + image.header_file_bytes,
	    image.hash_file_bytes);
	if (status != PLANCK_WIFI_OK) {
		goto fail;
	}
	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)metadata,
	    PLANCK_WIFI_METADATA_BYTES);
	if (planck_wifi_assign_range(maps, &metadata_owners,
	    metadata_pa, PLANCK_WIFI_METADATA_BYTES, 0u, 1u, 1) != 0) {
		goto fail;
	}
	planck_mmio_write32(maps->rmb, PLANCK_WIFI_RMB_CODE_LENGTH, 0u);
	planck_mmio_write32(maps->rmb, PLANCK_WIFI_RMB_METADATA,
	    (uint32_t)metadata_pa);
	planck_mmio_write32(maps->rmb, PLANCK_WIFI_RMB_COMMAND, 1u);
	status = 0;
	for (index = 0u; index < 1000u; index++) {
		uint32_t mba_status = planck_mmio_read32(maps->rmb,
		    PLANCK_WIFI_RMB_STATUS);

		if (mba_status == 3u) {
			status = 1;
			break;
		}
		if ((int32_t)mba_status < 0) {
			break;
		}
		IOSleep(1);
	}
	if (planck_wifi_assign_range(maps, &metadata_owners,
	    metadata_pa, PLANCK_WIFI_METADATA_BYTES, 1u, 0u, 1) != 0) {
		goto fail;
	}
	if (status != 1) {
		printf("PlanckWifi: metadata auth failed status=%u\n",
		    planck_mmio_read32(maps->rmb,
		    PLANCK_WIFI_RMB_STATUS));
		goto fail;
	}
	if (planck_wifi_assign_range(maps, &mpss_owners,
	    PLANCK_WIFI_MPSS_BASE, PLANCK_WIFI_MPSS_SIZE, 1u, 0u, 1) != 0 ||
	    planck_wifi_assign_range(maps, &mpss_owners,
	    PLANCK_WIFI_MPSS_BASE, PLANCK_WIFI_MPSS_SIZE, 1u, 1u, 1) != 0) {
		goto fail;
	}
	for (index = 0u; index < image.segment_count; index++) {
		const struct planck_elf32_segment *segment =
		    &image.segments[index];
		uint64_t offset = 0u;
		uint64_t physical;
		vm_size_t page_offset;
		vm_size_t mapping_bytes;
		uintptr_t segment_mapping;
		uint8_t *segment_memory;
		uint32_t loaded = 0u;
		struct planck_fat32_stream stream;

		status = planck_elf32_segment_offset(&image,
		    segment->index, PLANCK_WIFI_MPSS_BASE,
		    PLANCK_WIFI_MPSS_SIZE, &offset);
		if (status != PLANCK_WIFI_OK ||
		    offset > PLANCK_WIFI_MPSS_SIZE ||
		    segment->memory_bytes >
		    PLANCK_WIFI_MPSS_SIZE - offset) {
			status = PLANCK_WIFI_BOUNDS;
			goto fail;
		}
		physical = (uint64_t)PLANCK_WIFI_MPSS_BASE + offset;
		page_offset = (vm_size_t)(physical & 4095u);
		mapping_bytes = (vm_size_t)((segment->memory_bytes +
		    page_offset + 4095u) & ~4095u);
		segment_memory = planck_wifi_map_register(&segment_mapping,
		    physical & ~4095ull, mapping_bytes,
		    PLAN_WIFI_RAM_FLAGS);
		if (segment_memory == NULL) {
			status = PLANCK_WIFI_IO;
			goto fail;
		}
		segment_memory += page_offset;
		memset(segment_memory, 0, segment->memory_bytes);
		status = planck_fat32_stream_open(&stream, fs, mpss_file);
		if (status == PLANCK_WIFI_OK) {
			status = planck_fat32_stream_seek(&stream,
			    segment->offset);
		}
		while (status == PLANCK_WIFI_OK &&
		    loaded < segment->file_bytes) {
			uint32_t got = 0u;
			uint32_t request = segment->file_bytes - loaded;

			if (request > PLAN_WIFI_FIRMWARE_CHUNK) {
				request = PLAN_WIFI_FIRMWARE_CHUNK;
			}
			status = planck_fat32_stream_read(&stream,
			    segment_memory + loaded, request, &got);
			if (status == PLANCK_WIFI_OK && got == 0u) {
				status = PLANCK_WIFI_IO;
			}
			loaded += got;
		}
		FlushPoC_DcacheRegion(
		    (vm_offset_t)(uintptr_t)segment_memory,
		    segment->memory_bytes);
		ml_io_unmap((vm_offset_t)segment_mapping, mapping_bytes);
		if (status != PLANCK_WIFI_OK) {
			goto fail;
		}
		if (planck_mmio_read32(maps->rmb,
		    PLANCK_WIFI_RMB_CODE_LENGTH) == 0u) {
			uint32_t boot_address = image.relocatable ?
			    PLANCK_WIFI_MPSS_BASE : image.min_physical;

			planck_mmio_write32(maps->rmb,
			    PLANCK_WIFI_RMB_CODE_START, boot_address);
			planck_mmio_write32(maps->rmb,
			    PLANCK_WIFI_RMB_COMMAND, 2u);
		}
		total_memory += segment->memory_bytes;
		planck_mmio_write32(maps->rmb,
		    PLANCK_WIFI_RMB_CODE_LENGTH, total_memory);
		if ((int32_t)planck_mmio_read32(maps->rmb,
		    PLANCK_WIFI_RMB_STATUS) < 0) {
			status = PLANCK_WIFI_REMOTE;
			goto fail;
		}
	}
	if (planck_wifi_assign_range(maps, &mpss_owners,
	    PLANCK_WIFI_MPSS_BASE, PLANCK_WIFI_MPSS_SIZE, 0u, 1u, 1) != 0) {
		goto fail;
	}
	status = 0;
	for (index = 0u; index < 10000u; index++) {
		uint32_t mba_status = planck_mmio_read32(maps->rmb,
		    PLANCK_WIFI_RMB_STATUS);

		if (mba_status == 4u) {
			status = 1;
			break;
		}
		if ((int32_t)mba_status < 0) {
			break;
		}
		IOSleep(1);
	}
	if (status != 1) {
		printf("PlanckWifi: mpss auth status=%u\n",
		    planck_mmio_read32(maps->rmb,
		    PLANCK_WIFI_RMB_STATUS));
		goto fail;
	}
	smem_mapping.base = maps->smem;
	smem_reader.context = &smem_mapping;
	smem_reader.bytes = PLANCK_WIFI_SMEM_SIZE;
	smem_reader.read = planck_wifi_smem_read;
	status = planck_smem_parse_layout(&smem_reader, &smem_layout);
	if (status == PLANCK_WIFI_OK) {
		status = planck_smem_find_item(&smem_reader, &smem_layout,
		    PLANCK_WIFI_SMEM_HOST_MODEM,
		    PLANCK_WIFI_SMEM_HOST_APPS, PLANCK_WIFI_SMP2P_ITEM_IN,
		    &smp2p_item);
	}
	for (index = 0u; status == PLANCK_WIFI_OK &&
	    index < PLAN_WIFI_SMP2P_WAIT_MS;
	    index += 10u) {
		int parsed = planck_smp2p_parse_inbound(&smem_reader,
		    &smp2p_item, &smp2p);

		if (parsed == PLANCK_WIFI_OK && smp2p.has_slave &&
		    (smp2p.state & PLANCK_WIFI_SMP2P_FATAL) == 0u &&
		    (smp2p.state & (PLANCK_WIFI_SMP2P_READY |
		    PLANCK_WIFI_SMP2P_HANDOVER)) ==
		    (PLANCK_WIFI_SMP2P_READY |
		    PLANCK_WIFI_SMP2P_HANDOVER)) {
			printf("PlanckWifi: mpss ready smp2p=%08x\n",
			    smp2p.state);
			status = PLANCK_WIFI_OK;
			break;
		}
		if (parsed == PLANCK_WIFI_OK &&
		    (smp2p.state & PLANCK_WIFI_SMP2P_FATAL) != 0u) {
			status = PLANCK_WIFI_REMOTE;
			break;
		}
		IOSleep(10);
	}
	if (index >= PLAN_WIFI_SMP2P_WAIT_MS) {
		status = PLANCK_WIFI_AGAIN;
	}
	if (status == PLANCK_WIFI_OK &&
	    planck_wifi_assign_range(maps, &mba_owners,
	    PLANCK_WIFI_MBA_BASE, PLANCK_WIFI_MBA_SIZE, 1u, 0u, 1) != 0) {
		status = PLANCK_WIFI_IO;
	}
	if (status == PLANCK_WIFI_OK) {
		IOFreeContiguous(metadata, PLANCK_WIFI_METADATA_BYTES);
		return 0;
	}
fail:
	IOFreeContiguous(metadata, PLANCK_WIFI_METADATA_BYTES);
	return -1;
}

static const struct planck_wifi_ce_tgt_cfg planck_w3_targets[] = {
	{ 0u, 2u, 32u, 2048u, 0u },
	{ 1u, 1u, 32u, 2048u, 0u },
	{ 2u, 1u, 64u, 2048u, 0u },
	{ 3u, 2u, 32u, 2048u, 0u },
	{ 4u, 2u, 256u, 256u, 8u },
	{ 5u, 2u, 1024u, 64u, 8u },
	{ 6u, 3u, 32u, 16384u, 0u },
	{ 7u, 4u, 0u, 0u, 8u },
	{ 8u, 1u, 32u, 2048u, 0u },
	{ 9u, 1u, 32u, 2048u, 0u },
	{ 10u, 1u, 32u, 2048u, 0u },
	{ 11u, 1u, 32u, 2048u, 0u },
};

static const struct planck_wifi_ce_svc_cfg planck_w3_services[] = {
	{ 0x104u, 2u, 3u }, { 0x104u, 1u, 2u },
	{ 0x102u, 2u, 3u }, { 0x102u, 1u, 2u },
	{ 0x101u, 2u, 3u }, { 0x101u, 1u, 2u },
	{ 0x103u, 2u, 3u }, { 0x103u, 1u, 2u },
	{ 0x100u, 2u, 3u }, { 0x100u, 1u, 2u },
	{ 0x001u, 2u, 0u }, { 0x001u, 1u, 2u },
	{ 0xfe00u, 2u, 0u }, { 0xfe00u, 1u, 2u },
	{ 0x300u, 2u, 4u }, { 0x300u, 1u, 1u },
	{ 0xfe00u, 2u, 5u }, { 0x301u, 1u, 9u },
	{ 0x302u, 1u, 10u }, { 0x600u, 1u, 11u },
};

static const struct planck_wifi_shadow_reg planck_w3_shadows[] = {
	{ 0u, 0x3cu }, { 3u, 0x3cu }, { 4u, 0x3cu }, { 5u, 0x3cu },
	{ 7u, 0x3cu }, { 1u, 0x40u }, { 2u, 0x40u }, { 7u, 0x40u },
	{ 8u, 0x40u }, { 9u, 0x40u }, { 10u, 0x40u }, { 11u, 0x40u },
};

static uint32_t
planck_w3_glink_read32(void *context, uint32_t offset)
{
	struct planck_w3_state *state = context;

	if (state == NULL || state->maps == NULL ||
	    state->maps->smem == 0u || (offset & 3u) != 0u ||
	    offset > PLANCK_WIFI_SMEM_SIZE - 4u) {
		return 0u;
	}
	return planck_mmio_read32(state->maps->smem, offset);
}

static void
planck_w3_glink_write32(void *context, uint32_t offset, uint32_t value)
{
	struct planck_w3_state *state = context;

	if (state == NULL || state->maps == NULL ||
	    state->maps->smem == 0u || (offset & 3u) != 0u ||
	    offset > PLANCK_WIFI_SMEM_SIZE - 4u) {
		return;
	}
	planck_mmio_write32(state->maps->smem, offset, value);
}

static void
planck_w3_glink_barrier(void *context)
{
	(void)context;
#if defined(__arm64__) || defined(__aarch64__)
	__asm__ volatile("dsb sy" ::: "memory");
#else
	__asm__ volatile("" ::: "memory");
#endif
}

static void
planck_w3_glink_kick(void *context)
{
	struct planck_w3_state *state = context;

	if (state == NULL || state->maps == NULL ||
	    state->maps->apcs == 0u) {
		return;
	}
	planck_w3_glink_barrier(state);
	planck_mmio_write32(state->maps->apcs, 8u,
	    1u << PLANCK_WIFI_MPSS_GLINK_CHANNEL);
	planck_w3_glink_barrier(state);
}

static int
planck_w3_glink_send(struct planck_w3_state *state, const uint8_t *data,
	size_t length)
{
	uint32_t index;
	int status;

	if (state == NULL || data == NULL || length == 0u ||
	    length > PLAN_WIFI_W3_QRTR_BYTES) {
		return -1;
	}
	if (state->pending_count == 0u && state->glink.channel_up != 0u &&
	    state->glink.failed == 0u) {
		status = planck_wifi_glink_send(&state->glink, data,
		    length);
		if (status == PLANCK_WIFI_OK) {
			return 0;
		}
		if (status != PLANCK_WIFI_AGAIN) {
			printf("PlanckWifi: glink send status=%d len=%u\n",
			    status, (unsigned)length);
			return -1;
		}
	}
	if (state->pending_count >= PLAN_WIFI_W3_PENDING_SLOTS) {
		printf("PlanckWifi: glink queue full len=%u\n",
		    (unsigned)length);
		return -1;
	}
	index = (uint32_t)state->pending_count++;
	memcpy(state->pending[index], data, length);
	state->pending_length[index] = (uint32_t)length;
	state->pending_wait[index] = 0u;
	if (state->glink.channel_up != 0u &&
	    state->glink.failed == 0u) {
		(void)planck_wifi_glink_request_intent(&state->glink,
		    (uint32_t)length);
	}
	return 0;
}

static void
planck_w3_glink_retry(struct planck_w3_state *state)
{
	while (state->pending_count != 0u &&
	    state->glink.channel_up != 0u &&
	    state->glink.failed == 0u) {
		int status = planck_wifi_glink_send(&state->glink,
		    state->pending[0], state->pending_length[0]);

		if (status == PLANCK_WIFI_OK) {
			state->pending_count--;
			if (state->pending_count != 0u) {
				memmove(state->pending[0], state->pending[1],
				    state->pending_count *
				    PLAN_WIFI_W3_QRTR_BYTES);
				memmove(state->pending_length,
				    state->pending_length + 1,
				    state->pending_count *
				    sizeof(state->pending_length[0]));
				memmove(state->pending_wait,
				    state->pending_wait + 1,
				    state->pending_count *
				    sizeof(state->pending_wait[0]));
			}
			continue;
		}
		if (status != PLANCK_WIFI_AGAIN) {
			printf("PlanckWifi: glink pending drop status=%d\n",
			    status);
			state->pending_count--;
			if (state->pending_count != 0u) {
				memmove(state->pending[0], state->pending[1],
				    state->pending_count *
				    PLAN_WIFI_W3_QRTR_BYTES);
				memmove(state->pending_length,
				    state->pending_length + 1,
				    state->pending_count *
				    sizeof(state->pending_length[0]));
				memmove(state->pending_wait,
				    state->pending_wait + 1,
				    state->pending_count *
				    sizeof(state->pending_wait[0]));
			}
			continue;
		}
		state->pending_wait[0]++;
		if ((state->pending_wait[0] % 250u) == 0u) {
			(void)planck_wifi_glink_request_intent(
			    &state->glink, state->pending_length[0]);
		}
		break;
	}
}

static int
planck_w3_qrtr_send(struct planck_w3_state *state, uint32_t type,
	uint32_t source_port, uint32_t destination_node,
	uint32_t destination_port, const uint8_t *payload, size_t length)
{
	struct planck_wifi_qrtr_header header;
	size_t total;

	if (state == NULL || length > 8192u ||
	    (payload == NULL && length != 0u)) {
		return -1;
	}
	memset(&header, 0, sizeof(header));
	header.type = type;
	header.source_node = PLANCK_WIFI_QRTR_LOCAL_NODE;
	header.source_port = source_port;
	header.size = (uint32_t)length;
	header.destination_node = destination_node;
	header.destination_port = destination_port;
	total = planck_wifi_qrtr_build(state->qrtr, sizeof(state->qrtr),
	    &header, payload, length);
	if (total == 0u ||
	    planck_w3_glink_send(state, state->qrtr, total) != 0) {
		return -1;
	}
	state->qrtr_transmit++;
	return 0;
}

static int
planck_w3_qrtr_control(struct planck_w3_state *state, uint32_t command,
	uint32_t value1, uint32_t value2, uint32_t value3,
	uint32_t value4, uint32_t destination_node, uint32_t destination_port)
{
	uint8_t payload[PLANCK_WIFI_QRTR_CTRL_SIZE];

	payload[0] = (uint8_t)command;
	payload[1] = (uint8_t)(command >> 8);
	payload[2] = (uint8_t)(command >> 16);
	payload[3] = (uint8_t)(command >> 24);
	payload[4] = (uint8_t)value1;
	payload[5] = (uint8_t)(value1 >> 8);
	payload[6] = (uint8_t)(value1 >> 16);
	payload[7] = (uint8_t)(value1 >> 24);
	payload[8] = (uint8_t)value2;
	payload[9] = (uint8_t)(value2 >> 8);
	payload[10] = (uint8_t)(value2 >> 16);
	payload[11] = (uint8_t)(value2 >> 24);
	payload[12] = (uint8_t)value3;
	payload[13] = (uint8_t)(value3 >> 8);
	payload[14] = (uint8_t)(value3 >> 16);
	payload[15] = (uint8_t)(value3 >> 24);
	payload[16] = (uint8_t)value4;
	payload[17] = (uint8_t)(value4 >> 8);
	payload[18] = (uint8_t)(value4 >> 16);
	payload[19] = (uint8_t)(value4 >> 24);
	return planck_w3_qrtr_send(state, command,
	    PLANCK_WIFI_QRTR_PORT_CTRL, destination_node,
	    destination_port, payload, sizeof(payload));
}

static int
planck_w3_announce_rmtfs(struct planck_w3_state *state, uint32_t node)
{
	return planck_w3_qrtr_control(state,
	    PLANCK_WIFI_QRTR_TYPE_NEW_SERVER, PLANCK_WIFI_RMTFS_SERVICE,
	    1u, PLANCK_WIFI_QRTR_LOCAL_NODE,
	    PLAN_WIFI_W3_QRTR_PORT_RMTFS, node,
	    PLANCK_WIFI_QRTR_PORT_CTRL);
}

static int
planck_w3_load_bdf(const struct planck_fat32_fs *fs,
	const uint8_t **bdf, uint32_t *bdf_bytes, void **allocation)
{
	struct planck_fat32_file file;
	uint8_t *bytes = NULL;
	uint64_t physical = 0u;
	const uint8_t *selected = NULL;
	uint32_t selected_bytes = 0u;
	int status;

	*bdf = NULL;
	*bdf_bytes = 0u;
	*allocation = NULL;
	status = planck_fat32_find(fs,
	    "EFI/UniXNU/firmware/wcn3990/bdwlan.bin", &file);
	if (status != PLANCK_WIFI_OK) {
		status = planck_fat32_find(fs,
		    "EFI/UniXNU/firmware/wcn3990/board-2.bin", &file);
	}
	if (status != PLANCK_WIFI_OK) {
		printf("PlanckWifi: no bdwlan.bin or board-2.bin (%d)\n",
		    status);
		return -1;
	}
	if (file.bytes == 0u || file.bytes > PLAN_WIFI_W3_BDF_MAX ||
	    planck_wifi_allocate_contiguous(PLAN_WIFI_W3_BDF_MAX,
	    (void **)&bytes, &physical) != 0) {
		printf("PlanckWifi: BDF too large or allocation failed: %u\n",
		    file.bytes);
		return -1;
	}
	status = planck_wifi_read_stream_exact(fs, &file, 0u, bytes,
	    file.bytes);
	if (status != PLANCK_WIFI_OK) {
		IOFreeContiguous(bytes, PLAN_WIFI_W3_BDF_MAX);
		return -1;
	}
	if (file.bytes >= 4u && bytes[0] == 'Q' && bytes[1] == 'C' &&
	    bytes[2] == 'A' && bytes[3] == '-') {
		status = planck_wifi_board_extract(bytes, file.bytes,
		    "Huawei_Planck", &selected, &selected_bytes);
		if (status != PLANCK_WIFI_OK) {
			printf("PlanckWifi: board-2 Huawei_Planck=%d\n",
			    status);
			IOFreeContiguous(bytes, PLAN_WIFI_W3_BDF_MAX);
			return -1;
		}
	} else {
		selected = bytes;
		selected_bytes = file.bytes;
	}
	*bdf = selected;
	*bdf_bytes = selected_bytes;
	*allocation = bytes;
	printf("PlanckWifi: BDF file=%u selected=%u\n", file.bytes,
	    selected_bytes);
	return 0;
}

static int
planck_w3_prepare_rmtfs(struct planck_wifi_map *maps,
	const struct planck_fat32_fs *fs)
{
	static const char *const names[] = {
		"modemst1",
		"modemst2",
		"fsc",
		"fsg",
	};
	static const char *const paths[] = {
		"EFI/UniXNU/firmware/wcn3990/modemst1",
		"EFI/UniXNU/firmware/wcn3990/modemst2",
		"EFI/UniXNU/firmware/wcn3990/fsc",
		"EFI/UniXNU/firmware/wcn3990/fsg",
	};
	struct planck_owner_state msa_owners = { 1u, 0u };
	struct planck_owner_state rmtfs_owners = { 1u, 0u };
	size_t index;

	if (planck_wifi_map_register(&maps->apcs,
	    PLANCK_WIFI_APSS_SHARED_BASE, PLANCK_WIFI_APSS_SHARED_SIZE,
	    PLAN_WIFI_MMIO_FLAGS) == NULL ||
	    planck_wifi_map_register(&maps->rmtfs,
	    PLANCK_WIFI_RMTFS_BASE, PLANCK_WIFI_RMTFS_SIZE,
	    PLAN_WIFI_WCOMB_FLAGS) == NULL) {
		return -1;
	}
	memset((void *)maps->rmtfs, 0, PLANCK_WIFI_RMTFS_SIZE);
	if (planck_wifi_assign_range(maps, &msa_owners,
	    PLANCK_WIFI_MSA_BASE, PLANCK_WIFI_MSA_SIZE, 0u, 1u, 1) != 0 ||
	    planck_wifi_assign_range(maps, &rmtfs_owners,
	    PLANCK_WIFI_RMTFS_BASE, PLANCK_WIFI_RMTFS_SIZE, 0u, 1u, 1) != 0) {
		return -1;
	}
	planck_wifi_rmtfs_init(&planck_w3.rmtfs, (uint8_t *)maps->rmtfs,
	    PLANCK_WIFI_RMTFS_BASE, PLANCK_WIFI_RMTFS_SIZE);
	for (index = 0u; index < sizeof(names) / sizeof(names[0]);
	    index++) {
		struct planck_w3_efs_reader *reader;
		struct planck_fat32_file file = { 0 };
		uint32_t rounded_bytes;
		int status;

		status = planck_fat32_find(fs, paths[index], &file);
		if (status == PLANCK_WIFI_ABSENT) {
			continue;
		}
		if (status != PLANCK_WIFI_OK || file.bytes == 0u ||
		    file.bytes >
		    UINT32_MAX - PLANCK_WIFI_RMTFS_SECTOR_BYTES + 1u ||
		    planck_w3.efs_reader_count >=
		    PLANCK_WIFI_RMTFS_MAX_FILES) {
			printf("PlanckWifi: RMTFS %s invalid status=%d "
			    "bytes=%u\n", names[index], status, file.bytes);
			return -1;
		}
		rounded_bytes = (file.bytes +
		    PLANCK_WIFI_RMTFS_SECTOR_BYTES - 1u) &
		    ~(PLANCK_WIFI_RMTFS_SECTOR_BYTES - 1u);
		reader =
		    &planck_w3.efs_readers[planck_w3.efs_reader_count];
		memset(reader, 0, sizeof(*reader));
		reader->fs = fs;
		reader->file = file;
		status = planck_wifi_rmtfs_add_reader(&planck_w3.rmtfs,
		    names[index], rounded_bytes,
		    planck_w3_efs_read_sector, reader);
		if (status != PLANCK_WIFI_OK) {
			printf("PlanckWifi: RMTFS %s add=%d\n",
			    names[index], status);
			return -1;
		}
		planck_w3.efs_reader_count++;
		printf("PlanckWifi: RMTFS %s=%u bytes\n", names[index],
		    file.bytes);
	}
	printf("PlanckWifi: RMTFS files=%u\n",
	    (unsigned)planck_w3.rmtfs.file_count);
	printf("PlanckWifi: ownership msa=%08x/%x rmtfs=%08x/%x\n",
	    PLANCK_WIFI_MSA_BASE, PLANCK_WIFI_MSA_SIZE,
	    PLANCK_WIFI_RMTFS_BASE, PLANCK_WIFI_RMTFS_SIZE);
	return 0;
}

static void
planck_w3_wlfw_fail(struct planck_w3_state *state, const char *reason)
{
	if (state->wlfw_failed == 0u) {
		printf("PlanckWifi: WLFW failed phase=%u reason=%s\n",
		    state->phase, reason);
	}
	state->phase = PLAN_W3_FAILED;
	state->wlfw_failed = 1u;
	state->wlfw_errors++;
}

static int
planck_w3_wlfw_send(struct planck_w3_state *state, uint16_t message_id,
	uint16_t transaction, const uint8_t *message, size_t length)
{
	state->wlfw_want_id = message_id;
	state->wlfw_want_transaction = transaction;
	state->response_ready = 0u;
	state->wlfw_wait = 0u;
	state->phase = PLAN_W3_WAIT_RESPONSE;
	if (planck_w3_qrtr_send(state, PLANCK_WIFI_QRTR_TYPE_DATA,
	    PLAN_WIFI_W3_QRTR_PORT_WLFW, state->wlfw_node,
	    state->wlfw_port, message, length) != 0) {
		planck_w3_wlfw_fail(state, "qrtr send");
		return -1;
	}
	state->wlfw_requests++;
	return 0;
}

static int
planck_w3_send_bdf_segment(struct planck_w3_state *state)
{
	uint32_t remaining;
	uint32_t chunk;
	uint16_t transaction;
	size_t length;
	int end;

	if (state->bdf == NULL || state->bdf_bytes == 0u ||
	    state->bdf_offset >= state->bdf_bytes) {
		planck_w3_wlfw_fail(state, "bdf state");
		return -1;
	}
	remaining = state->bdf_bytes - state->bdf_offset;
	chunk = remaining > PLANCK_WIFI_WLFW_MAX_DATA ?
	    PLANCK_WIFI_WLFW_MAX_DATA : remaining;
	end = chunk == remaining;
	transaction = ++state->wlfw_transaction;
	length = planck_wifi_wlfw_bdf_download(state->wlfw_message,
	    sizeof(state->wlfw_message), transaction, state->bdf_bytes,
	    state->bdf_segment, state->bdf + state->bdf_offset, chunk,
	    end);
	if (length == 0u) {
		planck_w3_wlfw_fail(state, "bdf build");
		return -1;
	}
	printf("PlanckWifi: WLFW BDF segment=%u chunk=%u at=%u/%u end=%d\n",
	    state->bdf_segment, chunk, state->bdf_offset,
	    state->bdf_bytes, end);
	state->bdf_offset += chunk;
	state->bdf_segment++;
	return planck_w3_wlfw_send(state,
	    PLANCK_WIFI_WLFW_BDF_DOWNLOAD_REQ, transaction,
	    state->wlfw_message, length);
}

static int
planck_w3_wlfw_begin(struct planck_w3_state *state, uint16_t message_id)
{
	uint16_t transaction = ++state->wlfw_transaction;
	size_t length = 0u;

	switch (message_id) {
	case PLANCK_WIFI_WLFW_IND_REGISTER_REQ:
		length = planck_wifi_wlfw_ind_register(state->wlfw_message,
		    sizeof(state->wlfw_message), transaction,
		    PLANCK_WIFI_WLFW_CLIENT_ID, 1, 1, 0);
		break;
	case PLANCK_WIFI_WLFW_HOST_CAP_REQ:
		length = planck_wifi_wlfw_host_cap(state->wlfw_message,
		    sizeof(state->wlfw_message), transaction, 0u);
		break;
	case PLANCK_WIFI_WLFW_MSA_INFO_REQ:
		length = planck_wifi_wlfw_msa_info(state->wlfw_message,
		    sizeof(state->wlfw_message), transaction,
		    PLANCK_WIFI_MSA_BASE, PLANCK_WIFI_MSA_SIZE);
		break;
	case PLANCK_WIFI_WLFW_MSA_READY_REQ:
		length = planck_wifi_wlfw_msa_ready(state->wlfw_message,
		    sizeof(state->wlfw_message), transaction);
		break;
	case PLANCK_WIFI_WLFW_CAP_REQ:
		{
			struct planck_wifi_qmi_builder builder;

			planck_wifi_qmi_begin(&builder,
			    state->wlfw_message,
			    sizeof(state->wlfw_message),
			    PLANCK_WIFI_QMI_REQUEST, transaction,
			    PLANCK_WIFI_WLFW_CAP_REQ);
			length = planck_wifi_qmi_finish(&builder);
		}
		break;
	case PLANCK_WIFI_WLFW_CAL_REPORT_REQ:
		length = planck_wifi_wlfw_cal_report(state->wlfw_message,
		    sizeof(state->wlfw_message), transaction);
		break;
	case PLANCK_WIFI_WLFW_WLAN_MODE_REQ:
		length = planck_wifi_wlfw_wlan_mode(state->wlfw_message,
		    sizeof(state->wlfw_message), transaction,
		    PLANCK_WIFI_WLFW_MODE_MISSION, 0, 0u);
		break;
	default:
		break;
	}
	if (length == 0u) {
		planck_w3_wlfw_fail(state, "request build");
		return -1;
	}
	return planck_w3_wlfw_send(state, message_id, transaction,
	    state->wlfw_message, length);
}

static int
planck_w3_wlfw_wlan_cfg(struct planck_w3_state *state)
{
	struct planck_wifi_wlan_cfg config;
	uint16_t transaction = ++state->wlfw_transaction;
	size_t length;

	memset(&config, 0, sizeof(config));
	config.target = planck_w3_targets;
	config.target_count = sizeof(planck_w3_targets) /
	    sizeof(planck_w3_targets[0]);
	config.service = planck_w3_services;
	config.service_count = sizeof(planck_w3_services) /
	    sizeof(planck_w3_services[0]);
	config.shadow = planck_w3_shadows;
	config.shadow_count = sizeof(planck_w3_shadows) /
	    sizeof(planck_w3_shadows[0]);
	length = planck_wifi_wlfw_wlan_cfg(state->wlfw_message,
	    sizeof(state->wlfw_message), transaction, &config);
	if (length == 0u) {
		planck_w3_wlfw_fail(state, "wlan cfg build");
		return -1;
	}
	printf("PlanckWifi: WLFW WLAN_CFG ce=%u svc=%u shadow=%u\n",
	    (unsigned)config.target_count,
	    (unsigned)config.service_count,
	    (unsigned)config.shadow_count);
	return planck_w3_wlfw_send(state,
	    PLANCK_WIFI_WLFW_WLAN_CFG_REQ, transaction,
	    state->wlfw_message, length);
}

static int
planck_w3_wlfw_step(struct planck_w3_state *state)
{
	struct planck_wifi_qmi_message message;
	uint16_t remote_error = 0u;
	int status;

	if (state->phase == PLAN_W3_FAILED ||
	    state->phase == PLAN_W3_DONE) {
		return state->phase == PLAN_W3_DONE ? 0 : -1;
	}
	if (state->phase == PLAN_W3_IDLE) {
		if (state->wlfw_known == 0u ||
		    state->glink.channel_up == 0u) {
			return 0;
		}
		printf("PlanckWifi: WLFW server node=%u port=%x\n",
		    state->wlfw_node, state->wlfw_port);
		return planck_w3_wlfw_begin(state,
		    PLANCK_WIFI_WLFW_IND_REGISTER_REQ);
	}
	if (state->phase == PLAN_W3_WAIT_MSA_READY) {
		if (state->msa_ready_indication == 0u) {
			if (++state->wlfw_wait >=
			    PLAN_WIFI_W3_WLFW_TIMEOUT_MS) {
				planck_w3_wlfw_fail(state,
				    "msa ready timeout");
				return -1;
			}
			return 0;
		}
		state->msa_ready_indication = 0u;
		printf("PlanckWifi: WLFW MSA_READY indication\n");
		state->bdf_offset = 0u;
		state->bdf_segment = 0u;
		return planck_w3_send_bdf_segment(state);
	}
	if (state->phase == PLAN_W3_WAIT_FW_READY) {
		if (state->fw_ready_indication == 0u) {
			if (++state->wlfw_wait >=
			    PLAN_WIFI_W3_WLFW_TIMEOUT_MS) {
				planck_w3_wlfw_fail(state,
				    "fw ready timeout");
				return -1;
			}
			return 0;
		}
		state->fw_ready_indication = 0u;
		printf("PlanckWifi: WLFW FW_READY indication\n");
		return planck_w3_wlfw_wlan_cfg(state);
	}
	if (state->phase != PLAN_W3_WAIT_RESPONSE) {
		planck_w3_wlfw_fail(state, "phase");
		return -1;
	}
	if (state->response_ready == 0u) {
		if (++state->wlfw_wait >=
		    PLAN_WIFI_W3_WLFW_TIMEOUT_MS) {
			printf("PlanckWifi: WLFW timeout id=%x txn=%u\n",
			    state->wlfw_want_id,
			    state->wlfw_want_transaction);
			planck_w3_wlfw_fail(state, "response timeout");
			return -1;
		}
		return 0;
	}
	state->response_ready = 0u;
	status = planck_wifi_qmi_parse(state->wlfw_response,
	    state->wlfw_response_length, &message);
	if (status != PLANCK_WIFI_OK) {
		planck_w3_wlfw_fail(state, "response parse");
		return -1;
	}
	status = planck_wifi_qmi_response(&message,
	    state->wlfw_want_transaction, state->wlfw_want_id,
	    &remote_error);
	state->wlfw_responses++;
	printf("PlanckWifi: WLFW response id=%x status=%d error=%u len=%u\n",
	    state->wlfw_want_id, status, remote_error,
	    state->wlfw_response_length);
	if (status != PLANCK_WIFI_OK &&
	    !(state->wlfw_want_id == PLANCK_WIFI_WLFW_HOST_CAP_REQ &&
	    status == PLANCK_WIFI_REMOTE &&
	    remote_error == PLANCK_WIFI_QMI_ERR_NOT_SUPPORTED)) {
		planck_w3_wlfw_fail(state, "remote response");
		return -1;
	}
	if (state->wlfw_want_id ==
	    PLANCK_WIFI_WLFW_HOST_CAP_REQ &&
	    status != PLANCK_WIFI_OK) {
		state->wlfw_host_cap_unsupported = 1u;
	}
	switch (state->wlfw_want_id) {
	case PLANCK_WIFI_WLFW_IND_REGISTER_REQ:
		state->wlfw_registered = 1u;
		return planck_w3_wlfw_begin(state,
		    PLANCK_WIFI_WLFW_HOST_CAP_REQ);
	case PLANCK_WIFI_WLFW_HOST_CAP_REQ:
		return planck_w3_wlfw_begin(state,
		    PLANCK_WIFI_WLFW_MSA_INFO_REQ);
	case PLANCK_WIFI_WLFW_MSA_INFO_REQ:
		{
			struct planck_wifi_wlfw_msa_region regions[16];
			size_t count = 0u;
			size_t index;

			status = planck_wifi_wlfw_parse_msa_info(&message,
			    PLANCK_WIFI_MSA_BASE, PLANCK_WIFI_MSA_SIZE,
			    regions, 16u, &count);
			if (status != PLANCK_WIFI_OK) {
				planck_w3_wlfw_fail(state, "msa parse");
				return -1;
			}
			for (index = 0u; index < count; index++) {
				printf("PlanckWifi: MSA region %u "
				    "%08llx+%x secure=%u\n",
				    (unsigned)index,
				    (unsigned long long)regions[index].address,
				    regions[index].size,
				    regions[index].secure);
			}
		}
		return planck_w3_wlfw_begin(state,
		    PLANCK_WIFI_WLFW_MSA_READY_REQ);
	case PLANCK_WIFI_WLFW_MSA_READY_REQ:
		return planck_w3_wlfw_begin(state,
		    PLANCK_WIFI_WLFW_CAP_REQ);
	case PLANCK_WIFI_WLFW_CAP_REQ:
		{
			struct planck_wifi_capability capability;

			status = planck_wifi_wlfw_parse_cap(&message,
			    &capability);
			if (status != PLANCK_WIFI_OK) {
				planck_w3_wlfw_fail(state, "cap parse");
				return -1;
			}
			printf("PlanckWifi: WLFW chip=%x family=%x "
			    "board=%x soc=%x macs=%u\n",
			    capability.chip_id, capability.chip_family,
			    capability.board_id, capability.soc_id,
			    capability.num_macs);
			state->phase = PLAN_W3_WAIT_MSA_READY;
			state->wlfw_wait = 0u;
			return 0;
		}
	case PLANCK_WIFI_WLFW_BDF_DOWNLOAD_REQ:
		if (state->bdf_offset < state->bdf_bytes) {
			return planck_w3_send_bdf_segment(state);
		}
		printf("PlanckWifi: WLFW BDF complete bytes=%u\n",
		    state->bdf_bytes);
		return planck_w3_wlfw_begin(state,
		    PLANCK_WIFI_WLFW_CAL_REPORT_REQ);
	case PLANCK_WIFI_WLFW_CAL_REPORT_REQ:
		state->phase = PLAN_W3_WAIT_FW_READY;
		state->wlfw_wait = 0u;
		return 0;
	case PLANCK_WIFI_WLFW_WLAN_CFG_REQ:
		return planck_w3_wlfw_begin(state,
		    PLANCK_WIFI_WLFW_WLAN_MODE_REQ);
	case PLANCK_WIFI_WLFW_WLAN_MODE_REQ:
		state->phase = PLAN_W3_DONE;
		printf("PlanckWifi: WLFW mission mode ready\n");
		return 0;
	default:
		planck_w3_wlfw_fail(state, "unexpected response");
		return -1;
	}
}

static void
planck_w3_wlfw_rx(struct planck_w3_state *state, const uint8_t *data,
	size_t length)
{
	struct planck_wifi_qmi_message message;

	if (planck_wifi_qmi_parse(data, length, &message) !=
	    PLANCK_WIFI_OK) {
		state->wlfw_errors++;
		return;
	}
	if (message.type == PLANCK_WIFI_QMI_INDICATION) {
		if (message.message_id ==
		    PLANCK_WIFI_WLFW_MSA_READY_IND) {
			state->msa_ready_indication = 1u;
		} else if (message.message_id ==
		    PLANCK_WIFI_WLFW_FW_READY_IND) {
			state->fw_ready_indication = 1u;
		}
		return;
	}
	if (message.type == PLANCK_WIFI_QMI_RESPONSE &&
	    message.message_id == state->wlfw_want_id &&
	    message.transaction == state->wlfw_want_transaction &&
	    length <= sizeof(state->wlfw_response)) {
		memcpy(state->wlfw_response, data, length);
		state->wlfw_response_length = (uint32_t)length;
		state->response_ready = 1u;
	}
}

static void
planck_w3_glink_data(void *context, const uint8_t *data, size_t length)
{
	struct planck_w3_state *state = context;
	struct planck_wifi_qrtr_header header;
	const uint8_t *payload = NULL;
	size_t payload_length = 0u;
	int status;

	if (state == NULL ||
	    planck_wifi_qrtr_parse(data, length, &header, &payload,
	    &payload_length) != PLANCK_WIFI_OK) {
		return;
	}
	state->qrtr_receive++;
	if (header.type == PLANCK_WIFI_QRTR_TYPE_DATA) {
		if (header.destination_port ==
		    PLAN_WIFI_W3_QRTR_PORT_RMTFS) {
			size_t reply_length = 0u;

			status = planck_wifi_rmtfs_handle(&state->rmtfs,
			    payload, payload_length, state->rmtfs_reply,
			    sizeof(state->rmtfs_reply), &reply_length);
			if (status == PLANCK_WIFI_OK) {
				(void)planck_w3_qrtr_send(state,
				    PLANCK_WIFI_QRTR_TYPE_DATA,
				    PLAN_WIFI_W3_QRTR_PORT_RMTFS,
				    header.source_node, header.source_port,
				    state->rmtfs_reply, reply_length);
			}
		} else if (header.destination_port ==
		    PLAN_WIFI_W3_QRTR_PORT_WLFW) {
			planck_w3_wlfw_rx(state, payload, payload_length);
		}
		return;
	}
	if (header.type == PLANCK_WIFI_QRTR_TYPE_HELLO) {
		uint8_t lookup[PLANCK_WIFI_QRTR_CTRL_SIZE] = { 0 };

		state->modem_node = header.source_node;
		if (state->hello_sent == 0u) {
			if (planck_w3_qrtr_control(state,
			    PLANCK_WIFI_QRTR_TYPE_HELLO, 0u, 0u, 0u, 0u,
			    header.source_node,
			    PLANCK_WIFI_QRTR_PORT_CTRL) == 0) {
				state->hello_sent = 1u;
			}
			(void)planck_w3_announce_rmtfs(state,
			    header.source_node);
			lookup[0] = PLANCK_WIFI_QRTR_TYPE_NEW_LOOKUP;
			lookup[4] = PLANCK_WIFI_WLFW_SERVICE;
			lookup[8] = PLANCK_WIFI_WLFW_VERSION;
			(void)planck_w3_qrtr_send(state,
			    PLANCK_WIFI_QRTR_TYPE_NEW_LOOKUP,
			    PLANCK_WIFI_QRTR_PORT_CTRL,
			    header.source_node,
			    PLANCK_WIFI_QRTR_PORT_CTRL, lookup,
			    sizeof(lookup));
		}
		return;
	}
	if (header.type == PLANCK_WIFI_QRTR_TYPE_NEW_SERVER ||
	    header.type == PLANCK_WIFI_QRTR_TYPE_DEL_SERVER) {
		uint32_t service = 0u;
		uint32_t version = 0u;
		uint32_t instance = 0u;
		uint32_t node = 0u;
		uint32_t port = 0u;
		int up = 0;

		if (planck_wifi_qrtr_parse_server(data, length, &service,
		    &version, &instance, &node, &port, &up) !=
		    PLANCK_WIFI_OK) {
			return;
		}
		if (up != 0) {
			state->qrtr_servers++;
		}
		if (service == PLANCK_WIFI_WLFW_SERVICE && up != 0) {
			state->wlfw_node = node;
			state->wlfw_port = port;
			state->wlfw_known = 1u;
			printf("PlanckWifi: QRTR WLFW node=%u port=%x\n",
			    node, port);
		}
		return;
	}
	if (header.type == PLANCK_WIFI_QRTR_TYPE_NEW_LOOKUP &&
	    payload_length >= PLANCK_WIFI_QRTR_CTRL_SIZE) {
		uint32_t service = (uint32_t)payload[4] |
		    ((uint32_t)payload[5] << 8) |
		    ((uint32_t)payload[6] << 16) |
		    ((uint32_t)payload[7] << 24);

		if (service == PLANCK_WIFI_RMTFS_SERVICE) {
			(void)planck_w3_qrtr_control(state,
			    PLANCK_WIFI_QRTR_TYPE_NEW_SERVER,
			    PLANCK_WIFI_RMTFS_SERVICE, 1u,
			    PLANCK_WIFI_QRTR_LOCAL_NODE,
			    PLAN_WIFI_W3_QRTR_PORT_RMTFS,
			    header.source_node, header.source_port);
		}
	}
}

static int
planck_w3_start_glink(struct planck_w3_state *state)
{
	struct planck_smem_mapping smem_mapping;
	struct planck_smem_reader reader;
	struct planck_smem_layout layout;
	struct planck_smem_item desc;
	struct planck_smem_item tx;
	struct planck_smem_item rx;
	uint32_t elapsed;
	uint32_t index;
	int status;

	smem_mapping.base = state->maps->smem;
	reader.context = &smem_mapping;
	reader.bytes = PLANCK_WIFI_SMEM_SIZE;
	reader.read = planck_wifi_smem_read;
	for (elapsed = 0u;
	    elapsed < PLAN_WIFI_W3_GLINK_WAIT_MS; elapsed++) {
		status = planck_smem_parse_layout(&reader, &layout);
		if (status == PLANCK_WIFI_OK) {
			status = planck_smem_find_item(&reader, &layout,
			    PLANCK_WIFI_SMEM_HOST_MODEM,
			    PLANCK_WIFI_SMEM_HOST_APPS,
			    PLANCK_WIFI_GLINK_ITEM_DESC, &desc);
		}
		if (status == PLANCK_WIFI_OK) {
			status = planck_smem_find_item(&reader, &layout,
			    PLANCK_WIFI_SMEM_HOST_MODEM,
			    PLANCK_WIFI_SMEM_HOST_APPS,
			    PLANCK_WIFI_GLINK_ITEM_TX, &tx);
		}
		if (status == PLANCK_WIFI_OK) {
			status = planck_smem_find_item(&reader, &layout,
			    PLANCK_WIFI_SMEM_HOST_MODEM,
			    PLANCK_WIFI_SMEM_HOST_APPS,
			    PLANCK_WIFI_GLINK_ITEM_RX, &rx);
		}
		if (status == PLANCK_WIFI_OK) {
			break;
		}
		IOSleep(1);
	}
	if (status != PLANCK_WIFI_OK) {
		printf("PlanckWifi: GLINK items absent status=%d\n",
		    status);
		return -1;
	}
	printf("PlanckWifi: GLINK items desc=%x/%u tx=%x/%u rx=%x/%u\n",
	    desc.offset, desc.bytes, tx.offset, tx.bytes,
	    rx.offset, rx.bytes);
	if (desc.bytes < 16u || tx.bytes < 64u || rx.bytes < 64u ||
	    (uint64_t)desc.offset + desc.bytes >
	    PLANCK_WIFI_SMEM_SIZE ||
	    (uint64_t)tx.offset + tx.bytes > PLANCK_WIFI_SMEM_SIZE ||
	    (uint64_t)rx.offset + rx.bytes > PLANCK_WIFI_SMEM_SIZE) {
		printf("PlanckWifi: GLINK items out of range\n");
		return -1;
	}
	state->glink_io.context = state;
	state->glink_io.read32 = planck_w3_glink_read32;
	state->glink_io.write32 = planck_w3_glink_write32;
	state->glink_io.barrier = planck_w3_glink_barrier;
	state->glink_io.kick = planck_w3_glink_kick;
	for (index = 0u; index < PLAN_WIFI_W3_LOCAL_INTENTS;
	    index++) {
		state->intent_pointers[index] = state->intents[index];
		state->intent_sizes[index] =
		    PLAN_WIFI_W3_LOCAL_INTENT_BYTES;
	}
	status = planck_wifi_glink_init(&state->glink,
	    &state->glink_io, desc.offset, tx.offset, tx.bytes,
	    rx.offset, rx.bytes);
	if (status == PLANCK_WIFI_OK) {
		status = planck_wifi_glink_config_intents(&state->glink,
		    state->intent_pointers, state->intent_sizes,
		    PLAN_WIFI_W3_LOCAL_INTENTS);
	}
	if (status != PLANCK_WIFI_OK) {
		printf("PlanckWifi: GLINK init=%d\n", status);
		return -1;
	}
	state->glink.reserved = PLAN_WIFI_W3_LOCAL_RESERVED;
	state->glink.data_callback = planck_w3_glink_data;
	state->glink.data_context = state;
	status = planck_wifi_glink_start(&state->glink);
	printf("PlanckWifi: GLINK start=%d tx=%u rx=%u\n", status,
	    tx.bytes, rx.bytes);
	return status == PLANCK_WIFI_OK ? 0 : -1;
}

static int planck_w4_start(struct planck_w3_state *w3);
static void planck_w4_step(void);
static void planck_w4_fail(struct planck_w4_state *w4,
	const char *reason);
static void planck_w4_cleanup(struct planck_w4_state *w4);

static int
planck_wifi_w3_run(struct planck_wifi_map *maps,
	const struct planck_fat32_fs *fs, uint32_t mode)
{
	struct planck_w3_state *state = &planck_w3;
	void *bdf_allocation = NULL;
	uint32_t loop;
	uint32_t loop_limit = PLAN_WIFI_W3_MAX_LOOP;
	uint32_t service_tail = 0u;
	int status;

	memset(state, 0, sizeof(*state));
	state->maps = maps;
	if (planck_w3_load_bdf(fs, &state->bdf, &state->bdf_bytes,
	    &bdf_allocation) != 0) {
		printf("PlanckWifi: W3 requires bdwlan.bin or "
		    "board-2.bin with Huawei_Planck\n");
		return -1;
	}
	if (planck_w3_prepare_rmtfs(maps, fs) != 0 ||
	    planck_w3_start_glink(state) != 0) {
		IOFreeContiguous(bdf_allocation, PLAN_WIFI_W3_BDF_MAX);
		return -1;
	}
	if (mode >= 4u) {
		loop_limit += PLAN_WIFI_W4_MAX_LOOP_MS;
	}
	for (loop = 0u; loop < loop_limit; loop++) {
		status = planck_wifi_glink_poll(&state->glink);
		if (status != PLANCK_WIFI_OK &&
		    status != PLANCK_WIFI_AGAIN) {
			printf("PlanckWifi: GLINK poll=%d cmd=%u errors=%u\n",
			    status, state->glink.last_command,
			    state->glink.rx_errors);
			break;
		}
		planck_w3_glink_retry(state);
		status = planck_w3_wlfw_step(state);
		if (state->phase == PLAN_W3_FAILED || status != 0) {
			break;
		}
		if (state->phase == PLAN_W3_DONE) {
			if (mode >= 4u) {
				if (planck_w4.started == 0u) {
					(void)planck_w4_start(state);
				}
				if (planck_w4.started != 0u) {
					planck_w4_step();
				}
				if (planck_w4.done != 0u ||
				    planck_w4.failed != 0u) {
					break;
				}
			} else {
				if (++service_tail >=
				    PLAN_WIFI_W3_SERVICE_TAIL_MS) {
					break;
				}
			}
		}
		IOSleep(1);
	}
	if (mode >= 4u && planck_w4.started != 0u &&
	    planck_w4.done == 0u && planck_w4.failed == 0u) {
		planck_w4_fail(&planck_w4, "loop-exit");
	}
	printf("PlanckWifi: W3 summary phase=%u glink=%u rcid=%u "
	    "features=%x rx=%u tx=%u qrtr=%u/%u servers=%u "
	    "rmtfs=%u/%u wlfw=%u/%u/%u\n",
	    state->phase, state->glink.channel_up, state->glink.rcid,
	    state->glink.features, state->glink.rx_messages,
	    state->glink.tx_messages, state->qrtr_receive,
	    state->qrtr_transmit, state->qrtr_servers,
	    state->rmtfs.requests, state->rmtfs.errors,
	    state->wlfw_requests, state->wlfw_responses,
	    state->wlfw_errors);
	if (planck_w4.started != 0u) {
		planck_w4_cleanup(&planck_w4);
	}
	IOFreeContiguous(bdf_allocation, PLAN_WIFI_W3_BDF_MAX);
	if (state->phase != PLAN_W3_DONE ||
	    state->glink.channel_up == 0u ||
	    state->glink.failed != 0u) {
		return -1;
	}
	if (mode >= 4u) {
		return planck_w4.done != 0u && planck_w4.failed == 0u ?
		    0 : -1;
	}
	return 0;
}

static uint64_t
planck_w4_now_ms(void)
{
	uint64_t abstime = 0u;
	uint64_t nanoseconds = 0u;

	clock_get_uptime(&abstime);
	absolutetime_to_nanoseconds(abstime, &nanoseconds);
	return nanoseconds / 1000000u;
}

static void
planck_w4_barrier(void)
{
#if defined(__arm64__) || defined(__aarch64__)
	__asm__ volatile("dsb sy" ::: "memory");
#else
	__asm__ volatile("" ::: "memory");
#endif
}

static uint64_t
planck_w4_read64(uintptr_t base, uint32_t offset)
{
	uint64_t low = planck_mmio_read32(base, offset);
	uint64_t high = planck_mmio_read32(base, offset + 4u);

	return low | (high << 32);
}

static void
planck_w4_write64(uintptr_t base, uint32_t offset, uint64_t value)
{
	planck_mmio_write32(base, offset, (uint32_t)value);
	planck_mmio_write32(base, offset + 4u, (uint32_t)(value >> 32));
}

static void
planck_w4_smmu_report_faults(struct planck_w4_state *w4, uint32_t *gfsr,
	uint32_t *gfsynr0, uint32_t *fsr, uint64_t *far, uint32_t *fsynr)
{
	uintptr_t smmu = w4->smmu;

	*gfsr = 0u;
	*gfsynr0 = 0u;
	*fsr = 0u;
	*far = 0u;
	*fsynr = 0u;
	if (smmu == 0u) {
		return;
	}
	*gfsr = planck_mmio_read32(smmu, PLANCK_WIFI_SMMU_REG_GFSR);
	*gfsynr0 =
	    planck_mmio_read32(smmu, PLANCK_WIFI_SMMU_REG_GFSYNR0);
	if (w4->cb_base != 0u) {
		*fsr = planck_mmio_read32(smmu,
		    w4->cb_base + PLANCK_WIFI_SMMU_CB_FSR);
		*far = planck_w4_read64(smmu,
		    w4->cb_base + PLANCK_WIFI_SMMU_CB_FAR);
		*fsynr = planck_mmio_read32(smmu,
		    w4->cb_base + PLANCK_WIFI_SMMU_CB_FSYNR0);
	}
}

static void
planck_w4_smmu_disable(struct planck_w4_state *w4)
{
	uintptr_t smmu = w4->smmu;

	if (smmu == 0u || w4->smmu_active == 0u) {
		return;
	}
	planck_mmio_write32(smmu,
	    w4->cb_base + PLANCK_WIFI_SMMU_CB_SCTLR, 0u);
	planck_mmio_write32(smmu,
	    w4->gr1_offset + PLANCK_WIFI_SMMU_GR1_CBAR(w4->cb_index),
	    w4->orig_cbar);
	planck_mmio_write32(smmu,
	    w4->gr1_offset + PLANCK_WIFI_SMMU_GR1_CBA2R(w4->cb_index),
	    w4->orig_cba2r);
	planck_mmio_write32(smmu,
	    PLANCK_WIFI_SMMU_REG_S2CR(w4->smr_index), w4->orig_s2cr);
	planck_mmio_write32(smmu,
	    PLANCK_WIFI_SMMU_REG_SMR(w4->smr_index), w4->orig_smr);
	planck_mmio_write32(smmu,
	    w4->cb_base + PLANCK_WIFI_SMMU_CB_S1_TLBIASID,
	    w4->cb_index);
	planck_mmio_write32(smmu,
	    w4->cb_base + PLANCK_WIFI_SMMU_CB_TLBSYNC, 0u);
	planck_w4_barrier();
	w4->smmu_active = 0u;
}

static int
planck_w4_smmu_setup(struct planck_w4_state *w4)
{
	struct planck_wifi_smmu_scan scan;
	struct planck_wifi_smmu_config config;
	uint64_t l3_pa[PLANCK_WIFI_SMMU_L3_PAGES];
	uintptr_t smmu;
	uint32_t scr0;
	uint32_t id0;
	uint32_t id1;
	uint32_t id2;
	uint32_t gfsr;
	uint32_t gfsynr0;
	uint32_t cbar;
	uint32_t sctlr;
	uint32_t stale;
	uint32_t index;
	int status;

	if (planck_wifi_map_register(&w4->smmu,
	    PLANCK_WIFI_APPS_SMMU_BASE, PLANCK_WIFI_APPS_SMMU_SIZE,
	    PLAN_WIFI_MMIO_FLAGS) == NULL) {
		printf("PlanckWifi: W4 SMMU map failed\n");
		return 0;
	}
	smmu = w4->smmu;
	scr0 = planck_mmio_read32(smmu, PLANCK_WIFI_SMMU_REG_SCR0);
	id0 = planck_mmio_read32(smmu, PLANCK_WIFI_SMMU_REG_ID0);
	id1 = planck_mmio_read32(smmu, PLANCK_WIFI_SMMU_REG_ID1);
	id2 = planck_mmio_read32(smmu, PLANCK_WIFI_SMMU_REG_ID2);
	gfsr = planck_mmio_read32(smmu, PLANCK_WIFI_SMMU_REG_GFSR);
	gfsynr0 =
	    planck_mmio_read32(smmu, PLANCK_WIFI_SMMU_REG_GFSYNR0);
	printf("PlanckWifi: W4 SMMU scr0=%08x id0=%08x id1=%08x "
	    "id2=%08x gfsr=%08x gfsynr0=%08x\n",
	    scr0, id0, id1, id2, gfsr, gfsynr0);
	status = planck_wifi_smmu_scan_init(&scan, scr0, id0, id1, id2);
	if (status != PLANCK_WIFI_OK || scan.layout_valid == 0u) {
		printf("PlanckWifi: W4 SMMU layout=%d/%u\n",
		    status, scan.layout_valid);
		return 0;
	}
	for (index = 0u; index < scan.nsmrg; index++) {
		uint32_t smr = planck_mmio_read32(smmu,
		    PLANCK_WIFI_SMMU_REG_SMR(index));
		uint32_t s2cr = planck_mmio_read32(smmu,
		    PLANCK_WIFI_SMMU_REG_S2CR(index));

		planck_wifi_smmu_scan_smr(&scan, index, smr, s2cr);
	}
	for (index = 0u; index < scan.numcb; index++) {
		uint32_t cb_base =
		    planck_wifi_smmu_scan_cb_base(&scan, index);
		uint32_t cb_cbar = planck_mmio_read32(smmu,
		    scan.gr1_offset + PLANCK_WIFI_SMMU_GR1_CBAR(index));
		uint32_t cb_cba2r = planck_mmio_read32(smmu,
		    scan.gr1_offset +
		    PLANCK_WIFI_SMMU_GR1_CBA2R(index));
		uint32_t cb_sctlr = planck_mmio_read32(smmu,
		    cb_base + PLANCK_WIFI_SMMU_CB_SCTLR);

		planck_wifi_smmu_scan_cb(&scan, index, cb_cbar,
		    cb_cba2r, cb_sctlr);
	}
	planck_wifi_smmu_scan_finish(&scan);
	printf("PlanckWifi: W4 SMMU scan valid=%u matches=%u "
	    "free-smr=%d free-cb=%d cbs=%u gr1=%x\n",
	    scan.valid_smrs, scan.matching_smrs, (int)scan.free_smr,
	    (int)scan.free_cb, scan.cb_scanned, scan.gr1_offset);
	if (scan.matching_smrs != 0u || scan.free_smr < 0 ||
	    scan.free_cb < 0) {
		return 0;
	}
	w4->gr1_offset = scan.gr1_offset;
	w4->smr_index = (uint32_t)scan.free_smr;
	w4->cb_index = (uint32_t)scan.free_cb;
	w4->cb_base =
	    planck_wifi_smmu_scan_cb_base(&scan, w4->cb_index);
	w4->orig_smr = planck_mmio_read32(smmu,
	    PLANCK_WIFI_SMMU_REG_SMR(w4->smr_index));
	w4->orig_s2cr = planck_mmio_read32(smmu,
	    PLANCK_WIFI_SMMU_REG_S2CR(w4->smr_index));
	w4->orig_cbar = planck_mmio_read32(smmu,
	    w4->gr1_offset + PLANCK_WIFI_SMMU_GR1_CBAR(w4->cb_index));
	w4->orig_cba2r = planck_mmio_read32(smmu,
	    w4->gr1_offset +
	    PLANCK_WIFI_SMMU_GR1_CBA2R(w4->cb_index));
	if (planck_wifi_allocate_contiguous(PLAN_WIFI_W4_TABLES_ALLOC,
	    (void **)&w4->tables_alloc, &w4->tables_pa) != 0) {
		printf("PlanckWifi: W4 SMMU tables alloc failed\n");
		return 0;
	}
	w4->tables = (struct planck_wifi_smmu_tables *)(void *)
	    w4->tables_alloc;
	l3_pa[0] = w4->tables_pa + 2u * 4096u;
	l3_pa[1] = w4->tables_pa + 3u * 4096u;
	l3_pa[2] = w4->tables_pa + 4u * 4096u;
	l3_pa[3] = w4->tables_pa + 5u * 4096u;
	status = planck_wifi_smmu_init(w4->tables, w4->tables_pa,
	    w4->tables_pa + 4096u, l3_pa);
	if (status != PLANCK_WIFI_OK) {
		printf("PlanckWifi: W4 SMMU tables init=%d\n", status);
		return 0;
	}
	if (planck_wifi_allocate_contiguous(
	    PLANCK_WIFI_SMMU_DMA_MAX_BYTES, (void **)&w4->pool_alloc,
	    &w4->pool_pa) != 0) {
		printf("PlanckWifi: W4 SMMU pool alloc failed\n");
		return 0;
	}
	if (planck_wifi_map_register(&w4->pool_map, w4->pool_pa,
	    PLANCK_WIFI_SMMU_DMA_MAX_BYTES,
	    PLAN_WIFI_W4_POOL_FLAGS) == NULL) {
		printf("PlanckWifi: W4 SMMU pool map failed\n");
		return 0;
	}
	w4->pool = (uint8_t *)w4->pool_map;
	status = planck_wifi_smmu_map(w4->tables,
	    PLANCK_WIFI_SMMU_IOVA_BASE, w4->pool_pa,
	    PLANCK_WIFI_SMMU_DMA_MAX_BYTES,
	    PLANCK_WIFI_SMMU_DEFAULT_ATTR);
	if (status != PLANCK_WIFI_OK) {
		printf("PlanckWifi: W4 SMMU map=%d\n", status);
		return 0;
	}
	status = planck_wifi_smmu_config_build(&config, w4->smr_index,
	    w4->cb_index, w4->tables_pa);
	if (status != PLANCK_WIFI_OK) {
		printf("PlanckWifi: W4 SMMU config=%d\n", status);
		return 0;
	}
	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)w4->tables_alloc,
	    PLAN_WIFI_W4_TABLE_FLUSH_BYTES);
	planck_w4_barrier();
	stale = planck_mmio_read32(smmu, PLANCK_WIFI_SMMU_REG_GFSR);
	if (stale != 0u) {
		planck_mmio_write32(smmu, PLANCK_WIFI_SMMU_REG_GFSR,
		    stale);
	}
	stale = planck_mmio_read32(smmu,
	    w4->cb_base + PLANCK_WIFI_SMMU_CB_FSR);
	if (stale != 0u) {
		planck_mmio_write32(smmu,
		    w4->cb_base + PLANCK_WIFI_SMMU_CB_FSR, stale);
	}
	w4->smmu_active = 1u;
	planck_mmio_write32(smmu,
	    w4->cb_base + PLANCK_WIFI_SMMU_CB_SCTLR, 0u);
	planck_mmio_write32(smmu,
	    w4->gr1_offset + PLANCK_WIFI_SMMU_GR1_CBA2R(w4->cb_index),
	    config.cba2r);
	planck_mmio_write32(smmu,
	    w4->gr1_offset + PLANCK_WIFI_SMMU_GR1_CBAR(w4->cb_index),
	    config.cbar);
	planck_mmio_write32(smmu,
	    w4->cb_base + PLANCK_WIFI_SMMU_CB_TCR2, config.tcr2);
	planck_mmio_write32(smmu,
	    w4->cb_base + PLANCK_WIFI_SMMU_CB_TCR, config.tcr);
	planck_mmio_write32(smmu,
	    w4->cb_base + PLANCK_WIFI_SMMU_CB_TTBR0,
	    (uint32_t)config.ttbr0);
	planck_mmio_write32(smmu,
	    w4->cb_base + PLANCK_WIFI_SMMU_CB_TTBR0 + 4u,
	    (uint32_t)(config.ttbr0 >> 32));
	planck_w4_write64(smmu,
	    w4->cb_base + PLANCK_WIFI_SMMU_CB_TTBR1, 0u);
	planck_mmio_write32(smmu,
	    w4->cb_base + PLANCK_WIFI_SMMU_CB_MAIR0, config.mair0);
	planck_mmio_write32(smmu,
	    w4->cb_base + PLANCK_WIFI_SMMU_CB_MAIR1, config.mair1);
	planck_mmio_write32(smmu,
	    PLANCK_WIFI_SMMU_REG_S2CR(w4->smr_index), config.s2cr);
	planck_mmio_write32(smmu,
	    PLANCK_WIFI_SMMU_REG_SMR(w4->smr_index), config.smr);
	planck_mmio_write32(smmu,
	    w4->cb_base + PLANCK_WIFI_SMMU_CB_SCTLR, config.sctlr);
	planck_w4_barrier();
	planck_mmio_write32(smmu,
	    w4->cb_base + PLANCK_WIFI_SMMU_CB_S1_TLBIASID,
	    w4->cb_index);
	planck_mmio_write32(smmu,
	    w4->cb_base + PLANCK_WIFI_SMMU_CB_TLBSYNC, 0u);
	for (index = 0u; index < 1000u; index++) {
		if ((planck_mmio_read32(smmu,
		    w4->cb_base + PLANCK_WIFI_SMMU_CB_TLBSTATUS) & 1u) ==
		    0u) {
			break;
		}
	}
	cbar = planck_mmio_read32(smmu,
	    w4->gr1_offset + PLANCK_WIFI_SMMU_GR1_CBAR(w4->cb_index));
	sctlr = planck_mmio_read32(smmu,
	    w4->cb_base + PLANCK_WIFI_SMMU_CB_SCTLR);
	if (cbar != config.cbar || sctlr != config.sctlr ||
	    planck_mmio_read32(smmu,
	    PLANCK_WIFI_SMMU_REG_SMR(w4->smr_index)) != config.smr ||
	    planck_mmio_read32(smmu,
	    PLANCK_WIFI_SMMU_REG_S2CR(w4->smr_index)) != config.s2cr) {
		printf("PlanckWifi: W4 SMMU readback cbar=%08x sctlr=%08x "
		    "smr=%08x s2cr=%08x\n", cbar, sctlr,
		    planck_mmio_read32(smmu,
		    PLANCK_WIFI_SMMU_REG_SMR(w4->smr_index)),
		    planck_mmio_read32(smmu,
		    PLANCK_WIFI_SMMU_REG_S2CR(w4->smr_index)));
		return 0;
	}
	printf("PlanckWifi: W4 SMMU smr=%u cb=%u cbar=%08x cba2r=%08x "
	    "tcr=%08x tcr2=%08x ttbr0=%08x%08x smr=%08x s2cr=%08x "
	    "sctlr=%08x pool=%llx/%x tlb=%u\n",
	    w4->smr_index, w4->cb_index, config.cbar, config.cba2r,
	    config.tcr, config.tcr2, (uint32_t)(config.ttbr0 >> 32),
	    (uint32_t)config.ttbr0, config.smr, config.s2cr,
	    config.sctlr, (unsigned long long)w4->pool_pa,
	    PLANCK_WIFI_SMMU_DMA_MAX_BYTES, index);
	return 1;
}

static inline uint32_t
planck_w4_ce_read(struct planck_w4_state *w4, unsigned int id,
	uint32_t reg)
{
	return planck_mmio_read32((uintptr_t)w4->regs,
	    id * PLANCK_WIFI_CE_STRIDE + reg);
}

static inline void
planck_w4_ce_write(struct planck_w4_state *w4, unsigned int id,
	uint32_t reg, uint32_t value)
{
	planck_mmio_write32((uintptr_t)w4->regs,
	    id * PLANCK_WIFI_CE_STRIDE + reg, value);
}

static uint32_t
planck_w4_ce_src_read(struct planck_w4_state *w4, unsigned int id)
{
	const struct planck_wifi_ce_host_cfg *cfg =
	    &planck_wifi_ce_host_cfg[id];

	if ((cfg->flags & PLANCK_WIFI_CE_ATTR_DIS_INTR) != 0u) {
		return w4->rri[id] & 0xffffu;
	}
	return planck_w4_ce_read(w4, id,
	    PLANCK_WIFI_CE_REG_SRC_READ);
}

static uint32_t
planck_w4_ce_dst_read(struct planck_w4_state *w4, unsigned int id)
{
	const struct planck_wifi_ce_host_cfg *cfg =
	    &planck_wifi_ce_host_cfg[id];

	if ((cfg->flags & PLANCK_WIFI_CE_ATTR_DIS_INTR) != 0u) {
		return (w4->rri[id] >> 16) & 0xffffu;
	}
	return planck_w4_ce_read(w4, id,
	    PLANCK_WIFI_CE_REG_DST_READ);
}

static uint32_t
planck_w4_ce_shadow_offset(unsigned int id)
{
	switch (id) {
	case 0u:
		return PLANCK_WIFI_CE_SHADOW_SEND_0;
	case 3u:
		return PLANCK_WIFI_CE_SHADOW_SEND_3;
	case 4u:
		return PLANCK_WIFI_CE_SHADOW_SEND_4;
	case 5u:
		return PLANCK_WIFI_CE_SHADOW_SEND_5;
	case 7u:
		return PLANCK_WIFI_CE_SHADOW_SEND_7;
	default:
		return 0xffffffffu;
	}
}

static void
planck_w4_ce_rx_post(struct planck_w4_state *w4, unsigned int id)
{
	const struct planck_wifi_ce_host_cfg *cfg =
	    &planck_wifi_ce_host_cfg[id];
	struct planck_w4_ring *dst = &w4->dst[id];
	uint32_t free_slots;
	uint8_t desc[PLANCK_WIFI_CE_DESC_BYTES];

	if (dst->n == 0u || dst->buf == NULL) {
		return;
	}
	free_slots = ((dst->sw - 1u) - dst->write) & dst->mask;
	while (free_slots != 0u) {
		uint32_t address = dst->buf_iova +
		    dst->write * cfg->src_max;

		planck_wifi_ce_desc_build(desc, address, 0u, 0u, 0);
		memcpy(dst->desc +
		    (size_t)dst->write * PLANCK_WIFI_CE_DESC_BYTES,
		    desc, PLANCK_WIFI_CE_DESC_BYTES);
		dst->write = (dst->write + 1u) & dst->mask;
		planck_w4_barrier();
		planck_w4_ce_write(w4, id,
		    PLANCK_WIFI_CE_REG_DST_WRITE, dst->write);
		free_slots--;
	}
}

static int
planck_w4_ce_send(struct planck_w4_state *w4, unsigned int id,
	const uint8_t *data, uint32_t bytes, uint32_t transfer_id)
{
	const struct planck_wifi_ce_host_cfg *cfg;
	struct planck_w4_ring *src;
	uint32_t sw;
	uint32_t shadow;
	uint32_t address;
	uint8_t desc[PLANCK_WIFI_CE_DESC_BYTES];

	if (id >= PLAN_WIFI_W4_CE_COUNT || w4->ce_up == 0u ||
	    data == NULL) {
		return -1;
	}
	cfg = &planck_wifi_ce_host_cfg[id];
	src = &w4->src[id];
	if (src->n == 0u || src->buf == NULL || bytes > cfg->src_max) {
		return -1;
	}
	sw = w4->rri[id] & 0xffffu;
	if ((((sw - 1u) - src->write) & src->mask) == 0u) {
		return -2;
	}
	shadow = planck_w4_ce_shadow_offset(id);
	if (shadow == 0xffffffffu) {
		return -1;
	}
	address = src->buf_iova + src->write * cfg->src_max;
	memcpy(src->buf + (size_t)src->write * cfg->src_max,
	    data, bytes);
	planck_wifi_ce_desc_build(desc, address, (uint16_t)bytes,
	    (uint16_t)((transfer_id << 4) & 0xfff0u), 0);
	memcpy(src->desc +
	    (size_t)src->write * PLANCK_WIFI_CE_DESC_BYTES,
	    desc, PLANCK_WIFI_CE_DESC_BYTES);
	src->write = (src->write + 1u) & src->mask;
	planck_w4_barrier();
	planck_mmio_write32((uintptr_t)w4->shadow, shadow,
	    src->write);
	w4->ce_tx[id]++;
	return 0;
}

static uint8_t *
planck_w4_alloc(struct planck_w4_state *w4, uint32_t bytes,
	uint32_t *iova)
{
	uint32_t at = (w4->used + 63u) & ~63u;

	if (bytes == 0u ||
	    at > PLANCK_WIFI_SMMU_DMA_MAX_BYTES ||
	    bytes > PLANCK_WIFI_SMMU_DMA_MAX_BYTES - at) {
		return NULL;
	}
	w4->used = at + bytes;
	if (iova != NULL) {
		*iova = PLANCK_WIFI_SMMU_IOVA_BASE + at;
	}
	return w4->pool + at;
}

static void
planck_w4_htc_rx(struct planck_w4_state *w4, unsigned int pipe,
	const uint8_t *data, uint32_t bytes);

static void
planck_w4_ce_service(struct planck_w4_state *w4, unsigned int id)
{
	const struct planck_wifi_ce_host_cfg *cfg =
	    &planck_wifi_ce_host_cfg[id];
	struct planck_w4_ring *dst = &w4->dst[id];
	struct planck_w4_ring *src = &w4->src[id];

	planck_w4_ce_write(w4, id, PLANCK_WIFI_CE_REG_STATUS, 0x1fu);
	if ((cfg->callback & 2u) != 0u) {
		for (;;) {
			uint8_t *desc = dst->desc +
			    (size_t)dst->sw * PLANCK_WIFI_CE_DESC_BYTES;
			uint16_t length = (uint16_t)(
			    desc[8] | ((uint16_t)desc[9] << 8));
			const uint8_t *payload;

			if (length == 0u) {
				break;
			}
			desc[8] = 0u;
			desc[9] = 0u;
			payload = dst->buf +
			    (size_t)dst->sw * cfg->src_max;
			dst->sw = (dst->sw + 1u) & dst->mask;
			w4->ce_rx[id]++;
			if (length > cfg->src_max) {
				w4->ce_bad++;
				continue;
			}
			planck_w4_htc_rx(w4, id, payload, length);
		}
		planck_w4_ce_rx_post(w4, id);
	}
	if ((cfg->callback & 1u) != 0u) {
		for (;;) {
			if (src->hw == src->sw) {
				uint32_t current =
				    planck_w4_ce_src_read(w4, id);

				if (current == 0xffffffffu) {
					break;
				}
				src->hw = current & src->mask;
			}
			if ((planck_w4_ce_src_read(w4, id) & src->mask) ==
			    src->sw) {
				break;
			}
			src->desc[PLANCK_WIFI_CE_DESC_BYTES * src->sw +
			    8u] = 0u;
			src->desc[PLANCK_WIFI_CE_DESC_BYTES * src->sw +
			    9u] = 0u;
			src->sw = (src->sw + 1u) & src->mask;
			w4->ce_done[id]++;
		}
	}
}

static void
planck_w4_ce_poll(struct planck_w4_state *w4)
{
	unsigned int id;

	if (w4->ce_up == 0u) {
		return;
	}
	w4->ce_polls++;
	for (id = 0u; id < PLAN_WIFI_W4_CE_COUNT; id++) {
		planck_w4_ce_service(w4, id);
	}
}

static int
planck_w4_ce_power_up(struct planck_w4_state *w4)
{
	unsigned int id;

	if (planck_wifi_map_register(&w4->regs_map,
	    PLAN_WIFI_W4_CE_MAP_BASE, PLAN_WIFI_W4_CE_MAP_BYTES,
	    PLAN_WIFI_MMIO_FLAGS) == NULL ||
	    planck_wifi_map_register(&w4->shadow_map,
	    PLAN_WIFI_W4_SHADOW_MAP_BASE, PLAN_WIFI_W4_SHADOW_MAP_BYTES,
	    PLAN_WIFI_MMIO_FLAGS) == NULL) {
		printf("PlanckWifi: W4 CE map failed\n");
		return -2;
	}
	w4->regs = (uint8_t *)w4->regs_map;
	w4->shadow = (uint8_t *)w4->shadow_map;
	w4->used = 0u;
	memset(w4->pool, 0, PLANCK_WIFI_SMMU_DMA_MAX_BYTES);
	planck_w4_barrier();
	w4->rri = (volatile uint32_t *)(void *)planck_w4_alloc(w4,
	    PLAN_WIFI_W4_CE_COUNT * 4u, &w4->rri_iova);
	if (w4->rri == NULL) {
		return -3;
	}
	for (id = 0u; id < PLAN_WIFI_W4_CE_COUNT; id++) {
		const struct planck_wifi_ce_host_cfg *cfg =
		    &planck_wifi_ce_host_cfg[id];
		struct planck_w4_ring *src = &w4->src[id];
		struct planck_w4_ring *dst = &w4->dst[id];

		memset(src, 0, sizeof(*src));
		memset(dst, 0, sizeof(*dst));
		if (cfg->src_n != 0u) {
			src->n = cfg->src_n;
			src->desc = planck_w4_alloc(w4,
			    PLANCK_WIFI_CE_DESC_BYTES * src->n,
			    &src->desc_iova);
			if ((cfg->callback & 1u) != 0u) {
				src->buf = planck_w4_alloc(w4,
				    src->n * cfg->src_max,
				    &src->buf_iova);
			}
		}
		if (cfg->dst_n != 0u) {
			dst->n = cfg->dst_n;
			dst->desc = planck_w4_alloc(w4,
			    PLANCK_WIFI_CE_DESC_BYTES * dst->n,
			    &dst->desc_iova);
			if (cfg->src_max != 0u) {
				dst->buf = planck_w4_alloc(w4,
				    dst->n * cfg->src_max,
				    &dst->buf_iova);
			}
		}
		if ((src->n != 0u && src->desc == NULL) ||
		    (dst->n != 0u && (dst->desc == NULL ||
		    (cfg->src_max != 0u && dst->buf == NULL))) ||
		    (src->n != 0u && (cfg->callback & 1u) != 0u &&
		    src->buf == NULL)) {
			printf("PlanckWifi: W4 CE alloc id=%u used=%u\n",
			    id, w4->used);
			return -3;
		}
		src->mask = src->n != 0u ? src->n - 1u : 0u;
		dst->mask = dst->n != 0u ? dst->n - 1u : 0u;
	}
	planck_w4_barrier();
	planck_mmio_write32((uintptr_t)w4->regs,
	    PLAN_WIFI_W4_CE_WRAPPER_OFFSET +
	    PLANCK_WIFI_CE_WRAPPER_RRI_LOW, w4->rri_iova);
	planck_mmio_write32((uintptr_t)w4->regs,
	    PLAN_WIFI_W4_CE_WRAPPER_OFFSET +
	    PLANCK_WIFI_CE_WRAPPER_RRI_HIGH, 0u);
	for (id = 0u; id < PLAN_WIFI_W4_CE_COUNT; id++) {
		uint32_t ctrl1 = planck_w4_ce_read(w4, id,
		    PLANCK_WIFI_CE_REG_CTRL1);

		planck_w4_ce_write(w4, id,
		    PLANCK_WIFI_CE_REG_CTRL1,
		    ctrl1 | PLANCK_WIFI_CE_CTRL1_RESET);
	}
	for (id = 0u; id < PLAN_WIFI_W4_CE_COUNT; id++) {
		const struct planck_wifi_ce_host_cfg *cfg =
		    &planck_wifi_ce_host_cfg[id];
		struct planck_w4_ring *src = &w4->src[id];
		struct planck_w4_ring *dst = &w4->dst[id];

		if (src->n != 0u) {
			uint32_t ctrl1;

			src->sw = planck_w4_ce_src_read(w4, id) &
			    src->mask;
			src->hw = src->sw;
			src->write = planck_w4_ce_read(w4, id,
			    PLANCK_WIFI_CE_REG_SRC_WRITE) & src->mask;
			planck_w4_ce_write(w4, id,
			    PLANCK_WIFI_CE_REG_SRC_BASE_LOW,
			    src->desc_iova);
			planck_w4_ce_write(w4, id,
			    PLANCK_WIFI_CE_REG_SRC_BASE_HIGH, 0u);
			planck_w4_ce_write(w4, id,
			    PLANCK_WIFI_CE_REG_SRC_SIZE, src->n);
			ctrl1 = planck_w4_ce_read(w4, id,
			    PLANCK_WIFI_CE_REG_CTRL1);
			planck_w4_ce_write(w4, id,
			    PLANCK_WIFI_CE_REG_CTRL1,
			    (ctrl1 & ~0xffffu) |
			    (cfg->src_max & 0xffffu));
			ctrl1 = planck_w4_ce_read(w4, id,
			    PLANCK_WIFI_CE_REG_CTRL1);
			planck_w4_ce_write(w4, id,
			    PLANCK_WIFI_CE_REG_CTRL1,
			    ctrl1 & ~PLANCK_WIFI_CE_CTRL1_SRC_RING);
			ctrl1 = planck_w4_ce_read(w4, id,
			    PLANCK_WIFI_CE_REG_SRC_WM);
			planck_w4_ce_write(w4, id,
			    PLANCK_WIFI_CE_REG_SRC_WM,
			    ctrl1 & ~0xffff0000u);
			ctrl1 = planck_w4_ce_read(w4, id,
			    PLANCK_WIFI_CE_REG_SRC_WM);
			planck_w4_ce_write(w4, id,
			    PLANCK_WIFI_CE_REG_SRC_WM,
			    (ctrl1 & ~0xffffu) |
			    (src->n & 0xffffu));
		}
		if (dst->n != 0u) {
			uint32_t ctrl1;

			dst->sw = planck_w4_ce_dst_read(w4, id) &
			    dst->mask;
			dst->write = planck_w4_ce_read(w4, id,
			    PLANCK_WIFI_CE_REG_DST_WRITE) & dst->mask;
			planck_w4_ce_write(w4, id,
			    PLANCK_WIFI_CE_REG_DST_BASE_LOW,
			    dst->desc_iova);
			ctrl1 = planck_w4_ce_read(w4, id,
			    PLANCK_WIFI_CE_REG_DST_BASE_HIGH);
			planck_w4_ce_write(w4, id,
			    PLANCK_WIFI_CE_REG_DST_BASE_HIGH,
			    ctrl1 & ~0x1fu);
			planck_w4_ce_write(w4, id,
			    PLANCK_WIFI_CE_REG_DST_SIZE, dst->n);
			ctrl1 = planck_w4_ce_read(w4, id,
			    PLANCK_WIFI_CE_REG_CTRL1);
			planck_w4_ce_write(w4, id,
			    PLANCK_WIFI_CE_REG_CTRL1,
			    ctrl1 & ~PLANCK_WIFI_CE_CTRL1_DST_RING);
			ctrl1 = planck_w4_ce_read(w4, id,
			    PLANCK_WIFI_CE_REG_DST_WM);
			planck_w4_ce_write(w4, id,
			    PLANCK_WIFI_CE_REG_DST_WM,
			    ctrl1 & ~0xffff0000u);
			ctrl1 = planck_w4_ce_read(w4, id,
			    PLANCK_WIFI_CE_REG_DST_WM);
			planck_w4_ce_write(w4, id,
			    PLANCK_WIFI_CE_REG_DST_WM,
			    (ctrl1 & ~0xffffu) |
			    (dst->n & 0xffffu));
		}
	}
	for (id = 0u; id < PLAN_WIFI_W4_CE_COUNT; id++) {
		uint32_t ie = planck_w4_ce_read(w4, id,
		    PLANCK_WIFI_CE_REG_HOST_IE);
		uint32_t misc = planck_w4_ce_read(w4, id,
		    PLANCK_WIFI_CE_REG_MISC_IE);

		planck_w4_ce_write(w4, id, PLANCK_WIFI_CE_REG_HOST_IE,
		    ie & ~0x1fu);
		planck_w4_ce_write(w4, id, PLANCK_WIFI_CE_REG_MISC_IE,
		    misc & ~0x3e0u);
	}
	planck_w4_barrier();
	w4->ce_up = 1u;
	printf("PlanckWifi: W4 CE up used=%u/%u rri=%x\n",
	    w4->used, PLANCK_WIFI_SMMU_DMA_MAX_BYTES, w4->rri_iova);
	return 0;
}

static void
planck_w4_ce_start(struct planck_w4_state *w4)
{
	unsigned int id;

	for (id = 0u; id < PLAN_WIFI_W4_CE_COUNT; id++) {
		planck_w4_ce_rx_post(w4, id);
	}
}

static void
planck_w4_htc_init(struct planck_w4_state *w4)
{
	unsigned int endpoint;
	uint8_t uplink = 0u;
	uint8_t downlink = 0u;

	memset(w4->ep, 0, sizeof(w4->ep));
	memset(w4->credits, 0, sizeof(w4->credits));
	memset(w4->ctl_buf, 0, sizeof(w4->ctl_buf));
	w4->ctl_len = 0u;
	w4->ctl_new = 0u;
	w4->htc_htt = -1;
	w4->htc_wmi = -1;
	for (endpoint = 0u; endpoint < PLAN_WIFI_W4_EP_COUNT;
	    endpoint++) {
		w4->ep[endpoint].flow = 1u;
	}
	w4->ep[0].service = PLANCK_WIFI_HTC_SERVICE_CONTROL;
	w4->ep[0].max_len = 256u;
	w4->ep[0].flow = 0u;
	if (planck_wifi_htc_service_map(
	    PLANCK_WIFI_HTC_SERVICE_CONTROL, &uplink,
	    &downlink) == PLANCK_WIFI_OK) {
		w4->ep[0].ul = uplink;
		w4->ep[0].dl = downlink;
	}
}

static int
planck_w4_htc_send(struct planck_w4_state *w4, uint8_t endpoint,
	const uint8_t *payload, uint32_t bytes)
{
	uint8_t flags = 0u;
	size_t length;
	int sent;

	if (endpoint >= PLAN_WIFI_W4_EP_COUNT ||
	    bytes + PLANCK_WIFI_HTC_HEADER_BYTES >
	    PLANCK_WIFI_HTC_MAX_TX_BYTES ||
	    w4->ep[endpoint].service == 0u) {
		return -1;
	}
	if (w4->ep[endpoint].flow != 0u) {
		int32_t need;

		if (w4->credit_size == 0u) {
			return -3;
		}
		need = (int32_t)((bytes +
		    PLANCK_WIFI_HTC_HEADER_BYTES + w4->credit_size -
		    1u) / w4->credit_size);
		if (w4->credits[endpoint] < need) {
			return -2;
		}
		w4->credits[endpoint] -= need;
		flags = PLANCK_WIFI_HTC_FLAG_NEED_CREDIT_UPDATE;
	}
	length = planck_wifi_htc_build_send(w4->htc_tx,
	    sizeof(w4->htc_tx), endpoint, flags,
	    w4->ep[endpoint].seq++, payload, bytes);
	if (length == 0u) {
		return -1;
	}
	sent = planck_w4_ce_send(w4, w4->ep[endpoint].ul, w4->htc_tx,
	    (uint32_t)length, endpoint);
	if (sent == 0) {
		w4->ep[endpoint].tx++;
	}
	return sent;
}

static void
planck_w4_wmi_note_event(struct planck_w4_state *w4, uint32_t id)
{
	unsigned int index;

	for (index = 0u; index < PLAN_WIFI_W4_WMI_EVENT_SLOTS; index++) {
		if (w4->wmi_ids[index] == 0u ||
		    w4->wmi_ids[index] == id) {
			w4->wmi_ids[index] = id;
			w4->wmi_counts[index]++;
			break;
		}
	}
}

static void
planck_w4_scan_event(struct planck_w4_state *w4, const uint8_t *data,
	uint32_t length)
{
	struct planck_wifi_wmi_scan_event event;

	if (planck_wifi_wmi_parse_scan_event(data, length, &event) !=
	    PLANCK_WIFI_OK) {
		w4->scan_bad++;
		return;
	}
	w4->scan_events++;
	w4->scan_last_type = event.type;
	if (event.type == 1u) {
		w4->scan_started = 1u;
	}
	if (event.type == 8u) {
		w4->scan_channels++;
		w4->scan_last_mhz = event.mhz;
	}
	if (event.type == 2u || event.type == 0x40u) {
		w4->scan_completed = 1u;
		w4->scan_reason = event.reason;
	}
}

static void
planck_w4_chan_info(struct planck_w4_state *w4, const uint8_t *data,
	uint32_t length)
{
	struct planck_wifi_wmi_chan_info info;

	if (planck_wifi_wmi_parse_chan_info(data, length, &info) !=
	    PLANCK_WIFI_OK) {
		w4->scan_bad++;
		return;
	}
	if (w4->chan_infos == 0u || info.noise < w4->noise_low) {
		w4->noise_low = info.noise;
	}
	if (w4->chan_infos == 0u || info.noise > w4->noise_high) {
		w4->noise_high = info.noise;
	}
	if (info.cycles != 0u) {
		uint32_t busy = (uint32_t)((uint64_t)info.clear * 100u /
		    info.cycles);

		if (busy > w4->busy_most) {
			w4->busy_most = busy;
		}
	}
	w4->chan_infos++;
}

static void
planck_w4_mgmt_rx(struct planck_w4_state *w4, const uint8_t *data,
	uint32_t length)
{
	struct planck_wifi_wmi_mgmt_rx info;
	uint32_t hash;
	unsigned int index;

	if (planck_wifi_wmi_parse_mgmt_rx(data, length, &info) !=
	    PLANCK_WIFI_OK) {
		w4->scan_bad++;
		return;
	}
	w4->mgmt_frames++;
	if (info.frame_type != 0x80u && info.frame_type != 0x50u) {
		return;
	}
	w4->beacons++;
	if (info.channel <= 14u) {
		w4->band2++;
	} else {
		w4->band5++;
	}
	if (info.snr > w4->best_snr) {
		w4->best_snr = info.snr;
	}
	if (info.status != 0u || info.bssid == NULL) {
		return;
	}
	hash = 2166136261u;
	for (index = 0u; index < 6u; index++) {
		hash = (hash ^ info.bssid[index]) * 16777619u;
	}
	for (index = 0u; index < w4->bss_count &&
	    index < PLAN_WIFI_W4_BSS_SLOTS; index++) {
		if (w4->bss_hash[index] == hash) {
			return;
		}
	}
	if (w4->bss_count < PLAN_WIFI_W4_BSS_SLOTS) {
		w4->bss_hash[w4->bss_count] = hash;
	}
	w4->bss_count++;
}

static void
planck_w4_htc_rx(struct planck_w4_state *w4, unsigned int pipe,
	const uint8_t *data, uint32_t bytes)
{
	struct planck_wifi_htc_rx_info rx;
	uint32_t event_id = 0u;
	const uint8_t *event = NULL;
	uint32_t event_length = 0u;

	(void)pipe;
	if (planck_wifi_htc_parse_rx(data, bytes, PLAN_WIFI_W4_EP_COUNT,
	    w4->credits, &rx) != PLANCK_WIFI_OK) {
		w4->dropped++;
		return;
	}
	w4->ep[rx.endpoint].rx++;
	if (rx.endpoint == 0u) {
		uint16_t id = rx.payload_length >= 2u ?
		    (uint16_t)(rx.payload[0] |
		    ((uint16_t)rx.payload[1] << 8)) : 0u;

		if (id == PLANCK_WIFI_HTC_MSG_READY ||
		    id == PLANCK_WIFI_HTC_MSG_CONNECT_SERVICE_RESP) {
			uint32_t copy = rx.payload_length <
			    sizeof(w4->ctl_buf) ? rx.payload_length :
			    (uint32_t)sizeof(w4->ctl_buf);

			memcpy(w4->ctl_buf, rx.payload, copy);
			w4->ctl_len = copy;
			w4->ctl_new = 1u;
		} else {
			w4->unsolicited++;
		}
		return;
	}
	if ((int)rx.endpoint == w4->htc_wmi) {
		if (planck_wifi_wmi_event_id(rx.payload,
		    rx.payload_length, &event_id, &event,
		    &event_length) != PLANCK_WIFI_OK) {
			w4->wmi_errors++;
			return;
		}
		w4->wmi_last = event_id;
		w4->wmi_last_len = rx.payload_length;
		w4->wmi_events++;
		planck_w4_wmi_note_event(w4, event_id);
		if (event_id == PLANCK_WIFI_WMI_EVENT_SERVICE_READY &&
		    w4->svc_rdy_seen == 0u &&
		    event_length <= sizeof(w4->svc_rdy)) {
			memcpy(w4->svc_rdy, event, event_length);
			w4->svc_rdy_len = event_length;
			w4->svc_rdy_seen = 1u;
		} else if (event_id ==
		    PLANCK_WIFI_WMI_EVENT_SERVICE_AVAILABLE &&
		    w4->svc_avail_seen == 0u &&
		    event_length <= sizeof(w4->svc_avail)) {
			memcpy(w4->svc_avail, event, event_length);
			w4->svc_avail_len = event_length;
			w4->svc_avail_seen = 1u;
		} else if (event_id == PLANCK_WIFI_WMI_EVENT_READY &&
		    w4->rdy_seen == 0u &&
		    event_length <= sizeof(w4->rdy)) {
			memcpy(w4->rdy, event, event_length);
			w4->rdy_len = event_length;
			w4->rdy_seen = 1u;
		} else if (event_id ==
		    PLANCK_WIFI_WMI_EVENT_CHAN_INFO) {
			planck_w4_chan_info(w4, event, event_length);
		} else if (event_id == PLANCK_WIFI_WMI_EVENT_SCAN) {
			planck_w4_scan_event(w4, event, event_length);
		} else if (event_id == PLANCK_WIFI_WMI_EVENT_MGMT_RX) {
			planck_w4_mgmt_rx(w4, event, event_length);
		}
		return;
	}
	if ((int)rx.endpoint == w4->htc_htt) {
		w4->htt_messages++;
		if (rx.payload_length != 0u && rx.payload[0] < 32u) {
			w4->htt_types[rx.payload[0]]++;
		}
		if (rx.payload_length >= 1u &&
		    rx.payload[0] == PLANCK_WIFI_HTT_MSG_VERSION &&
		    planck_wifi_htt_parse_version(rx.payload,
		    rx.payload_length, &w4->htt_major,
		    &w4->htt_minor) == PLANCK_WIFI_OK) {
			w4->htt_version = 1u;
		}
		return;
	}
	if (rx.endpoint == 11u) {
		w4->log_messages++;
	}
}

static void
planck_w4_report(struct planck_w4_state *w4, int final,
	uint32_t reason_code, const char *reason)
{
	uint32_t gfsr;
	uint32_t gfsynr0;
	uint32_t fsr;
	uint64_t far;
	uint32_t fsynr;
	uint32_t ce_rx = 0u;
	uint32_t ce_tx = 0u;
	uint32_t ce_done = 0u;
	uint64_t elapsed = planck_w4_now_ms() - w4->started_ms;
	unsigned int index;
	int faults;
	int ok = 0;

	planck_w4_smmu_report_faults(w4, &gfsr, &gfsynr0, &fsr, &far,
	    &fsynr);
	faults = (gfsr & PLANCK_WIFI_SMMU_GFSR_USF) != 0u ||
	    (fsr & PLANCK_WIFI_SMMU_FSR_FAULT) != 0u;
	for (index = 0u; index < PLAN_WIFI_W4_CE_COUNT; index++) {
		ce_rx += w4->ce_rx[index];
		ce_tx += w4->ce_tx[index];
		ce_done += w4->ce_done[index];
	}
	if (final != 0) {
		ok = w4->failed == 0u && w4->scan_completed != 0u &&
		    w4->band2 != 0u && w4->band5 != 0u && faults == 0 &&
		    w4->w3 != NULL && w4->w3->wlfw_failed == 0u;
	}
	printf("PlanckWifi: W4 %s t=%u ok=%d phase=%u reason=%s code=%u "
	    "completed=%u started=%u events=%u channels=%u "
	    "last-type=%x last-mhz=%u bad=%u\n",
	    final != 0 ? "final" : "summary", (unsigned int)elapsed, ok,
	    w4->phase, reason != NULL ? reason : "-", reason_code,
	    w4->scan_completed, w4->scan_started, w4->scan_events,
	    w4->scan_channels, w4->scan_last_type, w4->scan_last_mhz,
	    w4->scan_bad);
	printf("PlanckWifi: W4 scan mgmt=%u beacons=%u bss=%u band2=%u "
	    "band5=%u best-snr=%u chaninfo=%u noise=%d..%d busy=%u%%\n",
	    w4->mgmt_frames, w4->beacons, w4->bss_count, w4->band2,
	    w4->band5, w4->best_snr, w4->chan_infos, w4->noise_low,
	    w4->noise_high, w4->busy_most);
	printf("PlanckWifi: W4 link ce-rx=%u tx=%u done=%u bad=%u "
	    "polls=%u htc-wmi=%u htt=%u drops=%u unsol=%u "
	    "smmu=%08x/%08x/%08x/%llx/%08x\n",
	    ce_rx, ce_tx, ce_done, w4->ce_bad, w4->ce_polls,
	    w4->wmi_events, w4->htt_messages, w4->dropped,
	    w4->unsolicited, gfsr, gfsynr0, fsr,
	    (unsigned long long)far, fsynr);
}

static void
planck_w4_fail(struct planck_w4_state *w4, const char *reason)
{
	uint32_t phase = w4->phase;

	if (w4->failed != 0u) {
		return;
	}
	printf("PlanckWifi: W4 fail phase=%u reason=%s t=%u\n", phase,
	    reason, (unsigned int)(planck_w4_now_ms() - w4->started_ms));
	planck_w4_report(w4, 1, phase, reason);
	w4->failed = 1u;
	w4->phase = PLAN_W4_FAILED;
	planck_w4_smmu_disable(w4);
}

static int
planck_w4_send_connect(struct planck_w4_state *w4, uint16_t service)
{
	uint8_t payload[8];
	size_t length;

	length = planck_wifi_htc_build_connect(payload, sizeof(payload),
	    service, (uint16_t)w4->total_credits);
	if (length == 0u) {
		return -1;
	}
	w4->ctl_new = 0u;
	return planck_w4_htc_send(w4, 0u, payload, (uint32_t)length);
}

static int
planck_w4_send_setup_complete(struct planck_w4_state *w4)
{
	uint8_t payload[12];
	size_t length;

	length = planck_wifi_htc_build_setup_complete(payload,
	    sizeof(payload));
	if (length == 0u) {
		return -1;
	}
	return planck_w4_htc_send(w4, 0u, payload, (uint32_t)length);
}

static int
planck_w4_prepare_service_ready(struct planck_w4_state *w4)
{
	struct planck_wifi_wmi_service_ready ready;
	unsigned int index;
	uint32_t iova = 0u;
	uint8_t *memory;
	uint64_t bytes64;
	int status;

	status = planck_wifi_wmi_parse_service_ready(w4->svc_rdy,
	    w4->svc_rdy_len, &ready);
	if (status != PLANCK_WIFI_OK) {
		printf("PlanckWifi: W4 WMI service-ready parse=%d len=%u\n",
		    status, w4->svc_rdy_len);
		return 0;
	}
	if (ready.abi_valid == 0u) {
		printf("PlanckWifi: W4 WMI service-ready ABI mismatch "
		    "fw=%08x abi=%08x/%u\n", ready.fw_build,
		    ready.abi_version, ready.abi_minor);
		return 0;
	}
	w4->rx_full_reorder = ready.rx_full_reorder;
	if (w4->svc_avail_seen != 0u) {
		int ack = 0;
		int extend = 0;

		if (planck_wifi_wmi_parse_service_available(
		    w4->svc_avail, w4->svc_avail_len, &ack,
		    &extend) == PLANCK_WIFI_OK) {
			w4->ack_rssi = (uint8_t)ack;
			w4->extend_address = (uint8_t)extend;
		}
	}
	w4->chunk_count = 0u;
	for (index = 0u; index < ready.num_mem_requests; index++) {
		const struct planck_wifi_wmi_mem_request *request =
		    &ready.requests[index];
		uint32_t unit_size = (request->unit_size + 3u) & ~3u;

		bytes64 = (uint64_t)request->units * unit_size;
		if (bytes64 == 0u ||
		    bytes64 > PLANCK_WIFI_SMMU_DMA_MAX_BYTES ||
		    w4->chunk_count >= PLANCK_WIFI_WMI_MAX_CHUNKS) {
			printf("PlanckWifi: W4 WMI mem request bad index=%u "
			    "bytes=%llu\n", index,
			    (unsigned long long)bytes64);
			return 0;
		}
		memory = planck_w4_alloc(w4, (uint32_t)bytes64, &iova);
		if (memory == NULL) {
			printf("PlanckWifi: W4 WMI mem request alloc failed "
			    "index=%u bytes=%u used=%u\n", index,
			    (uint32_t)bytes64, w4->used);
			return 0;
		}
		memset(memory, 0, (size_t)bytes64);
		planck_w4_barrier();
		w4->chunks[w4->chunk_count].id = request->id;
		w4->chunks[w4->chunk_count].iova = iova;
		w4->chunks[w4->chunk_count].bytes = (uint32_t)bytes64;
		w4->chunks[w4->chunk_count].upper = 0u;
		w4->chunk_count++;
	}
	w4->wmi_init_len = (uint32_t)planck_wifi_wmi_build_init(
	    w4->wmi_tx, sizeof(w4->wmi_tx), w4->chunks,
	    w4->chunk_count, w4->rx_full_reorder, w4->ack_rssi,
	    w4->extend_address);
	if (w4->wmi_init_len == 0u) {
		planck_wifi_log("W4 WMI INIT build failed");
		return 0;
	}
	w4->wmi_init_built = 1u;
	printf("PlanckWifi: W4 WMI service-ready fw=%08x abi=%08x/%u "
	    "memreq=%u scan-ch=%u chunks=%u init=%u reorder=%u "
	    "ack-rssi=%u extend=%u\n", ready.fw_build,
	    ready.abi_version, ready.abi_minor,
	    ready.num_mem_requests, ready.scan_channels,
	    w4->chunk_count, w4->wmi_init_len, w4->rx_full_reorder,
	    w4->ack_rssi, w4->extend_address);
	return 1;
}

static int
planck_w4_htt_prepare(struct planck_w4_state *w4)
{
	uint32_t ring_bytes = PLANCK_WIFI_HTT_RX_RING_ENTRIES * 8u;
	uint32_t buffer_bytes = PLANCK_WIFI_HTT_RX_RING_FILL *
	    PLANCK_WIFI_HTT_RX_BUFFER_BYTES;
	uint32_t frag_bytes = PLANCK_WIFI_HTT_FRAG_DESCRIPTORS *
	    PLANCK_WIFI_HTT_FRAG_DESC_BYTES;

	w4->htt_ring = planck_w4_alloc(w4, ring_bytes,
	    &w4->htt_ring_iova);
	w4->htt_index = planck_w4_alloc(w4, 4u, &w4->htt_index_iova);
	w4->htt_buffers = planck_w4_alloc(w4, buffer_bytes,
	    &w4->htt_buffers_iova);
	w4->htt_frag = planck_w4_alloc(w4, frag_bytes,
	    &w4->htt_frag_iova);
	if (w4->htt_ring == NULL || w4->htt_index == NULL ||
	    w4->htt_buffers == NULL || w4->htt_frag == NULL) {
		printf("PlanckWifi: W4 HTT alloc failed used=%u/%u\n",
		    w4->used, PLANCK_WIFI_SMMU_DMA_MAX_BYTES);
		return 0;
	}
	if (planck_wifi_htt_rx_ring_fill(w4->htt_ring, w4->htt_index,
	    PLANCK_WIFI_HTT_RX_RING_ENTRIES,
	    PLANCK_WIFI_HTT_RX_RING_FILL, w4->htt_buffers_iova,
	    PLANCK_WIFI_HTT_RX_BUFFER_BYTES) != PLANCK_WIFI_OK) {
		planck_wifi_log("W4 HTT RX ring fill failed");
		return 0;
	}
	planck_w4_barrier();
	printf("PlanckWifi: W4 HTT prepared buffers=%u used=%u/%u "
	    "ring=%x index=%x frag=%x\n", PLANCK_WIFI_HTT_RX_RING_FILL,
	    w4->used, PLANCK_WIFI_SMMU_DMA_MAX_BYTES,
	    w4->htt_ring_iova, w4->htt_index_iova, w4->htt_frag_iova);
	return 1;
}

static int
planck_w4_send_wmi_commands(struct planck_w4_state *w4)
{
	static const struct {
		uint32_t id;
		uint32_t value;
	} pdev_params[7] = {
		{ 0x22u, 1u }, { 0x0au, 1u }, { 0x2cu, 1u },
		{ 0x01u, 3u }, { 0x02u, 3u }, { 0x23u, 0u },
		{ 0x25u, 1u }
	};
	uint64_t now = planck_w4_now_ms();
	size_t length = 0u;
	uint8_t endpoint = (uint8_t)w4->htc_wmi;

	while (w4->wmi_step < 13u) {
		if (w4->wmi_step == 0u) {
			length = planck_wifi_htt_build_frag_bank(
			    w4->wmi_tx, sizeof(w4->wmi_tx),
			    w4->htt_frag_iova);
			endpoint = (uint8_t)w4->htc_htt;
		} else if (w4->wmi_step == 1u) {
			length = planck_wifi_htt_build_rx_ring(
			    w4->wmi_tx, sizeof(w4->wmi_tx),
			    w4->htt_index_iova, w4->htt_ring_iova);
			endpoint = (uint8_t)w4->htc_htt;
		} else if (w4->wmi_step == 2u) {
			length = planck_wifi_htt_build_aggr(w4->wmi_tx,
			    sizeof(w4->wmi_tx));
			endpoint = (uint8_t)w4->htc_htt;
		} else if (w4->wmi_step < 10u) {
			unsigned int parameter =
			    (unsigned int)(w4->wmi_step - 3u);

			length = planck_wifi_wmi_build_pdev_param(
			    w4->wmi_tx, sizeof(w4->wmi_tx),
			    pdev_params[parameter].id,
			    pdev_params[parameter].value);
			endpoint = (uint8_t)w4->htc_wmi;
		} else if (w4->wmi_step == 10u) {
			length = planck_wifi_wmi_build_regdomain(
			    w4->wmi_tx, sizeof(w4->wmi_tx));
			endpoint = (uint8_t)w4->htc_wmi;
		} else if (w4->wmi_step == 11u) {
			length = planck_wifi_wmi_build_scan_channel_list(
			    w4->wmi_tx, sizeof(w4->wmi_tx));
			endpoint = (uint8_t)w4->htc_wmi;
		} else {
			length = planck_wifi_wmi_build_vdev_create(
			    w4->wmi_tx, sizeof(w4->wmi_tx), w4->mac);
			endpoint = (uint8_t)w4->htc_wmi;
		}
		if (length == 0u) {
			printf("PlanckWifi: W4 WMI build failed step=%u\n",
			    w4->wmi_step);
			return -1;
		}
		{
			int sent = planck_w4_htc_send(w4, endpoint,
			    w4->wmi_tx, (uint32_t)length);

			if (sent == -2) {
				if (now - w4->wmi_wait_ms >=
				    PLAN_WIFI_W4_WMI_CREDIT_TIMEOUT_MS) {
					printf("PlanckWifi: W4 WMI credit "
					    "timeout step=%u credits=%d\n",
					    w4->wmi_step,
					    w4->credits[endpoint]);
					return -1;
				}
				return 1;
			}
			if (sent != 0) {
				printf("PlanckWifi: W4 WMI send failed "
				    "step=%u endpoint=%u status=%d\n",
				    w4->wmi_step, endpoint, sent);
				return -1;
			}
		}
		w4->wmi_step++;
		w4->wmi_wait_ms = now;
	}
	return 0;
}

static void
planck_w4_step(void)
{
	struct planck_w4_state *w4 = &planck_w4;
	uint64_t now;

	if (w4->started == 0u || w4->failed != 0u ||
	    w4->phase == PLAN_W4_DONE ||
	    w4->phase == PLAN_W4_FAILED) {
		return;
	}
	planck_w4_ce_poll(w4);
	now = planck_w4_now_ms();
	if (now - w4->summary_ms >=
	    ((w4->phase == PLAN_W4_SCAN_DELAY ||
	    w4->phase == PLAN_W4_SCAN_RUN) ? 30000u : 5000u)) {
		w4->summary_ms = now;
		planck_w4_report(w4, 0, w4->phase, NULL);
	}
	switch (w4->phase) {
	case PLAN_W4_WAIT_READY:
		if (w4->ctl_new != 0u) {
			struct planck_wifi_htc_ready ready;
			int sent;

			w4->ctl_new = 0u;
			if (planck_wifi_htc_parse_ready(w4->ctl_buf,
			    w4->ctl_len, &ready) != PLANCK_WIFI_OK) {
				planck_w4_fail(w4, "htc-ready-parse");
				return;
			}
			w4->credit_count = ready.credit_count;
			w4->credit_size = ready.credit_size;
			w4->alt_credit_size = ready.alt_credit_size;
			w4->max_eps = ready.max_endpoints;
			w4->bundle = ready.bundle;
			w4->total_credits = 1;
			w4->htc_ready = 1u;
			printf("PlanckWifi: W4 HTC ready credits=%u/%u "
			    "size=%u eps=%u ext=%u ver=%u bundle=%u "
			    "alt=%u\n",
			    (unsigned int)w4->credit_count,
			    (unsigned int)w4->total_credits,
			    (unsigned int)w4->credit_size,
			    (unsigned int)w4->max_eps, ready.extended,
			    ready.version, (unsigned int)w4->bundle,
			    (unsigned int)w4->alt_credit_size);
			sent = planck_w4_send_connect(w4,
			    PLANCK_WIFI_HTC_SERVICE_HTT);
			if (sent != 0) {
				printf("PlanckWifi: W4 HTC connect HTT "
				    "send=%d\n", sent);
				planck_w4_fail(w4, "htc-connect-htt-send");
				return;
			}
			w4->phase = PLAN_W4_CONNECT_HTT;
			w4->phase_started_ms = now;
		} else if (now - w4->phase_started_ms >=
		    PLAN_WIFI_W4_HTC_READY_TIMEOUT_MS) {
			planck_w4_fail(w4, "htc-ready-timeout");
		}
		break;
	case PLAN_W4_CONNECT_HTT:
		if (w4->ctl_new != 0u) {
			struct planck_wifi_htc_connect connect;
			uint8_t uplink = 0u;
			uint8_t downlink = 0u;
			int sent;

			memset(&connect, 0, sizeof(connect));
			w4->ctl_new = 0u;
			if (planck_wifi_htc_parse_connect(w4->ctl_buf,
			    w4->ctl_len, PLANCK_WIFI_HTC_SERVICE_HTT,
			    &connect) != PLANCK_WIFI_OK ||
			    connect.status != 0u ||
			    connect.endpoint >= PLAN_WIFI_W4_EP_COUNT ||
			    connect.max_len == 0u ||
			    w4->ep[connect.endpoint].service != 0u ||
			    planck_wifi_htc_service_map(
			    PLANCK_WIFI_HTC_SERVICE_HTT, &uplink,
			    &downlink) != PLANCK_WIFI_OK) {
				printf("PlanckWifi: W4 HTC HTT connect bad "
				    "status=%u endpoint=%u max=%u\n",
				    connect.status, connect.endpoint,
				    connect.max_len);
				planck_w4_fail(w4, "htc-connect-htt");
				return;
			}
			w4->ep[connect.endpoint].service =
			    PLANCK_WIFI_HTC_SERVICE_HTT;
			w4->ep[connect.endpoint].max_len =
			    connect.max_len;
			w4->ep[connect.endpoint].ul = uplink;
			w4->ep[connect.endpoint].dl = downlink;
			w4->ep[connect.endpoint].flow = 0u;
			w4->credits[connect.endpoint] = 0;
			w4->htc_htt = connect.endpoint;
			printf("PlanckWifi: W4 HTC connect HTT endpoint=%u "
			    "max=%u\n", connect.endpoint,
			    connect.max_len);
			sent = planck_w4_send_connect(w4,
			    PLANCK_WIFI_HTC_SERVICE_WMI);
			if (sent != 0) {
				printf("PlanckWifi: W4 HTC connect WMI "
				    "send=%d\n", sent);
				planck_w4_fail(w4, "htc-connect-wmi-send");
				return;
			}
			w4->phase = PLAN_W4_CONNECT_WMI;
			w4->phase_started_ms = now;
		} else if (now - w4->phase_started_ms >=
		    PLAN_WIFI_W4_HTC_CONNECT_TIMEOUT_MS) {
			planck_w4_fail(w4, "htc-connect-htt-timeout");
		}
		break;
	case PLAN_W4_CONNECT_WMI:
		if (w4->ctl_new != 0u) {
			struct planck_wifi_htc_connect connect;
			uint8_t uplink = 0u;
			uint8_t downlink = 0u;
			int sent;

			memset(&connect, 0, sizeof(connect));
			w4->ctl_new = 0u;
			if (planck_wifi_htc_parse_connect(w4->ctl_buf,
			    w4->ctl_len, PLANCK_WIFI_HTC_SERVICE_WMI,
			    &connect) != PLANCK_WIFI_OK ||
			    connect.status != 0u ||
			    connect.endpoint >= PLAN_WIFI_W4_EP_COUNT ||
			    connect.max_len == 0u ||
			    w4->ep[connect.endpoint].service != 0u ||
			    planck_wifi_htc_service_map(
			    PLANCK_WIFI_HTC_SERVICE_WMI, &uplink,
			    &downlink) != PLANCK_WIFI_OK) {
				printf("PlanckWifi: W4 HTC WMI connect bad "
				    "status=%u endpoint=%u max=%u\n",
				    connect.status, connect.endpoint,
				    connect.max_len);
				planck_w4_fail(w4, "htc-connect-wmi");
				return;
			}
			w4->ep[connect.endpoint].service =
			    PLANCK_WIFI_HTC_SERVICE_WMI;
			w4->ep[connect.endpoint].max_len =
			    connect.max_len;
			w4->ep[connect.endpoint].ul = uplink;
			w4->ep[connect.endpoint].dl = downlink;
			w4->ep[connect.endpoint].flow = 1u;
			w4->credits[connect.endpoint] =
			    w4->total_credits;
			w4->htc_wmi = connect.endpoint;
			printf("PlanckWifi: W4 HTC connect WMI endpoint=%u "
			    "max=%u credits=%d\n", connect.endpoint,
			    connect.max_len,
			    w4->credits[connect.endpoint]);
			sent = planck_w4_send_setup_complete(w4);
			if (sent != 0) {
				printf("PlanckWifi: W4 HTC setup-complete "
				    "send=%d\n", sent);
				planck_w4_fail(w4, "htc-setup-send");
				return;
			}
			w4->phase = PLAN_W4_WAIT_SERVICE_READY;
			w4->phase_started_ms = now;
		} else if (now - w4->phase_started_ms >=
		    PLAN_WIFI_W4_HTC_CONNECT_TIMEOUT_MS) {
			planck_w4_fail(w4, "htc-connect-wmi-timeout");
		}
		break;
	case PLAN_W4_WAIT_SERVICE_READY:
		if (w4->svc_rdy_seen != 0u) {
			int sent;

			if (w4->wmi_init_built == 0u &&
			    planck_w4_prepare_service_ready(w4) == 0) {
				planck_w4_fail(w4, "wmi-service-ready");
				return;
			}
			sent = planck_w4_htc_send(w4,
			    (uint8_t)w4->htc_wmi, w4->wmi_tx,
			    w4->wmi_init_len);
			if (sent == -2) {
				if (now - w4->phase_started_ms >=
				    PLAN_WIFI_W4_WMI_CREDIT_TIMEOUT_MS) {
					planck_w4_fail(w4,
					    "wmi-init-credit");
				}
				break;
			}
			if (sent != 0) {
				printf("PlanckWifi: W4 WMI INIT send=%d\n",
				    sent);
				planck_w4_fail(w4, "wmi-init-send");
				return;
			}
			printf("PlanckWifi: W4 WMI INIT sent len=%u\n",
			    w4->wmi_init_len);
			w4->phase = PLAN_W4_WAIT_WMI_READY;
			w4->phase_started_ms = now;
		} else if (now - w4->phase_started_ms >=
		    PLAN_WIFI_W4_SERVICE_READY_TIMEOUT_MS) {
			planck_w4_fail(w4, "wmi-service-ready-timeout");
		}
		break;
	case PLAN_W4_WAIT_WMI_READY:
		if (w4->rdy_seen != 0u) {
			struct planck_wifi_wmi_ready_event ready;
			uint8_t version_request[4];
			size_t length;
			int sent;

			if (planck_wifi_wmi_parse_ready(w4->rdy,
			    w4->rdy_len, &ready) != PLANCK_WIFI_OK) {
				planck_w4_fail(w4, "wmi-ready-parse");
				return;
			}
			printf("PlanckWifi: W4 WMI ready sw=%08x abi=%u "
			    "status=%u\n", ready.sw_version,
			    ready.abi_version, ready.status);
			if (ready.status != 0u) {
				planck_w4_fail(w4, "wmi-ready-status");
				return;
			}
			if (planck_w4_htt_prepare(w4) == 0) {
				planck_w4_fail(w4, "htt-prepare");
				return;
			}
			length = planck_wifi_htt_build_version(
			    version_request, sizeof(version_request));
			if (length == 0u) {
				planck_w4_fail(w4, "htt-version-build");
				return;
			}
			sent = planck_w4_htc_send(w4,
			    (uint8_t)w4->htc_htt, version_request,
			    (uint32_t)length);
			if (sent != 0) {
				printf("PlanckWifi: W4 HTT version send=%d\n",
				    sent);
				planck_w4_fail(w4, "htt-version-send");
				return;
			}
			w4->phase = PLAN_W4_HTT_VERSION;
			w4->phase_started_ms = now;
		} else if (now - w4->phase_started_ms >=
		    PLAN_WIFI_W4_WMI_READY_TIMEOUT_MS) {
			printf("PlanckWifi: W4 WMI ready timeout last=%x "
			    "events=%u\n", w4->wmi_last, w4->wmi_events);
			planck_w4_fail(w4, "wmi-ready-timeout");
		}
		break;
	case PLAN_W4_HTT_VERSION:
		if (w4->htt_version != 0u) {
			printf("PlanckWifi: W4 HTT version %u.%u messages=%u\n",
			    w4->htt_major, w4->htt_minor,
			    w4->htt_messages);
			w4->phase = PLAN_W4_WMI_COMMANDS;
			w4->phase_started_ms = now;
			w4->wmi_wait_ms = now;
		} else if (now - w4->phase_started_ms >=
		    PLAN_WIFI_W4_HTT_VERSION_TIMEOUT_MS) {
			printf("PlanckWifi: W4 HTT version timeout "
			    "messages=%u\n", w4->htt_messages);
			w4->phase = PLAN_W4_WMI_COMMANDS;
			w4->phase_started_ms = now;
			w4->wmi_wait_ms = now;
		}
		break;
	case PLAN_W4_WMI_COMMANDS:
		{
			int result = planck_w4_send_wmi_commands(w4);

			if (result < 0) {
				planck_w4_fail(w4, "wmi-commands");
				return;
			}
			if (result == 0) {
				printf("PlanckWifi: W4 WMI commands sent=%u "
				    "htt=3 pdev=7 regdomain=1 channels=%u "
				    "vdev=1\n", w4->wmi_step,
				    (unsigned int)PLANCK_WIFI_WMI_CHANNELS);
				w4->phase = PLAN_W4_SCAN_DELAY;
				w4->phase_started_ms = now;
			}
		}
		break;
	case PLAN_W4_SCAN_DELAY:
		if (now - w4->phase_started_ms >=
		    PLAN_WIFI_W4_SCAN_DELAY_MS) {
			size_t length = planck_wifi_wmi_build_start_scan(
			    w4->wmi_tx, sizeof(w4->wmi_tx),
			    w4->scan_number);
			int sent;

			if (length == 0u) {
				planck_w4_fail(w4, "scan-build");
				return;
			}
			sent = planck_w4_htc_send(w4,
			    (uint8_t)w4->htc_wmi, w4->wmi_tx,
			    (uint32_t)length);
			if (sent == -2) {
				if (now - w4->phase_started_ms >=
				    PLAN_WIFI_W4_WMI_CREDIT_TIMEOUT_MS) {
					planck_w4_fail(w4, "scan-credit");
				}
				break;
			}
			if (sent != 0) {
				printf("PlanckWifi: W4 scan send=%d\n", sent);
				planck_w4_fail(w4, "scan-send");
				return;
			}
			w4->scan_started = 0u;
			w4->scan_completed = 0u;
			w4->scan_reason = 0u;
			w4->scan_events = 0u;
			w4->scan_channels = 0u;
			w4->scan_last_type = 0u;
			w4->scan_last_mhz = 0u;
			w4->scan_bad = 0u;
			printf("PlanckWifi: W4 scan start id=%u channels=%u\n",
			    w4->scan_number,
			    (unsigned int)PLANCK_WIFI_WMI_CHANNELS);
			w4->phase = PLAN_W4_SCAN_RUN;
			w4->phase_started_ms = now;
		}
		break;
	case PLAN_W4_SCAN_RUN:
		if (w4->scan_completed != 0u) {
			w4->done = 1u;
			w4->phase = PLAN_W4_DONE;
			planck_w4_report(w4, 1, 0u, "done");
		} else if (now - w4->phase_started_ms >=
		    PLAN_WIFI_W4_SCAN_TIMEOUT_MS) {
			planck_w4_fail(w4, "scan-timeout");
		}
		break;
	default:
		break;
	}
}

static int
planck_w4_start(struct planck_w3_state *w3)
{
	struct planck_w4_state *w4 = &planck_w4;
	uint64_t seed;
	unsigned int index;

	memset(w4, 0, sizeof(*w4));
	w4->w3 = w3;
	w4->started = 1u;
	w4->started_ms = planck_w4_now_ms();
	w4->summary_ms = w4->started_ms;
	w4->phase_started_ms = w4->started_ms;
	w4->htc_htt = -1;
	w4->htc_wmi = -1;
	seed = w4->started_ms ^ 0x504c414e434b5749ull;
	w4->mac[0] = 0x02u;
	for (index = 1u; index < 6u; index++) {
		seed = seed * 6364136223846793005ull +
		    1442695040888963407ull;
		w4->mac[index] = (uint8_t)(seed >> 40);
	}
	printf("PlanckWifi: W4 start mode=scan t=%u mac=%02x:%02x:%02x:"
	    "%02x:%02x:%02x\n", (unsigned int)w4->started_ms,
	    w4->mac[0], w4->mac[1], w4->mac[2], w4->mac[3],
	    w4->mac[4], w4->mac[5]);
	if (planck_w4_smmu_setup(w4) == 0) {
		planck_w4_fail(w4, "smmu-setup");
		return 0;
	}
	if (planck_w4_ce_power_up(w4) != 0) {
		planck_w4_fail(w4, "ce-power-up");
		return 0;
	}
	planck_w4_htc_init(w4);
	planck_w4_ce_start(w4);
	w4->phase = PLAN_W4_WAIT_READY;
	w4->phase_started_ms = planck_w4_now_ms();
	printf("PlanckWifi: W4 CE start poll=1 phase=wait-ready\n");
	return 1;
}

static void
planck_w4_cleanup(struct planck_w4_state *w4)
{
	if (w4->started == 0u) {
		return;
	}
	if (w4->smmu_active != 0u && w4->failed == 0u &&
	    w4->done == 0u) {
		uint32_t gfsr;
		uint32_t gfsynr0;
		uint32_t fsr;
		uint64_t far;
		uint32_t fsynr;

		planck_w4_smmu_report_faults(w4, &gfsr, &gfsynr0, &fsr,
		    &far, &fsynr);
		printf("PlanckWifi: W4 abort smmu=%08x/%08x/%08x/%llx/%08x\n",
		    gfsr, gfsynr0, fsr, (unsigned long long)far, fsynr);
	}
	planck_w4_smmu_disable(w4);
	if (w4->smmu != 0u) {
		ml_io_unmap((vm_offset_t)w4->smmu,
		    PLANCK_WIFI_APPS_SMMU_SIZE);
		w4->smmu = 0u;
	}
	if (w4->regs_map != 0u) {
		ml_io_unmap((vm_offset_t)w4->regs_map,
		    PLAN_WIFI_W4_CE_MAP_BYTES);
		w4->regs_map = 0u;
		w4->regs = NULL;
	}
	if (w4->shadow_map != 0u) {
		ml_io_unmap((vm_offset_t)w4->shadow_map,
		    PLAN_WIFI_W4_SHADOW_MAP_BYTES);
		w4->shadow_map = 0u;
		w4->shadow = NULL;
	}
	if (w4->pool_map != 0u) {
		ml_io_unmap((vm_offset_t)w4->pool_map,
		    PLANCK_WIFI_SMMU_DMA_MAX_BYTES);
		w4->pool_map = 0u;
		w4->pool = NULL;
	}
	if (w4->pool_alloc != NULL) {
		IOFreeContiguous(w4->pool_alloc,
		    PLANCK_WIFI_SMMU_DMA_MAX_BYTES);
		w4->pool_alloc = NULL;
	}
	if (w4->tables_alloc != NULL) {
		IOFreeContiguous(w4->tables_alloc,
		    PLAN_WIFI_W4_TABLES_ALLOC);
		w4->tables_alloc = NULL;
		w4->tables = NULL;
	}
	printf("PlanckWifi: W4 cleanup phase=%u failed=%u done=%u\n",
	    w4->phase, w4->failed, w4->done);
	w4->started = 0u;
	w4->ce_up = 0u;
}

static int
planck_wifi_usb_firmware(struct planck_wifi_map *maps, uint32_t mode)
{
	struct planck_block_reader block_reader;
	struct planck_fat32_fs fs;
	struct planck_fat32_file boot_directory;
	struct planck_fat32_file mba_file;
	struct planck_fat32_file mpss_file;
	uint64_t esp_lba = 0u;
	uint8_t header_bytes[4096];
	struct planck_elf32_image image;
	uint32_t header_length = 0u;
	int status;

	if (planck_wifi_wait_usb(&esp_lba) != 0) {
		planck_wifi_log("USB ESP not ready");
		return -1;
	}
	block_reader.context = NULL;
	block_reader.read = planck_wifi_esp_block_read;
	status = planck_fat32_config(&fs, &block_reader, 0u,
	    &boot_directory);
	if (status != PLANCK_WIFI_OK) {
		printf("PlanckWifi: ESP fat32=%d lba=%llu\n", status,
		    (unsigned long long)esp_lba);
		return -1;
	}
	status = planck_fat32_find(&fs,
	    "EFI/UniXNU/firmware/wcn3990/qcdsp1v2850.mbn", &mba_file);
	if (status != PLANCK_WIFI_OK) {
		printf("PlanckWifi: MBA file=%d\n", status);
		return -1;
	}
	status = planck_fat32_find(&fs,
	    "EFI/UniXNU/firmware/wcn3990/qcdsp2850.mbn", &mpss_file);
	if (status != PLANCK_WIFI_OK) {
		printf("PlanckWifi: MPSS file=%d\n", status);
		return -1;
	}
	printf("PlanckWifi: firmware MBA=%u MPSS=%u bytes\n",
	    mba_file.bytes, mpss_file.bytes);
	status = planck_wifi_read_elf_header(&fs, &mpss_file,
	    header_bytes, sizeof(header_bytes), &header_length);
	if (status == PLANCK_WIFI_OK) {
		status = planck_elf32_parse(header_bytes, header_length,
		    mpss_file.bytes, &image);
	}
	if (status != PLANCK_WIFI_OK) {
		printf("PlanckWifi: MPSS ELF=%d\n", status);
		return -1;
	}
	printf("PlanckWifi: MPSS segments=%u metadata=%u reloc=%u "
	    "range=%08x-%08x\n", image.segment_count,
	    image.metadata_bytes, image.relocatable,
	    image.min_physical, image.max_physical);
	if (mode < 2u) {
		status = planck_wifi_read_elf_header(&fs, &mba_file,
		    header_bytes, sizeof(header_bytes), &header_length);
		if (status == PLANCK_WIFI_OK) {
			status = planck_elf32_parse(header_bytes,
			    header_length, mba_file.bytes, &image);
		}
		printf("PlanckWifi: MBA ELF=%d metadata=%u\n", status,
		    image.metadata_bytes);
		return status == PLANCK_WIFI_OK ? 0 : -1;
	}
	if (planck_wifi_boot_mba(maps, &fs, &mba_file) != 0) {
		planck_wifi_log("MBA load/ownership failed");
		return -1;
	}
	if (planck_wifi_reset_and_release(maps) != 0) {
		printf("PlanckWifi: MSS reset/boot failed rmb=%08x "
		    "pbl=%08x q6sleep=%08x\n",
		    planck_mmio_read32(maps->rmb,
		    PLANCK_WIFI_RMB_STATUS),
		    planck_mmio_read32(maps->rmb,
		    PLANCK_WIFI_RMB_PBL_STATUS),
		    maps->q6ss != 0u ?
		    planck_mmio_read32(maps->q6ss, 0x3cu) : 0u);
		return -1;
	}
	if (planck_wifi_load_mpss(maps, &fs, &mpss_file) != 0) {
		return -1;
	}
	if (mode < 3u) {
		return 0;
	}
	return planck_wifi_w3_run(maps, &fs, mode);
}

static int
planck_wifi_probe_smem(struct planck_wifi_map *maps)
{
	struct planck_smem_mapping mapping;
	struct planck_smem_reader reader;
	struct planck_smem_layout layout;
	struct planck_smem_item item;
	struct planck_smp2p_state state;
	int status;

	if (planck_wifi_map_register(&maps->smem,
	    PLANCK_WIFI_SMEM_BASE, PLANCK_WIFI_SMEM_SIZE,
	    PLAN_WIFI_MMIO_FLAGS) == NULL) {
		return -1;
	}
	mapping.base = maps->smem;
	reader.context = &mapping;
	reader.bytes = PLANCK_WIFI_SMEM_SIZE;
	reader.read = planck_wifi_smem_read;
	status = planck_smem_parse_layout(&reader, &layout);
	printf("PlanckWifi: smem=%d entries=%u modem=%u global=%u\n",
	    status, layout.count, layout.has_modem,
	    layout.has_global);
	if (status != PLANCK_WIFI_OK) {
		return -1;
	}
	status = planck_smem_find_item(&reader, &layout,
	    PLANCK_WIFI_SMEM_HOST_MODEM, PLANCK_WIFI_SMEM_HOST_APPS,
	    PLANCK_WIFI_SMP2P_ITEM_IN, &item);
	if (status == PLANCK_WIFI_OK) {
		status = planck_smp2p_parse_inbound(&reader, &item,
		    &state);
		printf("PlanckWifi: smp2p=%d item=%u bytes=%u state=%08x\n",
		    status, PLANCK_WIFI_SMP2P_ITEM_IN, item.bytes,
		    state.state);
	}
	return status == PLANCK_WIFI_OK ? 0 : -1;
}

static int
planck_wifi_run(uint32_t mode)
{
	struct planck_wifi_map maps;
	int result = -1;

	memset(&maps, 0, sizeof(maps));
	printf("PlanckWifi: start mode=%u\n", mode);
	if (planck_wifi_probe_smem(&maps) != 0 ||
	    planck_wifi_probe_smmu(&maps) != 0 ||
	    planck_wifi_prepare_clocks(&maps, mode) != 0) {
		goto out;
	}
	if (mode >= 2u &&
	    (planck_wifi_allocate_metadata_work(&maps) != 0 ||
	    planck_wifi_program_rpmh(&maps) != 0)) {
		planck_wifi_log("RPMh/ownership setup failed");
		goto out;
	}
	result = planck_wifi_usb_firmware(&maps, mode);
out:
	if (maps.metadata_work != NULL) {
		IOFreeContiguous(maps.metadata_work, 4096u);
	}
	if (maps.rmtfs != 0u) {
		ml_io_unmap((vm_offset_t)maps.rmtfs,
		    PLANCK_WIFI_RMTFS_SIZE);
	}
	if (maps.apcs != 0u) {
		ml_io_unmap((vm_offset_t)maps.apcs,
		    PLANCK_WIFI_APSS_SHARED_SIZE);
	}
	if (maps.pdc != 0u) {
		ml_io_unmap((vm_offset_t)maps.pdc,
		    PLANCK_WIFI_PDC_RESET_SIZE);
	}
	if (maps.aoss != 0u) {
		ml_io_unmap((vm_offset_t)maps.aoss,
		    PLANCK_WIFI_AOSS_RESET_SIZE);
	}
	if (maps.rmb != 0u) {
		ml_io_unmap((vm_offset_t)maps.rmb, PLANCK_WIFI_RMB_SIZE);
	}
	if (maps.q6ss != 0u) {
		ml_io_unmap((vm_offset_t)maps.q6ss, PLANCK_WIFI_Q6SS_SIZE);
	}
	if (maps.rsc != 0u) {
		ml_io_unmap((vm_offset_t)maps.rsc, PLANCK_WIFI_RSC_SIZE);
	}
	if (maps.cmd_db != 0u) {
		ml_io_unmap((vm_offset_t)maps.cmd_db,
		    PLANCK_WIFI_CMD_DB_SIZE);
	}
	if (maps.gcc != 0u) {
		ml_io_unmap((vm_offset_t)maps.gcc, PLANCK_WIFI_GCC_SIZE);
	}
	if (maps.smmu != 0u) {
		ml_io_unmap((vm_offset_t)maps.smmu,
		    PLANCK_WIFI_APPS_SMMU_SIZE);
	}
	if (maps.smem != 0u) {
		ml_io_unmap((vm_offset_t)maps.smem, PLANCK_WIFI_SMEM_SIZE);
	}
	printf("PlanckWifi: done result=%d\n", result);
	return result;
}

static void
planck_wifi_thread(void *argument, wait_result_t wait_result)
{
	struct planck_wifi_thread_state *state = argument;
	uint32_t mode = state != NULL ? state->mode : 0u;

	(void)wait_result;
	(void)planck_wifi_run(mode);
	thread_terminate(current_thread());
}

void
planck_wifi_boot(void)
{
	static struct planck_wifi_thread_state state;
	static volatile uint32_t started;
	uint32_t mode = 0u;
	thread_t thread = THREAD_NULL;

	if (__atomic_exchange_n(&started, 1u, __ATOMIC_ACQ_REL) != 0u) {
		return;
	}
	if (!PE_parse_boot_argn("planck-wifi", &mode, sizeof(mode)) ||
	    mode == 0u) {
		return;
	}
	if (mode > 4u) {
		mode = 4u;
	}
	state.mode = mode;
	if (kernel_thread_start(planck_wifi_thread, &state, &thread) ==
	    KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		planck_wifi_log("failed to start kernel thread");
	}
}
