/*
 * The NVRAM of macOS, kept on the disk: nvram.bin behind the payload (see nvram.h).
 *
 * The firmware joins the files of ramfsfile into one ramdisk, one after the other, and says
 * in /chosen/linux,initrd-start and -end where it is.  The file is looked for at the very
 * end of that region, and nowhere else: the firmware may pad between the files, and a file
 * found anywhere else would be a guess.  It is known by its length and by what it holds.
 *
 * SPDX-License-Identifier: MIT
 */

#include "nvram.h"

#include "adt.h"
#include "board.h"
#include "pl011.h"

#define NVRAM_SIG_BANK 0x5au	/* the signature of the bank's own partition */
#define NVRAM_CHRP_HEADER 16u	/* sizeof(struct chrp_nvram_header) */
#define NVRAM_ADLER_AT 16u	/* the Adler-32, little-endian */
#define NVRAM_GENERATION_AT 20u /* the generation, little-endian: the sum starts here */

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

/* Whether the 16 bytes at p are the header of a bank of the format 2: xnu's
 * nvram_validate_header_v1v2(), which compares the name over the six bytes of "2nvram". */
static int is_bank_header(const uint8_t *p)
{
	uint32_t sum;
	uint32_t i;

	if (p[0] != NVRAM_SIG_BANK || p[4] != '2' || p[5] != 'n' || p[6] != 'v' || p[7] != 'r' ||
	    p[8] != 'a' || p[9] != 'm') {
		return 0;
	}
	/* xnu's chrp_checksum(): the signature byte and the bytes from len to the end of the
	 * header, the carry folded back in. */
	sum = p[0];
	for (i = 2u; i < NVRAM_CHRP_HEADER; i++) {
		sum += p[i];
	}
	while (sum > 0xffu) {
		sum = (sum & 0xffu) + (sum >> 8);
	}
	return sum == p[1];
}

/* xnu's adler32_with_version(): the bank from its generation field on.  xnu folds the sum
 * every 5000 bytes and this at every byte: the same sum. */
