#ifndef PLANCK_WIFI_CORE_H
#define PLANCK_WIFI_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum planck_wifi_status {
	PLANCK_WIFI_OK = 0,
	PLANCK_WIFI_ABSENT = 1,
	PLANCK_WIFI_FORMAT = 2,
	PLANCK_WIFI_BOUNDS = 3,
	PLANCK_WIFI_IO = 4,
	PLANCK_WIFI_REMOTE = 5,
	PLANCK_WIFI_UNSUPPORTED = 6,
	PLANCK_WIFI_MISMATCH = 7,
	PLANCK_WIFI_AGAIN = 8,
};

#define PLANCK_WIFI_WLAN_BASE             0x18800000u
#define PLANCK_WIFI_WLAN_SIZE             0x00800000u
#define PLANCK_WIFI_WLAN_CE_OFFSET        0x00240000u
#define PLANCK_WIFI_WLAN_CE_STRIDE        0x00001000u
#define PLANCK_WIFI_WLAN_CE_COUNT         12u
#define PLANCK_WIFI_APPS_SMMU_BASE        0x15000000u
#define PLANCK_WIFI_APPS_SMMU_SIZE        0x00080000u
#define PLANCK_WIFI_APPS_SMMU_GR0_OFFSET  0x00000000u
#define PLANCK_WIFI_WLAN_SID               0x0040u
#define PLANCK_WIFI_WLAN_SID_MASK          0x0001u

#define PLANCK_WIFI_SMEM_BASE             0x86000000u
#define PLANCK_WIFI_SMEM_SIZE             0x00200000u
#define PLANCK_WIFI_SMEM_TOC_SIZE         4096u
#define PLANCK_WIFI_SMEM_HOST_APPS        0x0000u
#define PLANCK_WIFI_SMEM_HOST_MODEM       0x0001u
#define PLANCK_WIFI_SMEM_HOST_GLOBAL      0xfffeu
#define PLANCK_WIFI_SMP2P_ITEM_IN         435u
#define PLANCK_WIFI_SMP2P_ITEM_OUT        428u
#define PLANCK_WIFI_SMP2P_MAX_ENTRIES     16u
#define PLANCK_WIFI_SMP2P_FATAL           (1u << 0)
#define PLANCK_WIFI_SMP2P_READY           (1u << 1)
#define PLANCK_WIFI_SMP2P_HANDOVER        (1u << 2)
#define PLANCK_WIFI_GLINK_ITEM_DESC       478u
#define PLANCK_WIFI_GLINK_ITEM_TX         479u
#define PLANCK_WIFI_GLINK_ITEM_RX         480u

#define PLANCK_WIFI_MSA_BASE              0x8c400000u
#define PLANCK_WIFI_MSA_SIZE              0x00100000u
#define PLANCK_WIFI_RMTFS_BASE            0x97c00000u
#define PLANCK_WIFI_RMTFS_SIZE            0x00200000u

#define PLANCK_WIFI_MPSS_BASE             0x8e000000u
#define PLANCK_WIFI_MPSS_SIZE             0x07800000u
#define PLANCK_WIFI_MBA_BASE              0x96500000u
#define PLANCK_WIFI_MBA_SIZE              0x00200000u
#define PLANCK_WIFI_METADATA_BYTES        16384u
#define PLANCK_WIFI_MAX_ELF_SEGMENTS      64u

#define PLANCK_WIFI_Q6SS_BASE             0x04080000u
#define PLANCK_WIFI_Q6SS_SIZE             0x00001000u
#define PLANCK_WIFI_RMB_BASE              0x04180000u
#define PLANCK_WIFI_RMB_SIZE              0x00001000u
#define PLANCK_WIFI_AOSS_RESET_BASE       0x0c2a0000u
#define PLANCK_WIFI_AOSS_RESET_SIZE       0x00020000u
#define PLANCK_WIFI_AOSS_MSS_RESET        0x00010000u
#define PLANCK_WIFI_PDC_RESET_BASE        0x0b2e0000u
#define PLANCK_WIFI_PDC_RESET_SIZE        0x00001000u
#define PLANCK_WIFI_PDC_MODEM_RESET       0x00000100u
#define PLANCK_WIFI_PDC_MODEM_RESET_BIT   (1u << 9)
#define PLANCK_WIFI_RMB_MBA_IMAGE         0x00u
#define PLANCK_WIFI_RMB_PBL_STATUS        0x04u
#define PLANCK_WIFI_RMB_COMMAND           0x08u
#define PLANCK_WIFI_RMB_STATUS            0x0cu
#define PLANCK_WIFI_RMB_METADATA          0x10u
#define PLANCK_WIFI_RMB_CODE_START        0x14u
#define PLANCK_WIFI_RMB_CODE_LENGTH       0x18u
#define PLANCK_WIFI_RMB_MSS_STATUS        0x40u
#define PLANCK_WIFI_RMB_ALT_RESET         0x44u

#define PLANCK_WIFI_GCC_BASE              0x00100000u
#define PLANCK_WIFI_GCC_SIZE              0x001f0000u
#define PLANCK_WIFI_RSC_BASE              0x179e0000u
#define PLANCK_WIFI_RSC_SIZE              0x00010000u
#define PLANCK_WIFI_RSC_TCS_BASE          0x00000d00u
#define PLANCK_WIFI_RSC_TCS_STRIDE        0x000002a0u
#define PLANCK_WIFI_RSC_CMD_STRIDE        20u
#define PLANCK_WIFI_RSC_CONFIG            0x000cu
#define PLANCK_WIFI_RSC_IRQ_ENABLE        0x0000u
#define PLANCK_WIFI_RSC_IRQ_STATUS        0x0004u
#define PLANCK_WIFI_RSC_IRQ_CLEAR         0x0008u
#define PLANCK_WIFI_RSC_WAIT_FOR_CMPL     0x0010u
#define PLANCK_WIFI_RSC_CONTROL           0x0014u
#define PLANCK_WIFI_RSC_STATUS            0x0018u
#define PLANCK_WIFI_RSC_CMD_ENABLE        0x001cu
#define PLANCK_WIFI_RSC_CMD_MSGID         0x0030u
#define PLANCK_WIFI_RSC_CMD_ADDR          0x0034u
#define PLANCK_WIFI_RSC_CMD_DATA          0x0038u
#define PLANCK_WIFI_RSC_CMD_STATUS        0x003cu
#define PLANCK_WIFI_RSC_AMC_ENABLE        (1u << 16)
#define PLANCK_WIFI_RSC_AMC_TRIGGER       (1u << 24)
#define PLANCK_WIFI_RSC_CMD_ISSUED        (1u << 8)
#define PLANCK_WIFI_RSC_CMD_COMPL         (1u << 16)
#define PLANCK_WIFI_RSC_NCPT_SHIFT        27u
#define PLANCK_WIFI_RSC_NCPT_MASK         0x1fu
#define PLANCK_WIFI_RSC_MAX_CMDS          16u
#define PLANCK_WIFI_RSC_TCS_ID            1u
#define PLANCK_WIFI_RSC_WRITE_WAIT_MSGID  0x00010108u
#define PLANCK_WIFI_RPMH_MODEM_COMMANDS   19u
#define PLANCK_WIFI_CMD_DB_BASE           0x85fe0000u
#define PLANCK_WIFI_CMD_DB_SIZE           0x00020000u
#define PLANCK_WIFI_APSS_SHARED_BASE      0x17990000u
#define PLANCK_WIFI_APSS_SHARED_SIZE      0x00001000u
#define PLANCK_WIFI_MAILBOX_ENABLE        0x0000u
#define PLANCK_WIFI_MAILBOX_KICK          0x0008u
#define PLANCK_WIFI_MPSS_GLINK_CHANNEL    12u
#define PLANCK_WIFI_SMP2P_GLINK_CHANNEL   14u

