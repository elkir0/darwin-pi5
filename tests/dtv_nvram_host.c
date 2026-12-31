/*
 * A fake disk for a test of kexts/DtvGraphics/dtv_nvram.c on the host.  Built and run by
 * tests/test_dtv_nvram.py, which compiles this file with dtv_nvram.c under ASan and UBSan.
 *
 * The disk holds one FAT32 partition, laid out here as tools/installer/fat32.py lays out
 * BOOT: 32 reserved sectors, two tables, the root folder at cluster 2 whose first entry is the
 * volume's name, then the files.  nvram.bin is the file the core looks for.
 *
 * The fake is strict on purpose:
 *   - a read or a write moves whole sectors and stays inside the partition;
 *   - a write lands only inside the clusters of nvram.bin: never a table, a folder, the boot
 *     sector, nor the room between two clusters of a fragmented file;
 *   - every write is followed by a flush before another write.
 * Every check prints one line on failure; the last line is "N checks, F failed".
 *
 * A power cut is a process that stops.  The scenarios that cut the power fork(): the child
 * plays one start of macOS over a disk in memory it shares with its parent, and the fake ends
 * the child in the middle of a write.  What the disk holds then is what the parent sees, and
 * the next start is played over it.
 *
 *   dtv_nvram_host              every scenario
 *   dtv_nvram_host image FILE   the partition as the builder lays it out, for another reader
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "dtv_nvram.c"

#define F_LOG_SIZE (16u * 1024u)
#define F_LOG_LINES 64u
/* The volume has F_CLUSTERS clusters, above the 65525 at which FAT32 begins; with 64 sectors a
 * cluster that is a volume of 3200 MiB.  The partition is as large as its volume: the image is
 * mapped with room for the largest and only the pages a scenario writes exist. */
#define F_CLUSTERS 65600u
#define F_RESERVED 32u
#define F_TABLE ((F_CLUSTERS + 2u + 127u) / 128u)
#define F_SECTORS_MAX (F_RESERVED + 2u * F_TABLE + F_CLUSTERS * 64u)
#define F_BANK_SECTORS (DTV_NVRAM_BANK_BYTES / DTV_NVRAM_SECTOR)
#define F_END_OF_CHAIN 0x0ffffff8u

#define CHECK(condition)                                                                           \
	do {                                                                                       \
		shared->checks++;                                                                   \
		if (!(condition)) {                                                                \
			shared->failures++;                                                         \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition);                 \
		}                                                                                  \
	} while (0)

struct fake_disk {
	uint32_t per_cluster; /* the sectors of a cluster */
	uint32_t sectors;	   /* of the partition: as many as the volume says it has */
	uint32_t reserved, table, data;
	uint32_t chain[DTV_NVRAM_CLUSTERS_MAX]; /* the clusters of nvram.bin, in order */
	uint32_t chain_length;
	/* What the fake does on purpose. */
	uint32_t fail_write;   /* the write that fails, counted from 1: 0 for none */
	uint32_t cut_at_write; /* the write during which the power goes: 0 for none */
	uint32_t cut_after;    /* ... once this many of its sectors reached the disk */
	uint32_t fail_read;    /* the read that fails, counted from 1: 0 for none */
	bool fail_flush;
	bool unreadable; /* every read fails: a disk that is gone */
	void (*during_write)(uint32_t attempt); /* what macOS does while the disk writes */
	/* What the fake saw. */
	uint32_t attempts; /* transfers the core tried */
	uint32_t writes, reads, flushes; /* those that reached the disk, the reads, the flushes */
	uint32_t writes_outside; /* refused by the fake: outside the file */
};

struct shared {
	unsigned int checks, failures, log_lines;
	/* What the fake saw when mark() was last called. */
	uint32_t marked_writes, marked_flushes, marked_logs;
	uint32_t last_order[2]; /* the generations of the banks of the last write, in order */
	struct fake_disk f;
	uint8_t image[F_SECTORS_MAX * DTV_NVRAM_SECTOR];
	uint8_t handed[DTV_NVRAM_FILE_BYTES], banks[DTV_NVRAM_FILE_BYTES], stored[DTV_NVRAM_FILE_BYTES];
	uint8_t out[DTV_NVRAM_FILE_BYTES];
};

static struct shared *shared;

/* ---- The fake -------------------------------------------------------------------------------- */

static void f_log(void *ctx, const char *fmt, ...)
{
	char line[256];
	va_list ap;

	(void)ctx;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	shared->log_lines++;
	if (strstr(line, "value") != NULL && strstr(line, "boot-args=") != NULL) {
		CHECK(!"a log line carries the value of a variable");
	}
	printf("log: %s", line);
	if (line[0] != '\0' && line[strlen(line) - 1] != '\n') {
		printf("\n");
	}
}

static uint8_t *sector_at(uint32_t sector)
{
	return shared->image + (size_t)sector * DTV_NVRAM_SECTOR;
}

static uint32_t cluster_first(const struct fake_disk *f, uint32_t cluster)
{
	return f->data + (cluster - 2u) * f->per_cluster;
}

/* The sector of the partition that holds sector index of the file. */
static uint32_t file_sector(const struct fake_disk *f, uint32_t index)
{
	return cluster_first(f, f->chain[index / f->per_cluster]) + index % f->per_cluster;
}

/* The cluster of the file a sector of it belongs to, or 0 for none. */
static uint32_t file_cluster_of(const struct fake_disk *f, uint64_t sector)
{
	uint32_t i;

	for (i = 0u; i < f->chain_length; i++) {
		uint64_t first = cluster_first(f, f->chain[i]);

		if (sector >= first && sector < first + f->per_cluster) {
			return f->chain[i];
		}
	}
	return 0u;
}

static bool same_cluster(const struct fake_disk *f, uint32_t a, uint32_t b)
{
	return file_cluster_of(f, a) != 0u && file_cluster_of(f, a) == file_cluster_of(f, b);
}

static bool in_file(const struct fake_disk *f, uint64_t sector)
{
	return file_cluster_of(f, sector) != 0u;
}

static int f_read(void *ctx, uint64_t sector, uint32_t count, void *buffer)
{
	struct fake_disk *f = ctx;
	uint32_t i;

	f->reads++;
	if (count == 0u || count > f->per_cluster || sector > f->sectors || count > f->sectors - sector) {
		CHECK(!"a read outside the partition, or of more than a cluster");
		return DTV_NVRAM_EIO;
	}
	if (f->unreadable || (f->fail_read != 0u && f->reads == f->fail_read)) {
		return DTV_NVRAM_EIO;
	}
	for (i = 0u; i < count; i++) {
		memcpy((uint8_t *)buffer + i * DTV_NVRAM_SECTOR, sector_at((uint32_t)sector + i), DTV_NVRAM_SECTOR);
	}
	return DTV_NVRAM_OK;
}

static int f_write(void *ctx, uint64_t sector, uint32_t count, const void *buffer)
{
	struct fake_disk *f = ctx;
	uint32_t i;

	/* Every try is counted, for the scenarios that fail or cut one of them; only what
	 * reaches the disk is a write. */
	f->attempts++;
	if (f->during_write != NULL) {
		f->during_write(f->attempts);
	}
	if (count == 0u || count > f->per_cluster || sector > f->sectors || count > f->sectors - sector) {
		CHECK(!"a write outside the partition, or of more than a cluster");
		return DTV_NVRAM_EIO;
	}
	for (i = 0u; i < count; i++) {
		if (!in_file(f, sector + i)) {
			printf("FAIL: a write at sector %llu is outside nvram.bin\n", (unsigned long long)(sector + i));
			shared->failures++;
			f->writes_outside++;
			return DTV_NVRAM_EIO;
		}
	}
	/* A transfer stays inside one cluster of the file: the run between two clusters of
	 * a fragmented file is somebody else's. */
	for (i = 1u; i < count; i++) {
		if (!same_cluster(f, (uint32_t)sector, (uint32_t)sector + i)) {
			printf("FAIL: a write of %u sectors at %llu crosses a cluster of nvram.bin\n", count,
			       (unsigned long long)sector);
			shared->failures++;
			return DTV_NVRAM_EIO;
		}
	}
	if (f->fail_write != 0u && f->attempts == f->fail_write) {
		return DTV_NVRAM_EIO;
	}
	if (f->cut_at_write != 0u && f->attempts == f->cut_at_write) {
		uint32_t kept = f->cut_after < count ? f->cut_after : count;

		for (i = 0u; i < kept; i++) {
			memcpy(sector_at((uint32_t)sector + i), (const uint8_t *)buffer + i * DTV_NVRAM_SECTOR,
			       DTV_NVRAM_SECTOR);
		}
		fflush(NULL);
		_exit(3); /* the power goes: nothing runs after this */
	}
	for (i = 0u; i < count; i++) {
		memcpy(sector_at((uint32_t)sector + i), (const uint8_t *)buffer + i * DTV_NVRAM_SECTOR,
		       DTV_NVRAM_SECTOR);
	}
	f->writes++;
	/* What was written, for the scenarios: when a transfer begins a bank (the sector of
	 * the file is 0 or 32), the generation it carries, in the order the banks came. */
	if (file_sector(f, 0u) == (uint32_t)sector || file_sector(f, F_BANK_SECTORS) == (uint32_t)sector) {
		shared->last_order[0] = shared->last_order[1];
		shared->last_order[1] = le32((const uint8_t *)buffer + DTV_NVRAM_GENERATION_AT);
	}
	return DTV_NVRAM_OK;
}

