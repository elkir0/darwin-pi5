/*
 * A fake firmware, for a test of the sysinfo core kexts/DtvGraphics/dtv_sysinfo.c on the host.
 * Built and run by tests/test_dtv_sysinfo.py, which compiles this file with dtv_sysinfo.c
 * under ASan and UBSan.
 *
 * The fake is strict on purpose: it fails the test on what the real firmware call refuses, or
 * on a use that would be a bug -- a tag that is not the gencmd tag, a value buffer that is not
 * the 1024 bytes DtvPlatform.h allows at most, a request whose status word is not 0, a command
 * that is not NUL-terminated inside the value, garbage in the value after the command's NUL
 * (the firmware would parse it as part of the command), a reply string that does not fit.
 *
 * Every check prints one line on failure; the last line is "N checks, F failed".
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_sysinfo.c"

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

/* ---- The fake firmware ---------------------------------------------------------------------- */

struct fake {
	/* What the firmware answers for the next gencmd call. */
	int rc;		   /* what fw_property returns: 0, or an errno (a refused call) */
	uint32_t status;   /* the gencmd status word of the reply */
	const char *reply; /* the response string; NULL: leave the value as it was sent */

	/* What the core sent, captured before the reply is written. */
	uint32_t calls;
	uint32_t tag_last;
	uint32_t bytes_last;
	uint32_t status_word_sent;
	char cmd_sent[DTV_SYSINFO_GENCMD_STR_BYTES];
	bool tail_zero; /* every byte after the command's NUL was zero */

	char log[4096];
};

static int f_fw_property(void *ctx, uint32_t tag, void *value, uint32_t bytes)
{
	struct fake *f = ctx;
	uint32_t *w = value;
	char *str = (char *)&w[1];
	uint32_t i;
	uint32_t n = 0u;

	f->calls++;
	f->tag_last = tag;
	f->bytes_last = bytes;
	/*
	 * The contract is DtvPlatform.h's: `value` is the tag's value alone, the message around
	 * it is the kernel's.
	 */
	if (tag != DTV_SYSINFO_GENCMD_TAG) {
		printf("FAIL %s:%d: tag 0x%08x is not the gencmd tag 0x%08x\n", __func__, __LINE__,
		       tag, DTV_SYSINFO_GENCMD_TAG);
		failures++;
		return -5;
	}
	if (bytes != DTV_SYSINFO_GENCMD_VALUE_BYTES || bytes > 1024u || (bytes & 3u) != 0u) {
		printf("FAIL %s:%d: gencmd value of %u bytes, not the %u the core means to send "
		       "(at most 1024, a multiple of 4)\n",
		       __func__, __LINE__, bytes, DTV_SYSINFO_GENCMD_VALUE_BYTES);
		failures++;
		return -5;
	}
	/* Capture the request before answering: the status word, the command string inside the
	 * value, and the zero tail after its NUL. */
	f->status_word_sent = w[0];
	while (n < DTV_SYSINFO_GENCMD_STR_BYTES && str[n]) {
		++n;
	}
	if (n >= DTV_SYSINFO_GENCMD_STR_BYTES) {
		printf("FAIL %s:%d: the command is not NUL-terminated inside the value\n", __func__,
		       __LINE__);
		failures++;
		return -5;
	}
	memcpy(f->cmd_sent, str, n + 1u);
	f->tail_zero = true;
	for (i = n + 1u; i < bytes - 4u; ++i) {
		if (str[i] != '\0') {
			f->tail_zero = false;
		}
	}
	if (f->rc != 0) {
		return f->rc; /* the firmware refuses or does not answer */
	}
	if (f->reply == NULL) {
		return 0; /* "success", and the value as it was sent */
	}
	{
		size_t rlen = strlen(f->reply);

		if (rlen + 1u > DTV_SYSINFO_GENCMD_STR_BYTES) {
			printf("FAIL %s:%d: the fake's reply of %u bytes does not fit the value\n",
			       __func__, __LINE__, (unsigned)rlen);
			failures++;
			return -5;
		}
		w[0] = f->status;
		memcpy(str, f->reply, rlen + 1u);
	}
	return 0;
}

static void f_log(void *ctx, const char *fmt, ...)
{
	struct fake *f = ctx;
	va_list ap;
	size_t at = strlen(f->log);

	if (at + 512u >= sizeof(f->log)) {
		printf("FAIL %s:%d: the log grew past %u bytes\n", __func__, __LINE__,
		       (unsigned)sizeof(f->log));
		failures++;
		return;
	}
	va_start(ap, fmt);
	vsnprintf(f->log + at, sizeof(f->log) - at, fmt, ap);
	va_end(ap);
}