#define PLANCK_WIFI_MDT_TYPE_MASK         0x07000000u
#define PLANCK_WIFI_MDT_TYPE_HASH         0x02000000u
#define PLANCK_WIFI_MDT_RELOCATABLE       0x08000000u

#define PLANCK_WIFI_SCM_OWNER_SIP         2u
#define PLANCK_WIFI_SCM_SMC64             (1ull << 30)
#define PLANCK_WIFI_SCM_FAST_CALL         (1ull << 31)
#define PLANCK_WIFI_SCM_SVC_MP            0x0cu
#define PLANCK_WIFI_SCM_MP_ASSIGN         0x16u
#define PLANCK_WIFI_VMID_HLOS             3u
#define PLANCK_WIFI_VMID_MSS_MSA          15u
#define PLANCK_WIFI_SCM_PERM_RWX          7u
#define PLANCK_WIFI_SCM_PERM_RW           6u
#define PLANCK_WIFI_SCM_INTERRUPTED       1
#define PLANCK_WIFI_SCM_BUSY              (-12)

#define PLANCK_WIFI_FAT_PATH_MAX          128u
#define PLANCK_WIFI_FAT_MAX_COMPONENTS    16u

#define PLANCK_WIFI_GLINK_CMD_VERSION        0u
#define PLANCK_WIFI_GLINK_CMD_VERSION_ACK    1u
#define PLANCK_WIFI_GLINK_CMD_OPEN           2u
#define PLANCK_WIFI_GLINK_CMD_CLOSE          3u
#define PLANCK_WIFI_GLINK_CMD_OPEN_ACK       4u
#define PLANCK_WIFI_GLINK_CMD_INTENT         5u
#define PLANCK_WIFI_GLINK_CMD_RX_DONE        6u
#define PLANCK_WIFI_GLINK_CMD_RX_INTENT_REQ  7u
#define PLANCK_WIFI_GLINK_CMD_RX_INTENT_ACK  8u
#define PLANCK_WIFI_GLINK_CMD_TX_DATA        9u
#define PLANCK_WIFI_GLINK_CMD_CLOSE_ACK      11u
#define PLANCK_WIFI_GLINK_CMD_TX_DATA_CONT   12u
#define PLANCK_WIFI_GLINK_CMD_READ_NOTIF     13u
#define PLANCK_WIFI_GLINK_CMD_RX_DONE_REUSE  14u
#define PLANCK_WIFI_GLINK_CMD_SIGNALS        15u
#define PLANCK_WIFI_GLINK_VERSION            1u
#define PLANCK_WIFI_GLINK_HEADER_SIZE        8u
#define PLANCK_WIFI_GLINK_FEATURE_REUSE      1u
#define PLANCK_WIFI_GLINK_LCID               1u
#define PLANCK_WIFI_GLINK_MAX_LOCAL_INTENTS  8u
#define PLANCK_WIFI_GLINK_MAX_REMOTE_INTENTS 16u
#define PLANCK_WIFI_GLINK_PENDING_BYTES      32u
#define PLANCK_WIFI_GLINK_MAX_PENDING        8u

#define PLANCK_WIFI_QRTR_VERSION             1u
#define PLANCK_WIFI_QRTR_HEADER_SIZE         32u
#define PLANCK_WIFI_QRTR_CTRL_SIZE           20u
#define PLANCK_WIFI_QRTR_PORT_CTRL           0xfffffffeu
#define PLANCK_WIFI_QRTR_NODE_BCAST          0xffffffffu
#define PLANCK_WIFI_QRTR_TYPE_DATA           1u
#define PLANCK_WIFI_QRTR_TYPE_HELLO          2u
#define PLANCK_WIFI_QRTR_TYPE_BYE            3u
#define PLANCK_WIFI_QRTR_TYPE_NEW_SERVER     4u
#define PLANCK_WIFI_QRTR_TYPE_DEL_SERVER     5u
#define PLANCK_WIFI_QRTR_TYPE_DEL_CLIENT     6u
#define PLANCK_WIFI_QRTR_TYPE_RESUME_TX      7u
#define PLANCK_WIFI_QRTR_TYPE_EXIT           8u
#define PLANCK_WIFI_QRTR_TYPE_PING           9u
#define PLANCK_WIFI_QRTR_TYPE_NEW_LOOKUP     10u
#define PLANCK_WIFI_QRTR_TYPE_DEL_LOOKUP     11u
#define PLANCK_WIFI_QRTR_LOCAL_NODE          1u

#define PLANCK_WIFI_QMI_HEADER_SIZE          7u
#define PLANCK_WIFI_QMI_REQUEST              0u
#define PLANCK_WIFI_QMI_RESPONSE             2u
#define PLANCK_WIFI_QMI_INDICATION           4u
#define PLANCK_WIFI_WLFW_SERVICE             0x45u
#define PLANCK_WIFI_WLFW_VERSION             1u
#define PLANCK_WIFI_RMTFS_SERVICE            14u
#define PLANCK_WIFI_WLFW_CLIENT_ID           0x4b4e454cu
#define PLANCK_WIFI_WLFW_MAX_DATA            6144u
#define PLANCK_WIFI_WLFW_MAX_CE              12u
#define PLANCK_WIFI_WLFW_MAX_SVC             24u
#define PLANCK_WIFI_WLFW_MAX_SHADOW          24u
#define PLANCK_WIFI_WLFW_MAX_SHADOW_V2       36u
#define PLANCK_WIFI_WLFW_IND_REGISTER_REQ    0x0020u
#define PLANCK_WIFI_WLFW_FW_READY_IND        0x0021u
#define PLANCK_WIFI_WLFW_WLAN_MODE_REQ       0x0022u
#define PLANCK_WIFI_WLFW_WLAN_CFG_REQ        0x0023u
#define PLANCK_WIFI_WLFW_CAP_REQ             0x0024u
#define PLANCK_WIFI_WLFW_BDF_DOWNLOAD_REQ    0x0025u
#define PLANCK_WIFI_WLFW_CAL_REPORT_REQ      0x0026u
#define PLANCK_WIFI_WLFW_MSA_READY_IND       0x002bu
#define PLANCK_WIFI_WLFW_MSA_INFO_REQ        0x002du
#define PLANCK_WIFI_WLFW_MSA_READY_REQ       0x002eu
#define PLANCK_WIFI_WLFW_HOST_CAP_REQ        0x0034u
#define PLANCK_WIFI_WLFW_MODE_MISSION        0u
#define PLANCK_WIFI_QMI_ERR_MALFORMED_MSG    0x5au
#define PLANCK_WIFI_QMI_ERR_NOT_SUPPORTED    0x5eu

