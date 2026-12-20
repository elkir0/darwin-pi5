/*
 * Host tests for the network guard, kexts/DtvGraphics/dtv_netguard.c, built and run by
 * tests/test_netguard.py with the host's clang under ASan and UBSan.
 *
 * The guard is a pure function of a frame, so the strict "fake device" here is the
 * frame itself: every directed frame is also cut at every length from 0 to its end,
 * each cut in a buffer malloc'd to the exact size (a read past the end is an ASan
 * error), and compared at every cut with a second, deliberately naive implementation
 * of the same rules (nv_allows, below), written from the brief and not from the core.
 * A million random frames from a fixed seed compare the two as well.
 *
 * Every check prints one line on failure; the last line is "N checks, F failed".
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_netguard.c"

static unsigned int checks;
static unsigned int failures;

#define CHECK(condition)                                                                           \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(condition)) {                                                                \
			failures++;                                                                \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition);                \
		}                                                                                  \
	} while (0)

/* ---- Frame builders ------------------------------------------------------------------- */

#define FMAX 512

struct frame {
	uint8_t b[FMAX];
	uint32_t len;
	uint32_t whole; /* the length at which the frame is whole; the builders set it */
};

static const uint8_t kMacDst[6] = {0x02, 0x44, 0x54, 0x56, 0x00, 0x01};
static const uint8_t kMacSrc[6] = {0x02, 0x44, 0x54, 0x56, 0x00, 0x02};

static void f_init(struct frame *f)
{
	f->len = 0;
	f->whole = 0;
}

static void f_put(struct frame *f, uint8_t v)
{
	if (f->len >= FMAX) {
		printf("FAIL frame overflow\n");
		exit(1);
	}
	f->b[f->len++] = v;
}

static void f_put16(struct frame *f, uint16_t v)
{
	f_put(f, (uint8_t)(v >> 8));
	f_put(f, (uint8_t)(v & 0xff));
}

static void f_putb(struct frame *f, const uint8_t *p, uint32_t n)
{
	uint32_t i;
	for (i = 0; i < n; i++)
		f_put(f, p[i]);
}

static void f_fill(struct frame *f, uint32_t n, uint8_t v)
{
	uint32_t i;
	for (i = 0; i < n; i++)
		f_put(f, v);
}

static void poke8(struct frame *f, uint32_t at, uint8_t v)
{
	if (at + 1u > f->len) {
		printf("FAIL poke past the frame\n");
		exit(1);
	}
	f->b[at] = v;
}

static void poke16(struct frame *f, uint32_t at, uint16_t v)
{
	poke8(f, at, (uint8_t)(v >> 8));
	poke8(f, at + 1u, (uint8_t)(v & 0xff));
}

static void poke32(struct frame *f, uint32_t at, uint32_t v)
{
	poke16(f, at, (uint16_t)(v >> 16));
	poke16(f, at + 2u, (uint16_t)(v & 0xffff));
}

static void f_overwrite(struct frame *f, uint32_t at, const uint8_t *src, uint32_t n)
{
	if (at + n > f->len) {
		printf("FAIL overwrite past the frame\n");
		exit(1);
	}
	memcpy(f->b + at, src, n);
}

/* The Ethernet header, optionally with one 802.1Q tag; returns the payload offset. */
static uint32_t f_eth(struct frame *f, int tagged, uint16_t etype)
{
	f_init(f);
	f_putb(f, kMacDst, 6);
	f_putb(f, kMacSrc, 6);
	if (tagged) {
		f_put16(f, 0x8100);
		f_put16(f, 100); /* TCI: VLAN 100 */
	}
	f_put16(f, etype);
	f->whole = f->len;
	return f->len;
}

/*
 * Append an IPv4 header with options (ihl_words words) and `payload` bytes of `fill`.
 * `total` 0 means the honest total length; anything else is written as told, to build
 * the malformed frames.  Sets f->whole to the packet's claimed end.
 */
static void f_ipv4(struct frame *f, const uint8_t src[4], const uint8_t dst[4], uint8_t proto,
		   uint8_t ihl_words, uint16_t total, uint16_t frag, uint32_t payload,
		   uint8_t fill)
{
	uint32_t start = f->len;
	uint32_t ihl = (uint32_t)(ihl_words & 0x0fu) * 4u;
	uint32_t i;
	uint16_t tot = total ? total : (uint16_t)(ihl + payload);

	f_put(f, (uint8_t)((4u << 4) | (ihl_words & 0x0fu)));
	f_put(f, 0);
	f_put16(f, tot);
	f_put16(f, 0x1234); /* identification */
	f_put16(f, frag);
	f_put(f, 64); /* TTL */
	f_put(f, proto);
	f_put16(f, 0); /* checksum: the guard does not read it */
	f_putb(f, src, 4);
	f_putb(f, dst, 4);
	for (i = 20u; i < ihl; i++)
		f_put(f, fill);
	for (i = 0; i < payload; i++)
		f_put(f, fill);
	f->whole = start + tot;
}

/* Append an IPv6 fixed header and `payload` bytes of `fill`; plen 0 means honest. */
static void f_ipv6(struct frame *f, const uint8_t src[16], const uint8_t dst[16], uint8_t nh,
		   uint16_t plen, uint32_t payload, uint8_t fill)
{
	uint32_t start = f->len;
	uint32_t i;
	uint16_t pl = plen ? plen : (uint16_t)payload;

	f_put(f, 0x60); /* version 6, traffic class 0, flow label 0 */
	f_put(f, 0);
	f_put(f, 0);
	f_put(f, 0);
	f_put16(f, pl);
	f_put(f, nh);
	f_put(f, 64); /* hop limit */
	f_putb(f, src, 16);
	f_putb(f, dst, 16);
	for (i = 0; i < payload; i++)
		f_put(f, fill);
	f->whole = start + 40u + pl;
}

/* ARP (RFC 826): the fixed 8 bytes and 20 bytes of addresses (hlen 6, plen 4). */
static void f_arp(struct frame *f, uint16_t htype, uint16_t ptype, uint8_t hlen, uint8_t plen,
		  uint16_t oper)
{
	uint32_t start = f->len;

	f_put16(f, htype);
	f_put16(f, ptype);
	f_put(f, hlen);
	f_put(f, plen);
	f_put16(f, oper);
	f_fill(f, 20, 0);
	f->whole = start + 8u + 2u * hlen + 2u * plen;
}

/* EAPOL (IEEE 802.1X): version, type, body length, then `body` bytes. */
static void f_eapol(struct frame *f, uint8_t version, uint8_t type, uint16_t body_len,
		    uint32_t body)
{
	uint32_t start = f->len;

	f_put(f, version);
	f_put(f, type);
	f_put16(f, body_len);
	f_fill(f, body, 0);
	f->whole = start + 4u;
}

/* ---- Addresses ------------------------------------------------------------------------ */

#define A4(b0, b1, b2, b3) (const uint8_t[]){(b0), (b1), (b2), (b3)}
#define G6(...) (const uint16_t[]){__VA_ARGS__}

static void a6(uint8_t a[16], const uint16_t g[8])
{
	uint32_t i;
	for (i = 0; i < 8u; i++) {
		a[2u * i] = (uint8_t)(g[i] >> 8);
		a[2u * i + 1u] = (uint8_t)(g[i] & 0xff);
	}
}

/* ---- The checking helpers -------------------------------------------------------------- */

static void expect(const struct frame *f, int out, int local_only, int want, const char *what)
{
	int v = dtv_netguard_verdict(f->b, f->len, out, local_only);
	int a = dtv_netguard_allows(f->b, f->len, out, local_only);

	checks += 2;
	if (v != want) {
		failures++;
		printf("FAIL %s: verdict %d (%s), want %d (%s)\n", what, v, dtv_netguard_reason(v),
		       want, dtv_netguard_reason(want));
	}
	if (a != (want == DTV_NETGUARD_PASS)) {
		failures++;
		printf("FAIL %s: allows %d, want %d\n", what, a, want == DTV_NETGUARD_PASS);
	}
}

/* Every directed frame is registered: sweep_all cuts each at every length. */
#define NREG 2048
static struct frame g_reg[NREG];
static uint32_t g_nreg;

static void reg(const struct frame *f)
{
	if (g_nreg >= NREG) {
		printf("FAIL registry full\n");
		exit(1);
	}
	g_reg[g_nreg++] = *f;
}

/* A copy in a buffer of the exact size: ASan catches any read past it. */
static uint8_t *exact_copy(const uint8_t *src, uint32_t n)
{
	uint8_t *p = (uint8_t *)malloc(n);

	if (p == NULL) {
		/* malloc(0) may answer NULL on some libc; ASan's does not. */
		p = (uint8_t *)malloc(1);
		if (p == NULL) {
			printf("FAIL out of memory\n");
			exit(1);
		}
	}
	if (n)
		memcpy(p, src, n);
	return p;
}

/*
 * An IPv4 frame (no options, no payload) whose remote address is `rmt`: as the source
 * (judged when out=0) and as the destination (judged when out=1).  `other_want` is the
 * verdict expected when the remote is the fixed local address instead, with the same
 * protocol (a tunnel protocol refuses it too).
 */
static void check_remote4p(uint8_t proto, const uint8_t rmt[4], int tagged, int want,
			   int other_want, const char *what)
{
	struct frame f;
	uint8_t local[4] = {192, 168, 0, 1};

	f_eth(&f, tagged, 0x0800);
	f_ipv4(&f, rmt, local, proto, 5, 0, 0, 0, 0);
	expect(&f, 0, 1, want, what);
	expect(&f, 1, 1, other_want, what);
	reg(&f);

	f_eth(&f, tagged, 0x0800);
	f_ipv4(&f, local, rmt, proto, 5, 0, 0, 0, 0);
	expect(&f, 1, 1, want, what);
	expect(&f, 0, 1, other_want, what);
	reg(&f);
}

static void check_remote4(const uint8_t rmt[4], int tagged, int want, const char *what)
{
	check_remote4p(6, rmt, tagged, want, DTV_NETGUARD_PASS, what);
}

/* The IPv6 twin: nh 59 (no next header) unless told otherwise. */
static void check_remote6p(uint8_t nh, const uint16_t rmt[8], int tagged, int want,
			   int other_want, const char *what)
{
	struct frame f;
	uint8_t r[16], local[16];

	a6(r, rmt);
	a6(local, G6(0xfe80, 0, 0, 0, 0, 0, 0, 1));
	f_eth(&f, tagged, 0x86dd);
	f_ipv6(&f, r, local, nh, 0, 0, 0);
	expect(&f, 0, 1, want, what);
	expect(&f, 1, 1, other_want, what);
	reg(&f);

	f_eth(&f, tagged, 0x86dd);
	f_ipv6(&f, local, r, nh, 0, 0, 0);
	expect(&f, 1, 1, want, what);
	expect(&f, 0, 1, other_want, what);
	reg(&f);
}