static uint32_t count_log(const struct fake *f, const char *needle)
{
	uint32_t n = 0u;
	const char *p = f->log;
	size_t len = strlen(needle);

	while ((p = strstr(p, needle)) != NULL) {
		++n;
		p += len;
	}
	return n;
}

static const struct dtv_sysinfo_ops kOps = {f_fw_property, f_log};

static void sys_init(struct fake *f, struct dtv_sysinfo_state *s)
{
	memset(f, 0, sizeof(*f));
	f->reply = "";
	dtv_sysinfo_init(s, &kOps, f);
}

/* ---- The scenarios -------------------------------------------------------------------------- */

static void test_gencmd_request_bytes(void)
{
	struct fake f;
	struct dtv_sysinfo_state s;
	char out[64];
	uint32_t status = 99u;
	char long_cmd[DTV_SYSINFO_GENCMD_STR_BYTES + 8u];
	uint32_t i;

	sys_init(&f, &s);
	f.reply = "data: 0xff";
	CHECK(dtv_sysinfo_gencmd(&s, "readmr 5", out, sizeof(out), &status) == 0);
	CHECK(status == 0u);
	CHECK(strcmp(out, "data: 0xff") == 0);
	/* The request bytes: the gencmd tag, the largest value the firmware call accepts, the
	 * status word 0, the command NUL-terminated inside the value, zeros after it. */
	CHECK(f.calls == 1u);
	CHECK(f.tag_last == 0x00030080u);
	CHECK(f.bytes_last == 1024u);
	CHECK(f.bytes_last == DTV_SYSINFO_GENCMD_VALUE_BYTES);
	CHECK(f.status_word_sent == 0u);
	CHECK(strcmp(f.cmd_sent, "readmr 5") == 0);
	CHECK(f.tail_zero);

	/* A second command; out_status may be NULL. */
	f.reply = "bootloader_version=1";
	CHECK(dtv_sysinfo_gencmd(&s, "bootloader_version", out, sizeof(out), NULL) == 0);
	CHECK(strcmp(f.cmd_sent, "bootloader_version") == 0);
	CHECK(strcmp(out, "bootloader_version=1") == 0);
	/* The answer's status word is passed through. */
	f.status = 7u;
	f.reply = "x";
	CHECK(dtv_sysinfo_gencmd(&s, "readmr 5", out, sizeof(out), &status) == 0);
	CHECK(status == 7u);
	f.status = 0u;
	/* out_len bounds the copy of the response. */
	f.reply = "abcdefgh";
	CHECK(dtv_sysinfo_gencmd(&s, "readmr 5", out, 4u, &status) == 0);
	CHECK(strcmp(out, "abc") == 0);

	/* The boundary: a command of STR_BYTES - 1 chars, with its NUL exactly the string
	 * buffer, is accepted. */
	memset(long_cmd, 'b', DTV_SYSINFO_GENCMD_STR_BYTES - 1u);
	long_cmd[DTV_SYSINFO_GENCMD_STR_BYTES - 1u] = '\0';
	f.reply = "ok";
	CHECK(dtv_sysinfo_gencmd(&s, long_cmd, out, sizeof(out), &status) == 0);
	CHECK(strlen(f.cmd_sent) == DTV_SYSINFO_GENCMD_STR_BYTES - 1u);
	CHECK(f.tail_zero);
	/* One char more does not fit: refused before the call. */
	for (i = 0u; i < sizeof(long_cmd) - 1u; ++i) {
		long_cmd[i] = 'a';
	}
	long_cmd[sizeof(long_cmd) - 1u] = '\0';
	f.calls = 0u;
	CHECK(dtv_sysinfo_gencmd(&s, long_cmd, out, sizeof(out), &status) == DTV_SYSINFO_EINVAL);
	CHECK(f.calls == 0u);
	/* Bad outputs are refused too, without a call. */
	CHECK(dtv_sysinfo_gencmd(&s, "readmr 5", NULL, sizeof(out), &status) == DTV_SYSINFO_EINVAL);
	CHECK(dtv_sysinfo_gencmd(&s, "readmr 5", out, 1u, &status) == DTV_SYSINFO_EINVAL);
	CHECK(dtv_sysinfo_gencmd(&s, NULL, out, sizeof(out), &status) == DTV_SYSINFO_EINVAL);
	CHECK(f.calls == 0u);
	/* A refused call answers its errno. */
	f.rc = -60;
	CHECK(dtv_sysinfo_gencmd(&s, "readmr 5", out, sizeof(out), &status) == -60);
	CHECK(f.calls == 1u);
}