static int f_flush(void *ctx)
{
	struct fake_disk *f = ctx;

	f->flushes++;
	return f->fail_flush ? DTV_NVRAM_EIO : DTV_NVRAM_OK;
}

static const struct dtv_nvram_ops kOps = {f_read, f_write, f_flush, f_log};

/* ---- The image ------------------------------------------------------------------------------- */

static void put(uint8_t *at, uint32_t value, int bytes)
{
	int i;

	for (i = 0; i < bytes; i++) {
		at[i] = (uint8_t)(value >> (8 * i));
	}
}

/* What follows a cluster, in both tables: a volume keeps two equal copies. */
static void chain_link(struct fake_disk *f, uint32_t from, uint32_t to)
{
	put(sector_at(f->reserved) + from * 4u, to, 4);
	put(sector_at(f->reserved + f->table) + from * 4u, to, 4);
}

static void entry(uint8_t *e, const char *name, uint8_t attributes, uint32_t start, uint32_t size)
{
	memcpy(e, name, 11);
	e[11] = attributes;
	put(e + 20, start >> 16, 2);
	put(e + 26, start & 0xffffu, 2);
	put(e + 28, size, 4);
}

/*
 * Format the partition with nvram.bin in it, as a volume tools/installer/fat32.py would accept
 * (its read_shape() is run on it by the test).  The root folder is a chain of two clusters (2
 * and 9), so that the core follows a chain for the folder too.  The folder's first cluster
 * holds the volume's name and deleted entries of a file of the same name; its second holds a
 * file of another name and nvram.bin.  With fragmented, the clusters of nvram.bin are every
 * third cluster from the top of the volume, backwards: no two follow each other.
 */
static void format(struct fake_disk *f, uint32_t per_cluster, bool fragmented)
{
	uint32_t file_clusters = DTV_NVRAM_FILE_BYTES / (per_cluster * DTV_NVRAM_SECTOR);
	uint32_t table = F_TABLE;
	uint32_t i;
	uint8_t *b;
	struct fake_disk old = *f;

	/* The image is mapped, not allocated: only what a scenario could have written is
	 * cleared, which is every place the fake and the core write: the tables, the folder's
	 * clusters and the clusters of the file, of the layout before as well as of this one. */
	(void)memset(sector_at(0), 0, (size_t)old.data * DTV_NVRAM_SECTOR);
	for (i = 0u; i < old.chain_length; i++) {
		(void)memset(sector_at(cluster_first(&old, old.chain[i])), 0, (size_t)old.per_cluster * DTV_NVRAM_SECTOR);
	}
	(void)memset(f, 0, sizeof(*f));
	f->per_cluster = per_cluster;
	f->reserved = F_RESERVED;
	f->table = table;
	f->sectors = F_RESERVED + 2u * table + F_CLUSTERS * per_cluster;
	f->data = f->reserved + 2u * table;
	f->chain_length = file_clusters;
	(void)memset(sector_at(0), 0, (size_t)f->data * DTV_NVRAM_SECTOR);
	for (i = 0u; i < file_clusters; i++) {
		f->chain[i] = fragmented ? F_CLUSTERS - 3u * i : 100u + i;
		(void)memset(sector_at(cluster_first(f, f->chain[i])), 0, (size_t)per_cluster * DTV_NVRAM_SECTOR);
	}
	(void)memset(sector_at(cluster_first(f, 2u)), 0, (size_t)per_cluster * DTV_NVRAM_SECTOR);
	(void)memset(sector_at(cluster_first(f, 9u)), 0, (size_t)per_cluster * DTV_NVRAM_SECTOR);

	/* The boot sector, field by field as Microsoft's specification numbers them. */
	b = sector_at(0);
	b[0] = 0xeb;
	b[1] = 0x58;
	b[2] = 0x90;				   /* the jump */
	(void)memcpy(b + 3, "MSWIN4.1", 8u);	   /* the OEM's name */
	put(b + 11, DTV_NVRAM_SECTOR, 2);	   /* bytes a sector */
	b[13] = (uint8_t)per_cluster;		   /* sectors a cluster */
	put(b + 14, f->reserved, 2);		   /* reserved sectors */
	b[16] = 2;				   /* tables */
	b[21] = 0xf8;				   /* the media descriptor */
	put(b + 24, 63u, 2);			   /* sectors a track */
	put(b + 26, 255u, 2);			   /* heads */
	put(b + 32, f->sectors, 4);		   /* sectors of the volume, 32 bits */
	put(b + 36, table, 4);			   /* sectors a table */
	put(b + 40, 0u, 2);			   /* flags: both tables are kept equal */
	put(b + 44, 2u, 4);			   /* the root folder's first cluster */
	put(b + 48, 1u, 2);			   /* the sector of the information about the volume */
	put(b + 50, 6u, 2);			   /* the sector of the copy of this one */
	(void)memcpy(b + 71, "BOOT       ", 11u);  /* the volume's name */
	(void)memcpy(b + 82, "FAT32   ", 8u);	   /* what the volume is, as a reader sees it */
	b[510] = 0x55;
	b[511] = 0xaa;

	chain_link(f, 0u, 0x0ffffff8u); /* the two entries FAT32 keeps for itself */
	chain_link(f, 1u, F_END_OF_CHAIN);
	chain_link(f, 2u, 9u);
	chain_link(f, 9u, F_END_OF_CHAIN);
	entry(sector_at(cluster_first(f, 2)), "BOOT       ", 0x08u, 0u, 0u);
	for (i = 1u; i < 16u * per_cluster; i++) {
		/* deleted entries of files that had the name: never ours */
		entry(sector_at(cluster_first(f, 2)) + i * 32u, "\xe5VRAM   BIN", 0x20u, 0u, 0u);
	}
	entry(sector_at(cluster_first(f, 9)), "KERNEL  IMG", 0x20u, 5000u, 100u);
	for (i = 0u; i < file_clusters; i++) {
		chain_link(f, f->chain[i], i + 1u < file_clusters ? f->chain[i + 1u] : F_END_OF_CHAIN);
	}
	entry(sector_at(cluster_first(f, 9)) + 32u, "NVRAM   BIN", 0x20u, f->chain[0], DTV_NVRAM_FILE_BYTES);
}

/* Where the folder entry of nvram.bin is, for a scenario that changes it. */
static uint8_t *file_entry(struct fake_disk *f)
{
	return sector_at(cluster_first(f, 9)) + 32u;
}

static void file_put(struct fake_disk *f, const uint8_t *content)
{
	uint32_t i;

	for (i = 0u; i < DTV_NVRAM_FILE_SECTORS; i++) {
		memcpy(sector_at(file_sector(f, i)), content + i * DTV_NVRAM_SECTOR, DTV_NVRAM_SECTOR);
	}
}

static void file_get(struct fake_disk *f, uint8_t *out)
{
	uint32_t i;

	for (i = 0u; i < DTV_NVRAM_FILE_SECTORS; i++) {
		memcpy(out + i * DTV_NVRAM_SECTOR, sector_at(file_sector(f, i)), DTV_NVRAM_SECTOR);
	}
}

/* ---- Banks ----------------------------------------------------------------------------------- */

/* What xnu's nvram_set_apple_header() and chrp_checksum() write in the first 32 bytes. */
static void seal_bank(uint8_t *bank)
{
	uint32_t sum = bank[0];
	uint32_t i;

	for (i = 2u; i < DTV_NVRAM_CHRP_HEADER; i++) {
		sum += bank[i];
	}
	while (sum > 0xffu) {
		sum = (sum & 0xffu) + (sum >> 8);
	}
	bank[1] = (uint8_t)sum;
	put(bank + DTV_NVRAM_ADLER_AT, adler32(bank), 4);
}

/*
 * A bank as xnu's serializeVariables() leaves one: the headers, the generation, and in each
 * partition its variables, "name=value" closed by a NUL, the list closed by a NUL.  The bytes
 * no variable uses keep fill, so that two banks of one generation differ.  common and system
 * end with NULL.
 */
static void make_bank(uint8_t *bank, uint32_t generation, uint8_t fill, const char *const *common,
		      const char *const *system)
{
	struct partition parts[2];
	uint32_t p, i;

	(void)memset(bank, 0, DTV_NVRAM_BANK_BYTES);
	bank[0] = DTV_NVRAM_SIG_BANK;
	(void)memcpy(bank + 4, "2nvram", 7u);
	put(bank + 2, 2u, 2); /* the bank's own partition: 32 bytes */
	bank[32] = 0x70;
	(void)memcpy(bank + 36, "2common", 8u);
	put(bank + 34, (0x2000u - 32u) / DTV_NVRAM_BLOCK, 2);
	bank[0x2000] = 0x70;
	(void)memcpy(bank + 0x2004, "2system", 8u);
	put(bank + 0x2002, 0x2000u / DTV_NVRAM_BLOCK, 2);
	put(bank + DTV_NVRAM_GENERATION_AT, generation, 4);
	CHECK(partitions(bank, parts) == 2u);
	for (p = 0u; p < 2u; p++) {
		const char *const *names = p == 0u ? common : system;
		uint32_t at = parts[p].offset;

		for (i = 0u; names[i] != NULL; i++) {
			size_t length = strlen(names[i]) + 1u;

			CHECK(at + length <= parts[p].offset + parts[p].size);
			(void)memcpy(bank + at, names[i], length);
			at += (uint32_t)length;
		}
		(void)memset(bank + at + 1u, fill, parts[p].offset + parts[p].size - at - 1u);
	}
	seal_bank(bank);
	CHECK(dtv_nvram_bank_state(bank) == DTV_NVRAM_KIND_VALID);
}