static void check_remote6(const uint16_t rmt[8], int tagged, int want, const char *what)
{
	check_remote6p(59, rmt, tagged, want, DTV_NETGUARD_PASS, what);
}

/*
 * An IPv4 frame whose remote is 0.0.0.0, as the source (out=0) and as the destination
 * (out=1).  The UDP ports are written when proto is 17; `frag` is the raw flags+offset
 * field; `total` 0 means honest.
 */
static void check_unspecified4(uint8_t proto, uint16_t sport, uint16_t dport, uint16_t frag,
			       uint16_t total, int tagged, int want, const char *what)
{
	struct frame f;
	uint8_t zero[4] = {0, 0, 0, 0};
	uint8_t local[4] = {192, 168, 0, 1};
	uint32_t start;
	uint32_t payload = (proto == 17) ? 8u : 0u;

	f_eth(&f, tagged, 0x0800);
	start = f.len;
	f_ipv4(&f, zero, local, proto, 5, total, frag, payload, 0);
	if (proto == 17 && f.len >= start + 24u) {
		poke16(&f, start + 20u, sport);
		poke16(&f, start + 22u, dport);
	}
	expect(&f, 0, 1, want, what);
	reg(&f);

	f_eth(&f, tagged, 0x0800);
	start = f.len;
	f_ipv4(&f, local, zero, proto, 5, total, frag, payload, 0);
	if (proto == 17 && f.len >= start + 24u) {
		poke16(&f, start + 20u, sport);
		poke16(&f, start + 22u, dport);
	}
	expect(&f, 1, 1, want, what);
	reg(&f);
}

/*
 * An IPv6 frame whose remote is ::, as the source (out=0) and as the destination
 * (out=1); the other direction's remote is fe80::1 and must pass.  The payload bytes
 * are the caller's (an ICMPv6 header, a hop-by-hop header before it, ...); plen 0 means
 * honest.
 */
static void check_nd6(uint8_t nh, const uint8_t *payload, uint32_t payload_len,
		      uint16_t plen, int tagged, int want, const char *what)
{
	struct frame f;
	uint8_t zero[16] = {0};
	uint8_t local[16];
	uint32_t start;

	a6(local, G6(0xfe80, 0, 0, 0, 0, 0, 0, 1));
	f_eth(&f, tagged, 0x86dd);
	start = f.len;
	f_ipv6(&f, zero, local, nh, plen, payload_len, 0);
	if (payload_len)
		f_overwrite(&f, start + 40u, payload, payload_len);
	expect(&f, 0, 1, want, what);
	expect(&f, 1, 1, DTV_NETGUARD_PASS, what);
	reg(&f);

	f_eth(&f, tagged, 0x86dd);
	start = f.len;
	f_ipv6(&f, local, zero, nh, plen, payload_len, 0);
	if (payload_len)
		f_overwrite(&f, start + 40u, payload, payload_len);
	expect(&f, 1, 1, want, what);
	expect(&f, 0, 1, DTV_NETGUARD_PASS, what);
	reg(&f);
}

/* ---- The second, deliberately naive implementation -------------------------------------
 * Written from the brief's text, byte by byte, with no tables and no helpers shared
 * with the core.  The sweep and the million random frames compare the two.
 */
static int nv_local4(const uint8_t *a)
{
	if (a[0] == 10)
		return 1; /* 10/8 */
	if (a[0] == 172 && a[1] >= 16 && a[1] < 32)
		return 1; /* 172.16/12 */
	if (a[0] == 192 && a[1] == 168)
		return 1; /* 192.168/16 */
	if (a[0] == 169 && a[1] == 254)
		return 1; /* 169.254/16 */
	if (a[0] == 224 && a[1] == 0 && a[2] == 0)
		return 1; /* 224.0.0/24 */
	if (a[0] == 239)
		return 1; /* 239/8 */
	if (a[0] == 255 && a[1] == 255 && a[2] == 255 && a[3] == 255)
		return 1; /* 255.255.255.255 */
	return 0;
}

static int nv_local6(const uint8_t *a)
{
	if (a[0] == 0xfe && (a[1] & 0xc0) == 0x80)
		return 1; /* fe80::/10 */
	if ((a[0] & 0xfe) == 0xfc)
		return 1; /* fc00::/7 */
	if (a[0] == 0xff && a[1] == 0x01)
		return 1; /* ff01::/16 */
	if (a[0] == 0xff && a[1] == 0x02)
		return 1; /* ff02::/16 */
	if (a[0] == 0xff && a[1] == 0x05)
		return 1; /* ff05::/16 */
	return 0;
}

static int nv_zero6(const uint8_t *a)
{
	uint32_t i;
	for (i = 0; i < 16u; i++)
		if (a[i] != 0)
			return 0;
	return 1;
}

static int nv_nd_mld(const uint8_t *ip, uint32_t pkt, uint8_t nh)
{
	uint32_t off = 40u;

	while (nh == 0) {
		uint32_t hl;
		if (pkt < off + 2u)
			return 0;
		hl = ((uint32_t)ip[off + 1u] + 1u) * 8u;
		if (pkt < off + hl)
			return 0;
		nh = ip[off];
		off += hl;
	}
	if (nh != 58)
		return 0;
	if (pkt < off + 1u)
		return 0;
	return (ip[off] >= 130 && ip[off] <= 136) || ip[off] == 143;
}

static int nv_allows(const uint8_t *f, uint32_t n, int out, int local_only)
{
	uint32_t off = 14u;
	uint32_t et;
	const uint8_t *ip;
	const uint8_t *rmt;
	uint32_t avail, ihl, tot, pkt;
	uint8_t proto, nh;
	uint16_t plen;

	if (n < 14u)
		return 0;
	if (!local_only)
		return 1;
	et = ((uint32_t)f[12] << 8) | f[13];
	if (et == 0x8100u) {
		if (n < 18u)
			return 0;
		et = ((uint32_t)f[16] << 8) | f[17];
		off = 18u;
		if (et == 0x8100u)
			return 0;
	}
	if (et < 0x0600u)
		return 0;
	if (et == 0x888eu)
		return n >= off + 4u;
	if (et == 0x0806u) {
		if (n < off + 8u)
			return 0;
		if (f[off] != 0 || f[off + 1u] != 1)
			return 0; /* htype: Ethernet */
		if (f[off + 2u] != 0x08 || f[off + 3u] != 0x00)
			return 0; /* ptype: IPv4 */
		if (f[off + 4u] != 6 || f[off + 5u] != 4)
			return 0;
		return n >= off + 28u;
	}
	if (et == 0x0800u) {
		ip = f + off;
		avail = n - off;
		if (avail < 20u)
			return 0;
		if ((ip[0] >> 4) != 4)
			return 0;
		ihl = (uint32_t)(ip[0] & 0x0f) * 4u;
		if (ihl < 20u || avail < ihl)
			return 0;
		tot = ((uint32_t)ip[2] << 8) | ip[3];
		if (tot < ihl || avail < tot)
			return 0;
		proto = ip[9];
		rmt = out ? ip + 16 : ip + 12;
		if (rmt[0] == 0 && rmt[1] == 0 && rmt[2] == 0 && rmt[3] == 0) {
			 /* 0.0.0.0: DHCP only — UDP, first fragment, ports 67/68 */
			if (proto != 17)
				return 0;
			if ((((uint32_t)ip[6] << 8) | ip[7]) & 0x1fffu)
				return 0;
			if (tot < ihl + 8u)
				return 0;
			if (!((ip[ihl] == 0 && ip[ihl + 1u] == 68 && ip[ihl + 2u] == 0 &&
			       ip[ihl + 3u] == 67) ||
			      (ip[ihl] == 0 && ip[ihl + 1u] == 67 && ip[ihl + 2u] == 0 &&
			       ip[ihl + 3u] == 68)))
				return 0;
		} else if (!nv_local4(rmt)) {
			return 0;
		}
		if (proto == 4 || proto == 41 || proto == 47 || proto == 50 || proto == 51)
			return 0;
		return 1;
	}
	if (et == 0x86ddU) {
		ip = f + off;
		avail = n - off;
		if (avail < 40u)
			return 0;
		if ((ip[0] >> 4) != 6)
			return 0;
		plen = (uint16_t)(((uint32_t)ip[4] << 8) | ip[5]);
		pkt = 40u + plen;
		if (avail < pkt)
			return 0;
		nh = ip[6];
		rmt = out ? ip + 24 : ip + 8;
		if (nv_zero6(rmt)) {
			if (!nv_nd_mld(ip, pkt, nh))
				return 0;
		} else if (!nv_local6(rmt)) {
			return 0;
		}
		if (nh == 4 || nh == 41 || nh == 47 || nh == 50 || nh == 51)
			return 0;
		return 1;
	}
	return 0;
}

/* ---- The fixed-seed random frames ------------------------------------------------------ */

static uint64_t g_rng;

static uint64_t rnd64(void)
{
	uint64_t x = g_rng;
	x ^= x >> 12;
	x ^= x << 25;
	x ^= x >> 27;
	g_rng = x;
	return x * 2685821657736338717ULL;
}

static uint32_t rnd_n(uint32_t n)
{
	return (uint32_t)(rnd64() % n);
}

static const uint8_t kPool4[][4] = {
    {10, 0, 0, 0},       {10, 255, 255, 255}, {11, 0, 0, 0},       {9, 255, 255, 255},
    {172, 16, 0, 0},     {172, 31, 255, 255}, {172, 32, 0, 0},     {172, 15, 255, 255},
    {192, 168, 0, 0},    {192, 168, 255, 255}, {192, 169, 0, 0},   {192, 167, 255, 255},
    {169, 254, 0, 0},    {169, 254, 255, 255}, {169, 253, 255, 255}, {169, 255, 0, 0},
    {224, 0, 0, 0},      {224, 0, 0, 255},    {224, 0, 1, 0},      {223, 255, 255, 255},
    {239, 0, 0, 0},      {239, 255, 255, 255}, {238, 255, 255, 255}, {240, 0, 0, 0},
    {255, 255, 255, 255}, {255, 255, 255, 254}, {0, 0, 0, 0},       {0, 0, 0, 1},
    {0, 255, 255, 255},  {127, 0, 0, 0},      {127, 0, 0, 1},      {127, 255, 255, 255},
    {126, 255, 255, 255}, {128, 0, 0, 0},     {100, 64, 0, 0},     {100, 127, 255, 255},
    {100, 128, 0, 0},    {100, 63, 255, 255}, {8, 8, 8, 8},        {192, 0, 2, 1},
};

