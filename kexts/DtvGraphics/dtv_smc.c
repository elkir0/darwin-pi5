/*
 * The SMC of the Raspberry Pi 5 in darwin-pi5: the core (see dtv_smc.h).  It answers as an
 * SMC whose keys are the few sensors this board really has -- the SoC temperature under the
 * names Project Malum uses, the number of fans and fan 0's actual speed when DtvFan runs --
 * so that libSMC's enumeration by index ends (the result byte 0xb8, which this Mac's libSMC
 * turns into -4) and Mac tools can read the values.
 *
 * The protocol is ported from Project Malum 95b707d, malum-kext/smc_keys.hpp and
 * smc_pi5.cpp (MIT):
 *   "Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission."
 * Ported: the fourcc convention, the commands (read 5, write 6, getKeyFromIndex 8,
 * getKeyInfo 9), the key names and their data types, the pure-integer binary32 encoder
 * (u64_ratio_to_f32_bits, here f32_ratio_bits with a sign added) and the sp78 encoder.
 * NOT ported: Malum's plumbing (hand-made vtables, kpi_*), its IOHID thermal sensors, its
 * current/voltage keys, and two of its constants, which this Mac's libSMC contradicts:
 *
 *   - The result byte for "no such key / index past the end".  Malum answers 0x84; this
 *     libSMC turns only 0xb8 into -4 in SMCGetKeyFromIndex (disassembly of
 *     /usr/lib/libSMC.dylib arm64e, _SMCGetKeyFromIndex at 0x1958CCFD4:
 *     0x1958CD08C ldrb w8,[sp,#0x28] -- the result byte; 0x1958CD094 cmp w8,#0xb8;
 *     0x1958CD09C mov w8,#0xfc -- -4; 0x1958CD0B0 mov w8,#0xfd -- -3 for every other
 *     nonzero byte).  With 0x84 the daemon's loop would never end.
 *   - The structure size.  Malum's SmcKeyData is 80 bytes; _SMCKextCall (0x1958CC744)
 *     passes selector 2 with inputStructSize and outputStructSize 0xa8 = 168
 *     (0x1958CC758 mov w8,#0xa8; 0x1958CC7A4 mov w3,#0xa8), so bytes[] is 120 wide and
 *     _SMCKextCall refuses an input dataSize of 121 or more (0x1958CC764 cmp w20,#0x79).
 *     The first 80 bytes keep Malum's offsets (dtv_smc.h lists each one with its address).
 *
 * The number formats were checked against the same binary: 'flt ' is little-endian
 * binary32 (_SMCParseBytesForNumeric 0x1958CD4E0 reads the bytes little-endian and
 * fmov/fcvt them; _SMCConvertNumericToBytes 0x1958CDA0C fcvt/fmov/stores them little-
 * endian), 'sp78' is big-endian signed raw/256 while dataAttributes bit 2 is clear
 * (0x1958CD508 tbnz w9,#0x2 selects the little-endian read), and the integer types
 * ('ui32', 'ui8 ') are always big-endian (0x1958CD4B8 reads forward, byte 0 first as the
 * most significant).
 *
 * The temperature comes from the same firmware property tag dtv_fan.c reads
 * (0x00030006, reply {id, millidegrees}), with the same plausibility window and the same
 * rejections of 0 and 0xffffffff (Malum mbox_protocol.hpp:137-146, as cited there).  It is
 * cached: the firmware is asked at most once a second, and a failed attempt is rate-limited
 * the same way, so a burst of reads never waits on the firmware twice inside the second.
 * The fan is never touched here: the ops' fan call reads what DtvFan already knows (its
 * export in DtvFan.cpp), never the tachometer register a second time; when dtvfan is off
 * there is no fan key at all.
 *
 * Sources, as in dtv_fan.c:
 *   M/  Project Malum 95b707d, malum-kext/ (MIT; the Pectin line above stays with the port).
 *   L/  this Mac's /usr/lib/libSMC.dylib (arm64e), disassembled with dyld_info; addresses
 *       quoted above and in dtv_smc.h.
 */

#include "dtv_smc.h"

#include <string.h>

/* clang-format off */
#define DTV_SMC_EINVAL (-22) /* the negative of EINVAL (bsd/sys/errno.h) */

