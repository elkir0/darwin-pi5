/*
 * The NVRAM of macOS on the disk, in darwin-pi5: the core (see dtv_nvram.h).
 *
 * SPDX-License-Identifier: MIT
 */

#include "dtv_nvram.h"

#include <stddef.h>
#include <string.h>

/* clang-format off */
/* FAT32 as Microsoft's specification lays it out: the offsets in the boot sector, then in an
 * entry of a folder.  The volume has sectors of DTV_NVRAM_SECTOR bytes or is not read. */
#define FAT_SECTORS_PER_CLUSTER 13u
#define FAT_RESERVED 14u
#define FAT_COPIES 16u
#define FAT_ROOT_ENTRIES 17u		/* 0 in FAT32: the root folder is a chain of clusters */
#define FAT_FAT16_SIZE 22u		/* 0 in FAT32 */
#define FAT_TOTAL_SECTORS 32u
#define FAT_FAT_SIZE 36u
#define FAT_FLAGS 40u			/* bit 7: one live table, the one that bits 3:0 name */
#define FAT_ROOT_CLUSTER 44u
#define FAT_SIGNATURE 510u
#define FAT_ENTRIES_PER_SECTOR (DTV_NVRAM_SECTOR / 4u)
#define FAT_DIR_ENTRY 32u
#define FAT_DIR_ATTRIBUTES 11u
#define FAT_ATTR_SKIP (0x08u | 0x10u)	/* the volume's name, and a folder */
#define FAT_DIR_CLUSTER_HIGH 20u
#define FAT_DIR_CLUSTER_LOW 26u
#define FAT_DIR_SIZE 28u
#define FAT_CHAIN_END 0x0ffffff8u	/* from here a cluster is the last of a chain */
#define FAT_CHAIN_MASK 0x0fffffffu
/* clang-format on */

/* The file's name as its entry in the folder holds it: "nvram.bin" in the form 8.3. */
static const uint8_t file_name[11] = {'N', 'V', 'R', 'A', 'M', ' ', ' ', ' ', 'B', 'I', 'N'};

/* --- Little-endian words --------------------------------------------------------------------- */