static const char *const kNone[] = {NULL};
static const char *const kSettings[] = {"SystemAudioVolume=7", "ldm=true", "prev-lang:kbd=fr", NULL};
static const char *const kBootLine[] = {"boot-args=-s debug=0x8", "keep-me=1", NULL};

/* Remember what the disk saw and what was said, to compare with later. */
static void mark(void)
{
	shared->marked_writes = shared->f.writes;
	shared->marked_flushes = shared->f.flushes;
	shared->marked_logs = shared->log_lines;
}

/* How many writes reached the disk since mark(). */
static uint32_t writes_since(void)
{
	return shared->f.writes - shared->marked_writes;
}

/* How many flushes reached the disk since mark(). */
static uint32_t flushes_since(void)
{
	return shared->f.flushes - shared->marked_flushes;
}

/* How many lines were said since mark(). */
static uint32_t lines_since(void)
{
	return shared->log_lines - shared->marked_logs;
}

/* Whether the text needle is somewhere in the bank. */
static bool bank_has(const uint8_t *bank, const char *needle)
{
	size_t length = strlen(needle);
	uint32_t i;

	for (i = 0u; i + length <= DTV_NVRAM_BANK_BYTES; i++) {
		if (same_bytes(bank + i, (const uint8_t *)needle, (uint32_t)length)) {
			return true;
		}
	}
	return false;
}

/* ---- One start of macOS ---------------------------------------------------------------------- */

struct boot {
	struct dtv_nvram_state s;
	uint8_t scratch[DTV_NVRAM_SECTOR];
	uint32_t now_ms;
};

/* The loader handed the file over: the driver starts from its banks. */
static void start_driver(struct boot *b, const uint8_t *file)
{
	uint8_t proxy[DTV_NVRAM_BANK_BYTES];
	uint32_t current = 99u;

	CHECK(dtv_nvram_select(file, proxy, shared->handed, &current) == DTV_NVRAM_OK);
	CHECK(current < DTV_NVRAM_BANKS);
	CHECK(dtv_nvram_bank_state(proxy) == DTV_NVRAM_KIND_VALID);
	CHECK(dtv_nvram_start(&b->s, &kOps, &shared->f, shared->handed, shared->banks, shared->stored,
			      shared->out, current) ==
	      DTV_NVRAM_OK);
	b->s.selected = current;
	b->now_ms = 10000u;
}

/* What xnu does to save: the other bank is selected and written whole (serializeVariables()). */
static void save(struct boot *b, uint32_t generation, uint8_t fill, const char *const *common)
{
	uint8_t image[DTV_NVRAM_BANK_BYTES];

	CHECK(dtv_nvram_select_bank(&b->s, (b->s.selected + 1u) % DTV_NVRAM_BANKS) == DTV_NVRAM_OK);
	make_bank(image, generation, fill, common, kNone);
	CHECK(dtv_nvram_write(&b->s, 0u, image, DTV_NVRAM_BANK_BYTES) == DTV_NVRAM_OK);
}

/* The driver's thread at xnu's sync(): one try, at the time it is. */
static int try_sync(struct boot *b, bool force)
{
	uint32_t wait = 0u;
	int rc;

	(void)dtv_nvram_snapshot(&b->s);
	rc = dtv_nvram_sync(&b->s, b->now_ms, force, &wait, b->scratch);

	CHECK(rc != DTV_NVRAM_EAGAIN || wait <= DTV_NVRAM_WRITE_INTERVAL_MS);
	return rc;
}

/* Let the second pass: the thread comes back when xnu was told to. */
static int settle(struct boot *b)
{
	uint32_t rounds = 0u;

	while (try_sync(b, false) == DTV_NVRAM_EAGAIN) {
		b->now_ms += DTV_NVRAM_WRITE_INTERVAL_MS;
		CHECK(++rounds < 4u);
	}
	return DTV_NVRAM_OK;
}

/* The disk is there: the driver looks for the file once. */
static int attach(struct boot *b, uint64_t first, uint32_t sectors)
{
	return dtv_nvram_attach_disk(&b->s, first, sectors, b->scratch);
}

/* ---- The scenarios --------------------------------------------------------------------------- */

/* The file as the installer writes a new disk: one empty bank and one blank. */
static void new_file(uint8_t *file)
{
	make_bank(file, 1u, 0u, kNone, kNone);
	(void)memset(file + DTV_NVRAM_BANK_BYTES, 0, DTV_NVRAM_BANK_BYTES);
}

/* What the disk holds, read past the core: sector by sector of the file. */
static void disk_file(uint8_t *out)
{
	file_get(&shared->f, out);
}

/* A bank torn by a write that stopped after sectors sectors: the rest is the old bank. */
static void torn_bank(uint8_t *bank, const uint8_t *fresh, const uint8_t *old, uint32_t sectors)
{
	(void)memcpy(bank, fresh, sectors * DTV_NVRAM_SECTOR);
	(void)memcpy(bank + sectors * DTV_NVRAM_SECTOR, old + sectors * DTV_NVRAM_SECTOR,
		     DTV_NVRAM_BANK_BYTES - sectors * DTV_NVRAM_SECTOR);
}

/* --- The file in its volume ------------------------------------------------------------------- */

/* The builder's image at 1, 8 and 64 sectors a cluster, the file fragmented or in one piece. */
static void test_the_image_the_builder_lays_out(void)
{
	struct fake_disk *f = &shared->f;
	uint32_t shape[3] = {1u, 8u, 64u};
	uint32_t k, i;

	for (k = 0u; k < 3u; k++) {
		struct dtv_nvram_place place;
		uint8_t scratch[DTV_NVRAM_SECTOR];

		format(f, shape[k], k == 1u);
		f->reads = 0u;
		CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors, scratch, &place) == DTV_NVRAM_OK);
		CHECK(place.clusters == DTV_NVRAM_FILE_SECTORS / shape[k]);
		CHECK(place.first_cluster == f->chain[0]);
		CHECK(place.cluster_sectors == shape[k]);
		for (i = 0u; i < place.clusters; i++) {
			CHECK(place.first[i] == cluster_first(f, f->chain[i]));
		}
		/* It reads the boot sector, a few sectors of the folder, the table and little
		 * more: never the file, never the whole volume. */
		CHECK(f->reads < 4096u + 4u * place.clusters);
	}
}

/* Every shape of volume and file that is not ours is refused, and nothing is read outside
 * the partition. */
