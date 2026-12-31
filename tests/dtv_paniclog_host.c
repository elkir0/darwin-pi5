/*
 * A copy of the panic log in RAM, for a test of kexts/DtvGraphics/dtv_paniclog.c on the
 * host.  Built and run by tests/test_dtv_paniclog.py, which compiles this file with
 * dtv_paniclog.c under ASan and UBSan.
 *
 * The copy is a buffer of exactly 1 MiB, so a read or a write past it is reported by the
 * sanitizers; the destination of every transfer is a buffer of exactly the bytes asked
 * for, so is a copy of one byte too many.  A log is written the way XNU leaves one
 * (struct embedded_panic_header, osfmk/kern/debug.h): the header, the log, the
 * stackshot and the other log each where its offset says, and the checksum over
 * everything after eph_crc (PE_update_panic_crc).
 *
 * Every check prints one line on failure; the last line is "N checks, F failed".
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_paniclog.c"

#define F_BLOCKS (DTV_PANICLOG_BYTES / DTV_PANICLOG_BLOCK)

static unsigned int checks;
static unsigned int failures;

#define CHECK(condition)                                                                           \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(condition)) {                                                                \
			failures++;                                                                \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition);                \
		}                                                                                  \
	} while (0)

static uint8_t *log_copy;

/* A 32-bit word at offset. */
static void put(uint32_t offset, uint32_t value)
{
	memcpy(log_copy + offset, &value, sizeof(value));
}

static uint32_t get(uint32_t offset)
{
	uint32_t value;

	memcpy(&value, log_copy + offset, sizeof(value));
	return value;
}

/* RAM as a start finds it when nothing was written there: not all zero, as a cold
 * start might leave it, but a pattern no header begins with. */
static void ram_random(void)
{
	uint32_t i;

	for (i = 0; i < DTV_PANICLOG_BYTES; i++) {
		log_copy[i] = (uint8_t)(i * 7u + 0x5au);
	}
}

/* A log: the header, a panic log of log_bytes at the header, a stackshot and an other
 * log that follow it, whole or absent. The checksum is written last. */
static void write_log(uint32_t log_bytes, uint32_t stackshot_bytes, uint32_t other_bytes)
{
	uint32_t at = DTV_PANICLOG_HEADER;

	memset(log_copy, 0, DTV_PANICLOG_BYTES);
	put(0, DTV_PANICLOG_MAGIC);
	put(DTV_PANICLOG_VERSION, 8u);
	put(DTV_PANICLOG_PANIC_LOG, at);
	put(DTV_PANICLOG_PANIC_LOG + 4u, log_bytes);
	memset(log_copy + at, 'p', log_bytes);
	at += log_bytes;
	if (stackshot_bytes != 0u) {
		put(DTV_PANICLOG_STACKSHOT, at);
		put(DTV_PANICLOG_STACKSHOT + 4u, stackshot_bytes);
		memset(log_copy + at, 's', stackshot_bytes);
		at += stackshot_bytes;
	}
	if (other_bytes != 0u) {
		put(DTV_PANICLOG_OTHER_LOG, at);
		put(DTV_PANICLOG_OTHER_LOG + 4u, other_bytes);
		memset(log_copy + at, 'o', other_bytes);
	}
	put(DTV_PANICLOG_CRC, dtv_paniclog_crc32(log_copy + DTV_PANICLOG_CHECKED_FROM,
						 DTV_PANICLOG_BYTES - DTV_PANICLOG_CHECKED_FROM));
}

/* ---- The header ------------------------------------------------------------------------------ */

static void test_no_log(void)
{
	struct dtv_paniclog_info info;

	ram_random();
	CHECK(!dtv_paniclog_valid(log_copy, &info));
	memset(log_copy, 0, DTV_PANICLOG_BYTES);
	CHECK(!dtv_paniclog_valid(log_copy, &info));
	/* The kernel clears its MiB at its start, and leaves the magic of no log: the
	 * bytes after one panic, all zero, are what the second start finds. */
	CHECK(!dtv_paniclog_checksum(log_copy));
	CHECK(!dtv_paniclog_valid(NULL, &info));

	/* A log in everything but its magic: the sections where a log has them, the
	 * checksum right for the bytes. Only the magic tells it from what it is. */
	write_log(4096u, 2048u, 1024u);
	CHECK(dtv_paniclog_valid(log_copy, &info) && dtv_paniclog_checksum(log_copy));
	log_copy[0] ^= 0x01u;
	CHECK(!dtv_paniclog_valid(log_copy, &info));
	CHECK(dtv_paniclog_checksum(log_copy)); /* the magic is outside the checksum */
	/* No magic, and the checksum of what is left. */
	write_log(4096u, 2048u, 1024u);
	memset(log_copy, 0, 4u);
	put(DTV_PANICLOG_CRC, dtv_paniclog_crc32(log_copy + DTV_PANICLOG_CHECKED_FROM,
						 DTV_PANICLOG_BYTES - DTV_PANICLOG_CHECKED_FROM));
	CHECK(dtv_paniclog_checksum(log_copy));
	CHECK(!dtv_paniclog_valid(log_copy, &info));
	/* The other magics XNU knows of, in a buffer that is a log otherwise. */
	write_log(4096u, 0u, 0u);
	put(0, 0x434d4853u); /* 'SHMC' */
	CHECK(!dtv_paniclog_valid(log_copy, &info));
	put(0, 0x43525442u); /* 'BTRC' */
	CHECK(!dtv_paniclog_valid(log_copy, &info));
	put(0, 0x44454544u); /* MACOS_PANIC_MAGIC, 'DEED' */
	CHECK(!dtv_paniclog_valid(log_copy, &info));
}