static uint32_t le16(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static uint32_t le32(const uint8_t *p)
{
	return le16(p) | (le16(p + 2) << 16);
}

static bool same_bytes(const uint8_t *a, const uint8_t *b, uint32_t length)
{
	uint32_t i;

	for (i = 0; i < length; i++) {
		if (a[i] != b[i]) {
			return false;
		}
	}
	return true;
}

/* --- The banks ---------------------------------------------------------------------------------
 */

/* xnu: chrp_checksum(): the signature byte and the bytes from len to the end of the header,
 * the carry folded back in. */
static bool chrp_checksum_fits(const uint8_t *header)
{
	uint32_t sum = header[0];
	uint32_t i;

	for (i = 2; i < DTV_NVRAM_CHRP_HEADER; i++) {
		sum += header[i];
	}
	while (sum > 0xffu) {
		sum = (sum & 0xffu) + (sum >> 8);
	}
	return sum == header[1];
}

/* xnu: adler32_with_version() for the formats 1 and 2: the bank from its generation field on.
 * xnu folds the sum every 5000 bytes and this does at every byte: the same sum. */
static uint32_t adler32(const uint8_t *bank)
{
	uint32_t low = 1u;
	uint32_t high = 0u;
	uint32_t i;

	for (i = DTV_NVRAM_GENERATION_AT; i < DTV_NVRAM_BANK_BYTES; i++) {
		low += bank[i];
		if (low >= 65521u) {
			low -= 65521u;
		}
		high += low;
		if (high >= 65521u) {
			high -= 65521u;
		}
	}
	return (high << 16) | low;
}

static uint32_t read_generation(const uint8_t *bank)
{
	return le32(bank + DTV_NVRAM_GENERATION_AT);
}

enum dtv_nvram_bank_kind dtv_nvram_bank_state(const uint8_t *bank)
{
	/* xnu compares the name of the bank with "2nvram" over the six bytes of the word and no
	 * more (nvram_validate_header_v1v2()). */
	if (bank[0] != DTV_NVRAM_SIG_BANK || bank[4] != '2' || bank[5] != 'n' || bank[6] != 'v' ||
	    bank[7] != 'r' || bank[8] != 'a' || bank[9] != 'm' || !chrp_checksum_fits(bank)) {
		return DTV_NVRAM_KIND_BLANK;
	}
	return adler32(bank) == le32(bank + DTV_NVRAM_ADLER_AT) ? DTV_NVRAM_KIND_VALID
								: DTV_NVRAM_KIND_TORN;
}

uint32_t dtv_nvram_generation(const uint8_t *bank)
{
	return dtv_nvram_bank_state(bank) == DTV_NVRAM_KIND_VALID ? read_generation(bank) : 0u;
}

int dtv_nvram_newest(const uint8_t *banks)
{
	uint32_t last = 0u;
	int found = -1;
	uint32_t i;

	/* xnu: findCurrentBank(): each valid bank whose generation is not below the greatest
	 * seen so far becomes the current one, so of two that are equal the last is taken.  The
	 * comparison is on the plain 32 bits and goes wrong once in 2^32 saves, when the
	 * generation wraps: it is the kernel's own rule, kept as it is, because the kernel
	 * applies it again when the controller registers (setController() ->
	 * reloadInternal()) and writes over the other bank afterwards. */
	for (i = 0; i < DTV_NVRAM_BANKS; i++) {
		const uint8_t *bank = banks + i * DTV_NVRAM_BANK_BYTES;

		if (dtv_nvram_bank_state(bank) != DTV_NVRAM_KIND_VALID) {
			continue;
		}
		if (found < 0 || read_generation(bank) >= last) {
			last = read_generation(bank);
			found = (int)i;
		}
	}
	return found;
}

int dtv_nvram_select(const uint8_t *file, uint8_t *out, uint8_t *banks_out, uint32_t *current)
{
	int newest = dtv_nvram_newest(file);
	uint32_t i;

	if (out == NULL || banks_out == NULL || current == NULL) {
		return DTV_NVRAM_EINVAL;
	}
	if (newest < 0) {
		return DTV_NVRAM_EINVAL;
	}
	for (i = 0; i < DTV_NVRAM_BANKS; i++) {
		const uint8_t *bank = file + i * DTV_NVRAM_BANK_BYTES;
		uint8_t *to = banks_out + i * DTV_NVRAM_BANK_BYTES;

		/* xnu picks the bank it writes next from the header of each alone
		 * (findCurrentBank() reads 32 bytes): a torn bank would pass for one in use, and
		 * the whole bank would be the one written over.  A torn bank is blanked here,
		 * then, before the kernel sees it. */
		if (dtv_nvram_bank_state(bank) == DTV_NVRAM_KIND_VALID) {
			memcpy(to, bank, DTV_NVRAM_BANK_BYTES);
		} else {
			memset(to, 0, DTV_NVRAM_BANK_BYTES);
		}
	}
	memcpy(out, file + (uint32_t)newest * DTV_NVRAM_BANK_BYTES, DTV_NVRAM_BANK_BYTES);
	*current = (uint32_t)newest;
	return DTV_NVRAM_OK;
}

/* --- The variables of a bank -------------------------------------------------------------------
 */

/* A partition of the bank that holds variables: its data, the 16-byte header left out. */
struct partition {
	uint32_t offset;
	uint32_t size;
};

/*
 * The partitions that hold variables, as xnu's unserializeImage() walks the bank from its
 * first byte: the bank's own partition, then the common one and the system one, each a
 * 16-byte header whose length field counts blocks of 16 bytes with its own header in.  The
 * walk stops at a length that does not fit the bank.  A partition is found whatever its
 * name's format: "2common" and "2system" in the format 2, "common" and "system" in the 1.
 * Returns how many it found: 0, 1 or 2.
 */
static uint32_t partitions(const uint8_t *bank, struct partition out[2])
{
	uint32_t offset = 0u;
	uint32_t count = 0u;

	while (count < 2u) {
		const uint8_t *name = bank + offset + 4u;
		uint32_t length = le16(bank + offset + 2u) * DTV_NVRAM_BLOCK;
		bool common = same_bytes(name, (const uint8_t *)"common", 7u) ||
			      same_bytes(name, (const uint8_t *)"2common", 8u);
		bool system = same_bytes(name, (const uint8_t *)"system", 7u) ||
			      same_bytes(name, (const uint8_t *)"2system", 8u);

		if (length < DTV_NVRAM_CHRP_HEADER || length > DTV_NVRAM_BANK_BYTES - offset) {
			break;
		}
		if (common || system) {
			out[count].offset = offset + DTV_NVRAM_CHRP_HEADER;
			out[count].size = length - DTV_NVRAM_CHRP_HEADER;
			count++;
		}
		offset += length;
	}
	return count;
}

/* What follows the GUID of a name such as "36C28AB5-6566-4C50-9EBD-CBB920F83843:current-network",
 * and the name itself when it has none. */
static const char *without_guid(const char *name)
{
	uint32_t i;

	for (i = 0; i < DTV_NVRAM_GUID_PREFIX - 1u; i++) {
		char c = name[i];
		bool dash = i == 8u || i == 13u || i == 18u || i == 23u;
		bool hex =
		    (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');

		if (dash ? c != '-' : !hex) {
			return name;
		}
	}
	return name[i] == ':' ? name + DTV_NVRAM_GUID_PREFIX : name;
}

bool dtv_nvram_refused_name(const char *name)
{
	static const char *const refused[] = {
	    /* what could change the next start */
	    "boot-args",
	    "boot-command",
	    "boot-device",
	    "boot-file",
	    "security-mode",
	    "one-time-boot-command",
	    "nonce-seeds",
	    "com.apple.System.boot-nonce",
	    "csr-active-config",
	    /* secrets: a Mac keeps them in a chip, and reads them back for programs with an
	     * entitlement of Apple's only (gVariableEntitlements, "nvram.wifi-psks" and
	     * "nvram.fmm"); here anybody who holds the disk would read them */
	    "current-network",
	    "preferred-networks",
	    "preferred-count",
	    "fmm-mobileme-token-FMM",
	    "fmm-mobileme-token-FMM-BridgeHasAccount",
	    "fmm-computer-name",
	    "fm-account-masked",
	    "fm-spkeys",
	    "BluetoothInfo",
	    "BluetoothUHEDevices",
	    "security-password",
	    "recoveryos-passcode-blob",
	    "system-passcode-lock-blob",
	};
	uint32_t i;

	if (name == NULL) {
		return false;
	}
	name = without_guid(name);
	for (i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
		const char *a = refused[i];
		const char *b = name;

		while (*a != '\0' && *a == *b) {
			a++;
			b++;
		}
		if (*a == '\0' && *b == '\0') {
			return true;
		}
	}
	return false;
}

/*
 * The length of the variable that begins at data: its name, "=", its value and the NUL that
 * closes it (xnu: unserializeVariables() reads a name up to "=", then a value up to its NUL).
 * 0 when there is none left: a NUL where a name would begin, or a name that runs past the end.
 */
static uint32_t variable_length(const uint8_t *data, uint32_t size)
{
	uint32_t name = 0u;
	uint32_t value;

	while (name < size && data[name] != '=' && data[name] != '\0') {
		name++;
	}
	/* A NUL before any "=" ends the list; a name that reaches the end is none. */
	if (name == 0u || name >= size || data[name] == '\0') {
		return 0u;
	}
	value = name + 1u;
	while (value < size && data[value] != '\0') {
		value++;
	}
	/* The value has to hold its NUL inside the partition. */
	return value < size ? value + 1u : 0u;
}

/*
 * Take out of a bank the variables that must not be stored (dtv_nvram_refused_name()): the
 * ones that follow are moved up over them and the end of each partition is zeroed, then the
 * Adler-32 of the bank is made again.  The generation and the headers stay as macOS wrote
 * them.  Returns how many variables were taken out; each name is passed to say (a name, never
 * a value).  The bank is one of DTV_NVRAM_BANK_BYTES, whole in memory.
 */
static uint32_t filter_bank(uint8_t *bank, void (*say)(void *ctx, const char *name), void *ctx)
{
	struct partition found[2];
	uint32_t count = partitions(bank, found);
	uint32_t dropped = 0u;
	uint32_t p;

	for (p = 0; p < count; p++) {
		uint8_t *data = bank + found[p].offset;
		uint32_t size = found[p].size;
		uint32_t from = 0u;
		uint32_t to = 0u;

		while (from < size) {
			uint32_t length = variable_length(data + from, size - from);
			uint32_t name = 0u;
			char text[DTV_NVRAM_GUID_PREFIX + DTV_NVRAM_MAX_VARIABLE_NAME + 2u];
			bool refused;

			if (length == 0u) {
				break;
			}
			/* The name is what precedes the "=": short, or it is not one of ours. */
			while (name < sizeof(text) - 1u && data[from + name] != '=') {
				text[name] = (char)data[from + name];
				name++;
			}
			text[name] = '\0';
			refused = data[from + name] == '=' && dtv_nvram_refused_name(text);
			if (refused) {
				if (say != NULL) {
					say(ctx, text);
				}
				dropped++;
			} else {
				if (to != from) {
					memmove(data + to, data + from, length);
				}
				to += length;
			}
			from += length;
		}
		if (to != from) {
			memset(data + to, 0, size - to);
		}
	}
	if (dropped != 0u) {
		uint32_t sum = adler32(bank);

		bank[DTV_NVRAM_ADLER_AT] = (uint8_t)sum;
		bank[DTV_NVRAM_ADLER_AT + 1u] = (uint8_t)(sum >> 8);
		bank[DTV_NVRAM_ADLER_AT + 2u] = (uint8_t)(sum >> 16);
		bank[DTV_NVRAM_ADLER_AT + 3u] = (uint8_t)(sum >> 24);
	}
	return dropped;
}

/* --- The file in its FAT32 volume --------------------------------------------------------------
 */

/* One sector of the volume for the core to read into: a field of the caller's state. */
#define FAT_BYTES_PER_SECTOR 11u
#define FAT_DIR_ENTRIES_PER_SECTOR (DTV_NVRAM_SECTOR / 16u)
/* The most sectors of a folder the core reads before it says the file is not there: a folder
 * of FAT32 holds at most DTV_NVRAM_FOLDER_ENTRIES entries. */
#define FAT_FOLDER_SECTORS_MAX (DTV_NVRAM_FOLDER_ENTRIES / FAT_DIR_ENTRIES_PER_SECTOR)

/* The first sector of a cluster, counted from the first sector of the partition. */
static uint64_t cluster_sector(uint32_t data, uint32_t cluster_sectors, uint32_t cluster)
{
	return (uint64_t)data + (uint64_t)(cluster - 2u) * cluster_sectors;
}

/* What the table says follows a cluster: the next one, the end of the chain, or 0 when the
 * sector of the table could not be read (which is the number of no cluster). */
/*
 * What follows a cluster, read in the first table and then in its copy: the volume is one
 * whose tables are kept equal, and an entry the two disagree on is no entry.  *err says why
 * there is none: DTV_NVRAM_OK when there is one, DTV_NVRAM_EIO when a read failed,
 * DTV_NVRAM_EBADMSG when the tables differ.  The answer is then 0, the number of no cluster.
 */
static uint32_t next_cluster(const struct dtv_nvram_ops *ops, void *ctx, uint32_t reserved,
			     uint32_t fat_sectors, uint32_t cluster, uint8_t *sector, int *err)
{
	uint64_t at = cluster / FAT_ENTRIES_PER_SECTOR;
	uint32_t inside = (cluster % FAT_ENTRIES_PER_SECTOR) * 4u;
	uint32_t first, copy;

	*err = DTV_NVRAM_OK;
	if (ops->read(ctx, (uint64_t)reserved + at, 1u, sector) != DTV_NVRAM_OK) {
		*err = DTV_NVRAM_EIO;
		return 0u;
	}
	first = le32(sector + inside);
	if (ops->read(ctx, (uint64_t)reserved + fat_sectors + at, 1u, sector) != DTV_NVRAM_OK) {
		*err = DTV_NVRAM_EIO;
		return 0u;
	}
	copy = le32(sector + inside);
	if (first != copy) {
		*err = DTV_NVRAM_EBADMSG;
		return 0u;
	}
	return first & FAT_CHAIN_MASK;
}

/*
 * One transfer of a run of whole sectors of the file, all inside one cluster: the first
 * sector of the file is index, there are up to left of them to move.  The sector numbers
 * are the partition's, from its boot sector.  This is the only place a number of a sector
 * of the file is worked out, for reading and for writing alike.
 */
static int move_run(int write, const struct dtv_nvram_ops *ops, void *ctx,
		    const struct dtv_nvram_place *place, uint32_t index, uint32_t left,
		    uint8_t *buffer)
{
	uint32_t per = place->cluster_sectors;
	uint32_t inside = index % per;
	uint32_t count = per - inside;
	uint64_t sector = place->first[index / per] + inside;

	if (count > left) {
		count = left;
	}
	if (write) {
		return ops->write(ctx, sector, count, buffer);
	}
	return ops->read(ctx, sector, count, buffer);
}

/* Move whole sectors of the file to or from buffer: every one of the DTV_NVRAM_FILE_SECTORS. */
static int move_file(int write, const struct dtv_nvram_ops *ops, void *ctx,
		     const struct dtv_nvram_place *place, uint32_t index, uint32_t count,
		     uint8_t *buffer)
{
	uint32_t done = 0u;
	int err = DTV_NVRAM_OK;

	if (index > DTV_NVRAM_FILE_SECTORS || count > DTV_NVRAM_FILE_SECTORS - index) {
		return DTV_NVRAM_EINVAL;
	}
	while (done < count && err == DTV_NVRAM_OK) {
		uint32_t run = place->cluster_sectors - (index + done) % place->cluster_sectors;

		if (run > count - done) {
			run = count - done;
		}
		err = move_run(write, ops, ctx, place, index + done, run,
			       buffer + done * DTV_NVRAM_SECTOR);
		done += err == DTV_NVRAM_OK ? run : 0u;
	}
	return err;
}

int dtv_nvram_read_file(const struct dtv_nvram_ops *ops, void *ctx,
			const struct dtv_nvram_place *place, uint32_t index, uint32_t count,
			uint8_t *out)
{
	if (ops == NULL || ops->read == NULL || place == NULL || out == NULL ||
	    place->clusters == 0u) {
		return DTV_NVRAM_EINVAL;
	}
	return move_file(0, ops, ctx, place, index, count, out);
}

/* Write count whole sectors of the file from index, buffer holding them. */
static int write_file(const struct dtv_nvram_ops *ops, void *ctx,
		      const struct dtv_nvram_place *place, uint32_t index, uint32_t count,
		      const uint8_t *buffer)
{
	return move_file(1, ops, ctx, place, index, count, (uint8_t *)buffer);
}

int dtv_nvram_find_file(const struct dtv_nvram_ops *ops, void *ctx, uint64_t first,
			uint32_t partition_sectors, uint8_t *scratch, struct dtv_nvram_place *place)
{
	uint32_t reserved, copies, fat_sectors, total, root, data, count, cluster_bytes;
	uint32_t folder, start = 0u, cluster, i, s, at, left;
	int err = DTV_NVRAM_ENOENT;

	if (place == NULL) {
		return DTV_NVRAM_EINVAL;
	}
	(void)memset(place, 0, sizeof(*place));
	if (ops == NULL || ops->read == NULL || scratch == NULL) {
		return DTV_NVRAM_EINVAL;
	}
	/* The first sector of the partition is its FAT32 boot sector; every sector number from
	 * here on is counted from it. */
	if (ops->read(ctx, first, 1u, scratch) != DTV_NVRAM_OK) {
		return DTV_NVRAM_EIO;
	}
	reserved = le16(scratch + FAT_RESERVED);
	copies = scratch[FAT_COPIES];
	total = le32(scratch + FAT_TOTAL_SECTORS);
	fat_sectors = le32(scratch + FAT_FAT_SIZE);
	root = le32(scratch + FAT_ROOT_CLUSTER);
	place->cluster_sectors = scratch[FAT_SECTORS_PER_CLUSTER];
	if (scratch[FAT_SIGNATURE] != 0x55u || scratch[FAT_SIGNATURE + 1u] != 0xaau ||
	    le16(scratch + FAT_BYTES_PER_SECTOR) != DTV_NVRAM_SECTOR || reserved == 0u ||
	    copies == 0u || place->cluster_sectors == 0u ||
	    (place->cluster_sectors & (place->cluster_sectors - 1u)) != 0u ||
	    le16(scratch + FAT_ROOT_ENTRIES) != 0u || le16(scratch + FAT_FAT16_SIZE) != 0u ||
	    fat_sectors == 0u || (le16(scratch + FAT_FLAGS) & 0x80u) != 0u) {
		return DTV_NVRAM_ENOENT;
	}
	/* The volume must fit whole in the partition the table of the disk names. */
	data = reserved + copies * fat_sectors;
	if (total == 0u || total > partition_sectors || data >= total ||
	    (uint64_t)first + total < first || (uint64_t)first + total > (uint64_t)1u << 48) {
		return DTV_NVRAM_ENOENT;
	}
	count = (total - data) / place->cluster_sectors;
	/* FAT32 it is: at least 65525 clusters, and the table has an entry for each. */
	if (count < 65525u || count + 2u > fat_sectors * FAT_ENTRIES_PER_SECTOR ||
	    place->cluster_sectors > DTV_NVRAM_MAX_CLUSTER_SECTORS) {
		return DTV_NVRAM_ENOENT;
	}
	cluster_bytes = place->cluster_sectors * DTV_NVRAM_SECTOR;

	/* The root folder, a cluster chain: each of its sectors, entry by entry.  An entry
	 * whose first byte is 0 says that none follows. */
	folder = root;
	left = FAT_FOLDER_SECTORS_MAX;
	while (start == 0u && left != 0u && folder >= 2u && folder < count + 2u) {
		for (s = 0u; s < place->cluster_sectors && start == 0u && left != 0u; s++, left--) {
			if (ops->read(ctx, cluster_sector(data, place->cluster_sectors, folder) + s,
				      1u, scratch) != DTV_NVRAM_OK) {
				return DTV_NVRAM_EIO;
			}
			for (at = 0u; at < DTV_NVRAM_SECTOR; at += FAT_DIR_ENTRY) {
				const uint8_t *e = scratch + at;

				if (e[0] == 0u) {
					/* The end of the folder: the file is not in it. */
					return DTV_NVRAM_ENOENT;
				}
				if ((e[FAT_DIR_ATTRIBUTES] & FAT_ATTR_SKIP) != 0u ||
				    !same_bytes(e, file_name, sizeof(file_name))) {
					continue;
				}
				/* Only a file of exactly the size of the banks is the one. */
				if (le32(e + FAT_DIR_SIZE) != DTV_NVRAM_FILE_BYTES) {
					return DTV_NVRAM_ENOENT;
				}
				start = (le16(e + FAT_DIR_CLUSTER_HIGH) << 16) |
					le16(e + FAT_DIR_CLUSTER_LOW);
				place->first_cluster = start;
				break;
			}
		}
		if (start == 0u) {
			folder =
			    next_cluster(ops, ctx, reserved, fat_sectors, folder, scratch, &err);
			/* A chain that does not read, or reads differently in the two tables, ends
			 * the folder: the file was not found before it. */
			if (err != DTV_NVRAM_OK) {
				return err;
			}
		}
	}
	if (start == 0u) {
		return DTV_NVRAM_ENOENT;
	}
	/* The chain of the file: each cluster inside the volume, as many as the file has, and
	 * the chain closed right after: nothing of another file is ever taken for ours. */
	place->clusters = DTV_NVRAM_FILE_BYTES / cluster_bytes;
	cluster = start & FAT_CHAIN_MASK;
	for (i = 0u; i < place->clusters; i++) {
		if (cluster < 2u || cluster >= count + 2u) {
			return DTV_NVRAM_ENOENT;
		}
		place->first[i] = cluster_sector(data, place->cluster_sectors, cluster);
		cluster = next_cluster(ops, ctx, reserved, fat_sectors, cluster, scratch, &err);
		if (err != DTV_NVRAM_OK) {
			(void)memset(place, 0, sizeof(*place));
			return err;
		}
	}
	err = cluster >= FAT_CHAIN_END ? DTV_NVRAM_OK : DTV_NVRAM_ENOENT;
	if (err != DTV_NVRAM_OK) {
		(void)memset(place, 0, sizeof(*place));
	}
	return err;
}

bool dtv_nvram_file_is_ours(const uint8_t *file, const uint8_t *ours)
{
	uint32_t i;

	if (file == NULL || ours == NULL) {
		return false;
	}
	/* A file with no whole bank belongs to nobody: a power cut left it so, the start had the
	 * empty bank of its tree, and there is nothing in it to lose.  It is written anew. */
	for (i = 0; i < DTV_NVRAM_BANKS; i++) {
		if (dtv_nvram_bank_state(file + i * DTV_NVRAM_BANK_BYTES) == DTV_NVRAM_KIND_VALID) {
			break;
		}
	}
	if (i == DTV_NVRAM_BANKS) {
		return true;
	}
	/* A bank of the file that is valid must be the one of the start, byte for byte.  Where
	 * the one of the start is not valid (blank: the loader blanked a torn bank), the one
	 * on the disk must not be valid either: it is that torn bank, as the firmware loaded
	 * it. */
	for (i = 0; i < DTV_NVRAM_BANKS; i++) {
		const uint8_t *mine = ours + i * DTV_NVRAM_BANK_BYTES;
		const uint8_t *theirs = file + i * DTV_NVRAM_BANK_BYTES;

		if (dtv_nvram_bank_state(theirs) == DTV_NVRAM_KIND_VALID) {
			if (dtv_nvram_bank_state(mine) != DTV_NVRAM_KIND_VALID ||
			    !same_bytes(mine, theirs, DTV_NVRAM_BANK_BYTES)) {
				return false;
			}
		} else if (dtv_nvram_bank_state(mine) == DTV_NVRAM_KIND_VALID) {
			return false;
		}
	}
	return true;
}

/* --- The controller --------------------------------------------------------------------------- */

static void set_file_state(struct dtv_nvram_state *s, uint32_t state)
{
	s->file_state = state;
}

static bool inside_bank(uint64_t offset, uint64_t length)
{
	return length != 0u && offset < DTV_NVRAM_BANK_BYTES &&
	       length <= DTV_NVRAM_BANK_BYTES - offset;
}

static uint8_t *bank_at(uint8_t *banks, uint32_t bank)
{
	return banks + bank * DTV_NVRAM_BANK_BYTES;
}

static void say_name(void *ctx, const char *name)
{
	struct dtv_nvram_state *s = ctx;

	if (s->ops != NULL && s->ops->log != NULL) {
		s->ops->log(s->ctx, "dtv nvram: %s is not kept on the disk", name);
	}
}

int dtv_nvram_start(struct dtv_nvram_state *s, const struct dtv_nvram_ops *ops, void *ctx,
		    uint8_t *handed, uint8_t *banks, uint8_t *stored, uint8_t *out,
		    uint32_t current)
{
	uint32_t i;

	if (s == NULL || ops == NULL || handed == NULL || banks == NULL || stored == NULL ||
	    out == NULL || current >= DTV_NVRAM_BANKS || handed == banks || handed == stored ||
	    banks == stored || out == handed || out == banks || out == stored) {
		return DTV_NVRAM_EINVAL;
	}
	(void)memset(s, 0, sizeof(*s));
	s->ops = ops;
	s->ctx = ctx;
	s->handed = handed;
	s->banks = banks;
	s->stored = stored;
	s->out = out;
	s->selected = current;
	(void)memcpy(banks, handed, DTV_NVRAM_FILE_BYTES);
	/* Until the disk is found, what is stored is what the start had. */
	(void)memcpy(stored, handed, DTV_NVRAM_FILE_BYTES);
	(void)memcpy(out, handed, DTV_NVRAM_FILE_BYTES);
	/* A file of before may hold what is not kept any more: it is taken out at the first write.
	 */
	for (i = 0; i < DTV_NVRAM_BANKS; i++) {
		if (dtv_nvram_bank_state(bank_at(banks, i)) == DTV_NVRAM_KIND_VALID) {
			s->refused += filter_bank(bank_at(banks, i), say_name, s);
		}
	}
	s->registered = true;
	return DTV_NVRAM_OK;
}

int dtv_nvram_select_bank(struct dtv_nvram_state *s, uint32_t bank)
{
	if (s == NULL || !s->registered || bank >= DTV_NVRAM_BANKS) {
		return DTV_NVRAM_EINVAL;
	}
	s->selected = bank;
	return DTV_NVRAM_OK;
}

int dtv_nvram_read(const struct dtv_nvram_state *s, uint64_t offset, uint8_t *buffer,
		   uint64_t length)
{
	if (s == NULL || !s->registered || buffer == NULL || !inside_bank(offset, length)) {
		return DTV_NVRAM_EINVAL;
	}
	(void)memcpy(buffer, bank_at(s->banks, s->selected) + offset, (size_t)length);
	return DTV_NVRAM_OK;
}

int dtv_nvram_write(struct dtv_nvram_state *s, uint64_t offset, const uint8_t *buffer,
		    uint64_t length)
{
	uint8_t *bank;

	if (s == NULL || !s->registered || buffer == NULL || !inside_bank(offset, length)) {
		return DTV_NVRAM_EINVAL;
	}
	bank = bank_at(s->banks, s->selected);
	(void)memcpy(bank + offset, buffer, (size_t)length);
	if (offset == 0u && length == DTV_NVRAM_BANK_BYTES) {
		/* A save: whole, with its generation and its Adler-32 already set by macOS. */
		s->refused += filter_bank(bank, say_name, s);
	}
	return DTV_NVRAM_OK;
}

bool dtv_nvram_dirty(const struct dtv_nvram_state *s)
{
	uint32_t i;

	if (s == NULL || !s->registered) {
		return false;
	}
	for (i = 0; i < DTV_NVRAM_BANKS; i++) {
		if (dtv_nvram_bank_state(bank_at(s->banks, i)) == DTV_NVRAM_KIND_VALID &&
		    !same_bytes(bank_at(s->banks, i), bank_at(s->stored, i),
				DTV_NVRAM_BANK_BYTES)) {
			return true;
		}
	}
	return false;
}

int dtv_nvram_attach_disk(struct dtv_nvram_state *s, uint64_t partition_first,
			  uint32_t partition_sectors, uint8_t *scratch)
{
	struct dtv_nvram_place place;
	int err;

	if (s == NULL || !s->registered || scratch == NULL || s->ops == NULL ||
	    s->ops->read == NULL || s->ops->write == NULL) {
		return DTV_NVRAM_EINVAL;
	}
	if (s->disk_attached) {
		/* Looked for once: what was found, or that there is nothing, stands. */
		return s->file_state == DTV_NVRAM_FILE_OPEN	 ? DTV_NVRAM_OK
		       : s->file_state == DTV_NVRAM_FILE_MISSING ? DTV_NVRAM_ENOENT
								 : DTV_NVRAM_EBADMSG;
	}
	err = dtv_nvram_find_file(s->ops, s->ctx, partition_first, partition_sectors, scratch,
				  &place);
	if (err == DTV_NVRAM_ENOENT) {
		/* No file, or no FAT32 volume, where the start partition should be. */
		s->disk_attached = true;
		set_file_state(s, DTV_NVRAM_FILE_MISSING);
		s->ops->log(s->ctx,
			    "dtv nvram: the start partition has no nvram.bin that was loaded: "
			    "changes last until the next start");
		return DTV_NVRAM_ENOENT;
	}
	if (err != DTV_NVRAM_OK) {
		/* The disk did not answer, or its tables disagree.  Nothing says the file is not
		 * ours, so this is not final: the caller may ask again.  Nothing was written. */
		set_file_state(s, DTV_NVRAM_FILE_NONE);
		s->ops->log(s->ctx,
			    "dtv nvram: nvram.bin could not be read (%d): trying again later", err);
		return err;
	}
	/* The file as it is, every sector: it is what the disk holds, and what each bank is
	 * compared with before it is written. */
	err = dtv_nvram_read_file(s->ops, s->ctx, &place, 0u, DTV_NVRAM_FILE_SECTORS, s->stored);
	if (err != DTV_NVRAM_OK) {
		set_file_state(s, DTV_NVRAM_FILE_NONE);
		s->ops->log(s->ctx,
			    "dtv nvram: nvram.bin could not be read (%d): trying again later", err);
		return err;
	}
	s->disk_attached = true;
	if (!dtv_nvram_file_is_ours(s->stored, s->handed)) {
		set_file_state(s, DTV_NVRAM_FILE_FAILED);
		s->ops->log(
		    s->ctx,
		    "dtv nvram: nvram.bin holds the NVRAM of another disk: nothing is written");
		return DTV_NVRAM_EBADMSG;
	}
	s->place = place;
	s->partition_first = partition_first;
	s->partition_sectors = partition_sectors;
	set_file_state(s, DTV_NVRAM_FILE_OPEN);
	s->ops->log(s->ctx, "dtv nvram: saving to nvram.bin on the start partition");
	return DTV_NVRAM_OK;
}

/*
 * Whether the file is still where it was found, with the same clusters: its entry in the
 * folder and its chain are read again.  DTV_NVRAM_OK, or why not (DTV_NVRAM_EBADMSG when the
 * file is there and is not the same one any more).
 */
static int file_still_there(struct dtv_nvram_state *s, uint64_t partition_first,
			    uint32_t partition_sectors, uint8_t *scratch)
{
	struct dtv_nvram_place place;
	uint32_t i;
	int err = dtv_nvram_find_file(s->ops, s->ctx, partition_first, partition_sectors, scratch,
				      &place);

	if (err != DTV_NVRAM_OK) {
		return err;
	}
	if (place.first_cluster != s->place.first_cluster || place.clusters != s->place.clusters ||
	    place.cluster_sectors != s->place.cluster_sectors) {
		return DTV_NVRAM_EBADMSG;
	}
	for (i = 0u; i < place.clusters; i++) {
		if (place.first[i] != s->place.first[i]) {
			return DTV_NVRAM_EBADMSG;
		}
	}
	return DTV_NVRAM_OK;
}

/*
 * Whether the file on the disk is still what was stored of it: each of its sectors is read
 * and compared.  The whole file, not the bank about to be written: a file whose other bank
 * was replaced holds NVRAM that is not this machine's, and must not be added to.  DTV_NVRAM_OK,
 * or the error of the disk, or DTV_NVRAM_EBADMSG when a sector differs.
 */
static int file_still_stored(struct dtv_nvram_state *s, uint8_t *scratch)
{
	uint32_t i;

	for (i = 0u; i < DTV_NVRAM_FILE_SECTORS; i++) {
		int err = dtv_nvram_read_file(s->ops, s->ctx, &s->place, i, 1u, scratch);

		if (err != DTV_NVRAM_OK) {
			return err;
		}
		if (!same_bytes(scratch, s->stored + i * DTV_NVRAM_SECTOR, DTV_NVRAM_SECTOR)) {
			return DTV_NVRAM_EBADMSG;
		}
	}
	return DTV_NVRAM_OK;
}

bool dtv_nvram_snapshot(struct dtv_nvram_state *s)
{
	if (s == NULL || !s->registered) {
		return false;
	}
	(void)memcpy(s->out, s->banks, DTV_NVRAM_FILE_BYTES);
	return dtv_nvram_dirty(s);
}

/* The banks macOS changed, as the snapshot has them, by generation from the smallest: written in
 * that order. */
static uint32_t changed_banks(const struct dtv_nvram_state *s, uint32_t order[DTV_NVRAM_BANKS])
{
	uint32_t count = 0u;
	uint32_t i;

	for (i = 0; i < DTV_NVRAM_BANKS; i++) {
		const uint8_t *bank = bank_at(s->out, i);

		if (dtv_nvram_bank_state(bank) == DTV_NVRAM_KIND_VALID &&
		    !same_bytes(bank, bank_at(s->stored, i), DTV_NVRAM_BANK_BYTES)) {
			order[count++] = i;
		}
	}
	/* Two at most: one comparison puts the one with the smaller generation first. */
	if (count == 2u && read_generation(bank_at(s->out, order[0])) >
			       read_generation(bank_at(s->out, order[1]))) {
		uint32_t swap = order[0];

		order[0] = order[1];
		order[1] = swap;
	}
	return count;
}

static int sync_failed(struct dtv_nvram_state *s, const char *why, int err)
{
	set_file_state(s, DTV_NVRAM_FILE_FAILED);
	s->ops->log(s->ctx, "dtv nvram: %s (%d): nothing is written any more", why, err);
	return err;
}

int dtv_nvram_sync(struct dtv_nvram_state *s, uint32_t now_ms, bool force, uint32_t *wait_ms,
		   uint8_t *scratch)
{
	uint32_t order[DTV_NVRAM_BANKS];
	uint32_t count, i, since;
	int err;

	if (wait_ms != NULL) {
		*wait_ms = 0u;
	}
	if (s == NULL || !s->registered || scratch == NULL) {
		return DTV_NVRAM_EINVAL;
	}
	if (s->file_state != DTV_NVRAM_FILE_OPEN) {
		/* No file, or one that is not ours: the changes stay in memory. */
		return DTV_NVRAM_OK;
	}
	count = changed_banks(s, order);
	if (count == 0u) {
		return DTV_NVRAM_OK;
	}
	/* At most one write a second.  now_ms wraps: every time here is a difference. */
	since = now_ms - s->last_write_ms;
	if (!force && s->written && since < DTV_NVRAM_WRITE_INTERVAL_MS) {
		s->coalesced++;
		if (wait_ms != NULL) {
			*wait_ms = DTV_NVRAM_WRITE_INTERVAL_MS - since;
		}
		return DTV_NVRAM_EAGAIN;
	}
	for (i = 0u; i < count; i++) {
		uint32_t bank = order[i];
		uint32_t index = bank * (DTV_NVRAM_BANK_BYTES / DTV_NVRAM_SECTOR);

		/* The file could have been replaced while macOS ran.  Before each bank its entry
		 * and its chain are read again; before the first, every sector of it is compared
		 * with what was stored. */
		err = file_still_there(s, s->partition_first, s->partition_sectors, scratch);
		if (err == DTV_NVRAM_EBADMSG) {
			return sync_failed(s, "nvram.bin was replaced", err);
		}
		if (err != DTV_NVRAM_OK) {
			return sync_failed(s, "nvram.bin could not be found again", err);
		}
		if (i == 0u) {
			err = file_still_stored(s, scratch);
			if (err == DTV_NVRAM_EBADMSG) {
				return sync_failed(s, "nvram.bin was changed", err);
			}
			if (err != DTV_NVRAM_OK) {
				return sync_failed(s, "nvram.bin could not be read", err);
			}
		}
		/* Whole sectors, inside the clusters of the file, and nowhere else. */
		err = write_file(s->ops, s->ctx, &s->place, index,
				 DTV_NVRAM_BANK_BYTES / DTV_NVRAM_SECTOR, bank_at(s->out, bank));
		if (err != DTV_NVRAM_OK) {
			return sync_failed(s, "nvram.bin could not be written", err);
		}
		if (s->ops->flush != NULL) {
			err = s->ops->flush(s->ctx);
			if (err != DTV_NVRAM_OK) {
				return sync_failed(s, "the disk could not be flushed", err);
			}
		}
		(void)memcpy(bank_at(s->stored, bank), bank_at(s->out, bank), DTV_NVRAM_BANK_BYTES);
		s->writes++;
		s->last_write_ms = now_ms;
		s->written = true;
	}
	return DTV_NVRAM_OK;
}