#define PLANCK_WIFI_RMTFS_CMD_OPEN           1u
#define PLANCK_WIFI_RMTFS_CMD_CLOSE          2u
#define PLANCK_WIFI_RMTFS_CMD_RW_IOVEC       3u
#define PLANCK_WIFI_RMTFS_CMD_ALLOC_BUFF     4u
#define PLANCK_WIFI_RMTFS_CMD_GET_DEV_ERROR  5u
#define PLANCK_WIFI_RMTFS_MAX_FILES          4u
#define PLANCK_WIFI_RMTFS_SECTOR_BYTES       512u

struct planck_block_reader {
	void *context;
	int (*read)(void *context, uint64_t lba, uint32_t blocks, void *buffer);
};

struct planck_gpt_partition {
	uint64_t first_lba;
	uint64_t last_lba;
};

int planck_gpt_first_partition(const struct planck_block_reader *reader,
	struct planck_gpt_partition *partition);

struct planck_fat32_fs {
	struct planck_block_reader reader;
	uint64_t partition_lba;
	uint64_t fat_lba;
	uint64_t data_lba;
	uint32_t fat_bytes;
	uint32_t cluster_bytes;
	uint32_t cluster_count;
	uint32_t root_cluster;
	uint32_t fat_cache_lba;
	uint8_t sectors_per_cluster;
	uint8_t fat_count;
	uint8_t fat_cache_valid;
	uint8_t reserved[3];
	uint8_t fat_cache[512];
};

struct planck_fat32_file {
	uint32_t first_cluster;
	uint32_t bytes;
};

struct planck_fat32_stream {
	const struct planck_fat32_fs *fs;
	struct planck_fat32_file file;
	uint32_t cluster;
	uint32_t position;
	uint32_t clusters_walked;
};

int planck_fat32_config(struct planck_fat32_fs *fs,
	const struct planck_block_reader *reader, uint64_t partition_lba,
	struct planck_fat32_file *boot_directory);
int planck_fat32_find(const struct planck_fat32_fs *fs, const char *path,
	struct planck_fat32_file *file);
int planck_fat32_stream_open(struct planck_fat32_stream *stream,
	const struct planck_fat32_fs *fs, const struct planck_fat32_file *file);
int planck_fat32_stream_seek(struct planck_fat32_stream *stream,
	uint32_t position);
int planck_fat32_stream_read(struct planck_fat32_stream *stream,
	void *destination, uint32_t bytes, uint32_t *read_out);

struct planck_smem_reader {
	void *context;
	uint32_t bytes;
	int (*read)(void *context, uint32_t offset, void *destination,
		uint32_t bytes);
};

struct planck_smem_partition {
	uint32_t offset;
	uint32_t bytes;
	uint32_t uncached;
	uint32_t cached;
	uint32_t cacheline;
	uint16_t host0;
	uint16_t host1;
};

struct planck_smem_layout {
	struct planck_smem_partition modem;
	struct planck_smem_partition global;
	uint32_t count;
	uint8_t has_modem;
	uint8_t has_global;
};

struct planck_smem_item {
	uint32_t offset;
	uint32_t bytes;
};

struct planck_smp2p_state {
	uint32_t state;
	uint32_t flags;
	uint32_t features;
	uint16_t valid;
	uint8_t version;
	uint8_t has_slave;
};

int planck_smem_parse_layout(const struct planck_smem_reader *reader,
	struct planck_smem_layout *layout);
int planck_smem_find_item(const struct planck_smem_reader *reader,
	const struct planck_smem_layout *layout, uint16_t host0,
	uint16_t host1, uint16_t item, struct planck_smem_item *found);
int planck_smp2p_parse_inbound(const struct planck_smem_reader *reader,
	const struct planck_smem_item *item,
	struct planck_smp2p_state *state);

struct planck_file_reader {
	void *context;
	uint32_t bytes;
	int (*read_at)(void *context, uint32_t offset, void *destination,
		uint32_t bytes);
};

struct planck_elf32_segment {
	uint32_t index;
	uint32_t offset;
	uint32_t virtual_address;
	uint32_t physical_address;
	uint32_t file_bytes;
	uint32_t memory_bytes;
	uint32_t flags;
};

struct planck_elf32_image {
	struct planck_elf32_segment segments[PLANCK_WIFI_MAX_ELF_SEGMENTS];
	uint32_t segment_count;
	uint32_t header_file_bytes;
	uint32_t hash_index;
	uint32_t hash_offset;
	uint32_t hash_file_bytes;
	uint32_t metadata_bytes;
	uint32_t min_physical;
	uint32_t max_physical;
	uint8_t relocatable;
};

int planck_elf32_parse(const uint8_t *header_and_program_headers,
	size_t length, uint32_t file_bytes, struct planck_elf32_image *image);
int planck_elf32_segment_offset(const struct planck_elf32_image *image,
	uint32_t index, uint32_t memory_base, uint64_t memory_size,
	uint64_t *offset);

struct planck_cmd_db {
	const uint8_t *bytes;
	uint32_t size;
};

struct planck_cmd_db_entry {
	uint32_t address;
	const uint8_t *auxiliary;
	uint32_t auxiliary_bytes;
};

int planck_cmd_db_init(const uint8_t *bytes, uint32_t size,
	struct planck_cmd_db *db);
int planck_cmd_db_find(const struct planck_cmd_db *db, const char *name,
	struct planck_cmd_db_entry *entry);

struct planck_rpmh_command {
	uint32_t address;
	uint32_t data;
};

int planck_rpmh_build_modem_batch(const struct planck_cmd_db *db,
	struct planck_rpmh_command *commands, size_t capacity, size_t *count);

struct planck_scm_vmperm {
	uint32_t vmid;
	uint32_t permission;
};

struct planck_scm_call {
	uint64_t function;
	uint64_t arginfo;
	uint64_t args[4];
};

int planck_scm_assign_metadata(uint8_t *metadata, uint64_t metadata_pa,
	uint64_t address, uint64_t size, uint32_t vmid, uint32_t permission,
	struct planck_scm_call *call);
int planck_scm_assign_metadata_owners(uint8_t *metadata,
	uint64_t metadata_pa, uint64_t address, uint64_t size,
	const struct planck_scm_vmperm *owners, size_t owner_count,
	struct planck_scm_call *call);
int planck_scm_assign_metadata_transition(uint8_t *metadata,
	uint64_t metadata_pa, uint64_t address, uint64_t size,
	const uint32_t *from_vmids, size_t from_count,
	const struct planck_scm_vmperm *owners, size_t owner_count,
	struct planck_scm_call *call);