static void test_what_is_not_the_file_is_refused(void)
{
	struct fake_disk *f = &shared->f;
	struct dtv_nvram_place place;
	uint8_t scratch[DTV_NVRAM_SECTOR], file[DTV_NVRAM_FILE_BYTES];
	uint32_t i, k, reads;

	format(f, 8u, true);
	new_file(file);
	file_put(f, file);
	CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors, scratch, &place) == DTV_NVRAM_OK);

	/* Short, and long: a file of the name that is not exactly 32768 bytes. */
	for (k = 0u; k < 2u; k++) {
		put(file_entry(f) + 28, k == 0u ? DTV_NVRAM_FILE_BYTES - 1u : DTV_NVRAM_FILE_BYTES + 512u, 4);
		CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors, scratch, &place) == DTV_NVRAM_ENOENT);
		CHECK(place.clusters == 0u);
	}
	put(file_entry(f) + 28, DTV_NVRAM_FILE_BYTES, 4);

	/* No file: the entry is deleted, or named otherwise. */
	file_entry(f)[0] = 0xe5u;
	CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors, scratch, &place) == DTV_NVRAM_ENOENT);
	file_entry(f)[0] = 'N';
	file_entry(f)[7] = 'X';
	CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors, scratch, &place) == DTV_NVRAM_ENOENT);
	file_entry(f)[7] = ' ';
	/* A folder or the volume's name under that name is not the file. */
	file_entry(f)[11] = 0x10u;
	CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors, scratch, &place) == DTV_NVRAM_ENOENT);
	file_entry(f)[11] = 0x20u;

	/* The chain is broken: it ends too soon, it runs on past the file, or it leaves the
	 * volume.  Nothing of another file may be taken for ours. */
	chain_link(f, f->chain[0], 0x0fffffffu);
	CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors, scratch, &place) == DTV_NVRAM_ENOENT);
	chain_link(f, f->chain[0], f->chain[1u]);
	chain_link(f, f->chain[f->chain_length - 1u], f->chain[0]);
	CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors, scratch, &place) == DTV_NVRAM_ENOENT);
	chain_link(f, f->chain[f->chain_length - 1u], F_END_OF_CHAIN);
	/* A cluster past the last of the volume. */
	chain_link(f, f->chain[f->chain_length - 2u], F_CLUSTERS + 2u);
	CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors, scratch, &place) == DTV_NVRAM_ENOENT);
	chain_link(f, f->chain[f->chain_length - 2u], f->chain[f->chain_length - 1u]);
	/* A cluster that does not exist at all. */
	chain_link(f, f->chain[1u], 1u);
	CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors, scratch, &place) == DTV_NVRAM_ENOENT);
	chain_link(f, f->chain[1u], f->chain[2u]);

	/* The volume itself: no signature, not 512 bytes a sector, a 16-bit FAT, one table
	 * said to be the live one, a cluster of 128 sectors, a volume larger than the
	 * partition. */
	{
		uint8_t *b = sector_at(0);

		b[510] = 0u;
		CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors, scratch, &place) == DTV_NVRAM_ENOENT);
		b[510] = 0x55u;
		put(b + 11, 4096u, 2);
		CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors, scratch, &place) == DTV_NVRAM_ENOENT);
		put(b + 11, DTV_NVRAM_SECTOR, 2);
		b[13] = 128u;
		CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors, scratch, &place) == DTV_NVRAM_ENOENT);
		b[13] = 3u;
		CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors, scratch, &place) == DTV_NVRAM_ENOENT);
		b[13] = 8u;
		put(b + 22, 100u, 2);
		CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors, scratch, &place) == DTV_NVRAM_ENOENT);
		put(b + 22, 0u, 2);
		put(b + 40, 0x0080u, 2);
		CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors, scratch, &place) == DTV_NVRAM_ENOENT);
		put(b + 40, 0u, 2);
		CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors - 1u, scratch, &place) == DTV_NVRAM_ENOENT);
		CHECK(dtv_nvram_find_file(&kOps, f, 0u, 0u, scratch, &place) == DTV_NVRAM_ENOENT);
	}

	/* The partition does not begin at sector 0 of the disk. */
	(void)memset(scratch, 0, sizeof(scratch));
	CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors, scratch, &place) == DTV_NVRAM_OK);
	CHECK(dtv_nvram_find_file(&kOps, f, 2048u, f->sectors, scratch, &place) == DTV_NVRAM_ENOENT);

	/* The disk that does not answer. */
	f->unreadable = true;
	CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors, scratch, &place) == DTV_NVRAM_EIO);
	f->unreadable = false;
	/* A read that fails along the way: the table, say. */
	/* ... and each of its reads in turn: the boot sector, the folder's sectors, then
	 * the entries of the two chains in both tables.  Whichever fails, the answer is
	 * that the disk did not read, never that the file is missing. */
	f->reads = 0u;
	CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors, scratch, &place) == DTV_NVRAM_OK);
	reads = f->reads;
	CHECK(reads > 2u);
	for (k = 1u; k <= reads; k++) {
		/* the k-th read from here fails: the count goes on growing after each try */
		f->fail_read = f->reads + k;
		(void)memset(&place, 0x5a, sizeof(place));
		CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors, scratch, &place) == DTV_NVRAM_EIO);
		CHECK(place.clusters == 0u && place.first_cluster == 0u && place.first[0] == 0u);
	}
	f->fail_read = 0u;
	/* The two tables differ: the volume is not one the file can be found in. */
	{
		uint8_t *second = sector_at(f->reserved + f->table) + f->chain[0] * 4u;

		second[0] ^= 0x0fu;
		CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors, scratch, &place) == DTV_NVRAM_EBADMSG);
		CHECK(place.clusters == 0u);
		second[0] ^= 0x0fu;
		/* And on the folder's chain as well as on the file's. */
		{
			uint8_t *folder_second = sector_at(f->reserved + f->table) + 2u * 4u;

			folder_second[0] ^= 0x10u;
			CHECK(dtv_nvram_find_file(&kOps, f, 0u, f->sectors, scratch, &place) == DTV_NVRAM_EBADMSG);
			folder_second[0] ^= 0x10u;
		}
	}
	(void)i;
}

/* --- The banks, as the loader sees them ------------------------------------------------------- */

static void test_two_valid_banks_the_newest_wins(void)
{
	uint8_t file[DTV_NVRAM_FILE_BYTES], proxy[DTV_NVRAM_BANK_BYTES], banks[DTV_NVRAM_FILE_BYTES];
	uint32_t current;

	make_bank(file, 5u, 0x11u, kNone, kNone);
	make_bank(file + DTV_NVRAM_BANK_BYTES, 9u, 0x22u, kNone, kNone);
	CHECK(dtv_nvram_bank_state(file) == DTV_NVRAM_KIND_VALID);
	CHECK(dtv_nvram_generation(file) == 5u);
	CHECK(dtv_nvram_newest(file) == 1);
	CHECK(dtv_nvram_select(file, proxy, banks, &current) == DTV_NVRAM_OK && current == 1u);
	CHECK(same_bytes(proxy, file + DTV_NVRAM_BANK_BYTES, DTV_NVRAM_BANK_BYTES));
	CHECK(same_bytes(banks, file, DTV_NVRAM_FILE_BYTES));

	/* The other way round. */
	make_bank(file, 9u, 0x11u, kNone, kNone);
	make_bank(file + DTV_NVRAM_BANK_BYTES, 5u, 0x22u, kNone, kNone);
	CHECK(dtv_nvram_newest(file) == 0);
	CHECK(dtv_nvram_select(file, proxy, banks, &current) == DTV_NVRAM_OK && current == 0u);
	CHECK(proxy[0x100] == 0x11u);
}

static void test_a_torn_newest_bank_the_whole_one_is_taken(void)
{
	uint8_t file[DTV_NVRAM_FILE_BYTES], older[DTV_NVRAM_BANK_BYTES], fresh[DTV_NVRAM_BANK_BYTES];
	uint8_t proxy[DTV_NVRAM_BANK_BYTES], banks[DTV_NVRAM_FILE_BYTES];
	uint32_t current = 99u, cut;

	/* Bank 0 holds generation 4.  Bank 1 held generation 3 and was being written over with
	 * generation 5 when the power went: its first sectors are the new bank, the rest the
	 * old one.  A write that stopped anywhere before its last sector leaves a torn bank,
	 * and the whole one is taken; the torn one is blanked for the kernel, which would
	 * take its header for a bank in use. */
	for (cut = 0u; cut < F_BANK_SECTORS; cut++) {
		make_bank(file, 4u, 0x44u, kSettings, kNone);
		make_bank(older, 3u, 0x33u, kNone, kNone);
		make_bank(fresh, 5u, 0x55u, kNone, kNone);
		torn_bank(file + DTV_NVRAM_BANK_BYTES, fresh, older, cut);
		if (cut == 0u) {
			/* Nothing of the new write reached the disk: bank 1 is the old one. */
			CHECK(dtv_nvram_bank_state(file + DTV_NVRAM_BANK_BYTES) == DTV_NVRAM_KIND_VALID);
			CHECK(dtv_nvram_newest(file) == 0);
		} else {
			CHECK(dtv_nvram_bank_state(file + DTV_NVRAM_BANK_BYTES) == DTV_NVRAM_KIND_TORN);
			CHECK(dtv_nvram_newest(file) == 0);
		}
		CHECK(dtv_nvram_select(file, proxy, banks, &current) == DTV_NVRAM_OK && current == 0u);
		CHECK(dtv_nvram_bank_state(proxy) == DTV_NVRAM_KIND_VALID && proxy[0x100] == 0x44u);
		CHECK(same_bytes(proxy, file, DTV_NVRAM_BANK_BYTES));
		CHECK(same_bytes(banks, file, DTV_NVRAM_BANK_BYTES));
	}
	/* The write that reached its last sector is whole: the new bank is the current one. */
	make_bank(file, 4u, 0x44u, kNone, kNone);
	torn_bank(file + DTV_NVRAM_BANK_BYTES, fresh, older, F_BANK_SECTORS);
	CHECK(dtv_nvram_bank_state(file + DTV_NVRAM_BANK_BYTES) == DTV_NVRAM_KIND_VALID);
	CHECK(dtv_nvram_newest(file) == 1);
	CHECK(dtv_nvram_select(file, proxy, banks, &current) == DTV_NVRAM_OK && current == 1u);
	CHECK(proxy[0x100] == 0x55u);
}

static void test_both_torn_or_blank_gives_no_bank(void)
{
	uint8_t file[DTV_NVRAM_FILE_BYTES], fresh[DTV_NVRAM_BANK_BYTES], proxy[DTV_NVRAM_BANK_BYTES];
	uint8_t banks[DTV_NVRAM_FILE_BYTES];
	uint32_t current = 99u;

	(void)memset(banks, 0x5a, sizeof(banks));
	(void)memset(proxy, 0x5a, sizeof(proxy));
	make_bank(file, 3u, 0x11u, kNone, kNone);
	make_bank(fresh, 4u, 0x22u, kNone, kNone);
	torn_bank(file, fresh, file, 7u);
	torn_bank(file + DTV_NVRAM_BANK_BYTES, fresh, file + DTV_NVRAM_BANK_BYTES, 20u);
	CHECK(dtv_nvram_newest(file) < 0);
	CHECK(dtv_nvram_select(file, proxy, banks, &current) == DTV_NVRAM_EINVAL);
	CHECK(current == 99u && banks[0] == 0x5au && proxy[0] == 0x5au);

	(void)memset(file, 0, sizeof(file));
	CHECK(dtv_nvram_newest(file) < 0);
	(void)memset(file, 0xff, sizeof(file));
	CHECK(dtv_nvram_newest(file) < 0);
	/* The name of the format 1, a broken header checksum and a broken signature. */
	make_bank(file, 1u, 0u, kNone, kNone);
	(void)memcpy(file + 4, "nvram", 6u);
	CHECK(dtv_nvram_bank_state(file) == DTV_NVRAM_KIND_BLANK);
	make_bank(file, 1u, 0u, kNone, kNone);
	file[1] ^= 1u;
	CHECK(dtv_nvram_bank_state(file) == DTV_NVRAM_KIND_BLANK);
	make_bank(file, 1u, 0u, kNone, kNone);
	file[0] ^= 0xffu;
	CHECK(dtv_nvram_bank_state(file) == DTV_NVRAM_KIND_BLANK);
	/* A bank of the format 1 with its name back is one of the format 1: the core reads
	 * only the format 2, which tools/adt writes. */
}

