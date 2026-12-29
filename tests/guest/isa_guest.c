/*
 * What dtvisa= emulates, tried in the guest: FCMLA, FCADD, FMLAL, FMLSL (dtvisa=1), and the
 * atomics, LDAR, STLR, LDAPR, LDAPUR and STLUR at unaligned addresses (dtvisa=2).
 *
 *   xcrun clang -arch arm64 -mcpu=apple-m1 -O2 -o isa_guest isa_guest.c
 *
 *   isa_guest            every check, one line each, "right" or "wrong"; the exit status is the
 *                        number of wrong ones (99 at most)
 *   isa_guest fp|lse     one half of it
 *   isa_guest time       nanoseconds per instruction
 *   isa_guest dump WORD  every case of one instruction, in and out: run it on a Mac too, and diff
 *   isa_guest golden     the tables of sums below, to be made on a Mac
 *
 * The core of the guest has no such instruction to compare with, so the answers were taken from a
 * Mac (an M4): golden_fp and golden_lse hold one sum per instruction, over results and FPSR, or
 * over registers and memory, for inputs that are the same on every machine.
 */
#include <mach/mach_time.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* ---- the instructions: a word and a ret each --------------------------------------------------
 */

__asm__(
    ".text\n"
    ".balign 8\n"
    /* on v0 (and the result), v1, v2 */
    "_fp_code:\n"
    ".irp shape, 0x00400000, 0x40400000, 0x00800000, 0x40800000, 0x40c00000\n"
    ".irp rot, 0, 1, 2, 3\n"
    ".long 0x2e02c420 | \\shape | \\rot << 11\n ret\n" /* fcmla */
    ".endr\n"
    ".irp rot, 0, 1\n"
    ".long 0x2e02e420 | \\shape | \\rot << 12\n ret\n" /* fcadd */
    ".endr\n"
    ".endr\n"
    ".irp rot, 0, 1, 2, 3\n" /* fcmla by element */
    ".irp shape, 0x00400000, 0x00600000, 0x40400000, 0x40600000, 0x40400800, 0x40600800, "
    "0x40800000, 0x40800800\n"
    ".long 0x2f021020 | \\shape | \\rot << 13\n ret\n"
    ".endr\n"
    ".endr\n"
    ".irp q, 0, 1\n"
    ".irp sub, 0, 1\n"
    ".long 0x0e22ec20 | \\q << 30 | \\sub << 23\n ret\n" /* fmlal, fmlsl */
    ".long 0x2e22cc20 | \\q << 30 | \\sub << 23\n ret\n" /* fmlal2, fmlsl2 */
    ".irp index, 0, 0x00100000, 0x00200000, 0x00300000, 0x800, 0x00100800, 0x00200800, 0x00300800\n"
    ".long 0x0f820020 | \\q << 30 | \\sub << 14 | \\index\n ret\n"
    ".long 0x2f828020 | \\q << 30 | \\sub << 14 | \\index\n ret\n"
    ".endr\n"
    ".endr\n"
    ".endr\n"
    "_fp_code_end:\n"

    /* Rs is x2 (and x3), Rt is x4 (and x5), the address is in x0 */
    "_lse_code:\n"
    ".irp size, 0, 1, 2, 3\n"
    ".irp order, 0, 1, 2, 3\n"
    ".irp op, 0, 1, 2, 3, 4, 5, 6, 7, 8\n" /* ldadd to ldumin, swp */
    ".long 0x38220004 | \\size << 30 | \\order << 22 | \\op << 12\n ret\n"
    ".endr\n"
    ".endr\n"
    ".irp order, 0x7c00, 0xfc00, 0x407c00, 0x40fc00\n"
    ".long 0x08a20004 | \\size << 30 | \\order\n ret\n" /* cas */
    ".endr\n"
    ".long 0x089ffc04 | \\size << 30\n ret\n" /* stlr */
    ".long 0x089ffc1f | \\size << 30\n ret\n" /* stlr of the zero register */
    ".long 0x08dffc04 | \\size << 30\n ret\n" /* ldar */
    ".long 0x38bfc004 | \\size << 30\n ret\n" /* ldapr */
    ".long 0x3822001f | \\size << 30\n ret\n" /* stadd */
    ".long 0x08bf7c04 | \\size << 30\n ret\n" /* cas with the zero register */
    ".endr\n"
    ".irp order, 0x7c00, 0xfc00, 0x407c00, 0x40fc00\n"
    ".long 0x08220004 | \\order\n ret\n" /* casp of w registers */
    ".endr\n"
    "_lse_code_end:\n"

    /* the same, #5 further on: ldapur, ldapurs, stlur */
    "_unscaled_code:\n"
    ".irp word, 0x19005004, 0x1900501f, 0x19405004, 0x19805004, 0x19c05004, 0x59005004, "
    "0x5900501f, 0x59405004\n"
    ".long \\word\n ret\n"
    ".endr\n"
    ".irp word, 0x59805004, 0x59c05004, 0x99005004, 0x9900501f, 0x99405004, 0x99805004, "
    "0xd9005004, 0xd900501f, 0xd9405004\n"
    ".long \\word\n ret\n"
    ".endr\n"
    "_unscaled_code_end:\n"

    /* 100 fcmla in a row, more than the kernel does in one exception, over two pages */
    ".balign 16384\n"
    ".space 16384 - 160\n"
    "_row_code:\n"
    ".rept 25\n"
    ".long 0x6e41c402\n" /* fcmla v2.4s, v0.4s, v1.4s, #0 (half) */
    ".long 0x6e81c403\n" /* fcmla v3.4s, v0.4s, v1.4s, #0 */
    ".long 0x6e81dc43\n" /* fcmla v3.4s, v2.4s, v1.4s, #270 */
    ".long 0x6e83e442\n" /* fcadd v2.4s, v2.4s, v3.4s, #90 */
    ".endr\n"
    "ret\n");

