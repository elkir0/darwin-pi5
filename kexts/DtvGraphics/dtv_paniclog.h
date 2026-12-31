/*
 * The panic log of the kernel, as the copy in RAM holds it: a core that checks it, serves
 * reads of it and says when it has been read to its end, for the disk the kext shows it
 * as (kexts/DtvGraphics/DtvPanicLog.cpp).
 *
 * The format is XNU's struct embedded_panic_header (osfmk/kern/debug.h): the log the
 * kernel wrote before the watchdog restarted the board, which the bootloader copied to
 * RAM the kernel withholds (bootloader/src/paniclog.h). macOS's DumpPanic looks for a
 * disk that carries EmbeddedDeviceTypePanicLog and turns what it reads into a report.
 *
 * After Pectin, drivers/storage/panic_log.cpp and panic_log.hpp of commit ddc8073 (MIT,
 * Copyright (c) 2026 pectin contributors): a read-only disk of the copy, taken away once
 * it was read to its end, and not on a probe of a partition scheme that reads the first
 * and the last sectors. Pectin counts how far the disk was read in a run from its first
 * byte; this counts the blocks that were read, so that the order of the reads is none
 * of its business. The code here is ours.
 *
 * The core is C11 with no kernel header: the same file is built in the kext and on the
 * host (tests/dtv_paniclog_host.c). It allocates nothing, has no floating point, no
 * recursion and no VLA, and keeps its state in a struct the caller owns. It reaches the
 * log only through the pointer it is given, and logs nothing.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_PANICLOG_H
#define DTV_PANICLOG_H

#include <stdbool.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* Return codes: 0, or the negative of a Darwin errno (bsd/sys/errno.h). */
#define DTV_PANICLOG_OK 0
#define DTV_PANICLOG_EINVAL (-22)    /* a null state or log, a count of zero */
#define DTV_PANICLOG_ERANGE (-34)    /* a read past the end of the copy */
#define DTV_PANICLOG_EREADONLY (-30) /* a write */

/* The copy: 1 MiB (bootloader/src/paniclog.h, PANICLOG_SIZE). */
#define DTV_PANICLOG_BYTES 0x100000u
/* The disk's block: the size DumpPanic and every disk tool read whole blocks of. */
#define DTV_PANICLOG_BLOCK 512u
#define DTV_PANICLOG_BLOCKS 2048u /* DTV_PANICLOG_BYTES / DTV_PANICLOG_BLOCK */

/* embedded_panic_header, version 8 (osfmk/kern/debug.h), as it lies in the copy. */
#define DTV_PANICLOG_MAGIC 0x46554e4bu /* eph_magic: EMBEDDED_PANIC_MAGIC, "FUNK" */
#define DTV_PANICLOG_CRC 0x04u	       /* eph_crc */
#define DTV_PANICLOG_VERSION 0x08u     /* eph_version */
#define DTV_PANICLOG_PANIC_LOG 0x14u   /* eph_panic_log_offset, eph_panic_log_len */
#define DTV_PANICLOG_STACKSHOT 0x1cu   /* eph_stackshot_offset, eph_stackshot_len */
#define DTV_PANICLOG_OTHER_LOG 0x24u   /* eph_other_log_offset, eph_other_log_len */
#define DTV_PANICLOG_SECTION_BYTES 8u  /* an offset and a length, two u32 */
#define DTV_PANICLOG_SECTIONS 3u
/* sizeof(struct embedded_panic_header): the first byte after it is the least the log
 * may start at. tests/test_dtv_paniclog.py reads the size of the kernel's header. */
#define DTV_PANICLOG_HEADER 225u
/* The checksum covers everything after eph_crc, to the end of the copy
 * (PE_update_panic_crc, pexpert/arm/pe_init.c). */
#define DTV_PANICLOG_CHECKED_FROM 0x08u

/* The record the bootloader leaves in /chosen/dtv-panic-log: the address of the copy
 * and its size, two u64. */
#define DTV_PANICLOG_RECORD_BYTES 16u

/* What the header of a copy says, once it is checked. */
struct dtv_paniclog_info {
	uint32_t version;	   /* eph_version */
	uint32_t panic_log_offset; /* the log, from the first byte of the copy */
	uint32_t panic_log_length;
	uint32_t stackshot_offset; /* 0 and 0 when there is none */
	uint32_t stackshot_length;
	uint32_t other_log_offset;
	uint32_t other_log_length;
};

/*
 * Whether the copy holds a panic log: the magic, and three sections, each inside the
 * copy and beginning no earlier than the header. The log is required, the stackshot and
 * the other log are not: each is absent when its offset and its length are both zero.
 * What they say is in *out when 1 is answered. log is DTV_PANICLOG_BYTES long.
 */