static void test_a_log(void)
{
	struct dtv_paniclog_info info;

	write_log(4096u, 2048u, 1024u);
	CHECK(dtv_paniclog_valid(log_copy, &info));
	CHECK(info.version == 8u);
	CHECK(info.panic_log_offset == DTV_PANICLOG_HEADER);
	CHECK(info.panic_log_length == 4096u);
	CHECK(info.stackshot_offset == DTV_PANICLOG_HEADER + 4096u);
	CHECK(info.stackshot_length == 2048u);
	CHECK(info.other_log_offset == DTV_PANICLOG_HEADER + 6144u);
	CHECK(info.other_log_length == 1024u);
	CHECK(dtv_paniclog_checksum(log_copy));
	/* The output may be left out. */
	CHECK(dtv_paniclog_valid(log_copy, NULL));

	/* Without a stackshot and without an other log: still a log. */
	write_log(4096u, 0u, 0u);
	CHECK(dtv_paniclog_valid(log_copy, &info));
	CHECK(info.stackshot_offset == 0u && info.stackshot_length == 0u);
	CHECK(dtv_paniclog_checksum(log_copy));
	/* With the one and not the other. */
	write_log(4096u, 512u, 0u);
	CHECK(dtv_paniclog_valid(log_copy, &info) && info.stackshot_length == 512u);
	write_log(4096u, 0u, 512u);
	CHECK(dtv_paniclog_valid(log_copy, &info) && info.other_log_length == 512u);
}

static void test_magic_but_offsets_outside(void)
{
	struct dtv_paniclog_info info;
	uint32_t offset;
	uint32_t length;

	/* A log that begins inside the header, or past the copy. */
	for (offset = 0; offset < DTV_PANICLOG_HEADER; offset += 37u) {
		write_log(16u, 0u, 0u);
		put(DTV_PANICLOG_PANIC_LOG, offset);
		CHECK(!dtv_paniclog_valid(log_copy, &info));
	}
	write_log(16u, 0u, 0u);
	put(DTV_PANICLOG_PANIC_LOG, DTV_PANICLOG_BYTES + 1u);
	CHECK(!dtv_paniclog_valid(log_copy, &info));
	put(DTV_PANICLOG_PANIC_LOG, 0xffffffffu);
	CHECK(!dtv_paniclog_valid(log_copy, &info));
	/* A log with no bytes, or one that runs past the end: by one, and by far. */
	write_log(16u, 0u, 0u);
	put(DTV_PANICLOG_PANIC_LOG + 4u, 0u);
	CHECK(!dtv_paniclog_valid(log_copy, &info));
	write_log(16u, 0u, 0u);
	put(DTV_PANICLOG_PANIC_LOG + 4u, DTV_PANICLOG_BYTES);
	CHECK(!dtv_paniclog_valid(log_copy, &info));
	put(DTV_PANICLOG_PANIC_LOG + 4u, 0xffffffffu);
	CHECK(!dtv_paniclog_valid(log_copy, &info));
	/* A log that ends one byte past the copy is refused; one that ends on its last
	 * byte is a log of the full size. */
	write_log(16u, 0u, 0u);
	put(DTV_PANICLOG_PANIC_LOG + 4u, DTV_PANICLOG_BYTES - DTV_PANICLOG_HEADER + 1u);
	CHECK(!dtv_paniclog_valid(log_copy, &info));
	write_log(DTV_PANICLOG_BYTES - DTV_PANICLOG_HEADER, 0u, 0u);
	CHECK(dtv_paniclog_valid(log_copy, &info));

	/* The stackshot and the other log: with bytes, they are inside as the log is. */
	for (offset = 0; offset < DTV_PANICLOG_HEADER; offset += 53u) {
		write_log(4096u, 64u, 0u);
		put(DTV_PANICLOG_STACKSHOT, offset);
		CHECK(!dtv_paniclog_valid(log_copy, &info));
		write_log(4096u, 0u, 64u);
		put(DTV_PANICLOG_OTHER_LOG, offset);
		CHECK(!dtv_paniclog_valid(log_copy, &info));
	}
	write_log(4096u, 64u, 0u);
	put(DTV_PANICLOG_STACKSHOT, DTV_PANICLOG_BYTES + 1u);
	CHECK(!dtv_paniclog_valid(log_copy, &info));
	write_log(4096u, 0u, 64u);
	put(DTV_PANICLOG_OTHER_LOG, DTV_PANICLOG_BYTES + 1u);
	CHECK(!dtv_paniclog_valid(log_copy, &info));
	write_log(4096u, 64u, 0u);
	put(DTV_PANICLOG_STACKSHOT + 4u, DTV_PANICLOG_BYTES);
	CHECK(!dtv_paniclog_valid(log_copy, &info));
	write_log(4096u, 0u, 64u);
	put(DTV_PANICLOG_OTHER_LOG + 4u, DTV_PANICLOG_BYTES);
	CHECK(!dtv_paniclog_valid(log_copy, &info));
	/* A length without an offset is nothing to read. */
	write_log(4096u, 64u, 0u);
	put(DTV_PANICLOG_STACKSHOT, 0u);
	CHECK(!dtv_paniclog_valid(log_copy, &info));
	/* An offset without a length is an empty section: no reader is led outside. */
	write_log(4096u, 0u, 0u);
	put(DTV_PANICLOG_STACKSHOT, DTV_PANICLOG_HEADER + 4096u);
	CHECK(dtv_paniclog_valid(log_copy, &info));
	/* Neither one, where its length says, may run past the copy: by one byte. */
	write_log(4096u, 64u, 0u);
	put(DTV_PANICLOG_STACKSHOT + 4u, DTV_PANICLOG_BYTES - DTV_PANICLOG_HEADER - 4096u + 1u);
	CHECK(!dtv_paniclog_valid(log_copy, &info));
	(void)length;
}

