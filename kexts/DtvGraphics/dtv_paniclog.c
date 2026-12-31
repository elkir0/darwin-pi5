/*
 * The panic log of the kernel as a disk: the core (see dtv_paniclog.h).
 *
 * The layout of the header is read in osfmk/kern/debug.h of xnu-12377.121.6: the magic,
 * the checksum, the version, the flags, then the log, the stackshot and the other log,
 * each as an offset from the first byte of the copy and a length. The checksum is the
 * one of PE_update_panic_crc (pexpert/arm/pe_init.c): crc32() over everything after
 * eph_crc, to the end of the region.
 *
 * SPDX-License-Identifier: MIT
 */

#include "dtv_paniclog.h"

#include <stddef.h>
#include <string.h>

/* A 32-bit little-endian word at offset, read byte by byte: the copy may sit at any
 * address. */
static uint32_t word(const uint8_t *log, uint32_t offset)
{
	return (uint32_t)log[offset] | (uint32_t)log[offset + 1u] << 8 |
	       (uint32_t)log[offset + 2u] << 16 | (uint32_t)log[offset + 3u] << 24;
}

/* The CRC-32 of the buffer, as crc32() of bsd/libkern/crc32.c computes it: the
 * reflected polynomial 0x04c11db7, by nibbles. */
uint32_t dtv_paniclog_crc32(const uint8_t *data, uint32_t size)
{
	static const uint32_t table[16] = {
	    0x00000000u, 0x1db71064u, 0x3b6e20c8u, 0x26d930acu, 0x76dc4190u, 0x6b6b51f4u,
	    0x4db26158u, 0x5005713cu, 0xedb88320u, 0xf00f9344u, 0xd6d6a3e8u, 0xcb61b38cu,
	    0x9b64c2b0u, 0x86d3d2d4u, 0xa00ae278u, 0xbdbdf21cu,
	};
	uint32_t crc = 0xffffffffu;
	uint32_t i;

	for (i = 0; i < size; i++) {
		crc = (crc >> 4) ^ table[(crc ^ data[i]) & 0xfu];
		crc = (crc >> 4) ^ table[(crc ^ (data[i] >> 4)) & 0xfu];
	}
	return crc ^ 0xffffffffu;
}

/* Whether the section described at at (its offset, then its length) begins no
 * earlier than the header and ends no later than the copy. */
static int section_inside(const uint8_t *log, uint32_t at)
{
	uint32_t offset = word(log, at);
	uint32_t length = word(log, at + 4u);

	return offset >= DTV_PANICLOG_HEADER && offset <= DTV_PANICLOG_BYTES &&
	       length <= DTV_PANICLOG_BYTES - offset;
}

bool dtv_paniclog_valid(const uint8_t *log, struct dtv_paniclog_info *out)
{
	struct dtv_paniclog_info info;

	if (log == NULL || word(log, 0) != DTV_PANICLOG_MAGIC) {
		return false;
	}
	info.version = word(log, DTV_PANICLOG_VERSION);
	info.panic_log_offset = word(log, DTV_PANICLOG_PANIC_LOG);
	info.panic_log_length = word(log, DTV_PANICLOG_PANIC_LOG + 4u);
	info.stackshot_offset = word(log, DTV_PANICLOG_STACKSHOT);
	info.stackshot_length = word(log, DTV_PANICLOG_STACKSHOT + 4u);
	info.other_log_offset = word(log, DTV_PANICLOG_OTHER_LOG);
	info.other_log_length = word(log, DTV_PANICLOG_OTHER_LOG + 4u);

	/* RAM holds anything after a cold start: the log is what tells a panic log
	 * from the rest, so it must be there and whole inside the copy. */
	if (info.panic_log_length == 0u || !section_inside(log, DTV_PANICLOG_PANIC_LOG)) {
		return false;
	}
	/* The stackshot and the other log may be missing, which is a length of zero.
	 * With bytes, they are inside as the log is: nothing a reader is told of
	 * leads past the copy. */
	if (info.stackshot_length != 0u && !section_inside(log, DTV_PANICLOG_STACKSHOT)) {
		return false;
	}
	if (info.other_log_length != 0u && !section_inside(log, DTV_PANICLOG_OTHER_LOG)) {
		return false;
	}
	if (out != NULL) {
		*out = info;
	}
	return true;
}