struct stub {
	uint32_t word, ret;
};
extern const struct stub fp_code[], fp_code_end[], lse_code[], lse_code_end[], unscaled_code[],
    unscaled_code_end[], row_code[];

/* ---- the answers of a Mac ---------------------------------------------------------------------
 */

/* GOLDEN BEGIN */
static const uint32_t golden_fp[] = {
    0x83bfd4d4, 0xb876657f, 0xf42979d5, 0x32a3ae8d, 0x3256a58c, 0x39a2ff9d, 0x3ef3c61f, 0xe7d9f1ee,
    0x5fc9da49, 0xa473f04d, 0xbccc5ff7, 0x1b547a96, 0x6d962ce2, 0x2fa00def, 0x61571141, 0x7945acd2,
    0xcefb00e3, 0x0b5a3ef4, 0xc50cfe98, 0xa06792e8, 0x45a57070, 0x05ffb625, 0x62dcbc0a, 0xdc5b9782,
    0xd2b9c4ef, 0xfbe1dc9b, 0x4ac781fa, 0xb8564d4f, 0x7c7a40f6, 0x84086e5e, 0xcc5e4abb, 0xf5192442,
    0xb0b2385d, 0xbb1185ea, 0x3d43af43, 0xcaee3ec6, 0xc0d933d4, 0x9a7c5d60, 0x37c13100, 0x3c2af470,
    0x93e21ce3, 0xbbc62603, 0x4bfa9051, 0xe27b0842, 0x23c60446, 0x18760445, 0xc24647ba, 0x741abde1,
    0x1f338a9d, 0xd058daad, 0x32d8e76a, 0x1935997d, 0x794ac198, 0x966f8179, 0x62305d55, 0x99d8cd05,
    0xf15d9991, 0xe7bee7b7, 0xe222fd2c, 0xc8dc97b8, 0x81f8d5ec, 0x500e7c8b, 0x3b52f9f3, 0x9fa46ca5,
    0xaf185692, 0xa4e2a56a, 0xbf7e01d8, 0xd223139d, 0xaf52516d, 0xc2ce0281, 0x05e4312a, 0xd90bf599,
    0x76146d4e, 0xbc886462, 0x608575ff, 0xf246ff8f, 0x4f93a4b2, 0x6c1e0019, 0xe9678fa7, 0x948b49ef,
    0x794ce8c1, 0xb66bfe6d, 0xae317804, 0x2b2782a0, 0x317c5f1e, 0x1d25bac4, 0xcbf11206, 0x0d67c347,
    0x12f1f532, 0x88ee2a6f, 0xa30b37ef, 0xada98b0c, 0x6e3d26e8, 0xb04c3d5e, 0x159cccea, 0x1e62bfb3,
    0x153de94f, 0x1b733131, 0x4be2e4a7, 0x19a3935f, 0xf4048d0c, 0x11d6ef5d, 0x3f0eef1b, 0x166ba102,
    0xf7f688d6, 0x098895fe, 0x0941821a, 0x65a16e13, 0xa621b9f2, 0xdf213d8d, 0x369c7693, 0x338f9319,
    0x84f882d5, 0xf46e4e83, 0xbb91e225, 0xcfaddf75, 0x341f0cda, 0x3e3b3bfe, 0x2c2299e5, 0x77277527,
    0x9ef96e97, 0x978e73eb, 0x0033c7ba, 0x7699093e, 0xce3235d6, 0x46df3a18, 0xa7b17952, 0xe0cc849b,
    0x205d05b8, 0xbf4883fb, 0xcd14ce3f, 0x0ffcbac6, 0xc4ef2435, 0x9c016c28,
};
static const uint32_t golden_lse[] = {
    0x09e7115f, 0xcbec4133, 0x80019cbb, 0x32e06643, 0xe790f28c, 0xecaed20e, 0x21482af0, 0xdbbb8e9d,
    0x20c54539, 0xe355112c, 0x28fa73ff, 0xfc75499a, 0xe111d674, 0xc45fcc4b, 0x9b4be817, 0x96a2c87d,
    0xd6785de9, 0x26ef543c, 0x37268727, 0x029dd8dc, 0x427bcfb3, 0xdaba4f2a, 0x69408bbb, 0x6b50ffba,
    0xe73a23d2, 0x824800f5, 0x2ed7d3c8, 0x6404016f, 0xed39d25b, 0x2fc4eb19, 0x5672a074, 0x57e5076c,
    0xb2d4b294, 0x58a984ac, 0x8535ff0e, 0xdd518104, 0x9531b743, 0x6129cb4d, 0x86ee063b, 0x97c2732d,
    0xceec132f, 0x27be78d0, 0x8b01b4b8, 0x61f2a353, 0x05b81305, 0xbbaa284c, 0x6ecc8564, 0x50175b9d,
    0x05ab4067, 0xa53daa08, 0xdffd7be2, 0x627656d5, 0x357dc421, 0x53e9f7ee, 0x4a5fd7d4, 0x2fdfdc26,
    0x536e6744, 0x3a5ef91f, 0x68f77025, 0xa64b77a1, 0x34606a1c, 0xd6c76cfc, 0xe48f9403, 0x22cf982d,
    0x69e5c134, 0xc8994b2a, 0x87b39d93, 0xfce19b06, 0x9c4c4a75, 0x88edab15, 0xe03ac5a7, 0xacf4f89c,
    0x06ac481e, 0x12c1051d, 0x037b9047, 0x59079f53, 0x940da084, 0xe8698a12, 0x244d7ca6, 0xafedbefd,
    0xce66042b, 0x726951b2, 0xea3ca823, 0xc4742e26, 0x1c5a1207, 0x898b3e31, 0x79bdefbd, 0x24f5f969,
    0xf5f626de, 0xc15c5987, 0xaf07b75a, 0x1585f6fc, 0x345e9fee, 0x6933440d, 0xbbf58040, 0xaf030519,
    0xa18e08bc, 0xd0c05d07, 0x6cd77340, 0x2e02d50e, 0xcb857dc5, 0xdc7c3d10, 0xd6371610, 0xcae5f0f5,
    0x8542e17d, 0x8b727b17, 0x41f8dc49, 0x5eeb749f, 0x416bda81, 0xa507d312, 0xf9f3fa45, 0x0b491142,
    0xc8f08fbc, 0x64b3e3df, 0x571a5cd7, 0xccae53cd, 0xaad67da5, 0x7d88fa6e, 0xddf96707, 0x72722008,
    0xba56d151, 0x9ca248e0, 0xa9f2f0cd, 0x90ec2faf, 0xa40447c2, 0xa5aa19e4, 0x37e49f1c, 0xe8881474,
    0x4df921c6, 0xb8fe6d80, 0xc98c0db8, 0xb67021c6, 0x45c8a0a0, 0x5090509e, 0x5de026a3, 0xc3c4ffd5,
    0x4fb62ce5, 0x2dc04b72, 0x58e90249, 0x7f2f4599, 0x496fd118, 0x2d23e04f, 0xe88de61e, 0x4b332bee,
    0x8d0d8e50, 0x1c1d9788, 0x1e59a69f, 0xff42d0d6, 0xe540540f, 0x9c56af8e, 0xc3f0986e, 0xf299656a,
    0x81738ae3, 0xcb600a0b, 0x4649f58c, 0xa9353a45, 0x355fa14f, 0x7902930e, 0xb0200f99, 0xde46d899,
    0x1dc271fe, 0xd1dfb8c6, 0x92ca4717, 0x5f84d304, 0xaee17686, 0x385c7a11, 0x4a45054d, 0x9097824c,
    0x44afeb70, 0xe693955d, 0x26f1b20b, 0x4f21cfa6, 0x9891911a, 0x7db114e3, 0xc949061e, 0xa0255672,
    0x779ffb99, 0xac83d034, 0xd739c00b, 0x9367bb35, 0xea8a320c, 0x20229726, 0x3462904f, 0xc6044a7c,
    0xbd82cd6b, 0xf0c730ce, 0xd14f29ef, 0x4d894c40, 0xb29336b5, 0xb528341f, 0x98413015, 0xc3696180,
    0x19ae6540, 0x4a14da43, 0x5f1f7fca, 0xd29753a8, 0xe9d8534a, 0x527ab11d, 0x67d8d437, 0xc0c5210e,
    0x34219a80, 0x23c85696, 0x55fbeff5, 0xf1ee0be0, 0x3c6b034e,
};
static const uint32_t golden_row = 0x93f4ff1d;
/* GOLDEN END */