static void test_wrong_checksum(void)
{
	struct dtv_paniclog_info info;

	write_log(4096u, 2048u, 1024u);
	CHECK(dtv_paniclog_checksum(log_copy));
	/* One byte of the log changed: the log is still a log, and its checksum differs. */
	log_copy[DTV_PANICLOG_HEADER + 100u] ^= 0xffu;
	CHECK(dtv_paniclog_valid(log_copy, &info));
	CHECK(!dtv_paniclog_checksum(log_copy));
	/* One byte of the padding after it changed, which nothing reads. */
	write_log(4096u, 0u, 0u);
	log_copy[DTV_PANICLOG_BYTES - 1u] ^= 1u;
	CHECK(dtv_paniclog_valid(log_copy, &info));
	CHECK(!dtv_paniclog_checksum(log_copy));
	/* The checksum word itself. */
	write_log(4096u, 0u, 0u);
	put(DTV_PANICLOG_CRC, get(DTV_PANICLOG_CRC) ^ 1u);
	CHECK(dtv_paniclog_valid(log_copy, &info));
	CHECK(!dtv_paniclog_checksum(log_copy));
	/* The first eight bytes are outside the checksum: the magic and the checksum
	 * word itself are; the version, the first byte after it, is inside. */
	write_log(4096u, 0u, 0u);
	log_copy[0] ^= 0x80u;
	CHECK(dtv_paniclog_checksum(log_copy));
	write_log(4096u, 0u, 0u);
	log_copy[DTV_PANICLOG_CHECKED_FROM] ^= 1u;
	CHECK(!dtv_paniclog_checksum(log_copy));
	CHECK(dtv_paniclog_checksum(NULL) == false);
}

/* What the kernel of ours writes behind the log once it is signed, as seen in the RAM of a
 * machine that panicked: the sentence that sends to panic.apple.com. */
