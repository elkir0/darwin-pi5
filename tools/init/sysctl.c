/*
 * dtv-sysctl: read a counter the kernel publishes, as a name and a 64-bit
 * number.  The one it exists for is `dtv.disk.blocks_read` (patch 0094): what
 * a boot read of the medium, which is the numerator of the estimate of a card's
 * boot time (docs/research/2026-12-11-m3-macos-card.md).
 *
 *   dtv-sysctl [name]
 *
 * The system call is `sys_sysctlbyname`, whose wrapper in the kernel takes the
 * length of the name as its second argument (bsd/kern/syscalls.master, 274).
 */

#include "dtv.h"

int
main(int argc, char **argv)
{
	const char *name = argc > 1 ? argv[1] : "kern.dtv.disk.blocks_read";
	unsigned long long value = 0;
	usize length = sizeof(value);

	if (scall(SYS_SYSCTLBYNAME, (long)name, (long)strlen(name), (long)&value,
	    (long)&length, 0, 0) != 0) {
		dtv_printf("dtv-sysctl: %s: error %ld\n", name, dtv_err);
		return 1;
	}
	if (length != sizeof(value)) {
		dtv_printf("dtv-sysctl: %s: %llu bytes, not a 64-bit counter\n", name,
		    (unsigned long long)length);
		return 1;
	}
	dtv_printf("dtv-sysctl: %s = %llu\n", name, value);
	return 0;
}
