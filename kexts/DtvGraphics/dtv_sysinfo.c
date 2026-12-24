/*
 * dtv_sysinfo.c: the core of DtvSysInfo (see dtv_sysinfo.h) -- the pure parts of what System
 * Information reads about the machine: the gencmd request and its reply, parse_readmr, the
 * JEDEC vendor table, and the first lines of a response made one line.
 *
 * Ported from Project Malum b576465, malum-kext/sysinfo_pi5.cpp and sysinfo_pi5.hpp (MIT
 * License, Copyright (c) 2026 cam396), which names:
 *   "Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission."
 * Ported: read_mr, gencmd_line, parse_readmr, jedec_vendor_name, one_line, str_eq_prefix, and
 * the gencmd value layout of malum-kext/board_info.hpp (build_gencmd_request,
 * parse_gencmd_reply) with vc_mailbox.cpp (gencmd).  NOT ported: Malum's kernel plumbing (it
 * hooks Apple's binary through vma2_kpi.hpp and runs its own mailbox transaction); here the
 * firmware call is dtv_platform_fw_property (DtvPlatform.h), which builds the property message
 * around the value, checks that the firmware answered the tag, and hands the whole value back.
 * Two consequences, both checked by the host test:
 *   - Malum's value buffer is 1028 bytes (4 status + 1024 string); our call accepts at most
 *     1024 (dtv_fw_mbox.c), so the string buffer here is 1020.
 *   - Our kernel sets the request length to the whole value, where Malum sends 0; the command
 *     is NUL-terminated inside the value either way, which is what the firmware parses.
 *
 * The registry publishing (which entry gets which property) is the shell's, DtvSysInfo.cpp.
 */

#include "dtv_sysinfo.h"

#include <string.h>

/* M/ sysinfo_pi5.hpp: str_eq_prefix. */
static bool str_eq_prefix(const char *s, const char *prefix)
{
	for (; *prefix; ++s, ++prefix) {
		if (*s != *prefix) {
			return false;
		}
	}
	return true;
}

void dtv_sysinfo_init(struct dtv_sysinfo_state *s, const struct dtv_sysinfo_ops *ops, void *ctx)
{
	s->ops = ops;
	s->ctx = ctx;
	memset(s->value, 0, sizeof(s->value));
}

int dtv_sysinfo_gencmd(struct dtv_sysinfo_state *s, const char *cmd, char *out, uint32_t out_len,
		       uint32_t *out_status)
{
	uint32_t len = 0u;
	uint32_t i;
	char *str;
	int rc;

	if (out != NULL && out_len > 0u) {
		out[0] = '\0';
	}
	if (cmd == NULL || out == NULL || out_len < 2u) {
		return DTV_SYSINFO_EINVAL;
	}
	/* M/ board_info.hpp: build_gencmd_request -- the command and its NUL must fit. */
	while (cmd[len]) {
		if (len + 1u >= DTV_SYSINFO_GENCMD_STR_BYTES) {
			return DTV_SYSINFO_EINVAL;
		}
		++len;
	}
	/*
	 * The request: the status word 0, then the command.  The rest stays zero, so the answer's
	 * string ends at a NUL whatever the firmware writes.
	 */
	memset(s->value, 0, sizeof(s->value));
	str = (char *)&s->value[1];
	for (i = 0u; i < len; ++i) {
		str[i] = cmd[i];
	}
	rc = s->ops->fw_property(s->ctx, DTV_SYSINFO_GENCMD_TAG, s->value,
				 DTV_SYSINFO_GENCMD_VALUE_BYTES);
	if (rc != 0) {
		return rc;
	}
	if (out_status != NULL) {
		*out_status = s->value[0];
	}
	/* M/ board_info.hpp: parse_gencmd_reply -- the response string, bounded. */
	for (i = 0u; i + 1u < out_len && i < DTV_SYSINFO_GENCMD_STR_BYTES && str[i]; ++i) {
		out[i] = str[i];
	}
	out[i] = '\0';
	return DTV_SYSINFO_OK;
}

bool dtv_sysinfo_parse_readmr(const char *resp, uint32_t *out)
{
	/* M/ sysinfo_pi5.hpp: parse_readmr. */
	const char *data = NULL;
	const char *p;
	uint32_t base = 10u;
	uint32_t v = 0u;
	bool any = false;

	if (resp == NULL || out == NULL) {
		return false;
	}
	/* The value after the LAST "data:". */
	for (p = resp; *p; ++p) {
		if (str_eq_prefix(p, "data:")) {
			data = p + 5;
		}
	}
	if (data == NULL) {
		return false;
	}
	while (*data == ' ') {
		++data;
	}
	if (data[0] == '0' && (data[1] == 'x' || data[1] == 'X')) {
		base = 16u;
		data += 2;
	}
	for (;; ++data) {
		uint32_t d;
		char c = *data;

		if (c >= '0' && c <= '9') {
			d = (uint32_t)(c - '0');
		} else if (base == 16u && c >= 'a' && c <= 'f') {
			d = (uint32_t)(c - 'a' + 10);
		} else if (base == 16u && c >= 'A' && c <= 'F') {
			d = (uint32_t)(c - 'A' + 10);
		} else {
			break;
		}
		v = v * base + d;
		any = true;
		if (v > 0xffffu) {
			return false;
		}
	}
	if (!any) {
		return false;
	}
	*out = v;
	return true;
}