static void test_parse_readmr(void)
{
	uint32_t v = 0xdeadbeefu;

	/* Decimal and hex, with and without spaces after the colon. */
	CHECK(dtv_sysinfo_parse_readmr("data: 255", &v) && v == 255u);
	CHECK(dtv_sysinfo_parse_readmr("data: 0xff", &v) && v == 0xffu);
	CHECK(dtv_sysinfo_parse_readmr("data: 0x13", &v) && v == 0x13u);
	CHECK(dtv_sysinfo_parse_readmr("data:0x06", &v) && v == 6u);
	CHECK(dtv_sysinfo_parse_readmr("data:   0x05", &v) && v == 5u);
	CHECK(dtv_sysinfo_parse_readmr("data: 0XFF", &v) && v == 0xffu);
	CHECK(dtv_sysinfo_parse_readmr("data: 0xAB", &v) && v == 0xabu);
	CHECK(dtv_sysinfo_parse_readmr("data: 0", &v) && v == 0u);
	/* The value after the LAST "data:". */
	CHECK(dtv_sysinfo_parse_readmr("data: 0x01\ndata: 0x06", &v) && v == 6u);
	CHECK(dtv_sysinfo_parse_readmr("readmr 5\ndata: 0x01\n", &v) && v == 1u);
	/* Parsing stops at the first character that is not a digit of the base. */
	CHECK(dtv_sysinfo_parse_readmr("data: 1f", &v) && v == 1u);
	CHECK(dtv_sysinfo_parse_readmr("data: 0xff extra", &v) && v == 0xffu);
	/* 16 bits at most while parsed. */
	CHECK(dtv_sysinfo_parse_readmr("data: 65535", &v) && v == 65535u);
	CHECK(dtv_sysinfo_parse_readmr("data: 0xffff", &v) && v == 0xffffu);
	CHECK(!dtv_sysinfo_parse_readmr("data: 65536", &v));
	CHECK(!dtv_sysinfo_parse_readmr("data: 0x10000", &v));
	/* No "data:", no digit: refused, and out is not written. */
	v = 0xdeadbeefu;
	CHECK(!dtv_sysinfo_parse_readmr("readmr 5", &v) && v == 0xdeadbeefu);
	CHECK(!dtv_sysinfo_parse_readmr("data: ", &v) && v == 0xdeadbeefu);
	CHECK(!dtv_sysinfo_parse_readmr("data: 0x", &v) && v == 0xdeadbeefu);
	CHECK(!dtv_sysinfo_parse_readmr("data: xyz", &v) && v == 0xdeadbeefu);
	CHECK(!dtv_sysinfo_parse_readmr("error=Unknown command", &v) && v == 0xdeadbeefu);
	CHECK(!dtv_sysinfo_parse_readmr("", &v) && v == 0xdeadbeefu);
	CHECK(!dtv_sysinfo_parse_readmr(NULL, &v));
	CHECK(!dtv_sysinfo_parse_readmr("data: 0x01", NULL));
}

static void test_jedec_vendor_names(void)
{
	/* M/ sysinfo_pi5.hpp: jedec_vendor_name, verified against Malum's table. */
	CHECK(strcmp(dtv_sysinfo_jedec_vendor_name(0x01u), "Samsung") == 0);
	CHECK(strcmp(dtv_sysinfo_jedec_vendor_name(0x05u), "Nanya") == 0);
	CHECK(strcmp(dtv_sysinfo_jedec_vendor_name(0x06u), "SK hynix") == 0);
	CHECK(strcmp(dtv_sysinfo_jedec_vendor_name(0x08u), "Winbond") == 0);
	CHECK(strcmp(dtv_sysinfo_jedec_vendor_name(0x09u), "ESMT") == 0);
	CHECK(strcmp(dtv_sysinfo_jedec_vendor_name(0xffu), "Micron") == 0);
	/* Unlisted ids are no name, never a guessed one: 0x13 among them. */
	CHECK(dtv_sysinfo_jedec_vendor_name(0x13u) == NULL);
	CHECK(dtv_sysinfo_jedec_vendor_name(0x00u) == NULL);
	CHECK(dtv_sysinfo_jedec_vendor_name(0x02u) == NULL);
	CHECK(dtv_sysinfo_jedec_vendor_name(0x10000u) == NULL);
}