static const uint16_t kPool6[][8] = {
    {0xfe80, 0, 0, 0, 0, 0, 0, 0},
    {0xfe80, 0, 0, 0, 0, 0, 0, 1},
    {0xfebf, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff},
    {0xfe7f, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff},
    {0xfec0, 0, 0, 0, 0, 0, 0, 1},
    {0xfc00, 0, 0, 0, 0, 0, 0, 0},
    {0xfd00, 0, 0, 0, 0, 0, 0, 1},
    {0xfdff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff},
    {0xfe00, 0, 0, 0, 0, 0, 0, 0},
    {0xfbff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff},
    {0xff01, 0, 0, 0, 0, 0, 0, 0},
    {0xff01, 0, 0, 0, 0, 0, 0, 1},
    {0xff01, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff},
    {0xff00, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff},
    {0xff02, 0, 0, 0, 0, 0, 0, 1},
    {0xff02, 0, 0, 0, 0, 1, 0xff00, 1},
    {0xff02, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff},
    {0xff03, 0, 0, 0, 0, 0, 0, 0},
    {0xff04, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff},
    {0xff05, 0, 0, 0, 0, 0, 0, 0},
    {0xff05, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff},
    {0xff06, 0, 0, 0, 0, 0, 0, 0},
    {0xff08, 0, 0, 0, 0, 0, 0, 0},
    {0xff0e, 0, 0, 0, 0, 0, 0, 0},
    {0, 0, 0, 0, 0, 0, 0, 0},
    {0, 0, 0, 0, 0, 0, 0, 1},
    {0x2001, 0x4860, 0x4860, 0, 0, 0, 0, 0x8888},
    {0x2001, 0, 0, 0, 0, 0, 0, 0},
    {0x2001, 0, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff},
    {0x2001, 1, 0, 0, 0, 0, 0, 0},
    {0x2000, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff},
    {0x2002, 0, 0, 0, 0, 0, 0, 0},
    {0x2002, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff},
    {0x2003, 0, 0, 0, 0, 0, 0, 0},
    {0x0064, 0xff9b, 0, 0, 0, 0, 0, 0},
    {0x0064, 0xff9b, 0, 0, 0, 0, 0xffff, 0xffff},
    {0x0064, 0xff9b, 0, 0, 0, 1, 0, 0},
    {0x0064, 0xff9a, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff},
    {0, 0, 0, 0, 0, 0xffff, 0, 0},
    {0, 0, 0, 0, 0, 0xffff, 0xffff, 0xffff},
    {0, 0, 0, 0, 0, 0xfffe, 0xffff, 0xffff},
    {0, 0, 0, 0, 1, 0xffff, 0, 0},
    {0x2001, 0xdb8, 0, 0, 0, 0, 0, 1},
};

static void rnd_addr4(uint8_t a[4])
{
	uint32_t i;
	if (rnd_n(100) < 70) {
		memcpy(a, kPool4[rnd_n(sizeof(kPool4) / sizeof(kPool4[0]))], 4);
	} else {
		for (i = 0; i < 4u; i++)
			a[i] = (uint8_t)rnd_n(256);
	}
}

static void rnd_addr6(uint8_t a[16])
{
	uint32_t i;
	if (rnd_n(100) < 70) {
		const uint16_t *g = kPool6[rnd_n(sizeof(kPool6) / sizeof(kPool6[0]))];
		for (i = 0; i < 8u; i++) {
			a[2u * i] = (uint8_t)(g[i] >> 8);
			a[2u * i + 1u] = (uint8_t)(g[i] & 0xff);
		}
	} else {
		for (i = 0; i < 16u; i++)
			a[i] = (uint8_t)rnd_n(256);
	}
}

static void rnd_ipv4(struct frame *f, int tagged)
{
	uint8_t src[4], dst[4];
	uint8_t proto;
	uint8_t ihlw = 5;
	uint16_t frag = 0, total = 0;
	uint32_t payload, start;

	rnd_addr4(src);
	rnd_addr4(dst);
	switch (rnd_n(14)) {
	case 0: proto = 6; break;
	case 1: proto = 17; break;
	case 2: proto = 1; break;
	case 3: proto = 4; break;
	case 4: proto = 41; break;
	case 5: proto = 47; break;
	case 6: proto = 50; break;
	case 7: proto = 51; break;
	case 8: proto = 58; break;
	case 9: proto = 0; break;
	case 10: proto = 60; break;
	default: proto = (uint8_t)rnd_n(256); break;
	}
	if (rnd_n(8) == 0)
		ihlw = (uint8_t)rnd_n(16);
	if (rnd_n(6) == 0)
		frag = (uint16_t)rnd_n(65536);
	payload = rnd_n(40);
	if (rnd_n(8) == 0)
		total = (uint16_t)rnd_n(65536);
	f_eth(f, tagged, 0x0800);
	start = f->len;
	f_ipv4(f, src, dst, proto, ihlw, total, frag, payload, (uint8_t)rnd_n(256));
	/* sometimes a UDP header with interesting ports, for 0.0.0.0's exception */
	if (proto == 17 && payload >= 8u && rnd_n(2) == 0) {
		static const uint16_t kPorts[] = {67, 68, 53, 80, 135};
		uint32_t ihl = (uint32_t)(f->b[start] & 0x0f) * 4u;
		poke16(f, start + ihl, kPorts[rnd_n(5)]);
		poke16(f, start + ihl + 2u, kPorts[rnd_n(5)]);
	}
	if (rnd_n(16) == 0 && f->len > start)
		f->b[start] = (uint8_t)rnd_n(256); /* version and header length */
}

static void rnd_ipv6(struct frame *f, int tagged)
{
	uint8_t src[16], dst[16];
	uint8_t nh;
	uint16_t plen = 0;
	uint32_t payload, start;

	rnd_addr6(src);
	rnd_addr6(dst);
	switch (rnd_n(14)) {
	case 0: nh = 58; break;
	case 1: nh = 0; break;
	case 2: nh = 6; break;
	case 3: nh = 17; break;
	case 4: nh = 4; break;
	case 5: nh = 41; break;
	case 6: nh = 47; break;
	case 7: nh = 50; break;
	case 8: nh = 51; break;
	case 9: nh = 44; break;
	case 10: nh = 60; break;
	case 11: nh = 43; break;
	default: nh = (uint8_t)rnd_n(256); break;
	}
	payload = rnd_n(48);
	if (rnd_n(8) == 0)
		plen = (uint16_t)rnd_n(65536);
	f_eth(f, tagged, 0x86dd);
	start = f->len;
	f_ipv6(f, src, dst, nh, plen, payload, (uint8_t)rnd_n(256));
	/* sometimes a hop-by-hop header and an ICMPv6 type, for ::'s exception */
	if (payload >= 10u && rnd_n(3) == 0) {
		static const uint8_t kTypes[] = {128, 129, 130, 131, 132, 133,
						 134, 135, 136, 137, 143, 1};
		uint32_t base = start + 40u;
		f->b[start + 6u] = 0; /* next header: hop-by-hop */
		f->b[base] = 58;     /* the hbh header's next header: ICMPv6 */
		f->b[base + 1u] = 0; /* 8 bytes */
		f->b[base + 8u] = kTypes[rnd_n(12)];
	}
	if (rnd_n(16) == 0 && f->len > start)
		f->b[start] = (uint8_t)rnd_n(256); /* version */
}

static void rnd_arp(struct frame *f, int tagged)
{
	static const uint16_t kHtypes[] = {1, 1, 1, 0, 6, 0x0100};
	static const uint16_t kPtypes[] = {0x0800, 0x0800, 0x0800, 0x86dd, 0x0800};
	static const uint8_t kHlens[] = {6, 6, 6, 4, 5, 0};
	static const uint8_t kPlens[] = {4, 4, 4, 16, 0};

	f_eth(f, tagged, 0x0806);
	f_arp(f, kHtypes[rnd_n(6)], kPtypes[rnd_n(5)], kHlens[rnd_n(6)], kPlens[rnd_n(5)],
	      (uint16_t)(1u + rnd_n(2)));
}

static void rnd_eapol(struct frame *f, int tagged)
{
	f_eth(f, tagged, 0x888e);
	f_eapol(f, (uint8_t)rnd_n(3), (uint8_t)rnd_n(6), (uint16_t)rnd_n(64), rnd_n(12));
}

static void rnd_mutate(struct frame *f)
{
	uint32_t nmut, m;

	if (rnd_n(100) >= 45)
		return;
	nmut = 1u + rnd_n(2);
	for (m = 0; m < nmut; m++) {
		switch (rnd_n(6)) {
		case 0: /* cut the frame anywhere, including to nothing */
			f->len = rnd_n(f->len + 1u);
			break;
		case 1: /* the EtherType */
			if (f->len >= 14u) {
				f->b[12] = (uint8_t)rnd_n(256);
				f->b[13] = (uint8_t)rnd_n(256);
			}
			break;
		default: /* one to three random bytes anywhere */
			if (f->len) {
				uint32_t k = 1u + rnd_n(3);
				while (k--)
					f->b[rnd_n(f->len)] ^= (uint8_t)(1u + rnd_n(255));
			}
			break;
		}
	}
}

static void rnd_frame(struct frame *f)
{
	uint32_t shape = rnd_n(100);

	f_init(f);
	if (shape < 42u) {
		rnd_ipv4(f, rnd_n(4) == 0);
	} else if (shape < 62u) {
		rnd_ipv6(f, rnd_n(4) == 0);
	} else if (shape < 70u) {
		rnd_arp(f, rnd_n(4) == 0);
	} else if (shape < 76u) {
		rnd_eapol(f, rnd_n(4) == 0);
	} else if (shape < 84u) {
		/* an EtherType, honest or not, with random bytes behind it */
		static const uint16_t kEtypes[] = {0x0600, 0x05dc, 0x05dd, 0x88a8, 0x8864,
						   0x1234, 0xffff, 0x8100, 0x0800, 0x86dd};
		f_eth(f, rnd_n(4) == 0, kEtypes[rnd_n(10)]);
		f_fill(f, rnd_n(30), (uint8_t)rnd_n(256));
	} else {
		/* fully random bytes */
		uint32_t n = rnd_n(90);
		uint32_t i;
		for (i = 0; i < n; i++)
			f_put(f, (uint8_t)rnd_n(256));
	}
	f->whole = f->len;
	rnd_mutate(f);
}

/* ---- The directed scenarios ------------------------------------------------------------ */