/* The firmware's property tag for the SoC's temperature (dtv_fan.c: DTV_FAN_TAG_GET_TEMPERATURE). */
#define DTV_SMC_TAG_GET_TEMPERATURE 0x00030006u

/* The temperature cache's window: one firmware call at most per this many milliseconds. */
#define DTV_SMC_TEMP_CACHE_MS 1000u

/* The plausibility window, as dtv_fan.c's (M/ mbox_protocol.hpp:137-146). */
#define DTV_SMC_TEMP_MIN (-40000) /* -40 C */
#define DTV_SMC_TEMP_MAX 150000   /* +150 C */

/* The key kinds, the value each one writes into bytes[]. */
#define DTV_SMC_KIND_COUNT 0u     /* #KEY: the number of keys, 'ui32' big-endian */
#define DTV_SMC_KIND_TEMP_FLT 1u  /* the die, 'flt ' little-endian binary32, degrees C */
#define DTV_SMC_KIND_TEMP_SP78 2u /* the die, 'sp78' big-endian signed raw/256 */
#define DTV_SMC_KIND_FAN_NUM 3u   /* FNum: 1, 'ui8 ' */
#define DTV_SMC_KIND_FAN_RPM 4u   /* F0Ac: fan 0's speed, 'flt ' little-endian binary32, RPM */
/* clang-format on */

struct dtv_smc_key {
	uint32_t code; /* the fourcc, first character in the top byte */
	uint32_t type;
	uint8_t size;
	uint8_t attributes;
	uint8_t kind;
	bool fan; /* in the table only while the fan is present */
};

/*
 * The keys, sorted by name as a real SMC gives them (ascending fourcc, which is the
 * lexicographic order of the four characters): '#' (0x23) before 'F' (0x46) before 'T'
 * (0x54), '0' before 'N', 'C' before 'g' before 'p', 'D' before 'P', '1' before '5'.
 * The names and types are Malum's for the SoC temperature (Tp01, Tp05, TC0P, TC0D, Tg0f
 * share one source, M/ smc_pi5.cpp's header comment) and for the fan (FNum, F0Ac); the
 * NVMe, voltage and current keys are not ported: this board gives no such value here.
 */
static const struct dtv_smc_key kKeys[] = {
    {DTV_SMC_FOURCC('#', 'K', 'E', 'Y'), DTV_SMC_TYPE_UI32, 4u, DTV_SMC_ATTR_READABLE,
     DTV_SMC_KIND_COUNT, false},
    {DTV_SMC_FOURCC('F', '0', 'A', 'c'), DTV_SMC_TYPE_FLT, 4u, DTV_SMC_ATTR_FAN_RPM,
     DTV_SMC_KIND_FAN_RPM, true},
    {DTV_SMC_FOURCC('F', 'N', 'u', 'm'), DTV_SMC_TYPE_UI8, 1u, DTV_SMC_ATTR_READABLE,
     DTV_SMC_KIND_FAN_NUM, true},
    {DTV_SMC_FOURCC('T', 'C', '0', 'D'), DTV_SMC_TYPE_SP78, 2u, DTV_SMC_ATTR_READABLE,
     DTV_SMC_KIND_TEMP_SP78, false},
    {DTV_SMC_FOURCC('T', 'C', '0', 'P'), DTV_SMC_TYPE_SP78, 2u, DTV_SMC_ATTR_READABLE,
     DTV_SMC_KIND_TEMP_SP78, false},
    {DTV_SMC_FOURCC('T', 'g', '0', 'f'), DTV_SMC_TYPE_FLT, 4u, DTV_SMC_ATTR_READABLE,
     DTV_SMC_KIND_TEMP_FLT, false},
    {DTV_SMC_FOURCC('T', 'p', '0', '1'), DTV_SMC_TYPE_FLT, 4u, DTV_SMC_ATTR_READABLE,
     DTV_SMC_KIND_TEMP_FLT, false},
    {DTV_SMC_FOURCC('T', 'p', '0', '5'), DTV_SMC_TYPE_FLT, 4u, DTV_SMC_ATTR_READABLE,
     DTV_SMC_KIND_TEMP_FLT, false},
};

#define DTV_SMC_KEYS (sizeof(kKeys) / sizeof(kKeys[0]))