/* ---- inputs ------------------------------------------------------------------------------------
 */

static uint64_t rnd(uint64_t *seed)
{
	*seed ^= *seed << 13;
	*seed ^= *seed >> 7;
	*seed ^= *seed << 17;
	return *seed * 0x2545F4914F6CDD1Dull;
}

static uint32_t sum(uint32_t h, const void *p, size_t n)
{
	const uint8_t *b = p;

	while (n-- > 0) {
		h = (h ^ *b++) * 16777619u;
	}
	return h;
}

/* A number of `fraction` bits below `exponent` bits, often a NaN, an infinity, a denormal, a zero.
 */
static uint64_t number(uint64_t *seed, int exponent, int fraction)
{
	const uint64_t top = (1ull << exponent) - 1, quiet = 1ull << (fraction - 1);
	uint64_t e = top / 2 - 6 + rnd(seed) % 12, f = rnd(seed) & ((1ull << fraction) - 1);
	const uint64_t sign = rnd(seed) & 1;

	switch (rnd(seed) % 12) {
	case 0:
		e = top;
		f = 0;
		break;
	case 1:
		e = top;
		f |= quiet;
		break;
	case 2:
		e = top;
		f = (f & ~quiet) | 1;
		break;
	case 3:
		e = 0;
		f = 0;
		break;
	case 4:
		e = 0;
		f |= 1;
		break;
	case 5:
		e = 1;
		break;
	case 6:
		e = top - 1;
		break;
	case 7:
		f = 0;
		break;
	default:
		break;
	}
	return sign << (exponent + fraction) | e << fraction | f;
}