bool dtv_paniclog_checksum(const uint8_t *log)
{
	if (log == NULL) {
		return false;
	}
	return word(log, DTV_PANICLOG_CRC) ==
	       dtv_paniclog_crc32(log + DTV_PANICLOG_CHECKED_FROM,
				  DTV_PANICLOG_BYTES - DTV_PANICLOG_CHECKED_FROM);
}

/* The CRC-32 of the first bytes of data, then of zeros up to size. */
static uint32_t crc32_with_zeros(const uint8_t *data, uint32_t bytes, uint32_t size)
{
	uint32_t crc = dtv_paniclog_crc32(data, bytes) ^ 0xffffffffu;
	uint32_t i;
	uint32_t bit;

	for (i = bytes; i < size; i++) {
		for (bit = 0; bit < 8u; bit++) {
			crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
		}
	}
	return crc ^ 0xffffffffu;
}

bool dtv_paniclog_trim(uint8_t *log)
{
	struct dtv_paniclog_info info;
	uint32_t end;
	uint32_t i;

	if (!dtv_paniclog_valid(log, &info)) {
		return false;
	}
	if (dtv_paniclog_checksum(log)) {
		return true;
	}
	end = info.panic_log_offset + info.panic_log_length;
	if (info.stackshot_length != 0u && info.stackshot_offset + info.stackshot_length > end) {
		end = info.stackshot_offset + info.stackshot_length;
	}
	if (info.other_log_length != 0u && info.other_log_offset + info.other_log_length > end) {
		end = info.other_log_offset + info.other_log_length;
	}
	if (word(log, DTV_PANICLOG_CRC) !=
	    crc32_with_zeros(log + DTV_PANICLOG_CHECKED_FROM, end - DTV_PANICLOG_CHECKED_FROM,
			     DTV_PANICLOG_BYTES - DTV_PANICLOG_CHECKED_FROM)) {
		return false;
	}
	for (i = end; i < DTV_PANICLOG_BYTES; i++) {
		log[i] = 0u;
	}
	return true;
}

/* The page of the kernel on these boards: 16 KiB (arm64). */
#define DTV_PANICLOG_PAGE 0x4000u

bool dtv_paniclog_record_ok(const uint8_t *record)
{
	return record != NULL && dtv_paniclog_record_address(record) != 0u;
}

uint64_t dtv_paniclog_record_address(const uint8_t *record)
{
	uint64_t address = 0u;
	uint64_t size = 0u;
	uint32_t i;

	if (record == NULL) {
		return 0u;
	}
	for (i = 0; i < 8u; i++) {
		address |= (uint64_t)record[i] << (8u * i);
		size |= (uint64_t)record[8u + i] << (8u * i);
	}
	/* The copy whole, on a page; an address of zero, which is no address, is
	 * returned as what it is. */
	if (size != DTV_PANICLOG_BYTES || (address & (DTV_PANICLOG_PAGE - 1u)) != 0u) {
		return 0u;
	}
	return address;
}

/* The length of text. */
static uint32_t text_length(const char *text)
{
	const char *p = text;

	while (*p != '\0') {
		p++;
	}
	return (uint32_t)(p - text);
}

/* Whether text begins with word. */
static int begins(const char *text, const char *word)
{
	while (*word != '\0' && *text == *word) {
		text++;
		word++;
	}
	return *word == '\0';
}

/* Copies length bytes of text into out, with a NUL, when out_size holds them. */
static int copy_text(char *out, uint32_t out_size, const char *text, uint32_t length)
{
	if (out == NULL || length == 0u || length + 1u > out_size) {
		return 0;
	}
	memcpy(out, text, length);
	out[length] = '\0';
	return 1;
}

/* Whether p, of a property of size bytes, is the byte text begins with: no read past
 * the property. */
static int is_text(const uint8_t *p, uint32_t size, const char *text)
{
	while (size != 0u && *text != '\0' && *p == (uint8_t)*text) {
		p++;
		size--;
		text++;
	}
	return *text == '\0';
}

/*
 * The text of the <string> that follows <key>key</key> in an XML dictionary as
 * OSSerialize writes it (the attributes of a tag are skipped: each one has an ID).
 * The string is in *text for *length bytes, inside the property. 1 when found.
 */