static void test_the_sentence_after_the_signature(void)
{
	static const char sentence[] =
	    "\nPlease go to https://panic.apple.com to report this panic\n";
	static uint8_t before[DTV_PANICLOG_BYTES];
	uint32_t end;
	uint32_t i;

	ram_random();
	write_log(2410, 98518, 71);
	/* The kernel clears the region at its start: zeros behind the last section. */
	end = get(DTV_PANICLOG_OTHER_LOG) + 71u;
	memset(log_copy + end, 0, DTV_PANICLOG_BYTES - end);
	put(DTV_PANICLOG_CRC, dtv_paniclog_crc32(log_copy + DTV_PANICLOG_CHECKED_FROM,
						 DTV_PANICLOG_BYTES - DTV_PANICLOG_CHECKED_FROM));
	memcpy(before, log_copy, DTV_PANICLOG_BYTES);
	CHECK(dtv_paniclog_trim(log_copy)); /* whole already: untouched */
	CHECK(memcmp(before, log_copy, DTV_PANICLOG_BYTES) == 0);

	memcpy(log_copy + end, sentence, sizeof(sentence) - 1u);
	CHECK(!dtv_paniclog_checksum(log_copy));
	CHECK(dtv_paniclog_trim(log_copy));
	CHECK(dtv_paniclog_checksum(log_copy));
	CHECK(memcmp(before, log_copy, DTV_PANICLOG_BYTES) == 0);

	/* A log with a byte changed stays as it is, sentence and all. */
	memcpy(log_copy + end, sentence, sizeof(sentence) - 1u);
	log_copy[DTV_PANICLOG_HEADER + 5u] ^= 1u;
	memcpy(before, log_copy, DTV_PANICLOG_BYTES);
	CHECK(!dtv_paniclog_trim(log_copy));
	CHECK(memcmp(before, log_copy, DTV_PANICLOG_BYTES) == 0);

	/* RAM of a cold start is no log. */
	ram_random();
	for (i = 0; i < 4u; i++) {
		log_copy[i] = 0u;
	}
	CHECK(!dtv_paniclog_trim(log_copy));
}

/* The CRC is the one of zlib and of bsd/libkern/crc32.c: the check value of the
 * standard, and a few lengths around a block. */
static void test_crc32(void)
{
	static const uint8_t zeros[64] = {0};
	uint8_t bytes[40];
	uint32_t i;

	for (i = 0; i < sizeof(bytes); i++) {
		bytes[i] = (uint8_t)i;
	}
	CHECK(dtv_paniclog_crc32(bytes, 0u) == 0x00000000u);
	/* "123456789": the check value of CRC-32. */
	CHECK(dtv_paniclog_crc32((const uint8_t *)"123456789", 9u) == 0xcbf43926u);
	CHECK(dtv_paniclog_crc32((const uint8_t *)"a", 1u) == 0xe8b7be43u);
	CHECK(dtv_paniclog_crc32((const uint8_t *)"abc", 3u) == 0x352441c2u);
	/* The last two are what zlib's crc32() answers for the same bytes. */
	CHECK(dtv_paniclog_crc32(zeros, 32u) == 0x190a55adu);
	CHECK(dtv_paniclog_crc32(bytes, 40u) == 0x0da62e3cu);
	/* The same bytes in two halves are not one CRC: the checksum is of the whole
	 * range at once, as XNU takes it. */
	CHECK(dtv_paniclog_crc32(bytes, 40u) != dtv_paniclog_crc32(bytes, 20u));
}

static void test_record(void)
{
	uint8_t record[DTV_PANICLOG_RECORD_BYTES];

	/* No record at all. */
	CHECK(!dtv_paniclog_record_ok(NULL));
	CHECK(dtv_paniclog_record_address(NULL) == 0u);
	/* The tree as it is packed: no copy. */
	memset(record, 0, sizeof(record));
	CHECK(!dtv_paniclog_record_ok(record));
	CHECK(dtv_paniclog_record_address(record) == 0u);
	/* An address, and no size: nothing. */
	record[0] = 0x00u;
	record[1] = 0x00u;
	record[2] = 0xf0u;
	record[3] = 0x7fu;
	CHECK(!dtv_paniclog_record_ok(record));
	/* The copy: 1 MiB at 0x7ff00000, little-endian. */
	record[8] = 0x00u;
	record[10] = 0x10u;
	CHECK(dtv_paniclog_record_ok(record));
	CHECK(dtv_paniclog_record_address(record) == 0x7ff00000ull);
	/* A size that is not the copy's, with the address right: half, twice, a
	 * page, and one byte less. */
	{
		uint32_t i;
		const uint32_t sizes[] = {0x8000u, 0x200000u, 0x4000u, 0xfffffu, 0x1000u};
		const uint64_t addresses[] = {0x7ff00000ull, 0x7ff01000ull, 0x7ff00001ull, 0ull, 0x140000000ull};

		for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
			memset(record, 0, sizeof(record));
			record[0] = 0x00u;
			record[1] = 0x00u;
			record[2] = 0xf0u;
			record[3] = 0x7fu;
			record[8] = (uint8_t)sizes[i];
			record[9] = (uint8_t)(sizes[i] >> 8);
			record[10] = (uint8_t)(sizes[i] >> 16);
			CHECK(!dtv_paniclog_record_ok(record));
			CHECK(dtv_paniclog_record_address(record) == 0u);
		}
		/* An address that is no page, or none, with the size right: the size is
		 * put back for each, since the loop before left its last one there. */
		for (i = 0; i < sizeof(addresses) / sizeof(addresses[0]); i++) {
			record[8] = 0x00u;
			record[9] = 0x00u;
			record[10] = 0x10u; /* 0x100000: the copy's size */

			uint64_t address = addresses[i];
			uint32_t b;

			for (b = 0; b < 8u; b++) {
				record[b] = (uint8_t)(address >> (8u * b));
			}
			/* On a page and not zero, the record is one, above 4 GiB as below
			 * (the kernel may put the copy anywhere); no page, or no address,
			 * it is none. */
			{
				int ok = address != 0ull && address % 0x4000ull == 0ull;

				CHECK(dtv_paniclog_record_ok(record) == ok);
				CHECK(dtv_paniclog_record_address(record) == (ok ? address : 0ull));
			}
		}
	}
}

