#ifndef DARWINTV_NVRAM_H
#define DARWINTV_NVRAM_H

#include <stdint.h>

/*
 * The NVRAM of macOS, kept on the disk: nvram.bin, the file of 32 KiB that the firmware
 * loads behind the payload when config.txt says ramfsfile=payload.bin,nvram.bin
 * (tools/adt/nvram.py, tools/installer/boot.py).  The loader takes it off the end of the
 * ramdisk region and copies its banks into the ADT, before anything else looks at the
 * region.  Without a usable file the tree is left as it was packed: one empty bank.
 *
 * The file is two CHRP v2 banks of 16 KiB in Apple's layout, written in turn; the newest
 * whole one wins.  The layout and both checksums are read in xnu's
 * iokit/Kernel/IONVRAMCHRPHandler.cpp: chrp_nvram_header, apple_nvram_header,
 * chrp_checksum(), adler32_with_version(), findCurrentBank(), serializeVariables().  Two
 * banks and the file of 32 KiB after Pectin (https://github.com/Cosmo/pectin),
 * drivers/nvram/nvram_bank.hpp and kernel/shim/nvram.cpp, commit 9648529 (MIT).
 *
 * The same rules are in the driver's core, kexts/DtvGraphics/dtv_nvram.c, which this
 * cannot include; tests/test_loader_nvram.py runs both against one model.
 */

/* One bank, and the file: as /chosen/nvram-bank-size and nvram-bank-count say. */
#define NVRAM_BANK_BYTES 0x4000u
#define NVRAM_BANKS 2u
#define NVRAM_FILE_BYTES (NVRAM_BANK_BYTES * NVRAM_BANKS)

/* What a bank of the file is. */
#define NVRAM_BANK_BLANK 0 /* no signature of a bank: never written */
#define NVRAM_BANK_VALID 1 /* the name and both checksums fit */
#define NVRAM_BANK_TORN 2  /* the header of a bank, and a wrong Adler-32: a write cut */

/* The file as the loader took it off the ramdisk (main.c): read when the ADT is built. */
extern struct nvram_file nvram;

/* A root image begins at a multiple of 16 KiB past the payload (fdt_initrd_root). */
#define NVRAM_ROOT_ALIGN 0x4000u

/* What became of the file at the end of the ramdisk region (nvram_load). */
#define NVRAM_NONE 0	/* there is none: the tree stays as it was packed */
#define NVRAM_LOADED 1	/* the newest whole bank was taken out of it */
#define NVRAM_NO_BANK 2 /* a file is there and no bank of it is whole: as none */

struct nvram_file {
	/* Both banks as the kernel and the driver are given them: the torn one blanked. */
	uint8_t banks[NVRAM_FILE_BYTES];
	/* The bank that was current: 0 or 1. */
	uint32_t current;
};

/* Whether a bank of NVRAM_BANK_BYTES is blank, valid or torn. */
int nvram_bank_state(const uint8_t *bank);

/* The generation of a valid bank, as its header carries it; 0 for any other bank. */
uint32_t nvram_generation(const uint8_t *bank);

/*
 * The bank the kernel starts from, as xnu's findCurrentBank() chooses: the valid one whose
 * generation is not below any other's, the last of two that are equal; -1 when no bank is
 * valid.
 */
int nvram_newest(const uint8_t *banks);

/*
 * Whether the last NVRAM_FILE_BYTES of a ramdisk region of size bytes that begins at start
 * hold nvram.bin: known by the length that is left, and by the header of a bank of the format
 * 2 at the start of one of its two banks.  The other may be whole, torn or blank.  A region no
 * longer than the file holds none: a file alone is not a ramdisk to take it off.  Nothing is read
 * outside the file's place.
 */
int nvram_region_has_file(uint64_t start, uint64_t size);

/*
 * Takes the file off the end of the ramdisk region: *size loses NVRAM_FILE_BYTES, and out
 * holds the banks as the tree will carry them.  The newest valid bank is the current one
 * (*current); a torn bank is blanked in out->banks, for xnu picks the bank it overwrites next
 * from the headers alone and would take a torn one for a bank in use.  NVRAM_LOADED, or
 * NVRAM_NO_BANK when neither bank is valid: out->banks is then all zeros, and the tree is
 * left as it was packed.  NVRAM_NONE, and nothing is touched, when the region does not hold
 * the file.
 */
int nvram_load(uint64_t start, uint64_t *size, struct nvram_file *out);

/*
 * Ends the ramdisk region at the payload once the file is off it and the payload's size is
 * known (payload_size, header->total_size).  The firmware may pad between the two files, and
 * a payload whose size is a multiple of 16 KiB would leave that padding behind it for
 * fdt_initrd_root() to take for a root image, which begins at the next multiple of 16 KiB
 * past the payload.  And a file with no header left in either bank is not known as the file
 * (nvram_region_has_file): it must not pass for a root either, for nothing that happens to
 * nvram.bin may keep the board from starting.  No image of a root is as short as the file and
 * that padding (48 KiB): what follows the payload and is less goes.  Returns 1 when the region
 * was made shorter.
 */
int nvram_trim(uint64_t *size, uint64_t payload_size);

/*
 * Prints the one line of the NVRAM on the UART, for what nvram_load() answered: "nvram:
 * from the disk, bank N, generation G", or "nvram:   empty (...)".
 */
void nvram_report(uintptr_t uart, int state, const struct nvram_file *file);

/*
 * Copies the banks of the file into the ADT, in place: the current bank into
 * /chosen/nvram-proxy-data, its number into /chosen/nvram-current-bank, and both into
 * /chosen/dtv-nvram-banks.  Nothing is written unless the three properties are there, each
 * of its size (one bank, 4 bytes, the file), and the current bank is valid: a tree packed
 * without the third, or one for a file with no whole bank, is left as it is.  Returns 1 when
 * the three were written.
 */
int nvram_adt(uint8_t *adt, const struct nvram_file *file);

#endif /* DARWINTV_NVRAM_H */
