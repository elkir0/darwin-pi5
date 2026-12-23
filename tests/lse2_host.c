/*
 * The kernel's FEAT_LSE2 (osfmk/arm64/dtv_lse2.h, dtv_lse2_ops.h) against the instructions of this
 * machine, which has the feature.
 *
 *   lse2_host decode FILE    one line per 32-bit word of FILE: the fields the decoder sees, or "-"
 *   lse2_host run [CASES]    every form at every offset inside and across 16 bytes, CASES times
 *   lse2_host threads [N]    threads on one 16-byte block, ours and the machine's, N turns each
 *   lse2_host readonly       every load on a page that may only be read
 */
#include "dtv_lse2.h"

#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static const char *const kinds[] = {"ldadd",  "ldclr",	"ldeor", "ldset", "ldsmax", "ldsmin",
				    "ldumax", "ldumin", "swp",	 "cas",	  "store",  "load"};

static int decode(const char *path)
{
	FILE *f = fopen(path, "rb");
	struct dtv_lse2_op op;
	uint32_t word;

	if (f == NULL) {
		perror(path);
		return 2;
	}
	while (fread(&word, sizeof(word), 1, f) == 1) {
		if (dtv_lse2_decode(word, &op)) {
			printf("%s%s %d%s%s rs%d rt%d rn%d %+d\n", kinds[op.kind],
			       op.pair ? "p" : "", op.bytes,
			       op.extend == 64	 ? " sx"
			       : op.extend == 32 ? " sw"
						 : "",
			       op.unscaled ? " u" : "", op.kind >= DTV_LSE2_STORE ? 31 : op.rs,
			       op.rt, op.rn, op.offset);
		} else {
			puts("-");
		}
	}
	fclose(f);
	return 0;
}

static uint64_t rnd(uint64_t *seed)
{
	*seed ^= *seed << 13;
	*seed ^= *seed >> 7;
	*seed ^= *seed << 17;
	return *seed * 0x2545F4914F6CDD1Dull;
}

/* ---- the machine's own ---------------------------------------------------------------------- */

static uint32_t *code;

/*
 * The code around an instruction.  x17 holds the value of x30, or of SP when the instruction's
 * base is SP: neither can be loaded before the call.
 */
static void put_code(uint32_t word, int uses_30, int uses_sp)
{
	uint32_t i = 0;

	pthread_jit_write_protect_np(0);
	if (uses_sp) {
		code[i++] = 0x910003F3u; /* mov x19, sp */
		code[i++] = 0x9100023Fu; /* mov sp, x17 */
		code[i++] = word;
		code[i++] = 0x9100027Fu; /* mov sp, x19 */
	} else if (uses_30) {
		code[i++] = 0xAA1E03F3u; /* mov x19, x30 */
		code[i++] = 0xAA1103FEu; /* mov x30, x17 */
		code[i++] = word;
		code[i++] = 0xAA1E03F1u; /* mov x17, x30 */
		code[i++] = 0xAA1303FEu; /* mov x30, x19 */
	} else {
		code[i++] = word;
	}
	code[i++] = 0xD65F03C0u; /* ret */
	pthread_jit_write_protect_np(1);
	sys_icache_invalidate(code, i * 4);
}

static sigjmp_buf fault;

static void on_fault(int sig)
{
	siglongjmp(fault, sig);
}

/* Runs the code with x0 to x15 and x30 or SP of x; returns 0 or the signal it died of. */
static int native(uint64_t *x, int uses_sp)
{
	int sig = sigsetjmp(fault, 0);

	if (sig != 0) {
		return sig;
	}
	register uint64_t *array __asm__("x20") = x;
	register uint32_t *to __asm__("x16") = code;
	register uint64_t extra __asm__("x17") = uses_sp ? x[31] : x[30];

	__asm__ volatile("ldp	x0, x1, [x20]\n"
			 "ldp	x2, x3, [x20, #16]\n"
			 "ldp	x4, x5, [x20, #32]\n"
			 "ldp	x6, x7, [x20, #48]\n"
			 "ldp	x8, x9, [x20, #64]\n"
			 "ldp	x10, x11, [x20, #80]\n"
			 "ldp	x12, x13, [x20, #96]\n"
			 "ldp	x14, x15, [x20, #112]\n"
			 "blr	x16\n"
			 "stp	x0, x1, [x20]\n"
			 "stp	x2, x3, [x20, #16]\n"
			 "stp	x4, x5, [x20, #32]\n"
			 "stp	x6, x7, [x20, #48]\n"
			 "stp	x8, x9, [x20, #64]\n"
			 "stp	x10, x11, [x20, #80]\n"
			 "stp	x12, x13, [x20, #96]\n"
			 "stp	x14, x15, [x20, #112]\n"
			 : "+r"(extra), "+r"(to)
			 : "r"(array)
			 : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
			   "x12", "x13", "x14", "x15", "x19", "x30", "memory", "cc");
	if (!uses_sp) {
		x[30] = extra;
	}
	return 0;
}

