/*
 * A fake firmware and a fake fan, for a test of the SMC core kexts/DtvGraphics/dtv_smc.c on
 * the host.  Built and run by tests/test_dtv_smc.py, which compiles this file with dtv_smc.c
 * under ASan and UBSan.
 *
 * The fake is strict on purpose: it fails the test on what the real board would refuse or on
 * a use that would be a bug -- a property call with another tag or another size, a second
 * firmware call inside the same second (the core's cache must prevent it), a call while the
 * scenario has forbidden the firmware altogether, a log that grows past what a boot may
 * carry.
 *
 * Every check prints one line on failure; the last line is "N checks, F failed".
 */

#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_smc.c"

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

/* ---- The fake board ------------------------------------------------------------------------- */

struct fake {
	uint32_t now_ms;

	/* The firmware: one property call, tag 0x00030006, reply {id, millidegrees}. */
	int temp_rc;		/* what the call answers: 0, or the negative of an errno */
	uint32_t temp_reply[2]; /* the reply it leaves in value when it answers 0 */
	uint32_t fw_calls;
	uint32_t fw_last_ms; /* when the last call happened */
	uint32_t fw_tag_last;
	uint32_t fw_bytes_last;
	bool fw_forbidden; /* set: any call at all fails the test */

	/* The fan, as DtvFan's export would answer. */
	bool fan_present;
	bool fan_speed_known;
	uint32_t fan_rpm;
	uint32_t fan_calls;

	/* The log. */
	char log[4096];
	uint32_t log_lines;
};

static int f_fw_property(void *ctx, uint32_t tag, void *value, uint32_t bytes)
{
	struct fake *f = ctx;

	f->fw_calls++;
	f->fw_tag_last = tag;
	f->fw_bytes_last = bytes;
	CHECK(tag == DTV_SMC_TAG_GET_TEMPERATURE);
	CHECK(bytes == 8u);
	CHECK(!f->fw_forbidden);
	if (f->fw_calls > 1u) {
		/* The cache: never two firmware calls inside the same second. */
		CHECK((uint32_t)(f->now_ms - f->fw_last_ms) >= DTV_SMC_TEMP_CACHE_MS);
	}
	f->fw_last_ms = f->now_ms;
	if (f->temp_rc != 0) {
		return f->temp_rc;
	}
	memcpy(value, f->temp_reply, sizeof(f->temp_reply));
	return 0;
}

static uint32_t f_now_ms(void *ctx)
{
	return ((struct fake *)ctx)->now_ms;
}

static void f_fan(void *ctx, bool *present, bool *speed_known, uint32_t *rpm)
{
	struct fake *f = ctx;

	f->fan_calls++;
	*present = f->fan_present;
	*speed_known = f->fan_speed_known;
	*rpm = f->fan_rpm;
}

static void f_log(void *ctx, const char *fmt, ...)
{
	struct fake *f = ctx;
	va_list ap;
	char line[256];

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	CHECK(strlen(f->log) + strlen(line) + 1u < sizeof(f->log));
	strcat(f->log, line);
	f->log_lines++;
	CHECK(f->log_lines <= 8u); /* a boot must not be flooded */
}

static const struct dtv_smc_ops kOps = {f_fw_property, f_now_ms, f_fan, f_log};

static void set_temp(struct fake *f, int32_t millic)
{
	f->temp_rc = 0;
	f->temp_reply[0] = 0u;
	f->temp_reply[1] = (uint32_t)millic;
}

static void fake_reset(struct fake *f, struct dtv_smc_state *s)
{
	memset(f, 0, sizeof(*f));
	f->now_ms = 100000u;
	f->fan_present = true;
	f->fan_speed_known = true;
	f->fan_rpm = 3500u;
	set_temp(f, 45500); /* 45.5 C */
	dtv_smc_init(s, &kOps, f);
}

/* ---- The request helper --------------------------------------------------------------------- */

/* One request, the way libSMC builds it: a zeroed 168-byte structure with the key, the
 * command in data8 and the index in data32.  Returns the answer's result byte. */