static int xml_string_after(const uint8_t *xml, uint32_t size, const char *key, const char **text,
			    uint32_t *length)
{
	uint32_t i;
	uint32_t n;

	for (i = 0; i < size; i++) {
		if (xml[i] != '<' || !is_text(xml + i, size - i, "<key>")) {
			continue;
		}
		i += 5;
		if (!is_text(xml + i, size - i, key)) {
			continue;
		}
		i += text_length(key);
		if (!is_text(xml + i, size - i, "</key>")) {
			continue;
		}
		i += 6;
		while (i < size &&
		       (xml[i] == ' ' || xml[i] == '\n' || xml[i] == '\t' || xml[i] == '\r')) {
			i++;
		}
		if (!is_text(xml + i, size - i, "<string")) {
			return 0;
		}
		while (i < size && xml[i] != '>') {
			i++;
		}
		if (i == size) {
			return 0;
		}
		i++;
		n = i;
		while (i < size && xml[i] != '<') {
			i++;
		}
		if (i == size || i == n) {
			return 0;
		}
		*text = (const char *)xml + n;
		*length = i - n;
		return 1;
	}
	return 0;
}

int dtv_paniclog_root(const uint8_t *root_matching, uint32_t size, const uint8_t *boot_uuid,
		      uint32_t boot_uuid_size, const char *rd, char *out, uint32_t out_size)
{
	const char *text = NULL;
	uint32_t length = 0u;

	/* /chosen/root-matching, as the packer writes it for the APFS route: the
	 * kernel itself waits for an IOMedia of that UUID. */
	if (root_matching != NULL &&
	    xml_string_after(root_matching, size, "UUID", &text, &length) &&
	    copy_text(out, out_size, text, length)) {
		return DTV_PANICLOG_ROOT_UUID;
	}
	if (rd == NULL) {
		return DTV_PANICLOG_ROOT_NONE;
	}
	if (begins(rd, "uuid")) {
		/* rd=uuid: the kernel waits for the media of /chosen/boot-uuid, a text
		 * of 37 bytes with its NUL. */
		if (boot_uuid != NULL && boot_uuid_size == 37u &&
		    copy_text(out, out_size, (const char *)boot_uuid, 36u)) {
			return DTV_PANICLOG_ROOT_BOOT_UUID;
		}
		return DTV_PANICLOG_ROOT_NONE;
	}
	if (begins(rd, "md") || begins(rd, "en")) {
		/* A memory device or a network interface: the root is no disk, and
		 * no disk number is taken from the startup disk. */
		return DTV_PANICLOG_ROOT_NO_DISK;
	}
	/* rd=*disk0s2: the star says the name was given by hand. */
	if (*rd == '*') {
		rd++;
	}
	if (copy_text(out, out_size, rd, text_length(rd))) {
		return DTV_PANICLOG_ROOT_BSD_NAME;
	}
	return DTV_PANICLOG_ROOT_NONE;
}

void dtv_paniclog_progress_init(struct dtv_paniclog_progress *progress)
{
	memset(progress->read, 0, sizeof(progress->read));
	progress->blocks = 0u;
	progress->finished = false;
}

int dtv_paniclog_transfer(struct dtv_paniclog_progress *progress, const uint8_t *log,
			  uint64_t block, uint64_t count, bool write, void *out, bool *finished)
{
	uint64_t begin;
	uint64_t end;

	if (finished != NULL) {
		*finished = false;
	}
	if (progress == NULL || log == NULL || out == NULL || count == 0u) {
		return DTV_PANICLOG_EINVAL;
	}
	if (write) {
		return DTV_PANICLOG_EREADONLY;
	}
	if (block >= DTV_PANICLOG_BYTES / DTV_PANICLOG_BLOCK ||
	    count > DTV_PANICLOG_BYTES / DTV_PANICLOG_BLOCK - block) {
		return DTV_PANICLOG_ERANGE;
	}
	begin = block * DTV_PANICLOG_BLOCK;
	end = begin + count * DTV_PANICLOG_BLOCK;
	memcpy(out, log + begin, (size_t)(end - begin));

	/* Every block of the read that was not read before is counted once. When the
	 * last of them is, the disk has been read to its end, whatever order the reads
	 * came in; a read of the end alone leaves the rest unread. */
	for (block = begin / DTV_PANICLOG_BLOCK; block < end / DTV_PANICLOG_BLOCK; block++) {
		uint8_t *bit = &progress->read[block / 8u];
		uint8_t mask = (uint8_t)(1u << (block % 8u));

		if ((*bit & mask) == 0u) {
			*bit |= mask;
			progress->blocks++;
		}
	}
	if (progress->blocks == DTV_PANICLOG_BLOCKS && !progress->finished) {
		progress->finished = true;
		if (finished != NULL) {
			*finished = true;
		}
	}
	return DTV_PANICLOG_OK;
}
