/*
 * The NVRAM of macOS on the disk, in darwin-pi5: a core that knows Apple's bank layout, finds
 * nvram.bin in the FAT32 volume of the start partition and decides when a bank is written (see
 * DtvNvram.cpp for the IONVRAMController it serves).
 *
 * The bank layout and both checksums follow Apple's xnu, iokit/Kernel/IONVRAMCHRPHandler.cpp
 * (chrp_nvram_header, apple_nvram_header, chrp_checksum(), adler32_with_version(),
 * serializeVariables()): read in the code, no line copied.  Finding a file of a fixed size in
 * the root folder of a FAT32 volume, so that it can be updated in place, is after Pectin
 * (https://github.com/Cosmo/pectin), drivers/storage/fat32_file.hpp and drivers/nvram/
 * nvram_bank.hpp of commit 9648529 (MIT): a port to C, with the checks of the chain and of the
 * volume made one by one.  The names and the offsets are Microsoft's, *FAT32 File System
 * Specification* 1.03.
 *
 * The core is C11 with no kernel header: the same file is built in the kext (by DtvNvram.cpp)
 * and on the host over a fake disk (tests/dtv_nvram_host.c).  It allocates nothing of its own,
 * has no floating point, no recursion and no VLA, and keeps its state in a struct the caller
 * owns, with four buffers of DTV_NVRAM_FILE_BYTES the caller gives it.  It reaches the disk
 * only through struct dtv_nvram_ops, whose read and write move whole sectors of the partition
 * that holds nvram.bin, and nowhere else.
 *
 * Two banks are written in turn, and the newest whole one is never the first written: a save
 * of macOS goes to the other bank, which is written whole and flushed, so a power cut at any
 * moment leaves one valid bank, and the loader of the next start takes the newest valid one
 * (bootloader/src/nvram.c).  A bank cut in its write is seen by its Adler-32, which XNU panics
 * on: the loader blanks it before the kernel starts.
 *
 * The file must hold, when the disk is found, the banks the loader handed over, or it is
 * another disk's file and is left alone for good.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_NVRAM_H
#define DTV_NVRAM_H

#include <stdbool.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* clang-format off */
#define DTV_NVRAM_BANK_BYTES 0x4000u  /* one bank, as /chosen/nvram-bank-size says */
#define DTV_NVRAM_BANKS 2u	       /* as many as /chosen/dtv-nvram-banks holds */
#define DTV_NVRAM_FILE_BYTES (DTV_NVRAM_BANK_BYTES * DTV_NVRAM_BANKS)
#define DTV_NVRAM_SECTOR 512u	       /* a sector of the volume, as the format and the file are */
#define DTV_NVRAM_FILE_SECTORS (DTV_NVRAM_FILE_BYTES / DTV_NVRAM_SECTOR)
#define DTV_NVRAM_CLUSTERS_MAX DTV_NVRAM_FILE_SECTORS /* the file's, at one sector a cluster */
#define DTV_NVRAM_MAX_CLUSTER_SECTORS 64u   /* the largest cluster Microsoft's own format makes */
#define DTV_NVRAM_FOLDER_ENTRIES 65536u	       /* the most a folder of FAT32 holds */

/* The header of a bank, struct apple_nvram_header of xnu. */
#define DTV_NVRAM_SIG_BANK 0x5au	   /* the signature of the bank's own partition */
#define DTV_NVRAM_CHRP_HEADER 16u	   /* sizeof(struct chrp_nvram_header) */
#define DTV_NVRAM_ADLER_AT 16u		   /* the Adler-32, little-endian */
#define DTV_NVRAM_GENERATION_AT 20u	   /* the generation, little-endian: the sum starts here */
#define DTV_NVRAM_BLOCK 16u		   /* what a CHRP length field counts */
#define DTV_NVRAM_MAX_VARIABLE_NAME 63u	   /* MAX_VAR_NAME_SIZE of IONVRAM.cpp */
#define DTV_NVRAM_GUID_PREFIX 37u	   /* "7C436110-AB2A-4BBB-A880-FE41995C9F82:" */

/* A save waits at least this long after the one before: at most one write a second. */
#define DTV_NVRAM_WRITE_INTERVAL_MS 1000u
/* clang-format on */

/* What a bank is, to the loader and to the driver. */
enum dtv_nvram_bank_kind {
	DTV_NVRAM_KIND_BLANK = 0, /* no signature of a bank, or a broken header: never written */
	DTV_NVRAM_KIND_VALID = 1, /* the name and both checksums fit */
	DTV_NVRAM_KIND_TORN = 2,  /* the header of a bank, and a wrong Adler-32: a write cut */
};

/* The file on the disk, as the driver logs it. */
enum dtv_nvram_file_state {
	DTV_NVRAM_FILE_NONE = 0,    /* not looked for: no disk yet */
	DTV_NVRAM_FILE_OPEN = 1,    /* ours: a change is written to it */
	DTV_NVRAM_FILE_MISSING = 2, /* the start partition has no nvram.bin that was loaded */
	DTV_NVRAM_FILE_FAILED = 3,  /* it could not be read or written, or it was replaced */
};