static uint8_t run(struct dtv_smc_state *s, uint8_t *ans, uint32_t key, uint8_t cmd,
		   uint32_t data32)
{
	uint8_t req[DTV_SMC_WIRE_BYTES];
	int rc;

	memset(req, 0, sizeof(req));
	put_u32(req + DTV_SMC_OFF_KEY, key);
	req[DTV_SMC_OFF_DATA8] = cmd;
	put_u32(req + DTV_SMC_OFF_DATA32, data32);
	memset(ans, 0, DTV_SMC_WIRE_BYTES);
	rc = dtv_smc_handle(s, req, sizeof(req), ans, DTV_SMC_WIRE_BYTES);
	CHECK(rc == 0);
	return ans[DTV_SMC_OFF_RESULT];
}

static uint32_t get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static uint32_t get_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) |
	       (uint32_t)p[3];
}

static int32_t get_be16s(const uint8_t *p)
{
	return (int16_t)(((uint32_t)p[0] << 8) | (uint32_t)p[1]);
}

/* The host may use floating point; the core may not.  The reference bits of a value. */
static uint32_t host_f32_bits(float x)
{
	uint32_t u;

	memcpy(&u, &x, sizeof(u));
	return u;
}

/* ---- The expected table, written out here independently of the core's ----------------------- */

#define K_KEY DTV_SMC_FOURCC('#', 'K', 'E', 'Y')
#define K_F0AC DTV_SMC_FOURCC('F', '0', 'A', 'c')
#define K_FNUM DTV_SMC_FOURCC('F', 'N', 'u', 'm')
#define K_TC0D DTV_SMC_FOURCC('T', 'C', '0', 'D')
#define K_TC0P DTV_SMC_FOURCC('T', 'C', '0', 'P')
#define K_TG0F DTV_SMC_FOURCC('T', 'g', '0', 'f')
#define K_TP01 DTV_SMC_FOURCC('T', 'p', '0', '1')
#define K_TP05 DTV_SMC_FOURCC('T', 'p', '0', '5')
#define K_ZZZZ DTV_SMC_FOURCC('Z', 'Z', 'Z', 'Z')

struct expect {
	uint32_t code;
	uint32_t type;
	uint8_t size;
	uint8_t attr;
};

/* Sorted by name, as a real SMC gives them; the fan keys are marked. */
static const struct expect kExpect[] = {
    {K_KEY, DTV_SMC_TYPE_UI32, 4u, 0x80u},  {K_F0AC, DTV_SMC_TYPE_FLT, 4u, 0x84u},
    {K_FNUM, DTV_SMC_TYPE_UI8, 1u, 0x80u},  {K_TC0D, DTV_SMC_TYPE_SP78, 2u, 0x80u},
    {K_TC0P, DTV_SMC_TYPE_SP78, 2u, 0x80u}, {K_TG0F, DTV_SMC_TYPE_FLT, 4u, 0x80u},
    {K_TP01, DTV_SMC_TYPE_FLT, 4u, 0x80u},  {K_TP05, DTV_SMC_TYPE_FLT, 4u, 0x80u},
};
#define N_EXPECT (sizeof(kExpect) / sizeof(kExpect[0]))

static bool expected_fan_key(uint32_t code)
{
	return code == K_F0AC || code == K_FNUM;
}

/* ---- The scenarios -------------------------------------------------------------------------- */

/*
 * The daemon's loop: SMCGetKeyFromIndex(conn, i) for i = 0, 1, 2, ... until the answer is
 * -4 -- which this Mac's libSMC makes only of the result byte 0xb8 (_SMCGetKeyFromIndex at
 * 0x1958CD094: cmp w8,#0xb8; 0x1958CD09C: mov w8,#0xfc).  The loop must end, bounded here,
 * and the keys must come out sorted by name.
 */