/* What the kernel does with a decoded word (dtv_emulate_lse2_at_el0() in sleh.c). */
static int ours(const struct dtv_lse2_op *op, uint64_t *x)
{
	const uint64_t va = dtv_lse2_address(op, x);
	int answer;

	if (!dtv_lse2_inside(va, op->bytes)) {
		return SIGBUS;
	}
	while ((answer = dtv_lse2_emulate(op, x, va)) != 0) {
		/* other threads were faster: the program runs the instruction again */
	}
	return 0;
}

/* ---- every form at every offset ------------------------------------------------------------- */

static uint64_t seed = 0x9E3779B97F4A7C15ull;
static unsigned long cases, refused, failed;

static uint64_t value(void)
{
	static const uint64_t edges[] = {
	    0,
	    1,
	    ~0ull,
	    0x7F,
	    0x80,
	    0xFF,
	    0x7FFF,
	    0x8000,
	    0xFFFF,
	    0x7FFFFFFF,
	    0x80000000,
	    0xFFFFFFFF,
	    0x7FFFFFFFFFFFFFFF,
	    0x8000000000000000,
	};

	return rnd(&seed) % 4 != 0 ? rnd(&seed)
				   : edges[rnd(&seed) % (sizeof(edges) / sizeof(edges[0]))];
}

static unsigned int reg(unsigned int special, unsigned int even)
{
	unsigned int r = (unsigned int)(rnd(&seed) % 16);

	if (rnd(&seed) % 8 == 0) {
		r = special;
	}
	return even ? r & ~1u : r;
}