static uint32_t adler32(const uint8_t *bank)
{
	uint32_t low = 1u;
	uint32_t high = 0u;
	uint32_t i;

	for (i = NVRAM_GENERATION_AT; i < NVRAM_BANK_BYTES; i++) {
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

int nvram_bank_state(const uint8_t *bank)
{
	if (!is_bank_header(bank)) {
		return NVRAM_BANK_BLANK;
	}
	/* xnu panics on a bank whose header fits and whose Adler-32 does not
	 * (unserializeImage()): that bank was cut in its write. */
	return adler32(bank) == le32(bank + NVRAM_ADLER_AT) ? NVRAM_BANK_VALID : NVRAM_BANK_TORN;
}

uint32_t nvram_generation(const uint8_t *bank)
{
	return nvram_bank_state(bank) == NVRAM_BANK_VALID ? le32(bank + NVRAM_GENERATION_AT) : 0u;
}

int nvram_newest(const uint8_t *banks)
{
	uint32_t last = 0u;
	int found = -1;
	uint32_t i;

	/* xnu's findCurrentBank(): each valid bank whose generation is not below the greatest
	 * seen so far becomes the current one.  On the plain 32 bits, as there: the rule goes
	 * wrong once in 2^32 saves, when the generation wraps, and the kernel applies it again
	 * when the controller registers and then writes over the other bank. */
	for (i = 0u; i < NVRAM_BANKS; i++) {
		const uint8_t *bank = banks + i * NVRAM_BANK_BYTES;

		if (nvram_bank_state(bank) != NVRAM_BANK_VALID) {
			continue;
		}
		if (found < 0 || le32(bank + NVRAM_GENERATION_AT) >= last) {
			last = le32(bank + NVRAM_GENERATION_AT);
			found = (int)i;
		}
	}
	return found;
}

static void copy_bytes(uint8_t *to, const uint8_t *from, uint32_t length)
{
	uint32_t i;

	for (i = 0u; i < length; i++) {
		to[i] = from[i];
	}
}

static void zero_bytes(uint8_t *to, uint32_t length)
{
	uint32_t i;

	for (i = 0u; i < length; i++) {
		to[i] = 0u;
	}
}

int nvram_region_has_file(uint64_t start, uint64_t size)
{
	const uint8_t *file;

	/* A region that is the file alone is no ramdisk of ours to take it from: there would
	 * be nothing left for a payload. */
	if (start == 0u || size <= NVRAM_FILE_BYTES || start > UINT64_MAX - size) {
		return 0;
	}
	file = (const uint8_t *)(uintptr_t)(start + size - NVRAM_FILE_BYTES);
	/* Known by its length and by the header of one of its banks, either: a power cut in the
	 * write of a bank can take the header of that one too (seen on the board: the first
	 * bank's, and the file was not known any more).  The other may be torn or blank;
	 * nvram_load() looks at both.  The payload alone ends with whatever its last bytes are,
	 * which are not a bank's header: 2nvram in a CHRP header of the right checksum. */
	return is_bank_header(file) || is_bank_header(file + NVRAM_BANK_BYTES);
}

int nvram_load(uint64_t start, uint64_t *size, struct nvram_file *out)
{
	const uint8_t *file;
	uint32_t i;
	int newest;
	int result;

	if (size == 0 || out == 0 || !nvram_region_has_file(start, *size)) {
		return NVRAM_NONE;
	}
	file = (const uint8_t *)(uintptr_t)(start + *size - NVRAM_FILE_BYTES);
	newest = nvram_newest(file);
	/* The file goes off the region whatever its banks are: what stands behind the payload
	 * is this file, and not a root image for fdt_initrd_root() to find. */
	*size -= NVRAM_FILE_BYTES;
	zero_bytes(out->banks, NVRAM_FILE_BYTES);
	out->current = 0u;
	/* No whole bank: the kernel is given none, and the tree keeps the empty bank it was
	 * packed with (the caller leaves the tree as it is on NVRAM_NO_BANK). */
	result = newest < 0 ? NVRAM_NO_BANK : NVRAM_LOADED;
	for (i = 0u; i < NVRAM_BANKS; i++) {
		const uint8_t *bank = file + i * NVRAM_BANK_BYTES;

		/* A torn bank is blanked: xnu picks the bank it overwrites next from the header
		 * of each alone, and would take a torn one for a bank in use and write over the
		 * whole one. */
		if (nvram_bank_state(bank) == NVRAM_BANK_VALID) {
			copy_bytes(out->banks + i * NVRAM_BANK_BYTES, bank, NVRAM_BANK_BYTES);
		}
	}
	if (newest >= 0) {
		out->current = (uint32_t)newest;
	}
	return result;
}

/* The file as the loader took it off the ramdisk of the firmware (main.c): in the loader's
 * own memory, which nothing unpacks over or copies the kernel onto, and where the MMU was
 * off when it was filled.  Read when the ADT is built (nvram_adt). */
struct nvram_file nvram;

int nvram_trim(uint64_t *size, uint64_t payload_size)
{
	if (size == 0 || payload_size == 0u || *size < payload_size ||
	    *size - payload_size >= NVRAM_FILE_BYTES + NVRAM_ROOT_ALIGN) {
		return 0;
	}
	*size = payload_size;
	return 1;
}

/* A 32-bit number in decimal: a generation is not below a thousand. */
static void put_decimal(uintptr_t uart, uint32_t value)
{
	char digits[10];
	int n = 0;

	do {
		digits[n++] = (char)('0' + value % 10u);
		value /= 10u;
	} while (value != 0 && n < (int)sizeof(digits));
	while (n > 0) {
		pl011_putc(uart, digits[--n]);
	}
}

void nvram_report(uintptr_t uart, int state, const struct nvram_file *file)
{
	pl011_puts(uart, "nvram:   ");
	if (state == NVRAM_LOADED) {
		pl011_puts(uart, "from the disk, bank ");
		put_decimal(uart, file->current);
		pl011_puts(uart, ", generation ");
		put_decimal(uart, nvram_generation(file->banks + file->current * NVRAM_BANK_BYTES));
	} else if (state == NVRAM_NO_BANK) {
		pl011_puts(uart, "empty (a file is there and no bank of it is whole)");
	} else {
		pl011_puts(uart, "empty (no file)");
	}
	pl011_puts(uart, "\n");
}

/*
 * The banks in the ADT that the kernel is given, in place.  /chosen/nvram-proxy-data is the
 * current bank (one bank: IONVRAMCHRPHandler::init() requires the image to be of the size of
 * one), /chosen/nvram-current-bank its number, and /chosen/dtv-nvram-banks both banks, the
 * torn one blanked, which the driver DtvNvram starts from (kexts/DtvGraphics/DtvNvram.cpp).
 * The kernel reads the first two; the third is ours.
 *
 * Nothing is written unless all three properties are there, each of its exact size, and a
 * bank is valid: a tree packed without the third is left as it was packed, with its empty
 * bank.  Returns 1 when the three were written, 0 when nothing was.
 */
int nvram_adt(uint8_t *adt, const struct nvram_file *file)
{
	uint8_t *proxy;
	uint8_t *banks;
	uint8_t *current;
	int proxy_len = 0;
	int banks_len = 0;
	int current_len = 0;

	if (adt == 0 || file == 0) {
		return 0;
	}
	proxy = adt_prop(adt, "/chosen", "nvram-proxy-data", &proxy_len);
	banks = adt_prop(adt, "/chosen", "dtv-nvram-banks", &banks_len);
	current = adt_prop(adt, "/chosen", "nvram-current-bank", &current_len);
	if (proxy == 0 || banks == 0 || current == 0 || proxy_len != (int)NVRAM_BANK_BYTES ||
	    banks_len != (int)NVRAM_FILE_BYTES || current_len != 4) {
		return 0;
	}
	if (file->current >= NVRAM_BANKS ||
	    nvram_bank_state(file->banks + file->current * NVRAM_BANK_BYTES) != NVRAM_BANK_VALID) {
		return 0;
	}
	copy_bytes(banks, file->banks, NVRAM_FILE_BYTES);
	copy_bytes(proxy, file->banks + file->current * NVRAM_BANK_BYTES, NVRAM_BANK_BYTES);
	/* Little-endian, as the other u32 of the node (tools/adt/adt.py: u32()). */
	current[0] = (uint8_t)file->current;
	current[1] = 0u;
	current[2] = 0u;
	current[3] = 0u;
	return 1;
}