static void test_guard_off_passes_everything(void)
{
	struct frame f;
	uint32_t i;

	/* 14 bytes of anything at all pass when the guard is off */
	f_init(&f);
	f_fill(&f, 14, 0);
	expect(&f, 0, 0, DTV_NETGUARD_PASS, "off: 14 zero bytes, out");
	expect(&f, 1, 0, DTV_NETGUARD_PASS, "off: 14 zero bytes, in");
	expect(&f, 0, 1, DTV_NETGUARD_LLC, "on: the same frame is an 802.3 length field");
	reg(&f);

	f_init(&f);
	for (i = 0; i < 60u; i++)
		f_put(&f, (uint8_t)(i * 37u + 5u));
	expect(&f, 0, 0, DTV_NETGUARD_PASS, "off: 60 odd bytes, out");
	expect(&f, 1, 0, DTV_NETGUARD_PASS, "off: 60 odd bytes, in");
	reg(&f);

	/* a well-formed tagged IPv6 frame passes too, whatever it carries */
	f_eth(&f, 1, 0x86dd);
	{
		uint8_t src[16], dst[16];
		a6(src, G6(0x2001, 0x4860, 0x4860, 0, 0, 0, 0, 0x8888));
		a6(dst, G6(0xfe80, 0, 0, 0, 0, 0, 0, 1));
		f_ipv6(&f, src, dst, 47, 0, 8, 0);
	}
	expect(&f, 0, 0, DTV_NETGUARD_PASS, "off: tagged IPv6 with a global source");
	expect(&f, 1, 0, DTV_NETGUARD_PASS, "off: tagged IPv6 with a global source, in");
	expect(&f, 0, 1, DTV_NETGUARD_REMOTE6, "on: the same frame is refused");
	reg(&f);

	/* but a frame shorter than 14 bytes is not an Ethernet frame, guard off or on */
	f_eth(&f, 0, 0x0800);
	f_ipv4(&f, A4(10, 0, 0, 1), A4(192, 168, 0, 1), 6, 5, 0, 0, 0, 0);
	for (i = 0; i < 14u; i++) {
		f.len = i;
		expect(&f, 0, 0, DTV_NETGUARD_SHORT, "off: cut below 14 bytes");
		expect(&f, 1, 0, DTV_NETGUARD_SHORT, "off: cut below 14 bytes, in");
		expect(&f, 0, 1, DTV_NETGUARD_SHORT, "on: cut below 14 bytes");
	}
	f.len = 34;
	reg(&f);
}

static void test_too_short_is_refused(void)
{
	struct frame f;
	uint32_t off;
	uint32_t cut;

	off = f_eth(&f, 0, 0x0800);
	f_ipv4(&f, A4(10, 0, 0, 1), A4(192, 168, 0, 1), 6, 5, 0, 0, 0, 0);
	for (cut = 0; cut < off + 20u; cut++) {
		f.len = cut;
		expect(&f, 0, 1, DTV_NETGUARD_SHORT, "untagged IPv4 cut inside the header");
	}
	f.len = off + 20u;
	reg(&f);

	off = f_eth(&f, 1, 0x0800);
	f_ipv4(&f, A4(10, 0, 0, 1), A4(192, 168, 0, 1), 6, 5, 0, 0, 0, 0);
	for (cut = 14; cut < 18u; cut++) {
		f.len = cut;
		expect(&f, 0, 1, DTV_NETGUARD_SHORT, "tagged frame cut inside the tag");
		expect(&f, 1, 1, DTV_NETGUARD_SHORT, "tagged frame cut inside the tag, in");
	}
	f.len = off + 20u;
	reg(&f);
}

static void test_8023_and_llc_are_refused(void)
{
	static const uint16_t kLengths[] = {0x0000, 0x0026, 0x05dc, 0x05dd, 0x05ff};
	struct frame f;
	uint32_t i;

	for (i = 0; i < sizeof(kLengths) / sizeof(kLengths[0]); i++) {
		f_eth(&f, 0, kLengths[i]);
		f_fill(&f, 46, 0);
		expect(&f, 0, 1, DTV_NETGUARD_LLC, "802.3 length field, out");
		expect(&f, 1, 1, DTV_NETGUARD_LLC, "802.3 length field, in");
		reg(&f);

		f_eth(&f, 1, kLengths[i]); /* the same value inside one tag */
		f_fill(&f, 46, 0);
		expect(&f, 0, 1, DTV_NETGUARD_LLC, "802.3 length field inside a tag");
		reg(&f);
	}

	f_eth(&f, 0, 0x0600); /* the first real EtherType is not a length field */
	f_fill(&f, 46, 0);
	expect(&f, 0, 1, DTV_NETGUARD_ETHERTYPE, "0x0600 is an EtherType, not LLC");
	reg(&f);
}

static void test_one_8021q_tag_allowed(void)
{
	struct frame f;

	check_remote4(A4(192, 168, 1, 7), 1, DTV_NETGUARD_PASS, "tagged IPv4, local remote");
	check_remote6(G6(0xfe80, 0, 0, 0, 0, 0, 0, 2), 1, DTV_NETGUARD_PASS,
		      "tagged IPv6, link-local remote");

	f_eth(&f, 1, 0x0806);
	f_arp(&f, 1, 0x0800, 6, 4, 1);
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "tagged ARP");
	expect(&f, 1, 1, DTV_NETGUARD_PASS, "tagged ARP, in");
	reg(&f);

	f_eth(&f, 1, 0x888e);
	f_eapol(&f, 1, 0, 0, 0);
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "tagged EAPOL");
	reg(&f);

	/* a second tag is refused */
	f_eth(&f, 1, 0x8100);
	f_fill(&f, 10, 0);
	expect(&f, 0, 1, DTV_NETGUARD_TAG2, "a second 802.1Q tag, out");
	expect(&f, 1, 1, DTV_NETGUARD_TAG2, "a second 802.1Q tag, in");
	reg(&f);

	f_eth(&f, 1, 0x8100);
	f.len = 16; /* cut inside the tag: the inner EtherType is not there */
	expect(&f, 0, 1, DTV_NETGUARD_SHORT, "double tag cut at 16 bytes");
	reg(&f);

	/* 802.1ad's 0x88a8 is not the 802.1Q tag the guard allows */
	f_eth(&f, 0, 0x88a8);
	f_fill(&f, 10, 0);
	expect(&f, 0, 1, DTV_NETGUARD_ETHERTYPE, "0x88a8 is not a 802.1Q tag");
	reg(&f);
}

static void test_eapol_passes_when_whole(void)
{
	struct frame f;

	f_eth(&f, 0, 0x888e);
	f_eapol(&f, 1, 0, 0, 0); /* the 4-byte header, nothing behind it */
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "EAPOL header whole, out");
	expect(&f, 1, 1, DTV_NETGUARD_PASS, "EAPOL header whole, in");
	reg(&f);

	f_eth(&f, 0, 0x888e);
	f_eapol(&f, 1, 0, 0, 0);
	f.len = 17;
	expect(&f, 0, 1, DTV_NETGUARD_SHORT, "EAPOL cut at 17 bytes");
	reg(&f);

	f_eth(&f, 0, 0x888e);
	f_eapol(&f, 2, 3, 5, 5); /* a body behind the header */
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "EAPOL with a body");
	reg(&f);

	f_eth(&f, 0, 0x888e);
	f_eapol(&f, 1, 0, 0xffff, 0); /* the body length is not read */
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "EAPOL body length unread");
	reg(&f);

	f_eth(&f, 1, 0x888e);
	f_eapol(&f, 1, 0, 0, 0);
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "tagged EAPOL whole");
	reg(&f);

	f_eth(&f, 1, 0x888e);
	f_eapol(&f, 1, 0, 0, 0);
	f.len = 21;
	expect(&f, 0, 1, DTV_NETGUARD_SHORT, "tagged EAPOL cut at 21 bytes");
	reg(&f);
}

static void test_arp_passes_when_whole(void)
{
	struct frame f;
	uint32_t off;

	off = f_eth(&f, 0, 0x0806);
	f_arp(&f, 1, 0x0800, 6, 4, 1); /* a request */
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "ARP request, out");
	expect(&f, 1, 1, DTV_NETGUARD_PASS, "ARP request, in");
	reg(&f);

	f_eth(&f, 0, 0x0806);
	f_arp(&f, 1, 0x0800, 6, 4, 2); /* a reply */
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "ARP reply");
	reg(&f);

	f_eth(&f, 1, 0x0806);
	f_arp(&f, 1, 0x0800, 6, 4, 1);
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "tagged ARP request");
	reg(&f);

	/* the addresses inside ARP are not judged */
	f_eth(&f, 0, 0x0806);
	f_arp(&f, 1, 0x0800, 6, 4, 2);
	poke32(&f, off + 14u, 0x08080808u); /* the sender's protocol address: 8.8.8.8 */
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "ARP carrying 8.8.8.8 inside");
	reg(&f);

	/* cut before the whole packet */
	f_eth(&f, 0, 0x0806);
	f_arp(&f, 1, 0x0800, 6, 4, 1);
	f.len = off + 27u;
	expect(&f, 0, 1, DTV_NETGUARD_SHORT, "ARP cut at 27 bytes of packet");
	reg(&f);

	f_eth(&f, 0, 0x0806);
	f_arp(&f, 1, 0x0800, 6, 4, 1);
	f.len = off + 8u; /* the fields are there, the addresses are not */
	expect(&f, 0, 1, DTV_NETGUARD_SHORT, "ARP cut after the fixed fields");
	reg(&f);

	f_eth(&f, 0, 0x0806);
	f_arp(&f, 1, 0x0800, 6, 4, 1);
	f.len = off + 7u;
	expect(&f, 0, 1, DTV_NETGUARD_SHORT, "ARP cut inside the fixed fields");
	reg(&f);

	/* not Ethernet/IPv4, or the lengths wrong */
	f_eth(&f, 0, 0x0806);
	f_arp(&f, 0, 0x0800, 6, 4, 1);
	expect(&f, 0, 1, DTV_NETGUARD_ARP, "ARP htype 0");
	reg(&f);

	f_eth(&f, 0, 0x0806);
	f_arp(&f, 6, 0x0800, 6, 4, 1);
	expect(&f, 0, 1, DTV_NETGUARD_ARP, "ARP htype 6");
	reg(&f);

	f_eth(&f, 0, 0x0806);
	f_arp(&f, 1, 0x86dd, 6, 4, 1);
	expect(&f, 0, 1, DTV_NETGUARD_ARP, "ARP ptype IPv6");
	reg(&f);

	f_eth(&f, 0, 0x0806);
	f_arp(&f, 1, 0x0800, 5, 4, 1);
	expect(&f, 0, 1, DTV_NETGUARD_ARP, "ARP hlen 5");
	reg(&f);

	f_eth(&f, 0, 0x0806);
	f_arp(&f, 1, 0x0800, 0, 4, 1);
	expect(&f, 0, 1, DTV_NETGUARD_ARP, "ARP hlen 0");
	reg(&f);

	f_eth(&f, 0, 0x0806);
	f_arp(&f, 1, 0x0800, 6, 16, 1);
	expect(&f, 0, 1, DTV_NETGUARD_ARP, "ARP plen 16");
	reg(&f);

	f_eth(&f, 0, 0x0806);
	f_arp(&f, 1, 0x0800, 6, 0, 1);
	expect(&f, 0, 1, DTV_NETGUARD_ARP, "ARP plen 0");
	reg(&f);
}

