/*
 * dtv_sysinfo.h: what System Information and user space read about the machine, in darwin-pi5:
 * the core of DtvSysInfo (see dtv_sysinfo.c for the sources and what is ported, and
 * kexts/README.md for how a driver is made here).
 *
 * The core is C11 with no kernel header: the same file is built in the kext (by DtvSysInfo.cpp)
 * and on the host over a fake firmware (tests/dtv_sysinfo_host.c).  It allocates nothing of its
 * own, has no floating point, no recursion and no VLA, and keeps its state in a struct the
 * caller owns.  Which registry entry gets which property is the shell's work, not this core's.
 */

#ifndef DTV_SYSINFO_H
#define DTV_SYSINFO_H

#include <stdbool.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* The gencmd property tag (M/ board_info.hpp: kTagGetGencmdResult). */
#define DTV_SYSINFO_GENCMD_TAG 0x00030080u
/* The firmware board revision tag (Raspberry Pi Mailbox property interface). */
#define DTV_SYSINFO_BOARD_REV_TAG 0x00010002u

/*
 * Decoded fields of a Raspberry Pi new-style board revision (bit 23 set; official Raspberry Pi
 * revision-codes specification).  Note that `maker` (bits [19:16]) is the board factory (e.g.
 * Sony UK), NOT the SDRAM chip manufacturer; the SDRAM chip maker comes from LPDDR4 mode
 * register MR5 via `readmr 5` (`dtv_sysinfo_read_mr`).
 */
struct dtv_sysinfo_board {
	uint32_t raw;	    /* raw revision word, e.g. 0xd04171 */
	uint32_t mem_mib;   /* installed RAM in MiB: 256 << ((raw >> 20) & 7), up to 16384 */
	uint32_t type;	    /* model code bits [11:4]: 0x17 Pi 5, 0x18 CM5, 0x19 Pi 500, 0x1a CM5L */
	uint32_t processor; /* processor code bits [15:12]: 4 = BCM2712 */
	uint32_t pcb_rev;   /* PCB revision minor digit bits [3:0] */
	const char *model;  /* human name of `type`, or NULL if unlisted */
	const char *maker;  /* board factory name for bits [19:16], or NULL if unlisted */
};

/*
 * The most one firmware property call carries (DtvPlatform.h: `bytes` is a multiple of 4, at
 * most 1024; the kernel's dtv_fw_mbox_property refuses more).  Malum's gencmd value is 1028
 * bytes -- a status word and a 1024-byte string (M/ board_info.hpp: kGencmdValueBytes) -- four
 * bytes over what our call accepts, so the string here is 1020: enough for both responses this
 * core reads (readmr's is a few bytes, bootloader_version's first two lines).
 */
#define DTV_SYSINFO_GENCMD_VALUE_BYTES 1024u
#define DTV_SYSINFO_GENCMD_STR_BYTES (DTV_SYSINFO_GENCMD_VALUE_BYTES - 4u)

/* Return codes: 0, or the negative of a Darwin errno (bsd/sys/errno.h). */
#define DTV_SYSINFO_OK 0
#define DTV_SYSINFO_EINVAL (-22)

/*
 * What the core needs of the board.  None of them is called from a hard interrupt.
 */
struct dtv_sysinfo_ops {
	/*
	 * One property call of the firmware (DtvPlatform.h): `value` holds the request's `bytes`
	 * and receives the answer; the message around the value is the kernel's.  Serialized and
	 * bounded by the kernel (half a second at most).  Answers 0 or an errno value.
	 */
	int (*fw_property)(void *ctx, uint32_t tag, void *value, uint32_t bytes);
	void (*log)(void *ctx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
};

struct dtv_sysinfo_state {
	const struct dtv_sysinfo_ops *ops;
	void *ctx;
	/* The gencmd value buffer: the status word, then the command/response string. */
	uint32_t value[DTV_SYSINFO_GENCMD_VALUE_BYTES / 4u];
};

void dtv_sysinfo_init(struct dtv_sysinfo_state *s, const struct dtv_sysinfo_ops *ops, void *ctx);

/*
 * One gencmd call (M/ vc_mailbox.cpp: gencmd; M/ board_info.hpp: build_gencmd_request and
 * parse_gencmd_reply).  The value is a status word then the NUL-terminated command; the answer
 * is a status word then the response string.  Returns DTV_SYSINFO_OK with the response copied
 * to `out` (NUL-terminated) and the answer's status word in `*out_status` when out_status is
 * not NULL, or the negative of an errno: DTV_SYSINFO_EINVAL for a command that does not fit
 * the string buffer (or a bad out), otherwise what fw_property answered.
 */
int dtv_sysinfo_gencmd(struct dtv_sysinfo_state *s, const char *cmd, char *out, uint32_t out_len,
		       uint32_t *out_status);

/*
 * The value after the last "data:" of a readmr response, decimal or 0x-hex (M/
 * sysinfo_pi5.hpp: parse_readmr).  False when there is no "data:", no digit, or the value
 * grows past 16 bits while parsed.
 */
bool dtv_sysinfo_parse_readmr(const char *resp, uint32_t *out);

/*
 * readmr `mr`, the JEDEC manufacturer id of the LPDDR4X (M/ sysinfo_pi5.cpp: read_mr; mr is a
 * single digit, as Malum's command construction allows).  True with the id (0..0xff) in `*out`,
 * or false: the call failed, the answer's status word is not 0, the response has no parsable
 * value, or the value is above 0xff.
 */
bool dtv_sysinfo_read_mr(struct dtv_sysinfo_state *s, uint32_t mr, uint32_t *out);

/*
 * The JEDEC LPDDR manufacturer ids (MR5) of the SDRAM makers, per JESD209 and the vendors'
 * datasheets (M/ sysinfo_pi5.hpp: jedec_vendor_name).  NULL for an id not listed: it is
 * published as an id only, never as a guessed name.
 */
const char *dtv_sysinfo_jedec_vendor_name(uint32_t id);

/*
 * The first `lines` lines of a gencmd response as one line (M/ sysinfo_pi5.cpp: gencmd_line,
 * over sysinfo_pi5.hpp: one_line).  False when the call failed, the answer's status word is
 * not 0, the response is empty or begins with "error=", or nothing remains; the "Copyright"
 * lines are dropped and the whitespace collapsed.
 */
bool dtv_sysinfo_gencmd_line(struct dtv_sysinfo_state *s, const char *cmd, uint32_t lines,
			     char *out, uint32_t out_len);

/* Multi-line gencmd output as one line (M/ sysinfo_pi5.hpp: one_line). */
void dtv_sysinfo_one_line(const char *in, char *out, uint32_t out_len);

/*
 * Decode a Raspberry Pi new-style board revision word (bit 23 set): installed RAM size in MiB
 * (256 MiB << code for codes 0..6, i.e. 256 MiB..16384 MiB), PCB manufacturer, processor, model
 * and PCB revision.  False for 0, old-style codes (bit 23 clear), or reserved memory code 7.
 */
bool dtv_sysinfo_decode_board_rev(uint32_t rev, struct dtv_sysinfo_board *out);

/*
 * Query GET_BOARD_REVISION (0x00010002) through ops->fw_property and decode it.
 */
bool dtv_sysinfo_read_board_rev(struct dtv_sysinfo_state *s, struct dtv_sysinfo_board *out);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_SYSINFO_H */
