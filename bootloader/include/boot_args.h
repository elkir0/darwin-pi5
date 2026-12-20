#ifndef DARWINTV_BOOT_ARGS_H
#define DARWINTV_BOOT_ARGS_H

#include <stdint.h>

/*
 * The command line's room, its NUL included.  It is the kernel's: bootFlags and memSizeActual come
 * after it, and a loader with another length writes them where the kernel does not look (it had
 * the 608 of xnu-8796 until 2026-12-19, and xnu-12377 read memSizeActual in memory nobody had
 * written).  tools/payload refuses a longer line.
 */
#define BOOT_LINE_LENGTH 1024

struct boot_video {
	uint64_t v_baseAddr;
	uint64_t v_display;
	uint64_t v_rowBytes;
	uint64_t v_width;
	uint64_t v_height;
	uint64_t v_depth;
};

/*
 * XNU arm64 boot_args, Revision 2 / Version 2.
 * Source: pexpert/pexpert/arm64/boot.h in xnu-12377.121.6.
 *
 * One definition shared by the loader, the ADT writer and the tests. Video is
 * the framebuffer of the bootloader when its log states one (fdt_framebuffer);
 * its address is physical, bit 0 set, as XNU's initialize_screen reads it.
 */
struct boot_args {
	uint16_t Revision;
	uint16_t Version;
	uint64_t virtBase;
	uint64_t physBase;
	uint64_t memSize;
	uint64_t topOfKernelData;
	struct boot_video Video;
	uint32_t machineType;
	uint64_t deviceTreeP;
	uint32_t deviceTreeLength;
	char CommandLine[BOOT_LINE_LENGTH];
	uint64_t bootFlags;
	uint64_t memSizeActual;
};

#endif /* DARWINTV_BOOT_ARGS_H */