int planck_scm_function(uint32_t owner, uint32_t service, uint32_t command,
	uint64_t *function);
int planck_scm_result_supported(int64_t x0, uint64_t x1);

struct planck_wifi_glink_header {
	uint16_t command;
	uint16_t parameter1;
	uint32_t parameter2;
};

size_t planck_wifi_glink_build(uint8_t *out, size_t capacity,
	const struct planck_wifi_glink_header *header);
int planck_wifi_glink_parse(const uint8_t *data, size_t length,
	struct planck_wifi_glink_header *header, const uint8_t **payload,
	size_t *payload_length);
int planck_wifi_board_extract(const uint8_t *data, size_t length,
	const char *board_name, const uint8_t **board,
	uint32_t *board_length);

struct planck_wifi_qrtr_header {
	uint32_t type;
	uint32_t source_node;
	uint32_t source_port;
	uint32_t confirm_rx;
	uint32_t size;
	uint32_t destination_node;
	uint32_t destination_port;
};

size_t planck_wifi_qrtr_build(uint8_t *out, size_t capacity,
	const struct planck_wifi_qrtr_header *header,
	const uint8_t *payload, size_t payload_length);
int planck_wifi_qrtr_parse(const uint8_t *data, size_t length,
	struct planck_wifi_qrtr_header *header, const uint8_t **payload,
	size_t *payload_length);
int planck_wifi_qrtr_parse_server(const uint8_t *data, size_t length,
	uint32_t *service, uint32_t *version, uint32_t *instance,
	uint32_t *node, uint32_t *port, int *up);

struct planck_wifi_qmi_message {
	uint8_t type;
	uint16_t transaction;
	uint16_t message_id;
	uint16_t length;
	const uint8_t *tlvs;
};

struct planck_wifi_qmi_builder {
	uint8_t *data;
	size_t capacity;
	size_t used;
	int error;
};

void planck_wifi_qmi_begin(struct planck_wifi_qmi_builder *builder,
	uint8_t *data, size_t capacity, uint8_t type, uint16_t transaction,
	uint16_t message_id);
void planck_wifi_qmi_add_tlv(struct planck_wifi_qmi_builder *builder,
	uint8_t tag, const uint8_t *data, uint16_t length);
void planck_wifi_qmi_add_u8(struct planck_wifi_qmi_builder *builder,
	uint8_t tag, uint8_t value);
void planck_wifi_qmi_add_u16(struct planck_wifi_qmi_builder *builder,
	uint8_t tag, uint16_t value);
void planck_wifi_qmi_add_u32(struct planck_wifi_qmi_builder *builder,
	uint8_t tag, uint32_t value);
void planck_wifi_qmi_add_u64(struct planck_wifi_qmi_builder *builder,
	uint8_t tag, uint64_t value);
size_t planck_wifi_qmi_finish(struct planck_wifi_qmi_builder *builder);
int planck_wifi_qmi_parse(const uint8_t *data, size_t length,
	struct planck_wifi_qmi_message *message);
int planck_wifi_qmi_tlv(const struct planck_wifi_qmi_message *message,
	uint8_t tag, const uint8_t **data, uint16_t *length);
int planck_wifi_qmi_response(const struct planck_wifi_qmi_message *message,
	uint16_t transaction, uint16_t message_id,
	uint16_t *remote_error);

size_t planck_wifi_wlfw_ind_register(uint8_t *out, size_t capacity,
	uint16_t transaction, uint32_t client_id, int fw_ready_enable,
	int msa_ready_enable, int pin_connect_enable);
size_t planck_wifi_wlfw_host_cap(uint8_t *out, size_t capacity,
	uint16_t transaction, uint32_t daemon_support);
size_t planck_wifi_wlfw_msa_info(uint8_t *out, size_t capacity,
	uint16_t transaction, uint64_t base, uint32_t size);
size_t planck_wifi_wlfw_msa_ready(uint8_t *out, size_t capacity,
	uint16_t transaction);
size_t planck_wifi_wlfw_bdf_download(uint8_t *out, size_t capacity,
	uint16_t transaction, uint32_t total_size, uint32_t segment_id,
	const uint8_t *data, uint32_t length, int end);
size_t planck_wifi_wlfw_wlan_mode(uint8_t *out, size_t capacity,
	uint16_t transaction, uint32_t mode, int have_hw_debug,
	uint8_t hw_debug);
size_t planck_wifi_wlfw_cal_report(uint8_t *out, size_t capacity,
	uint16_t transaction);

struct planck_wifi_ce_tgt_cfg {
	uint32_t pipe_num;
	uint32_t pipe_dir;
	uint32_t nentries;
	uint32_t nbytes_max;
	uint32_t flags;
};

struct planck_wifi_ce_svc_cfg {
	uint32_t service_id;
	uint32_t pipe_dir;
	uint32_t pipe_num;
};

struct planck_wifi_shadow_reg {
	uint16_t id;
	uint16_t offset;
};

struct planck_wifi_wlan_cfg {
	const struct planck_wifi_ce_tgt_cfg *target;
	size_t target_count;
	const struct planck_wifi_ce_svc_cfg *service;
	size_t service_count;
	const struct planck_wifi_shadow_reg *shadow;
	size_t shadow_count;
	const uint32_t *shadow_v2;
	size_t shadow_v2_count;
};

size_t planck_wifi_wlfw_wlan_cfg(uint8_t *out, size_t capacity,
	uint16_t transaction, const struct planck_wifi_wlan_cfg *config);

struct planck_wifi_capability {
	uint8_t chip_info_valid;
	uint8_t board_info_valid;
	uint8_t soc_info_valid;
	uint8_t fw_version_valid;
	uint8_t fw_build_id_valid;
	uint8_t num_macs_valid;
	uint32_t chip_id;
	uint32_t chip_family;
	uint32_t board_id;
	uint32_t soc_id;
	uint32_t fw_version;
	uint8_t num_macs;
	char fw_build_timestamp[33];
	char fw_build_id[129];
};

int planck_wifi_wlfw_parse_cap(const struct planck_wifi_qmi_message *message,
	struct planck_wifi_capability *capability);

struct planck_wifi_wlfw_msa_region {
	uint64_t address;
	uint32_t size;
	uint8_t secure;
};

int planck_wifi_wlfw_parse_msa_info(
	const struct planck_wifi_qmi_message *message, uint64_t base,
	uint32_t size, struct planck_wifi_wlfw_msa_region *regions,
	size_t capacity, size_t *count);

struct planck_wifi_glink_io {
	void *context;
	uint32_t (*read32)(void *context, uint32_t offset);
	void (*write32)(void *context, uint32_t offset, uint32_t value);
	void (*barrier)(void *context);
	void (*kick)(void *context);
};

struct planck_wifi_glink_local_intent {
	uint8_t *data;
	uint32_t size;
	uint32_t id;
	uint32_t fill;
};

struct planck_wifi_glink_remote_intent {
	uint32_t id;
	uint32_t size;
	uint8_t busy;
	uint8_t valid;
};