/* ---- The root device the driver waits for ---------------------------------------------------- */

/* The UUID of the board's system volume, as the bench's serial log prints the
 * dictionary the kernel waits on (logs/uart_20261228-173424.log). */
#define BOARD_UUID "368C57E1-2C56-4EE3-8A6B-1C2D3E4F5A6B"
/* /chosen/root-matching, as tools/adt/adt.py writes it (root_matching_bytes). */
#define PACKED_MATCHING																				     \
	"<dict><key>IOProviderClass</key><string>IOMedia</string>"						     \
	"<key>IOPropertyMatch</key><dict><key>UUID</key><string>" BOARD_UUID "</string></dict></dict>\0"

static void test_root(void)
{
	static const uint8_t matching[] = PACKED_MATCHING;
	/* The same dictionary as OSSerialize prints it, each tag with its ID. */
	static const uint8_t logged[] = "<dict ID=\"0\"><key>IOProviderClass</key><string ID=\"1\">IOMedia</string>"
					"<key>IOPropertyMatch</key><dict ID=\"2\"><key>UUID</key><string ID=\"3\">" BOARD_UUID
					"</string></dict></dict>";
	/* /chosen/boot-uuid: 36 characters and their NUL, as tools.adt.adt packs it. */
	static const uint8_t boot_uuid[] = "9F1C2B7A-3D4E-4F50-8A6B-1C2D3E4F5A6B";
	char out[DTV_PANICLOG_ROOT_MAX];

	/* The board: the tree names the system volume, and the command line says
	 * nothing of the root. */
	memset(out, 0, sizeof(out));
	CHECK(dtv_paniclog_root(matching, sizeof(matching), NULL, 0u, NULL, out, sizeof(out)) ==
	      DTV_PANICLOG_ROOT_UUID);
	CHECK(strcmp(out, BOARD_UUID) == 0);
	/* The same from the serial log's form of the dictionary. */
	memset(out, 0, sizeof(out));
	CHECK(dtv_paniclog_root(logged, sizeof(logged) - 1u, NULL, 0u, NULL, out, sizeof(out)) ==
	      DTV_PANICLOG_ROOT_UUID);
	CHECK(strcmp(out, BOARD_UUID) == 0);
	/* The tree comes first: with both, it is the tree that is waited for. */
	CHECK(dtv_paniclog_root(matching, sizeof(matching), boot_uuid, sizeof(boot_uuid), "md0", out,
				sizeof(out)) == DTV_PANICLOG_ROOT_UUID);

	/* rd=uuid, with the UUID of the boot in the tree. */
	memset(out, 0, sizeof(out));
	CHECK(dtv_paniclog_root(NULL, 0u, boot_uuid, sizeof(boot_uuid), "uuid", out, sizeof(out)) ==
	      DTV_PANICLOG_ROOT_BOOT_UUID);
	CHECK(strcmp(out, "9F1C2B7A-3D4E-4F50-8A6B-1C2D3E4F5A6B") == 0);
	/* Without it, a boot that says uuid and has no boot-uuid names nothing. */
	CHECK(dtv_paniclog_root(NULL, 0u, NULL, 0u, "uuid", out, sizeof(out)) == DTV_PANICLOG_ROOT_NONE);
	CHECK(dtv_paniclog_root(NULL, 0u, boot_uuid, 36u, "uuid", out, sizeof(out)) ==
	      DTV_PANICLOG_ROOT_NONE);
	CHECK(dtv_paniclog_root(NULL, 0u, boot_uuid, 38u, "uuid", out, sizeof(out)) ==
	      DTV_PANICLOG_ROOT_NONE);

	/* A root named by its device. */
	memset(out, 0, sizeof(out));
	CHECK(dtv_paniclog_root(NULL, 0u, NULL, 0u, "disk0s2", out, sizeof(out)) == DTV_PANICLOG_ROOT_BSD_NAME);
	CHECK(strcmp(out, "disk0s2") == 0);
	CHECK(dtv_paniclog_root(NULL, 0u, NULL, 0u, "*disk2s1", out, sizeof(out)) == DTV_PANICLOG_ROOT_BSD_NAME);
	CHECK(strcmp(out, "disk2s1") == 0);
	/* Too long for out, or empty: nothing. */
	CHECK(dtv_paniclog_root(NULL, 0u, NULL, 0u, "", out, sizeof(out)) == DTV_PANICLOG_ROOT_NONE);
	CHECK(dtv_paniclog_root(NULL, 0u, NULL, 0u, "disk0s2", out, 3u) == DTV_PANICLOG_ROOT_NONE);
	CHECK(dtv_paniclog_root(NULL, 0u, NULL, 0u, "disk0s2", NULL, sizeof(out)) == DTV_PANICLOG_ROOT_NONE);

	/* A memory device or a network interface: the root is no disk. */
	CHECK(dtv_paniclog_root(NULL, 0u, NULL, 0u, "md0", out, sizeof(out)) == DTV_PANICLOG_ROOT_NO_DISK);
	CHECK(dtv_paniclog_root(NULL, 0u, NULL, 0u, "en0", out, sizeof(out)) == DTV_PANICLOG_ROOT_NO_DISK);

	/* Nothing names the root: the stock kernel takes the first Apple_HFS media it
	 * sees, which the driver cannot know. */
	CHECK(dtv_paniclog_root(NULL, 0u, NULL, 0u, NULL, out, sizeof(out)) == DTV_PANICLOG_ROOT_NONE);

	/* A tree whose root-matching is not the dictionary of the packer: none of its
	 * strings is read, wherever the bytes end. */
	{
		static const uint8_t *const broken[] = {
			(const uint8_t *)"",
			(const uint8_t *)"<dict>",
			(const uint8_t *)"<dict><key>UUID</key>",
			(const uint8_t *)"<dict><key>UUID</key><string",
			(const uint8_t *)"<dict><key>UUID</key><string ",
			(const uint8_t *)"<dict><key>UUID</key><string>",
			(const uint8_t *)"<dict><key>UUID</key><string></string></dict>",
			(const uint8_t *)"<dict><key>UUID</key><string>x",
			(const uint8_t *)"<dict><key>IOProviderClass</key><string>IOMedia</string></dict>",
		};
		uint32_t i;

		for (i = 0; i < sizeof(broken) / sizeof(broken[0]); i++) {
			uint32_t size = (uint32_t)strlen((const char *)broken[i]);

			/* Every length from the whole of it down to none: no read past the
			 * end, and nothing found. */
			for (; size != 0u; size--) {
				CHECK(dtv_paniclog_root(broken[i], size, NULL, 0u, NULL, out, sizeof(out)) ==
				      DTV_PANICLOG_ROOT_NONE);
			}
		}
	}
	/* The UUID that does not fit out is not cut short. */
	CHECK(dtv_paniclog_root(matching, sizeof(matching), NULL, 0u, NULL, out, 36u) ==
	      DTV_PANICLOG_ROOT_NONE);
}