bool dtv_paniclog_valid(const uint8_t *log, struct dtv_paniclog_info *out);

/* The CRC-32 of size bytes, as crc32() of bsd/libkern/crc32.c computes the checksum of
 * the panic log. */
uint32_t dtv_paniclog_crc32(const uint8_t *data, uint32_t size);

/*
 * The checksum of a copy: 1 when eph_crc is the CRC-32 of the bytes after it, to the
 * end of the copy (PE_update_panic_crc, pexpert/arm/pe_init.c). A copy whose checksum
 * differs is still given: a log that was cut short still says what panicked.
 */
bool dtv_paniclog_checksum(const uint8_t *log);

/*
 * Takes off what the kernel wrote after it signed the log. A kernel that waits for the
 * watchdog (debug=0xc) adds "Please go to https://panic.apple.com ..." behind the other
 * log and does not sign again (debugger_collect_diagnostics, osfmk/kern/debug.c), so the
 * checksum of a log that is whole differs. The bytes after the last section are cleared
 * when the checksum fits without them; else nothing is touched. True when the checksum
 * fits at the end. log is DTV_PANICLOG_BYTES long.
 */
bool dtv_paniclog_trim(uint8_t *log);

/* Whether a record names a copy: an address that is a multiple of the page of the
 * kernel (16 KiB), and the size of the copy. */
bool dtv_paniclog_record_ok(const uint8_t *record);

/* The record's address and size, of one that is valid; 0 else. */
uint64_t dtv_paniclog_record_address(const uint8_t *record);

/*
 * What the kernel itself waits for before it mounts the root, as the boot says
 * it (IOFindBSDRoot, iokit/bsddev/IOKitBSDInit.cpp): the disk is published only
 * once that has come, so that it never takes a BSD number ahead of the startup
 * disk, and it waits on a thread of its own, so that it holds no start.
 */
#define DTV_PANICLOG_ROOT_NONE 0      /* the boot names no root device */
#define DTV_PANICLOG_ROOT_UUID 1      /* /chosen/root-matching: an IOMedia of a UUID */
#define DTV_PANICLOG_ROOT_BOOT_UUID 2 /* rd=uuid: the media of /chosen/boot-uuid */
#define DTV_PANICLOG_ROOT_BSD_NAME 3  /* rd=disk1s2: the service of that BSD name */
#define DTV_PANICLOG_ROOT_NO_DISK 4   /* rd=md0, rd=en0: the root is no disk */
/* The longest of a UUID (36 characters) and of a BSD name with its NUL. */
#define DTV_PANICLOG_ROOT_MAX 40u

/*
 * Says which: root_matching is /chosen/root-matching, the XML of the matching
 * dictionary the packer writes (tools/adt/adt.py, root_matching_bytes), of size
 * bytes; boot_uuid is /chosen/boot-uuid; rd is the boot argument rd=. out, of
 * out_size bytes, receives the UUID or the BSD name with its NUL for the three
 * that have one. The tree may be missing either property (0), and rd may be 0.
 */
int dtv_paniclog_root(const uint8_t *root_matching, uint32_t size, const uint8_t *boot_uuid,
		      uint32_t boot_uuid_size, const char *rd, char *out, uint32_t out_size);

/* Which blocks of the disk were read. */
struct dtv_paniclog_progress {
	uint8_t read[DTV_PANICLOG_BLOCKS / 8u]; /* a block a bit */
	uint32_t blocks;			/* how many were read */
	bool finished;				/* they all were: said once */
};

/* Resets the progress: nothing read. */
void dtv_paniclog_progress_init(struct dtv_paniclog_progress *progress);

/*
 * A transfer of the disk: count blocks from block, into out (a read) or out of it
 * (a write). The blocks are DTV_PANICLOG_BLOCK bytes. The disk is read-only: a write
 * is DTV_PANICLOG_EREADONLY and nothing is copied, whatever its place. A read that
 * lies inside the copy is DTV_PANICLOG_OK and is copied; one that does not is
 * DTV_PANICLOG_ERANGE and copies nothing. A count of zero, or a null state, log or
 * out, is DTV_PANICLOG_EINVAL.
 *
 * *finished is 1 when the transfer is the read after which every block of the disk
 * was read at least once, the first to the last, in whatever order they came; before
 * that it is 0, and so it stays after: the disk is complete once. progress is touched
 * by a read that was copied, and by nothing else.
 */
int dtv_paniclog_transfer(struct dtv_paniclog_progress *progress, const uint8_t *log,
			  uint64_t block, uint64_t count, bool write, void *out, bool *finished);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_PANICLOG_H */