static void test_a_new_file_and_the_wrap_of_the_generation(void)
{
	uint8_t file[DTV_NVRAM_FILE_BYTES], proxy[DTV_NVRAM_BANK_BYTES], banks[DTV_NVRAM_FILE_BYTES];
	uint32_t current;

	new_file(file);
	CHECK(dtv_nvram_newest(file) == 0);
	CHECK(dtv_nvram_bank_state(file + DTV_NVRAM_BANK_BYTES) == DTV_NVRAM_KIND_BLANK);
	CHECK(dtv_nvram_select(file, proxy, banks, &current) == DTV_NVRAM_OK && current == 0u);

	/* The generation wraps: xnu compares the plain 32 bits (findCurrentBank()), so the
	 * bank that came back to 0 loses against the one at 0xffffffff.  It is xnu's rule,
	 * and the core keeps it: the kernel applies it again when the controller registers. */
	make_bank(file, 0xffffffffu, 0x11u, kNone, kNone);
	make_bank(file + DTV_NVRAM_BANK_BYTES, 0u, 0x22u, kNone, kNone);
	CHECK(dtv_nvram_newest(file) == 0);
	/* Two of one generation: the last is the current one, as xnu takes it. */
	make_bank(file, 7u, 0x11u, kNone, kNone);
	CHECK(dtv_nvram_newest(file) == 0);
	make_bank(file + DTV_NVRAM_BANK_BYTES, 7u, 0x22u, kNone, kNone);
	CHECK(dtv_nvram_newest(file) == 1);
}

/* --- What is not stored ----------------------------------------------------------------------- */

static void test_the_boot_line_is_never_kept(void)
{
	struct boot b;
	uint8_t file[DTV_NVRAM_FILE_BYTES], image[DTV_NVRAM_BANK_BYTES], back[DTV_NVRAM_BANK_BYTES];
	const char *const boot[] = {"boot-args=-s debug=0x8", "keep-me=1", "boot-command=diag", NULL};
	const char *const system[] = {"security-mode=unsafe", "ldm=true", "nonce-seeds=\x01\x02", NULL};

	CHECK(dtv_nvram_refused_name("boot-args"));
	CHECK(dtv_nvram_refused_name("com.apple.System.boot-nonce"));
	CHECK(dtv_nvram_refused_name("csr-active-config"));
	CHECK(!dtv_nvram_refused_name("ldm"));
	CHECK(dtv_nvram_refused_name("7C436110-AB2A-4BBB-A880-FE41995C9F82:boot-args"));
	CHECK(dtv_nvram_refused_name("7c436110-ab2a-4bbb-a880-fe41995c9f82:com.apple.System.boot-nonce"));
	CHECK(dtv_nvram_refused_name("7C436110-AB2A-4BBB-A880-FE41995C9F82:fmm-mobileme-token-FMM-BridgeHasAccount"));
	CHECK(!dtv_nvram_refused_name("7C436110-AB2A-4BBB-A880-FE41995C9F82:ldm"));
	CHECK(!dtv_nvram_refused_name("7C436110-AB2A-4BBB-A880-FE41995C9F82"));
	CHECK(!dtv_nvram_refused_name("7C436110-AB2A-4BBB-A880-FE41995C9F8:boot-args"));
	CHECK(!dtv_nvram_refused_name("boot-args-extra"));
	CHECK(!dtv_nvram_refused_name("xboot-args"));
	CHECK(!dtv_nvram_refused_name("Boot-args"));
	CHECK(!dtv_nvram_refused_name(""));
	CHECK(!dtv_nvram_refused_name(NULL));

	new_file(file);
	start_driver(&b, file);
	/* A save that carries the boot line: what xnu writes, whole. */
	CHECK(dtv_nvram_select_bank(&b.s, 1u) == DTV_NVRAM_OK);
	make_bank(image, 2u, 0x33u, boot, system);
	CHECK(dtv_nvram_write(&b.s, 0u, image, DTV_NVRAM_BANK_BYTES) == DTV_NVRAM_OK);
	/* What macOS reads back is a bank it accepts, with its generation and without them. */
	CHECK(dtv_nvram_read(&b.s, 0u, back, DTV_NVRAM_BANK_BYTES) == DTV_NVRAM_OK);
	CHECK(dtv_nvram_bank_state(back) == DTV_NVRAM_KIND_VALID);
	CHECK(dtv_nvram_generation(back) == 2u);
	CHECK(!bank_has(back, "boot-args="));
	CHECK(!bank_has(back, "boot-command="));
	CHECK(!bank_has(back, "security-mode="));
	CHECK(!bank_has(back, "nonce-seeds="));
	CHECK(bank_has(back, "keep-me=1"));
	CHECK(bank_has(back, "ldm=true"));
	CHECK(b.s.refused == 4u);
	CHECK(shared->log_lines == 4u); /* one line a name */
}

/* The password of the Wi-Fi is in current-network: neither a save nor a file of before keeps it. */
static void test_the_secrets_are_never_kept(void)
{
	struct boot b;
	uint8_t file[DTV_NVRAM_FILE_BYTES], image[DTV_NVRAM_BANK_BYTES], back[DTV_NVRAM_BANK_BYTES];
	uint8_t disk[DTV_NVRAM_FILE_BYTES];
	const char *const common[] = {"36C28AB5-6566-4C50-9EBD-CBB920F83843:current-network=hunter2",
				      "keep-me=1", NULL};
	const char *const system[] = {"preferred-networks=hunter2", "ldm=true",
				      "fmm-mobileme-token-FMM=hunter2", "current-network=hunter2", NULL};

	new_file(file);
	start_driver(&b, file);
	CHECK(dtv_nvram_select_bank(&b.s, 1u) == DTV_NVRAM_OK);
	make_bank(image, 2u, 0x33u, common, system);
	CHECK(dtv_nvram_write(&b.s, 0u, image, DTV_NVRAM_BANK_BYTES) == DTV_NVRAM_OK);
	CHECK(dtv_nvram_read(&b.s, 0u, back, DTV_NVRAM_BANK_BYTES) == DTV_NVRAM_OK);
	CHECK(dtv_nvram_bank_state(back) == DTV_NVRAM_KIND_VALID);
	CHECK(!bank_has(back, "hunter2"));
	CHECK(bank_has(back, "keep-me=1"));
	CHECK(bank_has(back, "ldm=true"));
	CHECK(b.s.refused == 4u);

	/* A file that a version of before wrote with them: cleaned at the first start. */
	(void)memcpy(file + DTV_NVRAM_BANK_BYTES, image, DTV_NVRAM_BANK_BYTES);
	format(&shared->f, 8u, true);
	file_put(&shared->f, file);
	start_driver(&b, file);
	CHECK(b.s.refused == 4u);
	CHECK(dtv_nvram_dirty(&b.s));
	CHECK(attach(&b, 0u, shared->f.sectors) == DTV_NVRAM_OK);
	CHECK(settle(&b) == DTV_NVRAM_OK);
	disk_file(disk);
	CHECK(dtv_nvram_bank_state(disk + DTV_NVRAM_BANK_BYTES) == DTV_NVRAM_KIND_VALID);
	CHECK(dtv_nvram_generation(disk + DTV_NVRAM_BANK_BYTES) == 2u);
	CHECK(!bank_has(disk + DTV_NVRAM_BANK_BYTES, "hunter2"));
	CHECK(bank_has(disk + DTV_NVRAM_BANK_BYTES, "keep-me=1"));
	CHECK(!dtv_nvram_dirty(&b.s));
}

/* A power cut that left no whole bank: the start has the empty bank of its tree, and the file,
 * which holds nothing any more, is written anew at the next save. */
static void test_a_file_with_no_whole_bank_is_written_anew(void)
{
	struct boot b;
	uint8_t tree[DTV_NVRAM_FILE_BYTES], file[DTV_NVRAM_FILE_BYTES], disk[DTV_NVRAM_FILE_BYTES];

	new_file(tree);
	make_bank(file, 20u, 0x20u, kNone, kNone);
	make_bank(file + DTV_NVRAM_BANK_BYTES, 21u, 0x21u, kNone, kNone);
	(void)memset(file, 0, 3u * DTV_NVRAM_SECTOR);
	(void)memset(file + DTV_NVRAM_BANK_BYTES + 0x1000, 0xff, DTV_NVRAM_SECTOR);
	CHECK(dtv_nvram_newest(file) < 0);
	format(&shared->f, 8u, true);
	file_put(&shared->f, file);
	start_driver(&b, tree);
	CHECK(attach(&b, 0u, shared->f.sectors) == DTV_NVRAM_OK);
	save(&b, 2u, 0x44u, kNone);
	CHECK(settle(&b) == DTV_NVRAM_OK);
	disk_file(disk);
	CHECK(dtv_nvram_newest(disk) == 1);
	CHECK(dtv_nvram_generation(disk + DTV_NVRAM_BANK_BYTES) == 2u);
	CHECK(dtv_nvram_bank_state(disk) == DTV_NVRAM_KIND_VALID);
	/* A whole bank of another disk is still another disk's. */
	make_bank(file, 20u, 0x20u, kNone, kNone);
	file_put(&shared->f, file);
	start_driver(&b, tree);
	CHECK(attach(&b, 0u, shared->f.sectors) == DTV_NVRAM_EBADMSG);
}