/* ---- The wire's native fields ---------------------------------------------------------------- */
/* The structure's u32 fields (key, data32, keyInfo's dataSize and dataType) are native
 * words: libSMC loads and stores them with ldr/str on the same little-endian machine
 * (_SMCGetKeyFromIndex 0x1958CD03C/0x1958CD0A4).  Only the VALUE inside bytes[] carries a
 * type's endianness.  memcpy, so no alignment or aliasing assumption. */
static uint32_t get_u32(const uint8_t *p)
{
	uint32_t v;

	memcpy(&v, p, sizeof(v));
	return v;
}

static void put_u32(uint8_t *p, uint32_t v)
{
	memcpy(p, &v, sizeof(v));
}

/* ---- The value encodings --------------------------------------------------------------------- */
/* Big-endian and little-endian word writes into bytes[] (M/ smc_keys.hpp's put_be32 and
 * put_le32). */
static void put_be32(uint8_t *dst, uint32_t v)
{
	dst[0] = (uint8_t)(v >> 24);
	dst[1] = (uint8_t)(v >> 16);
	dst[2] = (uint8_t)(v >> 8);
	dst[3] = (uint8_t)v;
}

static void put_le32(uint8_t *dst, uint32_t v)
{
	dst[0] = (uint8_t)v;
	dst[1] = (uint8_t)(v >> 8);
	dst[2] = (uint8_t)(v >> 16);
	dst[3] = (uint8_t)(v >> 24);
}

/*
 * Pure-integer IEEE-754 binary32 of num/den, after M/ smc_keys.hpp's u64_ratio_to_f32_bits
 * (the Pectin line is in this file's header): the kext is built with -mgeneral-regs-only,
 * so no floating point.  Ours adds the sign bit: the die can read below 0 C, and Malum's
 * encoder is unsigned.  Returns the bits; the caller writes them little-endian ('flt '). */
static uint32_t f32_ratio_bits(bool negative, uint64_t num, uint64_t den)
{
	uint32_t sign = negative ? 0x80000000u : 0u;
	uint32_t sig = 0u;
	int exp = 0;
	int bit;
	int biased;

	if (num == 0u || den == 0u) {
		return sign;
	}
	while (((num | den) >> 38) != 0u) {
		num >>= 1;
		den >>= 1;
		if (den == 0u) {
			return sign;
		}
	}
	while (num < den) {
		num <<= 1;
		--exp;
	}
	while (num >= (den << 1)) {
		den <<= 1;
		++exp;
	}
	for (bit = 23; bit >= 0; --bit) {
		if (num >= den) {
			sig |= (1u << bit);
			num -= den;
		}
		num <<= 1;
	}
	if (num >= den) {
		++sig;
		if (sig == (1u << 24)) {
			sig >>= 1;
			++exp;
		}
	}
	biased = exp + 127;
	if (biased <= 0) {
		return sign; /* underflow: zero */
	}
	if (biased >= 255) {
		return sign | 0x7f800000u; /* overflow: infinity */
	}
	return sign | ((uint32_t)biased << 23) | (sig & 0x7fffffu);
}

/*
 * 'sp78': signed 7.8 fixed point, big-endian, value = raw / 256 (libSMC's type parser gives
 * it 16 bits and the divisor 2^8, and reads it big-endian while dataAttributes bit 2 is
 * clear -- ours is 0x80).  After M/ smc_keys.hpp's put_sp78_from_millic, extended to
 * negative millidegrees (C division truncates, so the rounding term follows the sign) and
 * clamped to the int16 the type holds.
 */
static void put_sp78(uint8_t *dst, int32_t millic)
{
	int32_t q8 = (millic * 256 + (millic >= 0 ? 500 : -500)) / 1000;
	uint16_t v;

	if (q8 > 32767) {
		q8 = 32767;
	}
	if (q8 < -32768) {
		q8 = -32768;
	}
	v = (uint16_t)(int16_t)q8;
	dst[0] = (uint8_t)(v >> 8);
	dst[1] = (uint8_t)(v & 0xffu);
}

/* ---- The key table --------------------------------------------------------------------------- */
static bool key_live(const struct dtv_smc_key *k, bool fan_present)
{
	return !k->fan || fan_present;
}