static void test_ipv4_private_and_link_local_prefixes(void)
{
	/* the first and last address of each prefix pass; the address just outside
	 * on both sides is refused */
	check_remote4(A4(10, 0, 0, 0), 0, DTV_NETGUARD_PASS, "10/8 first");
	check_remote4(A4(10, 255, 255, 255), 0, DTV_NETGUARD_PASS, "10/8 last");
	check_remote4(A4(9, 255, 255, 255), 0, DTV_NETGUARD_REMOTE4, "10/8 just below");
	check_remote4(A4(11, 0, 0, 0), 0, DTV_NETGUARD_REMOTE4, "10/8 just above");
	check_remote4(A4(10, 1, 2, 3), 1, DTV_NETGUARD_PASS, "10/8 inside, tagged");

	check_remote4(A4(172, 16, 0, 0), 0, DTV_NETGUARD_PASS, "172.16/12 first");
	check_remote4(A4(172, 31, 255, 255), 0, DTV_NETGUARD_PASS, "172.16/12 last");
	check_remote4(A4(172, 15, 255, 255), 0, DTV_NETGUARD_REMOTE4, "172.16/12 just below");
	check_remote4(A4(172, 32, 0, 0), 0, DTV_NETGUARD_REMOTE4, "172.16/12 just above");

	check_remote4(A4(192, 168, 0, 0), 0, DTV_NETGUARD_PASS, "192.168/16 first");
	check_remote4(A4(192, 168, 255, 255), 0, DTV_NETGUARD_PASS, "192.168/16 last");
	check_remote4(A4(192, 167, 255, 255), 0, DTV_NETGUARD_REMOTE4, "192.168/16 just below");
	check_remote4(A4(192, 169, 0, 0), 0, DTV_NETGUARD_REMOTE4, "192.168/16 just above");

	check_remote4(A4(169, 254, 0, 0), 0, DTV_NETGUARD_PASS, "169.254/16 first");
	check_remote4(A4(169, 254, 255, 255), 0, DTV_NETGUARD_PASS, "169.254/16 last");
	check_remote4(A4(169, 253, 255, 255), 0, DTV_NETGUARD_REMOTE4, "169.254/16 just below");
	check_remote4(A4(169, 255, 0, 0), 0, DTV_NETGUARD_REMOTE4, "169.254/16 just above");
}

static void test_ipv4_multicast_and_broadcast(void)
{
	check_remote4(A4(224, 0, 0, 0), 0, DTV_NETGUARD_PASS, "224.0.0/24 first");
	check_remote4(A4(224, 0, 0, 255), 0, DTV_NETGUARD_PASS, "224.0.0/24 last");
	check_remote4(A4(223, 255, 255, 255), 0, DTV_NETGUARD_REMOTE4, "224.0.0/24 just below");
	check_remote4(A4(224, 0, 1, 0), 0, DTV_NETGUARD_REMOTE4, "224.0.1/24 just above");
	check_remote4(A4(224, 0, 1, 1), 0, DTV_NETGUARD_REMOTE4, "224.0.1/24 inside");

	check_remote4(A4(239, 0, 0, 0), 0, DTV_NETGUARD_PASS, "239/8 first");
	check_remote4(A4(239, 255, 255, 255), 0, DTV_NETGUARD_PASS, "239/8 last");
	check_remote4(A4(238, 255, 255, 255), 0, DTV_NETGUARD_REMOTE4, "239/8 just below");
	check_remote4(A4(240, 0, 0, 0), 0, DTV_NETGUARD_REMOTE4, "239/8 just above");
	check_remote4(A4(225, 0, 0, 1), 0, DTV_NETGUARD_REMOTE4, "225/8 multicast refused");

	check_remote4(A4(255, 255, 255, 255), 0, DTV_NETGUARD_PASS, "limited broadcast");
	check_remote4(A4(255, 255, 255, 254), 0, DTV_NETGUARD_REMOTE4, "just below broadcast");
	check_remote4(A4(255, 255, 255, 255), 1, DTV_NETGUARD_PASS, "limited broadcast, tagged");
}

static void test_ipv4_loopback_shared_and_global_refused(void)
{
	check_remote4(A4(127, 0, 0, 0), 0, DTV_NETGUARD_REMOTE4, "127/8 first");
	check_remote4(A4(127, 0, 0, 1), 0, DTV_NETGUARD_REMOTE4, "127.0.0.1");
	check_remote4(A4(127, 255, 255, 255), 0, DTV_NETGUARD_REMOTE4, "127/8 last");
	check_remote4(A4(126, 255, 255, 255), 0, DTV_NETGUARD_REMOTE4, "127/8 just below");
	check_remote4(A4(128, 0, 0, 0), 0, DTV_NETGUARD_REMOTE4, "127/8 just above");

	check_remote4(A4(100, 64, 0, 0), 0, DTV_NETGUARD_REMOTE4, "100.64/10 first");
	check_remote4(A4(100, 127, 255, 255), 0, DTV_NETGUARD_REMOTE4, "100.64/10 last");
	check_remote4(A4(100, 63, 255, 255), 0, DTV_NETGUARD_REMOTE4, "100.64/10 just below");
	check_remote4(A4(100, 128, 0, 0), 0, DTV_NETGUARD_REMOTE4, "100.64/10 just above");

	check_remote4(A4(8, 8, 8, 8), 0, DTV_NETGUARD_REMOTE4, "global unicast");
	check_remote4(A4(192, 0, 2, 1), 0, DTV_NETGUARD_REMOTE4, "documentation prefix");
	check_remote4(A4(198, 51, 100, 7), 1, DTV_NETGUARD_REMOTE4, "documentation prefix, tagged");
	check_remote4(A4(0, 0, 0, 1), 0, DTV_NETGUARD_REMOTE4, "0.0.0.1 is not DHCP");
	check_remote4(A4(0, 255, 255, 255), 0, DTV_NETGUARD_REMOTE4, "0/8 last");
}

static void test_ipv4_unspecified_is_dhcp_only(void)
{
	check_unspecified4(17, 68, 67, 0, 0, 0, DTV_NETGUARD_PASS, "DHCP discover 68->67");
	check_unspecified4(17, 67, 68, 0, 0, 0, DTV_NETGUARD_PASS, "DHCP offer 67->68");
	check_unspecified4(17, 68, 67, 0, 0, 1, DTV_NETGUARD_PASS, "DHCP tagged");
	check_unspecified4(17, 68, 67, 0x2000, 0, 0, DTV_NETGUARD_PASS,
			   "DHCP first fragment, MF set");
	check_unspecified4(17, 53, 67, 0, 0, 0, DTV_NETGUARD_REMOTE4, "UDP but not DHCP ports");
	check_unspecified4(17, 68, 67, 0x0001, 0, 0, DTV_NETGUARD_REMOTE4,
			   "DHCP ports in a later fragment");
	check_unspecified4(17, 68, 67, 0, 24, 0, DTV_NETGUARD_REMOTE4,
			   "UDP header cut inside the packet");
	check_unspecified4(6, 0, 0, 0, 0, 0, DTV_NETGUARD_REMOTE4, "TCP to 0.0.0.0");
	check_unspecified4(1, 0, 0, 0, 0, 0, DTV_NETGUARD_REMOTE4, "ICMP to 0.0.0.0");
	check_unspecified4(47, 0, 0, 0, 0, 0, DTV_NETGUARD_REMOTE4,
			   "GRE to 0.0.0.0: the address is judged first");
}

static void test_ipv4_header_checked_against_the_frame(void)
{
	struct frame f;
	uint32_t off, start;

	off = f_eth(&f, 0, 0x0800);
	start = f.len;
	f_ipv4(&f, A4(10, 0, 0, 1), A4(192, 168, 0, 1), 6, 5, 0, 0, 0, 0);
	poke8(&f, start, 0x65); /* version 6 in an IPv4 frame */
	expect(&f, 0, 1, DTV_NETGUARD_IP4, "IPv4 version 6");
	reg(&f);

	f_eth(&f, 0, 0x0800);
	start = f.len;
	f_ipv4(&f, A4(10, 0, 0, 1), A4(192, 168, 0, 1), 6, 5, 0, 0, 0, 0);
	poke8(&f, start, 0x05); /* version 0 */
	expect(&f, 0, 1, DTV_NETGUARD_IP4, "IPv4 version 0");
	reg(&f);

	f_eth(&f, 0, 0x0800);
	start = f.len;
	f_ipv4(&f, A4(10, 0, 0, 1), A4(192, 168, 0, 1), 6, 5, 0, 0, 0, 0);
	poke8(&f, start, 0x44); /* header length 4 words: below the minimum */
	expect(&f, 0, 1, DTV_NETGUARD_IP4, "IPv4 header length 4");
	reg(&f);

	f_eth(&f, 0, 0x0800);
	start = f.len;
	f_ipv4(&f, A4(10, 0, 0, 1), A4(192, 168, 0, 1), 6, 5, 0, 0, 0, 0);
	poke8(&f, start, 0x40); /* header length 0 */
	expect(&f, 0, 1, DTV_NETGUARD_IP4, "IPv4 header length 0");
	reg(&f);

	/* options: 15 words, all present — the remote still decides */
	off = f_eth(&f, 0, 0x0800);
	f_ipv4(&f, A4(10, 0, 0, 1), A4(192, 168, 0, 1), 6, 15, 0, 0, 0, 0);
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "IPv4 with 40 bytes of options");
	reg(&f);
	f.len = off + 59u; /* one byte short of the options */
	expect(&f, 0, 1, DTV_NETGUARD_SHORT, "IPv4 options cut at 59");
	reg(&f);
	f.len = off + 20u; /* the fixed header only */
	expect(&f, 0, 1, DTV_NETGUARD_SHORT, "IPv4 options cut at 20");
	reg(&f);

	/* the total length against the header and the frame */
	f_eth(&f, 0, 0x0800);
	f_ipv4(&f, A4(10, 0, 0, 1), A4(192, 168, 0, 1), 6, 5, 16, 0, 0, 0);
	expect(&f, 0, 1, DTV_NETGUARD_IP4, "total length below the header length");
	reg(&f);

	f_eth(&f, 0, 0x0800);
	f_ipv4(&f, A4(10, 0, 0, 1), A4(192, 168, 0, 1), 6, 5, 100, 0, 20, 0);
	expect(&f, 0, 1, DTV_NETGUARD_SHORT, "total length beyond the frame");
	reg(&f);

	f_eth(&f, 0, 0x0800);
	f_ipv4(&f, A4(10, 0, 0, 1), A4(192, 168, 0, 1), 6, 5, 20, 0, 20, 0);
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "padding past the total length");
	reg(&f);

	f_eth(&f, 0, 0x0800);
	f_ipv4(&f, A4(10, 0, 0, 1), A4(192, 168, 0, 1), 6, 5, 0, 0, 0, 0);
	f.len = off + 19u;
	expect(&f, 0, 1, DTV_NETGUARD_SHORT, "cut inside the fixed header");
	reg(&f);
}