static void test_read_mr(void)
{
	struct fake f;
	struct dtv_sysinfo_state s;
	uint32_t mr = 0xdeadbeefu;

	/* A good reply: the id, and the request was "readmr 5" with the status word 0. */
	sys_init(&f, &s);
	f.reply = "readmr 5\ndata: 0xff\n";
	CHECK(dtv_sysinfo_read_mr(&s, 5u, &mr));
	CHECK(mr == 0xffu);
	CHECK(strcmp(f.cmd_sent, "readmr 5") == 0);
	CHECK(f.status_word_sent == 0u);
	CHECK(f.tail_zero);

	/* 0x13: a valid id, unlisted -- the vendor table gives it no name. */
	sys_init(&f, &s);
	f.reply = "data: 0x13";
	CHECK(dtv_sysinfo_read_mr(&s, 5u, &mr));
	CHECK(mr == 0x13u);
	CHECK(dtv_sysinfo_jedec_vendor_name(mr) == NULL);

	/* A decimal reply. */
	sys_init(&f, &s);
	f.reply = "data: 6";
	CHECK(dtv_sysinfo_read_mr(&s, 5u, &mr) && mr == 6u);

	/* Above 0xff: refused, said once in the log, out not written. */
	sys_init(&f, &s);
	f.reply = "data: 0x100";
	mr = 0xdeadbeefu;
	CHECK(!dtv_sysinfo_read_mr(&s, 5u, &mr));
	CHECK(mr == 0xdeadbeefu);
	CHECK(count_log(&f, "dtvsysinfo: unexpected 'readmr 5' response: data: 0x100") == 1u);

	/* An "error=" reply: no parsable value, refused and logged. */
	sys_init(&f, &s);
	f.reply = "error=Unknown command";
	CHECK(!dtv_sysinfo_read_mr(&s, 5u, &mr));
	CHECK(count_log(&f, "unexpected 'readmr 5' response") == 1u);

	/* An empty reply: refused and logged. */
	sys_init(&f, &s);
	f.reply = "";
	CHECK(!dtv_sysinfo_read_mr(&s, 5u, &mr));
	CHECK(count_log(&f, "unexpected 'readmr 5' response") == 1u);

	/* The answer's status word is not 0: refused, not logged as unexpected. */
	sys_init(&f, &s);
	f.status = 1u;
	f.reply = "data: 0xff";
	CHECK(!dtv_sysinfo_read_mr(&s, 5u, &mr));
	CHECK(count_log(&f, "unexpected") == 0u);

	/* The call itself is refused (the firmware's errno): refused, quietly. */
	sys_init(&f, &s);
	f.rc = -5;
	f.reply = "data: 0xff";
	CHECK(!dtv_sysinfo_read_mr(&s, 5u, &mr));
	CHECK(count_log(&f, "unexpected") == 0u);

	/* An answer that was never written -- the value as it was sent, so the command string
	 * where the reply should be: not a readmr reply. */
	sys_init(&f, &s);
	f.reply = NULL;
	CHECK(!dtv_sysinfo_read_mr(&s, 5u, &mr));
	CHECK(count_log(&f, "unexpected 'readmr 5' response: readmr 5") == 1u);

	/* mr is a single digit, and out must be given: refused before any call. */
	sys_init(&f, &s);
	f.reply = "data: 0xff";
	CHECK(!dtv_sysinfo_read_mr(&s, 10u, &mr));
	CHECK(!dtv_sysinfo_read_mr(&s, 5u, NULL));
	CHECK(f.calls == 0u);
}

