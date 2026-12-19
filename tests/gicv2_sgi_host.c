/*
 * Host-side unit tests for pexpert/arm/pe_gicv2_sgi.h, the arithmetic of the
 * software-generated interrupts (SGIs) of the GICv2 that carry the IPIs of
 * the BCM2712 kernel: the word written to GICD_SGIR, what GICC_IAR says of an
 * SGI, and the CPU interface a CPU reads in its GICD_ITARGETSR0-7.  ARM IHI
 * 0048B.b, sections 2.2.1, 4.3.12, 4.3.15 and 4.4.4.
 *
 * Prints "gicv2 sgi: N checks passed" on success and exits non-zero on
 * failure.  Built and run under ASan + UBSan by tests/test_gicv2_sgi.py.
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pe_gicv2_sgi.h"

static int g_checks = 0;

static void fail(const char *name, const char *detail)
{
	fprintf(stderr, "gicv2 sgi: FAIL: %s (%s)\n", name, detail);
	exit(1);
}

#define CHECK(cond, name)                                                                          \
	do {                                                                                       \
		if (!(cond)) {                                                                     \
			fail((name), #cond);                                                       \
		}                                                                                  \
		g_checks++;                                                                        \
	} while (0)

/* GICD_SGIR: TargetListFilter [25:24], CPUTargetList [23:16], NSATT [15], SGIINTID [3:0]. */
static void test_sgir(void)
{
	CHECK(GICD_SGIR_TARGETLISTFILTER_SHIFT == 24u, "filter field at bit 24");
	CHECK(GICD_SGIR_CPUTARGETLIST_SHIFT == 16u, "target list at bit 16");
	CHECK(GICD_SGIR_SGIINTID_MASK == 0xFu, "SGIINTID is four bits");
	CHECK(GICD_SGIR_FILTER_LIST == 0u, "0b00 forwards to the list");
	CHECK(GICD_SGIR_FILTER_OTHERS == 1u, "0b01 forwards to the others");
	CHECK(GICD_SGIR_FILTER_SELF == 2u, "0b10 forwards to the requester");

	/* The IPI of the kernel, SGI 1, to each of the eight possible CPU interfaces. */
	for (unsigned int n = 0; n < 8; n++) {
		uint32_t word = gicv2_sgir_to((uint8_t)(1u << n), 1);

		CHECK(word == (((uint32_t)1u << (16 + n)) | 1u), "one interface, SGI 1");
		CHECK(((word >> 24) & 3u) == GICD_SGIR_FILTER_LIST, "filter: the list");
		CHECK(((word >> 16) & 0xFFu) == (1u << n), "the list names the interface");
		CHECK((word & (1u << 15)) == 0, "NSATT clear");
		CHECK((word & 0xFFF0u) == 0, "nothing between SGIINTID and NSATT");
		CHECK((word >> 26) == 0, "nothing above the filter");
	}

	/* Known words. */
	CHECK(gicv2_sgir_to(0x01, 1) == 0x00010001u, "interface 0, SGI 1");
	CHECK(gicv2_sgir_to(0x08, 1) == 0x00080001u, "interface 3, SGI 1");
	CHECK(gicv2_sgir_to(0x0F, 0) == 0x000F0000u, "interfaces 0-3, SGI 0");
	CHECK(gicv2_sgir_to(0x80, 15) == 0x0080000Fu, "interface 7, SGI 15");
	CHECK(gicv2_sgir_to(0xFF, 7) == 0x00FF0007u, "every interface, SGI 7");

	/* Every SGI, and nothing past them. */
	for (uint32_t sgi = 0; sgi <= GICV2_SGI_LAST; sgi++) {
		CHECK((gicv2_sgir_to(0x02, sgi) & 0xFu) == sgi, "SGIINTID carries the SGI");
	}
	CHECK(gicv2_sgir_to(0x01, 16) == 0, "ID 16 is a PPI, not an SGI");
	CHECK(gicv2_sgir_to(0x01, 27) == 0, "the timer is not an SGI");
	CHECK(gicv2_sgir_to(0x01, 1023) == 0, "a special ID is not an SGI");
	CHECK(gicv2_sgir_to(0x01, 0xFFFFFFFFu) == 0, "no wrap of a large ID");

	/* No target: nothing to write (a CPU whose interface is not known yet). */
	for (uint32_t sgi = 0; sgi <= GICV2_SGI_LAST; sgi++) {
		CHECK(gicv2_sgir_to(0, sgi) == 0, "no target, no word");
	}
}