struct planck_wifi_glink_pending {
	uint8_t frame[PLANCK_WIFI_GLINK_PENDING_BYTES];
	uint32_t length;
};

struct planck_wifi_glink {
	const struct planck_wifi_glink_io *io;
	uint32_t desc_offset;
	uint32_t tx_offset;
	uint32_t tx_bytes;
	uint32_t rx_offset;
	uint32_t rx_bytes;
	uint16_t lcid;
	uint16_t rcid;
	uint32_t features;
	uint32_t next_local_id;
	struct planck_wifi_glink_local_intent
	    local[PLANCK_WIFI_GLINK_MAX_LOCAL_INTENTS];
	size_t local_count;
	struct planck_wifi_glink_remote_intent
	    remote[PLANCK_WIFI_GLINK_MAX_REMOTE_INTENTS];
	struct planck_wifi_glink_pending
	    pending[PLANCK_WIFI_GLINK_MAX_PENDING];
	size_t pending_count;
	void (*data_callback)(void *context, const uint8_t *data,
	    size_t length);
	void *data_context;
	uint32_t rx_messages;
	uint32_t tx_messages;
	uint32_t rx_data_bytes;
	uint32_t rx_errors;
	uint32_t tx_kicks;
	uint32_t last_command;
	uint8_t version_sent;
	uint8_t remote_version_seen;
	uint8_t version_acked;
	uint8_t remote_open_seen;
	uint8_t local_open_sent;
	uint8_t open_ack_received;
	uint8_t reserved;
	uint8_t channel_up;
	uint8_t failed;
};

int planck_wifi_glink_init(struct planck_wifi_glink *glink,
	const struct planck_wifi_glink_io *io, uint32_t desc_offset,
	uint32_t tx_offset, uint32_t tx_bytes, uint32_t rx_offset,
	uint32_t rx_bytes);
int planck_wifi_glink_config_intents(struct planck_wifi_glink *glink,
	uint8_t *const *buffers, const uint32_t *sizes, size_t count);
int planck_wifi_glink_start(struct planck_wifi_glink *glink);
int planck_wifi_glink_send(struct planck_wifi_glink *glink,
	const uint8_t *data, size_t length);
int planck_wifi_glink_request_intent(struct planck_wifi_glink *glink,
	uint32_t size);
int planck_wifi_glink_poll(struct planck_wifi_glink *glink);

struct planck_wifi_rmtfs_file {
	char path[24];
	uint8_t *data;
	uint32_t bytes;
	int (*read_sector)(void *context, uint32_t sector, uint8_t *buffer);
	void *read_context;
};

struct planck_wifi_rmtfs {
	struct planck_wifi_rmtfs_file files[PLANCK_WIFI_RMTFS_MAX_FILES];
	size_t file_count;
	uint8_t *shared;
	uint64_t shared_pa;
	uint32_t shared_size;
	uint32_t opened[PLANCK_WIFI_RMTFS_MAX_FILES];
	uint32_t requests;
	uint32_t errors;
	uint32_t sectors_read;
	uint32_t sectors_written;
	uint16_t last_message_id;
	uint16_t last_result;
	uint16_t last_error;
	uint32_t last_caller;
	uint8_t last_direction;
	uint8_t last_entries;
	uint32_t last_first_sector;
	uint32_t last_first_count;
	uint32_t last_first_phys;
};

void planck_wifi_rmtfs_init(struct planck_wifi_rmtfs *rmtfs,
	uint8_t *shared, uint64_t shared_pa, uint32_t shared_size);
int planck_wifi_rmtfs_add_file(struct planck_wifi_rmtfs *rmtfs,
	const char *path, uint8_t *data, uint32_t bytes);
int planck_wifi_rmtfs_add_reader(struct planck_wifi_rmtfs *rmtfs,
	const char *path, uint32_t bytes,
	int (*read_sector)(void *context, uint32_t sector, uint8_t *buffer),
	void *read_context);
int planck_wifi_rmtfs_handle(struct planck_wifi_rmtfs *rmtfs,
	const uint8_t *request, size_t length, uint8_t *response,
	size_t capacity, size_t *response_length);

/* ---- qsmmu-v500 stage-1 and WCN3990 W4 data-plane helpers ------------ */
#define PLANCK_WIFI_SMMU_SIZE PLANCK_WIFI_APPS_SMMU_SIZE
#define PLANCK_WIFI_SMMU_SID PLANCK_WIFI_WLAN_SID
#define PLANCK_WIFI_SMMU_SID_MASK PLANCK_WIFI_WLAN_SID_MASK
#define PLANCK_WIFI_SMMU_IOVA_BASE 0xa0000000u
#define PLANCK_WIFI_SMMU_IOVA_SIZE 0x10000000u
#define PLANCK_WIFI_SMMU_DMA_MAX_BYTES 0x00800000u
#define PLANCK_WIFI_SMMU_PAGE_SIZE 4096u
#define PLANCK_WIFI_SMMU_L3_PAGES 4u

#define PLANCK_WIFI_SMMU_REG_SCR0 0x0000u
#define PLANCK_WIFI_SMMU_REG_ID0 0x0020u
#define PLANCK_WIFI_SMMU_REG_ID1 0x0024u
#define PLANCK_WIFI_SMMU_REG_ID2 0x0028u
#define PLANCK_WIFI_SMMU_REG_GFSR 0x0048u
#define PLANCK_WIFI_SMMU_REG_GFSYNR0 0x0050u
#define PLANCK_WIFI_SMMU_GFSR_USF (1u << 1)
#define PLANCK_WIFI_SMMU_REG_SMR(index) (0x0800u + ((index) << 2))
#define PLANCK_WIFI_SMMU_REG_S2CR(index) (0x0c00u + ((index) << 2))
#define PLANCK_WIFI_SMMU_SCR0_CLIENTPD (1u << 0)
#define PLANCK_WIFI_SMMU_SCR0_USFCFG (1u << 10)
#define PLANCK_WIFI_SMMU_ID0_NUMSMRG_MASK 0xffu
#define PLANCK_WIFI_SMMU_ID1_PAGESIZE (1u << 31)
#define PLANCK_WIFI_SMMU_ID1_NUMPAGENDXB_SHIFT 28
#define PLANCK_WIFI_SMMU_ID1_NUMPAGENDXB_MASK 0x7u
#define PLANCK_WIFI_SMMU_ID1_NUMCB_MASK 0xffu
#define PLANCK_WIFI_SMMU_SMR_VALID (1u << 31)
#define PLANCK_WIFI_SMMU_SMR_ID_MASK 0xffffu
#define PLANCK_WIFI_SMMU_SMR_MASK_SHIFT 16
#define PLANCK_WIFI_SMMU_S2CR_CBNDX_MASK 0xffu
#define PLANCK_WIFI_SMMU_S2CR_TYPE_SHIFT 16
#define PLANCK_WIFI_SMMU_S2CR_TYPE_MASK 0x3u
#define PLANCK_WIFI_SMMU_TYPE_TRANSLATE 0u
#define PLANCK_WIFI_SMMU_TYPE_BYPASS 1u
#define PLANCK_WIFI_SMMU_TYPE_FAULT 2u
#define PLANCK_WIFI_SMMU_MAX_STREAMS 128u
#define PLANCK_WIFI_SMMU_MAX_CB 128u
#define PLANCK_WIFI_SMMU_GR1_CBAR(cb) ((cb) << 2)
#define PLANCK_WIFI_SMMU_GR1_CBA2R(cb) (0x0800u + ((cb) << 2))
#define PLANCK_WIFI_SMMU_CBAR_TYPE_SHIFT 16
#define PLANCK_WIFI_SMMU_CBAR_TYPE_MASK 0x3u
#define PLANCK_WIFI_SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS 1u
#define PLANCK_WIFI_SMMU_CB_SCTLR 0x0000u
#define PLANCK_WIFI_SMMU_CB_TCR2 0x0010u
#define PLANCK_WIFI_SMMU_CB_TTBR0 0x0020u
#define PLANCK_WIFI_SMMU_CB_TTBR1 0x0028u
#define PLANCK_WIFI_SMMU_CB_TCR 0x0030u
#define PLANCK_WIFI_SMMU_CB_MAIR0 0x0038u
#define PLANCK_WIFI_SMMU_CB_MAIR1 0x003cu
#define PLANCK_WIFI_SMMU_CB_FSR 0x0058u
#define PLANCK_WIFI_SMMU_CB_FAR 0x0060u
#define PLANCK_WIFI_SMMU_CB_FSYNR0 0x0068u
#define PLANCK_WIFI_SMMU_SCTLR_M (1u << 0)
#define PLANCK_WIFI_SMMU_FSR_FAULT 0xc00001feu