static uint32_t key_count(bool fan_present)
{
	uint32_t n = 0u;
	size_t i;

	for (i = 0; i < DTV_SMC_KEYS; i++) {
		if (key_live(&kKeys[i], fan_present)) {
			++n;
		}
	}
	return n;
}

static const struct dtv_smc_key *key_at(uint32_t index, bool fan_present)
{
	uint32_t cur = 0u;
	size_t i;

	for (i = 0; i < DTV_SMC_KEYS; i++) {
		if (!key_live(&kKeys[i], fan_present)) {
			continue;
		}
		if (cur == index) {
			return &kKeys[i];
		}
		++cur;
	}
	return NULL;
}

static const struct dtv_smc_key *find_key(uint32_t code, bool fan_present)
{
	size_t i;

	for (i = 0; i < DTV_SMC_KEYS; i++) {
		if (key_live(&kKeys[i], fan_present) && kKeys[i].code == code) {
			return &kKeys[i];
		}
	}
	return NULL;
}

static void put_keyinfo(uint8_t *ans, const struct dtv_smc_key *k)
{
	put_u32(ans + DTV_SMC_OFF_KEYINFO, k->size);
	put_u32(ans + DTV_SMC_OFF_KEYINFO + 4u, k->type);
	ans[DTV_SMC_OFF_KEYINFO + 8u] = k->attributes;
}

/* ---- The temperature ------------------------------------------------------------------------- */
static void temp_failed(struct dtv_smc_state *s)
{
	if (!s->temp_ever_failed) {
		s->temp_ever_failed = true;
		s->ops->log(s->ctx,
			    "dtv smc: the die temperature cannot be read: the temperature keys "
			    "answer an error until it can\n");
	}
}

/*
 * The die's temperature in millidegrees, through the cache: inside one second of the last
 * attempt the answer is the last attempt's (good or bad) and the firmware is not called;
 * beyond it, one call, whose answer is cached whether it succeeded or not.  The reply is
 * {id, millidegrees} and is believed only whole, non-zero, and inside [-40, +150] C -- the
 * same checks dtv_fan.c makes (M/ board_info.hpp:30-48, mbox_protocol.hpp:137-146).
 */
static bool temp_read(struct dtv_smc_state *s, int32_t *millic)
{
	uint32_t now = s->ops->now_ms(s->ctx);
	uint32_t value[2] = {0u, 0u};
	int32_t mc;

	if (s->temp_tried && (uint32_t)(now - s->temp_at_ms) < DTV_SMC_TEMP_CACHE_MS) {
		if (!s->temp_valid) {
			return false;
		}
		*millic = s->temp_millic;
		return true;
	}
	s->temp_tried = true;
	s->temp_at_ms = now;
	s->temp_valid = false;
	if (s->ops->fw_property(s->ctx, DTV_SMC_TAG_GET_TEMPERATURE, value, sizeof(value)) != 0) {
		temp_failed(s);
		return false;
	}
	if (value[0] != 0u || value[1] == 0u || value[1] == 0xffffffffu) {
		temp_failed(s);
		return false;
	}
	mc = (int32_t)value[1];
	if (mc < DTV_SMC_TEMP_MIN || mc > DTV_SMC_TEMP_MAX) {
		temp_failed(s);
		return false;
	}
	s->temp_millic = mc;
	s->temp_valid = true;
	if (s->temp_ever_failed && !s->temp_recovered_logged) {
		s->temp_recovered_logged = true;
		s->ops->log(s->ctx, "dtv smc: the die temperature reads again: %d.%03d C\n",
			    (int)(mc / 1000), (int)(mc % 1000));
	}
	*millic = mc;
	return true;
}

