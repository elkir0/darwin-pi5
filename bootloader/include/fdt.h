#ifndef DARWINTV_FDT_H
#define DARWINTV_FDT_H

#include <stdint.h>

/*
 * Minimal reader for the flattened device tree handed over by the firmware
 * (x0 on entry). Only what the loader needs: /memory, /reserved-memory, the
 * memory reservation block and a few identifying properties. Big-endian
 * fields are read byte by byte, so the blob may sit at any address.
 */

#define FDT_MAX_SIZE 0x00800000u
/* The page of XNU: a root begins on one. */
#define FDT_ROOT_ALIGN 0x4000u
#define FDT_MAX_BANKS 16
/* The page XNU manages on these boards, and the unit of a withheld range. */
#define FDT_PAGE_16K 0x4000u
/* Ranges the kernel withholds: as many as /chosen/reserved-ranges of the ADT
 * holds, as pairs of u64 (bootloader/src/boot.c). */
#define FDT_MAX_WITHHELD 8
/* No withheld range may start within this distance above the end of boot_args:
 * XNU's first allocations are made there, in one piece up from that address
 * (pmap_data.c takes its page-indexed tables from it without a gap). */
#define FDT_WITHHELD_CLEARANCE 0x04000000u

struct fdt_region {
	uint64_t start;
	uint64_t size;
};

/* What became of the upper bank (fdt_withheld). */
#define FDT_WITHHELD_NONE 0	  /* today's window: no bank rises above it */
#define FDT_WITHHELD_WIDENED 1	  /* end is the top of the highest bank */
#define FDT_WITHHELD_NEAR_IMAGE 2 /* refused: a range starts too close to the image */
#define FDT_WITHHELD_TOO_MANY 3	  /* refused: more ranges than the property holds */

struct fdt_withheld {
	/* End of the window the kernel is given: today's (fdt_ram_limit) unless
	 * status is FDT_WITHHELD_WIDENED. */
	uint64_t end;
	/* The ranges, sorted by start; the first one when status is
	 * FDT_WITHHELD_NEAR_IMAGE. */
	struct fdt_region ranges[FDT_MAX_WITHHELD];
	int count;
	int status;
};

/* What became of the framebuffer the bootloader set (fdt_framebuffer). */
#define FDT_FB_NONE 0	 /* nothing handed over: no log, or no framebuffer in it */
#define FDT_FB_OK 1	 /* boot_args.Video describes it */
#define FDT_FB_REFUSED 2 /* a line the loader cannot read, or RAM the kernel would use */
/* The most log of a bootloader the reader scans. */
#define FDT_LOG_MAX 0x00400000u
/* The most of a statement "FB0 ..." the loader keeps, to print a refusal. */
#define FDT_FB_STATEMENT_MAX 96u
/* The bytes that open a record of the log (fdt_fb_from_log). */
#define FDT_LOG_RECORD 12u

struct fdt_framebuffer {
	/* The first byte, a physical address; what the kernel is given. */
	uint64_t base;
	uint32_t width;	 /* pixels */
	uint32_t height; /* pixels */
	uint32_t stride; /* bytes in a row */
	uint32_t depth;	 /* bits in a pixel: eight times the stride over the width */
	/* Why nothing is handed over, when status is not FDT_FB_OK. */
	const char *refusal;
	/* The statement "FB0 ..." as the log holds it, to the end of its line,
	 * up to FDT_FB_STATEMENT_MAX bytes; empty when the log states none, and
	 * where it was, from the start of the log. */
	uint8_t statement[FDT_FB_STATEMENT_MAX + 8];

	uint32_t at;
	int status;
	/* Read from a node of the tree, not from the log of the bootloader
	 * (fdt_fb_from_tree). */
	int in_tree;
};

struct fdt {
	/* The address of the blob, as an integer: the tree may sit at address 0
	 * (QEMU puts it there with an ELF kernel), and C has no arithmetic on a
	 * null pointer. */
	uintptr_t base;
	uint32_t size;
	uint32_t off_struct;
	uint32_t off_strings;
};

struct fdt_prop {
	const uint8_t *data;
	int len;
};