static void test_ipv4_options_and_icmp_inner_ignored(void)
{
	struct frame f;
	uint32_t start;

	/* options that look like addresses change nothing */
	f_eth(&f, 0, 0x0800);
	start = f.len;
	f_ipv4(&f, A4(10, 0, 0, 1), A4(192, 168, 0, 1), 6, 8, 0, 0, 0, 0);
	poke32(&f, start + 20u, 0x08080808u);
	poke32(&f, start + 24u, 0x08080808u);
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "IPv4 options carrying 8.8.8.8");
	reg(&f);

	/* an ICMP error: the addresses inside it are not read */
	f_eth(&f, 0, 0x0800);
	start = f.len;
	f_ipv4(&f, A4(10, 0, 0, 1), A4(192, 168, 0, 1), 1, 5, 0, 0, 28, 0);
	poke8(&f, start + 20u, 3);          /* destination unreachable */
	poke32(&f, start + 20u + 8u + 12u, 0x08080808u); /* the inner header's source */
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "ICMP error with 8.8.8.8 inside, local outer");
	reg(&f);

	f_eth(&f, 0, 0x0800);
	start = f.len;
	f_ipv4(&f, A4(8, 8, 8, 8), A4(192, 168, 0, 1), 1, 5, 0, 0, 28, 0);
	poke8(&f, start + 20u, 3);
	poke32(&f, start + 20u + 8u + 12u, 0xc0a80001u); /* the inner header's source */
	expect(&f, 0, 1, DTV_NETGUARD_REMOTE4, "ICMP error with a local address inside");
	reg(&f);
}

static void test_ipv4_fragments_judged_by_addresses(void)
{
	struct frame f;
	uint8_t local[4] = {192, 168, 0, 1};

	f_eth(&f, 0, 0x0800);
	f_ipv4(&f, A4(10, 0, 0, 1), local, 6, 5, 0, 0x2000, 0, 0); /* MF, offset 0 */
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "first fragment, MF set");
	reg(&f);

	f_eth(&f, 0, 0x0800);
	f_ipv4(&f, A4(10, 0, 0, 1), local, 6, 5, 0, 0x0001, 0, 0); /* offset 1 */
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "later fragment, local remote");
	reg(&f);

	f_eth(&f, 0, 0x0800);
	f_ipv4(&f, A4(10, 0, 0, 1), local, 6, 5, 0, 0x3fff, 0, 0); /* the last offset */
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "last fragment, local remote");
	reg(&f);

	f_eth(&f, 0, 0x0800);
	f_ipv4(&f, A4(10, 0, 0, 1), local, 6, 5, 0, 0x4000, 0, 0); /* DF: not a fragment */
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "don't fragment");
	reg(&f);

	f_eth(&f, 0, 0x0800);
	f_ipv4(&f, A4(8, 8, 8, 8), local, 6, 5, 0, 0x0001, 0, 0);
	expect(&f, 0, 1, DTV_NETGUARD_REMOTE4, "later fragment, global remote");
	reg(&f);

	f_eth(&f, 0, 0x0800);
	f_ipv4(&f, A4(10, 0, 0, 1), local, 47, 5, 0, 0x0001, 0, 0);
	expect(&f, 0, 1, DTV_NETGUARD_TUNNEL, "later fragment carrying GRE");
	reg(&f);
}

static void test_ipv4_tunnels_refused(void)
{
	static const uint8_t kTunnels[] = {4, 41, 47, 50, 51};
	uint32_t i;

	for (i = 0; i < sizeof(kTunnels) / sizeof(kTunnels[0]); i++)
		check_remote4p(kTunnels[i], A4(192, 168, 1, 7), 0, DTV_NETGUARD_TUNNEL,
			       DTV_NETGUARD_TUNNEL, "tunnel protocol to a local address");
	check_remote4p(47, A4(10, 0, 0, 1), 1, DTV_NETGUARD_TUNNEL, DTV_NETGUARD_TUNNEL,
		       "GRE to a local address, tagged");

	/* the address is judged first: a tunnel to a foreign address is refused for it */
	check_remote4p(41, A4(8, 8, 8, 8), 0, DTV_NETGUARD_REMOTE4, DTV_NETGUARD_TUNNEL,
		       "6in4 to a global address");
	check_remote4p(47, A4(0, 0, 0, 0), 0, DTV_NETGUARD_REMOTE4, DTV_NETGUARD_TUNNEL,
		       "GRE to 0.0.0.0");

	/* the protocols that are not tunnels pass to a local address */
	check_remote4p(0, A4(192, 168, 1, 7), 0, DTV_NETGUARD_PASS, DTV_NETGUARD_PASS,
		       "protocol 0 to a local address");
	check_remote4p(6, A4(192, 168, 1, 7), 0, DTV_NETGUARD_PASS, DTV_NETGUARD_PASS,
		       "TCP to a local address");
	check_remote4p(17, A4(192, 168, 1, 7), 0, DTV_NETGUARD_PASS, DTV_NETGUARD_PASS,
		       "UDP to a local address");
	check_remote4p(58, A4(192, 168, 1, 7), 0, DTV_NETGUARD_PASS, DTV_NETGUARD_PASS,
		       "protocol 58 to a local address");
	check_remote4p(60, A4(192, 168, 1, 7), 0, DTV_NETGUARD_PASS, DTV_NETGUARD_PASS,
		       "protocol 60 to a local address");
	check_remote4p(51, A4(224, 0, 0, 1), 0, DTV_NETGUARD_TUNNEL, DTV_NETGUARD_TUNNEL,
		       "IPsec to local multicast");
}

static void test_ipv6_local_prefixes(void)
{
	check_remote6(G6(0xfe80, 0, 0, 0, 0, 0, 0, 0), 0, DTV_NETGUARD_PASS, "fe80::/10 first");
	check_remote6(G6(0xfe80, 0, 0, 0, 0, 0, 0, 1), 0, DTV_NETGUARD_PASS, "fe80::1");
	check_remote6(G6(0xfebf, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff),
		      0, DTV_NETGUARD_PASS, "fe80::/10 last");
	check_remote6(G6(0xfe7f, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff),
		      0, DTV_NETGUARD_REMOTE6, "fe80::/10 just below");
	check_remote6(G6(0xfec0, 0, 0, 0, 0, 0, 0, 1), 0, DTV_NETGUARD_REMOTE6,
		      "fe80::/10 just above (fec0:: site-local)");
	check_remote6(G6(0xfe90, 0, 0, 0, 0, 0, 0, 5), 1, DTV_NETGUARD_PASS,
		      "fe80::/10 inside, tagged");

	check_remote6(G6(0xfc00, 0, 0, 0, 0, 0, 0, 0), 0, DTV_NETGUARD_PASS, "fc00::/7 first");
	check_remote6(G6(0xfd00, 0, 0, 0, 0, 0, 0, 1), 0, DTV_NETGUARD_PASS, "fd00::1 ULA");
	check_remote6(G6(0xfdff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff),
		      0, DTV_NETGUARD_PASS, "fc00::/7 last");
	check_remote6(G6(0xfbff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff),
		      0, DTV_NETGUARD_REMOTE6, "fc00::/7 just below");
	check_remote6(G6(0xfe00, 0, 0, 0, 0, 0, 0, 0), 0, DTV_NETGUARD_REMOTE6,
		      "fc00::/7 just above");

	check_remote6(G6(0xff01, 0, 0, 0, 0, 0, 0, 0), 0, DTV_NETGUARD_PASS, "ff01::/16 first");
	check_remote6(G6(0xff01, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff),
		      0, DTV_NETGUARD_PASS, "ff01::/16 last");
	check_remote6(G6(0xff00, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff),
		      0, DTV_NETGUARD_REMOTE6, "ff01::/16 just below");
	/* just above ff01::/16 is ff02::, which passes as its own prefix */
	check_remote6(G6(0xff02, 0, 0, 0, 0, 0, 0, 0), 0, DTV_NETGUARD_PASS,
		      "ff01::/16 just above is ff02::/16");

	check_remote6(G6(0xff02, 0, 0, 0, 0, 0, 0, 1), 0, DTV_NETGUARD_PASS, "ff02::1");
	check_remote6(G6(0xff02, 0, 0, 0, 0, 1, 0xff00, 1), 0, DTV_NETGUARD_PASS,
		      "ff02::1:ff00:1 solicited-node");
	check_remote6(G6(0xff02, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff),
		      0, DTV_NETGUARD_PASS, "ff02::/16 last");
	check_remote6(G6(0xff03, 0, 0, 0, 0, 0, 0, 0), 0, DTV_NETGUARD_REMOTE6,
		      "ff02::/16 just above");

	check_remote6(G6(0xff05, 0, 0, 0, 0, 0, 0, 0), 0, DTV_NETGUARD_PASS, "ff05::/16 first");
	check_remote6(G6(0xff05, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff),
		      0, DTV_NETGUARD_PASS, "ff05::/16 last");
	check_remote6(G6(0xff04, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff),
		      0, DTV_NETGUARD_REMOTE6, "ff05::/16 just below");
	check_remote6(G6(0xff06, 0, 0, 0, 0, 0, 0, 0), 0, DTV_NETGUARD_REMOTE6,
		      "ff05::/16 just above");

	check_remote6(G6(0xff08, 0, 0, 0, 0, 0, 0, 0), 0, DTV_NETGUARD_REMOTE6,
		      "ff08:: organization-local refused");
	check_remote6(G6(0xff0e, 0, 0, 0, 0, 0, 0, 0), 0, DTV_NETGUARD_REMOTE6,
		      "ff0e:: global multicast refused");
}

