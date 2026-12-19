/*
 * For the test on the host: bsd/dev/dtv_sdhci.c includes <machine/atomic.h>,
 * which in XNU is the C11 <stdatomic.h> and more; the driver uses the C11
 * atomics alone (as the console does, pexpert/arm/pe_serial.c).
 */
#ifndef _DTV_TEST_MACHINE_ATOMIC_H
#define _DTV_TEST_MACHINE_ATOMIC_H

#include <stdatomic.h>

#endif /* ! _DTV_TEST_MACHINE_ATOMIC_H */