int fdt_open(struct fdt *fdt, const void *blob, uint32_t max_size);
int fdt_root(const struct fdt *fdt);
const char *fdt_name(const struct fdt *fdt, int node);
int fdt_child(const struct fdt *fdt, int parent, const char *name);
int fdt_path(const struct fdt *fdt, const char *path);
/* Children of a node: *cursor = 0 starts, then each call returns a node or -1. */
int fdt_children(const struct fdt *fdt, int parent, uint32_t *cursor);
int fdt_prop(const struct fdt *fdt, int node, const char *name, struct fdt_prop *prop);
/*
 * The root's "model" property: the pointer, and the length in *len (the NUL
 * included). 0 when the tree has no root or no such property; fdt may be 0.
 */
const uint8_t *fdt_model(const struct fdt *fdt, int *len);
/*
 * Effective #address-cells or #size-cells of a node, for the reg of its
 * children: the node's own property, else the nearest ancestor's, else dflt.
 */
uint32_t fdt_cells(const struct fdt *fdt, int node, const char *name, uint32_t dflt);
/* Decodes a reg-style property; returns the number of regions stored. */
int fdt_regions(const struct fdt *fdt, int node, const char *name, struct fdt_region *out, int max,
		uint32_t address_cells, uint32_t size_cells);
/* /chosen/linux,initrd-start..-end: where a ramdisk was loaded, if any. Each
 * property is one cell or two, whatever the #address-cells of the root. */
int fdt_initrd(const struct fdt *fdt, struct fdt_region *out);
/* Prints what /chosen says of a ramdisk: "fdt:     initrd start 4 bytes, end absent". */
void fdt_initrd_report(const struct fdt *fdt);
/*
 * The image of a root that the firmware loaded behind the payload, in the
 * ramdisk of fdt_initrd: it begins at the first multiple of 16 KiB past the
 * payload (payload_size bytes, header->total_size) and ends where the firmware
 * says. A region that ends with the payload holds no root: 0, no output.
 */
int fdt_initrd_root(const struct fdt_region *initrd, uint64_t payload_size, struct fdt_region *out);
/* The memory reservation block that precedes the structure block. */
int fdt_reserved(const struct fdt *fdt, struct fdt_region *out, int max);
/*
 * End of the RAM the kernel may use: the /memory bank that holds base, capped
 * by base + window and cut at the first region the firmware reserved above
 * base. fdt may be 0: the window is then all there is. No output.
 */
uint64_t fdt_ram_limit(const struct fdt *fdt, uint64_t base, uint64_t window);
/* The banks of the /memory nodes, then the /reserved-memory children that
 * have a reg property, as fdt_report and fdt_ram_limit read them. */
int fdt_memory_banks(const struct fdt *fdt, struct fdt_region *out, int max);
int fdt_reserved_regions(const struct fdt *fdt, struct fdt_region *out, int max);
/*
 * The window of a kernel that withholds the RAM it must not use (Q37), and
 * the ranges it withholds. The window goes to the top of the highest /memory
 * bank that rises above base, capped by base + window; image_end is the end
 * of boot_args, the first byte XNU allocates from. The ranges are what the
 * window holds that is no /memory bank, and the reserved regions and the
 * memory reservations inside it, each clipped to the window and rounded out
 * to a 16 KiB page, merged and sorted. A range that starts less than
 * FDT_WITHHELD_CLEARANCE above image_end is refused, as are more than
 * FDT_MAX_WITHHELD ranges: the window is then today's, as when fdt is 0, has
 * no root, or no bank above the one of base. No output.
 */
void fdt_withheld(const struct fdt *fdt, uint64_t base, uint64_t window, uint64_t image_end,
		  struct fdt_withheld *out);
/* Prints the ranges of a widened window, one "fdt:     withheld 0xstart+0xsize"
 * line each, then their count and their pages; or the line of a refusal. */
void fdt_withheld_report(const struct fdt_withheld *withheld);
/* Copies one struct fdt_withheld into another, field by field. */
void fdt_withheld_copy(struct fdt_withheld *to, const struct fdt_withheld *from);
/*
 * Whether a range of RAM, start for size bytes, may be kept for the panic
 * log: every byte of it inside the /memory banks and none inside what the
 * firmware reserved (/reserved-memory children and the memory reservation
 * block, whatever the child says of itself). A tree that does not say all
 * its banks, its reserved regions or its reservations is refused. 1 if so;
 * else 0 and *refusal says why. fdt may be 0. No output.
 */