/* --- Reading and writing the banks, as xnu asks ----------------------------------------------- */

static void test_reads_and_writes_stay_inside_the_bank(void)
{
	struct boot b;
	uint8_t file[DTV_NVRAM_FILE_BYTES], out[DTV_NVRAM_BANK_BYTES];
	struct partition parts[2];
	uint32_t i;

	new_file(file);
	start_driver(&b, file);
	CHECK(dtv_nvram_select_bank(&b.s, 2u) == DTV_NVRAM_EINVAL);
	CHECK(dtv_nvram_read(&b.s, 0u, out, DTV_NVRAM_BANK_BYTES) == DTV_NVRAM_OK);
	CHECK(same_bytes(out, file, DTV_NVRAM_BANK_BYTES));
	CHECK(dtv_nvram_read(&b.s, DTV_NVRAM_BANK_BYTES - 4u, out, 8u) == DTV_NVRAM_EINVAL);
	CHECK(dtv_nvram_read(&b.s, DTV_NVRAM_BANK_BYTES, out, 1u) == DTV_NVRAM_EINVAL);
	CHECK(dtv_nvram_read(&b.s, 0u, out, 0u) == DTV_NVRAM_EINVAL);
	CHECK(dtv_nvram_read(&b.s, 0u, NULL, 4u) == DTV_NVRAM_EINVAL);
	CHECK(dtv_nvram_read(&b.s, 0u, out, DTV_NVRAM_BANK_BYTES + 1u) == DTV_NVRAM_EINVAL);
	CHECK(dtv_nvram_write(&b.s, DTV_NVRAM_BANK_BYTES - 1u, out, 2u) == DTV_NVRAM_EINVAL);
	CHECK(dtv_nvram_write(&b.s, 0u, NULL, 4u) == DTV_NVRAM_EINVAL);
	/* The blank bank reads as zeros, and a whole write to it is a bank. */
	CHECK(dtv_nvram_select_bank(&b.s, 1u) == DTV_NVRAM_OK);
	CHECK(dtv_nvram_read(&b.s, 0u, out, DTV_NVRAM_BANK_BYTES) == DTV_NVRAM_OK);
	for (i = 0u; i < DTV_NVRAM_BANK_BYTES; i++) {
		CHECK(out[i] == 0u);
	}
	/* A write of part of a bank is no save: nothing is taken out of it, and what it
	 * writes is what is read. */
	CHECK(partitions(file, parts) == 2u);
	CHECK(dtv_nvram_write(&b.s, 0u, file, 64u) == DTV_NVRAM_OK);
	CHECK(dtv_nvram_read(&b.s, 0u, out, 64u) == DTV_NVRAM_OK && same_bytes(out, file, 64u));
	CHECK(dtv_nvram_read(&b.s, 64u, out, 4u) == DTV_NVRAM_OK && out[0] == 0u);
}

/* --- The write path --------------------------------------------------------------------------- */

/*
 * A bank is written whole and flushed before any other is: one flush a bank, however many
 * transfers the clusters of the file take (32 at one sector a cluster, 1 at 64).  And no
 * transfer ever left the file or crossed one of its clusters (the fake refuses both).
 */
static void banks_written(uint32_t banks, uint32_t transfers_at_least, uint32_t transfers_at_most)
{
	CHECK(flushes_since() == banks);
	CHECK(writes_since() >= banks * transfers_at_least);
	CHECK(writes_since() <= banks * transfers_at_most);
	CHECK(shared->f.writes_outside == 0u);
}

static void test_a_new_disk_from_one_start_to_the_next(void)
{
	struct boot b;
	uint8_t file[DTV_NVRAM_FILE_BYTES], on_disk[DTV_NVRAM_FILE_BYTES], fresh[DTV_NVRAM_BANK_BYTES];
	uint32_t shape[3] = {1u, 8u, 64u};
	uint32_t k;

	for (k = 0u; k < 3u; k++) {
		struct fake_disk *f = &shared->f;
		/* The transfers a bank takes: its 32 sectors, by clusters (a cluster of 64
		 * sectors holds the whole file, so a bank is one transfer). */
		uint32_t transfers_a_bank = shape[k] >= F_BANK_SECTORS ? 1u : F_BANK_SECTORS / shape[k];

		format(f, shape[k], k == 1u);
		new_file(file);
		file_put(f, file);
		mark();

		/* The first start.  macOS saves before the disk is there: nothing is written. */
		start_driver(&b, file);
		save(&b, 2u, 0x11u, kSettings);
		CHECK(dtv_nvram_dirty(&b.s));
		CHECK(try_sync(&b, true) == DTV_NVRAM_OK);
		banks_written(0u, 0u, 0u);
		/* The disk comes: the file is ours, and what was saved reaches it. */
		CHECK(attach(&b, 0u, f->sectors) == DTV_NVRAM_OK);
		CHECK(b.s.file_state == DTV_NVRAM_FILE_OPEN);
		CHECK(settle(&b) == DTV_NVRAM_OK);
		banks_written(1u, transfers_a_bank, transfers_a_bank);
		CHECK(!dtv_nvram_dirty(&b.s));
		/* The bank of the start is as it was: the other one was written. */
		disk_file(on_disk);
		CHECK(same_bytes(on_disk, file, DTV_NVRAM_BANK_BYTES));
		make_bank(fresh, 2u, 0x11u, kSettings, kNone);
		CHECK(same_bytes(on_disk + DTV_NVRAM_BANK_BYTES, fresh, DTV_NVRAM_BANK_BYTES));
		CHECK(dtv_nvram_newest(on_disk) == 1);
		/* A second save goes to the other bank. */
		b.now_ms += DTV_NVRAM_WRITE_INTERVAL_MS;
		save(&b, 3u, 0x22u, kNone);
		CHECK(settle(&b) == DTV_NVRAM_OK);
		banks_written(2u, transfers_a_bank, transfers_a_bank);
		disk_file(on_disk);
		CHECK(dtv_nvram_newest(on_disk) == 0);

		/* The next start: the values are there, and nothing is written on its own. */
		start_driver(&b, on_disk);
		CHECK(dtv_nvram_newest(shared->handed) == 0);
		CHECK(shared->handed[0x100] == 0x22u);
		CHECK(attach(&b, 0u, f->sectors) == DTV_NVRAM_OK);
		CHECK(settle(&b) == DTV_NVRAM_OK);
		banks_written(2u, transfers_a_bank, transfers_a_bank);
		save(&b, 4u, 0x44u, kNone);
		CHECK(settle(&b) == DTV_NVRAM_OK);
		banks_written(3u, transfers_a_bank, transfers_a_bank);
		disk_file(on_disk);
		CHECK(dtv_nvram_newest(on_disk) == 1);
		CHECK(on_disk[DTV_NVRAM_BANK_BYTES + 0x100] == 0x44u);
	}
}

static void test_the_file_of_another_disk_or_none(void)
{
	struct boot b;
	uint8_t file[DTV_NVRAM_FILE_BYTES];
	struct fake_disk *f = &shared->f;

	/* The disk holds the NVRAM of another machine: a file of the same shape whose banks
	 * are not the ones this start was handed. */
	format(f, 8u, false);
	make_bank(file, 8u, 0x11u, kNone, kNone);
	make_bank(file + DTV_NVRAM_BANK_BYTES, 9u, 0x22u, kNone, kNone);
	file_put(f, file);
	start_driver(&b, file);
	/* ... which this start did not come from: the loader handed over a file of its own. */
	new_file(file);
	(void)memcpy(shared->handed, file, DTV_NVRAM_FILE_BYTES);
	mark();
	CHECK(attach(&b, 0u, f->sectors) == DTV_NVRAM_EBADMSG);
	CHECK(b.s.file_state == DTV_NVRAM_FILE_FAILED);
	CHECK(lines_since() == 1u);
	save(&b, 2u, 0x33u, kNone);
	CHECK(settle(&b) == DTV_NVRAM_OK);
	banks_written(0u, 0u, 0u);
	/* Asking again changes nothing, and says nothing more. */
	CHECK(attach(&b, 0u, f->sectors) == DTV_NVRAM_EBADMSG);
	CHECK(lines_since() == 1u);

	/* No file at all. */
	format(f, 8u, false);
	file_entry(f)[0] = 0xe5u; /* deleted */
	new_file(file);
	start_driver(&b, file);
	mark();
	CHECK(attach(&b, 0u, f->sectors) == DTV_NVRAM_ENOENT);
	CHECK(b.s.file_state == DTV_NVRAM_FILE_MISSING);
	CHECK(lines_since() == 1u);
	save(&b, 2u, 0x33u, kNone);
	CHECK(settle(&b) == DTV_NVRAM_OK);
	banks_written(0u, 0u, 0u);
	CHECK(attach(&b, 0u, f->sectors) == DTV_NVRAM_ENOENT);
	CHECK(lines_since() == 1u);
	/* The changes are still in memory, for as long as macOS runs. */
	CHECK(dtv_nvram_read(&b.s, 0x100, file, 1u) == DTV_NVRAM_OK && file[0] == 0x33u);

	/* A disk that does not answer when it is looked for.  That is no verdict on the file:
	 * nothing is written, the file is not given up, and asking again is allowed. */
	format(f, 8u, false);
	new_file(file);
	file_put(f, file);
	start_driver(&b, file);
	mark();
	f->unreadable = true;
	CHECK(attach(&b, 0u, f->sectors) == DTV_NVRAM_EIO);
	CHECK(b.s.file_state == DTV_NVRAM_FILE_NONE);
	CHECK(lines_since() == 1u);
	f->unreadable = false;
	/* The disk is back: the file is found, and it is ours. */
	CHECK(attach(&b, 0u, f->sectors) == DTV_NVRAM_OK);
	CHECK(b.s.file_state == DTV_NVRAM_FILE_OPEN);
	banks_written(0u, 0u, 0u);

	/* A bank the loader blanked is a torn bank on the disk, as the firmware loaded it: the
	 * file is ours all the same, and that bank is left alone until macOS writes it. */
	format(f, 8u, false);
	make_bank(file, 4u, 0x44u, kSettings, kNone);
	make_bank(file + DTV_NVRAM_BANK_BYTES, 9u, 0x55u, kNone, kNone);
	torn_bank(file + DTV_NVRAM_BANK_BYTES, file + DTV_NVRAM_BANK_BYTES, file, 17u);
	file_put(f, file);
	start_driver(&b, file);
	mark();
	CHECK(dtv_nvram_bank_state(shared->handed + DTV_NVRAM_BANK_BYTES) == DTV_NVRAM_KIND_BLANK);
	CHECK(attach(&b, 0u, f->sectors) == DTV_NVRAM_OK);
	CHECK(settle(&b) == DTV_NVRAM_OK);
	banks_written(0u, 0u, 0u);
	/* macOS writes that bank: the torn one goes, whole. */
	save(&b, 5u, 0x66u, kNone);
	CHECK(settle(&b) == DTV_NVRAM_OK);
	banks_written(1u, 1u, 4u);
	disk_file(file);
	CHECK(dtv_nvram_bank_state(file + DTV_NVRAM_BANK_BYTES) == DTV_NVRAM_KIND_VALID);
}