static void one(uint32_t form, unsigned int at)
{
	static _Alignas(64) uint8_t memory[64];
	uint8_t before[64], want_memory[64];
	uint64_t x[32], want[32];
	struct dtv_lse2_op op;
	uint32_t word = form;
	int want_sig, got_sig, uses_sp, uses_30;
	unsigned int i;

	(void)dtv_lse2_decode(form, &op);
	const unsigned int even = op.pair;
	const int with_rs = op.kind <= DTV_LSE2_CAS;

	/* 31 is the zero register, and SP for the base; 30 with a pair takes 31 as its other half
	 */
	const unsigned int rs = with_rs ? reg(even ? 30 : 31, even) : 0;
	const unsigned int rt = reg(even ? 30 : 31, even);
	unsigned int rn = op.unscaled ? reg(31, 0) : (unsigned int)(rnd(&seed) % 16);
	const int imm = op.unscaled ? (int)(rnd(&seed) % 512) - 256 : 0;

	if (rn == 31 && (((unsigned int)((int)at - imm) & 15u) != 0 || at + op.bytes > 16)) {
		rn = 7; /* SP is aligned, or it is another fault; and no signal on this stack */
	}
	uses_sp = rn == 31;
	uses_30 = rs == 30 || rt == 30;
	if (uses_sp && uses_30) {
		return;
	}
	word |= rn << 5 | rt | (with_rs ? rs << 16 : 0);
	if (op.unscaled) {
		word |= ((uint32_t)imm & 511u) << 12;
	}
	if (!dtv_lse2_decode(word, &op)) {
		printf("FAIL %08x: not decoded\n", word);
		failed++;
		return;
	}

	for (i = 0; i < 32; i++) {
		x[i] = value();
	}
	for (i = 0; i < 8; i++) {
		const uint64_t v = value();

		memcpy(&memory[8 * i], &v, 8);
	}
	/* one time in two memory holds what the instruction compares with */
	if (with_rs && rs != 31 && rnd(&seed) % 2 == 0) {
		if (op.pair) {
			memcpy(&memory[16 + at], &x[rs], 4);
			memcpy(&memory[16 + at + 4], rs == 30 ? &(uint64_t){0} : &x[rs + 1], 4);
		} else {
			memcpy(&memory[16 + at], &x[rs], op.bytes);
		}
	}
	x[rn] = (uint64_t)&memory[16 + at] - (uint64_t)(int64_t)imm;
	memcpy(before, memory, sizeof(before));
	memcpy(want, x, sizeof(want));

	put_code(word, uses_30, uses_sp);
	want_sig = native(want, uses_sp);
	memcpy(want_memory, memory, sizeof(memory));
	memcpy(memory, before, sizeof(memory));
	got_sig = ours(&op, x);

	cases++;
	refused += got_sig != 0;
	if (want_sig != got_sig || (want_sig == 0 && memcmp(want, x, sizeof(want)) != 0) ||
	    memcmp(want_memory, memory, sizeof(memory)) != 0) {
		if (failed++ < 12) {
			printf("FAIL %08x %s bytes %d offset %u rs%u rt%u rn%u imm %d: signal %d, "
			       "not %d\n",
			       word, kinds[op.kind], op.bytes, at, rs, rt, rn, imm, got_sig,
			       want_sig);
			for (i = 0; i < 32; i++) {
				if (want[i] != x[i]) {
					printf("     x%u %016llx, not %016llx\n", i,
					       (unsigned long long)x[i],
					       (unsigned long long)want[i]);
				}
			}
			for (i = 0; i < 64; i++) {
				if (want_memory[i] != memory[i]) {
					printf("     byte %d %02x, not %02x\n", (int)i - 16,
					       memory[i], want_memory[i]);
				}
			}
		}
	}
}