static void test_gencmd_line(void)
{
	struct fake f;
	struct dtv_sysinfo_state s;
	char out[128];

	/* The bootloader version: the first 2 lines, made one line. */
	sys_init(&f, &s);
	f.reply = "2025/01/21 14:32:11\nversion 9d0e4c8b (release)\n";
	CHECK(dtv_sysinfo_gencmd_line(&s, "bootloader_version", 2u, out, sizeof(out)));
	CHECK(strcmp(out, "2025/01/21 14:32:11 version 9d0e4c8b (release)") == 0);
	CHECK(strcmp(f.cmd_sent, "bootloader_version") == 0);

	/* A third line is cut off at the second newline; with lines=3 it is kept. */
	sys_init(&f, &s);
	f.reply = "line one\nline two\nline three\n";
	CHECK(dtv_sysinfo_gencmd_line(&s, "cmd", 2u, out, sizeof(out)));
	CHECK(strcmp(out, "line one line two") == 0);
	sys_init(&f, &s);
	f.reply = "line one\nline two\nline three\n";
	CHECK(dtv_sysinfo_gencmd_line(&s, "cmd", 3u, out, sizeof(out)));
	CHECK(strcmp(out, "line one line two line three") == 0);

	/* A "Copyright" line is dropped (M/ one_line). */
	sys_init(&f, &s);
	f.reply = "2025/01/21 14:32:11\nCopyright (c) 2025 Raspberry Pi Ltd\nversion abc "
		  "(release)\n";
	CHECK(dtv_sysinfo_gencmd_line(&s, "bootloader_version", 3u, out, sizeof(out)));
	CHECK(strcmp(out, "2025/01/21 14:32:11 version abc (release)") == 0);

	/* Whitespace collapses: runs of spaces, tabs and carriage returns. */
	sys_init(&f, &s);
	f.reply = "a  b\tc\r\nd\n";
	CHECK(dtv_sysinfo_gencmd_line(&s, "cmd", 2u, out, sizeof(out)));
	CHECK(strcmp(out, "a b c d") == 0);

	/* An "error=" reply, an empty reply, a nonzero status word, a refused call. */
	sys_init(&f, &s);
	f.reply = "error=Unknown command";
	CHECK(!dtv_sysinfo_gencmd_line(&s, "cmd", 2u, out, sizeof(out)));
	sys_init(&f, &s);
	f.reply = "";
	CHECK(!dtv_sysinfo_gencmd_line(&s, "cmd", 2u, out, sizeof(out)));
	sys_init(&f, &s);
	f.status = 1u;
	f.reply = "data: 0xff";
	CHECK(!dtv_sysinfo_gencmd_line(&s, "cmd", 2u, out, sizeof(out)));
	sys_init(&f, &s);
	f.rc = -60;
	f.reply = "line one\nline two\n";
	CHECK(!dtv_sysinfo_gencmd_line(&s, "cmd", 2u, out, sizeof(out)));
	/* A bad out is refused without a call. */
	sys_init(&f, &s);
	CHECK(!dtv_sysinfo_gencmd_line(&s, "cmd", 2u, NULL, sizeof(out)));
	CHECK(!dtv_sysinfo_gencmd_line(&s, "cmd", 2u, out, 0u));
	CHECK(f.calls == 0u);
}

static void test_one_line(void)
{
	char out[64];

	dtv_sysinfo_one_line("hello", out, sizeof(out));
	CHECK(strcmp(out, "hello") == 0);
	dtv_sysinfo_one_line("a\nb\n", out, sizeof(out));
	CHECK(strcmp(out, "a b") == 0);
	/* A "Copyright" line is dropped, wherever it is. */
	dtv_sysinfo_one_line("Copyright (c) x\nversion 1\n", out, sizeof(out));
	CHECK(strcmp(out, "version 1") == 0);
	dtv_sysinfo_one_line("version 1\nCopyright (c) x\n", out, sizeof(out));
	CHECK(strcmp(out, "version 1") == 0);
	/* Whitespace: runs collapse, tabs and carriage returns are spaces, no leading space. */
	dtv_sysinfo_one_line("  spaced   out  ", out, sizeof(out));
	CHECK(strcmp(out, "spaced out") == 0);
	dtv_sysinfo_one_line("a\tb\rc", out, sizeof(out));
	CHECK(strcmp(out, "a b c") == 0);
	/* NULL and empty input, and a bounded out. */
	dtv_sysinfo_one_line(NULL, out, sizeof(out));
	CHECK(strcmp(out, "") == 0);
	dtv_sysinfo_one_line("", out, sizeof(out));
	CHECK(strcmp(out, "") == 0);
	dtv_sysinfo_one_line("abcdefgh", out, 5u);
	CHECK(strcmp(out, "abcd") == 0);
	/* A NULL out or a zero length writes nothing, and must not crash. */
	dtv_sysinfo_one_line("abc", NULL, sizeof(out));
	dtv_sysinfo_one_line("abc", out, 0u);
}

int main(void)
{
	test_gencmd_request_bytes();
	test_parse_readmr();
	test_jedec_vendor_names();
	test_read_mr();
	test_gencmd_line();
	test_one_line();
	printf("%u checks, %u failed\n", checks, failures);
	return failures != 0u ? 1 : 0;
}