#define PLANCK_WIFI_SMMU_PTE_VALID (1ull << 0)
#define PLANCK_WIFI_SMMU_PTE_TABLE_OR_PAGE (1ull << 1)
#define PLANCK_WIFI_SMMU_PTE_AF (1ull << 10)
#define PLANCK_WIFI_SMMU_PTE_SH_INNER (3ull << 8)
#define PLANCK_WIFI_SMMU_PTE_NG (1ull << 11)
#define PLANCK_WIFI_SMMU_PTE_AP_UNPRIV (1ull << 6)
#define PLANCK_WIFI_SMMU_PTE_PXN (1ull << 53)
#define PLANCK_WIFI_SMMU_PTE_UXN (1ull << 54)
#define PLANCK_WIFI_SMMU_PTE_ADDR_MASK 0x0000fffffffff000ull
#define PLANCK_WIFI_SMMU_ATTR_INDEX_MASK 0x7ull
#define PLANCK_WIFI_SMMU_DEFAULT_ATTR 0u
#define PLANCK_WIFI_SMMU_TABLE_DESCRIPTOR \
	(PLANCK_WIFI_SMMU_PTE_VALID | \
	PLANCK_WIFI_SMMU_PTE_TABLE_OR_PAGE)

struct planck_wifi_smmu_tables {
	uint64_t l1[512];
	uint64_t l2[512];
	uint64_t l3[PLANCK_WIFI_SMMU_L3_PAGES][512];
	uint64_t l1_pa;
	uint64_t l2_pa;
	uint64_t l3_pa[PLANCK_WIFI_SMMU_L3_PAGES];
};

int planck_wifi_smmu_init(struct planck_wifi_smmu_tables *tables,
	uint64_t l1_pa, uint64_t l2_pa,
	const uint64_t l3_pa[PLANCK_WIFI_SMMU_L3_PAGES]);
int planck_wifi_smmu_map(struct planck_wifi_smmu_tables *tables,
	uint32_t iova_base, uint64_t pa_base, uint32_t bytes,
	uint32_t attr_index);
int planck_wifi_smmu_translate(
	const struct planck_wifi_smmu_tables *tables, uint32_t iova,
	uint64_t *pa);

struct planck_wifi_smmu_scan {
	uint32_t scr0;
	uint32_t id0;
	uint32_t id1;
	uint32_t id2;
	uint32_t nsmrg;
	uint32_t numcb;
	uint32_t pgshift;
	uint32_t numpage;
	uint32_t gr1_offset;
	uint32_t layout_valid;
	uint32_t valid_smrs;
	uint32_t matching_smrs;
	uint32_t match_index;
	uint32_t match_smr;
	uint32_t match_s2cr;
	uint32_t match_cb;
	uint32_t match_type;
	int32_t free_smr;
	uint32_t free_smr_s2cr;
	int32_t free_cb;
	uint32_t cb_scanned;
	uint32_t cb_used[PLANCK_WIFI_SMMU_MAX_CB / 32u];
	uint32_t cb_busy[PLANCK_WIFI_SMMU_MAX_CB / 32u];
};

int planck_wifi_smmu_smr_matches(uint32_t smr, uint16_t sid);
int planck_wifi_smmu_scan_init(struct planck_wifi_smmu_scan *scan,
	uint32_t scr0, uint32_t id0, uint32_t id1, uint32_t id2);
void planck_wifi_smmu_scan_smr(struct planck_wifi_smmu_scan *scan,
	uint32_t index, uint32_t smr, uint32_t s2cr);
void planck_wifi_smmu_scan_cb(struct planck_wifi_smmu_scan *scan,
	uint32_t cb, uint32_t cbar, uint32_t cba2r, uint32_t sctlr);
uint32_t planck_wifi_smmu_scan_cb_base(
	const struct planck_wifi_smmu_scan *scan, uint32_t cb);
void planck_wifi_smmu_scan_finish(struct planck_wifi_smmu_scan *scan);

#define PLANCK_WIFI_SMMU_REG_GR0_TLBGSYNC 0x0070u
#define PLANCK_WIFI_SMMU_REG_GR0_TLBGSTATUS 0x0074u
#define PLANCK_WIFI_SMMU_CB_S1_TLBIASID 0x0610u
#define PLANCK_WIFI_SMMU_CB_TLBSYNC 0x07f0u
#define PLANCK_WIFI_SMMU_CB_TLBSTATUS 0x07f4u
#define PLANCK_WIFI_SMMU_CBAR_S1 0x0001f300u
#define PLANCK_WIFI_SMMU_CBA2R_VA64 0x00000001u
#define PLANCK_WIFI_SMMU_TCR_S1 0x0080351cu
#define PLANCK_WIFI_SMMU_TCR2_S1 0x00038011u
#define PLANCK_WIFI_SMMU_MAIR0_S1 0xf404ff44u
#define PLANCK_WIFI_SMMU_MAIR1_S1 0x00000000u
#define PLANCK_WIFI_SMMU_SCTLR_S1 0x00000067u
#define PLANCK_WIFI_SMMU_SMR_WLAN \
	(PLANCK_WIFI_SMMU_SMR_VALID | \
	((uint32_t)PLANCK_WIFI_SMMU_SID_MASK << \
	PLANCK_WIFI_SMMU_SMR_MASK_SHIFT) | \
	(uint32_t)PLANCK_WIFI_SMMU_SID)

