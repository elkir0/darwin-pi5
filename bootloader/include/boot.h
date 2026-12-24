#ifndef DARWINTV_BOOT_H
#define DARWINTV_BOOT_H

#include <stdint.h>

struct fdt;
struct fdt_region;
struct payload_info;

/*
 * Fast overlap-safe copy and zero helpers using 64-byte ldp/stp loops on
 * AArch64 general registers.
 */
void copy_block(uint8_t *dst, const uint8_t *src, uint64_t length);
void zero_block(uint8_t *dst, uint64_t length);

/* Prints "<label><N> ms\n" from counter ticks measured at freq Hz. */
void print_duration_ms(const char *label, uint64_t ticks, uint64_t freq);

/* Copies the kernel, patches the ADT, builds boot_args and jumps to XNU.  initrd
 * is the ramdisk the firmware loaded the payload in, when it says where: a root
 * image may stand behind the payload in it. */
void boot_handoff(const struct fdt *fdt, uint64_t dtb, const struct payload_info *info,
		  const struct fdt_region *initrd) __attribute__((noreturn));

#endif /* DARWINTV_BOOT_H */