/* ---- The answer's value ---------------------------------------------------------------------- */
static uint8_t fill_value(struct dtv_smc_state *s, const struct dtv_smc_key *k, uint8_t *ans,
			  bool speed_known, uint32_t rpm, uint32_t count)
{
	int32_t mc;
	uint64_t mag;

	switch (k->kind) {
	case DTV_SMC_KIND_COUNT:
		put_be32(ans + DTV_SMC_OFF_BYTES, count);
		return DTV_SMC_RESULT_OK;
	case DTV_SMC_KIND_TEMP_FLT:
		if (!temp_read(s, &mc)) {
			return DTV_SMC_RESULT_READ_FAILED;
		}
		mag = mc < 0 ? (uint64_t)(-(int64_t)mc) : (uint64_t)mc;
		put_le32(ans + DTV_SMC_OFF_BYTES, f32_ratio_bits(mc < 0, mag, 1000u));
		return DTV_SMC_RESULT_OK;
	case DTV_SMC_KIND_TEMP_SP78:
		if (!temp_read(s, &mc)) {
			return DTV_SMC_RESULT_READ_FAILED;
		}
		put_sp78(ans + DTV_SMC_OFF_BYTES, mc);
		return DTV_SMC_RESULT_OK;
	case DTV_SMC_KIND_FAN_NUM:
		ans[DTV_SMC_OFF_BYTES] = 1u;
		return DTV_SMC_RESULT_OK;
	case DTV_SMC_KIND_FAN_RPM:
		if (!speed_known) {
			return DTV_SMC_RESULT_READ_FAILED;
		}
		put_le32(ans + DTV_SMC_OFF_BYTES, f32_ratio_bits(false, rpm, 1u));
		return DTV_SMC_RESULT_OK;
	default:
		return DTV_SMC_RESULT_READ_FAILED;
	}
}

/* ---- The core -------------------------------------------------------------------------------- */
void dtv_smc_init(struct dtv_smc_state *s, const struct dtv_smc_ops *ops, void *ctx)
{
	memset(s, 0, sizeof(*s));
	s->ops = ops;
	s->ctx = ctx;
}

int dtv_smc_handle(struct dtv_smc_state *s, const uint8_t *req, size_t req_bytes, uint8_t *ans,
		   size_t ans_bytes)
{
	const struct dtv_smc_key *k;
	uint32_t code, data32, count, rpm;
	uint8_t cmd, result;
	bool fan_present, speed_known;

	if (s == NULL || req == NULL || ans == NULL) {
		return DTV_SMC_EINVAL;
	}
	if (req_bytes < DTV_SMC_REQ_MIN || ans_bytes < DTV_SMC_ANS_MIN) {
		return DTV_SMC_EINVAL;
	}
	memset(ans, 0, ans_bytes);

	code = get_u32(req + DTV_SMC_OFF_KEY);
	cmd = req[DTV_SMC_OFF_DATA8];
	data32 = get_u32(req + DTV_SMC_OFF_DATA32);

	/* The fan, as DtvFan knows it: one call per request, never the registers here. */
	s->ops->fan(s->ctx, &fan_present, &speed_known, &rpm);
	count = key_count(fan_present);

	switch (cmd) {
	case DTV_SMC_CMD_GET_INDEX:
		k = key_at(data32, fan_present);
		if (k == NULL) {
			result =
			    DTV_SMC_RESULT_NO_KEY; /* 0xb8: libSMC answers -4, and the loop ends */
		} else {
			put_u32(ans + DTV_SMC_OFF_KEY, k->code);
			result = DTV_SMC_RESULT_OK;
		}
		break;
	case DTV_SMC_CMD_GET_INFO:
		k = find_key(code, fan_present);
		if (k == NULL) {
			result = DTV_SMC_RESULT_NO_KEY;
		} else {
			put_u32(ans + DTV_SMC_OFF_KEY, k->code);
			put_keyinfo(ans, k);
			result = DTV_SMC_RESULT_OK;
		}
		break;
	case DTV_SMC_CMD_READ:
		k = find_key(code, fan_present);
		if (k == NULL) {
			result = DTV_SMC_RESULT_NO_KEY;
			break;
		}
		put_u32(ans + DTV_SMC_OFF_KEY, k->code);
		put_keyinfo(ans, k);
		result = fill_value(s, k, ans, speed_known, rpm, count);
		break;
	case DTV_SMC_CMD_WRITE:
		/* Read-only: the fan's policy stays DtvFan's, and no key here is a control. */
		k = find_key(code, fan_present);
		result = k == NULL ? DTV_SMC_RESULT_NO_KEY : DTV_SMC_RESULT_NOT_WRITABLE;
		break;
	default:
		result = DTV_SMC_RESULT_BAD_COMMAND;
		break;
	}
	ans[DTV_SMC_OFF_RESULT] = result;
	return 0;
}
