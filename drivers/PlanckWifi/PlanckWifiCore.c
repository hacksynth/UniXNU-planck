#include "PlanckWifiCore.h"

#include <string.h>

#define PLAN_ALIGN4(value) (((value) + 3u) & ~3u)
#define PLAN_ALIGNPAGE(value) (((value) + 4095u) & ~4095u)

static uint16_t
plan_get16(const uint8_t *p)
{
	return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t
plan_get32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
plan_get64(const uint8_t *p)
{
	return (uint64_t)plan_get32(p) | ((uint64_t)plan_get32(p + 4) << 32);
}

static void
plan_put16(uint8_t *p, uint16_t value)
{
	p[0] = (uint8_t)value;
	p[1] = (uint8_t)(value >> 8);
}

static void
plan_put32(uint8_t *p, uint32_t value)
{
	p[0] = (uint8_t)value;
	p[1] = (uint8_t)(value >> 8);
	p[2] = (uint8_t)(value >> 16);
	p[3] = (uint8_t)(value >> 24);
}

static void
plan_put64(uint8_t *p, uint64_t value)
{
	plan_put32(p, (uint32_t)value);
	plan_put32(p + 4, (uint32_t)(value >> 32));
}

static int
plan_span(uint64_t limit, uint64_t offset, uint64_t length)
{
	return offset <= limit && length <= limit - offset;
}

static char
plan_ascii_lower(char c)
{
	if (c >= 'A' && c <= 'Z') {
		return (char)(c + ('a' - 'A'));
	}
	return c;
}

static int
plan_ascii_case_equal(const char *left, const char *right)
{
	while (*left != '\0' && *right != '\0') {
		if (plan_ascii_lower(*left) != plan_ascii_lower(*right)) {
			return 0;
		}
		left++;
		right++;
	}
	return *left == '\0' && *right == '\0';
}

int
planck_gpt_first_partition(const struct planck_block_reader *reader,
	struct planck_gpt_partition *partition)
{
	uint8_t header[512];
	uint8_t entry[512];
	uint32_t entry_lba;
	uint32_t entry_count;
	uint32_t entry_size;
	uint32_t index;

	if (reader == NULL || reader->read == NULL || partition == NULL) {
		return PLANCK_WIFI_FORMAT;
	}
	if (reader->read(reader->context, 1, 1, header) != 0) {
		return PLANCK_WIFI_IO;
	}
	if (memcmp(header, "EFI PART", 8) != 0 ||
	    plan_get32(header + 12) != 92u) {
		return PLANCK_WIFI_FORMAT;
	}
	entry_lba = plan_get64(header + 72);
	entry_count = plan_get32(header + 80);
	entry_size = plan_get32(header + 84);
	if (entry_lba == 0u || entry_count == 0u || entry_count > 4096u ||
	    entry_size < 128u || entry_size > 512u) {
		return PLANCK_WIFI_FORMAT;
	}
	for (index = 0u; index < entry_count; index++) {
		uint64_t byte_offset = (uint64_t)entry_lba * 512u +
		    (uint64_t)index * entry_size;
		uint64_t lba = byte_offset / 512u;
		uint32_t in_sector = (uint32_t)(byte_offset % 512u);
		uint64_t first;
		uint64_t last;

		if (in_sector + 128u > 512u) {
			return PLANCK_WIFI_BOUNDS;
		}
		if (reader->read(reader->context, lba, 1u, entry) != 0) {
			return PLANCK_WIFI_IO;
		}
		if (memcmp(entry + in_sector, "\0\0\0\0\0\0\0\0", 8) == 0 &&
		    memcmp(entry + in_sector + 16, "\0\0\0\0\0\0\0\0",
		    8) == 0) {
			continue;
		}
		first = plan_get64(entry + in_sector + 32u);
		last = plan_get64(entry + in_sector + 40u);
		if (first == 0u || last < first) {
			return PLANCK_WIFI_FORMAT;
		}
		partition->first_lba = first;
		partition->last_lba = last;
		return PLANCK_WIFI_OK;
	}
	return PLANCK_WIFI_ABSENT;
}

static int
plan_fat_read(const struct planck_fat32_fs *fs, uint64_t lba,
	uint32_t blocks, void *buffer)
{
	if (fs == NULL || fs->reader.read == NULL || blocks == 0u) {
		return PLANCK_WIFI_FORMAT;
	}
	return fs->reader.read(fs->reader.context, lba, blocks, buffer) == 0 ?
	    PLANCK_WIFI_OK : PLANCK_WIFI_IO;
}

static int
plan_fat_next(const struct planck_fat32_fs *fs, uint32_t cluster,
	uint32_t *next)
{
	struct planck_fat32_fs *mutable_fs = (struct planck_fat32_fs *)fs;
	uint64_t byte_offset;
	uint64_t fat_lba;
	uint32_t in_sector;
	uint32_t value;
	int status;

	if (next == NULL || cluster < 2u ||
	    cluster >= fs->cluster_count + 2u) {
		return PLANCK_WIFI_BOUNDS;
	}
	byte_offset = (uint64_t)cluster * 4u;
	fat_lba = fs->partition_lba + fs->fat_lba + byte_offset / 512u;
	in_sector = (uint32_t)(byte_offset % 512u);
	if (!mutable_fs->fat_cache_valid ||
	    mutable_fs->fat_cache_lba != fat_lba) {
		status = plan_fat_read(fs, fat_lba, 1u,
		    mutable_fs->fat_cache);
		if (status != PLANCK_WIFI_OK) {
			return status;
		}
		mutable_fs->fat_cache_lba = (uint32_t)fat_lba;
		mutable_fs->fat_cache_valid = 1u;
	}
	value = plan_get32(fs->fat_cache + in_sector) & 0x0fffffffu;
	if (value < 2u || value >= fs->cluster_count + 2u) {
		*next = 0u;
	} else {
		*next = value;
	}
	return PLANCK_WIFI_OK;
}

int
planck_fat32_config(struct planck_fat32_fs *fs,
	const struct planck_block_reader *reader, uint64_t partition_lba,
	struct planck_fat32_file *boot_directory)
{
	uint8_t sector[512];
	uint16_t bytes_per_sector;
	uint16_t reserved;
	uint16_t total16;
	uint32_t total32;
	uint32_t fat_size;
	uint32_t total_sectors;
	uint32_t data_sectors;
	int status;

	if (fs == NULL || reader == NULL || reader->read == NULL) {
		return PLANCK_WIFI_FORMAT;
	}
	memset(fs, 0, sizeof(*fs));
	fs->reader = *reader;
	fs->partition_lba = partition_lba;
	status = plan_fat_read(fs, partition_lba, 1u, sector);
	if (status != PLANCK_WIFI_OK) {
		return status;
	}
	bytes_per_sector = plan_get16(sector + 11);
	fs->sectors_per_cluster = sector[13];
	reserved = plan_get16(sector + 14);
	fs->fat_count = sector[16];
	total16 = plan_get16(sector + 19);
	fat_size = plan_get32(sector + 36);
	total32 = plan_get32(sector + 32);
	fs->root_cluster = plan_get32(sector + 44);
	total_sectors = total16 != 0u ? total16 : total32;
	if (bytes_per_sector != 512u || total_sectors == 0u ||
	    fs->sectors_per_cluster == 0u || fs->fat_count == 0u ||
	    fs->fat_count > 2u || reserved == 0u || fat_size == 0u ||
	    fs->root_cluster < 2u) {
		return PLANCK_WIFI_FORMAT;
	}
	if ((fs->sectors_per_cluster &
	    (fs->sectors_per_cluster - 1u)) != 0u) {
		return PLANCK_WIFI_FORMAT;
	}
	if ((uint64_t)reserved + (uint64_t)fs->fat_count * fat_size >=
	    total_sectors) {
		return PLANCK_WIFI_FORMAT;
	}
	fs->fat_lba = reserved;
	fs->fat_bytes = fat_size * 512u;
	fs->data_lba = (uint64_t)reserved +
	    (uint64_t)fs->fat_count * fat_size;
	fs->cluster_bytes = (uint32_t)fs->sectors_per_cluster * 512u;
	data_sectors = total_sectors -
	    (uint32_t)(reserved + fs->fat_count * fat_size);
	fs->cluster_count = data_sectors / fs->sectors_per_cluster;
	if (fs->cluster_count < 65525u ||
	    fs->root_cluster >= fs->cluster_count + 2u) {
		return PLANCK_WIFI_UNSUPPORTED;
	}
	if (boot_directory != NULL) {
		boot_directory->first_cluster = fs->root_cluster;
		boot_directory->bytes = 0u;
	}
	return PLANCK_WIFI_OK;
}

static int
plan_fat_lfn_checksum(const uint8_t short_name[11])
{
	uint8_t sum = 0u;
	unsigned int index;

	for (index = 0u; index < 11u; index++) {
		sum = (uint8_t)(((sum & 1u) ? 0x80u : 0u) +
		    (sum >> 1) + short_name[index]);
	}
	return sum;
}

static int
plan_fat_lfn_chunk(char *name, size_t capacity, const uint8_t *entry,
	uint32_t sequence, int *complete)
{
	static const uint8_t positions[13] = {
		1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30
	};
	uint32_t base = (sequence - 1u) * 13u;
	size_t index;

	if (base >= capacity) {
		return PLANCK_WIFI_BOUNDS;
	}
	for (index = 0u; index < 13u; index++) {
		uint16_t value = plan_get16(entry + positions[index]);

		if (value == 0x0000u || value == 0xffffu) {
			if (base + index >= capacity) {
				return PLANCK_WIFI_BOUNDS;
			}
			name[base + index] = '\0';
			*complete = 1;
			return PLANCK_WIFI_OK;
		}
		if (value > 0x7fu || base + index + 1u >= capacity) {
			return PLANCK_WIFI_UNSUPPORTED;
		}
		name[base + index] = (char)value;
		*complete = 0;
	}
	if (sequence == 1u) {
		*complete = 1;
	}
	return PLANCK_WIFI_OK;
}

static int
plan_fat_short_name(const uint8_t entry[32], char *name, size_t capacity)
{
	size_t base_length = 8u;
	size_t extension_length = 3u;
	size_t base;
	size_t extension;
	size_t out = 0u;

	while (base_length != 0u && entry[base_length - 1u] == ' ') {
		base_length--;
	}
	while (extension_length != 0u &&
	    entry[8u + extension_length - 1u] == ' ') {
		extension_length--;
	}
	if (base_length == 0u ||
	    base_length + (extension_length != 0u ? 1u + extension_length : 0u) + 1u >
	    capacity) {
		return PLANCK_WIFI_BOUNDS;
	}
	for (base = 0u; base < base_length; base++) {
		uint8_t character = entry[base];

		if (entry[12] & 0x08u) {
			character = (uint8_t)plan_ascii_lower((char)character);
		}
		name[out++] = (char)character;
	}
	if (extension_length != 0u) {
		name[out++] = '.';
		for (extension = 0u; extension < extension_length; extension++) {
			uint8_t character = entry[8u + extension];

			if (entry[12] & 0x10u) {
				character =
				    (uint8_t)plan_ascii_lower((char)character);
			}
			name[out++] = (char)character;
		}
	}
	name[out] = '\0';
	return PLANCK_WIFI_OK;
}

static int
plan_fat_find_component(const struct planck_fat32_fs *fs,
	uint32_t directory_cluster, const char *wanted,
	struct planck_fat32_file *found, uint32_t *attributes)
{
	uint32_t cluster = directory_cluster;
	uint32_t visited = 0u;
	uint8_t lfn[PLANCK_WIFI_FAT_PATH_MAX];
	uint8_t short_checksum = 0u;
	uint32_t expected_sequence = 0u;
	uint8_t lfn_active = 0u;
	int lfn_complete = 0;
	int status;

	if (wanted == NULL || wanted[0] == '\0' || found == NULL) {
		return PLANCK_WIFI_FORMAT;
	}
	memset(lfn, 0, sizeof(lfn));
	while (cluster >= 2u && cluster < fs->cluster_count + 2u &&
	    visited++ < fs->cluster_count) {
		uint64_t first_lba = fs->partition_lba + fs->data_lba +
		    (uint64_t)(cluster - 2u) * fs->sectors_per_cluster;
		uint32_t sector_index;

		for (sector_index = 0u;
		    sector_index < fs->sectors_per_cluster;
		    sector_index++) {
			uint8_t sector[512];
			uint32_t offset;

			status = plan_fat_read(fs, first_lba + sector_index,
			    1u, sector);
			if (status != PLANCK_WIFI_OK) {
				return status;
			}
			for (offset = 0u; offset < 512u; offset += 32u) {
				const uint8_t *entry = sector + offset;
				uint8_t attribute = entry[11];
				char name[PLANCK_WIFI_FAT_PATH_MAX];
				uint32_t name_sequence;

				if (entry[0] == 0x00u) {
					return PLANCK_WIFI_ABSENT;
				}
				if (entry[0] == 0xe5u) {
					lfn_active = 0u;
					expected_sequence = 0u;
					continue;
				}
				if ((attribute & 0x0fu) == 0x0fu) {
					name_sequence = entry[0] & 0x1fu;
					if (name_sequence == 0u ||
					    name_sequence > 20u) {
						return PLANCK_WIFI_FORMAT;
					}
					if (entry[0] & 0x40u) {
						memset(lfn, 0, sizeof(lfn));
						expected_sequence =
						    name_sequence;
						short_checksum = entry[13];
						lfn_active = 1u;
						lfn_complete = 0;
					}
					if (!lfn_active ||
					    name_sequence !=
					    expected_sequence) {
						lfn_active = 0u;
						continue;
					}
					status = plan_fat_lfn_chunk(
					    (char *)lfn, sizeof(lfn), entry,
					    name_sequence, &lfn_complete);
					if (status != PLANCK_WIFI_OK) {
						lfn_active = 0u;
						continue;
					}
					if (expected_sequence != 0u) {
						expected_sequence--;
					}
					continue;
				}
				if ((attribute & 0x08u) != 0u) {
					lfn_active = 0u;
					continue;
				}
				status = plan_fat_short_name(entry, name,
				    sizeof(name));
				if (status != PLANCK_WIFI_OK) {
					return status;
				}
				if (lfn_active && expected_sequence == 0u &&
				    plan_fat_lfn_checksum(entry) ==
				    short_checksum) {
					if (lfn_complete &&
					    plan_ascii_case_equal((const char *)lfn,
					    wanted)) {
						found->first_cluster =
						    ((uint32_t)plan_get16(
						    entry + 20u) << 16) |
						    plan_get16(entry + 26u);
						found->bytes =
						    plan_get32(entry + 28u);
						if (attributes != NULL) {
							*attributes =
							    attribute;
						}
						return PLANCK_WIFI_OK;
					}
				} else if (plan_ascii_case_equal(name,
				    wanted)) {
					found->first_cluster =
					    ((uint32_t)plan_get16(entry + 20u) <<
					    16) | plan_get16(entry + 26u);
					found->bytes = plan_get32(entry + 28u);
					if (attributes != NULL) {
						*attributes = attribute;
					}
					return PLANCK_WIFI_OK;
				}
				lfn_active = 0u;
				expected_sequence = 0u;
			}
		}
		status = plan_fat_next(fs, cluster, &cluster);
		if (status != PLANCK_WIFI_OK) {
			return status;
		}
	}
	return PLANCK_WIFI_ABSENT;
}

int
planck_fat32_find(const struct planck_fat32_fs *fs, const char *path,
	struct planck_fat32_file *file)
{
	uint32_t directory;
	const char *cursor;

	if (fs == NULL || path == NULL || file == NULL) {
		return PLANCK_WIFI_FORMAT;
	}
	directory = fs->root_cluster;
	cursor = path;
	while (*cursor == '/') {
		cursor++;
	}
	if (*cursor == '\0') {
		return PLANCK_WIFI_ABSENT;
	}
	while (*cursor != '\0') {
		char component[PLANCK_WIFI_FAT_PATH_MAX];
		size_t length = 0u;
		uint32_t attributes = 0u;
		int status;

		while (*cursor != '\0' && *cursor != '/') {
			if (length + 1u >= sizeof(component)) {
				return PLANCK_WIFI_BOUNDS;
			}
			component[length++] = *cursor++;
		}
		component[length] = '\0';
		status = plan_fat_find_component(fs, directory, component,
		    file, &attributes);
		if (status != PLANCK_WIFI_OK) {
			return status;
		}
		while (*cursor == '/') {
			cursor++;
		}
		if (*cursor != '\0') {
			if ((attributes & 0x10u) == 0u ||
			    file->first_cluster < 2u) {
				return PLANCK_WIFI_FORMAT;
			}
			directory = file->first_cluster;
		} else if ((attributes & 0x10u) != 0u) {
			return PLANCK_WIFI_FORMAT;
		}
	}
	return PLANCK_WIFI_OK;
}

int
planck_fat32_stream_open(struct planck_fat32_stream *stream,
	const struct planck_fat32_fs *fs, const struct planck_fat32_file *file)
{
	if (stream == NULL || fs == NULL || file == NULL ||
	    (file->bytes != 0u &&
	    (file->first_cluster < 2u ||
	    file->first_cluster >= fs->cluster_count + 2u))) {
		return PLANCK_WIFI_FORMAT;
	}
	stream->fs = fs;
	stream->file = *file;
	stream->cluster = file->first_cluster;
	stream->position = 0u;
	stream->clusters_walked = file->bytes != 0u ? 1u : 0u;
	return PLANCK_WIFI_OK;
}

int
planck_fat32_stream_seek(struct planck_fat32_stream *stream,
	uint32_t position)
{
	uint32_t clusters;
	uint32_t cluster;
	uint32_t index;
	int status;

	if (stream == NULL || stream->fs == NULL ||
	    position > stream->file.bytes) {
		return PLANCK_WIFI_BOUNDS;
	}
	if (stream->position == position) {
		return PLANCK_WIFI_OK;
	}
	clusters = position / stream->fs->cluster_bytes;
	cluster = stream->file.first_cluster;
	for (index = 0u; index < clusters; index++) {
		uint32_t next;

		if (cluster < 2u ||
		    cluster >= stream->fs->cluster_count + 2u) {
			return PLANCK_WIFI_BOUNDS;
		}
		status = plan_fat_next(stream->fs, cluster, &next);
		if (status != PLANCK_WIFI_OK) {
			return status;
		}
		cluster = next;
	}
	if (position != 0u && cluster == 0u) {
		return PLANCK_WIFI_BOUNDS;
	}
	stream->cluster = cluster;
	stream->position = position;
	stream->clusters_walked = position != 0u ? clusters + 1u : 0u;
	return PLANCK_WIFI_OK;
}

int
planck_fat32_stream_read(struct planck_fat32_stream *stream,
	void *destination, uint32_t bytes, uint32_t *read_out)
{
	uint8_t *output = destination;
	uint32_t total = 0u;

	if (stream == NULL || destination == NULL ||
	    stream->fs == NULL || read_out == NULL) {
		return PLANCK_WIFI_FORMAT;
	}
	*read_out = 0u;
	while (bytes != 0u && stream->position < stream->file.bytes) {
		const struct planck_fat32_fs *fs = stream->fs;
		uint32_t remaining_file = stream->file.bytes -
		    stream->position;
		uint32_t remaining = bytes < remaining_file ?
		    bytes : remaining_file;
		uint32_t in_cluster = stream->position %
		    fs->cluster_bytes;
		uint32_t in_sector = in_cluster % 512u;
		uint64_t cluster_lba;
		uint32_t status;

		if (stream->cluster < 2u ||
		    stream->cluster >= fs->cluster_count + 2u) {
			return PLANCK_WIFI_BOUNDS;
		}
		cluster_lba = fs->partition_lba + fs->data_lba +
		    (uint64_t)(stream->cluster - 2u) *
		    fs->sectors_per_cluster;
		if (in_sector != 0u) {
			uint8_t sector[512];
			uint32_t take = 512u - in_sector;

			if (take > remaining) {
				take = remaining;
			}
			status = plan_fat_read(fs,
			    cluster_lba + in_cluster / 512u, 1u, sector);
			if (status != PLANCK_WIFI_OK) {
				return status;
			}
			memcpy(output, sector + in_sector, take);
			output += take;
			total += take;
			bytes -= take;
			stream->position += take;
			if (stream->position % fs->cluster_bytes == 0u) {
				uint32_t next;

				status = plan_fat_next(fs, stream->cluster,
				    &next);
				if (status != PLANCK_WIFI_OK) {
					return status;
				}
				stream->cluster = next;
				stream->clusters_walked++;
				if (stream->clusters_walked >
				    fs->cluster_count + 1u) {
					return PLANCK_WIFI_FORMAT;
				}
			}
			continue;
		}
		{
			uint32_t cluster_sectors_left =
			    (fs->cluster_bytes - in_cluster) / 512u;
			uint32_t sectors = remaining / 512u;
			uint32_t current = stream->cluster;
			uint32_t after_run;
			uint32_t run_clusters = 0u;

			if (sectors > cluster_sectors_left) {
				sectors = cluster_sectors_left;
			}
			if (sectors == 0u) {
				uint8_t sector[512];
				uint32_t take = remaining;

				if (take > 512u) {
					take = 512u;
				}
				status = plan_fat_read(fs,
				    cluster_lba + in_cluster / 512u,
				    1u, sector);
				if (status != PLANCK_WIFI_OK) {
					return status;
				}
				memcpy(output, sector, take);
				output += take;
				total += take;
				bytes -= take;
				stream->position += take;
				continue;
			}
			status = plan_fat_next(fs, current, &after_run);
			if (status != PLANCK_WIFI_OK) {
				return status;
			}
			while (sectors + fs->sectors_per_cluster <= 128u &&
			    in_cluster == 0u &&
			    sectors + fs->sectors_per_cluster <= remaining / 512u &&
			    after_run == current + 1u) {
				uint32_t next;

				current = after_run;
				sectors += fs->sectors_per_cluster;
				run_clusters++;
				status = plan_fat_next(fs, current, &next);
				if (status != PLANCK_WIFI_OK) {
					return status;
				}
				after_run = next;
			}
			status = plan_fat_read(fs,
			    cluster_lba + in_cluster / 512u, sectors, output);
			if (status != PLANCK_WIFI_OK) {
				return status;
			}
			{
				uint32_t consumed = sectors * 512u;

				output += consumed;
				total += consumed;
				bytes -= consumed;
				stream->position += consumed;
			}
			if (in_cluster + sectors * 512u ==
			    fs->cluster_bytes) {
				stream->cluster = after_run;
				stream->clusters_walked += run_clusters + 1u;
				if (stream->clusters_walked >
				    fs->cluster_count + 1u) {
					return PLANCK_WIFI_FORMAT;
				}
			}
		}
	}
	*read_out = total;
	return total == 0u && stream->position < stream->file.bytes &&
	    bytes != 0u ? PLANCK_WIFI_IO : PLANCK_WIFI_OK;
}

static int
plan_smem_read(const struct planck_smem_reader *reader, uint32_t offset,
	void *destination, uint32_t bytes)
{
	if (reader == NULL || reader->read == NULL || destination == NULL ||
	    !plan_span(reader->bytes, offset, bytes)) {
		return PLANCK_WIFI_BOUNDS;
	}
	return reader->read(reader->context, offset, destination, bytes) != 0 ?
	    PLANCK_WIFI_IO : PLANCK_WIFI_OK;
}

int
planck_smem_parse_layout(const struct planck_smem_reader *reader,
	struct planck_smem_layout *layout)
{
	uint8_t header[32];
	uint8_t part[20];
	uint32_t toc;
	uint32_t count;
	uint32_t index;
	int status;

	if (reader == NULL || layout == NULL || reader->bytes < 4096u) {
		return PLANCK_WIFI_BOUNDS;
	}
	memset(layout, 0, sizeof(*layout));
	toc = reader->bytes - PLANCK_WIFI_SMEM_TOC_SIZE;
	status = plan_smem_read(reader, toc, header, sizeof(header));
	if (status != PLANCK_WIFI_OK) {
		return status;
	}
	if (plan_get32(header) != 0x434f5424u ||
	    plan_get32(header + 4) != 1u) {
		return PLANCK_WIFI_UNSUPPORTED;
	}
	count = plan_get32(header + 8);
	if (count > (PLANCK_WIFI_SMEM_TOC_SIZE - 32u) / 48u) {
		return PLANCK_WIFI_FORMAT;
	}
	layout->count = count;
	for (index = 0u; index < count; index++) {
		uint8_t entry[48];
		uint16_t host0;
		uint16_t host1;
		uint32_t offset;
		uint32_t bytes;
		uint32_t cacheline;
		struct planck_smem_partition partition;
		int global;
		int modem;

		status = plan_smem_read(reader, toc + 32u + index * 48u,
		    entry, sizeof(entry));
		if (status != PLANCK_WIFI_OK) {
			return status;
		}
		host0 = plan_get16(entry + 12u);
		host1 = plan_get16(entry + 14u);
		global = host0 == PLANCK_WIFI_SMEM_HOST_GLOBAL &&
		    host1 == PLANCK_WIFI_SMEM_HOST_GLOBAL;
		modem = (host0 == PLANCK_WIFI_SMEM_HOST_APPS &&
		    host1 == PLANCK_WIFI_SMEM_HOST_MODEM) ||
		    (host0 == PLANCK_WIFI_SMEM_HOST_MODEM &&
		    host1 == PLANCK_WIFI_SMEM_HOST_APPS);
		if (!global && !modem) {
			continue;
		}
		offset = plan_get32(entry);
		bytes = plan_get32(entry + 4u);
		cacheline = plan_get32(entry + 16u);
		if (offset == 0u && bytes == 0u) {
			continue;
		}
		if (offset == 0u || bytes < 32u || (offset & 3u) != 0u ||
		    (bytes & 3u) != 0u ||
		    !plan_span(toc, offset, bytes) || cacheline < 4u ||
		    cacheline > 4096u ||
		    (cacheline & (cacheline - 1u)) != 0u) {
			return PLANCK_WIFI_FORMAT;
		}
		status = plan_smem_read(reader, offset, part, sizeof(part));
		if (status != PLANCK_WIFI_OK) {
			return status;
		}
		if (plan_get32(part) != 0x54525024u ||
		    plan_get16(part + 4u) != host0 ||
		    plan_get16(part + 6u) != host1 ||
		    plan_get32(part + 8u) != bytes) {
			return PLANCK_WIFI_FORMAT;
		}
		memset(&partition, 0, sizeof(partition));
		partition.offset = offset;
		partition.bytes = bytes;
		partition.uncached = plan_get32(part + 12u);
		partition.cached = plan_get32(part + 16u);
		partition.cacheline = cacheline;
		partition.host0 = host0;
		partition.host1 = host1;
		if (partition.uncached < 32u ||
		    partition.uncached > partition.cached ||
		    partition.cached > partition.bytes) {
			return PLANCK_WIFI_FORMAT;
		}
		if (global) {
			if (layout->has_global) {
				return PLANCK_WIFI_FORMAT;
			}
			layout->global = partition;
			layout->has_global = 1u;
		} else {
			if (layout->has_modem) {
				return PLANCK_WIFI_FORMAT;
			}
			layout->modem = partition;
			layout->has_modem = 1u;
		}
	}
	return PLANCK_WIFI_OK;
}

static int
plan_smem_partition(const struct planck_smem_layout *layout,
	uint16_t host0, uint16_t host1,
	const struct planck_smem_partition **partition)
{
	int global = host0 == PLANCK_WIFI_SMEM_HOST_GLOBAL &&
	    host1 == PLANCK_WIFI_SMEM_HOST_GLOBAL;
	int modem = (host0 == PLANCK_WIFI_SMEM_HOST_APPS &&
	    host1 == PLANCK_WIFI_SMEM_HOST_MODEM) ||
	    (host0 == PLANCK_WIFI_SMEM_HOST_MODEM &&
	    host1 == PLANCK_WIFI_SMEM_HOST_APPS);

	if (global) {
		if (!layout->has_global) {
			return PLANCK_WIFI_ABSENT;
		}
		*partition = &layout->global;
		return PLANCK_WIFI_OK;
	}
	if (modem) {
		if (!layout->has_modem) {
			return PLANCK_WIFI_ABSENT;
		}
		*partition = &layout->modem;
		return PLANCK_WIFI_OK;
	}
	return PLANCK_WIFI_UNSUPPORTED;
}

int
planck_smem_find_item(const struct planck_smem_reader *reader,
	const struct planck_smem_layout *layout, uint16_t host0,
	uint16_t host1, uint16_t item, struct planck_smem_item *found)
{
	const struct planck_smem_partition *partition;
	uint8_t header[16];
	uint32_t offset;
	uint32_t stride;
	int status;

	if (reader == NULL || layout == NULL || found == NULL) {
		return PLANCK_WIFI_FORMAT;
	}
	memset(found, 0, sizeof(*found));
	status = plan_smem_partition(layout, host0, host1, &partition);
	if (status != PLANCK_WIFI_OK) {
		return status;
	}
	for (offset = 32u; offset < partition->uncached;) {
		uint32_t bytes;
		uint16_t padding;
		uint16_t gap;

		if (!plan_span(partition->uncached, offset, sizeof(header)) ||
		    !plan_span(reader->bytes, partition->offset + offset,
		    sizeof(header))) {
			return PLANCK_WIFI_FORMAT;
		}
		status = plan_smem_read(reader, partition->offset + offset,
		    header, sizeof(header));
		if (status != PLANCK_WIFI_OK) {
			return status;
		}
		bytes = plan_get32(header + 4u);
		padding = plan_get16(header + 8u);
		gap = plan_get16(header + 10u);
		if (plan_get16(header) != 0xa5a5u) {
			if (bytes == 0u && padding == 0u && gap == 0u) {
				break;
			}
			return PLANCK_WIFI_FORMAT;
		}
		if (padding > bytes ||
		    !plan_span(partition->uncached, offset + 16u, gap) ||
		    !plan_span(partition->uncached, offset + 16u + gap,
		    bytes)) {
			return PLANCK_WIFI_FORMAT;
		}
		if (plan_get16(header + 2u) == item) {
			found->offset = partition->offset + offset + 16u + gap;
			found->bytes = bytes - padding;
			return PLANCK_WIFI_OK;
		}
		if (offset == 0u && 16u + gap + bytes < 16u) {
			return PLANCK_WIFI_FORMAT;
		}
		offset += 16u + gap + bytes;
	}
	stride = (16u + partition->cacheline - 1u) &
	    ~(partition->cacheline - 1u);
	if (stride == 0u || stride > partition->bytes ||
	    partition->bytes < stride) {
		return PLANCK_WIFI_FORMAT;
	}
	offset = partition->bytes - stride;
	while (offset > partition->cached) {
		uint32_t bytes;
		uint16_t padding;

		status = plan_smem_read(reader,
		    partition->offset + offset, header, sizeof(header));
		if (status != PLANCK_WIFI_OK) {
			return status;
		}
		bytes = plan_get32(header + 4u);
		padding = plan_get16(header + 8u);
		if (plan_get16(header) != 0xa5a5u || padding > bytes ||
		    bytes > offset ||
		    offset - bytes < partition->cached) {
			return PLANCK_WIFI_FORMAT;
		}
		if (plan_get16(header + 2u) == item) {
			found->offset = partition->offset + offset - bytes;
			found->bytes = bytes - padding;
			return PLANCK_WIFI_OK;
		}
		if (bytes + stride > offset) {
			break;
		}
		offset -= bytes + stride;
	}
	return PLANCK_WIFI_ABSENT;
}

int
planck_smp2p_parse_inbound(const struct planck_smem_reader *reader,
	const struct planck_smem_item *item,
	struct planck_smp2p_state *state)
{
	uint8_t header[20];
	uint8_t entry[20];
	static const char slave_name[] = "slave-kernel";
	uint16_t total;
	uint16_t valid;
	uint16_t index;
	int status;

	if (reader == NULL || item == NULL || state == NULL ||
	    item->bytes < sizeof(header)) {
		return PLANCK_WIFI_FORMAT;
	}
	memset(state, 0, sizeof(*state));
	status = plan_smem_read(reader, item->offset, header,
	    sizeof(header));
	if (status != PLANCK_WIFI_OK) {
		return status;
	}
	if (plan_get32(header) != 0x504d5324u ||
	    header[4] < 1u || header[4] > 2u ||
	    plan_get16(header + 8u) != PLANCK_WIFI_SMEM_HOST_MODEM ||
	    plan_get16(header + 10u) != PLANCK_WIFI_SMEM_HOST_APPS) {
		return PLANCK_WIFI_FORMAT;
	}
	total = plan_get16(header + 12u);
	valid = plan_get16(header + 14u);
	if (total > PLANCK_WIFI_SMP2P_MAX_ENTRIES || valid > total ||
	    item->bytes < 20u +
	    (uint32_t)valid * (uint32_t)sizeof(entry)) {
		return PLANCK_WIFI_FORMAT;
	}
	state->version = header[4];
	state->features = header[5];
	state->valid = valid;
	state->flags = plan_get32(header + 16u);
	for (index = 0u; index < valid; index++) {
		size_t name_index;

		status = plan_smem_read(reader,
		    item->offset + 20u + (uint32_t)index * 20u,
		    entry, sizeof(entry));
		if (status != PLANCK_WIFI_OK) {
			return status;
		}
		for (name_index = 0u;
		    name_index < sizeof(slave_name);
		    name_index++) {
			if (entry[name_index] !=
			    (uint8_t)slave_name[name_index]) {
				break;
			}
		}
		if (name_index == sizeof(slave_name)) {
			state->has_slave = 1u;
			state->state = plan_get32(entry + 16u);
		}
	}
	return PLANCK_WIFI_OK;
}

int
planck_elf32_parse(const uint8_t *header_and_program_headers,
	size_t length, uint32_t file_bytes,
	struct planck_elf32_image *image)
{
	uint32_t program_offset;
	uint16_t program_size;
	uint16_t program_count;
	uint32_t first_file_bytes;
	uint32_t hash_index = 0u;
	uint32_t index;

	if (header_and_program_headers == NULL || image == NULL ||
	    length < 52u) {
		return PLANCK_WIFI_FORMAT;
	}
	memset(image, 0, sizeof(*image));
	if (header_and_program_headers[0] != 0x7fu ||
	    header_and_program_headers[1] != 'E' ||
	    header_and_program_headers[2] != 'L' ||
	    header_and_program_headers[3] != 'F' ||
	    header_and_program_headers[4] != 1u ||
	    header_and_program_headers[5] != 1u ||
	    plan_get16(header_and_program_headers + 18u) != 40u) {
		return PLANCK_WIFI_FORMAT;
	}
	program_offset = plan_get32(header_and_program_headers + 28u);
	program_size = plan_get16(header_and_program_headers + 42u);
	program_count = plan_get16(header_and_program_headers + 44u);
	if (program_size != 32u || program_count < 2u ||
	    program_count > PLANCK_WIFI_MAX_ELF_SEGMENTS ||
	    !plan_span(length, program_offset,
	    (uint32_t)program_count * 32u)) {
		return PLANCK_WIFI_FORMAT;
	}
	if (plan_get32(header_and_program_headers + program_offset) == 1u) {
		return PLANCK_WIFI_FORMAT;
	}
	first_file_bytes =
	    plan_get32(header_and_program_headers + program_offset + 16u);
	if (first_file_bytes <
	    program_offset + (uint32_t)program_count * 32u ||
	    first_file_bytes > file_bytes) {
		return PLANCK_WIFI_FORMAT;
	}
	image->header_file_bytes = first_file_bytes;
	for (index = 1u; index < program_count; index++) {
		const uint8_t *program = header_and_program_headers +
		    program_offset + index * 32u;

		if ((plan_get32(program + 24u) &
		    PLANCK_WIFI_MDT_TYPE_MASK) ==
		    PLANCK_WIFI_MDT_TYPE_HASH) {
			hash_index = index;
			break;
		}
	}
	if (hash_index == 0u) {
		return PLANCK_WIFI_FORMAT;
	}
	{
		const uint8_t *hash = header_and_program_headers +
		    program_offset + hash_index * 32u;
		uint32_t hash_file_bytes = plan_get32(hash + 16u);

		image->hash_index = hash_index;
		image->hash_offset = plan_get32(hash + 4u);
		image->hash_file_bytes = hash_file_bytes;
		if (hash_file_bytes == 0u ||
		    hash_file_bytes > 0xffffffffu - first_file_bytes ||
		    !plan_span(file_bytes, image->hash_offset,
		    hash_file_bytes)) {
			return PLANCK_WIFI_FORMAT;
		}
		image->metadata_bytes = first_file_bytes + hash_file_bytes;
	}
	image->min_physical = 0xffffffffu;
	for (index = 0u; index < program_count; index++) {
		const uint8_t *program = header_and_program_headers +
		    program_offset + index * 32u;
		uint32_t type = plan_get32(program);
		uint32_t offset = plan_get32(program + 4u);
		uint32_t physical = plan_get32(program + 12u);
		uint32_t file_size = plan_get32(program + 16u);
		uint32_t memory_size = plan_get32(program + 20u);
		uint32_t flags = plan_get32(program + 24u);
		uint64_t end;
		uint32_t aligned_end;
		struct planck_elf32_segment *segment;

		if (type != 1u ||
		    (flags & PLANCK_WIFI_MDT_TYPE_MASK) ==
		    PLANCK_WIFI_MDT_TYPE_HASH || memory_size == 0u) {
			continue;
		}
		if (file_size > memory_size ||
		    image->segment_count >= PLANCK_WIFI_MAX_ELF_SEGMENTS ||
		    !plan_span(file_bytes, offset, file_size)) {
			return PLANCK_WIFI_FORMAT;
		}
		end = (uint64_t)physical + memory_size;
		if (end > 0xffffffffu) {
			return PLANCK_WIFI_FORMAT;
		}
		if (end > 0xffffffffu - 4095u) {
			return PLANCK_WIFI_FORMAT;
		}
		aligned_end = (uint32_t)PLAN_ALIGNPAGE(end);
		if (flags & PLANCK_WIFI_MDT_RELOCATABLE) {
			image->relocatable = 1u;
		}
		if (physical < image->min_physical) {
			image->min_physical = physical;
		}
		if (aligned_end > image->max_physical) {
			image->max_physical = aligned_end;
		}
		segment = &image->segments[image->segment_count++];
		segment->index = index;
		segment->offset = offset;
		segment->virtual_address =
		    plan_get32(program + 8u);
		segment->physical_address = physical;
		segment->file_bytes = file_size;
		segment->memory_bytes = memory_size;
		segment->flags = flags;
	}
	if (image->segment_count == 0u ||
	    image->min_physical >= image->max_physical) {
		return PLANCK_WIFI_FORMAT;
	}
	return PLANCK_WIFI_OK;
}

int
planck_elf32_segment_offset(const struct planck_elf32_image *image,
	uint32_t index, uint32_t memory_base, uint64_t memory_size,
	uint64_t *offset)
{
	uint64_t base;
	uint32_t segment_index;

	if (image == NULL || offset == NULL || image->segment_count == 0u) {
		return PLANCK_WIFI_FORMAT;
	}
	base = image->relocatable ? image->min_physical : memory_base;
	for (segment_index = 0u;
	    segment_index < image->segment_count;
	    segment_index++) {
		const struct planck_elf32_segment *segment =
		    &image->segments[segment_index];
		uint64_t segment_offset;

		if (segment->index != index) {
			continue;
		}
		if (segment->physical_address < base) {
			return PLANCK_WIFI_BOUNDS;
		}
		segment_offset = segment->physical_address - base;
		if (!plan_span(memory_size, segment_offset,
		    segment->memory_bytes)) {
			return PLANCK_WIFI_BOUNDS;
		}
		*offset = segment_offset;
		return PLANCK_WIFI_OK;
	}
	return PLANCK_WIFI_ABSENT;
}

int
planck_cmd_db_init(const uint8_t *bytes, uint32_t size,
	struct planck_cmd_db *db)
{
	if (bytes == NULL || db == NULL || size < 144u ||
	    bytes[4] != 0xdbu || bytes[5] != 0x30u ||
	    bytes[6] != 0x03u || bytes[7] != 0x0cu) {
		return PLANCK_WIFI_FORMAT;
	}
	db->bytes = bytes;
	db->size = size;
	return PLANCK_WIFI_OK;
}

int
planck_cmd_db_find(const struct planck_cmd_db *db, const char *name,
	struct planck_cmd_db_entry *entry)
{
	uint8_t query[8];
	const uint8_t *data;
	uint32_t data_bytes;
	uint32_t resource;

	if (db == NULL || db->bytes == NULL || name == NULL ||
	    entry == NULL || db->size < 144u) {
		return PLANCK_WIFI_FORMAT;
	}
	memset(query, 0, sizeof(query));
	for (resource = 0u; resource < sizeof(query) &&
	    name[resource] != '\0'; resource++) {
		query[resource] = (uint8_t)name[resource];
	}
	data = db->bytes + 144u;
	data_bytes = db->size - 144u;
	for (resource = 0u; resource < 8u; resource++) {
		const uint8_t *header = db->bytes + 8u + resource * 16u;
		uint16_t header_offset = plan_get16(header + 2u);
		uint16_t data_offset = plan_get16(header + 4u);
		uint16_t count = plan_get16(header + 6u);
		uint32_t index;

		if (plan_get16(header) == 0u) {
			break;
		}
		if (!plan_span(data_bytes, header_offset,
		    (uint32_t)count * 24u) ||
		    !plan_span(data_bytes, data_offset, 0u)) {
			continue;
		}
		for (index = 0u; index < count; index++) {
			const uint8_t *candidate = data + header_offset +
			    index * 24u;
			uint16_t auxiliary_bytes;
			uint16_t auxiliary_offset;
			uint64_t auxiliary_at;

			if (memcmp(candidate, query, sizeof(query)) != 0) {
				continue;
			}
			auxiliary_bytes = plan_get16(candidate + 20u);
			auxiliary_offset = plan_get16(candidate + 22u);
			auxiliary_at = (uint64_t)data_offset +
			    auxiliary_offset;
			if (!plan_span(data_bytes, auxiliary_at,
			    auxiliary_bytes)) {
				return PLANCK_WIFI_FORMAT;
			}
			entry->address = plan_get32(candidate + 16u);
			entry->auxiliary = data + auxiliary_at;
			entry->auxiliary_bytes = auxiliary_bytes;
			return PLANCK_WIFI_OK;
		}
	}
	return PLANCK_WIFI_ABSENT;
}

static int
plan_rpmh_level(const struct planck_cmd_db *db, const char *name,
	struct planck_rpmh_command *command)
{
	struct planck_cmd_db_entry entry;
	uint32_t index;
	uint32_t count;
	uint32_t corner = 0u;
	uint32_t found = 0u;
	int status;

	status = planck_cmd_db_find(db, name, &entry);
	if (status != PLANCK_WIFI_OK) {
		return status;
	}
	if (entry.auxiliary_bytes < 2u ||
	    (entry.auxiliary_bytes & 1u) != 0u) {
		return PLANCK_WIFI_FORMAT;
	}
	count = entry.auxiliary_bytes / 2u;
	if (count > 16u) {
		count = 16u;
	}
	for (index = 0u; index < count; index++) {
		uint16_t level = plan_get16(entry.auxiliary + index * 2u);

		if (index > 0u && level == 0u) {
			break;
		}
		if (level != 0u) {
			corner = index;
			found = 1u;
		}
	}
	if (found == 0u) {
		return PLANCK_WIFI_FORMAT;
	}
	command->address = entry.address;
	command->data = corner;
	return PLANCK_WIFI_OK;
}

static int
plan_rpmh_ldo(const struct planck_cmd_db *db, const char *name,
	uint32_t millivolts, struct planck_rpmh_command *commands,
	size_t *count)
{
	struct planck_cmd_db_entry entry;
	int status = planck_cmd_db_find(db, name, &entry);

	if (status != PLANCK_WIFI_OK) {
		return status;
	}
	commands[(*count)++] = (struct planck_rpmh_command) {
		.address = entry.address,
		.data = millivolts,
	};
	commands[(*count)++] = (struct planck_rpmh_command) {
		.address = entry.address + 8u,
		.data = 7u,
	};
	commands[(*count)++] = (struct planck_rpmh_command) {
		.address = entry.address + 4u,
		.data = 1u,
	};
	return PLANCK_WIFI_OK;
}

static int
plan_rpmh_vrm_clock(const struct planck_cmd_db *db, const char *name,
	struct planck_rpmh_command *commands, size_t *count)
{
	struct planck_cmd_db_entry entry;
	int status = planck_cmd_db_find(db, name, &entry);

	if (status != PLANCK_WIFI_OK) {
		return status;
	}
	commands[(*count)++] = (struct planck_rpmh_command) {
		.address = entry.address + 4u,
		.data = 1u,
	};
	return PLANCK_WIFI_OK;
}

int
planck_rpmh_build_modem_batch(const struct planck_cmd_db *db,
	struct planck_rpmh_command *commands, size_t capacity, size_t *count)
{
	static const struct {
		const char *name;
		uint32_t millivolts;
	} regulators[] = {
		{ "ldoa5", 800u },
		{ "ldoa7", 1800u },
		{ "ldoa17", 1304u },
		{ "ldoa25", 3104u },
		{ "ldoa23", 3104u },
	};
	size_t index;
	size_t output = 0u;
	int status;

	if (db == NULL || commands == NULL || count == NULL ||
	    capacity < PLANCK_WIFI_RPMH_MODEM_COMMANDS) {
		return PLANCK_WIFI_BOUNDS;
	}
	status = plan_rpmh_level(db, "cx.lvl", &commands[output++]);
	if (status == PLANCK_WIFI_OK) {
		status = plan_rpmh_level(db, "mx.lvl",
		    &commands[output++]);
	}
	if (status == PLANCK_WIFI_OK) {
		status = plan_rpmh_level(db, "mss.lvl",
		    &commands[output++]);
	}
	if (status != PLANCK_WIFI_OK) {
		return status;
	}
	for (index = 0u;
	    index < sizeof(regulators) / sizeof(regulators[0]);
	    index++) {
		status = plan_rpmh_ldo(db, regulators[index].name,
		    regulators[index].millivolts, commands, &output);
		if (status != PLANCK_WIFI_OK) {
			return status;
		}
	}
	status = plan_rpmh_vrm_clock(db, "rfclka2", commands, &output);
	if (status != PLANCK_WIFI_OK) {
		return status;
	}
	*count = output;
	return PLANCK_WIFI_OK;
}

int
planck_scm_function(uint32_t owner, uint32_t service, uint32_t command,
	uint64_t *function)
{
	if (function == NULL) {
		return PLANCK_WIFI_FORMAT;
	}
	*function = PLANCK_WIFI_SCM_SMC64 |
	    ((uint64_t)(owner & 0x3fu) << 24) |
	    ((uint64_t)(service & 0xffu) << 8) |
	    (command & 0xffu);
	return PLANCK_WIFI_OK;
}

int
planck_scm_result_supported(int64_t status, uint64_t result)
{
	return status == 0 && result != 0u;
}

int
planck_scm_assign_metadata_transition(uint8_t *metadata,
	uint64_t metadata_pa, uint64_t address, uint64_t size,
	const uint32_t *from_vmids, size_t from_count,
	const struct planck_scm_vmperm *owners, size_t owner_count,
	struct planck_scm_call *call)
{
	uint32_t index;
	int status;

	if (metadata == NULL || call == NULL || from_vmids == NULL ||
	    owners == NULL || from_count == 0u || from_count > 8u ||
	    owner_count == 0u || owner_count > 4u ||
	    (metadata_pa & 63u) != 0u || metadata_pa > UINT64_MAX - 511u ||
	    size == 0u || address > UINT64_MAX - size) {
		return PLANCK_WIFI_FORMAT;
	}
	memset(metadata, 0, 512u);
	for (index = 0u; index < from_count; index++) {
		plan_put32(metadata + index * 4u, from_vmids[index]);
	}
	plan_put64(metadata + 64u, address);
	plan_put64(metadata + 72u, size);
	for (index = 0u; index < owner_count; index++) {
		uint8_t *owner = metadata + 128u + index * 24u;

		plan_put32(owner, owners[index].vmid);
		plan_put32(owner + 4u, owners[index].permission);
	}
	plan_put64(metadata + 256u, (uint64_t)from_count * 4u);
	plan_put64(metadata + 264u, metadata_pa + 128u);
	plan_put64(metadata + 272u, (uint64_t)owner_count * 24u);
	plan_put64(metadata + 280u, 0u);
	memset(call, 0, sizeof(*call));
	status = planck_scm_function(PLANCK_WIFI_SCM_OWNER_SIP,
	    PLANCK_WIFI_SCM_SVC_MP, PLANCK_WIFI_SCM_MP_ASSIGN,
	    &call->function);
	if (status != PLANCK_WIFI_OK) {
		return status;
	}
	call->arginfo = 0x1117u;
	call->args[0] = metadata_pa + 64u;
	call->args[1] = 16u;
	call->args[2] = metadata_pa;
	call->args[3] = metadata_pa + 256u;
	return PLANCK_WIFI_OK;
}

int
planck_scm_assign_metadata_owners(uint8_t *metadata,
	uint64_t metadata_pa, uint64_t address, uint64_t size,
	const struct planck_scm_vmperm *owners, size_t owner_count,
	struct planck_scm_call *call)
{
	static const uint32_t source_vmids[2] = {
		PLANCK_WIFI_VMID_HLOS, PLANCK_WIFI_VMID_MSS_MSA
	};

	return planck_scm_assign_metadata_transition(metadata, metadata_pa,
	    address, size, source_vmids,
	    sizeof(source_vmids) / sizeof(source_vmids[0]), owners,
	    owner_count, call);
}

int
planck_scm_assign_metadata(uint8_t *metadata, uint64_t metadata_pa,
	uint64_t address, uint64_t size, uint32_t vmid, uint32_t permission,
	struct planck_scm_call *call)
{
	struct planck_scm_vmperm owner = {
		.vmid = vmid,
		.permission = permission,
	};

	return planck_scm_assign_metadata_owners(metadata, metadata_pa,
	    address, size, &owner, 1u, call);
}

size_t
planck_wifi_glink_build(uint8_t *out, size_t capacity,
	const struct planck_wifi_glink_header *header)
{
	if (out == NULL || header == NULL ||
	    capacity < PLANCK_WIFI_GLINK_HEADER_SIZE) {
		return 0u;
	}
	plan_put16(out, header->command);
	plan_put16(out + 2u, header->parameter1);
	plan_put32(out + 4u, header->parameter2);
	return PLANCK_WIFI_GLINK_HEADER_SIZE;
}

int
planck_wifi_glink_parse(const uint8_t *data, size_t length,
	struct planck_wifi_glink_header *header, const uint8_t **payload,
	size_t *payload_length)
{
	if (data == NULL || header == NULL || payload == NULL ||
	    payload_length == NULL ||
	    length < PLANCK_WIFI_GLINK_HEADER_SIZE) {
		return PLANCK_WIFI_FORMAT;
	}
	header->command = plan_get16(data);
	header->parameter1 = plan_get16(data + 2u);
	header->parameter2 = plan_get32(data + 4u);
	*payload = data + PLANCK_WIFI_GLINK_HEADER_SIZE;
	*payload_length = length - PLANCK_WIFI_GLINK_HEADER_SIZE;
	return PLANCK_WIFI_OK;
}

static int
plan_wifi_board_nested(const uint8_t *data, size_t length,
	const char *board_name, const uint8_t **board,
	uint32_t *board_length)
{
	size_t name_length = strlen(board_name);
	size_t offset = 0u;
	int matched = 0;

	while (offset < length) {
		uint32_t id;
		uint32_t size;
		size_t padded;
		const uint8_t *payload;

		if (!plan_span(length, offset, 8u)) {
			return PLANCK_WIFI_FORMAT;
		}
		id = plan_get32(data + offset);
		size = plan_get32(data + offset + 4u);
		padded = ((size_t)size + 3u) & ~(size_t)3u;
		if (!plan_span(length, offset + 8u, padded)) {
			return PLANCK_WIFI_FORMAT;
		}
		payload = data + offset + 8u;
		if (id == 0u) {
			matched = size == name_length &&
			    memcmp(payload, board_name, name_length) == 0;
		} else if (id == 1u && matched != 0) {
			*board = payload;
			*board_length = size;
			return PLANCK_WIFI_OK;
		}
		offset += 8u + padded;
	}
	return PLANCK_WIFI_ABSENT;
}

int
planck_wifi_board_extract(const uint8_t *data, size_t length,
	const char *board_name, const uint8_t **board,
	uint32_t *board_length)
{
	static const char magic[] = "QCA-ATH10K-BOARD";
	size_t magic_length = sizeof(magic);
	size_t magic_padded = (magic_length + 3u) & ~(size_t)3u;
	size_t offset;

	if (data == NULL || board_name == NULL || board == NULL ||
	    board_length == NULL || length < magic_padded) {
		return PLANCK_WIFI_FORMAT;
	}
	if (memcmp(data, magic, magic_length) != 0) {
		return PLANCK_WIFI_FORMAT;
	}
	*board = NULL;
	*board_length = 0u;
	for (offset = magic_padded; offset < length;) {
		uint32_t id;
		uint32_t size;
		size_t padded;

		if (!plan_span(length, offset, 8u)) {
			return PLANCK_WIFI_FORMAT;
		}
		id = plan_get32(data + offset);
		size = plan_get32(data + offset + 4u);
		padded = ((size_t)size + 3u) & ~(size_t)3u;
		if (!plan_span(length, offset + 8u, padded)) {
			return PLANCK_WIFI_FORMAT;
		}
		if (id == 0u) {
			int status = plan_wifi_board_nested(data + offset + 8u,
			    size, board_name, board, board_length);

			if (status != PLANCK_WIFI_ABSENT) {
				return status;
			}
		}
		offset += 8u + padded;
	}
	return PLANCK_WIFI_ABSENT;
}

size_t
planck_wifi_qrtr_build(uint8_t *out, size_t capacity,
	const struct planck_wifi_qrtr_header *header,
	const uint8_t *payload, size_t payload_length)
{
	size_t padded;
	size_t total;

	if (out == NULL || header == NULL ||
	    (payload == NULL && payload_length != 0u) ||
	    payload_length > UINT32_MAX ||
	    header->size != payload_length ||
	    payload_length > SIZE_MAX - 3u) {
		return 0u;
	}
	padded = (payload_length + 3u) & ~(size_t)3u;
	if (padded > SIZE_MAX - PLANCK_WIFI_QRTR_HEADER_SIZE) {
		return 0u;
	}
	total = PLANCK_WIFI_QRTR_HEADER_SIZE + padded;
	if (total > capacity) {
		return 0u;
	}
	plan_put32(out + 0u, PLANCK_WIFI_QRTR_VERSION);
	plan_put32(out + 4u, header->type);
	plan_put32(out + 8u, header->source_node);
	plan_put32(out + 12u, header->source_port);
	plan_put32(out + 16u, header->confirm_rx);
	plan_put32(out + 20u, header->size);
	plan_put32(out + 24u, header->destination_node);
	plan_put32(out + 28u, header->destination_port);
	if (payload_length != 0u) {
		memcpy(out + PLANCK_WIFI_QRTR_HEADER_SIZE, payload,
		    payload_length);
	}
	if (padded != payload_length) {
		memset(out + PLANCK_WIFI_QRTR_HEADER_SIZE + payload_length,
		    0, padded - payload_length);
	}
	return total;
}

int
planck_wifi_qrtr_parse(const uint8_t *data, size_t length,
	struct planck_wifi_qrtr_header *header, const uint8_t **payload,
	size_t *payload_length)
{
	uint32_t size;
	size_t padded;

	if (data == NULL || header == NULL || payload == NULL ||
	    payload_length == NULL ||
	    length < PLANCK_WIFI_QRTR_HEADER_SIZE ||
	    plan_get32(data) != PLANCK_WIFI_QRTR_VERSION) {
		return PLANCK_WIFI_FORMAT;
	}
	size = plan_get32(data + 20u);
	if (size > UINT32_MAX - 3u) {
		return PLANCK_WIFI_FORMAT;
	}
	padded = ((size_t)size + 3u) & ~(size_t)3u;
	if (padded > SIZE_MAX - PLANCK_WIFI_QRTR_HEADER_SIZE ||
	    length != PLANCK_WIFI_QRTR_HEADER_SIZE + padded) {
		return PLANCK_WIFI_FORMAT;
	}
	header->type = plan_get32(data + 4u);
	if (header->type < PLANCK_WIFI_QRTR_TYPE_DATA ||
	    header->type > PLANCK_WIFI_QRTR_TYPE_DEL_LOOKUP) {
		return PLANCK_WIFI_FORMAT;
	}
	header->source_node = plan_get32(data + 8u);
	header->source_port = plan_get32(data + 12u);
	header->confirm_rx = plan_get32(data + 16u);
	header->size = size;
	header->destination_node = plan_get32(data + 24u);
	header->destination_port = plan_get32(data + 28u);
	*payload = data + PLANCK_WIFI_QRTR_HEADER_SIZE;
	*payload_length = size;
	return PLANCK_WIFI_OK;
}

int
planck_wifi_qrtr_parse_server(const uint8_t *data, size_t length,
	uint32_t *service, uint32_t *version, uint32_t *instance,
	uint32_t *node, uint32_t *port, int *up)
{
	struct planck_wifi_qrtr_header header;
	const uint8_t *payload = NULL;
	size_t payload_length = 0u;
	int status;

	if (service == NULL || version == NULL || instance == NULL ||
	    node == NULL || port == NULL || up == NULL) {
		return PLANCK_WIFI_FORMAT;
	}
	status = planck_wifi_qrtr_parse(data, length, &header, &payload,
	    &payload_length);
	if (status != PLANCK_WIFI_OK) {
		return status;
	}
	if ((header.type != PLANCK_WIFI_QRTR_TYPE_NEW_SERVER &&
	    header.type != PLANCK_WIFI_QRTR_TYPE_DEL_SERVER) ||
	    payload_length != PLANCK_WIFI_QRTR_CTRL_SIZE ||
	    plan_get32(payload) != header.type) {
		return PLANCK_WIFI_FORMAT;
	}
	*service = plan_get32(payload + 4u);
	*version = plan_get32(payload + 8u) & 0xffu;
	*instance = plan_get32(payload + 8u) >> 8;
	*node = plan_get32(payload + 12u);
	*port = plan_get32(payload + 16u);
	*up = header.type == PLANCK_WIFI_QRTR_TYPE_NEW_SERVER;
	return PLANCK_WIFI_OK;
}

void
planck_wifi_qmi_begin(struct planck_wifi_qmi_builder *builder,
	uint8_t *data, size_t capacity, uint8_t type, uint16_t transaction,
	uint16_t message_id)
{
	if (builder == NULL) {
		return;
	}
	builder->data = data;
	builder->capacity = capacity;
	builder->used = 0u;
	builder->error = 1;
	if (data == NULL || capacity < PLANCK_WIFI_QMI_HEADER_SIZE) {
		return;
	}
	data[0] = type;
	plan_put16(data + 1u, transaction);
	plan_put16(data + 3u, message_id);
	plan_put16(data + 5u, 0u);
	builder->used = PLANCK_WIFI_QMI_HEADER_SIZE;
	builder->error = 0;
}

void
planck_wifi_qmi_add_tlv(struct planck_wifi_qmi_builder *builder,
	uint8_t tag, const uint8_t *data, uint16_t length)
{
	size_t total;

	if (builder == NULL || builder->error != 0) {
		return;
	}
	if ((length != 0u && data == NULL) ||
	    builder->used > builder->capacity) {
		builder->error = 1;
		return;
	}
	total = 3u + (size_t)length;
	if (total > builder->capacity - builder->used ||
	    builder->used - PLANCK_WIFI_QMI_HEADER_SIZE + total >
	    UINT16_MAX) {
		builder->error = 1;
		return;
	}
	builder->data[builder->used] = tag;
	plan_put16(builder->data + builder->used + 1u, length);
	if (length != 0u) {
		memcpy(builder->data + builder->used + 3u, data, length);
	}
	builder->used += total;
}

void
planck_wifi_qmi_add_u8(struct planck_wifi_qmi_builder *builder,
	uint8_t tag, uint8_t value)
{
	planck_wifi_qmi_add_tlv(builder, tag, &value, 1u);
}

void
planck_wifi_qmi_add_u16(struct planck_wifi_qmi_builder *builder,
	uint8_t tag, uint16_t value)
{
	uint8_t bytes[2];

	plan_put16(bytes, value);
	planck_wifi_qmi_add_tlv(builder, tag, bytes, sizeof(bytes));
}

void
planck_wifi_qmi_add_u32(struct planck_wifi_qmi_builder *builder,
	uint8_t tag, uint32_t value)
{
	uint8_t bytes[4];

	plan_put32(bytes, value);
	planck_wifi_qmi_add_tlv(builder, tag, bytes, sizeof(bytes));
}

void
planck_wifi_qmi_add_u64(struct planck_wifi_qmi_builder *builder,
	uint8_t tag, uint64_t value)
{
	uint8_t bytes[8];

	plan_put64(bytes, value);
	planck_wifi_qmi_add_tlv(builder, tag, bytes, sizeof(bytes));
}

size_t
planck_wifi_qmi_finish(struct planck_wifi_qmi_builder *builder)
{
	size_t payload;

	if (builder == NULL || builder->error != 0 ||
	    builder->used < PLANCK_WIFI_QMI_HEADER_SIZE ||
	    builder->used - PLANCK_WIFI_QMI_HEADER_SIZE > UINT16_MAX) {
		return 0u;
	}
	payload = builder->used - PLANCK_WIFI_QMI_HEADER_SIZE;
	plan_put16(builder->data + 5u, (uint16_t)payload);
	return builder->used;
}

int
planck_wifi_qmi_parse(const uint8_t *data, size_t length,
	struct planck_wifi_qmi_message *message)
{
	uint32_t offset;
	uint16_t tlv_length;

	if (data == NULL || message == NULL ||
	    length < PLANCK_WIFI_QMI_HEADER_SIZE ||
	    length - PLANCK_WIFI_QMI_HEADER_SIZE > UINT16_MAX) {
		return PLANCK_WIFI_FORMAT;
	}
	if (data[0] != PLANCK_WIFI_QMI_REQUEST &&
	    data[0] != PLANCK_WIFI_QMI_RESPONSE &&
	    data[0] != PLANCK_WIFI_QMI_INDICATION) {
		return PLANCK_WIFI_FORMAT;
	}
	tlv_length = plan_get16(data + 5u);
	if (length - PLANCK_WIFI_QMI_HEADER_SIZE != tlv_length) {
		return PLANCK_WIFI_FORMAT;
	}
	for (offset = 0u; offset < tlv_length;) {
		uint16_t size;

		if (!plan_span(tlv_length, offset, 3u)) {
			return PLANCK_WIFI_FORMAT;
		}
		size = plan_get16(data + PLANCK_WIFI_QMI_HEADER_SIZE +
		    offset + 1u);
		if (!plan_span(tlv_length, offset + 3u, size)) {
			return PLANCK_WIFI_FORMAT;
		}
		offset += 3u + size;
	}
	message->type = data[0];
	message->transaction = plan_get16(data + 1u);
	message->message_id = plan_get16(data + 3u);
	message->length = tlv_length;
	message->tlvs = data + PLANCK_WIFI_QMI_HEADER_SIZE;
	return PLANCK_WIFI_OK;
}

int
planck_wifi_qmi_tlv(const struct planck_wifi_qmi_message *message,
	uint8_t tag, const uint8_t **data, uint16_t *length)
{
	uint32_t offset;
	int found = 0;

	if (message == NULL || data == NULL || length == NULL ||
	    (message->tlvs == NULL && message->length != 0u)) {
		return PLANCK_WIFI_FORMAT;
	}
	for (offset = 0u; offset < message->length;) {
		uint16_t size;

		if (!plan_span(message->length, offset, 3u)) {
			return PLANCK_WIFI_FORMAT;
		}
		size = plan_get16(message->tlvs + offset + 1u);
		if (!plan_span(message->length, offset + 3u, size)) {
			return PLANCK_WIFI_FORMAT;
		}
		if (message->tlvs[offset] == tag) {
			if (found != 0) {
				return PLANCK_WIFI_FORMAT;
			}
			*data = message->tlvs + offset + 3u;
			*length = size;
			found = 1;
		}
		offset += 3u + size;
	}
	return found != 0 ? PLANCK_WIFI_OK : PLANCK_WIFI_ABSENT;
}

int
planck_wifi_qmi_response(const struct planck_wifi_qmi_message *message,
	uint16_t transaction, uint16_t message_id,
	uint16_t *remote_error)
{
	const uint8_t *data = NULL;
	uint16_t length = 0u;
	uint16_t result;
	uint16_t error;
	int status;

	if (message == NULL || remote_error == NULL) {
		return PLANCK_WIFI_FORMAT;
	}
	if (message->type != PLANCK_WIFI_QMI_RESPONSE ||
	    message->transaction != transaction ||
	    message->message_id != message_id) {
		return PLANCK_WIFI_FORMAT;
	}
	status = planck_wifi_qmi_tlv(message, 0x02u, &data, &length);
	if (status != PLANCK_WIFI_OK || length != 4u) {
		return PLANCK_WIFI_FORMAT;
	}
	result = plan_get16(data);
	error = plan_get16(data + 2u);
	if (result > 1u || (result == 0u && error != 0u)) {
		return PLANCK_WIFI_FORMAT;
	}
	*remote_error = error;
	return result != 0u ? PLANCK_WIFI_REMOTE : PLANCK_WIFI_OK;
}

size_t
planck_wifi_wlfw_ind_register(uint8_t *out, size_t capacity,
	uint16_t transaction, uint32_t client_id, int fw_ready_enable,
	int msa_ready_enable, int pin_connect_enable)
{
	struct planck_wifi_qmi_builder builder;

	planck_wifi_qmi_begin(&builder, out, capacity,
	    PLANCK_WIFI_QMI_REQUEST, transaction,
	    PLANCK_WIFI_WLFW_IND_REGISTER_REQ);
	if (fw_ready_enable != 0) {
		planck_wifi_qmi_add_u8(&builder, 0x10u, 1u);
	}
	if (msa_ready_enable != 0) {
		planck_wifi_qmi_add_u8(&builder, 0x13u, 1u);
	}
	if (pin_connect_enable != 0) {
		planck_wifi_qmi_add_u8(&builder, 0x14u, 1u);
	}
	planck_wifi_qmi_add_u32(&builder, 0x15u, client_id);
	return planck_wifi_qmi_finish(&builder);
}

size_t
planck_wifi_wlfw_host_cap(uint8_t *out, size_t capacity,
	uint16_t transaction, uint32_t daemon_support)
{
	struct planck_wifi_qmi_builder builder;

	planck_wifi_qmi_begin(&builder, out, capacity,
	    PLANCK_WIFI_QMI_REQUEST, transaction,
	    PLANCK_WIFI_WLFW_HOST_CAP_REQ);
	planck_wifi_qmi_add_u32(&builder, 0x10u, daemon_support);
	return planck_wifi_qmi_finish(&builder);
}

size_t
planck_wifi_wlfw_msa_info(uint8_t *out, size_t capacity,
	uint16_t transaction, uint64_t base, uint32_t size)
{
	struct planck_wifi_qmi_builder builder;

	if (base != PLANCK_WIFI_MSA_BASE || size != PLANCK_WIFI_MSA_SIZE) {
		return 0u;
	}
	planck_wifi_qmi_begin(&builder, out, capacity,
	    PLANCK_WIFI_QMI_REQUEST, transaction,
	    PLANCK_WIFI_WLFW_MSA_INFO_REQ);
	planck_wifi_qmi_add_u64(&builder, 0x01u, base);
	planck_wifi_qmi_add_u32(&builder, 0x02u, size);
	return planck_wifi_qmi_finish(&builder);
}

size_t
planck_wifi_wlfw_msa_ready(uint8_t *out, size_t capacity,
	uint16_t transaction)
{
	struct planck_wifi_qmi_builder builder;

	planck_wifi_qmi_begin(&builder, out, capacity,
	    PLANCK_WIFI_QMI_REQUEST, transaction,
	    PLANCK_WIFI_WLFW_MSA_READY_REQ);
	return planck_wifi_qmi_finish(&builder);
}

static uint8_t *
plan_wifi_qmi_reserve_tlv(struct planck_wifi_qmi_builder *builder,
	uint8_t tag, size_t payload_length)
{
	size_t total;

	if (builder == NULL || builder->error != 0 ||
	    payload_length > UINT16_MAX ||
	    builder->used > builder->capacity) {
		if (builder != NULL) {
			builder->error = 1;
		}
		return NULL;
	}
	total = 3u + payload_length;
	if (total > builder->capacity - builder->used ||
	    builder->used - PLANCK_WIFI_QMI_HEADER_SIZE + total >
	    UINT16_MAX) {
		builder->error = 1;
		return NULL;
	}
	builder->data[builder->used] = tag;
	plan_put16(builder->data + builder->used + 1u,
	    (uint16_t)payload_length);
	builder->used += total;
	return builder->data + builder->used - payload_length;
}

size_t
planck_wifi_wlfw_bdf_download(uint8_t *out, size_t capacity,
	uint16_t transaction, uint32_t total_size, uint32_t segment_id,
	const uint8_t *data, uint32_t length, int end)
{
	struct planck_wifi_qmi_builder builder;
	uint8_t *payload;
	uint8_t header[2];

	if (length > PLANCK_WIFI_WLFW_MAX_DATA ||
	    (length != 0u && data == NULL) || total_size < length) {
		return 0u;
	}
	planck_wifi_qmi_begin(&builder, out, capacity,
	    PLANCK_WIFI_QMI_REQUEST, transaction,
	    PLANCK_WIFI_WLFW_BDF_DOWNLOAD_REQ);
	planck_wifi_qmi_add_u8(&builder, 0x01u, 1u);
	planck_wifi_qmi_add_u32(&builder, 0x10u, 0u);
	planck_wifi_qmi_add_u32(&builder, 0x11u, total_size);
	planck_wifi_qmi_add_u32(&builder, 0x12u, segment_id);
	payload = plan_wifi_qmi_reserve_tlv(&builder, 0x13u,
	    2u + (size_t)length);
	if (payload != NULL) {
		plan_put16(header, (uint16_t)length);
		memcpy(payload, header, sizeof(header));
		if (length != 0u) {
			memcpy(payload + sizeof(header), data, length);
		}
	}
	planck_wifi_qmi_add_u8(&builder, 0x14u, end != 0 ? 1u : 0u);
	return planck_wifi_qmi_finish(&builder);
}

size_t
planck_wifi_wlfw_wlan_mode(uint8_t *out, size_t capacity,
	uint16_t transaction, uint32_t mode, int have_hw_debug,
	uint8_t hw_debug)
{
	struct planck_wifi_qmi_builder builder;

	planck_wifi_qmi_begin(&builder, out, capacity,
	    PLANCK_WIFI_QMI_REQUEST, transaction,
	    PLANCK_WIFI_WLFW_WLAN_MODE_REQ);
	planck_wifi_qmi_add_u32(&builder, 0x01u, mode);
	if (have_hw_debug != 0) {
		planck_wifi_qmi_add_u8(&builder, 0x10u, hw_debug);
	}
	return planck_wifi_qmi_finish(&builder);
}

static uint8_t *
plan_wifi_qmi_array_tlv(struct planck_wifi_qmi_builder *builder,
	uint8_t tag, size_t count, size_t element_size)
{
	uint8_t *payload;
	size_t payload_length;

	if (count == 0u || count > 0xffu ||
	    element_size > UINT32_MAX / count) {
		if (builder != NULL) {
			builder->error = 1;
		}
		return NULL;
	}
	payload_length = 1u + count * element_size;
	payload = plan_wifi_qmi_reserve_tlv(builder, tag, payload_length);
	if (payload != NULL) {
		payload[0] = (uint8_t)count;
	}
	return payload == NULL ? NULL : payload + 1u;
}

size_t
planck_wifi_wlfw_wlan_cfg(uint8_t *out, size_t capacity,
	uint16_t transaction, const struct planck_wifi_wlan_cfg *config)
{
	struct planck_wifi_qmi_builder builder;
	uint8_t *array;
	size_t index;

	if (config == NULL ||
	    config->target_count > PLANCK_WIFI_WLFW_MAX_CE ||
	    config->service_count > PLANCK_WIFI_WLFW_MAX_SVC ||
	    config->shadow_count > PLANCK_WIFI_WLFW_MAX_SHADOW ||
	    config->shadow_v2_count > PLANCK_WIFI_WLFW_MAX_SHADOW_V2 ||
	    (config->target_count != 0u && config->target == NULL) ||
	    (config->service_count != 0u && config->service == NULL) ||
	    (config->shadow_count != 0u && config->shadow == NULL) ||
	    (config->shadow_v2_count != 0u &&
	    config->shadow_v2 == NULL)) {
		return 0u;
	}
	planck_wifi_qmi_begin(&builder, out, capacity,
	    PLANCK_WIFI_QMI_REQUEST, transaction,
	    PLANCK_WIFI_WLFW_WLAN_CFG_REQ);
	if (config->target_count != 0u) {
		array = plan_wifi_qmi_array_tlv(&builder, 0x11u,
		    config->target_count, 20u);
		if (array != NULL) {
			for (index = 0u; index < config->target_count;
			    index++) {
				uint8_t *entry = array + index * 20u;

				plan_put32(entry, config->target[index].pipe_num);
				plan_put32(entry + 4u,
				    config->target[index].pipe_dir);
				plan_put32(entry + 8u,
				    config->target[index].nentries);
				plan_put32(entry + 12u,
				    config->target[index].nbytes_max);
				plan_put32(entry + 16u,
				    config->target[index].flags);
			}
		}
	}
	if (config->service_count != 0u) {
		array = plan_wifi_qmi_array_tlv(&builder, 0x12u,
		    config->service_count, 12u);
		if (array != NULL) {
			for (index = 0u; index < config->service_count;
			    index++) {
				uint8_t *entry = array + index * 12u;

				plan_put32(entry,
				    config->service[index].service_id);
				plan_put32(entry + 4u,
				    config->service[index].pipe_dir);
				plan_put32(entry + 8u,
				    config->service[index].pipe_num);
			}
		}
	}
	if (config->shadow_count != 0u) {
		array = plan_wifi_qmi_array_tlv(&builder, 0x13u,
		    config->shadow_count, 4u);
		if (array != NULL) {
			for (index = 0u; index < config->shadow_count;
			    index++) {
				uint8_t *entry = array + index * 4u;

				plan_put16(entry, config->shadow[index].id);
				plan_put16(entry + 2u,
				    config->shadow[index].offset);
			}
		}
	}
	if (config->shadow_v2_count != 0u) {
		array = plan_wifi_qmi_array_tlv(&builder, 0x14u,
		    config->shadow_v2_count, 4u);
		if (array != NULL) {
			for (index = 0u; index < config->shadow_v2_count;
			    index++) {
				plan_put32(array + index * 4u,
				    config->shadow_v2[index]);
			}
		}
	}
	return planck_wifi_qmi_finish(&builder);
}

int
planck_wifi_wlfw_parse_cap(const struct planck_wifi_qmi_message *message,
	struct planck_wifi_capability *capability)
{
	const uint8_t *data = NULL;
	uint16_t length = 0u;
	uint16_t remote_error = 0u;
	int status;

	if (message == NULL || capability == NULL) {
		return PLANCK_WIFI_FORMAT;
	}
	memset(capability, 0, sizeof(*capability));
	status = planck_wifi_qmi_response(message, message->transaction,
	    PLANCK_WIFI_WLFW_CAP_REQ, &remote_error);
	if (status != PLANCK_WIFI_OK) {
		return status;
	}
	status = planck_wifi_qmi_tlv(message, 0x10u, &data, &length);
	if (status == PLANCK_WIFI_OK) {
		if (length != 8u) {
			return PLANCK_WIFI_FORMAT;
		}
		capability->chip_info_valid = 1u;
		capability->chip_id = plan_get32(data);
		capability->chip_family = plan_get32(data + 4u);
	} else if (status != PLANCK_WIFI_ABSENT) {
		return status;
	}
	status = planck_wifi_qmi_tlv(message, 0x11u, &data, &length);
	if (status == PLANCK_WIFI_OK) {
		if (length != 4u) {
			return PLANCK_WIFI_FORMAT;
		}
		capability->board_info_valid = 1u;
		capability->board_id = plan_get32(data);
	} else if (status != PLANCK_WIFI_ABSENT) {
		return status;
	}
	status = planck_wifi_qmi_tlv(message, 0x12u, &data, &length);
	if (status == PLANCK_WIFI_OK) {
		if (length != 4u) {
			return PLANCK_WIFI_FORMAT;
		}
		capability->soc_info_valid = 1u;
		capability->soc_id = plan_get32(data);
	} else if (status != PLANCK_WIFI_ABSENT) {
		return status;
	}
	status = planck_wifi_qmi_tlv(message, 0x13u, &data, &length);
	if (status == PLANCK_WIFI_OK) {
		uint8_t string_length;

		if (length < 5u) {
			return PLANCK_WIFI_FORMAT;
		}
		string_length = data[4];
		if (length != 5u + string_length ||
		    string_length >= sizeof(capability->fw_build_timestamp)) {
			return PLANCK_WIFI_FORMAT;
		}
		capability->fw_version_valid = 1u;
		capability->fw_version = plan_get32(data);
		memcpy(capability->fw_build_timestamp, data + 5u,
		    string_length);
		capability->fw_build_timestamp[string_length] = '\0';
	} else if (status != PLANCK_WIFI_ABSENT) {
		return status;
	}
	status = planck_wifi_qmi_tlv(message, 0x14u, &data, &length);
	if (status == PLANCK_WIFI_OK) {
		if (length >= sizeof(capability->fw_build_id)) {
			return PLANCK_WIFI_FORMAT;
		}
		capability->fw_build_id_valid = 1u;
		memcpy(capability->fw_build_id, data, length);
		capability->fw_build_id[length] = '\0';
	} else if (status != PLANCK_WIFI_ABSENT) {
		return status;
	}
	status = planck_wifi_qmi_tlv(message, 0x15u, &data, &length);
	if (status == PLANCK_WIFI_OK) {
		if (length != 1u) {
			return PLANCK_WIFI_FORMAT;
		}
		capability->num_macs_valid = 1u;
		capability->num_macs = data[0];
	} else if (status != PLANCK_WIFI_ABSENT) {
		return status;
	}
	return PLANCK_WIFI_OK;
}

size_t
planck_wifi_wlfw_cal_report(uint8_t *out, size_t capacity,
	uint16_t transaction)
{
	struct planck_wifi_qmi_builder builder;

	planck_wifi_qmi_begin(&builder, out, capacity,
	    PLANCK_WIFI_QMI_REQUEST, transaction,
	    PLANCK_WIFI_WLFW_CAL_REPORT_REQ);
	planck_wifi_qmi_add_u8(&builder, 0x01u, 0u);
	return planck_wifi_qmi_finish(&builder);
}

int
planck_wifi_wlfw_parse_msa_info(
	const struct planck_wifi_qmi_message *message, uint64_t base,
	uint32_t size, struct planck_wifi_wlfw_msa_region *regions,
	size_t capacity, size_t *count)
{
	const uint8_t *data = NULL;
	uint16_t length = 0u;
	uint16_t error = 0u;
	uint64_t limit;
	size_t index;
	int status;

	if (message == NULL || count == NULL ||
	    (capacity != 0u && regions == NULL)) {
		return PLANCK_WIFI_FORMAT;
	}
	*count = 0u;
	status = planck_wifi_qmi_response(message, message->transaction,
	    PLANCK_WIFI_WLFW_MSA_INFO_REQ, &error);
	if (status != PLANCK_WIFI_OK) {
		return status;
	}
	status = planck_wifi_qmi_tlv(message, 0x03u, &data, &length);
	if (status == PLANCK_WIFI_ABSENT) {
		return PLANCK_WIFI_OK;
	}
	if (status != PLANCK_WIFI_OK || length < 1u ||
	    (size_t)data[0] > capacity ||
	    (size_t)length != 1u + (size_t)data[0] * 13u) {
		return PLANCK_WIFI_FORMAT;
	}
	limit = base + size;
	if (limit < base) {
		return PLANCK_WIFI_FORMAT;
	}
	for (index = 0u; index < data[0]; index++) {
		const uint8_t *entry = data + 1u + index * 13u;
		uint64_t address = (uint64_t)plan_get32(entry) |
		    ((uint64_t)plan_get32(entry + 4u) << 32);
		uint32_t region_size = plan_get32(entry + 8u);

		if (address < base || address > limit ||
		    (uint64_t)region_size > size ||
		    (uint64_t)region_size > limit - address) {
			return PLANCK_WIFI_FORMAT;
		}
		regions[index].address = address;
		regions[index].size = region_size;
		regions[index].secure = entry[12];
	}
	*count = data[0];
	return PLANCK_WIFI_OK;
}

int
planck_wifi_glink_init(struct planck_wifi_glink *glink,
	const struct planck_wifi_glink_io *io, uint32_t desc_offset,
	uint32_t tx_offset, uint32_t tx_bytes, uint32_t rx_offset,
	uint32_t rx_bytes)
{
	if (glink == NULL || io == NULL || io->read32 == NULL ||
	    io->write32 == NULL || io->barrier == NULL || io->kick == NULL ||
	    tx_bytes == 0u || rx_bytes == 0u ||
	    (desc_offset & 3u) != 0u || (tx_offset & 3u) != 0u ||
	    (rx_offset & 3u) != 0u || tx_bytes < 64u || rx_bytes < 64u) {
		return PLANCK_WIFI_FORMAT;
	}
	memset(glink, 0, sizeof(*glink));
	glink->io = io;
	glink->desc_offset = desc_offset;
	glink->tx_offset = tx_offset;
	glink->tx_bytes = tx_bytes;
	glink->rx_offset = rx_offset;
	glink->rx_bytes = rx_bytes;
	glink->lcid = PLANCK_WIFI_GLINK_LCID;
	glink->features = PLANCK_WIFI_GLINK_FEATURE_REUSE;
	return PLANCK_WIFI_OK;
}

int
planck_wifi_glink_config_intents(struct planck_wifi_glink *glink,
	uint8_t *const *buffers, const uint32_t *sizes, size_t count)
{
	size_t index;

	if (glink == NULL || glink->io == NULL || buffers == NULL ||
	    sizes == NULL || count == 0u ||
	    count > PLANCK_WIFI_GLINK_MAX_LOCAL_INTENTS ||
	    glink->version_sent != 0u || glink->channel_up != 0u) {
		return PLANCK_WIFI_FORMAT;
	}
	for (index = 0u; index < count; index++) {
		if (buffers[index] == NULL || sizes[index] < 16u) {
			return PLANCK_WIFI_FORMAT;
		}
	}
	for (index = 0u; index < count; index++) {
		glink->local[index].data = buffers[index];
		glink->local[index].size = sizes[index];
		glink->local[index].id = 0u;
		glink->local[index].fill = 0u;
	}
	glink->local_count = count;
	return PLANCK_WIFI_OK;
}

static int
plan_wifi_glink_tx(struct planck_wifi_glink *glink,
	const uint8_t *header, uint32_t header_length,
	const uint8_t *data, uint32_t data_length)
{
	const struct planck_wifi_glink_io *io;
	uint32_t total;
	uint32_t head;
	uint32_t tail;
	uint32_t available;
	uint32_t offset;

	if (glink == NULL || glink->io == NULL ||
	    (header == NULL && header_length != 0u) ||
	    (data == NULL && data_length != 0u)) {
		return PLANCK_WIFI_FORMAT;
	}
	if (glink->failed != 0u) {
		return PLANCK_WIFI_IO;
	}
	if (header_length > UINT32_MAX - data_length ||
	    header_length + data_length > UINT32_MAX - 7u) {
		return PLANCK_WIFI_BOUNDS;
	}
	total = (header_length + data_length + 7u) & ~7u;
	if (total == 0u || total > glink->tx_bytes / 2u) {
		return PLANCK_WIFI_BOUNDS;
	}
	io = glink->io;
	io->barrier(io->context);
	head = io->read32(io->context, glink->desc_offset + 4u);
	tail = io->read32(io->context, glink->desc_offset);
	if (head >= glink->tx_bytes || tail >= glink->tx_bytes) {
		glink->failed = 1u;
		return PLANCK_WIFI_FORMAT;
	}
	available = tail <= head ?
	    glink->tx_bytes - head + tail : tail - head;
	if (available < 16u || available - 16u < total) {
		return PLANCK_WIFI_AGAIN;
	}
	for (offset = 0u; offset < total; offset += 4u) {
		uint8_t bytes[4];
		uint32_t lane;
		uint32_t word;

		for (lane = 0u; lane < 4u; lane++) {
			uint32_t at = offset + lane;

			if (at < header_length) {
				bytes[lane] = header[at];
			} else if (at - header_length < data_length) {
				bytes[lane] = data[at - header_length];
			} else {
				bytes[lane] = 0u;
			}
		}
		word = plan_get32(bytes);
		io->write32(io->context, glink->tx_offset + head, word);
		head += 4u;
		if (head >= glink->tx_bytes) {
			head = 0u;
		}
	}
	io->barrier(io->context);
	io->write32(io->context, glink->desc_offset + 4u, head);
	io->barrier(io->context);
	io->kick(io->context);
	glink->tx_kicks++;
	glink->tx_messages++;
	return PLANCK_WIFI_OK;
}

static int
plan_wifi_glink_command(struct planck_wifi_glink *glink, uint16_t command,
	uint16_t parameter1, uint32_t parameter2)
{
	uint8_t header[8];

	plan_put16(header, command);
	plan_put16(header + 2u, parameter1);
	plan_put32(header + 4u, parameter2);
	return plan_wifi_glink_tx(glink, header, sizeof(header), NULL, 0u);
}

static int
plan_wifi_glink_control_tx(struct planck_wifi_glink *glink,
	const uint8_t *frame, uint32_t length)
{
	int status;

	if (glink == NULL || frame == NULL ||
	    length > PLANCK_WIFI_GLINK_PENDING_BYTES) {
		return PLANCK_WIFI_FORMAT;
	}
	if (glink->pending_count == 0u) {
		status = plan_wifi_glink_tx(glink, frame, length, NULL, 0u);
		if (status != PLANCK_WIFI_AGAIN) {
			return status;
		}
	}
	if (glink->pending_count >= PLANCK_WIFI_GLINK_MAX_PENDING) {
		return PLANCK_WIFI_BOUNDS;
	}
	memcpy(glink->pending[glink->pending_count].frame, frame, length);
	glink->pending[glink->pending_count].length = length;
	glink->pending_count++;
	return PLANCK_WIFI_OK;
}

static int
plan_wifi_glink_flush_pending(struct planck_wifi_glink *glink)
{
	while (glink->pending_count > 0u) {
		struct planck_wifi_glink_pending *pending =
		    &glink->pending[0];
		int status = plan_wifi_glink_tx(glink, pending->frame,
		    pending->length, NULL, 0u);

		if (status != PLANCK_WIFI_OK) {
			return status;
		}
		glink->pending_count--;
		if (glink->pending_count > 0u) {
			memmove(&glink->pending[0], &glink->pending[1],
			    glink->pending_count *
			    sizeof(glink->pending[0]));
		}
	}
	return PLANCK_WIFI_OK;
}

static int
plan_wifi_glink_control_command(struct planck_wifi_glink *glink,
	uint16_t command, uint16_t parameter1, uint32_t parameter2)
{
	uint8_t header[8];

	plan_put16(header, command);
	plan_put16(header + 2u, parameter1);
	plan_put32(header + 4u, parameter2);
	return plan_wifi_glink_control_tx(glink, header, sizeof(header));
}

static int
plan_wifi_glink_intent(struct planck_wifi_glink *glink,
	struct planck_wifi_glink_local_intent *intent)
{
	uint8_t header[16];

	plan_put16(header, PLANCK_WIFI_GLINK_CMD_INTENT);
	plan_put16(header + 2u, glink->lcid);
	plan_put32(header + 4u, 1u);
	plan_put32(header + 8u, intent->size);
	plan_put32(header + 12u, intent->id);
	return plan_wifi_glink_control_tx(glink, header, sizeof(header));
}

static int
plan_wifi_glink_open(struct planck_wifi_glink *glink, const char *name)
{
	size_t name_length;
	uint8_t header[32];
	size_t index;

	if (name == NULL) {
		return PLANCK_WIFI_FORMAT;
	}
	name_length = strlen(name) + 1u;
	if (name_length > 24u) {
		return PLANCK_WIFI_BOUNDS;
	}
	memset(header, 0, sizeof(header));
	plan_put16(header, PLANCK_WIFI_GLINK_CMD_OPEN);
	plan_put16(header + 2u, glink->lcid);
	plan_put32(header + 4u, (uint32_t)name_length);
	for (index = 0u; index < name_length; index++) {
		header[8u + index] = (uint8_t)name[index];
	}
	return plan_wifi_glink_control_tx(glink, header,
	    (uint32_t)(8u + ((name_length + 7u) & ~(size_t)7u)));
}

int
planck_wifi_glink_start(struct planck_wifi_glink *glink)
{
	const struct planck_wifi_glink_io *io;
	size_t index;
	int status;

	if (glink == NULL || glink->io == NULL) {
		return PLANCK_WIFI_FORMAT;
	}
	io = glink->io;
	glink->rcid = 0u;
	glink->next_local_id = 0u;
	glink->version_sent = 0u;
	glink->remote_version_seen = 0u;
	glink->version_acked = 0u;
	glink->remote_open_seen = 0u;
	glink->local_open_sent = 0u;
	glink->open_ack_received = 0u;
	glink->channel_up = 0u;
	glink->failed = 0u;
	glink->features = PLANCK_WIFI_GLINK_FEATURE_REUSE;
	glink->lcid = PLANCK_WIFI_GLINK_LCID;
	glink->rx_messages = 0u;
	glink->tx_messages = 0u;
	glink->rx_data_bytes = 0u;
	glink->rx_errors = 0u;
	glink->tx_kicks = 0u;
	glink->last_command = 0u;
	glink->pending_count = 0u;
	memset(glink->pending, 0, sizeof(glink->pending));
	memset(glink->remote, 0, sizeof(glink->remote));
	for (index = 0u; index < glink->local_count; index++) {
		glink->local[index].id = 0u;
		glink->local[index].fill = 0u;
	}
	io->barrier(io->context);
	io->write32(io->context, glink->desc_offset + 8u, 0u);
	io->write32(io->context, glink->desc_offset + 4u, 0u);
	status = plan_wifi_glink_control_command(glink,
	    PLANCK_WIFI_GLINK_CMD_VERSION, 1u, glink->features);
	if (status == PLANCK_WIFI_OK) {
		glink->version_sent = 1u;
	}
	return status;
}

int
planck_wifi_glink_request_intent(struct planck_wifi_glink *glink,
	uint32_t size)
{
	if (glink == NULL || size == 0u) {
		return PLANCK_WIFI_FORMAT;
	}
	if (glink->failed != 0u) {
		return PLANCK_WIFI_IO;
	}
	if (glink->channel_up == 0u) {
		return PLANCK_WIFI_AGAIN;
	}
	return plan_wifi_glink_command(glink,
	    PLANCK_WIFI_GLINK_CMD_RX_INTENT_REQ, glink->lcid, size);
}

int
planck_wifi_glink_send(struct planck_wifi_glink *glink,
	const uint8_t *data, size_t length)
{
	uint8_t header[16];
	size_t index;

	if (glink == NULL || data == NULL || length == 0u) {
		return PLANCK_WIFI_FORMAT;
	}
	if (glink->failed != 0u) {
		return PLANCK_WIFI_IO;
	}
	if (glink->channel_up == 0u || glink->pending_count != 0u) {
		return PLANCK_WIFI_AGAIN;
	}
	if (length > UINT32_MAX) {
		return PLANCK_WIFI_BOUNDS;
	}
	for (index = 0u; index < PLANCK_WIFI_GLINK_MAX_REMOTE_INTENTS;
	    index++) {
		struct planck_wifi_glink_remote_intent *remote =
		    &glink->remote[index];
		int status;

		if (remote->valid == 0u || remote->busy != 0u ||
		    remote->size < length) {
			continue;
		}
		remote->busy = 1u;
		plan_put16(header, PLANCK_WIFI_GLINK_CMD_TX_DATA);
		plan_put16(header + 2u, glink->lcid);
		plan_put32(header + 4u, remote->id);
		plan_put32(header + 8u, (uint32_t)length);
		plan_put32(header + 12u, 0u);
		status = plan_wifi_glink_tx(glink, header, sizeof(header),
		    data, (uint32_t)length);
		if (status != PLANCK_WIFI_OK) {
			remote->busy = 0u;
		}
		return status;
	}
	return PLANCK_WIFI_AGAIN;
}

static int
plan_wifi_glink_rx_peek(struct planck_wifi_glink *glink, uint32_t offset,
	uint8_t *destination, uint32_t bytes)
{
	const struct planck_wifi_glink_io *io;
	uint32_t tail;
	uint32_t position;
	uint32_t index;

	if (glink == NULL || glink->io == NULL ||
	    (destination == NULL && bytes != 0u)) {
		return PLANCK_WIFI_FORMAT;
	}
	io = glink->io;
	io->barrier(io->context);
	tail = io->read32(io->context, glink->desc_offset + 8u);
	if (tail >= glink->rx_bytes ||
	    offset >= glink->rx_bytes || bytes > glink->rx_bytes) {
		return PLANCK_WIFI_BOUNDS;
	}
	position = tail + offset;
	if (position >= glink->rx_bytes) {
		position -= glink->rx_bytes;
	}
	for (index = 0u; index < bytes; index++) {
		uint32_t at = position & ~3u;
		uint32_t word = io->read32(io->context,
		    glink->rx_offset + at);

		destination[index] =
		    (uint8_t)(word >> (8u * (position & 3u)));
		position++;
		if (position == glink->rx_bytes) {
			position = 0u;
		}
	}
	return PLANCK_WIFI_OK;
}

static int
plan_wifi_glink_rx_advance(struct planck_wifi_glink *glink, uint32_t count)
{
	const struct planck_wifi_glink_io *io;
	uint32_t tail;

	if (glink == NULL || glink->io == NULL || count > glink->rx_bytes) {
		return PLANCK_WIFI_BOUNDS;
	}
	io = glink->io;
	tail = io->read32(io->context, glink->desc_offset + 8u);
	if (tail >= glink->rx_bytes) {
		return PLANCK_WIFI_FORMAT;
	}
	tail += count;
	if (tail >= glink->rx_bytes) {
		tail -= glink->rx_bytes;
	}
	io->barrier(io->context);
	io->write32(io->context, glink->desc_offset + 8u, tail);
	return PLANCK_WIFI_OK;
}

#define PLAN_WIFI_GLINK_POLL_MAX 64u

int
planck_wifi_glink_poll(struct planck_wifi_glink *glink)
{
	const struct planck_wifi_glink_io *io;
	uint32_t processed;
	int pending_status;

	if (glink == NULL || glink->io == NULL) {
		return PLANCK_WIFI_FORMAT;
	}
	if (glink->failed != 0u) {
		return PLANCK_WIFI_IO;
	}
	io = glink->io;
	pending_status = plan_wifi_glink_flush_pending(glink);
	if (pending_status != PLANCK_WIFI_OK) {
		return pending_status;
	}
	for (processed = 0u; processed < PLAN_WIFI_GLINK_POLL_MAX;
	    processed++) {
		uint8_t header[8];
		uint32_t head;
		uint32_t tail;
		uint32_t available;
		uint16_t command;
		uint16_t parameter1;
		uint32_t parameter2;

		io->barrier(io->context);
		head = io->read32(io->context, glink->desc_offset + 12u);
		tail = io->read32(io->context, glink->desc_offset + 8u);
		if (head >= glink->rx_bytes || tail >= glink->rx_bytes) {
			glink->rx_errors++;
			glink->failed = 1u;
			return PLANCK_WIFI_FORMAT;
		}
		available = head >= tail ? head - tail :
		    glink->rx_bytes - tail + head;
		if (available < 8u) {
			return PLANCK_WIFI_OK;
		}
		if (plan_wifi_glink_rx_peek(glink, 0u, header, 8u) !=
		    PLANCK_WIFI_OK) {
			glink->rx_errors++;
			glink->failed = 1u;
			return PLANCK_WIFI_FORMAT;
		}
		command = plan_get16(header);
		parameter1 = plan_get16(header + 2u);
		parameter2 = plan_get32(header + 4u);
		glink->last_command = command;
		if (command == PLANCK_WIFI_GLINK_CMD_VERSION ||
		    command == PLANCK_WIFI_GLINK_CMD_VERSION_ACK) {
			uint32_t features = glink->features & parameter2;
			int status = plan_wifi_glink_rx_advance(glink, 8u);

			if (status != PLANCK_WIFI_OK) {
				return status;
			}
			if (command == PLANCK_WIFI_GLINK_CMD_VERSION) {
				glink->remote_version_seen = 1u;
				glink->features = features;
				status = plan_wifi_glink_control_command(
				    glink,
				    PLANCK_WIFI_GLINK_CMD_VERSION_ACK, 1u,
				    features);
			} else {
				glink->version_acked = 1u;
				status = PLANCK_WIFI_OK;
				if (features != glink->features) {
					glink->features = features;
					status =
					    plan_wifi_glink_control_command(
					    glink,
					    PLANCK_WIFI_GLINK_CMD_VERSION,
					    1u, features);
				}
			}
			if (status != PLANCK_WIFI_OK) {
				return status;
			}
		} else if (command == PLANCK_WIFI_GLINK_CMD_OPEN) {
			uint32_t name_length = parameter2 & 0xffffu;
			uint32_t extra;
			uint8_t name[33];
			uint32_t copy;
			int status;

			if (name_length > 1024u) {
				glink->rx_errors++;
				glink->failed = 1u;
				return PLANCK_WIFI_FORMAT;
			}
			extra = (name_length + 7u) & ~7u;
			if (extra > glink->rx_bytes - 8u) {
				glink->rx_errors++;
				glink->failed = 1u;
				return PLANCK_WIFI_FORMAT;
			}
			if (available < 8u + extra) {
				return PLANCK_WIFI_OK;
			}
			memset(name, 0, sizeof(name));
			copy = name_length < 32u ? name_length : 32u;
			if (copy != 0u &&
			    plan_wifi_glink_rx_peek(glink, 8u, name, copy) !=
			    PLANCK_WIFI_OK) {
				return PLANCK_WIFI_FORMAT;
			}
			status = plan_wifi_glink_rx_advance(glink,
			    8u + extra);
			if (status != PLANCK_WIFI_OK) {
				return status;
			}
			if ((name_length == 7u || name_length == 6u) &&
			    memcmp(name, "IPCRTR", 6u) == 0 &&
			    glink->remote_open_seen == 0u &&
			    parameter1 != 0u) {
				uint8_t ack[8];

				glink->rcid = parameter1;
				glink->remote_open_seen = 1u;
				plan_put16(ack,
				    PLANCK_WIFI_GLINK_CMD_OPEN_ACK);
				plan_put16(ack + 2u, parameter1);
				plan_put32(ack + 4u, 0u);
				status = plan_wifi_glink_control_tx(glink,
				    ack, sizeof(ack));
				if (status != PLANCK_WIFI_OK) {
					return status;
				}
				status = plan_wifi_glink_open(glink,
				    "IPCRTR");
				if (status != PLANCK_WIFI_OK) {
					return status;
				}
				glink->local_open_sent = 1u;
			}
		} else if (command == PLANCK_WIFI_GLINK_CMD_OPEN_ACK) {
			int status = plan_wifi_glink_rx_advance(glink, 8u);

			if (status != PLANCK_WIFI_OK) {
				return status;
			}
			if (parameter1 == glink->lcid &&
			    glink->open_ack_received == 0u) {
				size_t advertise = glink->local_count;
				size_t index;

				glink->open_ack_received = 1u;
				glink->channel_up = 1u;
				if (glink->reserved < advertise) {
					advertise -= glink->reserved;
				}
				for (index = 0u; index < advertise;
				    index++) {
					if (glink->local[index].data == NULL ||
					    glink->local[index].size < 16u) {
						continue;
					}
					glink->local[index].id =
					    ++glink->next_local_id;
					glink->local[index].fill = 0u;
					status = plan_wifi_glink_intent(
					    glink,
					    &glink->local[index]);
					if (status != PLANCK_WIFI_OK) {
						return status;
					}
				}
			}
		} else if (command == PLANCK_WIFI_GLINK_CMD_CLOSE) {
			uint8_t ack[8];
			int status = plan_wifi_glink_rx_advance(glink, 8u);

			if (status != PLANCK_WIFI_OK) {
				return status;
			}
			if (glink->rcid == 0u ||
			    parameter1 != glink->rcid) {
				glink->rx_errors++;
				continue;
			}
			plan_put16(ack, PLANCK_WIFI_GLINK_CMD_CLOSE_ACK);
			plan_put16(ack + 2u, parameter1);
			plan_put32(ack + 4u, 0u);
			status = plan_wifi_glink_control_tx(glink, ack,
			    sizeof(ack));
			if (status != PLANCK_WIFI_OK) {
				return status;
			}
			glink->channel_up = 0u;
		} else if (command == PLANCK_WIFI_GLINK_CMD_CLOSE_ACK ||
		    command == PLANCK_WIFI_GLINK_CMD_SIGNALS ||
		    command == PLANCK_WIFI_GLINK_CMD_RX_INTENT_ACK) {
			int status = plan_wifi_glink_rx_advance(glink, 8u);
			uint16_t expected =
			    command == PLANCK_WIFI_GLINK_CMD_CLOSE_ACK ?
			    glink->lcid : glink->rcid;

			if (status != PLANCK_WIFI_OK) {
				return status;
			}
			if ((command != PLANCK_WIFI_GLINK_CMD_CLOSE_ACK &&
			    glink->rcid == 0u) ||
			    parameter1 != expected) {
				glink->rx_errors++;
			} else if (command ==
			    PLANCK_WIFI_GLINK_CMD_CLOSE_ACK) {
				glink->channel_up = 0u;
			}
		} else if (command == PLANCK_WIFI_GLINK_CMD_INTENT) {
			uint32_t count = parameter2;
			uint32_t length;
			uint32_t padded;
			uint32_t index;
			int status;

			if (count > (glink->rx_bytes - 8u) / 8u) {
				glink->rx_errors++;
				glink->failed = 1u;
				return PLANCK_WIFI_FORMAT;
			}
			length = 8u + 8u * count;
			padded = (length + 7u) & ~7u;
			if (available < padded) {
				return PLANCK_WIFI_OK;
			}
			if (glink->rcid == 0u ||
			    parameter1 != glink->rcid) {
				glink->rx_errors++;
				status = plan_wifi_glink_rx_advance(glink,
				    padded);
				if (status != PLANCK_WIFI_OK) {
					return status;
				}
				continue;
			}
			for (index = 0u; index < count; index++) {
				uint8_t pair[8];
				uint32_t size;
				uint32_t id;
				size_t slot;

				if (plan_wifi_glink_rx_peek(glink,
				    8u + 8u * index, pair, 8u) !=
				    PLANCK_WIFI_OK) {
					return PLANCK_WIFI_FORMAT;
				}
				size = plan_get32(pair);
				id = plan_get32(pair + 4u);
				for (slot = 0u;
				    slot < PLANCK_WIFI_GLINK_MAX_REMOTE_INTENTS;
				    slot++) {
					if (glink->remote[slot].valid != 0u) {
						continue;
					}
					glink->remote[slot].valid = 1u;
					glink->remote[slot].busy = 0u;
					glink->remote[slot].size = size;
					glink->remote[slot].id = id;
					break;
				}
				if (slot ==
				    PLANCK_WIFI_GLINK_MAX_REMOTE_INTENTS) {
					size_t replace =
					    PLANCK_WIFI_GLINK_MAX_REMOTE_INTENTS;

					for (slot = 0u; slot <
					    PLANCK_WIFI_GLINK_MAX_REMOTE_INTENTS;
					    slot++) {
						if (glink->remote[slot].busy != 0u ||
						    glink->remote[slot].size >=
						    size) {
							continue;
						}
						if (replace ==
						    PLANCK_WIFI_GLINK_MAX_REMOTE_INTENTS ||
						    glink->remote[slot].size <
						    glink->remote[replace].size) {
							replace = slot;
						}
					}
					if (replace !=
					    PLANCK_WIFI_GLINK_MAX_REMOTE_INTENTS) {
						glink->remote[replace].valid =
						    1u;
						glink->remote[replace].busy =
						    0u;
						glink->remote[replace].size =
						    size;
						glink->remote[replace].id = id;
					} else {
						glink->rx_errors++;
					}
				}
			}
			status = plan_wifi_glink_rx_advance(glink, padded);
			if (status != PLANCK_WIFI_OK) {
				return status;
			}
		} else if (command == PLANCK_WIFI_GLINK_CMD_RX_DONE ||
		    command == PLANCK_WIFI_GLINK_CMD_RX_DONE_REUSE) {
			size_t index;
			int status = plan_wifi_glink_rx_advance(glink, 8u);

			if (status != PLANCK_WIFI_OK) {
				return status;
			}
			if (glink->rcid == 0u ||
			    parameter1 != glink->rcid) {
				glink->rx_errors++;
				continue;
			}
			for (index = 0u;
			    index < PLANCK_WIFI_GLINK_MAX_REMOTE_INTENTS;
			    index++) {
				if (glink->remote[index].valid == 0u ||
				    glink->remote[index].id != parameter2) {
					continue;
				}
				glink->remote[index].busy = 0u;
				if (command == PLANCK_WIFI_GLINK_CMD_RX_DONE) {
					glink->remote[index].valid = 0u;
				}
			}
		} else if (command == PLANCK_WIFI_GLINK_CMD_RX_INTENT_REQ) {
			uint32_t need = parameter2 < 1024u ?
			    1024u : parameter2;
			size_t index;
			int granted = 0;
			int status = plan_wifi_glink_rx_advance(glink, 8u);

			if (status != PLANCK_WIFI_OK) {
				return status;
			}
			if (glink->rcid == 0u ||
			    parameter1 != glink->rcid) {
				glink->rx_errors++;
				continue;
			}
			for (index = 0u; index < glink->local_count;
			    index++) {
				if (glink->local[index].id != 0u ||
				    glink->local[index].data == NULL ||
				    glink->local[index].size < need) {
					continue;
				}
				glink->local[index].fill = 0u;
				glink->local[index].id =
				    ++glink->next_local_id;
				status = plan_wifi_glink_intent(glink,
				    &glink->local[index]);
				if (status != PLANCK_WIFI_OK) {
					return status;
				}
				granted = 1;
				break;
			}
			status = plan_wifi_glink_control_command(glink,
			    PLANCK_WIFI_GLINK_CMD_RX_INTENT_ACK,
			    glink->lcid, (uint32_t)granted);
			if (status != PLANCK_WIFI_OK) {
				return status;
			}
		} else if (command == PLANCK_WIFI_GLINK_CMD_TX_DATA ||
		    command == PLANCK_WIFI_GLINK_CMD_TX_DATA_CONT) {
			uint8_t sizes[8];
			uint32_t chunk;
			uint32_t left;
			uint32_t padded;
			int slot = -1;
			size_t index;
			int status;

			if (available < 16u) {
				return PLANCK_WIFI_OK;
			}
			if (plan_wifi_glink_rx_peek(glink, 8u, sizes, 8u) !=
			    PLANCK_WIFI_OK) {
				return PLANCK_WIFI_FORMAT;
			}
			chunk = plan_get32(sizes);
			left = plan_get32(sizes + 4u);
			if (chunk > glink->rx_bytes - 16u) {
				glink->rx_errors++;
				glink->failed = 1u;
				return PLANCK_WIFI_FORMAT;
			}
			padded = (16u + chunk + 7u) & ~7u;
			if (available < padded) {
				return PLANCK_WIFI_OK;
			}
			if (glink->rcid == 0u ||
			    parameter1 != glink->rcid) {
				glink->rx_errors++;
				status = plan_wifi_glink_rx_advance(glink,
				    padded);
				if (status != PLANCK_WIFI_OK) {
					return status;
				}
				continue;
			}
			for (index = 0u; index < glink->local_count;
			    index++) {
				if (glink->local[index].id == parameter2) {
					slot = (int)index;
					break;
				}
			}
			if (slot < 0 ||
			    glink->local[slot].fill >
			    glink->local[slot].size ||
			    chunk > glink->local[slot].size -
			    glink->local[slot].fill) {
				glink->rx_errors++;
				status = plan_wifi_glink_rx_advance(glink,
				    padded);
				if (status != PLANCK_WIFI_OK) {
					return status;
				}
				continue;
			}
			if (chunk != 0u &&
			    plan_wifi_glink_rx_peek(glink, 16u,
			    glink->local[slot].data +
			    glink->local[slot].fill, chunk) !=
			    PLANCK_WIFI_OK) {
				return PLANCK_WIFI_FORMAT;
			}
			glink->local[slot].fill += chunk;
			status = plan_wifi_glink_rx_advance(glink, padded);
			if (status != PLANCK_WIFI_OK) {
				return status;
			}
			if (left == 0u) {
				uint8_t *buffer = glink->local[slot].data;
				uint32_t length = glink->local[slot].fill;

				glink->local[slot].fill = 0u;
				glink->rx_data_bytes += length;
				glink->rx_messages++;
				if (glink->data_callback != NULL) {
					glink->data_callback(
					    glink->data_context, buffer,
					    length);
				}
				if ((glink->features &
				    PLANCK_WIFI_GLINK_FEATURE_REUSE) != 0u) {
					status =
					    plan_wifi_glink_control_command(
					    glink,
					    PLANCK_WIFI_GLINK_CMD_RX_DONE_REUSE,
					    glink->lcid, parameter2);
				} else {
					status =
					    plan_wifi_glink_control_command(
					    glink,
					    PLANCK_WIFI_GLINK_CMD_RX_DONE,
					    glink->lcid, parameter2);
					if (status == PLANCK_WIFI_OK) {
						glink->local[slot].id =
						    ++glink->next_local_id;
						glink->local[slot].fill = 0u;
						status = plan_wifi_glink_intent(
						    glink,
						    &glink->local[slot]);
					}
				}
				if (status != PLANCK_WIFI_OK) {
					return status;
				}
			}
		} else if (command == PLANCK_WIFI_GLINK_CMD_READ_NOTIF) {
			int status = plan_wifi_glink_rx_advance(glink, 8u);

			if (status != PLANCK_WIFI_OK) {
				return status;
			}
			io->barrier(io->context);
			io->kick(io->context);
		} else {
			glink->rx_errors++;
			glink->failed = 1u;
			return PLANCK_WIFI_UNSUPPORTED;
		}
		if (glink->pending_count != 0u) {
			pending_status = plan_wifi_glink_flush_pending(glink);
			if (pending_status != PLANCK_WIFI_OK) {
				return pending_status;
			}
		}
	}
	return PLANCK_WIFI_OK;
}

void
planck_wifi_rmtfs_init(struct planck_wifi_rmtfs *rmtfs, uint8_t *shared,
	uint64_t shared_pa, uint32_t shared_size)
{
	if (rmtfs == NULL) {
		return;
	}
	memset(rmtfs, 0, sizeof(*rmtfs));
	rmtfs->shared = shared;
	rmtfs->shared_pa = shared_pa;
	rmtfs->shared_size = shared_size;
}

int
planck_wifi_rmtfs_add_file(struct planck_wifi_rmtfs *rmtfs,
	const char *path, uint8_t *data, uint32_t bytes)
{
	size_t length;
	size_t index;

	if (rmtfs == NULL || path == NULL || data == NULL || bytes == 0u ||
	    rmtfs->file_count >= PLANCK_WIFI_RMTFS_MAX_FILES ||
	    rmtfs->shared == NULL ||
	    rmtfs->shared_size < PLANCK_WIFI_RMTFS_SECTOR_BYTES) {
		return PLANCK_WIFI_FORMAT;
	}
	length = strlen(path);
	if (length == 0u || length >= sizeof(rmtfs->files[0].path)) {
		return PLANCK_WIFI_BOUNDS;
	}
	for (index = 0u; index < rmtfs->file_count; index++) {
		if (strlen(rmtfs->files[index].path) == length &&
		    memcmp(rmtfs->files[index].path, path, length) == 0) {
			return PLANCK_WIFI_MISMATCH;
		}
	}
	memset(&rmtfs->files[rmtfs->file_count], 0,
	    sizeof(rmtfs->files[rmtfs->file_count]));
	memcpy(rmtfs->files[rmtfs->file_count].path, path, length);
	rmtfs->files[rmtfs->file_count].data = data;
	rmtfs->files[rmtfs->file_count].bytes = bytes;
	rmtfs->file_count++;
	return PLANCK_WIFI_OK;
}

int
planck_wifi_rmtfs_add_reader(struct planck_wifi_rmtfs *rmtfs,
	const char *path, uint32_t bytes,
	int (*read_sector)(void *context, uint32_t sector, uint8_t *buffer),
	void *read_context)
{
	size_t length;
	size_t index;

	if (rmtfs == NULL || path == NULL || bytes == 0u ||
	    read_sector == NULL ||
	    rmtfs->file_count >= PLANCK_WIFI_RMTFS_MAX_FILES ||
	    rmtfs->shared == NULL ||
	    rmtfs->shared_size < PLANCK_WIFI_RMTFS_SECTOR_BYTES) {
		return PLANCK_WIFI_FORMAT;
	}
	length = strlen(path);
	if (length == 0u || length >= sizeof(rmtfs->files[0].path)) {
		return PLANCK_WIFI_BOUNDS;
	}
	for (index = 0u; index < rmtfs->file_count; index++) {
		if (strlen(rmtfs->files[index].path) == length &&
		    memcmp(rmtfs->files[index].path, path, length) == 0) {
			return PLANCK_WIFI_MISMATCH;
		}
	}
	memset(&rmtfs->files[rmtfs->file_count], 0,
	    sizeof(rmtfs->files[rmtfs->file_count]));
	memcpy(rmtfs->files[rmtfs->file_count].path, path, length);
	rmtfs->files[rmtfs->file_count].bytes = bytes;
	rmtfs->files[rmtfs->file_count].read_sector = read_sector;
	rmtfs->files[rmtfs->file_count].read_context = read_context;
	rmtfs->file_count++;
	return PLANCK_WIFI_OK;
}

static size_t
plan_wifi_rmtfs_add_result(struct planck_wifi_qmi_builder *builder,
	uint16_t result, uint16_t error)
{
	uint8_t value[4];

	plan_put16(value, result);
	plan_put16(value + 2u, error);
	planck_wifi_qmi_add_tlv(builder, 0x02u, value, sizeof(value));
	return planck_wifi_qmi_finish(builder);
}

int
planck_wifi_rmtfs_handle(struct planck_wifi_rmtfs *rmtfs,
	const uint8_t *request, size_t length, uint8_t *response,
	size_t capacity, size_t *response_length)
{
	struct planck_wifi_qmi_message message;
	struct planck_wifi_qmi_builder builder;
	const uint8_t *value = NULL;
	uint16_t value_length = 0u;
	uint16_t result = 0u;
	uint16_t error = 0u;
	uint32_t caller = 0u;
	int known = 1;
	int status;

	if (rmtfs == NULL || response_length == NULL) {
		return PLANCK_WIFI_FORMAT;
	}
	*response_length = 0u;
	status = planck_wifi_qmi_parse(request, length, &message);
	if (status != PLANCK_WIFI_OK ||
	    message.type != PLANCK_WIFI_QMI_REQUEST) {
		return PLANCK_WIFI_FORMAT;
	}
	rmtfs->requests++;
	rmtfs->last_message_id = message.message_id;
	rmtfs->last_result = 0u;
	rmtfs->last_error = 0u;
	rmtfs->last_caller = 0u;
	rmtfs->last_direction = 0u;
	rmtfs->last_entries = 0u;
	rmtfs->last_first_sector = 0u;
	rmtfs->last_first_count = 0u;
	rmtfs->last_first_phys = 0u;
	switch (message.message_id) {
	case PLANCK_WIFI_RMTFS_CMD_OPEN:
		if (planck_wifi_qmi_tlv(&message, 0x01u, &value,
		    &value_length) != PLANCK_WIFI_OK) {
			result = 1u;
			error = 1u;
			break;
		}
		{
			size_t index;
			int found = -1;

			for (index = 0u; index < rmtfs->file_count;
			    index++) {
				const char *path = rmtfs->files[index].path;
				size_t path_length = strlen(path);

				if (value_length == path_length &&
				    memcmp(value, path, path_length) == 0) {
					found = (int)index;
					break;
				}
				if (value_length == path_length + 1u &&
				    memcmp(value, path, path_length) == 0 &&
				    value[path_length] == 0u) {
					found = (int)index;
					break;
				}
			}
			if (found < 0) {
				result = 1u;
				error = 1u;
			} else {
				caller = (uint32_t)found + 1u;
				rmtfs->opened[found]++;
			}
		}
		break;
	case PLANCK_WIFI_RMTFS_CMD_CLOSE:
		break;
	case PLANCK_WIFI_RMTFS_CMD_RW_IOVEC:
		{
			uint8_t direction = 0u;
			const uint8_t *iov = NULL;
			uint16_t iov_length = 0u;
			int valid = 1;
			size_t entry;
			size_t entries;
			struct planck_wifi_rmtfs_file *file = NULL;

			if (planck_wifi_qmi_tlv(&message, 0x01u, &value,
			    &value_length) == PLANCK_WIFI_OK &&
			    value_length >= 4u) {
				caller = plan_get32(value);
				rmtfs->last_caller = caller;
			} else {
				valid = 0;
			}
			if (planck_wifi_qmi_tlv(&message, 0x02u, &value,
			    &value_length) == PLANCK_WIFI_OK &&
			    value_length >= 1u) {
				direction = value[0];
				if (direction > 1u) {
					valid = 0;
				}
			} else {
				valid = 0;
			}
			if (planck_wifi_qmi_tlv(&message, 0x03u, &iov,
			    &iov_length) == PLANCK_WIFI_OK &&
			    iov_length >= 1u) {
				entries = iov[0];
				if ((size_t)iov_length !=
				    1u + entries * 12u) {
					valid = 0;
				}
			} else {
				entries = 0u;
				valid = 0;
			}
			rmtfs->last_direction = direction;
			rmtfs->last_entries =
			    entries > 255u ? 255u : (uint8_t)entries;
			if (entries >= 1u && valid != 0) {
				rmtfs->last_first_sector =
				    plan_get32(iov + 1u);
				rmtfs->last_first_phys =
				    plan_get32(iov + 5u);
				rmtfs->last_first_count =
				    plan_get32(iov + 9u);
			}
			if (caller == 0u || caller > rmtfs->file_count) {
				valid = 0;
			} else {
				file = &rmtfs->files[caller - 1u];
			}
			if (valid == 0 || file == NULL ||
			    rmtfs->shared == NULL ||
			    rmtfs->shared_size <
			    PLANCK_WIFI_RMTFS_SECTOR_BYTES) {
				result = 1u;
				error = 2u;
				break;
			}
			if (direction != 0u && file->data == NULL) {
				result = 1u;
				error = 3u;
				break;
			}
			for (entry = 0u; entry < entries && result == 0u;
			    entry++) {
				const uint8_t *raw = iov + 1u + entry * 12u;
				uint32_t sector_address = plan_get32(raw);
				uint32_t physical = plan_get32(raw + 4u);
				uint32_t count = plan_get32(raw + 8u);
				uint32_t sector_index;

				for (sector_index = 0u;
				    sector_index < count; sector_index++) {
					uint64_t sector =
					    ((uint64_t)sector_address +
					    sector_index) *
					    PLANCK_WIFI_RMTFS_SECTOR_BYTES;
					uint64_t phys =
					    (uint64_t)physical +
					    (uint64_t)sector_index *
					    PLANCK_WIFI_RMTFS_SECTOR_BYTES;
					uint32_t offset;

					if (sector > file->bytes ||
					    (uint64_t)file->bytes - sector <
					    PLANCK_WIFI_RMTFS_SECTOR_BYTES ||
					    phys < rmtfs->shared_pa ||
					    phys - rmtfs->shared_pa >
					    (uint64_t)rmtfs->shared_size -
					    PLANCK_WIFI_RMTFS_SECTOR_BYTES) {
						result = 1u;
						error = 1u;
						break;
					}
					offset = (uint32_t)(phys -
					    rmtfs->shared_pa);
					if (direction != 0u) {
						memcpy(file->data + sector,
						    rmtfs->shared + offset,
						    PLANCK_WIFI_RMTFS_SECTOR_BYTES);
						rmtfs->sectors_written++;
					} else if (file->data != NULL) {
						memcpy(rmtfs->shared + offset,
						    file->data + sector,
						    PLANCK_WIFI_RMTFS_SECTOR_BYTES);
						rmtfs->sectors_read++;
					} else if (file->read_sector != NULL) {
						if (file->read_sector(
						    file->read_context,
						    sector /
						    PLANCK_WIFI_RMTFS_SECTOR_BYTES,
						    rmtfs->shared + offset) != 0) {
							result = 1u;
							error = 3u;
							break;
						}
						rmtfs->sectors_read++;
					} else {
						result = 1u;
						error = 3u;
						break;
					}
				}
			}
		}
		break;
	case PLANCK_WIFI_RMTFS_CMD_ALLOC_BUFF:
		if (planck_wifi_qmi_tlv(&message, 0x02u, &value,
		    &value_length) != PLANCK_WIFI_OK ||
		    value_length < 4u) {
			result = 1u;
			error = 1u;
			break;
		}
		if (plan_get32(value) > rmtfs->shared_size ||
		    rmtfs->shared == NULL) {
			result = 1u;
			error = 1u;
		}
		break;
	case PLANCK_WIFI_RMTFS_CMD_GET_DEV_ERROR:
		break;
	default:
		known = 0;
		break;
	}
	if (known == 0) {
		return PLANCK_WIFI_UNSUPPORTED;
	}
	if (result != 0u) {
		rmtfs->errors++;
	}
	rmtfs->last_result = result;
	rmtfs->last_error = error;
	rmtfs->last_caller = caller;
	planck_wifi_qmi_begin(&builder, response, capacity,
	    PLANCK_WIFI_QMI_RESPONSE, message.transaction,
	    message.message_id);
	*response_length = plan_wifi_rmtfs_add_result(&builder, result,
	    error);
	if (*response_length == 0u) {
		return PLANCK_WIFI_FORMAT;
	}
	if (result == 0u &&
	    message.message_id == PLANCK_WIFI_RMTFS_CMD_OPEN) {
		planck_wifi_qmi_add_u32(&builder, 0x10u, caller);
		*response_length = planck_wifi_qmi_finish(&builder);
	} else if (result == 0u &&
	    message.message_id == PLANCK_WIFI_RMTFS_CMD_ALLOC_BUFF) {
		planck_wifi_qmi_add_u64(&builder, 0x10u,
		    rmtfs->shared_pa);
		*response_length = planck_wifi_qmi_finish(&builder);
	} else if (result == 0u &&
	    message.message_id == PLANCK_WIFI_RMTFS_CMD_GET_DEV_ERROR) {
		planck_wifi_qmi_add_u8(&builder, 0x10u, 0u);
		*response_length = planck_wifi_qmi_finish(&builder);
	}
	return *response_length != 0u ? PLANCK_WIFI_OK :
	    PLANCK_WIFI_FORMAT;
}