static void test_enumerate_like_the_daemon(void)
{
	struct fake f;
	struct dtv_smc_state s;
	uint8_t ans[DTV_SMC_WIRE_BYTES];
	uint32_t seen[64];
	uint32_t n = 0u;
	uint32_t i;
	uint8_t result = 0u;
	bool ended = false;

	CHECK(DTV_SMC_RESULT_PAST_END == 0xb8u); /* the byte libSMC turns into -4 */
	CHECK(DTV_SMC_RESULT_NO_KEY == 0x84u);   /* what a Mac says of a key it does not have */

	fake_reset(&f, &s);
	for (i = 0u; i < 64u; i++) {
		result = run(&s, ans, 0u, DTV_SMC_CMD_GET_INDEX, i);
		/* The daemon loops until libSMC answers -4, and libSMC makes -4 only of the
		 * literal byte 0xb8 -- not of the named constant, which is what a wrong core
		 * would change. */
		if (result == 0xb8u) {
			ended = true;
			break;
		}
		CHECK(result == DTV_SMC_RESULT_OK);
		CHECK(i < 64u);
		seen[n++] = get_u32(ans + DTV_SMC_OFF_KEY);
	}
	CHECK(ended); /* the loop ends: an index past the end answers 0xb8 */
	CHECK(result == 0xb8u);
	CHECK(n == N_EXPECT);
	for (i = 0u; i < n && i < N_EXPECT; i++) {
		CHECK(seen[i] == kExpect[i].code);
	}
	/* #KEY agrees with the enumeration, big-endian on the wire. */
	result = run(&s, ans, K_KEY, DTV_SMC_CMD_READ, 0u);
	CHECK(result == DTV_SMC_RESULT_OK);
	CHECK(get_be32(ans + DTV_SMC_OFF_BYTES) == n);
	CHECK(ans[DTV_SMC_OFF_BYTES] == 0u && ans[DTV_SMC_OFF_BYTES + 3u] == (uint8_t)n);
}

/* Every key's info and read, with the values the fake board gives. */
static void test_every_key_info_and_read(void)
{
	struct fake f;
	struct dtv_smc_state s;
	uint8_t ans[DTV_SMC_WIRE_BYTES];
	uint32_t i;
	uint32_t fw_before;
	uint8_t result;

	fake_reset(&f, &s);

	/* Info must not touch the firmware: forbidden here, and any call would fail. */
	f.fw_forbidden = true;
	fw_before = f.fw_calls;
	for (i = 0u; i < N_EXPECT; i++) {
		result = run(&s, ans, kExpect[i].code, DTV_SMC_CMD_GET_INFO, 0u);
		CHECK(result == DTV_SMC_RESULT_OK);
		CHECK(get_u32(ans + DTV_SMC_OFF_KEY) == kExpect[i].code);
		CHECK(get_u32(ans + DTV_SMC_OFF_KEYINFO) == kExpect[i].size);
		CHECK(get_u32(ans + DTV_SMC_OFF_KEYINFO + 4u) == kExpect[i].type);
		CHECK(ans[DTV_SMC_OFF_KEYINFO + 8u] == kExpect[i].attr);
		CHECK(ans[DTV_SMC_OFF_RESULT + 1u] == 0u); /* status stays 0 */
	}
	CHECK(f.fw_calls == fw_before);

	/* The reads that need no sensor must not touch the firmware either. */
	result = run(&s, ans, K_KEY, DTV_SMC_CMD_READ, 0u);
	CHECK(result == DTV_SMC_RESULT_OK);
	CHECK(get_be32(ans + DTV_SMC_OFF_BYTES) == N_EXPECT);
	result = run(&s, ans, K_FNUM, DTV_SMC_CMD_READ, 0u);
	CHECK(result == DTV_SMC_RESULT_OK);
	CHECK(ans[DTV_SMC_OFF_BYTES] == 1u);
	result = run(&s, ans, K_F0AC, DTV_SMC_CMD_READ, 0u);
	CHECK(result == DTV_SMC_RESULT_OK);
	CHECK(get_le32(ans + DTV_SMC_OFF_BYTES) == host_f32_bits(3500.0f));
	CHECK(f.fw_calls == fw_before);
	f.fw_forbidden = false;

	/* The temperature keys: 45.5 C, as 'flt ' little-endian and 'sp78' big-endian. */
	for (i = 0u; i < N_EXPECT; i++) {
		if (kExpect[i].type != DTV_SMC_TYPE_FLT || expected_fan_key(kExpect[i].code)) {
			continue;
		}
		result = run(&s, ans, kExpect[i].code, DTV_SMC_CMD_READ, 0u);
		CHECK(result == DTV_SMC_RESULT_OK);
		CHECK(get_u32(ans + DTV_SMC_OFF_KEYINFO) == 4u);
		CHECK(get_le32(ans + DTV_SMC_OFF_BYTES) == host_f32_bits(45.5f));
		/* little-endian on the wire: the low byte of the bits comes first */
		CHECK(ans[DTV_SMC_OFF_BYTES] == (uint8_t)(host_f32_bits(45.5f) & 0xffu));
	}
	for (i = 0u; i < N_EXPECT; i++) {
		if (kExpect[i].type != DTV_SMC_TYPE_SP78) {
			continue;
		}
		result = run(&s, ans, kExpect[i].code, DTV_SMC_CMD_READ, 0u);
		CHECK(result == DTV_SMC_RESULT_OK);
		CHECK(get_u32(ans + DTV_SMC_OFF_KEYINFO) == 2u);
		CHECK(get_be16s(ans + DTV_SMC_OFF_BYTES) == 11648);	/* 45.5 * 256 */
		CHECK(ans[DTV_SMC_OFF_BYTES] == (uint8_t)(11648 >> 8)); /* big-endian */
	}
	/* The read echoes the key's info, and one firmware call served them all (the cache). */
	CHECK(f.fw_calls == fw_before + 1u);
}