static void test_ipv6_global_and_mapped_refused(void)
{
	check_remote6(G6(0, 0, 0, 0, 0, 0, 0, 1), 0, DTV_NETGUARD_REMOTE6, "::1 loopback");
	check_remote6(G6(0x2001, 0x4860, 0x4860, 0, 0, 0, 0, 0x8888), 0, DTV_NETGUARD_REMOTE6,
		      "global unicast");
	check_remote6(G6(0x2001, 0xdb8, 0, 0, 0, 0, 0, 1), 0, DTV_NETGUARD_REMOTE6,
		      "documentation prefix");

	/* 6to4, 2002::/16 */
	check_remote6(G6(0x2002, 0, 0, 0, 0, 0, 0, 0), 0, DTV_NETGUARD_REMOTE6, "6to4 first");
	check_remote6(G6(0x2002, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff),
		      0, DTV_NETGUARD_REMOTE6, "6to4 last");
	check_remote6(G6(0x2001, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff),
		      0, DTV_NETGUARD_REMOTE6, "6to4 just below");
	check_remote6(G6(0x2003, 0, 0, 0, 0, 0, 0, 0), 0, DTV_NETGUARD_REMOTE6,
		      "6to4 just above");

	/* Teredo, 2001::/32 */
	check_remote6(G6(0x2001, 0, 0, 0, 0, 0, 0, 0), 0, DTV_NETGUARD_REMOTE6, "Teredo first");
	check_remote6(G6(0x2001, 0, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff),
		      0, DTV_NETGUARD_REMOTE6, "Teredo last");
	check_remote6(G6(0x2000, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff),
		      0, DTV_NETGUARD_REMOTE6, "Teredo just below");
	check_remote6(G6(0x2001, 1, 0, 0, 0, 0, 0, 0), 0, DTV_NETGUARD_REMOTE6,
		      "Teredo just above");

	/* IPv4-mapped, ::ffff:0:0/96 */
	check_remote6(G6(0, 0, 0, 0, 0, 0xffff, 0, 0), 0, DTV_NETGUARD_REMOTE6,
		      "::ffff:0:0 first");
	check_remote6(G6(0, 0, 0, 0, 0, 0xffff, 0xffff, 0xffff), 0, DTV_NETGUARD_REMOTE6,
		      "::ffff:0:0/96 last");
	check_remote6(G6(0, 0, 0, 0, 0, 0xfffe, 0xffff, 0xffff), 0, DTV_NETGUARD_REMOTE6,
		      "::ffff:0:0/96 just below");
	check_remote6(G6(0, 0, 0, 0, 1, 0xffff, 0, 0), 0, DTV_NETGUARD_REMOTE6,
		      "::ffff:0:0/96 just above");
	check_remote6(G6(0, 0, 0, 0, 0, 0xffff, 0x0808, 0x0808), 0, DTV_NETGUARD_REMOTE6,
		      "::ffff:8.8.8.8");

	/* NAT64, 64:ff9b::/96 */
	check_remote6(G6(0x0064, 0xff9b, 0, 0, 0, 0, 0, 0), 0, DTV_NETGUARD_REMOTE6,
		      "64:ff9b:: first");
	check_remote6(G6(0x0064, 0xff9b, 0, 0, 0, 0, 0xffff, 0xffff), 0, DTV_NETGUARD_REMOTE6,
		      "64:ff9b::/96 last");
	check_remote6(G6(0x0064, 0xff9a, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff),
		      0, DTV_NETGUARD_REMOTE6, "64:ff9b::/96 just below");
	check_remote6(G6(0x0064, 0xff9b, 0, 0, 0, 1, 0, 0), 0, DTV_NETGUARD_REMOTE6,
		      "64:ff9b::/96 just above");

	check_remote6(G6(0x2001, 0x4860, 0x4860, 0, 0, 0, 0, 0x8888), 1,
		      DTV_NETGUARD_REMOTE6, "global unicast, tagged");
}

static void test_ipv6_unspecified_is_nd_and_mld_only(void)
{
	uint8_t icmp6[8];
	uint8_t mld[16] = {58, 0, 5, 2, 0, 0, 0, 0, 130, 0, 0, 0, 0, 0, 0, 0};
	uint8_t mldv2[16] = {58, 0, 5, 2, 0, 0, 0, 0, 143, 0, 0, 0, 0, 0, 0, 0};
	uint8_t two_hbh[24] = {0, 0, 5, 2, 0, 0, 0, 0, 58, 0, 5, 2, 0, 0, 0, 0,
			       136, 0, 0, 0, 0, 0, 0, 0};
	uint8_t cut_hbh[4] = {58, 0, 5, 2};
	uint8_t hbh_gre[16] = {47, 0, 5, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
	uint32_t t;

	/* neighbour discovery: router solicitation to redirect's neighbour */
	for (t = 130; t <= 136u; t++) {
		icmp6[0] = (uint8_t)t;
		icmp6[1] = 0;
		icmp6[2] = 0;
		icmp6[3] = 0;
		icmp6[4] = 0;
		icmp6[5] = 0;
		icmp6[6] = 0;
		icmp6[7] = 0;
		check_nd6(58, icmp6, 8, 0, 0, DTV_NETGUARD_PASS, "ICMPv6 130..136 to ::");
	}
	icmp6[0] = 143;
	check_nd6(58, icmp6, 8, 0, 0, DTV_NETGUARD_PASS, "MLDv2 report 143 to ::");
	icmp6[0] = 143;
	check_nd6(58, icmp6, 8, 0, 1, DTV_NETGUARD_PASS, "MLDv2 report 143 to ::, tagged");

	/* the types just outside the list */
	icmp6[0] = 129;
	check_nd6(58, icmp6, 8, 0, 0, DTV_NETGUARD_REMOTE6, "echo reply 129 to ::");
	icmp6[0] = 137;
	check_nd6(58, icmp6, 8, 0, 0, DTV_NETGUARD_REMOTE6, "redirect 137 to ::");
	icmp6[0] = 128;
	check_nd6(58, icmp6, 8, 0, 0, DTV_NETGUARD_REMOTE6, "echo request 128 to ::");
	icmp6[0] = 142;
	check_nd6(58, icmp6, 8, 0, 0, DTV_NETGUARD_REMOTE6, "type 142 to ::");
	icmp6[0] = 144;
	check_nd6(58, icmp6, 8, 0, 0, DTV_NETGUARD_REMOTE6, "type 144 to ::");

	/* not ICMPv6 at all */
	check_nd6(6, icmp6, 8, 0, 0, DTV_NETGUARD_REMOTE6, "TCP to ::");
	check_nd6(17, icmp6, 8, 0, 0, DTV_NETGUARD_REMOTE6, "UDP to ::");

	/* MLD rides a hop-by-hop header (the router alert option) */
	check_nd6(0, mld, 16, 0, 0, DTV_NETGUARD_PASS, "MLD query behind a hbh header");
	check_nd6(0, mldv2, 16, 0, 0, DTV_NETGUARD_PASS, "MLDv2 report behind a hbh header");
	check_nd6(0, two_hbh, 24, 0, 0, DTV_NETGUARD_PASS, "ND behind two hbh headers");

	/* a chain cut inside the packet, or leading elsewhere, is not ND/MLD */
	check_nd6(0, cut_hbh, 4, 0, 0, DTV_NETGUARD_REMOTE6, "hbh header cut inside the packet");
	check_nd6(0, mld, 16, 4, 0, DTV_NETGUARD_REMOTE6, "hbh header beyond the payload length");
	check_nd6(0, hbh_gre, 16, 0, 0, DTV_NETGUARD_REMOTE6, "hbh header leading to GRE");
	check_nd6(58, NULL, 0, 0, 0, DTV_NETGUARD_REMOTE6, "ICMPv6 type beyond the packet");
}

static void test_ipv6_header_checked_against_the_frame(void)
{
	struct frame f;
	uint32_t off, start;
	uint8_t src[16], dst[16];

	a6(src, G6(0xfe80, 0, 0, 0, 0, 0, 0, 1));
	a6(dst, G6(0xfe80, 0, 0, 0, 0, 0, 0, 2));

	off = f_eth(&f, 0, 0x86dd);
	start = f.len;
	f_ipv6(&f, src, dst, 59, 0, 0, 0);
	poke8(&f, start, 0x40); /* version 4 in an IPv6 frame */
	expect(&f, 0, 1, DTV_NETGUARD_IP6, "IPv6 version 4");
	reg(&f);

	f_eth(&f, 0, 0x86dd);
	f_ipv6(&f, src, dst, 59, 0, 0, 0);
	f.len = off + 39u;
	expect(&f, 0, 1, DTV_NETGUARD_SHORT, "IPv6 cut at 39 bytes");
	reg(&f);

	f_eth(&f, 0, 0x86dd);
	f_ipv6(&f, src, dst, 59, 100, 8, 0); /* the payload length beyond the frame */
	expect(&f, 0, 1, DTV_NETGUARD_SHORT, "IPv6 payload length beyond the frame");
	reg(&f);

	f_eth(&f, 0, 0x86dd);
	f_ipv6(&f, src, dst, 59, 0, 8, 0); /* honest */
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "IPv6 payload length honest");
	reg(&f);

	/* a payload length of 0: the bytes past the packet are not read */
	f_eth(&f, 0, 0x86dd);
	start = f.len;
	f_ipv6(&f, src, dst, 59, 0, 10, 0);
	poke16(&f, start + 4u, 0);
	f.whole = start + 40u;
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "IPv6 payload length 0 with bytes behind");
	reg(&f);

	/* a payload length smaller than the frame: the extra bytes are not read */
	f_eth(&f, 0, 0x86dd);
	start = f.len;
	f_ipv6(&f, src, dst, 59, 0, 10, 0);
	poke16(&f, start + 4u, 4);
	f.whole = start + 44u;
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "IPv6 payload length smaller than the frame");
	reg(&f);
}

