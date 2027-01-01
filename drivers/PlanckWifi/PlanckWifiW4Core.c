#include "PlanckWifiCore.h"

#include <string.h>

static uint16_t
planck_w4_get16(const uint8_t *bytes)
{
	return (uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8);
}

static uint32_t
planck_w4_get32(const uint8_t *bytes)
{
	return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
	    ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static void
planck_w4_put16(uint8_t *bytes, uint16_t value)
{
	bytes[0] = (uint8_t)value;
	bytes[1] = (uint8_t)(value >> 8);
}

static void
planck_w4_put32(uint8_t *bytes, uint32_t value)
{
	bytes[0] = (uint8_t)value;
	bytes[1] = (uint8_t)(value >> 8);
	bytes[2] = (uint8_t)(value >> 16);
	bytes[3] = (uint8_t)(value >> 24);
}

static void
planck_w4_put64(uint8_t *bytes, uint64_t value)
{
	planck_w4_put32(bytes, (uint32_t)value);
	planck_w4_put32(bytes + 4u, (uint32_t)(value >> 32));
}

int
planck_wifi_smmu_init(struct planck_wifi_smmu_tables *tables,
	uint64_t l1_pa, uint64_t l2_pa,
	const uint64_t l3_pa[PLANCK_WIFI_SMMU_L3_PAGES])
{
	uint64_t all[2u + PLANCK_WIFI_SMMU_L3_PAGES];
	size_t total = 2u + PLANCK_WIFI_SMMU_L3_PAGES;
	size_t index;
	size_t other;

	if (tables == NULL || l3_pa == NULL) {
		return PLANCK_WIFI_FORMAT;
	}
	all[0] = l1_pa;
	all[1] = l2_pa;
	for (index = 0u; index < PLANCK_WIFI_SMMU_L3_PAGES; index++) {
		all[2u + index] = l3_pa[index];
	}
	for (index = 0u; index < total; index++) {
		if (all[index] == 0u ||
		    (all[index] & (PLANCK_WIFI_SMMU_PAGE_SIZE - 1u)) != 0u ||
		    (all[index] & ~PLANCK_WIFI_SMMU_PTE_ADDR_MASK) != 0u) {
			return PLANCK_WIFI_FORMAT;
		}
		for (other = index + 1u; other < total; other++) {
			if (all[index] == all[other]) {
				return PLANCK_WIFI_FORMAT;
			}
		}
	}
	memset(tables, 0, sizeof(*tables));
	tables->l1_pa = l1_pa;
	tables->l2_pa = l2_pa;
	for (index = 0u; index < PLANCK_WIFI_SMMU_L3_PAGES; index++) {
		tables->l3_pa[index] = l3_pa[index];
	}
	return PLANCK_WIFI_OK;
}

int
planck_wifi_smmu_map(struct planck_wifi_smmu_tables *tables,
	uint32_t iova_base, uint64_t pa_base, uint32_t bytes,
	uint32_t attr_index)
{
	uint64_t iova_end;
	uint64_t pa_end;
	uint32_t offset;
	uint32_t l1_index;

	if (tables == NULL || bytes == 0u ||
	    (bytes & (PLANCK_WIFI_SMMU_PAGE_SIZE - 1u)) != 0u ||
	    bytes > PLANCK_WIFI_SMMU_DMA_MAX_BYTES ||
	    (iova_base & (PLANCK_WIFI_SMMU_PAGE_SIZE - 1u)) != 0u ||
	    (pa_base & (PLANCK_WIFI_SMMU_PAGE_SIZE - 1u)) != 0u ||
	    attr_index > PLANCK_WIFI_SMMU_ATTR_INDEX_MASK ||
	    iova_base < PLANCK_WIFI_SMMU_IOVA_BASE) {
		return PLANCK_WIFI_FORMAT;
	}
	iova_end = (uint64_t)iova_base + bytes;
	if (iova_end > (uint64_t)PLANCK_WIFI_SMMU_IOVA_BASE +
	    PLANCK_WIFI_SMMU_DMA_MAX_BYTES) {
		return PLANCK_WIFI_FORMAT;
	}
	pa_end = pa_base + bytes;
	if (pa_end < pa_base || pa_end > 0x0001000000000000ull ||
	    (pa_base & ~PLANCK_WIFI_SMMU_PTE_ADDR_MASK) != 0u) {
		return PLANCK_WIFI_FORMAT;
	}
	l1_index = (uint32_t)(PLANCK_WIFI_SMMU_IOVA_BASE >> 30);
	if (l1_index >= 512u) {
		return PLANCK_WIFI_FORMAT;
	}
	tables->l1[l1_index] =
	    (tables->l2_pa & PLANCK_WIFI_SMMU_PTE_ADDR_MASK) |
	    PLANCK_WIFI_SMMU_TABLE_DESCRIPTOR;
	for (offset = 0u; offset < bytes;
	    offset += PLANCK_WIFI_SMMU_PAGE_SIZE) {
		uint64_t iova = (uint64_t)iova_base + offset;
		uint64_t pa = pa_base + offset;
		uint32_t l2_index = (uint32_t)((iova >> 21) & 0x1ffu);
		uint32_t l3_page = (uint32_t)(
		    (iova - PLANCK_WIFI_SMMU_IOVA_BASE) / 0x00200000ull);
		uint32_t l3_index = (uint32_t)((iova >> 12) & 0x1ffu);
		uint64_t pte;

		if (l3_page >= PLANCK_WIFI_SMMU_L3_PAGES) {
			return PLANCK_WIFI_FORMAT;
		}
		tables->l2[l2_index] =
		    (tables->l3_pa[l3_page] &
		    PLANCK_WIFI_SMMU_PTE_ADDR_MASK) |
		    PLANCK_WIFI_SMMU_TABLE_DESCRIPTOR;
		pte = (pa & PLANCK_WIFI_SMMU_PTE_ADDR_MASK) |
		    PLANCK_WIFI_SMMU_PTE_VALID |
		    PLANCK_WIFI_SMMU_PTE_TABLE_OR_PAGE |
		    PLANCK_WIFI_SMMU_PTE_AF |
		    PLANCK_WIFI_SMMU_PTE_SH_INNER |
		    PLANCK_WIFI_SMMU_PTE_NG |
		    PLANCK_WIFI_SMMU_PTE_AP_UNPRIV |
		    PLANCK_WIFI_SMMU_PTE_PXN | PLANCK_WIFI_SMMU_PTE_UXN |
		    ((uint64_t)attr_index << 2);
		tables->l3[l3_page][l3_index] = pte;
	}
	return PLANCK_WIFI_OK;
}

int
planck_wifi_smmu_translate(
	const struct planck_wifi_smmu_tables *tables, uint32_t iova,
	uint64_t *pa)
{
	uint64_t entry;
	uint64_t iova64 = iova;
	uint32_t l1_index;
	uint32_t l2_index;
	uint32_t l3_page;
	uint32_t l3_index;

	if (tables == NULL || pa == NULL ||
	    iova < PLANCK_WIFI_SMMU_IOVA_BASE ||
	    iova64 >= (uint64_t)PLANCK_WIFI_SMMU_IOVA_BASE +
	    PLANCK_WIFI_SMMU_DMA_MAX_BYTES) {
		return PLANCK_WIFI_BOUNDS;
	}
	l1_index = (uint32_t)(PLANCK_WIFI_SMMU_IOVA_BASE >> 30);
	entry = tables->l1[l1_index];
	if ((entry & PLANCK_WIFI_SMMU_TABLE_DESCRIPTOR) !=
	    PLANCK_WIFI_SMMU_TABLE_DESCRIPTOR ||
	    (entry & PLANCK_WIFI_SMMU_PTE_ADDR_MASK) != tables->l2_pa) {
		return PLANCK_WIFI_ABSENT;
	}
	l2_index = (uint32_t)((iova64 >> 21) & 0x1ffu);
	l3_page = (uint32_t)((iova64 - PLANCK_WIFI_SMMU_IOVA_BASE) /
	    0x00200000ull);
	if (l3_page >= PLANCK_WIFI_SMMU_L3_PAGES) {
		return PLANCK_WIFI_ABSENT;
	}
	entry = tables->l2[l2_index];
	if ((entry & PLANCK_WIFI_SMMU_TABLE_DESCRIPTOR) !=
	    PLANCK_WIFI_SMMU_TABLE_DESCRIPTOR ||
	    (entry & PLANCK_WIFI_SMMU_PTE_ADDR_MASK) !=
	    tables->l3_pa[l3_page]) {
		return PLANCK_WIFI_ABSENT;
	}
	l3_index = (uint32_t)((iova64 >> 12) & 0x1ffu);
	entry = tables->l3[l3_page][l3_index];
	if ((entry & PLANCK_WIFI_SMMU_PTE_VALID) == 0u) {
		return PLANCK_WIFI_ABSENT;
	}
	*pa = (entry & PLANCK_WIFI_SMMU_PTE_ADDR_MASK) | (iova & 0xfffu);
	return PLANCK_WIFI_OK;
}

int
planck_wifi_smmu_smr_matches(uint32_t smr, uint16_t sid)
{
	uint32_t mask;

	if ((smr & PLANCK_WIFI_SMMU_SMR_VALID) == 0u) {
		return 0;
	}
	mask = (smr >> PLANCK_WIFI_SMMU_SMR_MASK_SHIFT) &
	    PLANCK_WIFI_SMMU_SMR_ID_MASK;
	return ((((uint32_t)sid ^ smr) & ~mask &
	    PLANCK_WIFI_SMMU_SMR_ID_MASK) == 0u) ? 1 : 0;
}

int
planck_wifi_smmu_scan_init(struct planck_wifi_smmu_scan *scan,
	uint32_t scr0, uint32_t id0, uint32_t id1, uint32_t id2)
{
	uint32_t nsmrg;
	uint32_t numcb;
	uint32_t numpage;
	uint32_t pgshift;
	uint32_t gr1;
	uint32_t last_base;

	if (scan == NULL) {
		return PLANCK_WIFI_FORMAT;
	}
	memset(scan, 0, sizeof(*scan));
	scan->scr0 = scr0;
	scan->id0 = id0;
	scan->id1 = id1;
	scan->id2 = id2;
	scan->free_smr = -1;
	scan->free_cb = -1;
	scan->match_index = 0xffffffffu;
	nsmrg = id0 & PLANCK_WIFI_SMMU_ID0_NUMSMRG_MASK;
	if (nsmrg > PLANCK_WIFI_SMMU_MAX_STREAMS) {
		nsmrg = PLANCK_WIFI_SMMU_MAX_STREAMS;
	}
	numcb = id1 & PLANCK_WIFI_SMMU_ID1_NUMCB_MASK;
	pgshift = (id1 & PLANCK_WIFI_SMMU_ID1_PAGESIZE) != 0u ? 16u : 12u;
	numpage = 1u << (((id1 >> PLANCK_WIFI_SMMU_ID1_NUMPAGENDXB_SHIFT) &
	    PLANCK_WIFI_SMMU_ID1_NUMPAGENDXB_MASK) + 1u);
	gr1 = 1u << pgshift;
	scan->nsmrg = nsmrg;
	scan->numcb = numcb;
	scan->pgshift = pgshift;
	scan->numpage = numpage;
	scan->gr1_offset = gr1;
	scan->layout_valid = 0u;
	if (numcb == 0u || numcb > PLANCK_WIFI_SMMU_MAX_CB ||
	    nsmrg == 0u) {
		return PLANCK_WIFI_OK;
	}
	last_base = (numpage + numcb - 1u) << pgshift;
	if (last_base < (numpage << pgshift) ||
	    last_base + 0x100u > PLANCK_WIFI_SMMU_SIZE ||
	    gr1 + PLANCK_WIFI_SMMU_GR1_CBA2R(numcb) >
	    PLANCK_WIFI_SMMU_SIZE) {
		return PLANCK_WIFI_OK;
	}
	scan->layout_valid = 1u;
	return PLANCK_WIFI_OK;
}

void
planck_wifi_smmu_scan_smr(struct planck_wifi_smmu_scan *scan,
	uint32_t index, uint32_t smr, uint32_t s2cr)
{
	uint32_t type;
	uint32_t cb;

	if (scan == NULL || index >= scan->nsmrg) {
		return;
	}
	if ((smr & PLANCK_WIFI_SMMU_SMR_VALID) == 0u) {
		if (scan->free_smr < 0) {
			scan->free_smr = (int32_t)index;
			scan->free_smr_s2cr = s2cr;
		}
		return;
	}
	scan->valid_smrs++;
	if (planck_wifi_smmu_smr_matches(smr,
	    (uint16_t)PLANCK_WIFI_SMMU_SID)) {
		if (scan->matching_smrs == 0u) {
			scan->match_index = index;
			scan->match_smr = smr;
			scan->match_s2cr = s2cr;
			scan->match_type = (s2cr >>
			    PLANCK_WIFI_SMMU_S2CR_TYPE_SHIFT) &
			    PLANCK_WIFI_SMMU_S2CR_TYPE_MASK;
			scan->match_cb = s2cr &
			    PLANCK_WIFI_SMMU_S2CR_CBNDX_MASK;
		}
		scan->matching_smrs++;
	}
	type = (s2cr >> PLANCK_WIFI_SMMU_S2CR_TYPE_SHIFT) &
	    PLANCK_WIFI_SMMU_S2CR_TYPE_MASK;
	if (type == PLANCK_WIFI_SMMU_TYPE_TRANSLATE) {
		cb = s2cr & PLANCK_WIFI_SMMU_S2CR_CBNDX_MASK;
		if (cb < PLANCK_WIFI_SMMU_MAX_CB) {
			scan->cb_used[cb >> 5] |= 1u << (cb & 31u);
		}
	}
}

void
planck_wifi_smmu_scan_cb(struct planck_wifi_smmu_scan *scan,
	uint32_t cb, uint32_t cbar, uint32_t cba2r, uint32_t sctlr)
{
	(void)cba2r;
	if (scan == NULL || cb >= scan->numcb ||
	    cb >= PLANCK_WIFI_SMMU_MAX_CB) {
		return;
	}
	scan->cb_scanned++;
	if (cbar != 0u || (sctlr & PLANCK_WIFI_SMMU_SCTLR_M) != 0u) {
		scan->cb_busy[cb >> 5] |= 1u << (cb & 31u);
	}
}

uint32_t
planck_wifi_smmu_scan_cb_base(
	const struct planck_wifi_smmu_scan *scan, uint32_t cb)
{
	if (scan == NULL || scan->layout_valid == 0u ||
	    cb >= scan->numcb) {
		return 0u;
	}
	return (scan->numpage + cb) << scan->pgshift;
}

void
planck_wifi_smmu_scan_finish(struct planck_wifi_smmu_scan *scan)
{
	uint32_t cb;

	if (scan == NULL) {
		return;
	}
	scan->free_cb = -1;
	if (scan->layout_valid == 0u) {
		return;
	}
	for (cb = 0u; cb < scan->numcb; cb++) {
		uint32_t word = cb >> 5;
		uint32_t bit = 1u << (cb & 31u);

		if ((scan->cb_used[word] & bit) == 0u &&
		    (scan->cb_busy[word] & bit) == 0u) {
			scan->free_cb = (int32_t)cb;
			return;
		}
	}
}

int
planck_wifi_smmu_config_build(struct planck_wifi_smmu_config *config,
	uint32_t smr_index, uint32_t cb, uint64_t l1_pa)
{
	if (config == NULL ||
	    smr_index >= PLANCK_WIFI_SMMU_MAX_STREAMS ||
	    cb >= PLANCK_WIFI_SMMU_MAX_CB || l1_pa == 0u ||
	    (l1_pa & (PLANCK_WIFI_SMMU_PAGE_SIZE - 1u)) != 0u ||
	    (l1_pa & ~PLANCK_WIFI_SMMU_PTE_ADDR_MASK) != 0u) {
		return PLANCK_WIFI_FORMAT;
	}
	memset(config, 0, sizeof(*config));
	config->cbar = PLANCK_WIFI_SMMU_CBAR_S1;
	config->cba2r = PLANCK_WIFI_SMMU_CBA2R_VA64;
	config->tcr = PLANCK_WIFI_SMMU_TCR_S1;
	config->tcr2 = PLANCK_WIFI_SMMU_TCR2_S1;
	config->mair0 = PLANCK_WIFI_SMMU_MAIR0_S1;
	config->mair1 = PLANCK_WIFI_SMMU_MAIR1_S1;
	config->sctlr = PLANCK_WIFI_SMMU_SCTLR_S1;
	config->smr = PLANCK_WIFI_SMMU_SMR_WLAN;
	config->s2cr = cb & PLANCK_WIFI_SMMU_S2CR_CBNDX_MASK;
	config->ttbr0 = (l1_pa & PLANCK_WIFI_SMMU_PTE_ADDR_MASK) |
	    ((uint64_t)(cb & 0xffu) << 48);
	return PLANCK_WIFI_OK;
}

const struct planck_wifi_ce_host_cfg planck_wifi_ce_host_cfg[] = {
	{ 0u, 16u, 2048u, 0u, 1u },
	{ 0u, 0u, 2048u, 512u, 2u },
	{ 0u, 0u, 2048u, 64u, 2u },
	{ 0u, 32u, 2048u, 0u, 1u },
	{ PLANCK_WIFI_CE_ATTR_DIS_INTR, 2048u, 256u, 0u, 1u },
	{ 0u, 0u, 512u, 512u, 2u },
	{ 0u, 0u, 0u, 0u, 0u },
	{ 0u, 2u, 2048u, 2u, 0u },
	{ 0u, 0u, 2048u, 128u, 0u },
	{ 0u, 0u, 2048u, 64u, 2u },
	{ 0u, 0u, 2048u, 64u, 2u },
	{ 0u, 0u, 2048u, 64u, 2u }
};
const size_t planck_wifi_ce_host_cfg_count =
    sizeof(planck_wifi_ce_host_cfg) / sizeof(planck_wifi_ce_host_cfg[0]);

void
planck_wifi_ce_desc_build(uint8_t desc[PLANCK_WIFI_CE_DESC_BYTES],
	uint32_t iova, uint16_t bytes, uint16_t flags, int gather)
{
	if (desc == NULL) {
		return;
	}
	memset(desc, 0, PLANCK_WIFI_CE_DESC_BYTES);
	planck_w4_put32(desc + 0u, iova);
	planck_w4_put32(desc + 4u,
	    gather != 0 ? PLANCK_WIFI_CE_DESC_HIGH_GATHER : 0u);
	planck_w4_put16(desc + 8u, bytes);
	planck_w4_put16(desc + 10u, flags);
}

int
planck_wifi_htc_service_map(uint16_t service, uint8_t *uplink,
	uint8_t *downlink)
{
	static const struct {
		uint16_t service;
		uint8_t direction;
		uint8_t pipe;
	} services[] = {
		{ 0x0104u, 2u, 3u }, { 0x0104u, 1u, 2u },
		{ 0x0102u, 2u, 3u }, { 0x0102u, 1u, 2u },
		{ 0x0101u, 2u, 3u }, { 0x0101u, 1u, 2u },
		{ 0x0103u, 2u, 3u }, { 0x0103u, 1u, 2u },
		{ 0x0100u, 2u, 3u }, { 0x0100u, 1u, 2u },
		{ 0x0001u, 2u, 0u }, { 0x0001u, 1u, 2u },
		{ 0xfe00u, 2u, 0u }, { 0xfe00u, 1u, 2u },
		{ 0x0300u, 2u, 4u }, { 0x0300u, 1u, 1u },
		{ 0xfe00u, 2u, 5u }, { 0x0301u, 1u, 9u },
		{ 0x0302u, 1u, 10u }, { 0x0600u, 1u, 11u },
		{ 0x0000u, 0u, 0u }
	};
	int up = 0;
	int down = 0;
	size_t index;

	if (uplink == NULL || downlink == NULL) {
		return PLANCK_WIFI_FORMAT;
	}
	*uplink = 0xffu;
	*downlink = 0xffu;
	for (index = 0u; index < sizeof(services) / sizeof(services[0]);
	    index++) {
		if (services[index].service != service ||
		    services[index].direction == 0u) {
			continue;
		}
		if (services[index].direction == 1u ||
		    services[index].direction == 3u) {
			*downlink = services[index].pipe;
			down = 1;
		}
		if (services[index].direction == 2u ||
		    services[index].direction == 3u) {
			*uplink = services[index].pipe;
			up = 1;
		}
	}
	return (up != 0 && down != 0) ? PLANCK_WIFI_OK :
	    PLANCK_WIFI_UNSUPPORTED;
}

int
planck_wifi_htc_parse_ready(const uint8_t *data, size_t length,
	struct planck_wifi_htc_ready *ready)
{
	if (data == NULL || ready == NULL || length < 8u ||
	    planck_w4_get16(data) != PLANCK_WIFI_HTC_MSG_READY) {
		return PLANCK_WIFI_FORMAT;
	}
	memset(ready, 0, sizeof(*ready));
	ready->credit_count = planck_w4_get16(data + 2u);
	ready->credit_size = planck_w4_get16(data + 4u);
	ready->max_endpoints = data[6];
	if (ready->credit_size == 0u || ready->max_endpoints == 0u) {
		return PLANCK_WIFI_FORMAT;
	}
	if (length >= 12u) {
		ready->extended = 1u;
		ready->version = data[8];
		ready->bundle = data[9] < 32u ? data[9] : 32u;
		ready->alt_credit_size =
		    planck_w4_get16(data + 10u) & 0xfffu;
	}
	return PLANCK_WIFI_OK;
}

int
planck_wifi_htc_parse_connect(const uint8_t *data, size_t length,
	uint16_t service, struct planck_wifi_htc_connect *connect)
{
	if (data == NULL || connect == NULL || length < 8u ||
	    planck_w4_get16(data) !=
	    PLANCK_WIFI_HTC_MSG_CONNECT_SERVICE_RESP ||
	    planck_w4_get16(data + 2u) != service) {
		return PLANCK_WIFI_FORMAT;
	}
	memset(connect, 0, sizeof(*connect));
	connect->status = data[4];
	connect->endpoint = data[5];
	connect->max_len = planck_w4_get16(data + 6u);
	return PLANCK_WIFI_OK;
}

size_t
planck_wifi_htc_build_connect(uint8_t *out, size_t capacity,
	uint16_t service, uint16_t total_credits)
{
	uint16_t flags;

	if (out == NULL || capacity < 8u) {
		return 0u;
	}
	memset(out, 0, 8u);
	out[0] = PLANCK_WIFI_HTC_MSG_CONNECT_SERVICE;
	out[2] = (uint8_t)service;
	out[3] = (uint8_t)(service >> 8);
	flags = (uint16_t)((service == PLANCK_WIFI_HTC_SERVICE_WMI ?
	    (uint8_t)total_credits : 0u) << 8);
	if (service != PLANCK_WIFI_HTC_SERVICE_WMI) {
		flags |= 1u << 3;
	}
	planck_w4_put16(out + 4u, flags);
	return 8u;
}

size_t
planck_wifi_htc_build_setup_complete(uint8_t *out, size_t capacity)
{
	if (out == NULL || capacity < 12u) {
		return 0u;
	}
	memset(out, 0, 12u);
	out[0] = PLANCK_WIFI_HTC_MSG_SETUP_COMPLETE_EX;
	return 12u;
}

size_t
planck_wifi_htc_build_send(uint8_t *out, size_t capacity,
	uint8_t endpoint, uint8_t flags, uint8_t sequence,
	const uint8_t *payload, uint32_t bytes)
{
	if (out == NULL ||
	    capacity < PLANCK_WIFI_HTC_HEADER_BYTES + bytes ||
	    bytes > PLANCK_WIFI_HTC_MAX_TX_BYTES -
	    PLANCK_WIFI_HTC_HEADER_BYTES ||
	    (bytes != 0u && payload == NULL)) {
		return 0u;
	}
	out[0] = endpoint;
	out[1] = flags;
	planck_w4_put16(out + 2u, (uint16_t)bytes);
	out[4] = 0u;
	out[5] = sequence;
	out[6] = 0u;
	out[7] = 0u;
	if (bytes != 0u) {
		memcpy(out + PLANCK_WIFI_HTC_HEADER_BYTES, payload, bytes);
	}
	return PLANCK_WIFI_HTC_HEADER_BYTES + bytes;
}

int
planck_wifi_htc_parse_rx(const uint8_t *data, size_t length,
	uint32_t endpoint_count, int32_t *credits,
	struct planck_wifi_htc_rx_info *info)
{
	uint32_t payload_bytes;
	uint32_t trailer = 0u;
	const uint8_t *record;
	uint32_t left;

	if (data == NULL || info == NULL || endpoint_count == 0u ||
	    endpoint_count > PLANCK_WIFI_HTC_MAX_ENDPOINTS ||
	    length < PLANCK_WIFI_HTC_HEADER_BYTES) {
		return PLANCK_WIFI_FORMAT;
	}
	memset(info, 0, sizeof(*info));
	info->endpoint = data[0];
	info->flags = data[1];
	info->length = planck_w4_get16(data + 2u);
	if (info->endpoint >= endpoint_count ||
	    info->length > PLANCK_WIFI_HTC_MAX_RX_BYTES -
	    PLANCK_WIFI_HTC_HEADER_BYTES ||
	    length - PLANCK_WIFI_HTC_HEADER_BYTES < info->length) {
		return PLANCK_WIFI_FORMAT;
	}
	if ((info->flags & PLANCK_WIFI_HTC_FLAG_TRAILER) != 0u) {
		trailer = data[4];
		info->trailer = (uint16_t)trailer;
		if (trailer < 4u || trailer > info->length) {
			return PLANCK_WIFI_FORMAT;
		}
		record = data + PLANCK_WIFI_HTC_HEADER_BYTES +
		    info->length - trailer;
		left = trailer;
		while (left != 0u) {
			uint32_t record_length;

			if (left < 4u) {
				return PLANCK_WIFI_FORMAT;
			}
			record_length = record[1];
			if (record_length > left - 4u) {
				return PLANCK_WIFI_FORMAT;
			}
			if (record[0] == 1u && credits != NULL) {
				uint32_t at;

				for (at = 0u; at + 4u <= record_length;
				    at += 4u) {
					uint8_t endpoint = record[4u + at];
					uint8_t added = record[5u + at];

					if (endpoint >= endpoint_count) {
						break;
					}
					credits[endpoint] += added;
				}
			}
			left -= 4u + record_length;
			record += 4u + record_length;
		}
	}
	if (info->length <= trailer) {
		info->payload = data + PLANCK_WIFI_HTC_HEADER_BYTES;
		info->payload_length = 0u;
		return PLANCK_WIFI_OK;
	}
	payload_bytes = info->length - trailer;
	info->payload = data + PLANCK_WIFI_HTC_HEADER_BYTES;
	info->payload_length = payload_bytes;
	return PLANCK_WIFI_OK;
}

const uint8_t *
planck_wifi_wmi_tlv(const uint8_t *data, uint32_t length, uint16_t tag,
	unsigned int nth, uint16_t *out_length)
{
	uint32_t at = 0u;
	unsigned int seen = 0u;

	if (data == NULL) {
		return NULL;
	}
	while (at <= length && length - at >= 4u) {
		uint16_t tlv_length = planck_w4_get16(data + at);
		uint16_t tlv_tag = planck_w4_get16(data + at + 2u);
		uint32_t step;

		if ((uint32_t)tlv_length > length - at - 4u) {
			return NULL;
		}
		if (tlv_tag == tag && seen++ == nth) {
			if (out_length != NULL) {
				*out_length = tlv_length;
			}
			return data + at + 4u;
		}
		step = 4u + (((uint32_t)tlv_length + 3u) & ~3u);
		if (step > length - at) {
			break;
		}
		at += step;
	}
	return NULL;
}

int
planck_wifi_wmi_event_id(const uint8_t *data, size_t length, uint32_t *id,
	const uint8_t **payload, uint32_t *payload_length)
{
	if (data == NULL || id == NULL || length < 4u ||
	    length > UINT32_MAX) {
		return PLANCK_WIFI_FORMAT;
	}
	*id = planck_w4_get32(data) & 0x00ffffffu;
	if (payload != NULL) {
		*payload = data + 4u;
	}
	if (payload_length != NULL) {
		*payload_length = (uint32_t)length - 4u;
	}
	return PLANCK_WIFI_OK;
}

int
planck_wifi_wmi_parse_service_ready(const uint8_t *data, size_t length,
	struct planck_wifi_wmi_service_ready *ready)
{
	const uint8_t *event;
	const uint8_t *reg;
	const uint8_t *mem = NULL;
	const uint8_t *service;
	uint16_t event_length = 0u;
	uint16_t reg_length = 0u;
	uint16_t mem_length = 0u;
	uint16_t service_length = 0u;
	unsigned int nth;
	uint32_t requests;
	uint32_t index;

	if (data == NULL || ready == NULL || length > UINT32_MAX) {
		return PLANCK_WIFI_FORMAT;
	}
	memset(ready, 0, sizeof(*ready));
	event = planck_wifi_wmi_tlv(data, (uint32_t)length,
	    PLANCK_WIFI_WMI_TLV_SERVICE_READY, 0u, &event_length);
	reg = planck_wifi_wmi_tlv(data, (uint32_t)length,
	    PLANCK_WIFI_WMI_TLV_REG_CAPS, 0u, &reg_length);
	service = planck_wifi_wmi_tlv(data, (uint32_t)length, 16u, 0u,
	    &service_length);
	for (nth = 0u;; nth++) {
		uint16_t found_length = 0u;
		const uint8_t *found = planck_wifi_wmi_tlv(data,
		    (uint32_t)length, 18u, nth, &found_length);

		if (found == NULL) {
			break;
		}
		mem = found;
		mem_length = found_length;
	}
	if (event == NULL || event_length < 4u * 21u || reg == NULL ||
	    reg_length < 4u * 9u || mem == NULL || service == NULL) {
		return PLANCK_WIFI_FORMAT;
	}
	ready->fw_build = planck_w4_get32(event + 0u);
	ready->abi_version = planck_w4_get32(event + 4u);
	ready->abi_minor = planck_w4_get32(event + 8u);
	ready->abi_valid =
	    (planck_w4_get32(event + 4u) == PLANCK_WIFI_WMI_ABI_VER0 &&
	    planck_w4_get32(event + 12u) == PLANCK_WIFI_WMI_ABI_NS0 &&
	    planck_w4_get32(event + 16u) == PLANCK_WIFI_WMI_ABI_NS1 &&
	    planck_w4_get32(event + 20u) == 0u &&
	    planck_w4_get32(event + 24u) == 0u) ? 1u : 0u;
	ready->service_words = service_length / 4u;
	ready->rx_full_reorder = (ready->service_words > 16u &&
	    ((planck_w4_get32(service + 16u * 4u) >> 1) & 1u) != 0u) ?
	    1u : 0u;
	ready->regdomain = planck_w4_get32(reg + 0u);
	ready->reg_2g_low = planck_w4_get32(reg + 20u);
	ready->reg_2g_high = planck_w4_get32(reg + 24u);
	ready->reg_5g_low = planck_w4_get32(reg + 28u);
	ready->reg_5g_high = planck_w4_get32(reg + 32u);
	requests = planck_w4_get32(event + 72u);
	ready->scan_channels = planck_w4_get32(event + 76u);
	ready->board_id = planck_w4_get32(event + 80u);
	ready->num_mem_requests = requests;
	if (requests > PLANCK_WIFI_WMI_MAX_MEM_REQUESTS) {
		return PLANCK_WIFI_BOUNDS;
	}
	for (index = 0u; index < requests; index++) {
		uint16_t request_length = 0u;
		const uint8_t *request = planck_wifi_wmi_tlv(mem,
		    mem_length, PLANCK_WIFI_WMI_TLV_MEM_REQ, index,
		    &request_length);
		uint32_t flags;
		uint32_t units;

		if (request == NULL || request_length < 16u) {
			return PLANCK_WIFI_FORMAT;
		}
		ready->requests[index].id =
		    planck_w4_get32(request + 0u);
		ready->requests[index].unit_size =
		    planck_w4_get32(request + 4u);
		flags = planck_w4_get32(request + 8u);
		units = planck_w4_get32(request + 12u);
		if ((flags & 4u) != 0u || (flags & 2u) != 0u) {
			units = 33u + 1u;
		} else if ((flags & 1u) != 0u) {
			units = 4u + 1u;
		}
		ready->requests[index].flags = flags;
		ready->requests[index].units = units;
	}
	return PLANCK_WIFI_OK;
}

int
planck_wifi_wmi_parse_service_available(const uint8_t *data, size_t length,
	int *ack_rssi, int *extend_address)
{
	uint16_t tlv_length;
	uint32_t count;
	uint32_t words;
	uint32_t word;
	uint32_t bit;
	const uint8_t *value;

	if (ack_rssi != NULL) {
		*ack_rssi = 0;
	}
	if (extend_address != NULL) {
		*extend_address = 0;
	}
	if (data == NULL || length < 16u) {
		return PLANCK_WIFI_FORMAT;
	}
	tlv_length = planck_w4_get16(data);
	if (tlv_length < 8u || 4u + (uint32_t)tlv_length > length) {
		return PLANCK_WIFI_FORMAT;
	}
	value = data + 4u;
	count = planck_w4_get32(value);
	words = (tlv_length - 4u) / 4u;
	if (count == 0u || words < 2u) {
		return PLANCK_WIFI_FORMAT;
	}
	word = 1u + (174u - 128u) / 32u;
	bit = (174u - 128u) % 32u;
	if ((174u - 128u) / 32u < count && word < words &&
	    ((planck_w4_get32(value + 4u * word) >> bit) & 1u) != 0u) {
		if (ack_rssi != NULL) {
			*ack_rssi = 1;
		}
	}
	word = 1u + (179u - 128u) / 32u;
	bit = (179u - 128u) % 32u;
	if ((179u - 128u) / 32u < count && word < words &&
	    ((planck_w4_get32(value + 4u * word) >> bit) & 1u) != 0u) {
		if (extend_address != NULL) {
			*extend_address = 1;
		}
	}
	return PLANCK_WIFI_OK;
}

static int
planck_wmi_put_tlv(uint8_t *out, size_t capacity, size_t *at,
	uint16_t tag, uint16_t tlv_length)
{
	if (out == NULL || at == NULL || *at > capacity ||
	    capacity - *at < 4u) {
		return -1;
	}
	planck_w4_put16(out + *at, tlv_length);
	planck_w4_put16(out + *at + 2u, tag);
	*at += 4u;
	return 0;
}

static int
planck_wmi_put_u32(uint8_t *out, size_t capacity, size_t *at,
	uint32_t value)
{
	if (out == NULL || at == NULL || *at > capacity ||
	    capacity - *at < 4u) {
		return -1;
	}
	planck_w4_put32(out + *at, value);
	*at += 4u;
	return 0;
}

size_t
planck_wifi_wmi_build_init(uint8_t *out, size_t capacity,
	const struct planck_wifi_wmi_mem_chunk *chunks, size_t chunk_count,
	int rx_full_reorder, int ack_rssi, int extend_address)
{
	static const uint32_t cfg[44] = {
		4u, 33u, 0u, 0u, 2u, 66u, 16u, 0x7u, 0x7u, 0x64u, 0x64u,
		0x64u, 0x28u, 1u, 4u, 4u, 4u, 8u, 0u, 0u, 0u, 0x400u, 2u,
		0u, 0u, 0u, 0u, 2u, 1056u, 2u, 1u, 0x20u, 2u, 5u, 0u, 6u,
		0u, 1u, 1u, 0u, 0u, 0u, 0u, 0u
	};
	size_t at = 0u;
	size_t index;

	if (out == NULL || chunk_count > PLANCK_WIFI_WMI_MAX_CHUNKS ||
	    (chunk_count != 0u && chunks == NULL)) {
		return 0u;
	}
	if (planck_wmi_put_u32(out, capacity, &at,
	    PLANCK_WIFI_WMI_CMD_INIT) != 0 ||
	    planck_wmi_put_tlv(out, capacity, &at,
	    PLANCK_WIFI_WMI_TLV_INIT_CMD, 28u) != 0 ||
	    planck_wmi_put_u32(out, capacity, &at,
	    PLANCK_WIFI_WMI_ABI_VER0) != 0 ||
	    planck_wmi_put_u32(out, capacity, &at,
	    PLANCK_WIFI_WMI_ABI_VER1) != 0 ||
	    planck_wmi_put_u32(out, capacity, &at,
	    PLANCK_WIFI_WMI_ABI_NS0) != 0 ||
	    planck_wmi_put_u32(out, capacity, &at,
	    PLANCK_WIFI_WMI_ABI_NS1) != 0 ||
	    planck_wmi_put_u32(out, capacity, &at, 0u) != 0 ||
	    planck_wmi_put_u32(out, capacity, &at, 0u) != 0 ||
	    planck_wmi_put_u32(out, capacity, &at,
	    (uint32_t)chunk_count) != 0 ||
	    planck_wmi_put_tlv(out, capacity, &at,
	    PLANCK_WIFI_WMI_TLV_RESOURCE_CFG, 44u * 4u) != 0) {
		return 0u;
	}
	for (index = 0u; index < 44u; index++) {
		uint32_t value = cfg[index];

		if (index == 2u || index == 3u) {
			value = rx_full_reorder != 0u ? 4u : 0u;
		} else if (index == 43u) {
			value = (1u << 9) |
			    (ack_rssi != 0u ? (1u << 18) : 0u);
		}
		if (planck_wmi_put_u32(out, capacity, &at, value) != 0) {
			return 0u;
		}
	}
	if (planck_wmi_put_tlv(out, capacity, &at, 18u,
	    (uint16_t)(chunk_count * 20u)) != 0) {
		return 0u;
	}
	for (index = 0u; index < chunk_count; index++) {
		if (planck_wmi_put_tlv(out, capacity, &at,
		    PLANCK_WIFI_WMI_TLV_MEM_CHUNK, 16u) != 0 ||
		    planck_wmi_put_u32(out, capacity, &at,
		    chunks[index].id) != 0 ||
		    planck_wmi_put_u32(out, capacity, &at,
		    chunks[index].iova) != 0 ||
		    planck_wmi_put_u32(out, capacity, &at,
		    chunks[index].bytes) != 0 ||
		    planck_wmi_put_u32(out, capacity, &at,
		    extend_address != 0 ? chunks[index].upper : 0u) != 0) {
			return 0u;
		}
	}
	return at;
}

size_t
planck_wifi_wmi_build_pdev_param(uint8_t *out, size_t capacity,
	uint32_t param_id, uint32_t value)
{
	size_t at = 0u;

	if (out == NULL ||
	    planck_wmi_put_u32(out, capacity, &at,
	    PLANCK_WIFI_WMI_CMD_PDEV_SET_PARAM) != 0 ||
	    planck_wmi_put_tlv(out, capacity, &at, 0x52u, 12u) != 0 ||
	    planck_wmi_put_u32(out, capacity, &at, 0u) != 0 ||
	    planck_wmi_put_u32(out, capacity, &at, param_id) != 0 ||
	    planck_wmi_put_u32(out, capacity, &at, value) != 0) {
		return 0u;
	}
	return at;
}

size_t
planck_wifi_wmi_build_regdomain(uint8_t *out, size_t capacity)
{
	size_t at = 0u;

	if (out == NULL ||
	    planck_wmi_put_u32(out, capacity, &at,
	    PLANCK_WIFI_WMI_CMD_PDEV_SET_REGDOMAIN) != 0 ||
	    planck_wmi_put_tlv(out, capacity, &at, 0x51u, 24u) != 0 ||
	    planck_wmi_put_u32(out, capacity, &at, 0u) != 0 ||
	    planck_wmi_put_u32(out, capacity, &at, 0x6cu) != 0 ||
	    planck_wmi_put_u32(out, capacity, &at, 0x6cu) != 0 ||
	    planck_wmi_put_u32(out, capacity, &at, 0x6cu) != 0 ||
	    planck_wmi_put_u32(out, capacity, &at, 0xffu) != 0 ||
	    planck_wmi_put_u32(out, capacity, &at, 0xffu) != 0) {
		return 0u;
	}
	return at;
}

static const uint16_t planck_wifi_wmi_channels[PLANCK_WIFI_WMI_CHANNELS] = {
	2412u, 2417u, 2422u, 2427u, 2432u, 2437u, 2442u, 2447u, 2452u,
	2457u, 2462u, 2467u, 2472u,
	5180u, 5200u, 5220u, 5240u, 5260u, 5280u, 5300u, 5320u,
	5500u, 5520u, 5540u, 5560u, 5580u, 5600u, 5620u, 5640u, 5660u,
	5680u, 5700u, 5720u,
	5745u, 5765u, 5785u, 5805u, 5825u
};

size_t
planck_wifi_wmi_build_scan_channel_list(uint8_t *out, size_t capacity)
{
	size_t at = 0u;
	uint32_t index;

	if (out == NULL ||
	    planck_wmi_put_u32(out, capacity, &at,
	    PLANCK_WIFI_WMI_CMD_SCAN_CHAN_LIST) != 0 ||
	    planck_wmi_put_tlv(out, capacity, &at, 0x4fu, 4u) != 0 ||
	    planck_wmi_put_u32(out, capacity, &at,
	    PLANCK_WIFI_WMI_CHANNELS) != 0 ||
	    planck_wmi_put_tlv(out, capacity, &at, 0x12u,
	    (uint16_t)(PLANCK_WIFI_WMI_CHANNELS * 28u)) != 0) {
		return 0u;
	}
	for (index = 0u; index < PLANCK_WIFI_WMI_CHANNELS; index++) {
		uint32_t mhz = planck_wifi_wmi_channels[index];
		uint32_t flags = (mhz < 3000u ? 1u : 0u) |
		    (mhz > 2462u ? (1u << 7) : 0u) |
		    ((mhz >= 5260u && mhz <= 5720u) ? (1u << 10) : 0u) |
		    (1u << 11) | (1u << 12);

		if (planck_wmi_put_tlv(out, capacity, &at, 0x50u, 24u) != 0 ||
		    planck_wmi_put_u32(out, capacity, &at, mhz) != 0 ||
		    planck_wmi_put_u32(out, capacity, &at, mhz) != 0 ||
		    planck_wmi_put_u32(out, capacity, &at, 0u) != 0 ||
		    planck_wmi_put_u32(out, capacity, &at, flags) != 0 ||
		    planck_wmi_put_u32(out, capacity, &at,
		    (40u << 8) | (40u << 16)) != 0 ||
		    planck_wmi_put_u32(out, capacity, &at,
		    6u | (40u << 8)) != 0) {
			return 0u;
		}
	}
	return at;
}

size_t
planck_wifi_wmi_build_vdev_create(uint8_t *out, size_t capacity,
	const uint8_t mac[6])
{
	size_t at = 0u;

	if (out == NULL || mac == NULL ||
	    planck_wmi_put_u32(out, capacity, &at,
	    PLANCK_WIFI_WMI_CMD_VDEV_CREATE) != 0 ||
	    planck_wmi_put_tlv(out, capacity, &at, 0x56u, 20u) != 0 ||
	    planck_wmi_put_u32(out, capacity, &at, 0u) != 0 ||
	    planck_wmi_put_u32(out, capacity, &at, 2u) != 0 ||
	    planck_wmi_put_u32(out, capacity, &at, 0u) != 0 ||
	    at > capacity || capacity - at < 8u) {
		return 0u;
	}
	memcpy(out + at, mac, 6u);
	out[at + 6u] = 0u;
	out[at + 7u] = 0u;
	at += 8u;
	return at;
}

size_t
planck_wifi_wmi_build_start_scan(uint8_t *out, size_t capacity,
	uint32_t scan_id)
{
	static const uint32_t words[21] = {
		0xa000u, 0xa001u, 0u, 1u, 0x11fu, 50u, 150u, 50u, 500u,
		0u, 0u, 0u, 20000u, 5u, 0x01u | 0x10u | 0x20u, 0u,
		PLANCK_WIFI_WMI_CHANNELS, 1u, 0u, 0u, 3u
	};
	size_t at = 0u;
	uint32_t index;

	if (out == NULL ||
	    planck_wmi_put_u32(out, capacity, &at,
	    PLANCK_WIFI_WMI_CMD_START_SCAN) != 0 ||
	    planck_wmi_put_tlv(out, capacity, &at, 0x4du, 100u) != 0) {
		return 0u;
	}
	for (index = 0u; index < 21u; index++) {
		uint32_t value = words[index];

		if (index == 0u) {
			value = 0xa000u | (scan_id & 0xfffu);
		}
		if (planck_wmi_put_u32(out, capacity, &at, value) != 0) {
			return 0u;
		}
	}
	if (at > capacity || capacity - at < 16u) {
		return 0u;
	}
	memset(out + at, 0, 16u);
	at += 16u;
	if (planck_wmi_put_tlv(out, capacity, &at, 0x10u,
	    (uint16_t)(PLANCK_WIFI_WMI_CHANNELS * 4u)) != 0) {
		return 0u;
	}
	for (index = 0u; index < PLANCK_WIFI_WMI_CHANNELS; index++) {
		if (planck_wmi_put_u32(out, capacity, &at,
		    planck_wifi_wmi_channels[index]) != 0) {
			return 0u;
		}
	}
	if (planck_wmi_put_tlv(out, capacity, &at, 0x13u, 0u) != 0 ||
	    planck_wmi_put_tlv(out, capacity, &at, 0x13u, 8u) != 0 ||
	    at > capacity || capacity - at < 8u) {
		return 0u;
	}
	memset(out + at, 0xff, 6u);
	out[at + 6u] = 0u;
	out[at + 7u] = 0u;
	at += 8u;
	if (planck_wmi_put_tlv(out, capacity, &at, 0x11u, 0u) != 0) {
		return 0u;
	}
	return at;
}

int
planck_wifi_wmi_parse_ready(const uint8_t *data, size_t length,
	struct planck_wifi_wmi_ready_event *ready)
{
	const uint8_t *event;
	uint16_t event_length = 0u;

	if (data == NULL || ready == NULL || length > UINT32_MAX) {
		return PLANCK_WIFI_FORMAT;
	}
	event = planck_wifi_wmi_tlv(data, (uint32_t)length,
	    PLANCK_WIFI_WMI_TLV_READY, 0u, &event_length);
	if (event == NULL || event_length < 36u) {
		return PLANCK_WIFI_FORMAT;
	}
	memset(ready, 0, sizeof(*ready));
	ready->sw_version = planck_w4_get32(event + 0u);
	ready->abi_version = planck_w4_get32(event + 4u);
	ready->status = planck_w4_get32(event + 32u);
	return PLANCK_WIFI_OK;
}

int
planck_wifi_wmi_parse_scan_event(const uint8_t *data, size_t length,
	struct planck_wifi_wmi_scan_event *event)
{
	const uint8_t *value;
	uint16_t value_length = 0u;

	if (data == NULL || event == NULL || length > UINT32_MAX) {
		return PLANCK_WIFI_FORMAT;
	}
	value = planck_wifi_wmi_tlv(data, (uint32_t)length, 0x24u, 0u,
	    &value_length);
	if (value == NULL || value_length < 24u) {
		return PLANCK_WIFI_FORMAT;
	}
	memset(event, 0, sizeof(*event));
	event->type = planck_w4_get32(value + 0u);
	event->reason = planck_w4_get32(value + 4u);
	event->mhz = planck_w4_get32(value + 8u);
	return PLANCK_WIFI_OK;
}

int
planck_wifi_wmi_parse_chan_info(const uint8_t *data, size_t length,
	struct planck_wifi_wmi_chan_info *info)
{
	const uint8_t *value;
	uint16_t value_length = 0u;

	if (data == NULL || info == NULL || length > UINT32_MAX) {
		return PLANCK_WIFI_FORMAT;
	}
	value = planck_wifi_wmi_tlv(data, (uint32_t)length, 0x26u, 0u,
	    &value_length);
	if (value == NULL || value_length < 24u) {
		return PLANCK_WIFI_FORMAT;
	}
	memset(info, 0, sizeof(*info));
	info->noise = (int32_t)planck_w4_get32(value + 12u);
	info->clear = planck_w4_get32(value + 16u);
	info->cycles = planck_w4_get32(value + 20u);
	return PLANCK_WIFI_OK;
}

int
planck_wifi_wmi_parse_mgmt_rx(const uint8_t *data, size_t length,
	struct planck_wifi_wmi_mgmt_rx *info)
{
	const uint8_t *header;
	const uint8_t *frame;
	uint16_t header_length = 0u;
	uint16_t frame_length = 0u;
	uint32_t declared;

	if (data == NULL || info == NULL || length > UINT32_MAX) {
		return PLANCK_WIFI_FORMAT;
	}
	header = planck_wifi_wmi_tlv(data, (uint32_t)length, 0x2cu, 0u,
	    &header_length);
	frame = planck_wifi_wmi_tlv(data, (uint32_t)length, 0x11u, 0u,
	    &frame_length);
	if (header == NULL || header_length < 24u || frame == NULL ||
	    frame_length < 24u) {
		return PLANCK_WIFI_FORMAT;
	}
	memset(info, 0, sizeof(*info));
	info->channel = planck_w4_get32(header + 0u);
	info->snr = planck_w4_get32(header + 4u);
	info->frame_length = planck_w4_get32(header + 16u);
	info->status = planck_w4_get32(header + 20u);
	declared = info->frame_length < frame_length ?
	    info->frame_length : frame_length;
	info->frame = frame;
	info->frame_bytes = declared;
	info->frame_type = frame[0] & 0xfcu;
	if (declared >= 22u) {
		info->bssid = frame + 16u;
	}
	if (declared >= 36u) {
		info->beacon_interval = planck_w4_get16(frame + 32u);
		info->capability = planck_w4_get16(frame + 34u);
	}
	return PLANCK_WIFI_OK;
}

size_t
planck_wifi_htt_build_version(uint8_t *out, size_t capacity)
{
	if (out == NULL || capacity < 4u) {
		return 0u;
	}
	memset(out, 0, 4u);
	return 4u;
}

size_t
planck_wifi_htt_build_frag_bank(uint8_t *out, size_t capacity,
	uint32_t frag_iova)
{
	uint16_t last =
	    (uint16_t)(PLANCK_WIFI_HTT_FRAG_DESCRIPTORS - 1u);

	if (out == NULL || capacity < 64u) {
		return 0u;
	}
	memset(out, 0, 64u);
	out[0] = 6u;
	out[2] = 1u;
	out[3] = PLANCK_WIFI_HTT_FRAG_DESC_BYTES;
	planck_w4_put64(out + 4u, frag_iova);
	planck_w4_put16(out + 4u + 32u + 2u, last);
	out[4u + 32u + 16u + 8u] = 1u;
	return 64u;
}

size_t
planck_wifi_htt_build_rx_ring(uint8_t *out, size_t capacity,
	uint32_t index_iova, uint32_t ring_iova)
{
	static const uint16_t offsets[10] = {
		74u, 90u, 27u, 37u, 4u, 26u, 7u, 12u, 1u, 2u
	};
	uint16_t values[4];
	size_t index;

	if (out == NULL || capacity < 48u) {
		return 0u;
	}
	memset(out, 0, 48u);
	out[0] = 2u;
	out[1] = 1u;
	planck_w4_put64(out + 4u, index_iova);
	planck_w4_put64(out + 12u, ring_iova);
	values[0] = PLANCK_WIFI_HTT_RX_RING_ENTRIES;
	values[1] = PLANCK_WIFI_HTT_RX_BUFFER_BYTES;
	values[2] = 0xffffu;
	values[3] = PLANCK_WIFI_HTT_RX_RING_FILL;
	for (index = 0u; index < 4u; index++) {
		planck_w4_put16(out + 20u + index * 2u, values[index]);
	}
	for (index = 0u; index < 10u; index++) {
		planck_w4_put16(out + 28u + index * 2u, offsets[index]);
	}
	return 48u;
}

size_t
planck_wifi_htt_build_aggr(uint8_t *out, size_t capacity)
{
	if (out == NULL || capacity < 4u) {
		return 0u;
	}
	memset(out, 0, 4u);
	out[0] = 5u;
	out[1] = 64u;
	out[2] = 3u;
	return 4u;
}

int
planck_wifi_htt_rx_ring_fill(uint8_t *ring, uint8_t *index,
	uint32_t ring_entries, uint32_t fill, uint32_t buffer_iova,
	uint32_t buffer_bytes)
{
	uint32_t entry;

	if (ring == NULL || index == NULL || ring_entries == 0u ||
	    fill > ring_entries || buffer_bytes == 0u ||
	    (uint64_t)fill * buffer_bytes > UINT32_MAX ||
	    buffer_iova > UINT32_MAX - fill * buffer_bytes) {
		return PLANCK_WIFI_FORMAT;
	}
	memset(ring, 0, (size_t)ring_entries * 8u);
	for (entry = 0u; entry < fill; entry++) {
		uint64_t address = (uint64_t)buffer_iova +
		    (uint64_t)entry * buffer_bytes;

		planck_w4_put64(ring + (size_t)entry * 8u, address);
	}
	planck_w4_put32(index, fill);
	return PLANCK_WIFI_OK;
}

int
planck_wifi_htt_parse_version(const uint8_t *data, size_t length,
	uint8_t *major, uint8_t *minor)
{
	if (data == NULL || major == NULL || minor == NULL ||
	    length < 3u) {
		return PLANCK_WIFI_FORMAT;
	}
	if (data[0] != PLANCK_WIFI_HTT_MSG_VERSION) {
		return PLANCK_WIFI_UNSUPPORTED;
	}
	*minor = data[1];
	*major = data[2];
	return PLANCK_WIFI_OK;
}