/* Return codes: 0, or the negative of a Darwin errno (bsd/sys/errno.h), or the one of ours. */
#define DTV_NVRAM_OK 0
#define DTV_NVRAM_EAGAIN (-35)	/* the last write is less than a second old: ask again */
#define DTV_NVRAM_ENOENT (-2)	/* no file here: nothing is ever written to this disk */
#define DTV_NVRAM_EIO (-5)	/* the disk did not read or write */
#define DTV_NVRAM_EINVAL (-22)	/* an argument outside a bank or the file */
#define DTV_NVRAM_EBADMSG (-74) /* the file holds another disk's banks */

/*
 * What the core needs of the disk.  read and write move whole sectors of the partition that
 * holds nvram.bin, sector 0 being the first of the partition, and answer DTV_NVRAM_OK or the
 * negative of an errno; read fills every byte of its buffer before it answers OK.  flush makes
 * what was written reach the disk, as far as the disk can say.  log gets names, counts and
 * reasons, never the value of a variable.  None of them is called from a hard interrupt, and
 * none under a lock the disk path may need: the caller runs them on a thread of its own.
 */
struct dtv_nvram_ops {
	int (*read)(void *ctx, uint64_t sector, uint32_t count, void *buffer);
	int (*write)(void *ctx, uint64_t sector, uint32_t count, const void *buffer);
	int (*flush)(void *ctx);
	void (*log)(void *ctx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
};

/* The file as it lies in its volume. */
struct dtv_nvram_place {
	uint32_t cluster_sectors; /* what a cluster of the volume holds, a power of two */
	uint32_t clusters;	  /* how many the file has */
	uint32_t first_cluster;	  /* the first, as its entry in the folder names it */
	/* The first sector of each cluster of the file, counted from the partition's first. */
	uint64_t first[DTV_NVRAM_CLUSTERS_MAX];
};

struct dtv_nvram_state {
	const struct dtv_nvram_ops *ops;
	void *ctx;
	/* The four buffers, DTV_NVRAM_FILE_BYTES each, the caller's: */
	uint8_t *handed;    /* the banks as the loader handed them over, never changed */
	uint8_t *banks;	    /* both banks as macOS reads and writes them */
	uint8_t *stored;    /* what the file holds, bank by bank (the banks of the start until it is
			       found) */
	uint8_t *out;	    /* the banks as they were at dtv_nvram_snapshot(): what is written */
	bool registered;    /* the controller serves the banks */
	bool disk_attached; /* the disk was looked for once: the answer stands */
	uint32_t selected;  /* the bank macOS reads and writes: 0 or 1 */
	uint32_t file_state;	/* enum dtv_nvram_file_state */
	uint32_t last_write_ms; /* when the last bank was written: writes are a second apart */
	bool written;		/* a bank was written since the start: last_write_ms is known */
	uint32_t writes;	/* banks written to the file */
	uint32_t refused;	/* variables not stored: the names the next start must not read */
	uint32_t coalesced;	/* saves that shared a write with the one before */
	/* The start partition, as dtv_nvram_attach_disk() was given it. */
	uint64_t partition_first;
	uint32_t partition_sectors;
	struct dtv_nvram_place place;
};

/* --- The banks ------------------------------------------------------------------------------- */

/*
 * Whether a bank is blank, valid or torn.  It is valid when its 16-byte header carries the
 * signature and the name "2nvram" with its checksum, and its Adler-32 fits; torn when the
 * header does and the Adler-32 does not; blank otherwise (zeros included).
 */
enum dtv_nvram_bank_kind dtv_nvram_bank_state(const uint8_t *bank);

/* The generation of a valid bank; 0 for any other. */
uint32_t dtv_nvram_generation(const uint8_t *bank);

/*
 * The bank the kernel starts from: the valid one with the greatest generation, the last of two
 * that are equal (xnu: findCurrentBank()), or -1 when neither is valid.
 */
int dtv_nvram_newest(const uint8_t *banks);

/*
 * What the loader hands the kernel, from the file the firmware loaded (DTV_NVRAM_FILE_BYTES):
 * the newest valid bank in out, its number in *current, and both banks in banks_out with a torn
 * one blanked.  xnu chooses the bank it overwrites next from the headers alone, so a torn bank
 * would be taken for one in use and the whole bank would be written over.  DTV_NVRAM_OK, or
 * DTV_NVRAM_EINVAL when no bank is valid: nothing is written then.  The buffers may not overlap.
 */
int dtv_nvram_select(const uint8_t *file, uint8_t *out, uint8_t *banks_out, uint32_t *current);

/* --- The file on the disk --------------------------------------------------------------------- */

/*
 * Find nvram.bin in the root folder of the FAT32 volume that begins at sector first of the
 * partition and has at most partition_sectors.  The volume must be FAT32 with sectors of
 * DTV_NVRAM_SECTOR bytes whose two tables are kept equal (the boot sector names no single live
 * table), the file must be exactly DTV_NVRAM_FILE_BYTES long and its chain must end in the
 * volume.  Reads the boot sector, the folder, and the entries of the folder's chain and of the
 * file's in both tables; never writes.  scratch is one sector of the caller's.  DTV_NVRAM_OK
 * and *place says where the file is; DTV_NVRAM_ENOENT when there is no such volume or file;
 * DTV_NVRAM_EBADMSG when the two tables disagree on a chain; DTV_NVRAM_EIO when the disk did
 * not answer.  On anything but OK, *place is zero.
 */
int dtv_nvram_find_file(const struct dtv_nvram_ops *ops, void *ctx, uint64_t first,
			uint32_t partition_sectors, uint8_t *scratch,
			struct dtv_nvram_place *place);

/*
 * Read count whole sectors of the file from the one at index into out.  DTV_NVRAM_OK, or the
 * error of the disk.
 */
int dtv_nvram_read_file(const struct dtv_nvram_ops *ops, void *ctx,
			const struct dtv_nvram_place *place, uint32_t index, uint32_t count,
			uint8_t *out);

/*
 * Whether the file the disk holds is the one the loader handed over at this start: each of its
 * banks that is valid equals ours byte for byte, and where it has none valid, ours has none
 * either (a torn bank is blanked by the loader).  So a file that another disk wrote, or one
 * that was replaced, is not ours.  A file with no whole bank at all is nobody's, and is ours to
 * write anew.
 */
bool dtv_nvram_file_is_ours(const uint8_t *file, const uint8_t *handed);

/* --- The controller --------------------------------------------------------------------------- */

/*
 * Serve the banks the loader handed over.  handed is DTV_NVRAM_FILE_BYTES as
 * dtv_nvram_select() wrote them, with the bank it chose; the four buffers become the state's
 * and are copied from it.  The core allocates nothing.  DTV_NVRAM_OK, or DTV_NVRAM_EINVAL.
 */
int dtv_nvram_start(struct dtv_nvram_state *s, const struct dtv_nvram_ops *ops, void *ctx,
		    uint8_t *handed, uint8_t *banks, uint8_t *stored, uint8_t *out,
		    uint32_t current);

/*
 * Take the banks as they are for the next dtv_nvram_sync(), which writes this copy and nothing
 * else: the disk takes its time, and macOS may save again meanwhile.  The caller holds the lock
 * that its reads and writes of the banks hold, and only for this.  True when there is something
 * to write.
 */
bool dtv_nvram_snapshot(struct dtv_nvram_state *s);

/* What xnu's serializeVariables() asks before a save.  erase forgets nothing: the bank that
 * was there is better than none until the new one is whole. */
int dtv_nvram_select_bank(struct dtv_nvram_state *s, uint32_t bank);

/* Read from the selected bank, within it. */
int dtv_nvram_read(const struct dtv_nvram_state *s, uint64_t offset, uint8_t *buffer,
		   uint64_t length);

/*
 * Write into the selected bank, within it.  A write of the whole bank is a save of macOS
 * (serializeVariables() writes it whole): the variables of dtv_nvram_refused_name() are taken
 * out of it and its Adler-32 is made again.  Nothing reaches the disk here.
 */
int dtv_nvram_write(struct dtv_nvram_state *s, uint64_t offset, const uint8_t *buffer,
		    uint64_t length);

/* Whether a bank of the state differs from what the file holds (or held at the start). */
bool dtv_nvram_dirty(const struct dtv_nvram_state *s);

/*
 * Look for the file in the start partition and, if it is ours, keep it from now on.  Called
 * once the disk is there.  What is found stands for the rest of the start: DTV_NVRAM_OK when
 * the file is ours, DTV_NVRAM_ENOENT when there is none, DTV_NVRAM_EBADMSG when it is another
 * disk's.  A disk that did not answer is not a finding: the state stays NONE and the caller may
 * ask again.  Says why through ops->log, one line each time.
 */
int dtv_nvram_attach_disk(struct dtv_nvram_state *s, uint64_t partition_first,
			  uint32_t partition_sectors, uint8_t *scratch);

/*
 * Write what macOS saved, when a second has passed since the last write, or always with force
 * (the system stops).  Before each bank the folder entry and the chain are read again, and
 * before the first every sector of the file is compared with what was stored: if anything
 * moved or changed, the file was replaced and nothing more is ever written to it.  Each bank
 * is written whole, in whole sectors inside its own clusters, then flushed, the one with the
 * smaller generation first, so the newest valid bank on the disk is never the one at risk.
 * DTV_NVRAM_OK (nothing to write, or all written), DTV_NVRAM_EAGAIN with *wait_ms the time
 * left before a write may go, or why nothing was written.  Never under a lock the disk path
 * may need.  scratch is one sector of the caller's.
 */
int dtv_nvram_sync(struct dtv_nvram_state *s, uint32_t now_ms, bool force, uint32_t *wait_ms,
		   uint8_t *scratch);

/*
 * The names that are never stored, with or without a GUID before them.  Those the next start must
 * not read from the disk, whatever the profile: the boot line of this machine is its payload's, and
 * nothing kept on the disk may stand in its place.  And the secrets (the Wi-Fi's password first):
 * the file is on a FAT partition that anybody who holds the disk can read.
 */
bool dtv_nvram_refused_name(const char *name);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_NVRAM_H */