/* ---- The disk -------------------------------------------------------------------------------- */

static uint8_t *out_buffer;
static uint8_t *whole_buffer; /* the disk whole, for the calls that go straight to the core */

/* One transfer into a buffer of exactly count blocks (a count past the disk gets
 * the smallest buffer there is, of one block, which is more than it may copy): what
 * the core answers, and whether it said the disk complete. */
static int transfer(struct dtv_paniclog_progress *progress, uint64_t block, uint64_t count, bool write,
		    bool *finished)
{
	size_t bytes = count <= F_BLOCKS ? (size_t)count * DTV_PANICLOG_BLOCK : DTV_PANICLOG_BLOCK;
	uint8_t *guard;
	int rc;

	free(out_buffer);
	out_buffer = malloc(bytes + 1u);
	memset(out_buffer, 0xa5, bytes + 1u);
	guard = out_buffer + bytes;
	*finished = false;
	rc = dtv_paniclog_transfer(progress, log_copy, block, count, write, out_buffer, finished);
	/* The byte past the buffer is never written. */
	CHECK(*guard == 0xa5u);
	return rc;
}

static void test_pieces_in_order(void)
{
	struct dtv_paniclog_progress progress;
	bool finished;
	uint64_t block;

	write_log(8192u, 0u, 0u);
	dtv_paniclog_progress_init(&progress);
	for (block = 0; block < F_BLOCKS; block += 64u) {
		CHECK(transfer(&progress, block, 64u, false, &finished) == DTV_PANICLOG_OK);
		CHECK(finished == (block + 64u == F_BLOCKS));
	}
	CHECK(progress.finished);
	/* Read again: served, and never complete a second time. */
	CHECK(transfer(&progress, 0u, F_BLOCKS, false, &finished) == DTV_PANICLOG_OK);
	CHECK(!finished);
}