static void numbers(uint64_t *seed, uint64_t v[2], int lane)
{
	static const int exponent[] = {0, 5, 8, 11}, fraction[] = {0, 10, 23, 52};
	const int bits = 8 << lane;

	v[0] = v[1] = 0;
	for (int at = 0; at < 128; at += bits) {
		v[at / 64] |= number(seed, exponent[lane], fraction[lane]) << (at % 64);
	}
}

/* ---- FCMLA and the rest -------------------------------------------------------------------------
 */

#define FP_CASES 8
#define FP_SETTINGS 32

static uint32_t fp_call(const struct stub *s, uint64_t v[3][2], uint64_t fpcr)
{
	uint64_t sr;

	__asm__ volatile(
	    "ldp q0, q1, [%[v]]\n ldr q2, [%[v], #32]\n mrs x10, fpcr\n msr fpcr, %[cr]\n"
	    "msr fpsr, xzr\n blr %[s]\n mrs %[sr], fpsr\n msr fpcr, x10\n str q0, [%[v]]\n"
	    : [sr] "=&r"(sr)
	    : [v] "r"(v), [cr] "r"(fpcr), [s] "r"(s)
	    : "x10", "x30", "v0", "v1", "v2", "memory");
	return (uint32_t)sr;
}

static uint32_t fp_form(const struct stub *s, int dump)
{
	const int long_form = (s->word & 0x0F000000) == 0x0F000000
				  ? (s->word & 0x1000) == 0
				  : (s->word & 0x20000000) == 0 || (s->word & 0xFC00) == 0xCC00;
	const int size = s->word >> 22 & 3;
	const int fhm = long_form && (s->word & 0xBF60FC00) != 0x2E40C400;
	uint64_t seed = s->word, v[3][2];
	uint32_t h = 2166136261u, sr;

	for (int setting = 0; setting < FP_SETTINGS; setting++) {
		const uint64_t fpcr =
		    (uint64_t)(setting & 3) << 22 | (uint64_t)(setting >> 2 & 1) << 24 |
		    (uint64_t)(setting >> 3 & 1) << 25 | (uint64_t)(setting >> 4 & 1) << 19;

		for (int i = 0; i < FP_CASES; i++) {
			numbers(&seed, v[0], fhm ? 2 : size);
			numbers(&seed, v[1], fhm ? 1 : size);
			numbers(&seed, v[2], fhm ? 1 : size);
			if (dump) {
				printf("fpcr %08llx d %016llx%016llx n %016llx%016llx m "
				       "%016llx%016llx",
				       fpcr, v[0][1], v[0][0], v[1][1], v[1][0], v[2][1], v[2][0]);
			}
			sr = fp_call(s, v, fpcr);
			if (dump) {
				printf(" -> %016llx%016llx fpsr %02x\n", v[0][1], v[0][0], sr);
			}
			h = sum(sum(h, v[0], 16), &sr, 4);
		}
	}
	return h;
}

static uint32_t row(void)
{
	uint64_t seed = 77, v[4][2];
	uint32_t h = 2166136261u;
	uint64_t sr;

	for (int i = 0; i < 20; i++) {
		for (int j = 0; j < 4; j++) {
			for (int k = 0; k < 2; k++) {
				v[j][k] = (rnd(&seed) & 0x807FFFFF807FFFFF) | 0x3F0000003F000000;
			}
		}
		__asm__ volatile(
		    "ldp q0, q1, [%[v]]\n ldp q2, q3, [%[v], #32]\n msr fpsr, xzr\n blr %[s]\n"
		    "mrs %[sr], fpsr\n stp q2, q3, [%[v], #32]\n"
		    : [sr] "=&r"(sr)
		    : [v] "r"(v), [s] "r"(row_code)
		    : "x30", "v0", "v1", "v2", "v3", "memory");
		h = sum(sum(h, v[2], 32), &sr, 8);
	}
	return h;
}