static void map_code(void)
{
	code = mmap(NULL, 16384, PROT_READ | PROT_WRITE | PROT_EXEC,
		    MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
	if (code == MAP_FAILED) {
		perror("mmap");
		exit(2);
	}
	struct sigaction action = {.sa_handler = on_fault, .sa_flags = SA_NODEFER};

	sigaction(SIGILL, &action, NULL);
	sigaction(SIGBUS, &action, NULL);
	sigaction(SIGSEGV, &action, NULL);
}

static int run(int count)
{
	static const uint32_t groups[12] = {0x08, 0x48, 0x88, 0xC8, 0x38, 0x78,
					    0xB8, 0xF8, 0x19, 0x59, 0x99, 0xD9};
	unsigned int g, k, at;
	struct dtv_lse2_op op;
	int forms = 0, i;

	map_code();
	/* every value of bits 23-10, with Rs 0 where it is a register, once each */
	for (g = 0; g < 12; g++) {
		for (k = 0; k < 1u << 14; k++) {
			const uint32_t word = groups[g] << 24 | k << 10;

			if (!dtv_lse2_decode(word, &op) ||
			    (op.kind <= DTV_LSE2_CAS && op.rs != 0) || op.offset != 0) {
				continue;
			}
			forms++;
			for (at = 0; at < 16; at++) {
				for (i = 0; i < count; i++) {
					one(word, at);
				}
			}
		}
	}
	printf("total %d forms %lu cases %lu refused %lu failed\n", forms, cases, refused, failed);
	return failed != 0;
}

/* ---- threads on one block ------------------------------------------------------------------- */

static _Alignas(16) uint8_t block[16];
static atomic_int go;
static long turns;

struct worker {
	pthread_t thread;
	void (*body)(struct worker *);
	unsigned int at, bytes, mine; /* the field; ours (1) or the machine's instruction (0) */
	uint64_t seed, sum, bad;
};

static void *start(void *arg)
{
	while (!atomic_load(&go)) {
	}
	((struct worker *)arg)->body(arg);
	return NULL;
}

static void together(struct worker *w, int n)
{
	int i;

	atomic_store(&go, 0);
	for (i = 0; i < n; i++) {
		w[i].seed = 0x9E3779B97F4A7C15ull * (uint64_t)(i + 1);
		if (pthread_create(&w[i].thread, NULL, start, &w[i]) != 0) {
			perror("pthread_create");
			exit(2);
		}
	}
	atomic_store(&go, 1);
	for (i = 0; i < n; i++) {
		pthread_join(w[i].thread, NULL);
	}
}

/* One access of ours to the worker's field: x1 the operand, x2 the other, x0 the address. */
static uint64_t access_field(const struct worker *w, int kind, uint64_t operand, uint64_t other)
{
	struct dtv_lse2_op op = {
	    .kind = (uint8_t)kind, .bytes = (uint8_t)w->bytes, .rs = 1, .rt = 2, .rn = 0};
	uint64_t x[32] = {(uint64_t)&block[w->at], operand, other};

	(void)ours(&op, x);
	return kind == DTV_LSE2_CAS ? x[1] : x[2];
}

#define MACHINE(name, insn)                                                                        \
	static uint64_t name(const struct worker *w, uint64_t operand)                             \
	{                                                                                          \
		uint64_t old = 0;                                                                  \
		void *p = &block[w->at];                                                           \
		switch (w->bytes) {                                                                \
		case 1:                                                                            \
			__asm__ volatile(insn "b %w1, %w0, [%2]"                                   \
					 : "=r"(old)                                               \
					 : "r"(operand), "r"(p)                                    \
					 : "memory");                                              \
			break;                                                                     \
		case 2:                                                                            \
			__asm__ volatile(insn "h %w1, %w0, [%2]"                                   \
					 : "=r"(old)                                               \
					 : "r"(operand), "r"(p)                                    \
					 : "memory");                                              \
			break;                                                                     \
		case 4:                                                                            \
			__asm__ volatile(insn " %w1, %w0, [%2]"                                    \
					 : "=r"(old)                                               \
					 : "r"(operand), "r"(p)                                    \
					 : "memory");                                              \
			break;                                                                     \
		default:                                                                           \
			__asm__ volatile(insn " %1, %0, [%2]"                                      \
					 : "=r"(old)                                               \
					 : "r"(operand), "r"(p)                                    \
					 : "memory");                                              \
			break;                                                                     \
		}                                                                                  \
		return old;                                                                        \
	}

MACHINE(machine_add, "ldaddal")
MACHINE(machine_eor, "ldeoral")
MACHINE(machine_swp, "swpal")

/* Fields side by side in one block, each with two threads that count in it. */
static void count_up(struct worker *w)
{
	long i;

	for (i = 0; i < turns; i++) {
		if (w->mine) {
			(void)access_field(w, DTV_LSE2_LDADD, 1, 0);
		} else {
			(void)machine_add(w, 1);
		}
	}
}

/* The same with a loop on CAS. */
static void count_cas(struct worker *w)
{
	uint64_t was = 0, seen;
	long i;

	for (i = 0; i < turns; i++) {
		while ((seen = access_field(w, DTV_LSE2_CAS, was, was + 1)) != was) {
			was = seen;
		}
	}
}

/* Fields on top of one another: exclusive or is the same in any order. */
static void exclusive_or(struct worker *w)
{
	long i;

	for (i = 0; i < turns; i++) {
		const uint64_t v = rnd(&w->seed);

		w->sum ^= v;
		if (w->mine) {
			(void)access_field(w, DTV_LSE2_LDEOR, v, 0);
		} else {
			(void)machine_eor(w, v);
		}
	}
}

/* Tokens handed over: what comes out went in. */
static void exchange(struct worker *w)
{
	long i;

	for (i = 0; i < turns; i++) {
		const uint64_t v = rnd(&w->seed);

		w->sum += v;
		w->sum -= w->mine ? access_field(w, DTV_LSE2_SWP, v, 0) : machine_swp(w, v);
	}
}

/* A value of eight equal bytes, stored and read: a read that is torn has two kinds of bytes. */
static void store_equal(struct worker *w)
{
	long i;

	for (i = 0; i < turns; i++) {
		(void)access_field(w, DTV_LSE2_STORE, 0,
				   (rnd(&w->seed) & 0xFF) * 0x0101010101010101ull);
	}
}

static void load_equal(struct worker *w)
{
	long i;

	for (i = 0; i < turns; i++) {
		const uint64_t v = access_field(w, DTV_LSE2_LOAD, 0, 0);

		w->bad += v != (v & 0xFF) * 0x0101010101010101ull;
	}
}

static uint64_t field(unsigned int at, unsigned int bytes)
{
	uint64_t v = 0;

	memcpy(&v, &block[at], bytes);
	return v;
}

static uint64_t low(uint64_t v, unsigned int bytes)
{
	return v & (~0ull >> (64 - 8 * bytes));
}

/*
 * The read of 16 bytes where the machine tears it (read128_halves(), lse2_ops_host.S): a number
 * that only grows and its complement, stored by one STP, which is one access on this machine.
 */
extern int read128_halves(const void *va, uint64_t value[2]);
extern uint64_t read128_never(void);
static atomic_int stop;

static void store_pair(struct worker *w)
{
	uint64_t k = 0;

	(void)w;
	while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
		k++;
		__asm__ volatile("stp %0, %1, [%2]" : : "r"(k), "r"(~k), "r"(block) : "memory");
	}
}

