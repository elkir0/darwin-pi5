/*
 * The kernel's FCMLA, FCADD, FMLAL and FMLSL (osfmk/arm64/dtv_fcma.h) against the instructions of
 * this machine.
 *
 *   fcma_host decode FILE    one line per 32-bit word of FILE: the instruction the decoder sees in
 *                            it, as llvm-objdump writes it, or "-"
 *   fcma_host run [CASES]    every form, in 64 settings of FPCR, CASES random inputs each
 */
#include "dtv_fcma.h"

#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define FPCR_AHP (1u << 26)
#define FPCR_DN (1u << 25)
#define FPCR_FZ (1u << 24)
#define FPCR_RMODE 22
#define FPCR_TRAPS 0x9F00u /* IDE, IXE, UFE, OFE, DZE, IOE */

/* ---- the instruction as text ---------------------------------------------------------------- */

static void text(const struct dtv_fcma_op *op, char *out, size_t size)
{
	static const char *const lanes[4][2] = {{"", ""}, {"4h", "8h"}, {"2s", "4s"}, {"", "2d"}};
	static const char *const element[4] = {"", "h", "s", "d"};

	if (op->kind == DTV_FCMA_FMLAL) {
		const char *name = op->subtract ? (op->upper ? "fmlsl2" : "fmlsl")
						: (op->upper ? "fmlal2" : "fmlal");
		const char *half = op->q ? "4h" : "2h";

		if (op->index != DTV_FCMA_VECTOR) {
			snprintf(out, size, "%s v%d.%s, v%d.%s, v%d.h[%d]", name, op->rd,
				 lanes[2][op->q], op->rn, half, op->rm, op->index);
		} else {
			snprintf(out, size, "%s v%d.%s, v%d.%s, v%d.%s", name, op->rd,
				 lanes[2][op->q], op->rn, half, op->rm, half);
		}
		return;
	}
	const char *name = op->kind == DTV_FCMA_FCADD ? "fcadd" : "fcmla";
	const char *l = lanes[op->lane][op->q];

	if (op->index != DTV_FCMA_VECTOR) {
		snprintf(out, size, "%s v%d.%s, v%d.%s, v%d.%s[%d], #%d", name, op->rd, l, op->rn,
			 l, op->rm, element[op->lane], op->index, 90 * op->rot);
	} else {
		snprintf(out, size, "%s v%d.%s, v%d.%s, v%d.%s, #%d", name, op->rd, l, op->rn, l,
			 op->rm, l, 90 * op->rot);
	}
}

static int decode(const char *path)
{
	FILE *f = fopen(path, "rb");
	struct dtv_fcma_op op;
	uint32_t word;
	char line[96];

	if (f == NULL) {
		perror(path);
		return 2;
	}
	while (fread(&word, sizeof(word), 1, f) == 1) {
		if (dtv_fcma_decode(word, &op)) {
			text(&op, line, sizeof(line));
			puts(line);
		} else {
			puts("-");
		}
	}
	fclose(f);
	return 0;
}

/* ---- the machine's own ---------------------------------------------------------------------- */

static uint32_t *code;

static void put_code(uint32_t word)
{
	pthread_jit_write_protect_np(0);
	code[0] = word;
	code[1] = 0xD65F03C0u; /* ret */
	pthread_jit_write_protect_np(1);
	sys_icache_invalidate(code, 8);
}

/* v0 = v[0], v1 = v[1], v2 = v[2], the instruction, v[0] = v0; returns FPSR. */
static uint32_t native(uint64_t v[3][2], uint64_t fpcr)
{
	uint64_t sr;

	__asm__ volatile("ldp	q0, q1, [%[v]]\n"
			 "ldr	q2, [%[v], #32]\n"
			 "mrs	x10, fpcr\n"
			 "msr	fpcr, %[cr]\n"
			 "msr	fpsr, xzr\n"
			 "blr	%[code]\n"
			 "mrs	%[sr], fpsr\n"
			 "msr	fpcr, x10\n"
			 "str	q0, [%[v]]\n"
			 : [sr] "=&r"(sr)
			 : [v] "r"(v), [cr] "r"(fpcr), [code] "r"(code)
			 : "x10", "x30", "v0", "v1", "v2", "memory");
	return (uint32_t)sr;
}

static sigjmp_buf illegal;

static void on_sigill(int sig)
{
	siglongjmp(illegal, sig);
}

static int runs(void)
{
	uint64_t v[3][2] = {{0}};

	if (sigsetjmp(illegal, 1) != 0) {
		return 0;
	}
	native(v, 0);
	return 1;
}

