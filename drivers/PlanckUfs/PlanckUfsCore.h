#ifndef PLANCK_UFS_CORE_H
#define PLANCK_UFS_CORE_H

#include <stddef.h>
#include <stdint.h>

#define PLANCK_UFS_HC_BASE             0x01d84000ULL
#define PLANCK_UFS_HC_SIZE             0x3000ULL
#define PLANCK_UFS_SMMU_BASE           0x15000000ULL
#define PLANCK_UFS_SMMU_SIZE           0x100000ULL
#define PLANCK_UFS_STREAM_ID           0x0100U
#define PLANCK_UFS_STREAM_MASK         0x000fU
#define PLANCK_UFS_SLOT_COUNT          32U

#define PLANCK_UFS_UTR_LIST_OFFSET     0U
#define PLANCK_UFS_UCD_OFFSET          4096U
#define PLANCK_UFS_RSP_OFFSET          512U
#define PLANCK_UFS_PRDT_OFFSET         1024U
#define PLANCK_UFS_DATA_OFFSET         8192U
#define PLANCK_UFS_DATA_MAX            65536U
#define PLANCK_UFS_TM_OFFSET           (PLANCK_UFS_DATA_OFFSET + PLANCK_UFS_DATA_MAX)
#define PLANCK_UFS_TM_BYTES            4096U
#define PLANCK_UFS_DMA_BYTES           (PLANCK_UFS_TM_OFFSET + PLANCK_UFS_TM_BYTES)

#define PLANCK_UFS_FATAL_STATUS        0x00071880U
#define PLANCK_UFS_UTRD_INTERRUPT      0x10000000U
#define PLANCK_UFS_UTRD_DIR_NONE       0U
#define PLANCK_UFS_UTRD_DIR_TO_DEVICE  1U
#define PLANCK_UFS_UTRD_DIR_FROM_DEVICE 2U

static inline uint32_t planck_ufs_be32(const uint8_t *at)
{
    return ((uint32_t)at[0] << 24) |
           ((uint32_t)at[1] << 16) |
           ((uint32_t)at[2] << 8) |
           (uint32_t)at[3];
}

static inline void planck_ufs_put_be32(uint8_t *at, uint32_t value)
{
    at[0] = (uint8_t)(value >> 24);
    at[1] = (uint8_t)(value >> 16);
    at[2] = (uint8_t)(value >> 8);
    at[3] = (uint8_t)value;
}

static inline uint32_t planck_ufs_smr(uint16_t stream, uint16_t mask)
{
    return 0x80000000U |
           ((uint32_t)(mask & 0x7fffU) << 16) |
           (uint32_t)stream;
}

static inline void planck_ufs_make_rw10(uint8_t cdb[10], int write,
                                        uint32_t lba, uint16_t blocks)
{
    cdb[0] = write ? 0x2aU : 0x28U;
    cdb[1] = 0U;
    cdb[2] = (uint8_t)(lba >> 24);
    cdb[3] = (uint8_t)(lba >> 16);
    cdb[4] = (uint8_t)(lba >> 8);
    cdb[5] = (uint8_t)lba;
    cdb[6] = 0U;
    cdb[7] = (uint8_t)(blocks >> 8);
    cdb[8] = (uint8_t)blocks;
    cdb[9] = 0U;
}

static inline void planck_ufs_make_read_capacity10(uint8_t cdb[10])
{
    cdb[0] = 0x25U;
    cdb[1] = 0U;
    cdb[2] = 0U;
    cdb[3] = 0U;
    cdb[4] = 0U;
    cdb[5] = 0U;
    cdb[6] = 0U;
    cdb[7] = 0U;
    cdb[8] = 0U;
    cdb[9] = 0U;
}

static inline void planck_ufs_make_tur(uint8_t cdb[6])
{
    for (size_t index = 0; index < 6; index++) {
        cdb[index] = 0U;
    }
}

static inline void planck_ufs_make_start_stop(uint8_t cdb[6])
{
    for (size_t index = 0; index < 6; index++) {
        cdb[index] = 0U;
    }
    cdb[0] = 0x1bU;
    cdb[4] = 0x10U;
}

static inline void planck_ufs_make_sync_cache10(uint8_t cdb[10])
{
    for (size_t index = 0; index < 10; index++) {
        cdb[index] = 0U;
    }
    cdb[0] = 0x35U;
}

static inline uint64_t planck_ufs_capacity_blocks(const uint8_t data[8],
                                                  uint32_t *block_size)
{
    uint32_t last = planck_ufs_be32(data);
    uint32_t size = planck_ufs_be32(data + 4);
    if (!size || last == 0xffffffffU) {
        return 0;
    }
    if (block_size) {
        *block_size = size;
    }
    return (uint64_t)last + 1U;
}

static inline void planck_ufs_build_utrd(uint32_t utrd[8], uint32_t *prdt,
                                         uint64_t ucd_phys, uint32_t direction,
                                         uint32_t data_bytes, uint64_t data_phys)
{
    for (size_t index = 0; index < 8; index++) {
        utrd[index] = 0U;
    }
    utrd[0] = PLANCK_UFS_UTRD_INTERRUPT | (direction << 25);
    utrd[2] = 0x0fU;
    utrd[4] = (uint32_t)ucd_phys;
    utrd[5] = (uint32_t)(ucd_phys >> 32);
    utrd[6] = (512U >> 2) | ((PLANCK_UFS_RSP_OFFSET >> 2) << 16);
    if (data_bytes) {
        prdt[0] = (uint32_t)data_phys;
        prdt[1] = (uint32_t)(data_phys >> 32);
        prdt[2] = 0U;
        prdt[3] = data_bytes - 1U;
        utrd[7] = 1U | ((PLANCK_UFS_PRDT_OFFSET >> 2) << 16);
    }
}

static inline uint32_t planck_ufs_utrd_ocs(const uint32_t utrd[8])
{
    return utrd[2] & 0xffU;
}

static inline int planck_ufs_response_header_valid(const uint8_t *rsp,
                                                   uint8_t type, uint8_t tag,
                                                   uint8_t lun)
{
    uint32_t length;
    if (!rsp || rsp[0] != type || rsp[3] != tag || rsp[2] != lun || rsp[8]) {
        return 0;
    }
    length = ((uint32_t)rsp[10] << 8) | rsp[11];
    return length <= 512U - 32U;
}

static inline int planck_ufs_parse_scsi_response(const uint8_t *rsp,
                                                 uint8_t lun,
                                                 uint32_t *scsi_status)
{
    uint32_t status;
    if (!planck_ufs_response_header_valid(rsp, 0x21U, 0U, lun)) {
        return 0;
    }
    status = ((uint32_t)rsp[6] << 8) | rsp[7];
    if (scsi_status) {
        *scsi_status = status;
    }
    if (rsp[1] & 0x60U) {
        return 0;
    }
    if (!status && planck_ufs_be32(rsp + 12) != 0U) {
        return 0;
    }
    return 1;
}

#endif