/* GICC_IAR: the interrupt ID in [9:0], for an SGI the requesting CPU in [12:10]. */
static void test_iar(void)
{
	CHECK(GICC_IAR_INTERRUPTID_MASK == 0x3FFu, "interrupt ID is ten bits");
	CHECK(GICC_IAR_CPUID_SHIFT == 10u, "CPUID at bit 10");
	CHECK(GICC_IAR_CPUID_MASK == 7u, "CPUID is three bits");

	for (uint32_t source = 0; source < 8; source++) {
		for (uint32_t sgi = 0; sgi <= GICV2_SGI_LAST; sgi++) {
			uint32_t iar = (source << 10) | sgi;

			CHECK(gicv2_iar_interrupt(iar) == sgi, "the SGI of an IAR");
			CHECK(gicv2_iar_source(iar) == source, "the source of an IAR");
			CHECK(gicv2_is_sgi(gicv2_iar_interrupt(iar)), "an SGI is one");
		}
	}

	/* The timer of both machines (PPI 11, ID 27), a shared interrupt, the spurious ID. */
	CHECK(gicv2_iar_interrupt(27) == 27 && !gicv2_is_sgi(27), "the timer");
	CHECK(gicv2_iar_interrupt(33) == 33 && !gicv2_is_sgi(33), "the console's SPI");
	CHECK(gicv2_iar_interrupt(1023) == 1023 && !gicv2_is_sgi(1023), "spurious");
	CHECK(!gicv2_is_sgi(16), "the first PPI");
	CHECK(gicv2_is_sgi(0) && gicv2_is_sgi(15), "the first and last SGIs");

	/* Bits above [12:0] are reserved: they change neither field. */
	CHECK(gicv2_iar_interrupt(0xFFFFE000u | (5u << 10) | 1u) == 1u, "ID with high bits");
	CHECK(gicv2_iar_source(0xFFFFE000u | (5u << 10) | 1u) == 5u, "source with high bits");
}

/* GICD_ITARGETSR0-7, read by a CPU: the fields of its private interrupts name it alone. */
static void test_targets(void)
{
	uint8_t fields[32];

	for (unsigned int n = 0; n < 8; n++) {
		CHECK(gicv2_targets_name_one_cpu((uint8_t)(1u << n)), "one bit is one CPU");
	}
	CHECK(!gicv2_targets_name_one_cpu(0), "no bit is no CPU");
	CHECK(!gicv2_targets_name_one_cpu(0x03), "two bits are two CPUs");
	CHECK(!gicv2_targets_name_one_cpu(0xFF), "eight bits are eight CPUs");

	memset(fields, 0, sizeof(fields));
	CHECK(gicv2_targets_of_reader(fields) == 0, "every field zero: unknown");

	/* QEMU: every field of CPU 2 reads 0x04. */
	memset(fields, 0x04, sizeof(fields));
	CHECK(gicv2_targets_of_reader(fields) == 0x04, "every field names CPU 2");

	/* A Non-secure reader: the SGIs of Group 0 read 0, the first of Group 1 names it. */
	memset(fields, 0, sizeof(fields));
	fields[27] = 0x08;
	fields[30] = 0x08;
	CHECK(gicv2_targets_of_reader(fields) == 0x08, "the first field that is not 0");

	/* Only the last field says anything. */
	memset(fields, 0, sizeof(fields));
	fields[31] = 0x02;
	CHECK(gicv2_targets_of_reader(fields) == 0x02, "the last field");

	/* The first field that says anything names two CPUs: not one interface. */
	memset(fields, 0, sizeof(fields));
	fields[5] = 0x03;
	fields[6] = 0x01;
	CHECK(gicv2_targets_of_reader(fields) == 0, "two CPUs in the first field");

	/* What a reader finds is what an SGI to it carries. */
	for (unsigned int n = 0; n < 8; n++) {
		memset(fields, (int)(1u << n), sizeof(fields));
		CHECK(((gicv2_sgir_to(gicv2_targets_of_reader(fields), 1) >> 16) & 0xFFu) ==
			  (1u << n),
		      "the SGI goes to the interface read");
	}
}

int main(void)
{
	test_sgir();
	test_iar();
	test_targets();
	printf("gicv2 sgi: %d checks passed\n", g_checks);
	return 0;
}