/* ---- the unaligned accesses
 * ---------------------------------------------------------------------- */

static sigjmp_buf fault;
static volatile uintptr_t fault_address;

static void on_fault(int sig, siginfo_t *info, void *context)
{
	(void)context;
	fault_address = (uintptr_t)info->si_addr;
	siglongjmp(fault, sig);
}

/* x0 the address, x2 and x3 the operand, x4 and x5 the other register; the four come back. */
static void lse_call(const struct stub *s, void *address, uint64_t r[4])
{
	register uint64_t x0 __asm__("x0") = (uint64_t)address;
	register uint64_t x2 __asm__("x2") = r[0], x3 __asm__("x3") = r[1];
	register uint64_t x4 __asm__("x4") = r[2], x5 __asm__("x5") = r[3];

	__asm__ volatile("blr %[s]"
			 : "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5)
			 : "r"(x0), [s] "r"(s)
			 : "x30", "memory", "cc");
	r[0] = x2;
	r[1] = x3;
	r[2] = x4;
	r[3] = x5;
}

static int lse_signal(const struct stub *s, void *address, uint64_t r[4])
{
	const int sig = sigsetjmp(fault, 1);

	if (sig == 0) {
		lse_call(s, address, r);
	}
	return sig;
}

static unsigned int bytes_of(uint32_t word)
{
	return (word & 0xBFA07C00) == 0x08207C00 ? 8 : 1u << (word >> 30); /* casp of w: 8 */
}

static uint32_t lse_form(const struct stub *s, int less, int dump)
{
	static _Alignas(16) uint8_t memory[48];
	const unsigned int bytes = bytes_of(s->word);
	uint64_t seed = s->word, r[4];
	uint32_t h = 2166136261u;
	int sig;

	for (unsigned int at = 0; at + bytes <= 16; at++) {
		for (int i = 0; i < 8; i++) {
			for (int j = 0; j < 6; j++) {
				const uint64_t x = rnd(&seed);

				memcpy(&memory[8 * j], &x, 8);
			}
			for (int j = 0; j < 4; j++) {
				r[j] = rnd(&seed) % 4 != 0 ? rnd(&seed)
							   : (uint64_t)-1 << (rnd(&seed) % 64);
			}
			if (i & 1) { /* what a cas compares with */
				if ((s->word & 0xBFA07C00) == 0x08207C00) {
					memcpy(&r[0], &memory[16 + at], 4);
					memcpy(&r[1], &memory[20 + at], 4);
				} else {
					memcpy(&r[0], &memory[16 + at], bytes);
				}
			}
			if (dump) {
				printf(
				    "offset %2u x2 %016llx x3 %016llx x4 %016llx x5 %016llx memory",
				    at, r[0], r[1], r[2], r[3]);
				for (int j = 16; j < 32; j++) {
					printf(" %02x", memory[j]);
				}
			}
			sig = lse_signal(s, &memory[16 + at] - less, r);
			if (dump) {
				printf(
				    "\n       -> %016llx    %016llx    %016llx    %016llx       ",
				    r[0], r[1], r[2], r[3]);
				for (int j = 16; j < 32; j++) {
					printf(" %02x", memory[j]);
				}
				printf(" signal %d\n", sig);
			}
			h = sum(sum(sum(h, r, sizeof(r)), memory, sizeof(memory)), &sig, 4);
		}
	}
	return h;
}

/* ---- the report
 * ----------------------------------------------------------------------------------- */

static int wrong;

static void say(int right, const char *what)
{
	printf("%s  %s\n", right ? "right" : "WRONG", what);
	wrong += !right;
}

static const struct {
	const char *name;
	uint32_t mask, word;
} names[] = {
    {"fcmla", 0xBF20E400, 0x2E00C400},
    {"fcadd", 0xBF20EC00, 0x2E00E400},
    {"fcmla by element", 0xBF009400, 0x2F001000},
    {"fmlal", 0xBFE0FC00, 0x0E20EC00},
    {"fmlsl", 0xBFE0FC00, 0x0EA0EC00},
    {"fmlal2", 0xBFE0FC00, 0x2E20CC00},
    {"fmlsl2", 0xBFE0FC00, 0x2EA0CC00},
    {"fmlal by element", 0xBFC0F400, 0x0F800000},
    {"fmlsl by element", 0xBFC0F400, 0x0F804000},
    {"fmlal2 by element", 0xBFC0F400, 0x2F808000},
    {"fmlsl2 by element", 0xBFC0F400, 0x2F80C000},
    {"ldapr", 0x3FFFFC00, 0x38BFC000},
    {"ldadd", 0x3F20FC00, 0x38200000},
    {"ldclr", 0x3F20FC00, 0x38201000},
    {"ldeor", 0x3F20FC00, 0x38202000},
    {"ldset", 0x3F20FC00, 0x38203000},
    {"ldsmax", 0x3F20FC00, 0x38204000},
    {"ldsmin", 0x3F20FC00, 0x38205000},
    {"ldumax", 0x3F20FC00, 0x38206000},
    {"ldumin", 0x3F20FC00, 0x38207000},
    {"swp", 0x3F20FC00, 0x38208000},
    {"cas", 0x3FA07C00, 0x08A07C00},
    {"casp", 0xFFA07C00, 0x08207C00},
    {"stlr", 0x3FFFFC00, 0x089FFC00},
    {"ldar", 0x3FFFFC00, 0x08DFFC00},
    {"stlur", 0x3FE00C00, 0x19000000},
    {"ldapur", 0x3FE00C00, 0x19400000},
    {"ldapurs", 0x3FA00C00, 0x19800000},
};
#define NAMES (sizeof(names) / sizeof(names[0]))

