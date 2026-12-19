/*
 * dtv-trap: what the EL0 fallback of the kernel emulates, measured in the guest.
 *
 * The A76 of the Pi 5 and of QEMU's `cortex-a76` model answer ID_AA64ISAR1.LRCPC
 * = 1.  That is LDAPR and STLR only; the unscaled RCpc accesses -- ldapur,
 * ldapurb, ldapurh, ldapursb, ldapursh, stlur, stlurb, stlurh -- are what
 * LRCPC = 2 names, and on this core every one of them is an undefined
 * instruction at EL0.  The kernel's fallback (patch 0091) emulates them at
 * EL0; this program is the measurement, not the proof of the encodings:
 *
 *   dtv-trap                    the nine checks, then an unreachable address
 *   dtv-trap nofault            the nine checks only
 *
 * Every check prints its name before it executes, so a log that stops at a
 * name says which instruction the process died on.  The program runs on
 * DarwinTV's kernel and on Apple's: it calls nothing but write(2) and exit(2).
 *
 * The offsets are the ones the host assembler emits and the fallback decodes
 * (tests/test_init_programs.py checks the encodings against clang):
 *   ldapur  x4, [x5, #-8]   = 0xD95F80A4   (imm9 = 0x1F8, signed, in bytes)
 *   ldapur  w2, [x3, #4]    = 0x99404062   (imm9 = 4, not scaled)
 *   ldapursb x10, [x11]     = 0x1980016A   (opc = 10: sign-extend to 64)
 */

#include "dtv.h"

#define NONE 0

/* The bytes every check reads: 01 02 03 ... 10, then a sign-extending 0xF0. */
static unsigned char buffer[32] = {
	0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
	0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10,
	0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7,
	0x80, 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
};

static unsigned long
load(const unsigned char *p, int offset, int width)
{
	unsigned long value = 0;

	switch (width) {
	case 1:
		value = p[offset];
		break;
	case 2: {
		unsigned short half;

		__builtin_memcpy(&half, p + offset, sizeof(half));
		value = half;
		break;
	}
	case 4: {
		unsigned int word;

		__builtin_memcpy(&word, p + offset, sizeof(word));
		value = word;
		break;
	}
	default: {
		unsigned long doubleword;

		__builtin_memcpy(&doubleword, p + offset, sizeof(doubleword));
		value = doubleword;
		break;
	}
	}
	return value;
}

/* The eight forms, one function each: the offset has to be an immediate. */
static unsigned long ldapur_dword(const unsigned char *p)
{
	unsigned long value;

	__asm__ volatile("ldapur %0, [%1]" : "=r"(value) : "r"(p) : "memory");
	return value;
}

static unsigned int ldapur_word(const unsigned char *p)
{
	unsigned int value;

	__asm__ volatile("ldapur %w0, [%1, #4]" : "=r"(value) : "r"(p) : "memory");
	return value;
}

static unsigned int ldapurb_byte(const unsigned char *p)
{
	unsigned int value;

	__asm__ volatile("ldapurb %w0, [%1, #1]" : "=r"(value) : "r"(p) : "memory");
	return value;
}

static unsigned int ldapurh_half(const unsigned char *p)
{
	unsigned int value;

	__asm__ volatile("ldapurh %w0, [%1, #2]" : "=r"(value) : "r"(p) : "memory");
	return value;
}

static unsigned long ldapursb_signed(const unsigned char *p)
{
	unsigned long value;

	__asm__ volatile("ldapursb %0, [%1, #16]" : "=r"(value) : "r"(p) : "memory");
	return value;
}

static unsigned long ldapursh_signed(const unsigned char *p)
{
	unsigned long value;

	__asm__ volatile("ldapursh %0, [%1, #16]" : "=r"(value) : "r"(p) : "memory");
	return value;
}

static void stlur_dword(unsigned char *p, unsigned long value)
{
	__asm__ volatile("stlur %0, [%1, #8]" : : "r"(value), "r"(p) : "memory");
}

static void stlurb_byte(unsigned char *p, unsigned int value)
{
	__asm__ volatile("stlurb %w0, [%1, #24]" : : "r"(value), "r"(p) : "memory");
}

static void stlurh_half(unsigned char *p, unsigned int value)
{
	__asm__ volatile("stlurh %w0, [%1, #28]" : : "r"(value), "r"(p) : "memory");
}

static unsigned long
faulting_load(void)
{
	unsigned long value;
	unsigned long address = 16;

	/* page 0 is never mapped: the fault of the fallback, not an encoding */
	__asm__ volatile("ldapur %0, [%1]" : "=r"(value) : "r"(address) : "memory");
	return value;
}

static int
check(const char *name, unsigned long got, unsigned long want)
{
	int pass = got == want;

	dtv_printf("dtv-trap: %s got %lx want %lx %s\n",
	    name, got, want, pass ? "PASS" : "FAIL");
	return pass;
}

int
main(int argc, char **argv, char **envp)
{
	int failures = 0;
	int fault = 0;
	int i;

	(void)envp;
	/*
	 * The fault is the default, and "nofault" turns it off: the programme is
	 * also installed as /bin/sh of a single-user image, where launchd passes
	 * its own arguments and nobody types one (the serial input of this
	 * kernel is dead under QEMU 11.1; see docs/open-questions.md, Q106).
	 */
	fault = 1;
	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "nofault") == 0) {
			fault = 0;
		}
	}

	dtv_printf("dtv-trap: pid %ld, %s\n", scall(SYS_GETPID, 0, 0, 0, 0, 0, 0),
	    fault ? "the eight forms, then the fault" : "the eight forms");

	failures += !check("ldapur  x, [p]",
	    ldapur_dword(buffer), load(buffer, 0, 8));
	failures += !check("ldapur  w, [p, #4]",
	    ldapur_word(buffer), load(buffer, 4, 4));
	failures += !check("ldapurb w, [p, #1]",
	    ldapurb_byte(buffer), load(buffer, 1, 1));
	failures += !check("ldapurh w, [p, #2]",
	    ldapurh_half(buffer), load(buffer, 2, 2));
	failures += !check("ldapursb x, [p, #16]",
	    ldapursb_signed(buffer), 0xFFFFFFFFFFFFFFF0ul);
	failures += !check("ldapursh x, [p, #16]",
	    ldapursh_signed(buffer), 0xFFFFFFFFFFFFF1F0ul);

	stlur_dword(buffer, 0x1122334455667788ul);
	failures += !check("stlur   x, [p, #8]", load(buffer, 8, 8),
	    0x1122334455667788ul);
	stlurb_byte(buffer, 0xA5);
	failures += !check("stlurb  w, [p, #24]", load(buffer, 24, 1), 0xA5);
	stlurh_half(buffer, 0xBEEF);
	failures += !check("stlurh  w, [p, #28]", load(buffer, 28, 2), 0xBEEF);

	dtv_printf("dtv-trap: %d checks failed\n", failures);

	if (fault) {
		dtv_printf("dtv-trap: ldapur x, [16] now: the process should not "
		    "print the next line\n");
		dtv_printf("dtv-trap: the faulting load answered %lx (impossible)\n",
		    faulting_load());
	}
	dtv_printf("dtv-trap: done\n");
	return failures;
}