struct planck_wifi_smmu_config {
	uint32_t cbar;
	uint32_t cba2r;
	uint32_t tcr;
	uint32_t tcr2;
	uint32_t mair0;
	uint32_t mair1;
	uint32_t sctlr;
	uint32_t smr;
	uint32_t s2cr;
	uint64_t ttbr0;
};

int planck_wifi_smmu_config_build(struct planck_wifi_smmu_config *config,
	uint32_t smr_index, uint32_t cb, uint64_t l1_pa);

#define PLANCK_WIFI_CE_COUNT PLANCK_WIFI_WLAN_CE_COUNT
#define PLANCK_WIFI_CE_STRIDE PLANCK_WIFI_WLAN_CE_STRIDE
#define PLANCK_WIFI_CE_OFFSET PLANCK_WIFI_WLAN_CE_OFFSET
#define PLANCK_WIFI_CE_REG_SRC_BASE_LOW 0x0000u
#define PLANCK_WIFI_CE_REG_SRC_BASE_HIGH 0x0004u
#define PLANCK_WIFI_CE_REG_SRC_SIZE 0x0008u
#define PLANCK_WIFI_CE_REG_DST_BASE_LOW 0x000cu
#define PLANCK_WIFI_CE_REG_DST_BASE_HIGH 0x0010u
#define PLANCK_WIFI_CE_REG_DST_SIZE 0x0014u
#define PLANCK_WIFI_CE_REG_CTRL1 0x0018u
#define PLANCK_WIFI_CE_REG_HOST_IE 0x002cu
#define PLANCK_WIFI_CE_REG_STATUS 0x0030u
#define PLANCK_WIFI_CE_REG_MISC_IE 0x0034u
#define PLANCK_WIFI_CE_REG_SRC_WRITE 0x003cu
#define PLANCK_WIFI_CE_REG_DST_WRITE 0x0040u
#define PLANCK_WIFI_CE_REG_SRC_READ 0x0044u
#define PLANCK_WIFI_CE_REG_DST_READ 0x0048u
#define PLANCK_WIFI_CE_REG_SRC_WM 0x004cu
#define PLANCK_WIFI_CE_REG_DST_WM 0x0050u
#define PLANCK_WIFI_CE_WRAPPER_RRI_LOW 0x0004u
#define PLANCK_WIFI_CE_WRAPPER_RRI_HIGH 0x0008u
#define PLANCK_WIFI_CE_ATTR_DIS_INTR 8u
#define PLANCK_WIFI_CE_DESC_BYTES 16u
#define PLANCK_WIFI_CE_DESC_FLAG_GATHER 1u
#define PLANCK_WIFI_CE_DESC_HIGH_GATHER (1u << 31)
#define PLANCK_WIFI_CE_CTRL1_RESET 0x00080000u
#define PLANCK_WIFI_CE_CTRL1_SRC_RING (1u << 17)
#define PLANCK_WIFI_CE_CTRL1_DST_RING (1u << 18)
#define PLANCK_WIFI_CE_SHADOW_SEND_0 0x0000u
#define PLANCK_WIFI_CE_SHADOW_SEND_3 0x000cu
#define PLANCK_WIFI_CE_SHADOW_SEND_4 0x0010u
#define PLANCK_WIFI_CE_SHADOW_SEND_5 0x0014u
#define PLANCK_WIFI_CE_SHADOW_SEND_7 0x001cu

struct planck_wifi_ce_host_cfg {
	uint32_t flags;
	uint32_t src_n;
	uint32_t src_max;
	uint32_t dst_n;
	uint32_t callback;
};

extern const struct planck_wifi_ce_host_cfg planck_wifi_ce_host_cfg[];
extern const size_t planck_wifi_ce_host_cfg_count;

void planck_wifi_ce_desc_build(uint8_t desc[PLANCK_WIFI_CE_DESC_BYTES],
	uint32_t iova, uint16_t bytes, uint16_t flags, int gather);
int planck_wifi_htc_service_map(uint16_t service, uint8_t *uplink,
	uint8_t *downlink);

#define PLANCK_WIFI_HTC_MAX_ENDPOINTS 9u
#define PLANCK_WIFI_HTC_HEADER_BYTES 8u
#define PLANCK_WIFI_HTC_MAX_TX_BYTES 2048u
#define PLANCK_WIFI_HTC_MAX_RX_BYTES 4096u
#define PLANCK_WIFI_HTC_FLAG_NEED_CREDIT_UPDATE 1u
#define PLANCK_WIFI_HTC_FLAG_TRAILER 2u
#define PLANCK_WIFI_HTC_MSG_READY 1u
#define PLANCK_WIFI_HTC_MSG_CONNECT_SERVICE 2u
#define PLANCK_WIFI_HTC_MSG_CONNECT_SERVICE_RESP 3u
#define PLANCK_WIFI_HTC_MSG_SETUP_COMPLETE_EX 5u
#define PLANCK_WIFI_HTC_SERVICE_CONTROL 0x0001u
#define PLANCK_WIFI_HTC_SERVICE_WMI 0x0100u
#define PLANCK_WIFI_HTC_SERVICE_HTT 0x0300u
#define PLANCK_WIFI_HTC_SERVICE_LOG 0x0600u

struct planck_wifi_htc_ready {
	uint16_t credit_count;
	uint16_t credit_size;
	uint16_t alt_credit_size;
	uint8_t max_endpoints;
	uint8_t version;
	uint8_t bundle;
	uint8_t extended;
};

struct planck_wifi_htc_connect {
	uint8_t status;
	uint8_t endpoint;
	uint16_t max_len;
};

struct planck_wifi_htc_rx_info {
	uint8_t endpoint;
	uint8_t flags;
	uint16_t length;
	uint16_t trailer;
	const uint8_t *payload;
	uint32_t payload_length;
};

int planck_wifi_htc_parse_ready(const uint8_t *data, size_t length,
	struct planck_wifi_htc_ready *ready);
int planck_wifi_htc_parse_connect(const uint8_t *data, size_t length,
	uint16_t service, struct planck_wifi_htc_connect *connect);
size_t planck_wifi_htc_build_connect(uint8_t *out, size_t capacity,
	uint16_t service, uint16_t total_credits);
size_t planck_wifi_htc_build_setup_complete(uint8_t *out, size_t capacity);
size_t planck_wifi_htc_build_send(uint8_t *out, size_t capacity,
	uint8_t endpoint, uint8_t flags, uint8_t sequence,
	const uint8_t *payload, uint32_t bytes);
int planck_wifi_htc_parse_rx(const uint8_t *data, size_t length,
	uint32_t endpoint_count, int32_t *credits,
	struct planck_wifi_htc_rx_info *info);