/* What the kernel does with a decoded word (dtv_emulate_fcma_at_el0() in sleh.c). */
static uint32_t ours(const struct dtv_fcma_op *op, uint64_t v[3][2], uint32_t fpcr)
{
	uint64_t a[2], b[2];

	dtv_fcma_prepare(op, fpcr, v[0], v[1], v[2], a, b);
	return dtv_fcma_lanes(op, fpcr, v[0], a, b);
}

/* ---- the inputs ----------------------------------------------------------------------------- */

static uint64_t seed = 0x9E3779B97F4A7C15ull;

static uint64_t rnd(void)
{
	seed ^= seed << 13;
	seed ^= seed >> 7;
	seed ^= seed << 17;
	return seed * 0x2545F4914F6CDD1Dull;
}

/* A number of `exponent` and `fraction` bits: often a special one, else near 1 so that sums meet.
 */
static uint64_t number(int exponent_bits, int fraction_bits)
{
	const uint64_t top = (1ull << exponent_bits) - 1, quiet = 1ull << (fraction_bits - 1);
	const uint64_t all = (1ull << fraction_bits) - 1;
	uint64_t e = top / 2 - 6 + rnd() % 12, f = rnd() & all;

	switch (rnd() % 16) {
	case 0:
		e = top;
		f = 0;
		break; /* an infinity */
	case 1:
		e = top;
		f |= quiet;
		break; /* a quiet NaN */
	case 2:
		e = top;
		f = (f & ~quiet) | 1;
		break; /* a signalling one */
	case 3:
		e = 0;
		f = 0;
		break; /* a zero */
	case 4:
		e = 0;
		f |= 1;
		break; /* a denormal */
	case 5:
		e = 0;
		f = rnd() & 1 ? 1 : all;
		break; /* the least, the greatest */
	case 6:
		e = 1 + rnd() % 3;
		break; /* the least normal ones */
	case 7:
		e = top - 1 - rnd() % 2;
		break; /* the greatest */
	case 8:
		e = top - 1;
		f = all;
		break;
	case 9:
		e = rnd() % top;
		break; /* any */
	case 10:
		e = top / 2;
		f = rnd() & 1;
		break; /* 1.0 and the next: ties */
	case 11:
		e = top / 2 - 6 + rnd() % 12;
		f = 0;
		break; /* a power of two */
	default:
		break;
	}
	return (rnd() & 1) << (exponent_bits + fraction_bits) | e << fraction_bits | f;
}

static void fill(uint64_t v[2], unsigned int lane)
{
	static const int exponent[] = {0, 5, 8, 11}, fraction[] = {0, 10, 23, 52};
	unsigned int i;

	v[0] = v[1] = 0;
	for (i = 0; i < (16u >> lane); i++) {
		dtv_fcma_put(v, lane, i, number(exponent[lane], fraction[lane]));
	}
}

/* ---- the comparison ------------------------------------------------------------------------- */

static unsigned long cases, failed;

static void compare(const struct dtv_fcma_op *op, uint64_t v[3][2], uint32_t fpcr)
{
	uint64_t want[3][2], got[3][2];
	uint32_t want_sr, got_sr;
	char name[96];

	memcpy(want, v, sizeof(want));
	memcpy(got, v, sizeof(got));
	want_sr = native(want, fpcr);
	/* the trap enables of a program must not reach the kernel's arithmetic */
	got_sr = ours(op, got, fpcr | ((cases & 1) != 0 ? FPCR_TRAPS : 0));
	cases++;
	if (memcmp(want[0], got[0], 16) != 0 || want_sr != got_sr) {
		if (failed++ < 12) {
			text(op, name, sizeof(name));
			printf(
			    "FAIL %s fpcr %08x d %016llx%016llx n %016llx%016llx m %016llx%016llx: "
			    "got %016llx%016llx %02x want %016llx%016llx %02x\n",
			    name, fpcr, (unsigned long long)v[0][1], (unsigned long long)v[0][0],
			    (unsigned long long)v[1][1], (unsigned long long)v[1][0],
			    (unsigned long long)v[2][1], (unsigned long long)v[2][0],
			    (unsigned long long)got[0][1], (unsigned long long)got[0][0], got_sr,
			    (unsigned long long)want[0][1], (unsigned long long)want[0][0],
			    want_sr);
		}
	}
}

static uint64_t read_fpcr(void)
{
	uint64_t x;

	__asm__ volatile("mrs %0, fpcr" : "=r"(x));
	return x;
}