static size_t name_of(uint32_t word)
{
	size_t i;

	for (i = 0; i < NAMES && (word & names[i].mask) != names[i].word; i++) {
	}
	return i;
}

static int tried[NAMES + 1], bad[NAMES + 1];

static void judge(const struct stub *s, uint32_t got, uint32_t want, int sig)
{
	const size_t name = name_of(s->word);

	tried[name]++;
	if (sig != 0 || got != want) {
		bad[name]++;
		if (sig != 0) {
			printf("       %08x: signal %d\n", s->word, sig);
		} else {
			printf("       %08x: %08x, a Mac has %08x (isa_guest dump %08x)\n", s->word,
			       got, want, s->word);
		}
	}
}

static void report_names(void)
{
	char line[64];

	for (size_t i = 0; i < NAMES; i++) {
		if (tried[i] != 0) {
			snprintf(line, sizeof(line), "%-18s %3d of %3d", names[i].name,
				 tried[i] - bad[i], tried[i]);
			say(bad[i] == 0, line);
			tried[i] = bad[i] = 0;
		}
	}
}

static void fp(void)
{
	const struct stub *s;
	size_t i = 0;

	for (s = fp_code; s < fp_code_end; s++, i++) {
		const int sig = sigsetjmp(fault, 1);
		uint32_t h = 0;

		if (sig == 0) {
			h = fp_form(s, 0);
		}
		judge(s, h, i < sizeof(golden_fp) / 4 ? golden_fp[i] : 0, sig);
	}
	report_names();
	if (sigsetjmp(fault, 1) != 0) {
		say(0, "100 in a row, over two pages: a signal");
		return;
	}
	say(row() == golden_row, "100 in a row, over two pages");

	/* flags add up in FPSR, and FPCR is not touched */
	uint64_t v[3][2] = {{0}, {0x7F8000007F800000, 0}, {0}}, before, after, sr;

	__asm__ volatile("mrs %0, fpcr" : "=r"(before));
	__asm__ volatile(
	    "ldp q0, q1, [%[v]]\n ldr q2, [%[v], #32]\n mov x10, #0x10\n msr fpsr, x10\n"
	    ".long 0x6e82c420\n mrs %[sr], fpsr\n"
	    : [sr] "=&r"(sr)
	    : [v] "r"(v)
	    : "x10", "v0", "v1", "v2", "memory");
	__asm__ volatile("mrs %0, fpcr" : "=r"(after));
	say(sr == 0x11 && before == after, "the flags of FPSR add up, FPCR stays");
}

/* ---- pages and threads
 * ----------------------------------------------------------------------------- */

static const struct stub *find(uint32_t word)
{
	for (const struct stub *s = lse_code; s < unscaled_code_end; s++) {
		if (s->word == word) {
			return s;
		}
	}
	fprintf(stderr, "no instruction %08x here\n", word);
	exit(99);
}

#define LDADDAL_X 0xF8E20004
#define LDADDAL_W 0xB8E20004
#define SWPAL_X 0xF8E28004
#define LDAR_X 0xC8DFFC04
#define STLR_X 0xC89FFC04
#define CASAL_X 0xC8E2FC04