#define PLANCK_WIFI_WMI_MAX_CHUNKS 16u
#define PLANCK_WIFI_WMI_MAX_MEM_REQUESTS 16u
#define PLANCK_WIFI_WMI_CHANNELS 38u
#define PLANCK_WIFI_WMI_CMD_PDEV_SET_PARAM 0x4003u
#define PLANCK_WIFI_WMI_CMD_PDEV_SET_REGDOMAIN 0x4001u
#define PLANCK_WIFI_WMI_CMD_SCAN_CHAN_LIST 0x3003u
#define PLANCK_WIFI_WMI_CMD_VDEV_CREATE 0x5001u
#define PLANCK_WIFI_WMI_CMD_START_SCAN 0x3001u
#define PLANCK_WIFI_WMI_CMD_INIT 0x0001u
#define PLANCK_WIFI_WMI_EVENT_SERVICE_READY 1u
#define PLANCK_WIFI_WMI_EVENT_READY 2u
#define PLANCK_WIFI_WMI_EVENT_SERVICE_AVAILABLE 3u
#define PLANCK_WIFI_WMI_EVENT_SCAN 0x3001u
#define PLANCK_WIFI_WMI_EVENT_CHAN_INFO 0x4002u
#define PLANCK_WIFI_WMI_EVENT_MGMT_RX 0x7001u
#define PLANCK_WIFI_WMI_TLV_SERVICE_READY 32u
#define PLANCK_WIFI_WMI_TLV_REG_CAPS 33u
#define PLANCK_WIFI_WMI_TLV_MEM_REQ 34u
#define PLANCK_WIFI_WMI_TLV_READY 35u
#define PLANCK_WIFI_WMI_TLV_INIT_CMD 74u
#define PLANCK_WIFI_WMI_TLV_RESOURCE_CFG 75u
#define PLANCK_WIFI_WMI_TLV_MEM_CHUNK 76u
#define PLANCK_WIFI_WMI_ABI_VER0 0x01000000u
#define PLANCK_WIFI_WMI_ABI_VER1 53u
#define PLANCK_WIFI_WMI_ABI_NS0 0x5f414351u
#define PLANCK_WIFI_WMI_ABI_NS1 0x00004c4du

struct planck_wifi_wmi_mem_request {
	uint32_t id;
	uint32_t unit_size;
	uint32_t flags;
	uint32_t units;
};

struct planck_wifi_wmi_service_ready {
	uint8_t abi_valid;
	uint8_t rx_full_reorder;
	uint8_t ack_rssi;
	uint8_t extend_address;
	uint32_t fw_build;
	uint32_t abi_version;
	uint32_t abi_minor;
	uint32_t service_words;
	uint32_t num_mem_requests;
	uint32_t regdomain;
	uint32_t reg_2g_low;
	uint32_t reg_2g_high;
	uint32_t reg_5g_low;
	uint32_t reg_5g_high;
	uint32_t scan_channels;
	uint32_t board_id;
	struct planck_wifi_wmi_mem_request
	    requests[PLANCK_WIFI_WMI_MAX_MEM_REQUESTS];
};

struct planck_wifi_wmi_mem_chunk {
	uint32_t id;
	uint32_t iova;
	uint32_t bytes;
	uint32_t upper;
};

const uint8_t *planck_wifi_wmi_tlv(const uint8_t *data, uint32_t length,
	uint16_t tag, unsigned int nth, uint16_t *out_length);
int planck_wifi_wmi_event_id(const uint8_t *data, size_t length,
	uint32_t *id, const uint8_t **payload, uint32_t *payload_length);
int planck_wifi_wmi_parse_service_ready(const uint8_t *data,
	size_t length, struct planck_wifi_wmi_service_ready *ready);
int planck_wifi_wmi_parse_service_available(const uint8_t *data,
	size_t length, int *ack_rssi, int *extend_address);
size_t planck_wifi_wmi_build_init(uint8_t *out, size_t capacity,
	const struct planck_wifi_wmi_mem_chunk *chunks, size_t chunk_count,
	int rx_full_reorder, int ack_rssi, int extend_address);
size_t planck_wifi_wmi_build_pdev_param(uint8_t *out, size_t capacity,
	uint32_t param_id, uint32_t value);
size_t planck_wifi_wmi_build_regdomain(uint8_t *out, size_t capacity);
size_t planck_wifi_wmi_build_scan_channel_list(uint8_t *out,
	size_t capacity);
size_t planck_wifi_wmi_build_vdev_create(uint8_t *out, size_t capacity,
	const uint8_t mac[6]);
size_t planck_wifi_wmi_build_start_scan(uint8_t *out, size_t capacity,
	uint32_t scan_id);

struct planck_wifi_wmi_ready_event {
	uint32_t sw_version;
	uint32_t abi_version;
	uint32_t status;
};

struct planck_wifi_wmi_scan_event {
	uint32_t type;
	uint32_t reason;
	uint32_t mhz;
};

struct planck_wifi_wmi_chan_info {
	int32_t noise;
	uint32_t clear;
	uint32_t cycles;
};

struct planck_wifi_wmi_mgmt_rx {
	uint32_t channel;
	uint32_t snr;
	uint32_t frame_length;
	uint32_t status;
	uint32_t frame_bytes;
	const uint8_t *frame;
	const uint8_t *bssid;
	uint8_t frame_type;
	uint16_t beacon_interval;
	uint16_t capability;
};

int planck_wifi_wmi_parse_ready(const uint8_t *data, size_t length,
	struct planck_wifi_wmi_ready_event *ready);
int planck_wifi_wmi_parse_scan_event(const uint8_t *data, size_t length,
	struct planck_wifi_wmi_scan_event *event);
int planck_wifi_wmi_parse_chan_info(const uint8_t *data, size_t length,
	struct planck_wifi_wmi_chan_info *info);
int planck_wifi_wmi_parse_mgmt_rx(const uint8_t *data, size_t length,
	struct planck_wifi_wmi_mgmt_rx *info);

#define PLANCK_WIFI_HTT_RX_RING_ENTRIES 2048u
#define PLANCK_WIFI_HTT_RX_RING_FILL 1023u
#define PLANCK_WIFI_HTT_RX_BUFFER_BYTES 2048u
#define PLANCK_WIFI_HTT_FRAG_DESCRIPTORS 1056u
#define PLANCK_WIFI_HTT_FRAG_DESC_BYTES 72u
#define PLANCK_WIFI_HTT_MSG_VERSION 0u
size_t planck_wifi_htt_build_version(uint8_t *out, size_t capacity);
size_t planck_wifi_htt_build_frag_bank(uint8_t *out, size_t capacity,
	uint32_t frag_iova);
size_t planck_wifi_htt_build_rx_ring(uint8_t *out, size_t capacity,
	uint32_t index_iova, uint32_t ring_iova);
size_t planck_wifi_htt_build_aggr(uint8_t *out, size_t capacity);
int planck_wifi_htt_rx_ring_fill(uint8_t *ring, uint8_t *index,
	uint32_t ring_entries, uint32_t fill, uint32_t buffer_iova,
	uint32_t buffer_bytes);
int planck_wifi_htt_parse_version(const uint8_t *data, size_t length,
	uint8_t *major, uint8_t *minor);

#ifdef __cplusplus
}
#endif

#endif
