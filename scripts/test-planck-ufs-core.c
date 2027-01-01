#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "PlanckUfsCore.h"

static void test_layout(void)
{
    assert(PLANCK_UFS_UTR_LIST_OFFSET == 0);
    assert(PLANCK_UFS_UCD_OFFSET == 4096);
    assert(PLANCK_UFS_RSP_OFFSET == 512);
    assert(PLANCK_UFS_PRDT_OFFSET == 1024);
    assert(PLANCK_UFS_DATA_OFFSET == 8192);
    assert(PLANCK_UFS_DATA_MAX == 65536);
    assert(PLANCK_UFS_TM_OFFSET == 73728);
    assert(PLANCK_UFS_DMA_BYTES == 77824);
    assert(PLANCK_UFS_DATA_MAX == 65536U);
    assert(PLANCK_UFS_STREAM_ID == 0x100U);
    assert(PLANCK_UFS_STREAM_MASK == 0x0fU);
    assert(PLANCK_UFS_SMMU_SIZE >= 0xd0000U);
}

static void test_smmu(void)
{
    assert(planck_ufs_smr(0x100, 0x0f) == 0x800f0100U);
    assert(planck_ufs_smr(0x100, 0x0f) & 0x80000000U);
}

static void test_cdbs(void)
{
    uint8_t cdb[10];

    planck_ufs_make_rw10(cdb, 0, 0x12345678U, 0x0102U);
    assert(cdb[0] == 0x28U);
    assert(cdb[2] == 0x12U && cdb[3] == 0x34U);
    assert(cdb[4] == 0x56U && cdb[5] == 0x78U);
    assert(cdb[7] == 0x01U && cdb[8] == 0x02U);
    assert(cdb[9] == 0U);

    planck_ufs_make_rw10(cdb, 1, 0xa0b0c0d0U, 0x0010U);
    assert(cdb[0] == 0x2aU);
    assert(cdb[2] == 0xa0U && cdb[5] == 0xd0U);
    assert(cdb[7] == 0x00U && cdb[8] == 0x10U);

    planck_ufs_make_read_capacity10(cdb);
    assert(cdb[0] == 0x25U);
    for (size_t index = 1; index < sizeof(cdb); index++) {
        assert(cdb[index] == 0U);
    }

    planck_ufs_make_sync_cache10(cdb);
    assert(cdb[0] == 0x35U);
    for (size_t index = 1; index < sizeof(cdb); index++) {
        assert(cdb[index] == 0U);
    }

    uint8_t short_cdb[6];
    planck_ufs_make_start_stop(short_cdb);
    assert(short_cdb[0] == 0x1bU && short_cdb[4] == 0x10U);
    planck_ufs_make_tur(short_cdb);
    for (size_t index = 0; index < sizeof(short_cdb); index++) {
        assert(short_cdb[index] == 0U);
    }
}

static void test_capacity(void)
{
    const uint8_t capacity[8] = {0, 0, 0, 0x0f, 0, 0, 0x10, 0};
    uint32_t block_size = 0;
    assert(planck_ufs_capacity_blocks(capacity, &block_size) == 16U);
    assert(block_size == 4096U);

    const uint8_t invalid_size[8] = {0, 0, 0, 0x0f, 0, 0, 0, 0};
    assert(planck_ufs_capacity_blocks(invalid_size, &block_size) == 0U);

    const uint8_t max10[8] = {0xff, 0xff, 0xff, 0xff, 0, 0, 0x10, 0};
    assert(planck_ufs_capacity_blocks(max10, &block_size) == 0U);
}

static void test_utrd(void)
{
    uint32_t utrd[8];
    uint32_t prdt[4];
    const uint64_t ucd = 0x123456789000ULL;
    const uint64_t data = 0x00000001abcd0000ULL;

    memset(prdt, 0xff, sizeof(prdt));
    planck_ufs_build_utrd(utrd, prdt, ucd, PLANCK_UFS_UTRD_DIR_FROM_DEVICE,
                          PLANCK_UFS_DATA_MAX, data);
    assert(utrd[0] == 0x14000000U);
    assert(utrd[1] == 0U);
    assert(utrd[2] == 0x0fU);
    assert(utrd[3] == 0U);
    assert(utrd[4] == 0x56789000U);
    assert(utrd[5] == 0x00001234U);
    assert(utrd[6] == 0x00800080U);
    assert(utrd[7] == 0x01000001U);
    assert(planck_ufs_utrd_ocs(utrd) == 0x0fU);
    assert(prdt[0] == 0xabcd0000U);
    assert(prdt[1] == 0x00000001U);
    assert(prdt[2] == 0U);
    assert(prdt[3] == PLANCK_UFS_DATA_MAX - 1U);

    planck_ufs_build_utrd(utrd, prdt, ucd, PLANCK_UFS_UTRD_DIR_NONE, 0, data);
    assert(utrd[0] == 0x10000000U);
    assert(utrd[7] == 0U);

    utrd[2] = 0x12345600U;
    assert(planck_ufs_utrd_ocs(utrd) == 0U);
}

static void test_responses(void)
{
    uint8_t rsp[512] = {0};
    uint32_t status = 0xffffffffU;

    rsp[0] = 0x21U;
    rsp[2] = 0U;
    rsp[3] = 0U;
    assert(planck_ufs_response_header_valid(rsp, 0x21U, 0U, 0U));
    assert(planck_ufs_parse_scsi_response(rsp, 0U, &status));
    assert(status == 0U);

    rsp[1] = 0x40U;
    assert(!planck_ufs_parse_scsi_response(rsp, 0U, &status));
    rsp[1] = 0U;

    rsp[6] = 0x02U;
    rsp[7] = 0x00U;
    assert(planck_ufs_parse_scsi_response(rsp, 0U, &status));
    assert(status == 0x0200U);

    rsp[6] = 0U;
    rsp[7] = 0U;
    rsp[12] = 1U;
    assert(!planck_ufs_parse_scsi_response(rsp, 0U, &status));

    rsp[12] = 0U;
    rsp[0] = 0x20U;
    assert(!planck_ufs_parse_scsi_response(rsp, 0U, &status));
    assert(planck_ufs_response_header_valid(rsp, 0x20U, 0U, 0U));

    rsp[0] = 0x21U;
    rsp[10] = 0x01U;
    rsp[11] = 0xf1U;
    assert(!planck_ufs_response_header_valid(rsp, 0x21U, 0U, 0U));
}

int main(void)
{
    test_layout();
    test_smmu();
    test_cdbs();
    test_capacity();
    test_utrd();
    test_responses();
    puts("PASS: planck UFS layout, SMMU, CDB, capacity, UTRD and response checks");
    return 0;
}
