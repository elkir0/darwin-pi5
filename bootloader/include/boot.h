#ifndef DARWINTV_BOOT_H
#define DARWINTV_BOOT_H

#include <stdint.h>

struct fdt;
struct fdt_region;
struct payload_info;

/* Copies the kernel, patches the ADT, builds boot_args and jumps to XNU.  initrd
 * is the ramdisk the firmware loaded the payload in, when it says where: a root
 * image may stand behind the payload in it. */
void boot_handoff(const struct fdt *fdt, uint64_t dtb, const struct payload_info *info,
		  const struct fdt_region *initrd) __attribute__((noreturn));

#endif /* DARWINTV_BOOT_H */