bool dtv_sysinfo_read_mr(struct dtv_sysinfo_state *s, uint32_t mr, uint32_t *out)
{
	/* M/ sysinfo_pi5.cpp: read_mr -- "readmr 0" with the digit replaced. */
	char cmd[] = "readmr 0";
	char resp[160];
	uint32_t status = 1u;
	uint32_t v = 0u;

	if (mr > 9u || out == NULL) {
		return false;
	}
	cmd[7] = (char)('0' + mr);
	if (dtv_sysinfo_gencmd(s, cmd, resp, sizeof(resp), &status) != 0 || status != 0u) {
		return false;
	}
	if (!dtv_sysinfo_parse_readmr(resp, &v) || v > 0xffu) {
		s->ops->log(s->ctx, "dtvsysinfo: unexpected '%s' response: %s\n", cmd, resp);
		return false;
	}
	*out = v;
	return true;
}

const char *dtv_sysinfo_jedec_vendor_name(uint32_t id)
{
	/* M/ sysinfo_pi5.hpp: jedec_vendor_name. */
	switch (id) {
	case 0x01u:
		return "Samsung";
	case 0x05u:
		return "Nanya";
	case 0x06u:
		return "SK hynix";
	case 0x08u:
		return "Winbond";
	case 0x09u:
		return "ESMT";
	case 0xffu:
		return "Micron";
	default:
		return NULL;
	}
}

void dtv_sysinfo_one_line(const char *in, char *out, uint32_t out_len)
{
	/* M/ sysinfo_pi5.hpp: one_line -- drop the "Copyright" lines, collapse whitespace. */
	uint32_t o = 0u;
	bool space = false;
	const char *line = in;

	if (out == NULL || out_len == 0u) {
		return;
	}
	if (in == NULL) {
		out[0] = '\0';
		return;
	}
	while (*line && o + 1u < out_len) {
		const char *end = line;
		const char *p;

		while (*end && *end != '\n') {
			++end;
		}
		if (!str_eq_prefix(line, "Copyright")) {
			for (p = line; p < end && o + 1u < out_len; ++p) {
				char c = (*p == '\t' || *p == '\r') ? ' ' : *p;

				if (c == ' ') {
					space = (o != 0u);
					continue;
				}
				if (space && o + 2u < out_len) {
					out[o++] = ' ';
				}
				space = false;
				out[o++] = c;
			}
			space = (o != 0u);
		}
		line = *end ? end + 1 : end;
	}
	out[o] = '\0';
}

bool dtv_sysinfo_gencmd_line(struct dtv_sysinfo_state *s, const char *cmd, uint32_t lines,
			     char *out, uint32_t out_len)
{
	/* M/ sysinfo_pi5.cpp: gencmd_line. */
	char resp[512];
	uint32_t status = 1u;
	uint32_t n = 0u;
	char *p;

	if (out == NULL || out_len == 0u) {
		return false;
	}
	out[0] = '\0';
	if (dtv_sysinfo_gencmd(s, cmd, resp, sizeof(resp), &status) != 0 || status != 0u ||
	    resp[0] == '\0') {
		return false;
	}
	if (str_eq_prefix(resp, "error=")) {
		return false;
	}
	/* The first `lines` lines: cut at the `lines`-th newline. */
	for (p = resp; *p; ++p) {
		if (*p == '\n' && ++n == lines) {
			*p = '\0';
			break;
		}
	}
	dtv_sysinfo_one_line(resp, out, out_len);
	return out[0] != '\0';
}

static const char *board_maker_name(uint32_t code)
{
	/* Official Raspberry Pi new-style revision codes, bits [19:16]. */
	switch (code) {
	case 0u:
		return "Sony UK";
	case 1u:
		return "Egoman";
	case 2u:
	case 4u:
		return "Embest";
	case 3u:
		return "Sony Japan";
	case 5u:
		return "Stadium";
	default:
		return NULL;
	}
}

static const char *board_model_name(uint32_t type)
{
	/* Official Raspberry Pi new-style revision codes, bits [11:4] (BCM2712 family). */
	switch (type) {
	case 0x17u:
		return "Raspberry Pi 5";
	case 0x18u:
		return "Compute Module 5";
	case 0x19u:
		return "Raspberry Pi 500";
	case 0x1au:
		return "Compute Module 5 Lite";
	default:
		return NULL;
	}
}

bool dtv_sysinfo_decode_board_rev(uint32_t rev, struct dtv_sysinfo_board *out)
{
	uint32_t mem_code;

	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	if ((rev & (1u << 23)) == 0u) {
		return false;
	}
	mem_code = (rev >> 20) & 7u;
	if (mem_code > 6u) {
		return false; /* 0..6 cover 256 MiB..16384 MiB; 7 is unassigned */
	}
	out->raw = rev;
	out->mem_mib = 256u << mem_code;
	out->type = (rev >> 4) & 0xffu;
	out->processor = (rev >> 12) & 0xfu;
	out->pcb_rev = rev & 0xfu;
	out->model = board_model_name(out->type);
	out->maker = board_maker_name((rev >> 16) & 0xfu);
	return true;
}

bool dtv_sysinfo_read_board_rev(struct dtv_sysinfo_state *s, struct dtv_sysinfo_board *out)
{
	uint32_t rev = 0u;

	if (s == NULL || s->ops == NULL || s->ops->fw_property == NULL || out == NULL) {
		return false;
	}
	if (s->ops->fw_property(s->ctx, DTV_SYSINFO_BOARD_REV_TAG, &rev, sizeof(rev)) != 0 ||
	    rev == 0u) {
		return false;
	}
	return dtv_sysinfo_decode_board_rev(rev, out);
}