static void test_changes_in_a_burst_are_written_once(void)
{
	struct boot b;
	uint8_t file[DTV_NVRAM_FILE_BYTES];
	struct fake_disk *f = &shared->f;

	format(f, 64u, false); /* a bank in one transfer: the count is the count of banks */
	new_file(file);
	file_put(f, file);
	start_driver(&b, file);
	CHECK(attach(&b, 0u, f->sectors) == DTV_NVRAM_OK);
	CHECK(settle(&b) == DTV_NVRAM_OK);
	mark();
	banks_written(0u, 0u, 0u);
	shared->last_order[0] = shared->last_order[1] = 0u;

	/* The first save is written at once. */
	save(&b, 2u, 0x11u, kNone);
	CHECK(try_sync(&b, false) == DTV_NVRAM_OK);
	banks_written(1u, 1u, 1u);
	/* Two more inside the same second: both wait, and nothing more reaches the disk. */
	b.now_ms += 100u;
	save(&b, 3u, 0x22u, kNone);
	CHECK(try_sync(&b, false) == DTV_NVRAM_EAGAIN);
	b.now_ms += 300u;
	save(&b, 4u, 0x33u, kNone);
	CHECK(try_sync(&b, false) == DTV_NVRAM_EAGAIN);
	banks_written(1u, 1u, 1u);
	/* The second over: both banks that changed are written, the older generation first. */
	b.now_ms += 600u;
	CHECK(try_sync(&b, false) == DTV_NVRAM_OK);
	banks_written(3u, 1u, 1u);
	CHECK(b.s.coalesced == 2u);
	CHECK(shared->last_order[0] == 3u && shared->last_order[1] == 4u);
	disk_file(file);
	CHECK(dtv_nvram_newest(file) == (int)b.s.selected);
	/* The system stops before the second is over: what is pending goes now. */
	b.now_ms += 100u;
	save(&b, 5u, 0x44u, kNone);
	CHECK(try_sync(&b, false) == DTV_NVRAM_EAGAIN);
	CHECK(try_sync(&b, true) == DTV_NVRAM_OK);
	banks_written(4u, 1u, 1u);
	/* The clock wraps: a save just after is still kept a second from the last one. */
	b.s.last_write_ms = 0xfffffff0u;
	b.now_ms = 4u;
	save(&b, 6u, 0x55u, kNone);
	CHECK(try_sync(&b, false) == DTV_NVRAM_EAGAIN);
	b.now_ms = 0x3e8u;
	CHECK(try_sync(&b, false) == DTV_NVRAM_OK);
	banks_written(5u, 1u, 1u);
}

static void test_a_failed_write_or_flush_stops_the_writing(void)
{
	struct boot b;
	uint8_t file[DTV_NVRAM_FILE_BYTES];
	struct fake_disk *f = &shared->f;
	uint32_t k;

	for (k = 0u; k < 2u; k++) {
		format(f, 64u, false);
		new_file(file);
		file_put(f, file);
		start_driver(&b, file);
		CHECK(attach(&b, 0u, f->sectors) == DTV_NVRAM_OK);
		mark();
		/* k = 0: the transfer itself fails; k = 1: it goes through and the flush fails. */
		f->fail_write = k == 0u ? f->attempts + 1u : 0u;
		f->fail_flush = k == 1u;
		save(&b, 2u, 0x11u, kNone);
		CHECK(try_sync(&b, true) == DTV_NVRAM_EIO);
		CHECK(b.s.file_state == DTV_NVRAM_FILE_FAILED);
		CHECK(lines_since() == 1u);
		/* Nothing is written any more, and the changes stay in memory. */
		f->fail_write = 0u;
		f->fail_flush = false;
		save(&b, 3u, 0x22u, kNone);
		CHECK(settle(&b) == DTV_NVRAM_OK);
		banks_written(k == 0u ? 0u : 1u, k == 0u ? 0u : 1u, 1u);
		CHECK(lines_since() == 1u);
		CHECK(dtv_nvram_dirty(&b.s));
	}
}

static void test_the_file_replaced_while_macos_runs(void)
{
	struct boot b;
	uint8_t file[DTV_NVRAM_FILE_BYTES], other[DTV_NVRAM_FILE_BYTES];
	struct fake_disk *f = &shared->f;
	uint32_t k;

	/* Somebody rewrote the file, or moved it, or deleted it, while macOS ran: each bank
	 * is looked for again right before it is written, and any difference stops it. */
	for (k = 0u; k < 5u; k++) {
		format(f, 64u, false);
		new_file(file);
		file_put(f, file);
		start_driver(&b, file);
		CHECK(attach(&b, 0u, f->sectors) == DTV_NVRAM_OK);
		mark();
		save(&b, 2u, 0x11u, kNone);
		/* A file rewritten in place: another generation in the first bank, the second
		 * as it was. */
		(void)memcpy(other, file, DTV_NVRAM_FILE_BYTES);
		make_bank(other, 40u, 0x77u, kNone, kNone);
		switch (k) {
		case 0u: /* the content, in place */
			file_put(f, other);
			break;
		case 1u: /* the entry now names another first cluster */
			put(file_entry(f) + 26, 77u, 2);
			break;
		case 2u: /* deleted */
			file_entry(f)[0] = 0xe5u;
			break;
		case 3u: /* the chain was made longer */
			chain_link(f, f->chain[0], f->chain[1u]);
			break;
		default: /* the disk does not read any more */
			f->unreadable = true;
			break;
		}
		CHECK(try_sync(&b, true) == (k == 4u ? DTV_NVRAM_EIO : k == 0u ? DTV_NVRAM_EBADMSG : DTV_NVRAM_ENOENT));
		CHECK(b.s.file_state == DTV_NVRAM_FILE_FAILED);
		CHECK(lines_since() == 1u);
		banks_written(0u, 0u, 0u);
		/* And it stays so, though the disk comes back. */
		f->unreadable = false;
		save(&b, 3u, 0x22u, kNone);
		CHECK(settle(&b) == DTV_NVRAM_OK);
		banks_written(0u, 0u, 0u);
		CHECK(lines_since() == 1u);
	}
}

/* --- The power goes ---------------------------------------------------------------------------- */

/* One start of macOS in a child process: what it does is the caller's, through play. */
static int child_start(void (*play)(struct boot *b))
{
	pid_t child;
	int status = 0;

	fflush(NULL);
	child = fork();
	if (child == 0) {
		struct boot b;
		uint8_t file[DTV_NVRAM_FILE_BYTES];

		file_get(&shared->f, file);
		start_driver(&b, file);
		play(&b);
		fflush(NULL);
		_exit(0); /* the power stayed */
	}
	(void)waitpid(child, &status, 0);
	shared->f.cut_at_write = 0u;
	shared->f.cut_after = 0u;
	CHECK(WIFEXITED(status));
	return WEXITSTATUS(status);
}

/* The cut of this case: after cut_after sectors of the first transfer of the bank. */
static uint32_t cut_after_sectors;

/* A start that saves and is cut inside the write: never returns in the child. */
static void play_save_cut(struct boot *b)
{
	if (attach(b, 0u, shared->f.sectors) == DTV_NVRAM_OK) {
		save(b, 5u, 0x55u, kSettings);
		shared->f.cut_at_write = shared->f.attempts + 1u; /* the first transfer of it */
		shared->f.cut_after = cut_after_sectors;
		(void)try_sync(b, true);
	}
}