/* Sizes the core refuses, and the boundaries it accepts. */
static void test_bad_sizes(void)
{
	struct fake f;
	struct dtv_smc_state s;
	uint8_t req[DTV_SMC_WIRE_BYTES];
	uint8_t ans[DTV_SMC_WIRE_BYTES];
	uint32_t i;
	int rc;

	fake_reset(&f, &s);
	memset(req, 0, sizeof(req));
	put_u32(req + DTV_SMC_OFF_KEY, K_KEY);
	req[DTV_SMC_OFF_DATA8] = DTV_SMC_CMD_READ;

	/* Too small a request: refused, and the answer buffer is not touched. */
	for (i = 0u; i < DTV_SMC_REQ_MIN; i++) {
		memset(ans, 0xa5, sizeof(ans));
		rc = dtv_smc_handle(&s, req, i, ans, sizeof(ans));
		CHECK(rc == -22);
		CHECK(ans[0] == 0xa5u && ans[DTV_SMC_WIRE_BYTES - 1u] == 0xa5u);
	}
	/* Too small an answer: refused, untouched. */
	for (i = 0u; i < DTV_SMC_ANS_MIN; i++) {
		memset(ans, 0xa5, sizeof(ans));
		rc = dtv_smc_handle(&s, req, sizeof(req), ans, i);
		CHECK(rc == -22);
		CHECK(ans[0] == 0xa5u && ans[DTV_SMC_WIRE_BYTES - 1u] == 0xa5u);
	}
	/* Null pointers. */
	memset(ans, 0xa5, sizeof(ans));
	CHECK(dtv_smc_handle(&s, NULL, sizeof(req), ans, sizeof(ans)) == -22);
	CHECK(dtv_smc_handle(&s, req, sizeof(req), NULL, sizeof(ans)) == -22);
	CHECK(dtv_smc_handle(NULL, req, sizeof(req), ans, sizeof(ans)) == -22);
	CHECK(ans[0] == 0xa5u);
	/* The exact boundaries work. */
	memset(ans, 0, sizeof(ans));
	rc = dtv_smc_handle(&s, req, DTV_SMC_REQ_MIN, ans, DTV_SMC_ANS_MIN);
	CHECK(rc == 0);
	CHECK(ans[DTV_SMC_OFF_RESULT] == DTV_SMC_RESULT_OK);
	CHECK(get_be32(ans + DTV_SMC_OFF_BYTES) == N_EXPECT);
}

static void test_unknown_key(void)
{
	struct fake f;
	struct dtv_smc_state s;
	uint8_t ans[DTV_SMC_WIRE_BYTES];
	uint8_t result;

	fake_reset(&f, &s);
	result = run(&s, ans, K_ZZZZ, DTV_SMC_CMD_GET_INFO, 0u);
	CHECK(result == DTV_SMC_RESULT_NO_KEY);
	CHECK(result != 0u);
	result = run(&s, ans, K_ZZZZ, DTV_SMC_CMD_READ, 0u);
	CHECK(result == DTV_SMC_RESULT_NO_KEY);
	result = run(&s, ans, K_ZZZZ, DTV_SMC_CMD_WRITE, 0u);
	CHECK(result == DTV_SMC_RESULT_NO_KEY); /* unknown key, not "not writable" */
	/* A key that exists only with the fan is unknown while the fan is away. */
	f.fan_present = false;
	result = run(&s, ans, K_F0AC, DTV_SMC_CMD_GET_INFO, 0u);
	CHECK(result == DTV_SMC_RESULT_NO_KEY);
	result = run(&s, ans, K_FNUM, DTV_SMC_CMD_READ, 0u);
	CHECK(result == DTV_SMC_RESULT_NO_KEY);
}

