#include "PlanckWifiCore.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_SECTOR_BYTES 512u
#define FAT_SECTORS 70000u
#define FAT_RESERVED 32u
#define FAT_SIZE 540u
#define FAT_ROOT_CLUSTER 2u

static int failures;

#define CHECK(condition) do { \
	if (!(condition)) { \
		fprintf(stderr, "%s:%d: check failed: %s\n", \
		    __FILE__, __LINE__, #condition); \
		failures++; \
		return; \
	} \
} while (0)

static uint32_t
test_get32(const uint8_t *bytes)
{
	return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
	    ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static uint16_t
test_get16(const uint8_t *bytes)
{
	return (uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8);
}

static uint64_t
test_get64(const uint8_t *bytes)
{
	return (uint64_t)test_get32(bytes) |
	    ((uint64_t)test_get32(bytes + 4u) << 32);
}

static void
test_put16(uint8_t *bytes, uint16_t value)
{
	bytes[0] = (uint8_t)value;
	bytes[1] = (uint8_t)(value >> 8);
}

static void
test_put32(uint8_t *bytes, uint32_t value)
{
	bytes[0] = (uint8_t)value;
	bytes[1] = (uint8_t)(value >> 8);
	bytes[2] = (uint8_t)(value >> 16);
	bytes[3] = (uint8_t)(value >> 24);
}

static void
test_put64(uint8_t *bytes, uint64_t value)
{
	test_put32(bytes, (uint32_t)value);
	test_put32(bytes + 4u, (uint32_t)(value >> 32));
}

struct test_disk {
	uint8_t *bytes;
	uint64_t sectors;
};

static int
test_disk_read(void *context, uint64_t lba, uint32_t blocks, void *buffer)
{
	struct test_disk *disk = context;

	if (disk == NULL || buffer == NULL || lba > disk->sectors ||
	    blocks > disk->sectors - lba) {
		return -1;
	}
	memcpy(buffer, disk->bytes + lba * TEST_SECTOR_BYTES,
	    (size_t)blocks * TEST_SECTOR_BYTES);
	return 0;
}

static struct planck_block_reader
test_reader(struct test_disk *disk)
{
	struct planck_block_reader reader = {
		.context = disk,
		.read = test_disk_read,
	};

	return reader;
}

static int
test_rmtfs_read_sector(void *context, uint32_t sector, uint8_t *buffer)
{
	uint32_t *calls = context;
	uint32_t index;

	if (calls == NULL || buffer == NULL) {
		return -1;
	}
	(*calls)++;
	for (index = 0u; index < TEST_SECTOR_BYTES; index++) {
		buffer[index] = (uint8_t)(sector + index * 3u);
	}
	return 0;
}

static void
test_gpt(void)
{
	uint8_t bytes[16u * TEST_SECTOR_BYTES] = { 0 };
	struct test_disk disk = { bytes, 16u };
	struct planck_block_reader reader = test_reader(&disk);
	struct planck_gpt_partition partition;
	uint8_t *header = bytes + TEST_SECTOR_BYTES;
	uint8_t *entry = bytes + 2u * TEST_SECTOR_BYTES;

	memcpy(header, "EFI PART", 8u);
	test_put32(header + 12u, 92u);
	test_put64(header + 72u, 2u);
	test_put32(header + 80u, 4u);
	test_put32(header + 84u, 128u);
	test_put32(entry + 16u, 1u);
	test_put64(entry + 32u, 2048u);
	test_put64(entry + 40u, 4095u);

	CHECK(planck_gpt_first_partition(&reader, &partition) ==
	    PLANCK_WIFI_OK);
	CHECK(partition.first_lba == 2048u);
	CHECK(partition.last_lba == 4095u);

	memset(entry, 0, 128u);
	CHECK(planck_gpt_first_partition(&reader, &partition) ==
	    PLANCK_WIFI_ABSENT);
}

static void
test_fat_set_fat(const struct planck_fat32_fs *fs, uint8_t *bytes,
	uint32_t cluster, uint32_t value)
{
	uint64_t offset = (uint64_t)fs->partition_lba * TEST_SECTOR_BYTES +
	    (uint64_t)fs->fat_lba * TEST_SECTOR_BYTES +
	    (uint64_t)cluster * 4u;

	test_put32(bytes + offset, value);
}

static uint32_t
test_fat_cluster_offset(const struct planck_fat32_fs *fs, uint32_t cluster)
{
	return (uint32_t)((fs->partition_lba + fs->data_lba +
	    (uint64_t)(cluster - 2u) * fs->sectors_per_cluster) *
	    TEST_SECTOR_BYTES);
}

static uint8_t
test_fat_checksum(const uint8_t short_name[11])
{
	uint8_t sum = 0u;
	unsigned int index;

	for (index = 0u; index < 11u; index++) {
		sum = (uint8_t)(((sum & 1u) ? 0x80u : 0u) +
		    (sum >> 1) + short_name[index]);
	}
	return sum;
}

static void
test_fat_write_lfn(uint8_t *directory, uint32_t slot,
	const char *long_name, const uint8_t short_name[11])
{
	static const uint8_t positions[13] = {
		1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30
	};
	size_t length = strlen(long_name);
	size_t chunks = (length + 12u) / 13u;
	size_t chunk;

	for (chunk = chunks; chunk != 0u; chunk--) {
		uint8_t *entry = directory + (slot++) * 32u;
		size_t base = (chunk - 1u) * 13u;
		size_t index;

		memset(entry, 0, 32u);
		entry[0] = (uint8_t)chunk;
		if (chunk == chunks) {
			entry[0] |= 0x40u;
		}
		entry[11] = 0x0fu;
		entry[13] = test_fat_checksum(short_name);
		for (index = 0u; index < 13u; index++) {
			uint16_t value = 0xffffu;

			if (base + index < length) {
				value = (uint8_t)long_name[base + index];
			} else if (base + index == length) {
				value = 0u;
			}
			test_put16(entry + positions[index], value);
		}
	}
}

static void
test_fat_write_file(uint8_t *directory, uint32_t slot,
	const uint8_t short_name[11], uint32_t first_cluster,
	uint32_t bytes, const char *long_name)
{
	uint8_t *record = directory + slot * 32u;

	if (long_name != NULL) {
		test_fat_write_lfn(directory, slot, long_name,
		    short_name);
		slot += (uint32_t)((strlen(long_name) + 12u) / 13u);
		record = directory + slot * 32u;
	}
	memset(record, 0, 32u);
	memcpy(record, short_name, 11u);
	record[11] = 0x20u;
	test_put16(record + 20u, (uint16_t)(first_cluster >> 16));
	test_put16(record + 26u, (uint16_t)first_cluster);
	test_put32(record + 28u, bytes);
}

static void
test_fat_write_directory(uint8_t *directory, uint32_t slot,
	const uint8_t short_name[11], uint32_t first_cluster)
{
	uint8_t *record = directory + slot * 32u;

	memset(record, 0, 32u);
	memcpy(record, short_name, 11u);
	record[11] = 0x10u;
	test_put16(record + 20u, (uint16_t)(first_cluster >> 16));
	test_put16(record + 26u, (uint16_t)first_cluster);
}

static void
test_fat_build(uint8_t *bytes)
{
	uint8_t *boot = bytes;
	uint8_t *root;
	uint8_t *root_tail;
	uint8_t *efi;
	uint8_t *unixnu;
	static const uint8_t efi_name[11] = {
		'E', 'F', 'I', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '
	};
	static const uint8_t unixnu_name[11] = {
		'U', 'N', 'I', 'X', 'N', 'U', ' ', ' ', ' ', ' ', ' '
	};
	static const uint8_t file_name[11] = {
		'F', 'I', 'L', 'E', ' ', ' ', ' ', ' ', 'D', 'A', 'T'
	};
	static const uint8_t lfn_name[11] = {
		'L', 'O', 'N', 'G', 'F', 'I', '~', '1', 'B', 'I', 'N'
	};
	static const uint8_t fragmented_name[11] = {
		'F', 'R', 'A', 'G', ' ', ' ', ' ', ' ', 'B', 'I', 'N'
	};
	static const uint8_t contiguous_name[11] = {
		'C', 'O', 'N', 'T', ' ', ' ', ' ', ' ', 'B', 'I', 'N'
	};
	struct planck_fat32_fs fs;
	uint32_t cluster;
	uint8_t *directory;

	memset(bytes, 0, (size_t)FAT_SECTORS * TEST_SECTOR_BYTES);
	memcpy(boot + 3u, "MSWIN4.1", 8u);
	test_put16(boot + 11u, TEST_SECTOR_BYTES);
	boot[13] = 1u;
	test_put16(boot + 14u, FAT_RESERVED);
	boot[16] = 1u;
	test_put16(boot + 19u, 0u);
	test_put32(boot + 32u, FAT_SECTORS);
	test_put32(boot + 36u, FAT_SIZE);
	test_put32(boot + 44u, FAT_ROOT_CLUSTER);

	memset(&fs, 0, sizeof(fs));
	fs.partition_lba = 0u;
	fs.fat_lba = FAT_RESERVED;
	fs.data_lba = FAT_RESERVED + FAT_SIZE;
	fs.sectors_per_cluster = 1u;

	test_fat_set_fat(&fs, bytes, 2u, 10u);
	test_fat_set_fat(&fs, bytes, 10u, 0x0ffffff8u);
	test_fat_set_fat(&fs, bytes, 3u, 0x0ffffff8u);
	test_fat_set_fat(&fs, bytes, 4u, 0x0ffffff8u);
	test_fat_set_fat(&fs, bytes, 5u, 0x0ffffff8u);
	test_fat_set_fat(&fs, bytes, 20u, 21u);
	test_fat_set_fat(&fs, bytes, 21u, 22u);
	test_fat_set_fat(&fs, bytes, 22u, 0x0ffffff8u);
	test_fat_set_fat(&fs, bytes, 30u, 31u);
	test_fat_set_fat(&fs, bytes, 31u, 32u);
	test_fat_set_fat(&fs, bytes, 32u, 0x0ffffff8u);
	test_fat_set_fat(&fs, bytes, 40u, 0x0ffffff8u);

	root = bytes + test_fat_cluster_offset(&fs, 2u);
	for (cluster = 0u; cluster < 16u; cluster++) {
		root[cluster * 32u] = 0xe5u;
	}
	root_tail = bytes + test_fat_cluster_offset(&fs, 10u);
	test_fat_write_directory(root_tail, 0u, efi_name, 3u);
	test_fat_write_file(root_tail, 1u, lfn_name, 5u, 512u,
	    "abcdefghijklm");
	test_fat_write_file(root_tail, 3u, fragmented_name, 20u, 1300u,
	    NULL);
	test_fat_write_file(root_tail, 4u, contiguous_name, 30u, 1200u,
	    NULL);

	efi = bytes + test_fat_cluster_offset(&fs, 3u);
	test_fat_write_directory(efi, 0u, unixnu_name, 4u);
	unixnu = bytes + test_fat_cluster_offset(&fs, 4u);
	test_fat_write_file(unixnu, 0u, file_name, 40u, 7u, NULL);

	for (cluster = 0u; cluster < 512u; cluster++) {
		bytes[test_fat_cluster_offset(&fs, 5u) + cluster] =
		    (uint8_t)cluster;
	}
	directory = bytes;
	(void)directory;

	for (cluster = 0u; cluster < 1300u; cluster++) {
		uint32_t file_cluster = cluster < 512u ? 20u :
		    (cluster < 1024u ? 21u : 22u);
		uint32_t in_cluster = cluster % 512u;

		bytes[test_fat_cluster_offset(&fs, file_cluster) +
		    in_cluster] = (uint8_t)(cluster * 37u + 11u);
	}
	for (cluster = 0u; cluster < 1200u; cluster++) {
		uint32_t file_cluster = 30u + cluster / 512u;
		uint32_t in_cluster = cluster % 512u;

		bytes[test_fat_cluster_offset(&fs, file_cluster) +
		    in_cluster] = (uint8_t)(cluster * 13u + 7u);
	}
	bytes[test_fat_cluster_offset(&fs, 40u)] = 0x42u;
}

static void
test_fat(void)
{
	size_t bytes = (size_t)FAT_SECTORS * TEST_SECTOR_BYTES;
	uint8_t *disk_bytes = calloc(1u, bytes);
	struct test_disk disk;
	struct planck_block_reader reader;
	struct planck_fat32_fs fs;
	struct planck_fat32_file boot_directory;
	struct planck_fat32_file file;
	struct planck_fat32_file fragmented;
	struct planck_fat32_file contiguous;
	struct planck_fat32_stream stream;
	uint8_t output[2048];
	uint8_t seek_output[512];
	uint32_t got = 0u;
	uint32_t index;

	CHECK(disk_bytes != NULL);
	test_fat_build(disk_bytes);
	disk.bytes = disk_bytes;
	disk.sectors = FAT_SECTORS;
	reader = test_reader(&disk);

	CHECK(planck_fat32_config(&fs, &reader, 0u, &boot_directory) ==
	    PLANCK_WIFI_OK);
	CHECK(boot_directory.first_cluster == FAT_ROOT_CLUSTER);
	CHECK(fs.cluster_count > 65524u);

	CHECK(planck_fat32_find(&fs, "abcdefghijklm", &file) ==
	    PLANCK_WIFI_OK);
	CHECK(file.first_cluster == 5u);
	CHECK(file.bytes == 512u);
	CHECK(planck_fat32_find(&fs, "EFI/UniXNU/file.dat", &file) ==
	    PLANCK_WIFI_OK);
	CHECK(file.first_cluster == 40u);
	CHECK(file.bytes == 7u);
	CHECK(planck_fat32_find(&fs, "EFI/UniXNU/missing", &file) ==
	    PLANCK_WIFI_ABSENT);

	CHECK(planck_fat32_find(&fs, "FRAG.BIN", &fragmented) ==
	    PLANCK_WIFI_OK);
	CHECK(planck_fat32_stream_open(&stream, &fs, &fragmented) ==
	    PLANCK_WIFI_OK);
	CHECK(planck_fat32_stream_read(&stream, output, 700u, &got) ==
	    PLANCK_WIFI_OK);
	CHECK(got == 700u);
	CHECK(planck_fat32_stream_read(&stream, output + got, 600u,
	    &got) == PLANCK_WIFI_OK);
	CHECK(got == 600u);
	for (index = 0u; index < 1300u; index++) {
		CHECK(output[index] == (uint8_t)(index * 37u + 11u));
	}
	CHECK(planck_fat32_stream_read(&stream, output, 16u, &got) ==
	    PLANCK_WIFI_OK);
	CHECK(got == 0u);
	CHECK(planck_fat32_stream_seek(&stream, 1000u) == PLANCK_WIFI_OK);
	CHECK(planck_fat32_stream_read(&stream, seek_output, 300u, &got) ==
	    PLANCK_WIFI_OK);
	CHECK(got == 300u);
	for (index = 0u; index < 300u; index++) {
		CHECK(seek_output[index] ==
		    (uint8_t)((index + 1000u) * 37u + 11u));
	}

	CHECK(planck_fat32_find(&fs, "CONT.BIN", &contiguous) ==
	    PLANCK_WIFI_OK);
	CHECK(planck_fat32_stream_open(&stream, &fs, &contiguous) ==
	    PLANCK_WIFI_OK);
	CHECK(planck_fat32_stream_read(&stream, output, sizeof(output),
	    &got) == PLANCK_WIFI_OK);
	CHECK(got == 1200u);
	for (index = 0u; index < 1200u; index++) {
		CHECK(output[index] == (uint8_t)(index * 13u + 7u));
	}

	free(disk_bytes);
}

struct test_smem {
	uint8_t *bytes;
	uint32_t size;
};

static int
test_smem_read(void *context, uint32_t offset, void *destination,
	uint32_t bytes)
{
	struct test_smem *memory = context;

	if (memory == NULL || offset > memory->size ||
	    bytes > memory->size - offset) {
		return -1;
	}
	memcpy(destination, memory->bytes + offset, bytes);
	return 0;
}

static void
test_smem_partition(uint8_t *bytes, uint32_t offset, uint32_t size,
	uint16_t host0, uint16_t host1, uint16_t item)
{
	uint8_t *partition = bytes + offset;
	uint8_t *allocation = partition + 32u;

	test_put32(partition, 0x54525024u);
	test_put16(partition + 4u, host0);
	test_put16(partition + 6u, host1);
	test_put32(partition + 8u, size);
	test_put32(partition + 12u, size);
	test_put32(partition + 16u, size);
	test_put16(allocation, 0xa5a5u);
	test_put16(allocation + 2u, item);
	test_put32(allocation + 4u, 40u);
}

static void
test_smem_toc(uint8_t *bytes, uint32_t index, uint32_t offset,
	uint32_t size, uint16_t host0, uint16_t host1)
{
	uint8_t *entry = bytes + (2u << 20) - 4096u + 32u + index * 48u;

	test_put32(entry, offset);
	test_put32(entry + 4u, size);
	test_put16(entry + 12u, host0);
	test_put16(entry + 14u, host1);
	test_put32(entry + 16u, 32u);
}

static void
test_smem(void)
{
	const uint32_t size = 2u << 20;
	uint8_t *bytes = calloc(1u, size);
	struct test_smem memory;
	struct planck_smem_reader reader;
	struct planck_smem_layout layout;
	struct planck_smem_item item;
	struct planck_smp2p_state state;
	uint8_t *toc;
	uint8_t *smp2p;

	CHECK(bytes != NULL);
	test_smem_partition(bytes, 0x1000u, 0x200u,
	    PLANCK_WIFI_SMEM_HOST_GLOBAL, PLANCK_WIFI_SMEM_HOST_GLOBAL,
	    0x123u);
	test_smem_partition(bytes, 0x4000u, 0x400u,
	    PLANCK_WIFI_SMEM_HOST_MODEM, PLANCK_WIFI_SMEM_HOST_APPS,
	    PLANCK_WIFI_SMP2P_ITEM_IN);
	toc = bytes + size - 4096u;
	test_put32(toc, 0x434f5424u);
	test_put32(toc + 4u, 1u);
	test_put32(toc + 8u, 2u);
	test_smem_toc(bytes, 0u, 0x1000u, 0x200u,
	    PLANCK_WIFI_SMEM_HOST_GLOBAL, PLANCK_WIFI_SMEM_HOST_GLOBAL);
	test_smem_toc(bytes, 1u, 0x4000u, 0x400u,
	    PLANCK_WIFI_SMEM_HOST_MODEM, PLANCK_WIFI_SMEM_HOST_APPS);

	memory.bytes = bytes;
	memory.size = size;
	reader.context = &memory;
	reader.bytes = size;
	reader.read = test_smem_read;
	CHECK(planck_smem_parse_layout(&reader, &layout) ==
	    PLANCK_WIFI_OK);
	CHECK(layout.count == 2u);
	CHECK(layout.has_global != 0u);
	CHECK(layout.has_modem != 0u);
	CHECK(planck_smem_find_item(&reader, &layout,
	    PLANCK_WIFI_SMEM_HOST_MODEM, PLANCK_WIFI_SMEM_HOST_APPS,
	    999u, &item) == PLANCK_WIFI_ABSENT);
	CHECK(planck_smem_find_item(&reader, &layout,
	    PLANCK_WIFI_SMEM_HOST_MODEM, PLANCK_WIFI_SMEM_HOST_APPS,
	    PLANCK_WIFI_SMP2P_ITEM_IN, &item) == PLANCK_WIFI_OK);
	CHECK(item.offset == 0x4030u);
	CHECK(item.bytes == 40u);

	smp2p = bytes + item.offset;
	memset(smp2p, 0, 40u);
	test_put32(smp2p, 0x504d5324u);
	smp2p[4] = 1u;
	smp2p[5] = 1u;
	test_put16(smp2p + 8u, PLANCK_WIFI_SMEM_HOST_MODEM);
	test_put16(smp2p + 10u, PLANCK_WIFI_SMEM_HOST_APPS);
	test_put16(smp2p + 12u, 1u);
	test_put16(smp2p + 14u, 1u);
	memcpy(smp2p + 20u, "slave-kernel", 13u);
	test_put32(smp2p + 20u + 16u,
	    PLANCK_WIFI_SMP2P_READY | PLANCK_WIFI_SMP2P_HANDOVER);
	CHECK(planck_smp2p_parse_inbound(&reader, &item, &state) ==
	    PLANCK_WIFI_OK);
	CHECK(state.has_slave != 0u);
	CHECK(state.state ==
	    (PLANCK_WIFI_SMP2P_READY | PLANCK_WIFI_SMP2P_HANDOVER));

	free(bytes);
}

static void
test_elf_program(uint8_t *program, uint32_t type, uint32_t offset,
	uint32_t physical, uint32_t file_bytes, uint32_t memory_bytes,
	uint32_t flags)
{
	test_put32(program, type);
	test_put32(program + 4u, offset);
	test_put32(program + 8u, physical);
	test_put32(program + 12u, physical);
	test_put32(program + 16u, file_bytes);
	test_put32(program + 20u, memory_bytes);
	test_put32(program + 24u, flags);
}

static uint8_t *
test_elf_build(void)
{
	uint8_t *bytes = calloc(1u, 0x4000u);

	if (bytes == NULL) {
		return NULL;
	}
	bytes[0] = 0x7fu;
	bytes[1] = 'E';
	bytes[2] = 'L';
	bytes[3] = 'F';
	bytes[4] = 1u;
	bytes[5] = 1u;
	test_put16(bytes + 18u, 40u);
	test_put32(bytes + 20u, 1u);
	test_put32(bytes + 28u, 52u);
	test_put16(bytes + 42u, 32u);
	test_put16(bytes + 44u, 4u);
	test_elf_program(bytes + 52u, 0u, 0u, 0u, 0x200u, 0u, 0u);
	test_elf_program(bytes + 52u + 32u, 1u, 0x1000u, 0x8e001000u,
	    0x200u, 0x300u, 0u);
	test_elf_program(bytes + 52u + 64u, 1u, 0x1800u, 0u,
	    0x20u, 0u, PLANCK_WIFI_MDT_TYPE_HASH);
	test_elf_program(bytes + 52u + 96u, 1u, 0x2000u, 0x8e002000u,
	    0x100u, 0x100u, 0u);
	return bytes;
}

static void
test_elf(void)
{
	uint8_t *bytes = test_elf_build();
	struct planck_elf32_image image;
	uint64_t offset = 0u;

	CHECK(bytes != NULL);
	CHECK(planck_elf32_parse(bytes, 0x4000u, 0x4000u, &image) ==
	    PLANCK_WIFI_OK);
	CHECK(image.segment_count == 2u);
	CHECK(image.header_file_bytes == 0x200u);
	CHECK(image.hash_index == 2u);
	CHECK(image.hash_offset == 0x1800u);
	CHECK(image.hash_file_bytes == 0x20u);
	CHECK(image.metadata_bytes == 0x220u);
	CHECK(image.min_physical == 0x8e001000u);
	CHECK(image.max_physical == 0x8e003000u);
	CHECK(planck_elf32_segment_offset(&image, 1u, 0x8e000000u,
	    0x7800000u, &offset) == PLANCK_WIFI_OK);
	CHECK(offset == 0x1000u);
	CHECK(planck_elf32_segment_offset(&image, 1u, 0x8e000000u,
	    0x800u, &offset) == PLANCK_WIFI_BOUNDS);

	test_elf_program(bytes + 52u + 32u, 1u, 0x1000u, 0xfffff800u,
	    0x200u, 0x1000u, 0u);
	CHECK(planck_elf32_parse(bytes, 0x4000u, 0x4000u, &image) ==
	    PLANCK_WIFI_FORMAT);
	free(bytes);
}

static void
test_cmd_item(uint8_t *data, uint32_t index, const char *name,
	uint32_t address, uint16_t auxiliary_bytes,
	uint16_t auxiliary_offset)
{
	uint8_t *entry = data + index * 24u;

	memset(entry, 0, 24u);
	memcpy(entry, name, strlen(name));
	test_put32(entry + 16u, address);
	test_put16(entry + 20u, auxiliary_bytes);
	test_put16(entry + 22u, auxiliary_offset);
}

static void
test_cmd_aux(uint8_t *data, uint16_t offset, uint16_t first,
	uint16_t second)
{
	const uint32_t auxiliary_at = 0x200u + offset;

	test_put16(data + auxiliary_at, first);
	test_put16(data + auxiliary_at + 2u, second);
}

static void
test_cmd_db(void)
{
	uint8_t bytes[4096] = { 0 };
	uint8_t *data = bytes + 144u;
	struct planck_cmd_db db;
	struct planck_cmd_db_entry entry;
	struct planck_rpmh_command commands[PLANCK_WIFI_RPMH_MODEM_COMMANDS];
	size_t count = 0u;

	bytes[4] = 0xdbu;
	bytes[5] = 0x30u;
	bytes[6] = 0x03u;
	bytes[7] = 0x0cu;
	test_put16(bytes + 8u, 1u);
	test_put16(bytes + 10u, 0u);
	test_put16(bytes + 12u, 0x200u);
	test_put16(bytes + 14u, 9u);
	test_cmd_item(data, 0u, "cx.lvl", 0x1000u, 6u, 0u);
	test_cmd_item(data, 1u, "mx.lvl", 0x1010u, 4u, 8u);
	test_cmd_item(data, 2u, "mss.lvl", 0x1020u, 4u, 16u);
	test_cmd_item(data, 3u, "ldoa5", 0x1030u, 0u, 0u);
	test_cmd_item(data, 4u, "ldoa7", 0x1040u, 0u, 0u);
	test_cmd_item(data, 5u, "ldoa17", 0x1050u, 0u, 0u);
	test_cmd_item(data, 6u, "ldoa25", 0x1060u, 0u, 0u);
	test_cmd_item(data, 7u, "rfclka2", 0x1070u, 0u, 0u);
	test_cmd_item(data, 8u, "ldoa23", 0x1080u, 0u, 0u);
	test_cmd_aux(data, 0u, 0u, 5u);
	test_put16(data + 0x204u, 9u);
	test_cmd_aux(data, 8u, 0u, 4u);
	test_cmd_aux(data, 16u, 2u, 6u);

	CHECK(planck_cmd_db_init(bytes, sizeof(bytes), &db) ==
	    PLANCK_WIFI_OK);
	CHECK(planck_cmd_db_find(&db, "mss.lvl", &entry) ==
	    PLANCK_WIFI_OK);
	CHECK(entry.address == 0x1020u);
	CHECK(planck_cmd_db_find(&db, "missing", &entry) ==
	    PLANCK_WIFI_ABSENT);
	CHECK(planck_rpmh_build_modem_batch(&db, commands,
	    sizeof(commands) / sizeof(commands[0]), &count) ==
	    PLANCK_WIFI_OK);
	CHECK(count == PLANCK_WIFI_RPMH_MODEM_COMMANDS);
	CHECK(commands[0].address == 0x1000u &&
	    commands[0].data == 2u);
	CHECK(commands[1].address == 0x1010u &&
	    commands[1].data == 1u);
	CHECK(commands[2].address == 0x1020u &&
	    commands[2].data == 1u);
	CHECK(commands[3].address == 0x1030u &&
	    commands[3].data == 800u);
	CHECK(commands[4].address == 0x1038u &&
	    commands[4].data == 7u);
	CHECK(commands[5].address == 0x1034u &&
	    commands[5].data == 1u);
	CHECK(commands[15].address == 0x1080u &&
	    commands[15].data == 3104u);
	CHECK(commands[16].address == 0x1088u &&
	    commands[16].data == 7u);
	CHECK(commands[17].address == 0x1084u &&
	    commands[17].data == 1u);
	CHECK(commands[18].address == 0x1074u &&
	    commands[18].data == 1u);
	CHECK(planck_rpmh_build_modem_batch(&db, commands,
	    PLANCK_WIFI_RPMH_MODEM_COMMANDS - 1u, &count) ==
	    PLANCK_WIFI_BOUNDS);
	CHECK(planck_cmd_db_init(bytes, 143u, &db) ==
	    PLANCK_WIFI_FORMAT);
}

static void
test_scm(void)
{
	uint8_t metadata[512];
	uint64_t function = 0u;
	uint32_t sources[1] = { PLANCK_WIFI_VMID_HLOS };
	struct planck_scm_vmperm owner = {
		.vmid = PLANCK_WIFI_VMID_MSS_MSA,
		.permission = PLANCK_WIFI_SCM_PERM_RW,
	};
	struct planck_scm_call call;
	uint64_t expected_function;

	CHECK(planck_scm_function(PLANCK_WIFI_SCM_OWNER_SIP,
	    PLANCK_WIFI_SCM_SVC_MP, PLANCK_WIFI_SCM_MP_ASSIGN,
	    &expected_function) == PLANCK_WIFI_OK);
	CHECK(planck_scm_assign_metadata_transition(metadata, 0x10000u,
	    0x8e000000u, 0x7800000u, sources, 1u, &owner, 1u,
	    &call) == PLANCK_WIFI_OK);
	CHECK(call.function == expected_function);
	CHECK(call.arginfo == 0x1117u);
	CHECK(call.args[0] == 0x10040u);
	CHECK(call.args[1] == 16u);
	CHECK(call.args[2] == 0x10000u);
	CHECK(call.args[3] == 0x10100u);
	CHECK(test_get32(metadata) == PLANCK_WIFI_VMID_HLOS);
	CHECK(test_get32(metadata + 4u) == 0u);
	CHECK(test_get64(metadata + 64u) == 0x8e000000u);
	CHECK(test_get64(metadata + 72u) == 0x7800000u);
	CHECK(test_get32(metadata + 128u) ==
	    PLANCK_WIFI_VMID_MSS_MSA);
	CHECK(test_get32(metadata + 132u) ==
	    PLANCK_WIFI_SCM_PERM_RW);
	CHECK(test_get64(metadata + 256u) == 4u);
	CHECK(test_get64(metadata + 264u) == 0x10080u);
	CHECK(test_get64(metadata + 272u) == 24u);
	CHECK(planck_scm_function(2u, 0xcu, 0x16u, &function) ==
	    PLANCK_WIFI_OK);
	CHECK(function == expected_function);
	CHECK(planck_scm_result_supported(0, 1u) != 0);
	CHECK(planck_scm_result_supported(-1, 1u) == 0);

	sources[0] = PLANCK_WIFI_VMID_MSS_MSA;
	owner.vmid = PLANCK_WIFI_VMID_HLOS;
	owner.permission = PLANCK_WIFI_SCM_PERM_RWX;
	CHECK(planck_scm_assign_metadata_transition(metadata, 0x10000u,
	    0x8e000000u, 0x7800000u, sources, 1u, &owner, 1u,
	    &call) == PLANCK_WIFI_OK);
	CHECK(test_get32(metadata) == PLANCK_WIFI_VMID_MSS_MSA);
	CHECK(test_get32(metadata + 128u) == PLANCK_WIFI_VMID_HLOS);
	CHECK(planck_scm_assign_metadata_transition(metadata, 0x10000u,
	    UINT64_MAX, 1u, sources, 1u, &owner, 1u, &call) ==
	    PLANCK_WIFI_FORMAT);
}

struct test_glink_ring {
	uint8_t bytes[4096];
	uint32_t kicks;
};

static uint32_t
test_glink_read32(void *context, uint32_t offset)
{
	struct test_glink_ring *ring = context;

	if (ring == NULL || offset > sizeof(ring->bytes) - 4u) {
		return 0u;
	}
	return test_get32(ring->bytes + offset);
}

static void
test_glink_write32(void *context, uint32_t offset, uint32_t value)
{
	struct test_glink_ring *ring = context;

	if (ring != NULL && offset <= sizeof(ring->bytes) - 4u) {
		test_put32(ring->bytes + offset, value);
	}
}

static void
test_glink_barrier(void *context)
{
	(void)context;
}

static void
test_glink_kick(void *context)
{
	struct test_glink_ring *ring = context;

	if (ring != NULL) {
		ring->kicks++;
	}
}

static void
test_glink_write_rx(struct test_glink_ring *ring, uint32_t offset,
	const uint8_t *bytes, uint32_t length)
{
	memcpy(ring->bytes + 640u + offset, bytes, length);
}

static void
test_glink_state(void)
{
	struct test_glink_ring ring;
	struct planck_wifi_glink_io io;
	struct planck_wifi_glink glink;
	uint8_t intents[PLANCK_WIFI_GLINK_MAX_LOCAL_INTENTS][256];
	uint8_t *pointers[PLANCK_WIFI_GLINK_MAX_LOCAL_INTENTS];
	uint32_t sizes[PLANCK_WIFI_GLINK_MAX_LOCAL_INTENTS];
	uint8_t frame[32];
	size_t index;

	memset(&ring, 0, sizeof(ring));
	io.context = &ring;
	io.read32 = test_glink_read32;
	io.write32 = test_glink_write32;
	io.barrier = test_glink_barrier;
	io.kick = test_glink_kick;
	for (index = 0u; index < PLANCK_WIFI_GLINK_MAX_LOCAL_INTENTS;
	    index++) {
		pointers[index] = intents[index];
		sizes[index] = sizeof(intents[index]);
	}
	CHECK(planck_wifi_glink_init(&glink, &io, 0u, 64u, 512u,
	    640u, 512u) == PLANCK_WIFI_OK);
	CHECK(planck_wifi_glink_config_intents(&glink, pointers, sizes,
	    PLANCK_WIFI_GLINK_MAX_LOCAL_INTENTS) == PLANCK_WIFI_OK);
	CHECK(planck_wifi_glink_start(&glink) == PLANCK_WIFI_OK);
	CHECK(ring.kicks == 1u);

	test_put16(frame, PLANCK_WIFI_GLINK_CMD_VERSION);
	test_put16(frame + 2u, 1u);
	test_put32(frame + 4u, PLANCK_WIFI_GLINK_FEATURE_REUSE);
	test_glink_write_rx(&ring, 0u, frame, 8u);
	test_put32(ring.bytes + 12u, 8u);
	CHECK(planck_wifi_glink_poll(&glink) == PLANCK_WIFI_OK);
	CHECK(glink.remote_version_seen != 0u);
	CHECK(glink.version_acked == 0u);

	memset(frame, 0, sizeof(frame));
	test_put16(frame, PLANCK_WIFI_GLINK_CMD_OPEN);
	test_put16(frame + 2u, 2u);
	test_put32(frame + 4u, 7u);
	memcpy(frame + 8u, "IPCRTR", 7u);
	test_glink_write_rx(&ring, 8u, frame, 16u);
	test_put32(ring.bytes + 12u, 24u);
	CHECK(planck_wifi_glink_poll(&glink) == PLANCK_WIFI_OK);
	CHECK(glink.rcid == 2u);
	CHECK(glink.local_open_sent != 0u);

	memset(frame, 0, sizeof(frame));
	test_put16(frame, PLANCK_WIFI_GLINK_CMD_OPEN_ACK);
	test_put16(frame + 2u, glink.lcid);
	test_glink_write_rx(&ring, 24u, frame, 8u);
	test_put32(ring.bytes + 12u, 32u);
	CHECK(planck_wifi_glink_poll(&glink) == PLANCK_WIFI_OK);
	CHECK(glink.channel_up != 0u);
	CHECK(glink.tx_messages >= 4u);
}

static void
test_board_and_protocol(void)
{
	uint8_t bytes[512] = { 0 };
	uint8_t glink_bytes[16];
	struct planck_wifi_glink_header glink_header = {
		.command = PLANCK_WIFI_GLINK_CMD_TX_DATA,
		.parameter1 = 2u,
		.parameter2 = 0x12345678u,
	};
	struct planck_wifi_glink_header parsed_glink;
	struct planck_wifi_qrtr_header qrtr_header;
	struct planck_wifi_qrtr_header parsed_qrtr;
	const uint8_t *payload = NULL;
	const uint8_t *board = NULL;
	size_t payload_length = 0u;
	uint32_t board_length = 0u;
	uint32_t service = 0u;
	uint32_t version = 0u;
	uint32_t instance = 0u;
	uint32_t node = 0u;
	uint32_t port = 0u;
	uint32_t nested_length;
	uint32_t name_length;
	uint32_t data_length;
	size_t offset;
	int up = 0;
	static const char board_name[] = "Huawei_Planck";
	static const uint8_t board_data[4] = { 0x11u, 0x22u, 0x33u, 0x44u };

	CHECK(planck_wifi_glink_build(glink_bytes, sizeof(glink_bytes),
	    &glink_header) == 8u);
	CHECK(planck_wifi_glink_parse(glink_bytes, 8u, &parsed_glink,
	    &payload, &payload_length) == PLANCK_WIFI_OK);
	CHECK(parsed_glink.command == PLANCK_WIFI_GLINK_CMD_TX_DATA);
	CHECK(parsed_glink.parameter1 == 2u);
	CHECK(parsed_glink.parameter2 == 0x12345678u);
	CHECK(payload_length == 0u);

	memset(&qrtr_header, 0, sizeof(qrtr_header));
	qrtr_header.type = PLANCK_WIFI_QRTR_TYPE_DATA;
	qrtr_header.source_node = PLANCK_WIFI_QRTR_LOCAL_NODE;
	qrtr_header.source_port = 0x4001u;
	qrtr_header.size = 3u;
	qrtr_header.destination_node = 2u;
	qrtr_header.destination_port = 0x4001u;
	CHECK(planck_wifi_qrtr_build(bytes, sizeof(bytes), &qrtr_header,
	    board_data, 3u) == 36u);
	CHECK(planck_wifi_qrtr_parse(bytes, 36u, &parsed_qrtr, &payload,
	    &payload_length) == PLANCK_WIFI_OK);
	CHECK(parsed_qrtr.destination_node == 2u);
	CHECK(payload_length == 3u);
	CHECK(payload[2] == 0x33u);

	memset(bytes, 0, sizeof(bytes));
	memcpy(bytes, "QCA-ATH10K-BOARD", sizeof("QCA-ATH10K-BOARD"));
	offset = 20u;
	test_put32(bytes + offset, 0u);
	nested_length = 0u;
	name_length = (uint32_t)strlen(board_name);
	data_length = sizeof(board_data);
	nested_length = 8u + ((name_length + 3u) & ~3u) + 8u +
	    ((data_length + 3u) & ~3u);
	test_put32(bytes + offset + 4u, nested_length);
	offset += 8u;
	test_put32(bytes + offset, 0u);
	test_put32(bytes + offset + 4u, name_length);
	memcpy(bytes + offset + 8u, board_name, name_length);
	offset += 8u + ((name_length + 3u) & ~3u);
	test_put32(bytes + offset, 1u);
	test_put32(bytes + offset + 4u, data_length);
	memcpy(bytes + offset + 8u, board_data, data_length);
	CHECK(planck_wifi_board_extract(bytes, sizeof(bytes),
	    "Huawei_Planck", &board, &board_length) == PLANCK_WIFI_OK);
	CHECK(board_length == data_length);
	CHECK(memcmp(board, board_data, data_length) == 0);
	CHECK(planck_wifi_board_extract(bytes, sizeof(bytes),
	    "Other_Device", &board, &board_length) ==
	    PLANCK_WIFI_ABSENT);

	memset(bytes, 0, 20u);
	test_put32(bytes, PLANCK_WIFI_QRTR_TYPE_NEW_SERVER);
	test_put32(bytes + 4u, PLANCK_WIFI_WLFW_SERVICE);
	test_put32(bytes + 8u, PLANCK_WIFI_WLFW_VERSION);
	test_put32(bytes + 12u, 2u);
	test_put32(bytes + 16u, 0x4001u);
	memset(&qrtr_header, 0, sizeof(qrtr_header));
	qrtr_header.type = PLANCK_WIFI_QRTR_TYPE_NEW_SERVER;
	qrtr_header.source_node = 2u;
	qrtr_header.source_port = PLANCK_WIFI_QRTR_PORT_CTRL;
	qrtr_header.size = 20u;
	qrtr_header.destination_node = PLANCK_WIFI_QRTR_LOCAL_NODE;
	qrtr_header.destination_port = PLANCK_WIFI_QRTR_PORT_CTRL;
	CHECK(planck_wifi_qrtr_build(bytes + 64u, sizeof(bytes) - 64u,
	    &qrtr_header, bytes, 20u) == 52u);
	CHECK(planck_wifi_qrtr_parse_server(bytes + 64u, 52u, &service,
	    &version, &instance, &node, &port, &up) == PLANCK_WIFI_OK);
	CHECK(service == PLANCK_WIFI_WLFW_SERVICE);
	CHECK(version == PLANCK_WIFI_WLFW_VERSION);
	CHECK(instance == 0u);
	CHECK(node == 2u);
	CHECK(port == 0x4001u);
	CHECK(up != 0);
}

static void
test_qmi_wlfw_and_rmtfs(void)
{
	uint8_t bytes[2048];
	uint8_t response[256];
	uint8_t shared[1024];
	uint8_t file_bytes[512];
	struct planck_wifi_qmi_builder builder;
	struct planck_wifi_qmi_message message;
	struct planck_wifi_capability capability;
	struct planck_wifi_wlfw_msa_region region;
	const uint8_t *value = NULL;
	uint16_t value_length = 0u;
	uint16_t remote_error = 0u;
	struct planck_wifi_rmtfs rmtfs;
	size_t response_length = 0u;
	size_t region_count = 0u;
	size_t length;
	uint32_t index;

	planck_wifi_qmi_begin(&builder, bytes, sizeof(bytes),
	    PLANCK_WIFI_QMI_REQUEST, 7u,
	    PLANCK_WIFI_WLFW_HOST_CAP_REQ);
	planck_wifi_qmi_add_u32(&builder, 0x10u, 1u);
	length = planck_wifi_qmi_finish(&builder);
	CHECK(length == 14u);
	CHECK(planck_wifi_qmi_parse(bytes, length, &message) ==
	    PLANCK_WIFI_OK);
	CHECK(message.transaction == 7u);
	CHECK(planck_wifi_qmi_tlv(&message, 0x10u, &value,
	    &value_length) == PLANCK_WIFI_OK);
	CHECK(value_length == 4u && test_get32(value) == 1u);

	planck_wifi_qmi_begin(&builder, bytes, sizeof(bytes),
	    PLANCK_WIFI_QMI_RESPONSE, 9u,
	    PLANCK_WIFI_WLFW_CAP_REQ);
	{
		uint8_t result[4] = { 0 };

		planck_wifi_qmi_add_tlv(&builder, 0x02u, result, 4u);
	}
	{
		uint8_t chip[8];

		test_put32(chip, 0x150u);
		test_put32(chip + 4u, 0x4002u);
		planck_wifi_qmi_add_tlv(&builder, 0x10u, chip, 8u);
	}
	planck_wifi_qmi_add_u32(&builder, 0x11u, 0x1234u);
	planck_wifi_qmi_add_u32(&builder, 0x12u, 0x5678u);
	planck_wifi_qmi_add_u8(&builder, 0x15u, 2u);
	length = planck_wifi_qmi_finish(&builder);
	CHECK(planck_wifi_qmi_parse(bytes, length, &message) ==
	    PLANCK_WIFI_OK);
	CHECK(planck_wifi_qmi_response(&message, 9u,
	    PLANCK_WIFI_WLFW_CAP_REQ, &remote_error) == PLANCK_WIFI_OK);
	CHECK(planck_wifi_wlfw_parse_cap(&message, &capability) ==
	    PLANCK_WIFI_OK);
	CHECK(capability.chip_id == 0x150u);
	CHECK(capability.chip_family == 0x4002u);
	CHECK(capability.board_id == 0x1234u);
	CHECK(capability.soc_id == 0x5678u);
	CHECK(capability.num_macs == 2u);

	length = planck_wifi_wlfw_msa_info(bytes, sizeof(bytes), 10u,
	    PLANCK_WIFI_MSA_BASE, PLANCK_WIFI_MSA_SIZE);
	CHECK(length != 0u);
	CHECK(planck_wifi_wlfw_msa_info(bytes, sizeof(bytes), 10u,
	    0x8df00000u, PLANCK_WIFI_MSA_SIZE) == 0u);
	CHECK(planck_wifi_qmi_parse(bytes, length, &message) ==
	    PLANCK_WIFI_OK);
	CHECK(planck_wifi_qmi_tlv(&message, 0x01u, &value,
	    &value_length) == PLANCK_WIFI_OK);
	CHECK(value_length == 8u && test_get64(value) ==
	    PLANCK_WIFI_MSA_BASE);

	planck_wifi_qmi_begin(&builder, bytes, sizeof(bytes),
	    PLANCK_WIFI_QMI_RESPONSE, 10u,
	    PLANCK_WIFI_WLFW_MSA_INFO_REQ);
	{
		uint8_t result[4] = { 0 };
		uint8_t regions[1u + 13u];

		planck_wifi_qmi_add_tlv(&builder, 0x02u, result, 4u);
		memset(regions, 0, sizeof(regions));
		regions[0] = 1u;
		test_put64(regions + 1u, PLANCK_WIFI_MSA_BASE);
		test_put32(regions + 9u, PLANCK_WIFI_MSA_SIZE);
		regions[13] = 0u;
		planck_wifi_qmi_add_tlv(&builder, 0x03u, regions,
		    sizeof(regions));
	}
	length = planck_wifi_qmi_finish(&builder);
	CHECK(planck_wifi_qmi_parse(bytes, length, &message) ==
	    PLANCK_WIFI_OK);
	CHECK(planck_wifi_wlfw_parse_msa_info(&message,
	    PLANCK_WIFI_MSA_BASE, PLANCK_WIFI_MSA_SIZE, &region, 1u,
	    &region_count) == PLANCK_WIFI_OK);
	CHECK(region_count == 1u);
	CHECK(region.address == PLANCK_WIFI_MSA_BASE);
	CHECK(region.size == PLANCK_WIFI_MSA_SIZE);

	for (index = 0u; index < sizeof(file_bytes); index++) {
		file_bytes[index] = (uint8_t)(index * 7u + 3u);
	}
	memset(shared, 0, sizeof(shared));
	planck_wifi_rmtfs_init(&rmtfs, shared, 0x100000u,
	    sizeof(shared));
	CHECK(planck_wifi_rmtfs_add_file(&rmtfs, "modemst1", file_bytes,
	    sizeof(file_bytes)) == PLANCK_WIFI_OK);
	planck_wifi_qmi_begin(&builder, bytes, sizeof(bytes),
	    PLANCK_WIFI_QMI_REQUEST, 1u,
	    PLANCK_WIFI_RMTFS_CMD_OPEN);
	planck_wifi_qmi_add_tlv(&builder, 0x01u,
	    (const uint8_t *)"modemst1", 8u);
	length = planck_wifi_qmi_finish(&builder);
	CHECK(planck_wifi_rmtfs_handle(&rmtfs, bytes, length, response,
	    sizeof(response), &response_length) == PLANCK_WIFI_OK);
	CHECK(response_length != 0u);
	CHECK(planck_wifi_qmi_parse(response, response_length, &message) ==
	    PLANCK_WIFI_OK);
	CHECK(message.message_id == PLANCK_WIFI_RMTFS_CMD_OPEN);

	planck_wifi_qmi_begin(&builder, bytes, sizeof(bytes),
	    PLANCK_WIFI_QMI_REQUEST, 2u,
	    PLANCK_WIFI_RMTFS_CMD_RW_IOVEC);
	planck_wifi_qmi_add_u32(&builder, 0x01u, 1u);
	planck_wifi_qmi_add_u8(&builder, 0x02u, 0u);
	{
		uint8_t iov[13] = { 0 };

		iov[0] = 1u;
		test_put32(iov + 1u, 0u);
		test_put32(iov + 5u, 0x100000u);
		test_put32(iov + 9u, 1u);
		planck_wifi_qmi_add_tlv(&builder, 0x03u, iov,
		    sizeof(iov));
	}
	length = planck_wifi_qmi_finish(&builder);
	CHECK(planck_wifi_rmtfs_handle(&rmtfs, bytes, length, response,
	    sizeof(response), &response_length) == PLANCK_WIFI_OK);
	CHECK(rmtfs.sectors_read == 1u);
	CHECK(memcmp(shared, file_bytes, sizeof(file_bytes)) == 0);

	{
		uint32_t reader_calls = 0u;

		CHECK(planck_wifi_rmtfs_add_reader(&rmtfs, "fsg", 1024u,
		    test_rmtfs_read_sector, &reader_calls) ==
		    PLANCK_WIFI_OK);
		planck_wifi_qmi_begin(&builder, bytes, sizeof(bytes),
		    PLANCK_WIFI_QMI_REQUEST, 3u,
		    PLANCK_WIFI_RMTFS_CMD_OPEN);
		planck_wifi_qmi_add_tlv(&builder, 0x01u,
		    (const uint8_t *)"fsg", 4u);
		length = planck_wifi_qmi_finish(&builder);
		CHECK(planck_wifi_rmtfs_handle(&rmtfs, bytes, length,
		    response, sizeof(response), &response_length) ==
		    PLANCK_WIFI_OK);

		planck_wifi_qmi_begin(&builder, bytes, sizeof(bytes),
		    PLANCK_WIFI_QMI_REQUEST, 4u,
		    PLANCK_WIFI_RMTFS_CMD_RW_IOVEC);
		planck_wifi_qmi_add_u32(&builder, 0x01u, 2u);
		planck_wifi_qmi_add_u8(&builder, 0x02u, 0u);
		{
			uint8_t iov[13] = { 0 };

			iov[0] = 1u;
			test_put32(iov + 1u, 1u);
			test_put32(iov + 5u, 0x100000u);
			test_put32(iov + 9u, 1u);
			planck_wifi_qmi_add_tlv(&builder, 0x03u, iov,
			    sizeof(iov));
		}
		length = planck_wifi_qmi_finish(&builder);
		CHECK(planck_wifi_rmtfs_handle(&rmtfs, bytes, length,
		    response, sizeof(response), &response_length) ==
		    PLANCK_WIFI_OK);
		CHECK(reader_calls == 1u);
		CHECK(rmtfs.sectors_read == 2u);
		for (index = 0u; index < TEST_SECTOR_BYTES; index++) {
			CHECK(shared[index] ==
			    (uint8_t)(1u + index * 3u));
		}

		planck_wifi_qmi_begin(&builder, bytes, sizeof(bytes),
		    PLANCK_WIFI_QMI_REQUEST, 5u,
		    PLANCK_WIFI_RMTFS_CMD_RW_IOVEC);
		planck_wifi_qmi_add_u32(&builder, 0x01u, 2u);
		planck_wifi_qmi_add_u8(&builder, 0x02u, 1u);
		{
			uint8_t iov[13] = { 0 };

			iov[0] = 1u;
			test_put32(iov + 1u, 0u);
			test_put32(iov + 5u, 0x100000u);
			test_put32(iov + 9u, 1u);
			planck_wifi_qmi_add_tlv(&builder, 0x03u, iov,
			    sizeof(iov));
		}
		length = planck_wifi_qmi_finish(&builder);
		CHECK(planck_wifi_rmtfs_handle(&rmtfs, bytes, length,
		    response, sizeof(response), &response_length) ==
		    PLANCK_WIFI_OK);
		CHECK(rmtfs.last_result == 1u);
		CHECK(rmtfs.last_error == 3u);
		CHECK(rmtfs.sectors_written == 0u);
		CHECK(reader_calls == 1u);
	}
}

static void
test_w4_smmu_and_protocol(void)
{
	struct planck_wifi_smmu_tables tables;
	struct planck_wifi_smmu_scan scan;
	struct planck_wifi_smmu_config config;
	struct planck_wifi_htc_ready ready;
	struct planck_wifi_htc_connect connect;
	struct planck_wifi_htc_rx_info rx;
	struct planck_wifi_wmi_mem_chunk chunks[2];
	struct planck_wifi_wmi_ready_event wmi_ready;
	struct planck_wifi_wmi_scan_event scan_event;
	struct planck_wifi_wmi_mgmt_rx mgmt;
	uint64_t l3_pa[PLANCK_WIFI_SMMU_L3_PAGES] = {
		0x102000u, 0x103000u, 0x104000u, 0x105000u
	};
	uint8_t bytes[2048];
	uint8_t desc[PLANCK_WIFI_CE_DESC_BYTES];
	uint8_t rx_packet[32];
	uint8_t ring[16u * 8u];
	uint8_t ring_index[4];
	uint8_t mac[6] = { 0x02u, 0x11u, 0x22u, 0x33u, 0x44u, 0x55u };
	int32_t credits[PLANCK_WIFI_HTC_MAX_ENDPOINTS] = { 0 };
	uint8_t ul = 0u;
	uint8_t dl = 0u;
	uint8_t major = 0u;
	uint8_t minor = 0u;
	uint64_t pa = 0u;
	uint64_t pte;
	uint16_t tlv_length = 0u;
	size_t length;
	size_t at;

	CHECK(planck_wifi_smmu_init(&tables, 0x100000u, 0x101000u,
	    l3_pa) == PLANCK_WIFI_OK);
	CHECK(planck_wifi_smmu_map(&tables, PLANCK_WIFI_SMMU_IOVA_BASE,
	    0x20000000u, 0x2000u, 0u) == PLANCK_WIFI_OK);
	CHECK(tables.l1[2u] ==
	    (0x101000u | PLANCK_WIFI_SMMU_TABLE_DESCRIPTOR));
	pte = tables.l3[0][0];
	CHECK((pte & PLANCK_WIFI_SMMU_PTE_ADDR_MASK) == 0x20000000u);
	CHECK((pte & PLANCK_WIFI_SMMU_PTE_VALID) != 0u);
	CHECK((pte & PLANCK_WIFI_SMMU_PTE_AF) != 0u);
	CHECK((pte & PLANCK_WIFI_SMMU_PTE_PXN) != 0u);
	CHECK((pte & PLANCK_WIFI_SMMU_PTE_UXN) != 0u);
	CHECK(planck_wifi_smmu_translate(&tables,
	    PLANCK_WIFI_SMMU_IOVA_BASE + 0x1abcu, &pa) ==
	    PLANCK_WIFI_OK);
	CHECK(pa == 0x20001abcu);
	CHECK(planck_wifi_smmu_map(&tables,
	    PLANCK_WIFI_SMMU_IOVA_BASE + 0x001ff000u, 0x30000000u,
	    0x2000u, 2u) == PLANCK_WIFI_OK);
	CHECK(planck_wifi_smmu_translate(&tables,
	    PLANCK_WIFI_SMMU_IOVA_BASE + 0x00200000u, &pa) ==
	    PLANCK_WIFI_OK);
	CHECK(pa == 0x30001000u);

	CHECK(planck_wifi_smmu_scan_init(&scan, 0u, 8u, 4u, 0u) ==
	    PLANCK_WIFI_OK);
	CHECK(scan.layout_valid != 0u);
	planck_wifi_smmu_scan_smr(&scan, 0u, 0u, 0u);
	CHECK(scan.free_smr == 0);
	planck_wifi_smmu_scan_smr(&scan, 1u,
	    PLANCK_WIFI_SMMU_SMR_WLAN, 1u);
	CHECK(scan.match_index == 1u);
	CHECK(scan.match_cb == 1u);
	planck_wifi_smmu_scan_cb(&scan, 0u, 0u, 0u, 0u);
	planck_wifi_smmu_scan_finish(&scan);
	CHECK(scan.free_cb == 0);
	CHECK(planck_wifi_smmu_scan_cb_base(&scan, 0u) == 0x2000u);

	CHECK(planck_wifi_smmu_config_build(&config, 5u, 4u,
	    0x50001000u) == PLANCK_WIFI_OK);
	CHECK(config.cbar == 0x0001f300u);
	CHECK(config.sctlr == 0x00000067u);
	CHECK((config.sctlr & PLANCK_WIFI_SMMU_SCTLR_M) != 0u);
	CHECK(config.smr == 0x80010040u);
	CHECK(planck_wifi_smmu_smr_matches(config.smr, 0x40u) == 1);
	CHECK(planck_wifi_smmu_smr_matches(config.smr, 0x41u) == 1);
	CHECK(planck_wifi_smmu_smr_matches(config.smr, 0x42u) == 0);
	CHECK(config.ttbr0 == 0x0004000050001000ull);

	CHECK(planck_wifi_ce_host_cfg_count == 12u);
	CHECK(planck_wifi_htc_service_map(
	    PLANCK_WIFI_HTC_SERVICE_WMI, &ul, &dl) == PLANCK_WIFI_OK);
	CHECK(ul == 3u && dl == 2u);
	CHECK(planck_wifi_htc_service_map(
	    PLANCK_WIFI_HTC_SERVICE_HTT, &ul, &dl) == PLANCK_WIFI_OK);
	CHECK(ul == 4u && dl == 1u);
	planck_wifi_ce_desc_build(desc, 0xa0001234u, 0x123u, 0x20u, 0);
	CHECK(test_get32(desc) == 0xa0001234u);
	CHECK(test_get16(desc + 8u) == 0x123u);
	CHECK(test_get16(desc + 10u) == 0x20u);
	planck_wifi_ce_desc_build(desc, 0xa0001234u, 0x123u, 1u, 1);
	CHECK(test_get32(desc + 4u) == PLANCK_WIFI_CE_DESC_HIGH_GATHER);

	memset(bytes, 0, sizeof(bytes));
	test_put16(bytes, PLANCK_WIFI_HTC_MSG_READY);
	test_put16(bytes + 2u, 10u);
	test_put16(bytes + 4u, 512u);
	bytes[6] = 9u;
	bytes[8] = 2u;
	bytes[9] = 40u;
	test_put16(bytes + 10u, 0x1234u);
	CHECK(planck_wifi_htc_parse_ready(bytes, 12u, &ready) ==
	    PLANCK_WIFI_OK);
	CHECK(ready.credit_count == 10u);
	CHECK(ready.credit_size == 512u);
	CHECK(ready.max_endpoints == 9u);
	CHECK(ready.extended != 0u);
	CHECK(ready.bundle == 32u);

	CHECK(planck_wifi_htc_build_connect(bytes, sizeof(bytes),
	    PLANCK_WIFI_HTC_SERVICE_WMI, 1u) == 8u);
	CHECK(bytes[0] == PLANCK_WIFI_HTC_MSG_CONNECT_SERVICE);
	CHECK(test_get16(bytes + 2u) == PLANCK_WIFI_HTC_SERVICE_WMI);
	CHECK(test_get16(bytes + 4u) == 0x0100u);
	CHECK(planck_wifi_htc_build_setup_complete(bytes,
	    sizeof(bytes)) == 12u);
	CHECK(bytes[0] == PLANCK_WIFI_HTC_MSG_SETUP_COMPLETE_EX);

	test_put16(bytes, PLANCK_WIFI_HTC_MSG_CONNECT_SERVICE_RESP);
	test_put16(bytes + 2u, PLANCK_WIFI_HTC_SERVICE_HTT);
	bytes[4] = 0u;
	bytes[5] = 2u;
	test_put16(bytes + 6u, 2048u);
	CHECK(planck_wifi_htc_parse_connect(bytes, 8u,
	    PLANCK_WIFI_HTC_SERVICE_HTT, &connect) == PLANCK_WIFI_OK);
	CHECK(connect.status == 0u && connect.endpoint == 2u);
	CHECK(connect.max_len == 2048u);

	length = planck_wifi_htc_build_send(bytes, sizeof(bytes), 1u,
	    PLANCK_WIFI_HTC_FLAG_NEED_CREDIT_UPDATE, 7u,
	    (const uint8_t *)"WMI!", 4u);
	CHECK(length == 12u);
	CHECK(bytes[0] == 1u && bytes[1] == 1u);
	CHECK(test_get16(bytes + 2u) == 4u);
	CHECK(bytes[5] == 7u);
	CHECK(memcmp(bytes + 8u, "WMI!", 4u) == 0);

	memset(rx_packet, 0, sizeof(rx_packet));
	rx_packet[0] = 1u;
	rx_packet[1] = PLANCK_WIFI_HTC_FLAG_TRAILER;
	test_put16(rx_packet + 2u, 12u);
	rx_packet[4] = 8u;
	memcpy(rx_packet + 8u, "ABCD", 4u);
	rx_packet[12] = 1u;
	rx_packet[13] = 4u;
	rx_packet[16] = 1u;
	rx_packet[17] = 3u;
	CHECK(planck_wifi_htc_parse_rx(rx_packet, 20u, 9u, credits,
	    &rx) == PLANCK_WIFI_OK);
	CHECK(rx.endpoint == 1u && rx.trailer == 8u);
	CHECK(rx.payload_length == 4u);
	CHECK(memcmp(rx.payload, "ABCD", 4u) == 0);
	CHECK(credits[1] == 3);

	memset(bytes, 0, sizeof(bytes));
	at = 0u;
	test_put16(bytes + at, 4u);
	test_put16(bytes + at + 2u, 0x11u);
	test_put32(bytes + at + 4u, 0x11223344u);
	at += 8u;
	test_put16(bytes + at, 2u);
	test_put16(bytes + at + 2u, 0x11u);
	bytes[at + 4u] = 0xaau;
	bytes[at + 5u] = 0xbbu;
	at += 8u;
	CHECK(planck_wifi_wmi_tlv(bytes, (uint32_t)at, 0x11u, 0u,
	    &tlv_length) != NULL);
	CHECK(tlv_length == 4u);
	CHECK(planck_wifi_wmi_tlv(bytes, (uint32_t)at, 0x11u, 1u,
	    &tlv_length) != NULL);
	CHECK(tlv_length == 2u);
	test_put32(bytes, 0xff003001u);
	{
		const uint8_t *payload = NULL;
		uint32_t payload_length = 0u;
		uint32_t event_id = 0u;

		CHECK(planck_wifi_wmi_event_id(bytes, 4u, &event_id,
		    &payload, &payload_length) == PLANCK_WIFI_OK);
		CHECK(event_id == 0x3001u);
		CHECK(payload == bytes + 4u && payload_length == 0u);
	}

	chunks[0].id = 0x55u;
	chunks[0].iova = 0xa0001000u;
	chunks[0].bytes = 0x200u;
	chunks[0].upper = 0x99u;
	chunks[1].id = 0x66u;
	chunks[1].iova = 0xa0002000u;
	chunks[1].bytes = 0x40u;
	chunks[1].upper = 0x77u;
	length = planck_wifi_wmi_build_init(bytes, sizeof(bytes), chunks,
	    2u, 1, 1, 0);
	CHECK(length == 260u);
	CHECK(test_get32(bytes) == PLANCK_WIFI_WMI_CMD_INIT);
	CHECK(test_get32(bytes + 32u) == 2u);
	CHECK(test_get16(bytes + 216u) == 40u);
	CHECK(test_get16(bytes + 218u) == 18u);
	CHECK(test_get16(bytes + 220u) == 16u);
	CHECK(test_get16(bytes + 222u) ==
	    PLANCK_WIFI_WMI_TLV_MEM_CHUNK);

	length = planck_wifi_wmi_build_pdev_param(bytes, sizeof(bytes),
	    0x22u, 1u);
	CHECK(length == 20u);
	CHECK(test_get32(bytes) ==
	    PLANCK_WIFI_WMI_CMD_PDEV_SET_PARAM);
	CHECK(planck_wifi_wmi_build_scan_channel_list(bytes,
	    sizeof(bytes)) == 1080u);
	CHECK(test_get32(bytes) ==
	    PLANCK_WIFI_WMI_CMD_SCAN_CHAN_LIST);
	CHECK(test_get32(bytes + 20u) == 2412u);
	length = planck_wifi_wmi_build_vdev_create(bytes, sizeof(bytes),
	    mac);
	CHECK(length == 28u);
	CHECK(memcmp(bytes + 20u, mac, 6u) == 0);
	CHECK(planck_wifi_wmi_build_start_scan(bytes, sizeof(bytes),
	    0x1234u) == 284u);
	CHECK(test_get32(bytes) == PLANCK_WIFI_WMI_CMD_START_SCAN);
	CHECK(test_get32(bytes + 8u) == 0xa234u);

	memset(bytes, 0, sizeof(bytes));
	test_put16(bytes, 36u);
	test_put16(bytes + 2u, PLANCK_WIFI_WMI_TLV_READY);
	test_put32(bytes + 4u, 0x77u);
	test_put32(bytes + 8u, 1u);
	test_put32(bytes + 36u, 0u);
	CHECK(planck_wifi_wmi_parse_ready(bytes, 40u, &wmi_ready) ==
	    PLANCK_WIFI_OK);
	CHECK(wmi_ready.sw_version == 0x77u);
	CHECK(wmi_ready.abi_version == 1u);
	CHECK(wmi_ready.status == 0u);

	test_put16(bytes, 24u);
	test_put16(bytes + 2u, 0x24u);
	test_put32(bytes + 4u, 2u);
	test_put32(bytes + 8u, 0u);
	test_put32(bytes + 12u, 2437u);
	CHECK(planck_wifi_wmi_parse_scan_event(bytes, 28u,
	    &scan_event) == PLANCK_WIFI_OK);
	CHECK(scan_event.type == 2u && scan_event.mhz == 2437u);

	memset(bytes, 0, sizeof(bytes));
	at = 0u;
	test_put16(bytes + at, 24u);
	test_put16(bytes + at + 2u, 0x2cu);
	at += 4u;
	test_put32(bytes + at + 0u, 36u);
	test_put32(bytes + at + 4u, 42u);
	test_put32(bytes + at + 16u, 40u);
	test_put32(bytes + at + 20u, 0u);
	at += 24u;
	test_put16(bytes + at, 40u);
	test_put16(bytes + at + 2u, 0x11u);
	at += 4u;
	bytes[at + 0u] = 0x80u;
	bytes[at + 16u] = 0x02u;
	test_put16(bytes + at + 32u, 100u);
	test_put16(bytes + at + 34u, 0x0401u);
	at += 40u;
	CHECK(planck_wifi_wmi_parse_mgmt_rx(bytes, at, &mgmt) ==
	    PLANCK_WIFI_OK);
	CHECK(mgmt.channel == 36u && mgmt.snr == 42u);
	CHECK(mgmt.frame_bytes == 40u);
	CHECK(mgmt.beacon_interval == 100u);
	CHECK(mgmt.capability == 0x0401u);

	CHECK(planck_wifi_htt_build_version(bytes, sizeof(bytes)) == 4u);
	CHECK(planck_wifi_htt_build_frag_bank(bytes, sizeof(bytes),
	    0xa0123000u) == 64u);
	CHECK(bytes[0] == 6u && bytes[3] == 72u);
	CHECK(planck_wifi_htt_build_rx_ring(bytes, sizeof(bytes),
	    0xa0001000u, 0xa0002000u) == 48u);
	CHECK(test_get16(bytes + 20u) == 2048u);
	CHECK(planck_wifi_htt_build_aggr(bytes, sizeof(bytes)) == 4u);
	CHECK(planck_wifi_htt_rx_ring_fill(ring, ring_index, 16u, 8u,
	    0xa1000000u, 2048u) == PLANCK_WIFI_OK);
	CHECK(test_get32(ring_index) == 8u);
	CHECK(test_get32(ring + 7u * 8u) == 0xa1000000u + 7u * 2048u);
	bytes[0] = 0u;
	bytes[1] = 3u;
	bytes[2] = 1u;
	CHECK(planck_wifi_htt_parse_version(bytes, 3u, &major,
	    &minor) == PLANCK_WIFI_OK);
	CHECK(major == 1u && minor == 3u);
}

int
main(void)
{
	test_gpt();
	test_fat();
	test_smem();
	test_elf();
	test_cmd_db();
	test_scm();
	test_glink_state();
	test_board_and_protocol();
	test_qmi_wlfw_and_rmtfs();
	test_w4_smmu_and_protocol();
	if (failures != 0) {
		fprintf(stderr, "planck Wi-Fi core tests: %d failure(s)\n",
		    failures);
		return 1;
	}
	printf("planck Wi-Fi core tests: ok\n");
	return 0;
}