static void load_pair(struct worker *w)
{
	uint64_t v[2];
	long i;

	for (i = 0; i < turns; i++) {
		if (read128_halves(block, v) == 0) {
			w->sum++;
			w->bad += v[1] != ~v[0];
		}
	}
	atomic_fetch_add(&stop, 1);
}

static int threads(long n)
{
	static const struct {
		unsigned int at, bytes;
	} fields[4] = {{1, 4}, {6, 4}, {11, 2}, {13, 2}};
	struct worker w[8];
	unsigned long bad = 0, all = 0;
	uint8_t want[16];
	uint64_t sum;
	int i, j;

	turns = n;

	/* 1: a u32 at 1, a u32 at 6 across the middle, a u16 at 11 and at 13; ours and the
	 * machine's */
	memset(block, 0, sizeof(block));
	for (i = 0; i < 8; i++) {
		w[i] = (struct worker){.body = count_up,
				       .at = fields[i / 2].at,
				       .bytes = fields[i / 2].bytes,
				       .mine = i & 1};
	}
	together(w, 8);
	for (i = 0; i < 4; i++) {
		bad +=
		    field(fields[i].at, fields[i].bytes) != low(2 * (uint64_t)n, fields[i].bytes);
	}
	bad += block[0] != 0 || block[5] != 0 || block[10] != 0 || block[15] != 0;
	printf("threads count failed %lu\n", bad);
	all += bad;

	/* 2: the same fields, four with CAS and four with LDADD, all ours */
	bad = 0;
	memset(block, 0, sizeof(block));
	for (i = 0; i < 8; i++) {
		w[i] = (struct worker){.body = i & 1 ? count_cas : count_up,
				       .at = fields[i / 2].at,
				       .bytes = fields[i / 2].bytes,
				       .mine = 1};
	}
	together(w, 8);
	for (i = 0; i < 4; i++) {
		bad +=
		    field(fields[i].at, fields[i].bytes) != low(2 * (uint64_t)n, fields[i].bytes);
	}
	printf("threads cas failed %lu\n", bad);
	all += bad;

	/* 3: eight u64 at 0 to 7, each on top of the seven others; ours and the machine's */
	bad = 0;
	memset(block, 0xA5, sizeof(block));
	memcpy(want, block, sizeof(want));
	for (i = 0; i < 8; i++) {
		w[i] = (struct worker){
		    .body = exclusive_or, .at = (unsigned int)i, .bytes = 8, .mine = (i >> 1) & 1};
	}
	together(w, 8);
	for (i = 0; i < 8; i++) {
		for (j = 0; j < 8; j++) {
			want[i + j] ^= (uint8_t)(w[i].sum >> (8 * j));
		}
	}
	bad += memcmp(want, block, sizeof(want)) != 0;
	printf("threads overlap failed %lu\n", bad);
	all += bad;

	/* 4: tokens through a u64 at 5, with a counter on either side of it */
	bad = 0;
	memset(block, 0, sizeof(block));
	for (i = 0; i < 8; i++) {
		w[i] = (struct worker){.body = i < 6 ? exchange : count_up,
				       .at = i < 6    ? 5
					     : i == 6 ? 1
						      : 13,
				       .bytes = i < 6	 ? 8
						: i == 6 ? 4
							 : 2,
				       .mine = i % 3 != 0};
	}
	together(w, 8);
	for (sum = 0, i = 0; i < 6; i++) {
		sum += w[i].sum;
	}
	bad += sum != field(5, 8);
	bad += field(1, 4) != low((uint64_t)n, 4) || field(13, 2) != low((uint64_t)n, 2);
	printf("threads tokens failed %lu\n", bad);
	all += bad;

	/* 5: stores and loads of one u64 at 5, with a counter on either side of it */
	bad = 0;
	memset(block, 0, sizeof(block));
	for (i = 0; i < 8; i++) {
		w[i] = (struct worker){.body = i < 2   ? store_equal
					       : i < 6 ? load_equal
						       : count_up,
				       .at = i < 6    ? 5
					     : i == 6 ? 1
						      : 13,
				       .bytes = i < 6	 ? 8
						: i == 6 ? 4
							 : 2,
				       .mine = 1};
	}
	together(w, 8);
	for (i = 2; i < 6; i++) {
		bad += w[i].bad;
	}
	bad += field(1, 4) != low((uint64_t)n, 4) || field(13, 2) != low((uint64_t)n, 2);
	printf("threads torn failed %lu\n", bad);
	all += bad;

	/* 6: the same on a machine whose LDAXP is two loads; one of them stores, seven read */
	bad = 0;
	memset(block, 0, 8);
	memset(block + 8, 0xFF, 8);
	atomic_store(&stop, 0);
	for (i = 0; i < 8; i++) {
		w[i] = (struct worker){.body = i == 0 ? store_pair : load_pair};
	}
	together(w, 8);
	for (sum = 0, i = 1; i < 8; i++) {
		bad += w[i].bad;
		sum += w[i].sum;
	}
	bad += sum == 0;
	bad += read128_never() != 0;
	printf("threads halves failed %lu\n", bad);
	all += bad;
	printf("total 6 groups %ld turns %lu failed\n", n, all);
	return all != 0;
}