static uint64_t read_fpsr(void)
{
	uint64_t x;

	__asm__ volatile("mrs %0, fpsr" : "=r"(x));
	return x;
}

static void write_fpsr(uint64_t x)
{
	__asm__ volatile("msr fpsr, %0" : : "r"(x));
}

static int run(int count)
{
	static const uint32_t groups[8] = {0x0E, 0x2E, 0x4E, 0x6E, 0x0F, 0x2F, 0x4F, 0x6F};
	unsigned long before, wide = 0, state = 0;
	struct dtv_fcma_op op;
	int forms = 0, setting, i;
	uint64_t v[3][2];
	uint32_t g, k, h;
	char name[96];

	code = mmap(NULL, 16384, PROT_READ | PROT_WRITE | PROT_EXEC,
		    MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
	if (code == MAP_FAILED) {
		perror("mmap");
		return 2;
	}
	signal(SIGILL, on_sigill);

	/* every value of bits 23-20 and 15-10, in every group that holds one of them */
	for (g = 0; g < 8; g++) {
		for (k = 0; k < 1024; k++) {
			const uint32_t word =
			    groups[g] << 24 | (k >> 6) << 20 | (k & 63) << 10 | 2u << 16 | 1u << 5;

			if (!dtv_fcma_decode(word, &op) || op.rm != 2) {
				continue; /* bit 20 was a bit of Rm */
			}
			text(&op, name, sizeof(name));
			put_code(word);
			if (!runs()) {
				printf("FAIL %s: this machine takes %08x as undefined\n", name,
				       word);
				failed++;
				continue;
			}
			forms++;
			before = failed;
			for (setting = 0; setting < 64; setting++) {
				const uint32_t fpcr = (uint32_t)(setting & 3) << FPCR_RMODE |
						      (setting & 4 ? FPCR_FZ : 0) |
						      (setting & 8 ? FPCR_DN : 0) |
						      (setting & 16 ? DTV_FCMA_FPCR_FZ16 : 0) |
						      (setting & 32 ? FPCR_AHP : 0);

				for (i = 0; i < count; i++) {
					fill(v[0], op.lane);
					fill(v[1], op.kind == DTV_FCMA_FMLAL ? 1 : op.lane);
					fill(v[2], op.kind == DTV_FCMA_FMLAL ? 1 : op.lane);
					compare(&op, v, fpcr);
				}
			}
			printf("form %s failed %lu\n", name, failed - before);

			/* the caller's FPCR and FPSR come back, whatever the program's were */
			const uint64_t cr = read_fpcr();

			write_fpsr(0x08000010);
			fill(v[0], op.lane);
			fill(v[1], 1);
			fill(v[2], 1);
			(void)ours(&op, v, FPCR_FZ | FPCR_DN | 3u << FPCR_RMODE);
			if (read_fpcr() != cr || (read_fpsr() & 0x0800009F) != 0x08000010) {
				state++;
			}
			write_fpsr(0);
		}
	}

	/* every half through the widening, as each operand of FMLAL, with FZ16 off and on */
	put_code(DTV_FMLAL_WORD | 1u << 30 | 2u << 16 | 1u << 5);
	dtv_fcma_decode(DTV_FMLAL_WORD | 1u << 30 | 2u << 16 | 1u << 5, &op);
	before = failed;
	for (h = 0; h < 0x10000; h++) {
		for (i = 0; i < 4; i++) {
			v[0][0] = v[0][1] = 0x8000000080000000ull; /* -0.0 + x is x */
			v[1][0] = h * 0x0001000100010001ull;
			v[2][0] = 0x3C003C003C003C00ull; /* 1.0 */
			v[1][1] = v[2][1] = 0;
			if (i & 1) {
				const uint64_t t = v[1][0];

				v[1][0] = v[2][0];
				v[2][0] = t;
			}
			compare(&op, v, i & 2 ? DTV_FCMA_FPCR_FZ16 : 0);
			wide++;
		}
	}
	printf("halves %lu failed %lu\n", wide, failed - before);
	printf("state failed %lu\n", state);
	printf("total %d forms %lu cases %lu failed\n", forms, cases, failed + state);
	return failed + state != 0;
}

int main(int argc, char **argv)
{
	if (argc == 3 && strcmp(argv[1], "decode") == 0) {
		return decode(argv[2]);
	}
	if (argc >= 2 && strcmp(argv[1], "run") == 0) {
		return run(argc > 2 ? atoi(argv[2]) : 2000);
	}
	fprintf(stderr, "usage: fcma_host decode FILE | run [CASES]\n");
	return 2;
}