static void test_out_of_order(void)
{
	struct dtv_paniclog_progress progress;
	bool finished;

	/* A probe of a partition scheme: the first sectors, then the last ones. It is
	 * no read of the disk to its end: the end was read, the middle was not. */
	write_log(8192u, 0u, 0u);
	dtv_paniclog_progress_init(&progress);
	CHECK(transfer(&progress, 0u, 8u, false, &finished) == DTV_PANICLOG_OK && !finished);
	CHECK(transfer(&progress, F_BLOCKS - 8u, 8u, false, &finished) == DTV_PANICLOG_OK);
	CHECK(!finished);
	/* More of both ends: never complete while a block in the middle was not. */
	CHECK(transfer(&progress, 8u, 500u, false, &finished) == DTV_PANICLOG_OK && !finished);
	CHECK(transfer(&progress, F_BLOCKS - 500u, 492u, false, &finished) == DTV_PANICLOG_OK);
	CHECK(!finished);
	/* The gap is closed: the disk was read to its end, block by block, and it is
	 * complete on the read that closed it. */
	CHECK(transfer(&progress, 508u, F_BLOCKS - 1008u, false, &finished) == DTV_PANICLOG_OK);
	CHECK(finished && progress.finished);
	/* Complete once: read again, and again. */
	CHECK(transfer(&progress, 0u, F_BLOCKS, false, &finished) == DTV_PANICLOG_OK && !finished);
	CHECK(transfer(&progress, 0u, F_BLOCKS, false, &finished) == DTV_PANICLOG_OK && !finished);

	/* The end first, then the disk in two that stop one block short of it: the
	 * second of them reads the last block that was missing, and completes the
	 * disk; the end, read again after, says nothing more. */
	dtv_paniclog_progress_init(&progress);
	CHECK(transfer(&progress, F_BLOCKS - 1u, 1u, false, &finished) == DTV_PANICLOG_OK && !finished);
	CHECK(transfer(&progress, 0u, F_BLOCKS / 2u, false, &finished) == DTV_PANICLOG_OK && !finished);
	CHECK(transfer(&progress, F_BLOCKS / 2u, F_BLOCKS / 2u - 1u, false, &finished) == DTV_PANICLOG_OK);
	CHECK(finished && progress.blocks == F_BLOCKS);
	CHECK(transfer(&progress, F_BLOCKS - 1u, 1u, false, &finished) == DTV_PANICLOG_OK);
	CHECK(!finished);

	/* From the middle only, to the end: the beginning was never read. One block
	 * at the start, and the disk is complete: the order of the reads is none. */
	dtv_paniclog_progress_init(&progress);
	CHECK(transfer(&progress, 1u, F_BLOCKS - 1u, false, &finished) == DTV_PANICLOG_OK);
	CHECK(!finished);
	CHECK(progress.blocks == F_BLOCKS - 1u);
	CHECK(transfer(&progress, F_BLOCKS - 1u, 1u, false, &finished) == DTV_PANICLOG_OK);
	CHECK(!finished && progress.blocks == F_BLOCKS - 1u);
	CHECK(transfer(&progress, 0u, 1u, false, &finished) == DTV_PANICLOG_OK);
	CHECK(finished && progress.blocks == F_BLOCKS);

	/* Every block on its own, in the order of a prime's steps around the disk:
	 * complete on the last, which is whichever lands on the last unread block. */
	write_log(8192u, 0u, 0u);
	dtv_paniclog_progress_init(&progress);
	{
		uint64_t step;
		uint64_t at;
		uint32_t seen = 0u;
		uint8_t seen_blocks[2048];

		memset(seen_blocks, 0, sizeof(seen_blocks));
		for (step = 0; step < F_BLOCKS; step++) {
			at = (step * 997u) % F_BLOCKS;
			if (seen_blocks[at]) {
				continue;
			}
			seen_blocks[at] = 1u;
			seen++;
			CHECK(transfer(&progress, at, 1u, false, &finished) == DTV_PANICLOG_OK);
			CHECK(finished == (seen == F_BLOCKS));
		}
		CHECK(seen == F_BLOCKS && progress.finished);
	}
}

