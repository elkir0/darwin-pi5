/* The kernel's SHA-512 (osfmk/arm64/dtv_sha512.h) against the instructions of this machine. */
#include "dtv_sha512.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/*
 * The reference: the machine's own instruction, operands and result through memory.  RD, RN
 * and RM are the register numbers, so the same numbers give the word the model must decode:
 * base | RM << 16 | RN << 5 | RD (sha512su0 has no RM field).
 */
#define REF_3(NAME, OPC, RD, RN, RM)                                                  \
	static void NAME(uint64_t out[2], const uint64_t d[2], const uint64_t n[2],   \
	    const uint64_t m[2])                                                       \
	{                                                                              \
		__asm__ volatile(                                                      \
		    "ld1 {v" #RD ".2d}, %1\n\t"                                        \
		    "ld1 {v" #RN ".2d}, %2\n\t"                                        \
		    "ld1 {v" #RM ".2d}, %3\n\t"                                        \
		    #OPC " q" #RD ", q" #RN ", v" #RM ".2d\n\t"                         \
		    "st1 {v" #RD ".2d}, %0\n\t"                                        \
		    : "=m"(*(uint64_t (*)[2])out)                                      \
		    : "m"(*(const uint64_t (*)[2])d),                                  \
		      "m"(*(const uint64_t (*)[2])n),                                  \
		      "m"(*(const uint64_t (*)[2])m)                                   \
		    : "v" #RD, "v" #RN, "v" #RM);                                       \
	}

#define REF_3V(NAME, RD, RN, RM)                                                 \
	static void NAME(uint64_t out[2], const uint64_t d[2], const uint64_t n[2],   \
	    const uint64_t m[2])                                                       \
	{                                                                              \
		__asm__ volatile(                                                      \
		    "ld1 {v" #RD ".2d}, %1\n\t"                                        \
		    "ld1 {v" #RN ".2d}, %2\n\t"                                        \
		    "ld1 {v" #RM ".2d}, %3\n\t"                                        \
		    "sha512su1 v" #RD ".2d, v" #RN ".2d, v" #RM ".2d\n\t"              \
		    "st1 {v" #RD ".2d}, %0\n\t"                                        \
		    : "=m"(*(uint64_t (*)[2])out)                                      \
		    : "m"(*(const uint64_t (*)[2])d),                                  \
		      "m"(*(const uint64_t (*)[2])n),                                  \
		      "m"(*(const uint64_t (*)[2])m)                                   \
		    : "v" #RD, "v" #RN, "v" #RM);                                       \
	}

#define REF_2(NAME, RD, RN)                                                            \
	static void NAME(uint64_t out[2], const uint64_t d[2], const uint64_t n[2],   \
	    const uint64_t m[2])                                                       \
	{                                                                              \
		(void)m;                                                               \
		__asm__ volatile(                                                      \
		    "ld1 {v" #RD ".2d}, %1\n\t"                                        \
		    "ld1 {v" #RN ".2d}, %2\n\t"                                        \
		    "sha512su0 v" #RD ".2d, v" #RN ".2d\n\t"                           \
		    "st1 {v" #RD ".2d}, %0\n\t"                                        \
		    : "=m"(*(uint64_t (*)[2])out)                                      \
		    : "m"(*(const uint64_t (*)[2])d),                                  \
		      "m"(*(const uint64_t (*)[2])n)                                   \
		    : "v" #RD, "v" #RN);                                               \
	}

REF_3(ref_h_a, sha512h, 0, 1, 2)
REF_3(ref_h_b, sha512h, 31, 30, 29)
REF_3(ref_h_c, sha512h, 5, 17, 23)
REF_3(ref_h2_a, sha512h2, 0, 1, 2)
REF_3(ref_h2_b, sha512h2, 31, 30, 29)
REF_3(ref_h2_c, sha512h2, 5, 17, 23)
REF_3V(ref_su1_a, 0, 1, 2)
REF_3V(ref_su1_b, 31, 30, 29)
REF_3V(ref_su1_c, 5, 17, 23)
REF_2(ref_su0_a, 0, 1)
REF_2(ref_su0_b, 31, 30)
REF_2(ref_su0_c, 5, 17)

#define WORD3(BASE, RD, RN, RM) ((BASE) | ((uint32_t)(RM) << 16) | ((uint32_t)(RN) << 5) | (uint32_t)(RD))
#define WORD2(BASE, RD, RN)     ((BASE) | ((uint32_t)(RN) << 5) | (uint32_t)(RD))

typedef void (*ref_fn)(uint64_t out[2], const uint64_t d[2], const uint64_t n[2],
    const uint64_t m[2]);

struct spec {
	const char *name;
	uint32_t base;
	int nreg;			/* 3: rm is a field, 2: sha512su0 */
	ref_fn ref[3];			/* register combos A, B, C */
	uint32_t word[3];
};

static const struct spec specs[4] = {
	{ "sha512h", DTV_SHA512H_WORD, 3,
	  { ref_h_a, ref_h_b, ref_h_c },
	  { WORD3(DTV_SHA512H_WORD, 0, 1, 2), WORD3(DTV_SHA512H_WORD, 31, 30, 29),
	    WORD3(DTV_SHA512H_WORD, 5, 17, 23) } },
	{ "sha512h2", DTV_SHA512H2_WORD, 3,
	  { ref_h2_a, ref_h2_b, ref_h2_c },
	  { WORD3(DTV_SHA512H2_WORD, 0, 1, 2), WORD3(DTV_SHA512H2_WORD, 31, 30, 29),
	    WORD3(DTV_SHA512H2_WORD, 5, 17, 23) } },
	{ "sha512su1", DTV_SHA512SU1_WORD, 3,
	  { ref_su1_a, ref_su1_b, ref_su1_c },
	  { WORD3(DTV_SHA512SU1_WORD, 0, 1, 2), WORD3(DTV_SHA512SU1_WORD, 31, 30, 29),
	    WORD3(DTV_SHA512SU1_WORD, 5, 17, 23) } },
	{ "sha512su0", DTV_SHA512SU0_WORD, 2,
	  { ref_su0_a, ref_su0_b, ref_su0_c },
	  { WORD2(DTV_SHA512SU0_WORD, 0, 1), WORD2(DTV_SHA512SU0_WORD, 31, 30),
	    WORD2(DTV_SHA512SU0_WORD, 5, 17) } },
};

static unsigned long checks, bad;

static void
check_one(const struct spec *s, int combo, const uint64_t d[2], const uint64_t n[2],
    const uint64_t m[2])
{
	uint64_t want[2] = { 0, 0 }, got[2] = { 0, 0 };

	s->ref[combo](want, d, n, m);
	checks++;
	if (!dtv_sha512(s->word[combo], d, n, m, got) ||
	    memcmp(got, want, sizeof(want)) != 0) {
		if (bad++ < 20u) {
			printf("FAIL %s combo %d d=%016llx,%016llx n=%016llx,%016llx "
			    "m=%016llx,%016llx got=%016llx,%016llx want=%016llx,%016llx\n",
			    s->name, combo,
			    (unsigned long long)d[0], (unsigned long long)d[1],
			    (unsigned long long)n[0], (unsigned long long)n[1],
			    (unsigned long long)m[0], (unsigned long long)m[1],
			    (unsigned long long)got[0], (unsigned long long)got[1],
			    (unsigned long long)want[0], (unsigned long long)want[1]);
		}
	}
}

static uint64_t rng_state = 0x9e3779b97f4a7c15ull;

static uint64_t
rnd64(void)
{
	rng_state ^= rng_state << 13;
	rng_state ^= rng_state >> 7;
	rng_state ^= rng_state << 17;
	return rng_state;
}

/* 0, all ones, one bit set in each position of each input lane, equal registers */
static void
edges(const struct spec *s, int combo)
{
	uint64_t d[2] = { 0, 0 }, n[2] = { 0, 0 }, m[2] = { 0, 0 };
	uint64_t *regs[3] = { d, n, m };
	uint64_t vals[] = { 0x1ull, 0x0123456789abcdefull, ~0ull, 0x8000000000000000ull,
	    0xffffffffull, 0xaaaaaaaa55555555ull };
	int nl = s->nreg == 3 ? 6 : 4;
	int lane, bit;
	unsigned i;

	check_one(s, combo, d, n, m);			/* 0 */
	for (lane = 0; lane < nl; lane++) {
		regs[lane / 2][lane % 2] = ~0ull;	/* all ones */
	}
	check_one(s, combo, d, n, m);
	for (lane = 0; lane < nl; lane++) {
		regs[lane / 2][lane % 2] = 0;
	}
	for (lane = 0; lane < nl; lane++) {
		for (bit = 0; bit < 64; bit++) {
			regs[lane / 2][lane % 2] = 1ull << bit;
			check_one(s, combo, d, n, m);
			regs[lane / 2][lane % 2] = 0;
		}
	}
	for (i = 0; i < sizeof(vals) / sizeof(vals[0]); i++) {
		for (lane = 0; lane < nl; lane++) {
			regs[lane / 2][lane % 2] = vals[i];	/* equal registers */
		}
		check_one(s, combo, d, n, m);
	}
	/* the same value in every register, but distinct lanes */
	for (i = 0; i < sizeof(vals) / sizeof(vals[0]); i++) {
		d[0] = vals[i]; d[1] = vals[i] ^ 0x9e3779b97f4a7c15ull;
		n[0] = d[0]; n[1] = d[1];
		m[0] = d[0]; m[1] = d[1];
		check_one(s, combo, d, n, m);
	}
}

/* out may be the same array as d, n or m */
static void
aliasing(const struct spec *s, int combo, unsigned long count)
{
	unsigned long i;

	for (i = 0; i < count; i++) {
		uint64_t d[2], n[2], m[2], ref[2], a[2];
		int k;

		for (k = 0; k < 2; k++) {
			d[k] = rnd64(); n[k] = rnd64(); m[k] = rnd64();
		}
		if (!dtv_sha512(s->word[combo], d, n, m, ref)) {
			printf("FAIL %s alias: word %08x not decoded\n", s->name,
			    s->word[combo]);
			bad++;
			continue;
		}
		memcpy(a, d, sizeof(a));
		dtv_sha512(s->word[combo], a, n, m, a);	/* out == d */
		checks++;
		if (memcmp(a, ref, sizeof(a)) != 0) {
			bad++;
			printf("FAIL %s out==d\n", s->name);
		}
		memcpy(a, n, sizeof(a));
		dtv_sha512(s->word[combo], d, a, m, a);	/* out == n */
		checks++;
		if (memcmp(a, ref, sizeof(a)) != 0) {
			bad++;
			printf("FAIL %s out==n\n", s->name);
		}
		memcpy(a, m, sizeof(a));
		dtv_sha512(s->word[combo], d, n, a, a);	/* out == m */
		checks++;
		if (memcmp(a, ref, sizeof(a)) != 0) {
			bad++;
			printf("FAIL %s out==m\n", s->name);
		}
	}
}

/* the decoder, per the Arm ARM encodings: which words are the four, which are not */
static int
expected_class(uint32_t w)
{
	if ((w & 0xFFE0FC00u) == 0xCE608000u) {
		return 1;	/* sha512h */
	}
	if ((w & 0xFFE0FC00u) == 0xCE608400u) {
		return 2;	/* sha512h2 */
	}
	if ((w & 0xFFE0FC00u) == 0xCE608800u) {
		return 3;	/* sha512su1 */
	}
	if ((w & 0xFFFFFC00u) == 0xCEC08000u) {
		return 4;	/* sha512su0 */
	}
	return 0;
}

static void
decode_one(uint32_t w, const uint64_t d[2], const uint64_t n[2], const uint64_t m[2])
{
	uint64_t out[2] = { 0, 0 }, canon[2] = { 0, 0 };
	int want = expected_class(w);
	int got = dtv_sha512(w, d, n, m, out);

	checks++;
	if (got != (want != 0)) {
		if (bad++ < 20u) {
			printf("FAIL decode %08x: got %d want %d\n", w, got, want != 0);
		}
		return;
	}
	if (want != 0) {
		/* the register fields must not change the result, only the class */
		static const uint32_t canon_word[5] = {
			0, WORD3(DTV_SHA512H_WORD, 0, 1, 2), WORD3(DTV_SHA512H2_WORD, 0, 1, 2),
			WORD3(DTV_SHA512SU1_WORD, 0, 1, 2), WORD2(DTV_SHA512SU0_WORD, 0, 1)
		};
		dtv_sha512(canon_word[want], d, n, m, canon);
		if (memcmp(out, canon, sizeof(out)) != 0) {
			if (bad++ < 20u) {
				printf("FAIL decode %08x: result depends on the register fields\n", w);
			}
		}
	}
}

static void
decoder(void)
{
	uint64_t d[2] = { 0x0123456789abcdefull, 0xfedcba9876543210ull };
	uint64_t n[2] = { 0x0f1e2d3c4b5a6978ull, 0x8877665544332211ull };
	uint64_t m[2] = { 0xdeadbeefcafebabeull, 0x1122334455667788ull };
	uint32_t bases[4] = { DTV_SHA512H_WORD, DTV_SHA512H2_WORD, DTV_SHA512SU1_WORD,
	    DTV_SHA512SU0_WORD };
	int rd, rn, rm, bit, i;

	/* every word of the four encodings, for every rd, rn, rm */
	for (rd = 0; rd < 32; rd++) {
		for (rn = 0; rn < 32; rn++) {
			for (rm = 0; rm < 32; rm++) {
				decode_one(WORD3(DTV_SHA512H_WORD, rd, rn, rm), d, n, m);
				decode_one(WORD3(DTV_SHA512H2_WORD, rd, rn, rm), d, n, m);
				decode_one(WORD3(DTV_SHA512SU1_WORD, rd, rn, rm), d, n, m);
				/* rax1, the SHA-3 neighbour in the same space */
				decode_one(WORD3(0xCE608C00u, rd, rn, rm), d, n, m);
			}
			decode_one(WORD2(DTV_SHA512SU0_WORD, rd, rn), d, n, m);
			/* sha512su0 has no rm field: those bits are opcode */
			for (rm = 1; rm < 32; rm++) {
				decode_one(WORD3(DTV_SHA512SU0_WORD, rd, rn, rm), d, n, m);
			}
		}
	}
	/* each bit of each base flipped one by one */
	for (i = 0; i < 4; i++) {
		for (bit = 0; bit < 32; bit++) {
			decode_one(bases[i] ^ (1u << bit), d, n, m);
		}
	}
	/* random words of the 0xCE class */
	for (i = 0; i < 200000; i++) {
		decode_one(0xCE000000u | (uint32_t)(rnd64() & 0x00ffffffu), d, n, m);
	}
}

/* FIPS 180-4 constants */
static const uint64_t K[80] = {
	0x428a2f98d728ae22ull, 0x7137449123ef65cdull, 0xb5c0fbcfec4d3b2full, 0xe9b5dba58189dbbcull,
	0x3956c25bf348b538ull, 0x59f111f1b605d019ull, 0x923f82a4af194f9bull, 0xab1c5ed5da6d8118ull,
	0xd807aa98a3030242ull, 0x12835b0145706fbeull, 0x243185be4ee4b28cull, 0x550c7dc3d5ffb4e2ull,
	0x72be5d74f27b896full, 0x80deb1fe3b1696b1ull, 0x9bdc06a725c71235ull, 0xc19bf174cf692694ull,
	0xe49b69c19ef14ad2ull, 0xefbe4786384f25e3ull, 0x0fc19dc68b8cd5b5ull, 0x240ca1cc77ac9c65ull,
	0x2de92c6f592b0275ull, 0x4a7484aa6ea6e483ull, 0x5cb0a9dcbd41fbd4ull, 0x76f988da831153b5ull,
	0x983e5152ee66dfabull, 0xa831c66d2db43210ull, 0xb00327c898fb213full, 0xbf597fc7beef0ee4ull,
	0xc6e00bf33da88fc2ull, 0xd5a79147930aa725ull, 0x06ca6351e003826full, 0x142929670a0e6e70ull,
	0x27b70a8546d22ffcull, 0x2e1b21385c26c926ull, 0x4d2c6dfc5ac42aedull, 0x53380d139d95b3dfull,
	0x650a73548baf63deull, 0x766a0abb3c77b2a8ull, 0x81c2c92e47edaee6ull, 0x92722c851482353bull,
	0xa2bfe8a14cf10364ull, 0xa81a664bbc423001ull, 0xc24b8b70d0f89791ull, 0xc76c51a30654be30ull,
	0xd192e819d6ef5218ull, 0xd69906245565a910ull, 0xf40e35855771202aull, 0x106aa07032bbd1b8ull,
	0x19a4c116b8d2d0c8ull, 0x1e376c085141ab53ull, 0x2748774cdf8eeb99ull, 0x34b0bcb5e19b48a8ull,
	0x391c0cb3c5c95a63ull, 0x4ed8aa4ae3418acbull, 0x5b9cca4f7763e373ull, 0x682e6ff3d6b2b8a3ull,
	0x748f82ee5defb2fcull, 0x78a5636f43172f60ull, 0x84c87814a1f0ab72ull, 0x8cc702081a6439ecull,
	0x90befffa23631e28ull, 0xa4506cebde82bde9ull, 0xbef9a3f7b2c67915ull, 0xc67178f2e372532bull,
	0xca273eceea26619cull, 0xd186b8c721c0c207ull, 0xeada7dd6cde0eb1eull, 0xf57d4f7fee6ed178ull,
	0x06f067aa72176fbaull, 0x0a637dc5a2c898a6ull, 0x113f9804bef90daeull, 0x1b710b35131c471bull,
	0x28db77f523047d84ull, 0x32caab7b40c72493ull, 0x3c9ebe0a15c9bebcull, 0x431d67c49c100d4cull,
	0x4cc5d4becb3e42b6ull, 0x597f299cfc657e2aull, 0x5fcb6fab3ad6faecull, 0x6c44198c4a475817ull,
};

static const uint64_t IV[8] = {
	0x6a09e667f3bcc908ull, 0xbb67ae8584caa73bull, 0x3c6ef372fe94f82bull, 0xa54ff53a5f1d36f1ull,
	0x510e527fade682d1ull, 0x9b05688c2b3e6c1full, 0x1f83d9abfb41bd6bull, 0x5be0cd19137e2179ull,
};

/*
 * A whole SHA-512 out of the four emulated instructions, in the arrangement Apple's
 * libcorecrypto uses: sha512su0/sha512su1 for the message schedule and sha512h/sha512h2
 * for the rounds, two rounds per pair of instructions.  sha512h answers this round's T1
 * in its high lane and the next round's in its low lane; sha512h2 answers the new a of
 * this round in its high lane and of the next round in its low lane.
 */
static void
sha512_block(uint64_t st[8], const uint64_t block[16])
{
	uint64_t W[80], d[2], n[2], m[2], out[2];
	uint64_t a, b, c, dd, e, f, g, h, T1, T1n, an, ann, en, enn;
	int r;

	memcpy(W, block, 16 * sizeof(uint64_t));
	for (r = 16; r < 80; r += 2) {
		d[0] = W[r - 16]; d[1] = W[r - 15];
		n[0] = W[r - 14]; n[1] = W[r - 13];
		m[0] = 0; m[1] = 0;
		if (!dtv_sha512(WORD2(DTV_SHA512SU0_WORD, 0, 1), d, n, m, out)) {
			printf("FAIL su0 word not decoded\n");
			bad++;
			return;
		}
		d[0] = out[0]; d[1] = out[1];
		n[0] = W[r - 2]; n[1] = W[r - 1];
		m[0] = W[r - 7]; m[1] = W[r - 6];
		if (!dtv_sha512(WORD3(DTV_SHA512SU1_WORD, 0, 1, 2), d, n, m, out)) {
			printf("FAIL su1 word not decoded\n");
			bad++;
			return;
		}
		W[r] = out[0];
		W[r + 1] = out[1];
	}
	a = st[0]; b = st[1]; c = st[2]; dd = st[3];
	e = st[4]; f = st[5]; g = st[6]; h = st[7];
	for (r = 0; r < 80; r += 2) {
		uint64_t KW0 = K[r] + W[r], KW1 = K[r + 1] + W[r + 1];

		d[0] = g + KW1; d[1] = h + KW0;
		n[0] = f; n[1] = g;
		m[0] = dd; m[1] = e;
		if (!dtv_sha512(WORD3(DTV_SHA512H_WORD, 0, 1, 2), d, n, m, out)) {
			printf("FAIL h word not decoded\n");
			bad++;
			return;
		}
		T1 = out[1];
		T1n = out[0];
		d[0] = T1n; d[1] = T1;
		n[0] = c; n[1] = dd;
		m[0] = a; m[1] = b;
		if (!dtv_sha512(WORD3(DTV_SHA512H2_WORD, 0, 1, 2), d, n, m, out)) {
			printf("FAIL h2 word not decoded\n");
			bad++;
			return;
		}
		an = out[1];
		ann = out[0];
		en = dd + T1;
		enn = c + T1n;
		h = f; g = e; f = en; e = enn;
		dd = b; c = a; b = an; a = ann;
	}
	st[0] += a; st[1] += b; st[2] += c; st[3] += dd;
	st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

static uint64_t
load_be64(const uint8_t *p)
{
	uint64_t v = 0;
	int i;

	for (i = 0; i < 8; i++) {
		v = (v << 8) | p[i];
	}
	return v;
}

static void
sha512(const uint8_t *msg, size_t len, uint64_t st[8])
{
	uint8_t pad[256];
	size_t total = (len + 1 + 16 + 127) & ~(size_t)127;
	size_t off;
	uint64_t block[16];
	uint64_t bits = (uint64_t)len * 8;
	int i;

	memcpy(st, IV, sizeof(uint64_t) * 8);
	memset(pad, 0, sizeof(pad));
	memcpy(pad, msg, len);
	pad[len] = 0x80;
	for (i = 0; i < 8; i++) {
		pad[total - 8 + i] = (uint8_t)(bits >> (56 - 8 * i));
	}
	for (off = 0; off < total; off += 128) {
		for (i = 0; i < 16; i++) {
			block[i] = load_be64(pad + off + 8 * i);
		}
		sha512_block(st, block);
	}
}

int
main(int argc, char **argv)
{
	int quick = argc > 1 && strcmp(argv[1], "--quick") == 0;
	unsigned long rnd = quick ? 20000ul : 2000000ul;
	unsigned long edge_checks, edge_bad, alias_checks, alias_bad, decode_checks,
	    decode_bad, random_checks, random_bad;
	uint64_t st[8];
	uint8_t msg200[200];
	int s, combo, i;

	for (s = 0; s < 4; s++) {
		for (combo = 0; combo < 3; combo++) {
			edge_checks = checks; edge_bad = bad;
			edges(&specs[s], combo);
			printf("edge %s combo %d %lu checks %lu failed\n", specs[s].name,
			    combo, checks - edge_checks, bad - edge_bad);
		}
	}
	for (s = 0; s < 4; s++) {
		alias_checks = checks; alias_bad = bad;
		aliasing(&specs[s], 0, quick ? 2000ul : 20000ul);
		printf("alias %s %lu checks %lu failed\n", specs[s].name,
		    checks - alias_checks, bad - alias_bad);
	}
	decode_checks = checks; decode_bad = bad;
	decoder();
	printf("decode %lu checks %lu failed\n", checks - decode_checks, bad - decode_bad);
	for (s = 0; s < 4; s++) {
		for (combo = 0; combo < 3; combo++) {
			unsigned long count = combo == 0 ? rnd : rnd / 8;
			unsigned long j;

			random_checks = checks; random_bad = bad;
			for (j = 0; j < count; j++) {
				uint64_t d[2], n[2], m[2];
				int k;

				for (k = 0; k < 2; k++) {
					d[k] = rnd64(); n[k] = rnd64(); m[k] = rnd64();
				}
				check_one(&specs[s], combo, d, n, m);
			}
			printf("random %s combo %d %lu checks %lu failed\n", specs[s].name,
			    combo, checks - random_checks, bad - random_bad);
		}
	}
	/* a whole SHA-512 out of the four functions, against hashlib on the Python side */
	sha512((const uint8_t *)"abc", 3, st);
	printf("digest abc ");
	for (i = 0; i < 8; i++) {
		printf("%016llx", (unsigned long long)st[i]);
	}
	printf("\n");
	for (i = 0; i < 200; i++) {
		msg200[i] = (uint8_t)(i * 37 + 11);
	}
	sha512(msg200, sizeof(msg200), st);
	printf("digest msg200 ");
	for (i = 0; i < 8; i++) {
		printf("%016llx", (unsigned long long)st[i]);
	}
	printf("\n");
	printf("total %lu checks %lu failed\n", checks, bad);
	return bad != 0;
}