static void test_ipv6_tunnels_refused(void)
{
	static const uint8_t kTunnels[] = {4, 41, 47, 50, 51};
	struct frame f;
	uint8_t src[16], dst[16];
	uint32_t i;
	uint32_t start;

	for (i = 0; i < sizeof(kTunnels) / sizeof(kTunnels[0]); i++)
		check_remote6p(kTunnels[i], G6(0xfe80, 0, 0, 0, 0, 0, 0, 2), 0,
			       DTV_NETGUARD_TUNNEL, DTV_NETGUARD_TUNNEL,
			       "IPv6 tunnel next header to a local address");
	check_remote6p(47, G6(0xfe80, 0, 0, 0, 0, 0, 0, 2), 1, DTV_NETGUARD_TUNNEL,
		       DTV_NETGUARD_TUNNEL, "GRE next header, tagged");

	/* the address is judged first */
	check_remote6p(41, G6(0x2001, 0x4860, 0x4860, 0, 0, 0, 0, 0x8888), 0,
		       DTV_NETGUARD_REMOTE6, DTV_NETGUARD_TUNNEL,
		       "6in4 next header to a global address");

	/* :: with a tunnel next header: not ND/MLD, so refused for the address */
	a6(src, G6(0, 0, 0, 0, 0, 0, 0, 0));
	a6(dst, G6(0xfe80, 0, 0, 0, 0, 0, 0, 1));
	f_eth(&f, 0, 0x86dd);
	f_ipv6(&f, src, dst, 47, 0, 8, 0);
	expect(&f, 0, 1, DTV_NETGUARD_REMOTE6, "GRE next header to ::");
	expect(&f, 1, 1, DTV_NETGUARD_TUNNEL, "GRE next header, the other direction");
	reg(&f);

	/* the next headers that are not tunnels pass to a local address */
	check_remote6p(58, G6(0xfe80, 0, 0, 0, 0, 0, 0, 2), 0, DTV_NETGUARD_PASS,
		       DTV_NETGUARD_PASS, "ICMPv6 to a link-local address");
	check_remote6p(6, G6(0xfe80, 0, 0, 0, 0, 0, 0, 2), 0, DTV_NETGUARD_PASS,
		       DTV_NETGUARD_PASS, "TCP to a link-local address");
	check_remote6p(17, G6(0xfd00, 0, 0, 0, 0, 0, 0, 2), 0, DTV_NETGUARD_PASS,
		       DTV_NETGUARD_PASS, "UDP to a ULA address");

	/* a hop-by-hop header hides the payload's protocol: the declared blind spot */
	a6(src, G6(0xfe80, 0, 0, 0, 0, 0, 0, 1));
	a6(dst, G6(0xfe80, 0, 0, 0, 0, 0, 0, 2));
	f_eth(&f, 0, 0x86dd);
	start = f.len;
	f_ipv6(&f, src, dst, 0, 0, 16, 0);
	{
		uint8_t p[16] = {47, 0, 5, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
		f_overwrite(&f, start + 40u, p, 16); /* hbh leading to GRE */
	}
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "hbh header hiding GRE from the tunnel rule");
	reg(&f);

	/* destination options, routing and fragment headers are not in the list either */
	check_remote6p(60, G6(0xfe80, 0, 0, 0, 0, 0, 0, 2), 0, DTV_NETGUARD_PASS,
		       DTV_NETGUARD_PASS, "destination options to a link-local address");
	check_remote6p(43, G6(0xfe80, 0, 0, 0, 0, 0, 0, 2), 0, DTV_NETGUARD_PASS,
		       DTV_NETGUARD_PASS, "routing header to a link-local address");
	check_remote6p(44, G6(0xfe80, 0, 0, 0, 0, 0, 0, 2), 0, DTV_NETGUARD_PASS,
		       DTV_NETGUARD_PASS, "fragment header to a link-local address");
}

static void test_ipv6_ula_and_link_local_look_inside_at_nothing(void)
{
	struct frame f;
	uint8_t src[16], dst[16];
	uint32_t start;

	a6(src, G6(0xfe80, 0, 0, 0, 0, 0, 0, 1));
	a6(dst, G6(0xfe80, 0, 0, 0, 0, 0, 0, 2));

	/* the ICMPv6 type is not inspected for a link-local remote */
	f_eth(&f, 0, 0x86dd);
	start = f.len;
	f_ipv6(&f, src, dst, 58, 0, 8, 0);
	{
		uint8_t p[8] = {128, 0, 0, 0, 0, 0, 0, 0}; /* echo request */
		f_overwrite(&f, start + 40u, p, 8);
	}
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "echo request to a link-local remote");
	reg(&f);

	f_eth(&f, 0, 0x86dd);
	start = f.len;
	f_ipv6(&f, src, dst, 58, 0, 8, 0);
	{
		uint8_t p[8] = {137, 0, 0, 0, 0, 0, 0, 0}; /* redirect */
		f_overwrite(&f, start + 40u, p, 8);
	}
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "redirect to a link-local remote");
	reg(&f);

	/* a whole inner IPv6 packet to the world inside the payload is not read */
	f_eth(&f, 0, 0x86dd);
	start = f.len;
	f_ipv6(&f, src, dst, 58, 0, 40, 0);
	{
		uint8_t p[40] = {0x60, 0, 0, 0, 0, 0, 59, 64};
		uint8_t inner_dst[16];
		a6(inner_dst, G6(0x2001, 0x4860, 0x4860, 0, 0, 0, 0, 0x8888));
		memcpy(p + 24, inner_dst, 16);
		f_overwrite(&f, start + 40u, p, 40);
	}
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "an inner packet to the world, unread");
	reg(&f);

	/* ULA: nothing inside either */
	a6(src, G6(0xfc00, 0, 0, 0, 0, 0, 0, 1));
	a6(dst, G6(0xfd00, 0, 0, 0, 0, 0, 0, 2));
	f_eth(&f, 0, 0x86dd);
	start = f.len;
	f_ipv6(&f, src, dst, 58, 0, 16, 0);
	{
		uint8_t p[16] = {137, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8};
		f_overwrite(&f, start + 40u, p, 16);
	}
	expect(&f, 0, 1, DTV_NETGUARD_PASS, "ULA remote, payload unread");
	reg(&f);

	/* but the outer next-header field is still checked for a tunnel */
	f_eth(&f, 0, 0x86dd);
	f_ipv6(&f, src, dst, 47, 0, 8, 0);
	expect(&f, 0, 1, DTV_NETGUARD_TUNNEL, "GRE next header to a ULA remote");
	reg(&f);
}

static void test_other_ethertypes_refused(void)
{
	static const uint16_t kEtypes[] = {0x88a8, 0x8864, 0x1234, 0xffff, 0x0600, 0x8863, 0x0801};
	struct frame f;
	uint32_t i;

	for (i = 0; i < sizeof(kEtypes) / sizeof(kEtypes[0]); i++) {
		f_eth(&f, 0, kEtypes[i]);
		f_fill(&f, 20, 0);
		expect(&f, 0, 1, DTV_NETGUARD_ETHERTYPE, "other EtherType, out");
		expect(&f, 1, 1, DTV_NETGUARD_ETHERTYPE, "other EtherType, in");
		reg(&f);
	}

	f_eth(&f, 1, 0x8864); /* the same inside one tag */
	f_fill(&f, 20, 0);
	expect(&f, 0, 1, DTV_NETGUARD_ETHERTYPE, "other EtherType inside a tag");
	reg(&f);
}

static void test_verdicts_and_reasons(void)
{
	int v, w;

	CHECK(DTV_NETGUARD_PASS == 0);
	CHECK(DTV_NETGUARD_TUNNEL == 10);
	for (v = 0; v <= DTV_NETGUARD_TUNNEL; v++) {
		const char *r = dtv_netguard_reason(v);
		CHECK(r != NULL);
		CHECK(strlen(r) > 0);
		for (w = v + 1; w <= DTV_NETGUARD_TUNNEL; w++)
			CHECK(strcmp(r, dtv_netguard_reason(w)) != 0);
	}
	CHECK(strcmp(dtv_netguard_reason(-1), "unknown verdict") == 0);
	CHECK(strcmp(dtv_netguard_reason(DTV_NETGUARD_TUNNEL + 1), "unknown verdict") == 0);
	CHECK(strcmp(dtv_netguard_reason(1000), "unknown verdict") == 0);
}

/* ---- Every directed frame, cut at every length ------------------------------------------ */

static void sweep_all(void)
{
	uint32_t r, cut;
	int o, lo;

	for (r = 0; r < g_nreg; r++) {
		const struct frame *f = &g_reg[r];
		for (o = 0; o <= 1; o++) {
			for (lo = 0; lo <= 1; lo++) {
				int full = dtv_netguard_verdict(f->b, f->len, o, lo);
				int passed = 0;
				int first_pass = -1;
				for (cut = 0; cut <= f->len; cut++) {
					uint8_t *p = exact_copy(f->b, cut);
					int v = dtv_netguard_verdict(p, cut, o, lo);
					int a = dtv_netguard_allows(p, cut, o, lo);
					int na = nv_allows(p, cut, o, lo);
					free(p);
					CHECK(a == (v == DTV_NETGUARD_PASS));
					CHECK(a == na);
					if (a) {
						if (first_pass < 0)
							first_pass = (int)cut;
						passed = 1;
					} else {
						/* the passing cuts are a suffix of the lengths */
						CHECK(!passed);
						/* a whole frame that passes is SHORT below its whole length */
						if (lo && full == DTV_NETGUARD_PASS && first_pass < 0)
							CHECK(v == DTV_NETGUARD_SHORT);
					}
				}
				if (lo && full == DTV_NETGUARD_PASS)
					CHECK(first_pass == (int)f->whole);
			}
		}
	}
}

/* ---- A million random frames against the naive implementation --------------------------- */

static void test_million_random_frames(void)
{
	uint32_t i;

	g_rng = 0x9e3779b97f4a7c15ULL; /* the fixed seed */
	for (i = 0; i < 1000000u; i++) {
		struct frame f;
		int out = (int)rnd_n(2);
		int lo = rnd_n(8) ? 1 : 0;
		uint8_t *p;
		int v, a, na;

		rnd_frame(&f);
		p = exact_copy(f.b, f.len);
		v = dtv_netguard_verdict(p, f.len, out, lo);
		a = dtv_netguard_allows(p, f.len, out, lo);
		na = nv_allows(p, f.len, out, lo);
		free(p);
		checks += 3;
		if (a != (v == DTV_NETGUARD_PASS) || a != na) {
			uint32_t k;
			failures++;
			printf("FAIL random %u: len %u out %d lo %d: allows %d verdict %d naive %d\n",
			       i, f.len, out, lo, a, v, na);
			printf("     frame:");
			for (k = 0; k < f.len; k++)
				printf(" %02x", f.b[k]);
			printf("\n");
			if (failures > 20)
				return; /* do not flood the log */
		}
	}
}

/* ---- main ------------------------------------------------------------------------------ */

int main(void)
{
	test_guard_off_passes_everything();
	test_too_short_is_refused();
	test_8023_and_llc_are_refused();
	test_one_8021q_tag_allowed();
	test_eapol_passes_when_whole();
	test_arp_passes_when_whole();
	test_ipv4_private_and_link_local_prefixes();
	test_ipv4_multicast_and_broadcast();
	test_ipv4_loopback_shared_and_global_refused();
	test_ipv4_unspecified_is_dhcp_only();
	test_ipv4_header_checked_against_the_frame();
	test_ipv4_options_and_icmp_inner_ignored();
	test_ipv4_fragments_judged_by_addresses();
	test_ipv4_tunnels_refused();
	test_ipv6_local_prefixes();
	test_ipv6_global_and_mapped_refused();
	test_ipv6_unspecified_is_nd_and_mld_only();
	test_ipv6_header_checked_against_the_frame();
	test_ipv6_tunnels_refused();
	test_ipv6_ula_and_link_local_look_inside_at_nothing();
	test_other_ethertypes_refused();
	test_verdicts_and_reasons();
	sweep_all();
	test_million_random_frames();
	printf("%u checks, %u failed\n", checks, failures);
	return failures ? 1 : 0;
}