static void test_past_the_end(void)
{
	struct dtv_paniclog_progress progress;
	bool finished;

	write_log(8192u, 0u, 0u);
	dtv_paniclog_progress_init(&progress);
	/* One block past the last. */
	CHECK(transfer(&progress, F_BLOCKS, 1u, false, &finished) == DTV_PANICLOG_ERANGE);
	CHECK(!finished);
	/* The last block and one more. */
	CHECK(transfer(&progress, F_BLOCKS - 1u, 2u, false, &finished) == DTV_PANICLOG_ERANGE);
	CHECK(!finished);
	/* Far past it: the count does not wrap. */
	CHECK(transfer(&progress, F_BLOCKS - 1u, UINT64_MAX, false, &finished) == DTV_PANICLOG_ERANGE);
	CHECK(transfer(&progress, UINT64_MAX, UINT64_MAX, false, &finished) == DTV_PANICLOG_ERANGE);
	CHECK(transfer(&progress, UINT64_MAX, 2u, false, &finished) == DTV_PANICLOG_ERANGE);
	CHECK(transfer(&progress, 2u, UINT64_MAX, false, &finished) == DTV_PANICLOG_ERANGE);
	CHECK(!finished && !progress.finished);
	/* Nothing of that was a read: the whole disk still completes it. */
	CHECK(progress.blocks == 0u);
	CHECK(transfer(&progress, 0u, F_BLOCKS, false, &finished) == DTV_PANICLOG_OK);
	CHECK(finished && progress.blocks == F_BLOCKS);
	/* A count of zero, and no state, log or buffer: refused, and the disk is no
	 * further read. These go straight to the core, into the buffer of the whole
	 * disk, which none of them writes. */
	CHECK(transfer(&progress, 0u, 0u, false, &finished) == DTV_PANICLOG_EINVAL);
	{
		struct dtv_paniclog_progress fresh;
		struct dtv_paniclog_progress before;

		dtv_paniclog_progress_init(&fresh);
		before = fresh;
		CHECK(dtv_paniclog_transfer(NULL, log_copy, 0u, 1u, false, whole_buffer, &finished) == DTV_PANICLOG_EINVAL);
		CHECK(dtv_paniclog_transfer(&fresh, NULL, 0u, 1u, false, whole_buffer, &finished) == DTV_PANICLOG_EINVAL);
		CHECK(dtv_paniclog_transfer(&fresh, log_copy, 0u, 0u, false, whole_buffer, &finished) == DTV_PANICLOG_EINVAL);
		CHECK(dtv_paniclog_transfer(&fresh, log_copy, 0u, 1u, false, NULL, &finished) == DTV_PANICLOG_EINVAL);
		CHECK(!finished && memcmp(&before, &fresh, sizeof(fresh)) == 0);
		/* No place to say it is complete: the read is served all the same. */
		CHECK(dtv_paniclog_transfer(&fresh, log_copy, 0u, 1u, false, whole_buffer, NULL) == DTV_PANICLOG_OK);
		CHECK(fresh.blocks == 1u);
	}
}

static void test_write_refused(void)
{
	struct dtv_paniclog_progress progress;
	bool finished;
	uint64_t block;

	write_log(8192u, 0u, 0u);
	dtv_paniclog_progress_init(&progress);
	/* Anywhere on the disk: nothing is copied, and nothing counts as read. */
	for (block = 0; block < F_BLOCKS; block += 256u) {
		CHECK(transfer(&progress, block, 256u, true, &finished) == DTV_PANICLOG_EREADONLY);
		CHECK(!finished);
	}
	CHECK(progress.blocks == 0u);
	/* The disk is still whole to be read. */
	CHECK(transfer(&progress, 0u, F_BLOCKS, false, &finished) == DTV_PANICLOG_OK);
	CHECK(finished);
}

static void test_whole_at_once_and_full_size(void)
{
	struct dtv_paniclog_progress progress;
	bool finished;

	/* The log of the full size, read in one request: every byte is in the
	 * destination, the header as the kernel left it, and the last byte. */
	write_log(DTV_PANICLOG_BYTES - DTV_PANICLOG_HEADER, 0u, 0u);
	CHECK(dtv_paniclog_valid(log_copy, NULL));
	dtv_paniclog_progress_init(&progress);
	CHECK(transfer(&progress, 0u, F_BLOCKS, false, &finished) == DTV_PANICLOG_OK);
	CHECK(finished && progress.finished);
	CHECK(memcmp(out_buffer, log_copy, DTV_PANICLOG_BYTES) == 0);

	/* A piece from the middle: what is copied is what lies there, from the first
	 * byte asked for. */
	dtv_paniclog_progress_init(&progress);
	CHECK(transfer(&progress, 1000u, 3u, false, &finished) == DTV_PANICLOG_OK && !finished);
	CHECK(memcmp(out_buffer, log_copy + 1000u * DTV_PANICLOG_BLOCK, 3u * DTV_PANICLOG_BLOCK) == 0);
	CHECK(progress.blocks == 3u);
}

int main(void)
{
	log_copy = malloc(DTV_PANICLOG_BYTES);
	whole_buffer = malloc(DTV_PANICLOG_BYTES);
	if (log_copy == NULL || whole_buffer == NULL) {
		printf("FAIL: no memory for the copy\n");
		return 1;
	}
	test_no_log();
	test_a_log();
	test_magic_but_offsets_outside();
	test_wrong_checksum();
	test_the_sentence_after_the_signature();
	test_crc32();
	test_record();
	test_root();
	test_pieces_in_order();
	test_out_of_order();
	test_past_the_end();
	test_write_refused();
	test_whole_at_once_and_full_size();
	printf("%u checks, %u failed\n", checks, failures);
	free(out_buffer);
	free(whole_buffer);
	free(log_copy);
	return failures != 0u ? 1 : 0;
}