static void test_unknown_command(void)
{
	struct fake f;
	struct dtv_smc_state s;
	uint8_t ans[DTV_SMC_WIRE_BYTES];
	static const uint8_t cmds[] = {0u, 1u, 2u, 3u, 4u, 7u, 10u, 255u};
	uint32_t i;

	fake_reset(&f, &s);
	for (i = 0u; i < sizeof(cmds); i++) {
		uint8_t result = run(&s, ans, K_KEY, cmds[i], 0u);

		CHECK(result == DTV_SMC_RESULT_BAD_COMMAND);
		CHECK(result != 0u);
	}
}

static void test_write_refused(void)
{
	struct fake f;
	struct dtv_smc_state s;
	uint8_t ans[DTV_SMC_WIRE_BYTES];
	uint32_t i;

	fake_reset(&f, &s);
	for (i = 0u; i < N_EXPECT; i++) {
		uint8_t result = run(&s, ans, kExpect[i].code, DTV_SMC_CMD_WRITE, 0u);

		CHECK(result == DTV_SMC_RESULT_NOT_WRITABLE);
		CHECK(result != 0u);
		/* The answer carries no value: the write was refused, not performed. */
		CHECK(get_be32(ans + DTV_SMC_OFF_BYTES) == 0u);
	}
	/* No firmware call was needed to refuse them. */
	CHECK(f.fw_calls == 0u);
}

/* A sensor that cannot be read: the read answers an error, info still works, and the
 * failure and the recovery are each logged once. */
