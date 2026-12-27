/*
 * The loader's UART (bootloader/src/pl011.c) over registers that are plain memory: a UART that the
 * firmware set up, one that it left alone, and one whose FIFO is full and never empties.  A wait
 * without a bound never returns: tests/test_loader_pl011.py ends the run.
 */
#include <stdint.h>
#include <stdio.h>

#include "pl011.h"

static uint32_t registers[0x1000 / 4];
static unsigned failed;

#define REG(offset) registers[(offset) / 4]
#define CHECK(condition)                                                                           \
	do {                                                                                       \
		if (!(condition)) {                                                                \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                \
			failed++;                                                                  \
		}                                                                                  \
	} while (0)

int main(void)
{
	uintptr_t base = (uintptr_t)registers;

	/* the firmware's divisor is kept, whatever it is */
	REG(PL011_IBRD) = 26u;
	REG(PL011_FBRD) = 3u;
	CHECK(pl011_init(base) == 0);
	CHECK(REG(PL011_IBRD) == 26u && REG(PL011_FBRD) == 3u);
	CHECK(REG(PL011_LCRH) == (PL011_LCRH_WLEN_8 | PL011_LCRH_FEN));
	CHECK(REG(PL011_CR) == (PL011_CR_UARTEN | PL011_CR_TXE | PL011_CR_RXE));
	pl011_puts(base, "a");
	CHECK(REG(PL011_DR) == 'a');

	/* none: 115200 from 9.216 MHz, 9216000 / (16 * 115200) = 5 */
	REG(PL011_IBRD) = 0u;
	REG(PL011_FBRD) = 7u;
	CHECK(pl011_init(base) == 1);
	CHECK(REG(PL011_IBRD) == 5u && REG(PL011_FBRD) == 0u);

	/* a FIFO that never empties: the init and a whole log come to an end, without a write */
	REG(PL011_FR) = PL011_FR_BUSY | PL011_FR_TXFF;
	REG(PL011_DR) = 0u;
	(void)pl011_init(base);
	for (unsigned i = 0; i < 100000u; i++) {
		pl011_puts(base, "a line of the loader\n");
	}
	CHECK(REG(PL011_DR) == 0u);

	/* and it speaks again once there is room */
	REG(PL011_FR) = 0u;
	pl011_puts(base, "b");
	CHECK(REG(PL011_DR) == 'b');

	printf("%u failed\n", failed);
	return failed == 0u ? 0 : 1;
}