static void pages(void)
{
	const size_t size = 16384;
	uint8_t *p = mmap(NULL, 2 * size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	uint64_t r[4] = {5, 0, 9, 0}, v = 0;
	const void *at;
	int sig, status = 0;
	pid_t child;

	if (p == MAP_FAILED) {
		say(0, "mmap");
		return;
	}
	/* a page nobody has touched, with a store, then with a load */
	sig = lse_signal(find(LDADDAL_X), p + 4, r);
	memcpy(&v, p + 4, 8);
	say(sig == 0 && r[2] == 0 && v == 5, "ldadd on a page that was not there");
	r[2] = 9;
	sig = lse_signal(find(LDAR_X), p + size + 3, r);
	say(sig == 0 && r[2] == 0, "ldar on a page that was not there");

	/* a page of a parent and a child */
	memset(p, 1, size);
	child = fork();
	if (child == 0) {
		r[0] = 1;
		sig = lse_signal(find(LDADDAL_X), p + 5, r);
		memcpy(&v, p + 5, 8);
		_exit(sig == 0 && v == 0x0101010101010102 ? 0 : 1);
	}
	waitpid(child, &status, 0);
	memcpy(&v, p + 5, 8);
	say(status == 0 && v == 0x0101010101010101,
	    "copy on write: the child's own, not the parent's");

	/* a page that may only be read */
	mprotect(p, size, PROT_READ);
	r[2] = 0;
	sig = lse_signal(find(LDAR_X), p + 5, r);
	say(sig == 0 && r[2] == 0x0101010101010101, "ldar on a read-only page");
	sig = lse_signal(find(STLR_X), p + 5, r);
	say(sig == SIGBUS && fault_address == (uintptr_t)p + 5,
	    "stlr on a read-only page: SIGBUS, at its address");
	sig = lse_signal(find(CASAL_X), p + 5, r);
	say(sig == SIGBUS, "cas on a read-only page: SIGBUS");
	mprotect(p, size, PROT_NONE);
	sig = lse_signal(find(LDAR_X), p + 5, r);
	say(sig == SIGBUS, "ldar on a page of no rights: SIGBUS");

	at = p + 5;
	munmap(p, 2 * size);
	sig = lse_signal(find(LDAR_X), (void *)(uintptr_t)at, r);
	say(sig == SIGSEGV && fault_address == (uintptr_t)at,
	    "ldar where nothing is: SIGSEGV, at its address");
	sig = lse_signal(find(LDADDAL_X), (void *)1, r);
	say(sig == SIGSEGV, "ldadd at 1: SIGSEGV");

	/* the top byte of a pointer is ignored */
	static _Alignas(16) uint64_t two[2] = {0x1122334455667788, 0x99AABBCCDDEEFF00};

	sig = lse_signal(find(LDAR_X), (void *)(((uintptr_t)two + 4) | 0x5A00000000000000), r);
	say(sig == 0 && r[2] == 0xDDEEFF0011223344, "ldar through a tagged pointer");
}

static _Alignas(16) uint8_t block[16];
static atomic_int go;
#define TURNS 100000

struct worker {
	pthread_t thread;
	int id;
	uint64_t sum, torn;
};

/* 0, 1: a u32 at 1 and one at 6; 2, 3: tokens through a u64 on top of them, in the second round */
static void *work(void *arg)
{
	struct worker *w = arg;
	uint64_t seed = 1000 + (uint64_t)w->id, r[4];
	const int round = w->id >> 4, id = w->id & 15;

	while (!atomic_load(&go)) {
	}
	for (int i = 0; i < TURNS; i++) {
		if (round == 0) {
			r[0] = 1;
			lse_call(find(LDADDAL_W), &block[id & 1 ? 6 : 1], r);
		} else if (round == 1) {
			r[0] = rnd(&seed);
			w->sum += r[0];
			lse_call(find(SWPAL_X), &block[5], r);
			w->sum -= r[2];
		} else if (id == 0) {
			r[2] = (rnd(&seed) & 0xFF) * 0x0101010101010101;
			lse_call(find(STLR_X), &block[5], r);
		} else {
			lse_call(find(LDAR_X), &block[5], r);
			w->torn += r[2] != (r[2] & 0xFF) * 0x0101010101010101;
		}
	}
	return NULL;
}

static void crowd(void)
{
	struct worker w[4];
	uint64_t a = 0, b = 0, total;
	uint32_t c = 0;

	for (int round = 0; round < 3; round++) {
		memset(block, 0, sizeof(block));
		atomic_store(&go, 0);
		for (int i = 0; i < 4; i++) {
			w[i] = (struct worker){.id = round << 4 | i};
			pthread_create(&w[i].thread, NULL, work, &w[i]);
		}
		atomic_store(&go, 1);
		for (int i = 0; i < 4; i++) {
			pthread_join(w[i].thread, NULL);
		}
		if (round == 0) {
			uint32_t d = 0;

			memcpy(&c, &block[1], 4);
			memcpy(&d, &block[6], 4);
			say(c == 2 * TURNS && d == 2 * TURNS,
			    "four threads, two counters in 16 bytes: none lost");
		} else if (round == 1) {
			total = w[0].sum + w[1].sum + w[2].sum + w[3].sum;
			memcpy(&a, &block[5], 8);
			say(total == a, "four threads, tokens through swp: none lost");
		} else {
			b = w[1].torn + w[2].torn + w[3].torn;
			say(b == 0, "one thread stores, three load across the middle: none torn");
		}
	}
}

static void lse(void)
{
	const struct stub *s;
	uint64_t r[4] = {0};
	size_t i = 0;
	int across = 0, unscaled = 0, sig;
	static _Alignas(16) uint8_t memory[32];

	for (s = lse_code; s < unscaled_code_end; s++, i++) {
		judge(s, lse_form(s, s >= unscaled_code ? 5 : 0, 0),
		      i < sizeof(golden_lse) / 4 ? golden_lse[i] : 0, 0);
		if (s < unscaled_code && bytes_of(s->word) > 1) {
			across += lse_signal(s, &memory[17 - bytes_of(s->word)], r) != SIGBUS;
		} else if (bytes_of(s->word) > 1) {
			/* ldapur, ldapurs, stlur: 5 bytes further on */
			unscaled += lse_signal(s, &memory[12 - bytes_of(s->word)], r) != SIGBUS;
		}
	}
	report_names();
	say(across == 0, "across 16 bytes: SIGBUS");
	say(unscaled == 0, "ldapur and stlur across 16 bytes: SIGBUS");
	pages();
	crowd();

	__asm__ volatile("" ::: "memory");
	sig = sigsetjmp(fault, 1);
	if (sig == 0) {
		uint64_t x;

		__asm__ volatile("ldxr %0, [%1]\n clrex" : "=r"(x) : "r"(&memory[4]));
	}
	printf("       ldxr at an unaligned address: signal %d (0 on a Mac, %d is this kernel's "
	       "answer)\n",
	       sig, SIGBUS);
}

/* ---- the price
 * --------------------------------------------------------------------------------------- */

static double since(uint64_t start, double n)
{
	return (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / n;
}

static void price(void)
{
	static _Alignas(16) uint8_t memory[16];
	const int n = 20000;
	uint64_t t, v[4][2] = {{0}}, r[4] = {1, 0, 0, 0};

	t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	for (int i = 0; i < n; i++) {
		(void)fp_call(&fp_code[0], v, 0);
	}
	printf("fcmla alone                 %8.1f ns\n", since(t, n));
	t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	for (int i = 0; i < n / 10; i++) {
		__asm__ volatile("ldp q0, q1, [%0]\n ldp q2, q3, [%0]\n blr %1\n"
				 :
				 : "r"(v), "r"(row_code)
				 : "x30", "v0", "v1", "v2", "v3", "memory");
	}
	printf("fcmla, 100 in a row, each   %8.1f ns\n", since(t, n / 10 * 100.0));
	static const struct {
		const char *name;
		uint32_t word;
		int at;
	} forms[] = {
	    {"ldadd x, aligned", LDADDAL_X, 0},	  {"ldadd x, at 4", LDADDAL_X, 4},
	    {"ldadd w, at 1", LDADDAL_W, 1},	  {"ldar x, at 4", LDAR_X, 4},
	    {"stlr x, at 4", STLR_X, 4},	  {"ldapur x, aligned", 0xD9405004, -5},
	    {"stlur x, aligned", 0xD9005004, -5},
	};
	for (size_t k = 0; k < sizeof(forms) / sizeof(forms[0]); k++) {
		const struct stub *s = find(forms[k].word);

		t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
		for (int i = 0; i < n; i++) {
			lse_call(s, memory + forms[k].at, r);
		}
		printf("%-27s %8.1f ns\n", forms[k].name, since(t, n));
	}
}

static void golden(void)
{
	const struct stub *s;
	int i = 0;

	printf("static const uint32_t golden_fp[] = {");
	for (s = fp_code; s < fp_code_end; s++, i++) {
		printf("%s0x%08x,", i % 8 == 0 ? "\n\t" : " ", fp_form(s, 0));
	}
	printf("\n};\nstatic const uint32_t golden_lse[] = {");
	for (i = 0, s = lse_code; s < unscaled_code_end; s++, i++) {
		printf("%s0x%08x,", i % 8 == 0 ? "\n\t" : " ",
		       lse_form(s, s >= unscaled_code ? 5 : 0, 0));
	}
	printf("\n};\nstatic const uint32_t golden_row = 0x%08x;\n", row());
}

int main(int argc, char **argv)
{
	struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO};
	const char *what = argc > 1 ? argv[1] : "all";

	setvbuf(stdout, NULL, _IOLBF, 0);
	sigaction(SIGILL, &action, NULL);
	sigaction(SIGBUS, &action, NULL);
	sigaction(SIGSEGV, &action, NULL);
	if (strcmp(what, "golden") == 0) {
		golden();
		return 0;
	}
	if (strcmp(what, "dump") == 0 && argc > 2) {
		const uint32_t word = (uint32_t)strtoul(argv[2], NULL, 16);

		for (const struct stub *s = fp_code; s < unscaled_code_end; s++) {
			if (s->word == word) {
				(void)(s < fp_code_end
					   ? fp_form(s, 1)
					   : lse_form(s, s >= unscaled_code ? 5 : 0, 1));
				return 0;
			}
		}
		fprintf(stderr, "no instruction %08x here\n", word);
		return 99;
	}
	if (strcmp(what, "all") == 0 || strcmp(what, "fp") == 0) {
		fp();
	}
	if (strcmp(what, "all") == 0 || strcmp(what, "lse") == 0) {
		lse();
	}
	if (strcmp(what, "all") == 0 || strcmp(what, "time") == 0) {
		price();
	}
	printf("%d wrong\n", wrong);
	return wrong > 99 ? 99 : wrong;
}