static void test_failed_sensor(void)
{
	struct fake f;
	struct dtv_smc_state s;
	uint8_t ans[DTV_SMC_WIRE_BYTES];
	uint8_t result;
	uint32_t i;

	fake_reset(&f, &s);
	f.temp_rc = -5; /* EIO */
	result = run(&s, ans, K_TP01, DTV_SMC_CMD_READ, 0u);
	CHECK(result == DTV_SMC_RESULT_READ_FAILED);
	CHECK(result != 0u);
	/* Info does not read the sensor. */
	result = run(&s, ans, K_TP01, DTV_SMC_CMD_GET_INFO, 0u);
	CHECK(result == DTV_SMC_RESULT_OK);
	/* The keys that need no sensor still read. */
	result = run(&s, ans, K_KEY, DTV_SMC_CMD_READ, 0u);
	CHECK(result == DTV_SMC_RESULT_OK);
	result = run(&s, ans, K_FNUM, DTV_SMC_CMD_READ, 0u);
	CHECK(result == DTV_SMC_RESULT_OK);
	/* The failure is logged once, not per read. */
	for (i = 0u; i < 5u; i++) {
		f.now_ms += 1000u;
		result = run(&s, ans, K_TP01, DTV_SMC_CMD_READ, 0u);
		CHECK(result == DTV_SMC_RESULT_READ_FAILED);
	}
	CHECK(f.log_lines == 1u);

	/* Malformed replies are not believed either. */
	f.temp_rc = 0;
	f.temp_reply[0] = 1u; /* an answer for another id */
	f.now_ms += 1000u;
	CHECK(run(&s, ans, K_TP01, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_READ_FAILED);
	f.temp_reply[0] = 0u;
	f.temp_reply[1] = 0u; /* zero: what the request held */
	f.now_ms += 1000u;
	CHECK(run(&s, ans, K_TP01, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_READ_FAILED);
	f.temp_reply[1] = 0xffffffffu; /* a dead sensor */
	f.now_ms += 1000u;
	CHECK(run(&s, ans, K_TP01, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_READ_FAILED);
	f.temp_reply[1] = 200000u; /* above the window */
	f.now_ms += 1000u;
	CHECK(run(&s, ans, K_TP01, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_READ_FAILED);
	f.temp_reply[1] = (uint32_t)-50000; /* below it */
	f.now_ms += 1000u;
	CHECK(run(&s, ans, K_TP01, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_READ_FAILED);
	CHECK(f.log_lines == 1u); /* still one line: the same failure, said once */

	/* Recovery: the reads answer again, and the recovery is logged once. */
	set_temp(&f, 45500);
	f.now_ms += 1000u;
	result = run(&s, ans, K_TP01, DTV_SMC_CMD_READ, 0u);
	CHECK(result == DTV_SMC_RESULT_OK);
	CHECK(get_le32(ans + DTV_SMC_OFF_BYTES) == host_f32_bits(45.5f));
	CHECK(f.log_lines == 2u);
	f.now_ms += 1000u;
	CHECK(run(&s, ans, K_TP01, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_OK);
	CHECK(f.log_lines == 2u);
}

/* The cache: at most one firmware call a second, whether it succeeds or fails. */
static void test_temperature_cache(void)
{
	struct fake f;
	struct dtv_smc_state s;
	uint8_t ans[DTV_SMC_WIRE_BYTES];
	uint32_t i;

	fake_reset(&f, &s);
	for (i = 0u; i < 10u; i++) {
		CHECK(run(&s, ans, K_TP01, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_OK);
	}
	CHECK(f.fw_calls == 1u); /* ten reads, one call */
	f.now_ms += 999u;
	CHECK(run(&s, ans, K_TP01, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_OK);
	CHECK(f.fw_calls == 1u); /* still inside the second */
	f.now_ms += 1u;
	CHECK(run(&s, ans, K_TP01, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_OK);
	CHECK(f.fw_calls == 2u); /* a second old: one more call */

	/* A failed attempt is rate-limited the same way. */
	fake_reset(&f, &s);
	f.temp_rc = -5;
	CHECK(run(&s, ans, K_TP01, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_READ_FAILED);
	CHECK(f.fw_calls == 1u);
	f.now_ms += 500u;
	CHECK(run(&s, ans, K_TP01, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_READ_FAILED);
	CHECK(f.fw_calls == 1u); /* no second call inside the second */
	f.now_ms += 500u;
	CHECK(run(&s, ans, K_TP01, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_READ_FAILED);
	CHECK(f.fw_calls == 2u);

	/* The cache survives the wrap of the millisecond clock (unsigned differences). */
	fake_reset(&f, &s);
	f.now_ms = 0xffffff00u;
	CHECK(run(&s, ans, K_TP01, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_OK);
	CHECK(f.fw_calls == 1u);
	f.now_ms = 0x00000080u; /* 0x180 ms later, across the wrap: inside the second */
	CHECK(run(&s, ans, K_TP01, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_OK);
	CHECK(f.fw_calls == 1u);
	f.now_ms = 0x00000400u; /* 0x500 ms later: past the second, one more call */
	CHECK(run(&s, ans, K_TP01, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_OK);
	CHECK(f.fw_calls == 2u);
}

/* The number formats against known values, and a sweep of the whole window. */
static void test_number_formats(void)
{
	struct fake f;
	struct dtv_smc_state s;
	uint8_t ans[DTV_SMC_WIRE_BYTES];
	int32_t mc;
	uint32_t bad = 0u;
	uint32_t exact = 0u;
	uint32_t total = 0u;

	fake_reset(&f, &s);

	/* 'flt ' against the host's own binary32, at known values.  Not 0 or -1 millidegrees:
	 * the firmware's reply for them is 0 or 0xffffffff, the dead-sensor sentinel the core
	 * refuses (as dtv_fan.c does), so those two readings are unreportable by design. */
	static const int32_t known[] = {1, 125, 45500, 100000, 150000, -999, -10000, -40000};
	uint32_t i;

	for (i = 0u; i < sizeof(known) / sizeof(known[0]); i++) {
		uint32_t got, want;

		mc = known[i];
		set_temp(&f, mc);
		f.now_ms += 1000u;
		CHECK(run(&s, ans, K_TP01, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_OK);
		got = get_le32(ans + DTV_SMC_OFF_BYTES);
		want = host_f32_bits((float)((double)mc / 1000.0));
		CHECK(got == want);
		/* 'sp78' against the host's rounding of the same value. */
		CHECK(run(&s, ans, K_TC0D, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_OK);
		{
			long want_raw = lround((double)mc * 256.0 / 1000.0);
			int32_t got_raw = get_be16s(ans + DTV_SMC_OFF_BYTES);

			if (want_raw > 32767) {
				want_raw = 32767;
			}
			if (want_raw < -32768) {
				want_raw = -32768;
			}
			CHECK(got_raw == (int32_t)want_raw);
		}
	}
	/* The clamps: 150 C is 38400 raw, over the int16 the type holds. */
	set_temp(&f, 150000);
	f.now_ms += 1000u;
	CHECK(run(&s, ans, K_TC0D, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_OK);
	CHECK(get_be16s(ans + DTV_SMC_OFF_BYTES) == 32767);
	CHECK(ans[DTV_SMC_OFF_BYTES] == 0x7fu && ans[DTV_SMC_OFF_BYTES + 1u] == 0xffu);

	/* Fan 0's speed, 'flt ' of an integer RPM. */
	f.fan_rpm = 0u;
	CHECK(run(&s, ans, K_F0AC, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_OK);
	CHECK(get_le32(ans + DTV_SMC_OFF_BYTES) == 0u);
	f.fan_rpm = 1u;
	CHECK(run(&s, ans, K_F0AC, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_OK);
	CHECK(get_le32(ans + DTV_SMC_OFF_BYTES) == host_f32_bits(1.0f));
	f.fan_rpm = 3500u;
	CHECK(run(&s, ans, K_F0AC, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_OK);
	CHECK(get_le32(ans + DTV_SMC_OFF_BYTES) == host_f32_bits(3500.0f));
	f.fan_rpm = 16777216u; /* 2^24: exact */
	CHECK(run(&s, ans, K_F0AC, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_OK);
	CHECK(get_le32(ans + DTV_SMC_OFF_BYTES) == host_f32_bits(16777216.0f));
	f.fan_rpm = 16777217u; /* 2^24+1: a rounding tie, one ulp either way is fine */
	CHECK(run(&s, ans, K_F0AC, DTV_SMC_CMD_READ, 0u) == DTV_SMC_RESULT_OK);
	{
		uint32_t got = get_le32(ans + DTV_SMC_OFF_BYTES);
		uint32_t want = host_f32_bits(16777216.0f);
		uint32_t d = got > want ? got - want : want - got;

		CHECK(d <= 2u);
	}

	/* The sweep: every millidegree of the window, 'flt ' within two ulp of the host's
	 * binary32 (the core rounds half-up, the host rounds to even: ties may differ by one),
	 * and 'sp78' within one raw count of the host's rounding. */
	for (mc = DTV_SMC_TEMP_MIN; mc <= DTV_SMC_TEMP_MAX; mc++) {
		uint32_t got, want, d;
		float want_f;
		long want_raw;
		int32_t got_raw;

		if (mc == 0 || mc == -1) {
			continue; /* the sentinel replies: unreportable, see above */
		}
		set_temp(&f, mc);
		f.now_ms += 1000u;
		if (run(&s, ans, K_TP01, DTV_SMC_CMD_READ, 0u) != DTV_SMC_RESULT_OK) {
			bad++;
			continue;
		}
		got = get_le32(ans + DTV_SMC_OFF_BYTES);
		want_f = (float)((double)mc / 1000.0);
		want = host_f32_bits(want_f);
		total++;
		if (want_f == 0.0f) {
			if (got != 0u) {
				bad++;
			}
			continue;
		}
		if (((got ^ want) & 0x80000000u) != 0u) {
			bad++; /* the sign differs */
			continue;
		}
		d = got > want ? got - want : want - got;
		if (d > 2u) {
			bad++;
		} else if (d == 0u) {
			exact++;
		}
		if (run(&s, ans, K_TC0D, DTV_SMC_CMD_READ, 0u) != DTV_SMC_RESULT_OK) {
			bad++;
			continue;
		}
		got_raw = get_be16s(ans + DTV_SMC_OFF_BYTES);
		want_raw = lround((double)mc * 256.0 / 1000.0);
		if (want_raw > 32767) {
			want_raw = 32767;
		}
		if (want_raw < -32768) {
			want_raw = -32768;
		}
		if (got_raw < (int32_t)want_raw - 1 || got_raw > (int32_t)want_raw + 1) {
			bad++;
		}
	}
	CHECK(total ==
	      (uint32_t)(DTV_SMC_TEMP_MAX - DTV_SMC_TEMP_MIN + 1) - 2u); /* sans 0 and -1 */
	CHECK(bad == 0u);
	CHECK(exact > total / 2u); /* most values are exactly rounded, not merely close */
}

/* Without DtvFan there is no fan key at all: the table shrinks and #KEY agrees. */
static void test_fan_absent(void)
{
	struct fake f;
	struct dtv_smc_state s;
	uint8_t ans[DTV_SMC_WIRE_BYTES];
	uint32_t seen[64];
	uint32_t n = 0u;
	uint32_t i;
	uint8_t result = 0u;
	bool ended = false;

	fake_reset(&f, &s);
	f.fan_present = false;
	for (i = 0u; i < 64u; i++) {
		result = run(&s, ans, 0u, DTV_SMC_CMD_GET_INDEX, i);
		if (result == 0xb8u) { /* the byte libSMC turns into -4; see above */
			ended = true;
			break;
		}
		CHECK(result == DTV_SMC_RESULT_OK);
		seen[n++] = get_u32(ans + DTV_SMC_OFF_KEY);
	}
	CHECK(ended);
	CHECK(n == N_EXPECT - 2u); /* no F0Ac, no FNum */
	for (i = 0u; i < n; i++) {
		CHECK(!expected_fan_key(seen[i]));
	}
	CHECK(seen[0] == K_KEY);
	result = run(&s, ans, K_KEY, DTV_SMC_CMD_READ, 0u);
	CHECK(result == DTV_SMC_RESULT_OK);
	CHECK(get_be32(ans + DTV_SMC_OFF_BYTES) == n);
	/* The temperature keys are still there and still read. */
	result = run(&s, ans, K_TP01, DTV_SMC_CMD_READ, 0u);
	CHECK(result == DTV_SMC_RESULT_OK);
}

/* The fan is there but its speed is not known (no tachometer pulse yet): FNum reads, F0Ac
 * answers an error for that read, and its info is still given. */
static void test_fan_speed_unknown(void)
{
	struct fake f;
	struct dtv_smc_state s;
	uint8_t ans[DTV_SMC_WIRE_BYTES];
	uint8_t result;

	fake_reset(&f, &s);
	f.fan_speed_known = false;
	f.fan_rpm = 0u;
	result = run(&s, ans, K_FNUM, DTV_SMC_CMD_READ, 0u);
	CHECK(result == DTV_SMC_RESULT_OK);
	CHECK(ans[DTV_SMC_OFF_BYTES] == 1u);
	result = run(&s, ans, K_F0AC, DTV_SMC_CMD_READ, 0u);
	CHECK(result == DTV_SMC_RESULT_READ_FAILED);
	CHECK(result != 0u);
	result = run(&s, ans, K_F0AC, DTV_SMC_CMD_GET_INFO, 0u);
	CHECK(result == DTV_SMC_RESULT_OK);
	CHECK(get_u32(ans + DTV_SMC_OFF_KEYINFO) == 4u);
	CHECK(get_u32(ans + DTV_SMC_OFF_KEYINFO + 4u) == DTV_SMC_TYPE_FLT);
	/* No firmware call was needed for any of that. */
	CHECK(f.fw_calls == 0u);
	/* When the tachometer sees a pulse, the speed reads. */
	f.fan_speed_known = true;
	f.fan_rpm = 4200u;
	result = run(&s, ans, K_F0AC, DTV_SMC_CMD_READ, 0u);
	CHECK(result == DTV_SMC_RESULT_OK);
	CHECK(get_le32(ans + DTV_SMC_OFF_BYTES) == host_f32_bits(4200.0f));
}

int main(void)
{
	test_enumerate_like_the_daemon();
	test_every_key_info_and_read();
	test_bad_sizes();
	test_unknown_key();
	test_unknown_command();
	test_write_refused();
	test_failed_sensor();
	test_temperature_cache();
	test_number_formats();
	test_fan_absent();
	test_fan_speed_unknown();
	printf("%u checks, %u failed\n", checks, failures);
	return failures != 0u ? 1 : 0;
}