int fdt_paniclog_ram(const struct fdt *fdt, uint64_t start, uint64_t size, const char **refusal);
/* Prints model, the cells in use, memory banks, reserved regions and
 * reservations on the UART, then what the kernel needs from the firmware:
 * /psci, the cpu nodes and the interrupt of the console. A node or a property
 * the tree lacks is printed as "absent". */
void fdt_report(const struct fdt *fdt);
/*
 * The log of the bootloader: /chosen/log, two 32-bit numbers, the address and
 * the size of a buffer of text. The buffer must lie within the RAM of the
 * tree, from the start of its first bank to the end of its highest, and be at
 * most FDT_LOG_MAX. 1 if found, else 0 and *refusal says why. No output.
 */
int fdt_bootloader_log(const struct fdt *fdt, struct fdt_region *out, const char **refusal);
/*
 * The framebuffer in a log of the bootloader. No node of the firmware's tree
 * describes the framebuffer the EEPROM bootloader sets; its own record does:
 * "FB0 disp 1 max-fb 1 1920x1080 stride 7680 base 0x3f400000" (docs/facts.md,
 * "The framebuffer the bootloader sets"). The log is a sequence of records:
 * 12 bytes of header (the time in microseconds, flags, 0x00010000, each
 * little-endian) then the text, with nothing between the text and the next
 * header. A record that starts "FB0" is read with the fields in that order;
 * the first one that reads is the framebuffer, since the records of the boot
 * in progress start from the start of the log, and what lies beyond its end
 * is not known to be erased. A depth other than 16 or 32 is refused. 1 if
 * read, 0 if the log states none, -1 if it states one the loader cannot read
 * (*refusal says why). No output.
 */
int fdt_fb_from_log(const uint8_t *log, uint32_t size, struct fdt_framebuffer *out);
/*
 * The framebuffer a node of the tree describes, for a firmware that sets
 * none and keeps no log: under QEMU, where the tree of a test declares one
 * in RAM that the loader withholds (/reserved-memory). The node is one whose
 * compatible strings hold "simple-framebuffer" (Devicetree specification,
 * "simple-framebuffer"), with reg, width, height, stride and a format of
 * "a8r8g8b8" or "x8r8g8b8": 32 bits in a pixel, a byte each of alpha or
 * padding, red, green, blue, the layout of the framebuffer the bootloader of
 * the Pi 5 sets at 32 bpp. The pixels must hold in reg. 1 if read, 0 if the
 * tree states none, -1 if it states one the loader cannot read (*refusal
 * says why; status stays FDT_FB_NONE: fdt_framebuffer refuses it). No output.
 */
int fdt_fb_from_tree(const struct fdt *fdt, struct fdt_framebuffer *out);
/*
 * Whether the kernel may draw in a framebuffer that fdt_fb_from_log read:
 * it must lie whole outside the window the kernel is given (ram_end is its
 * end), or inside one of the ranges the kernel withholds. 1 if so, else 0
 * and *refusal says why. No output.
 */
int fdt_framebuffer_placed(struct fdt_framebuffer *fb, uint64_t ram_end,
			   const struct fdt_withheld *withheld);
/*
 * The framebuffer as boot_args.Video will describe it, or why none: the one
 * of the log, if the kernel may draw in it; else the one a node of the tree
 * describes (fdt_fb_from_tree), placed the same way. The ranges are those of
 * a widened window (fdt_withheld); with today's window the framebuffer only
 * has to lie above it. No output.
 */
void fdt_framebuffer_in(const uint8_t *log, uint32_t size, uint64_t ram_end,
			const struct fdt_withheld *withheld, struct fdt_framebuffer *out);
/* The same, from the log the tree names (/chosen/log); fdt may be 0. */
void fdt_framebuffer(const struct fdt *fdt, uint64_t ram_end, const struct fdt_withheld *withheld,
		     struct fdt_framebuffer *out);
/* Prints the framebuffer the kernel is given, or why none: one "fb:" line. */
void fdt_framebuffer_report(const struct fdt_framebuffer *fb);

#endif /* DARWINTV_FDT_H */