/* ---- a page that may only be read ----------------------------------------------------------- */

static int readonly(void)
{
	uint8_t *page = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	unsigned long loads = 0, bad = 0;
	unsigned int at, size;

	if (page == MAP_FAILED) {
		perror("mmap");
		return 2;
	}
	for (at = 0; at < 64; at++) {
		page[at] = (uint8_t)(at * 37 + 11);
	}
	if (mprotect(page, 16384, PROT_READ) != 0) {
		perror("mprotect");
		return 2;
	}
	map_code();
	for (size = 0; size < 4; size++) {
		for (at = 0; at + (1u << size) <= 16; at++) {
			struct dtv_lse2_op op;
			uint64_t x[32] = {(uint64_t)&page[16 + at]}, want = 0;
			int sig = sigsetjmp(fault, 1);

			loads++;
			if (sig != 0) {
				bad++; /* the load wrote */
				continue;
			}
			(void)dtv_lse2_decode(0x08DFFC00u | size << 30 | 1,
					      &op); /* ldar x1, [x0] */
			memcpy(&want, &page[16 + at], op.bytes);
			bad += ours(&op, x) != 0 || x[1] != want;
		}
	}
	printf("total %lu loads %lu failed\n", loads, bad);
	return bad != 0;
}

int main(int argc, char **argv)
{
	const long n = argc > 2 ? atol(argv[2]) : 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc == 3 && strcmp(argv[1], "decode") == 0) {
		return decode(argv[2]);
	}
	if (argc >= 2 && strcmp(argv[1], "run") == 0) {
		return run(n != 0 ? (int)n : 200);
	}
	if (argc >= 2 && strcmp(argv[1], "threads") == 0) {
		return threads(n != 0 ? n : 300000);
	}
	if (argc == 2 && strcmp(argv[1], "readonly") == 0) {
		return readonly();
	}
	fprintf(stderr, "usage: lse2_host decode FILE | run [CASES] | threads [N] | readonly\n");
	return 2;
}