/*
 * The power goes while the driver writes a save, at each boundary of a sector of the bank's
 * first transfer, with 1, 8 and 64 sectors a cluster and the file fragmented or in one piece.
 * At every cut the bank that was current is as it was, the next start finds exactly one valid
 * bank (or the whole new one, when the cut spared a transfer that carried the whole bank),
 * and that start can save again.
 */
/* macOS saves again while the disk writes the save before: into the other bank, then, as it goes
 * on, into the very bank that is on its way to the disk. */
static struct boot *busy;

static void save_while_it_writes(uint32_t attempt)
{
	if (attempt == 2u) {
		save(busy, 3u, 0x33u, kNone);
	} else if (attempt == 5u) {
		save(busy, 4u, 0x44u, kNone);
	}
}

static void test_macos_saves_while_the_disk_writes(void)
{
	struct boot b;
	uint8_t file[DTV_NVRAM_FILE_BYTES];
	struct fake_disk *f = &shared->f;

	format(f, 1u, false);
	new_file(file);
	file_put(f, file);
	start_driver(&b, file);
	CHECK(attach(&b, 0u, f->sectors) == DTV_NVRAM_OK);
	busy = &b;
	f->attempts = 0u;
	f->during_write = save_while_it_writes;
	save(&b, 2u, 0x22u, kNone);
	CHECK(try_sync(&b, true) == DTV_NVRAM_OK);
	f->during_write = NULL;
	/* What is on the disk is the save that the write began with, whole. */
	file_get(f, file);
	CHECK(dtv_nvram_bank_state(file) == DTV_NVRAM_KIND_VALID);
	CHECK(dtv_nvram_bank_state(file + DTV_NVRAM_BANK_BYTES) == DTV_NVRAM_KIND_VALID);
	CHECK(dtv_nvram_newest(file) == 1 && dtv_nvram_generation(file + DTV_NVRAM_BANK_BYTES) == 2u);
	/* The two after it are not forgotten: they are what the next write takes. */
	CHECK(dtv_nvram_dirty(&b.s));
	CHECK(settle(&b) == DTV_NVRAM_OK);
	file_get(f, file);
	CHECK(dtv_nvram_generation(file) == 3u);
	CHECK(dtv_nvram_generation(file + DTV_NVRAM_BANK_BYTES) == 4u);
	CHECK(!dtv_nvram_dirty(&b.s));
}

static void test_the_power_goes_inside_a_write(void)
{
	uint8_t start[DTV_NVRAM_FILE_BYTES], now[DTV_NVRAM_FILE_BYTES];
	uint32_t shape[3] = {1u, 8u, 64u};
	uint32_t k, cut, losses = 0u, whole = 0u;
	struct fake_disk *f = &shared->f;

	for (k = 0u; k < 3u; k++) {
		uint32_t sectors = shape[k] >= F_BANK_SECTORS ? F_BANK_SECTORS : shape[k];

		format(f, shape[k], k == 1u);
		/* The disk as a start after an earlier save left it: bank 0 of generation 4 is
		 * the current one, bank 1 holds generation 3. */
		make_bank(start, 4u, 0x44u, kNone, kNone);
		make_bank(start + DTV_NVRAM_BANK_BYTES, 3u, 0x33u, kNone, kNone);
		for (cut = 0u; cut <= sectors; cut++) {
			int newest;

			/* Each cut begins from the same disk. */
			file_put(f, start);
			mark();
			cut_after_sectors = cut;
			/* At sectors, the first transfer is whole: the power goes after it, unless
			 * it carried the whole bank (then the start simply completes). */
			CHECK(child_start(play_save_cut) == 3 || cut == sectors);
			disk_file(now);
			/* The bank that was current is as it was, byte for byte. */
			CHECK(same_bytes(now, start, DTV_NVRAM_BANK_BYTES));
			CHECK(dtv_nvram_bank_state(now) == DTV_NVRAM_KIND_VALID);
			/* The next start has a bank to start from, and only whole ones. */
			newest = (uint32_t)dtv_nvram_newest(now);
			CHECK(newest == 0u || newest == 1u);
			CHECK(dtv_nvram_bank_state(now + newest * DTV_NVRAM_BANK_BYTES) == DTV_NVRAM_KIND_VALID);
			/* The bank that was being written: torn; or still the old one (nothing of the
			 * new one reached the disk); or the new one, whole, which can only be when
			 * the cut spared a transfer that carried the entire bank, at the last
			 * boundary.  Whichever it is, it is never both torn and taken. */
			{
				const uint8_t *written = now + DTV_NVRAM_BANK_BYTES;
				enum dtv_nvram_bank_kind kind = dtv_nvram_bank_state(written);
				bool whole_bank_transfer = shape[k] >= F_BANK_SECTORS;

				CHECK(kind != DTV_NVRAM_KIND_BLANK);
				if (kind == DTV_NVRAM_KIND_TORN) {
					losses++;
					CHECK(newest == 0u);
				} else if (dtv_nvram_generation(written) == 3u) {
					CHECK(cut == 0u && newest == 0u);
				} else {
					CHECK(dtv_nvram_generation(written) == 5u);
					CHECK(whole_bank_transfer && cut == sectors && newest == 1u);
					whole++;
				}
			}
			/* And that start can save again, over what the cut left: into the other bank. */
			file_put(f, now);
			{
				struct boot b;
				uint32_t saved = 1u - (uint32_t)dtv_nvram_newest(now);

				start_driver(&b, now);
				CHECK(attach(&b, 0u, f->sectors) == DTV_NVRAM_OK);
				save(&b, 6u, 0x66u, kNone);
				CHECK(settle(&b) == DTV_NVRAM_OK);
				disk_file(now);
				CHECK((uint32_t)dtv_nvram_newest(now) == saved);
				CHECK(now[saved * DTV_NVRAM_BANK_BYTES + 0x100] == 0x66u);
				CHECK(dtv_nvram_bank_state(now) != DTV_NVRAM_KIND_TORN);
				CHECK(dtv_nvram_bank_state(now + DTV_NVRAM_BANK_BYTES) != DTV_NVRAM_KIND_TORN);
			}
		}
	}
	/* Cuts landed in all three shapes: some left a bank torn, and with a cluster that
	 * holds the whole bank the last one spared it whole. */
	CHECK(losses >= 3u);
	CHECK(whole >= 1u);
}

int main(int argc, char **argv)
{
	shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON | MAP_NORESERVE, -1, 0);
	CHECK(shared != MAP_FAILED);
	if (argc == 3 && strcmp(argv[1], "image") == 0) {
		FILE *out = fopen(argv[2], "wb");
		size_t bytes;

		format(&shared->f, 1u, false);
		bytes = (size_t)shared->f.sectors * DTV_NVRAM_SECTOR;
		CHECK(out != NULL);
		CHECK(fwrite(shared->image, 1, bytes, out) == bytes);
		(void)fclose(out);
	} else if (argc == 3 && strcmp(argv[1], "find") == 0) {
		/* A partition somebody else built, from a file or from stdin ("-"): is nvram.bin
		 * found in it?  "found" or "absent", then the count. */
		FILE *in = strcmp(argv[2], "-") == 0 ? stdin : fopen(argv[2], "rb");
		struct dtv_nvram_place place;
		uint8_t scratch[DTV_NVRAM_SECTOR];
		size_t bytes = 0u;

		CHECK(in != NULL);
		if (in != NULL) {
			bytes = fread(shared->image, 1, sizeof(shared->image), in);
			CHECK(!ferror(in));
			if (in != stdin) {
				(void)fclose(in);
			}
		}
		CHECK(bytes > 0u && bytes % DTV_NVRAM_SECTOR == 0u);
		(void)memset(&shared->f, 0, sizeof(shared->f));
		shared->f.per_cluster = DTV_NVRAM_MAX_CLUSTER_SECTORS;
		shared->f.sectors = (uint32_t)(bytes / DTV_NVRAM_SECTOR);
		if (bytes > 0u && bytes % DTV_NVRAM_SECTOR == 0u &&
		    dtv_nvram_find_file(&kOps, &shared->f, 0u, shared->f.sectors, scratch, &place) == DTV_NVRAM_OK) {
			printf("found\n");
		} else {
			printf("absent\n");
		}
	} else {
		test_the_image_the_builder_lays_out();
		test_what_is_not_the_file_is_refused();
		test_two_valid_banks_the_newest_wins();
		test_a_torn_newest_bank_the_whole_one_is_taken();
		test_both_torn_or_blank_gives_no_bank();
		test_a_new_file_and_the_wrap_of_the_generation();
		test_the_boot_line_is_never_kept();
		test_the_secrets_are_never_kept();
		test_a_file_with_no_whole_bank_is_written_anew();
		test_reads_and_writes_stay_inside_the_bank();
		test_a_new_disk_from_one_start_to_the_next();
		test_the_file_of_another_disk_or_none();
		test_changes_in_a_burst_are_written_once();
		test_a_failed_write_or_flush_stops_the_writing();
		test_the_file_replaced_while_macos_runs();
		test_macos_saves_while_the_disk_writes();
		test_the_power_goes_inside_a_write();
	}
	printf("%u checks, %u failed\n", shared->checks, shared->failures);
	return shared->failures != 0u ? 1 : 0;
}
