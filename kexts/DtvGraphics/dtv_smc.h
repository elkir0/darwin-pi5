/*
 * The SMC of the Raspberry Pi 5 in darwin-pi5: a core that answers as an SMC whose keys are
 * the few sensors this board really has, so that libSMC's enumeration ends and Mac tools can
 * read them.  See dtv_smc.c for the protocol and its sources.
 *
 * The protocol (the parameter structure, the selector, the commands, the number formats) is
 * ported from Project Malum 95b707d, malum-kext/smc_keys.hpp and smc_pi5.cpp (MIT):
 *   "Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission."
 * That line and the MIT notice stay with the ported parts (the fourcc, the binary32 and sp78
 * encoders).  Two of Malum's constants are WRONG for this Mac's libSMC and are corrected
 * here against the binary (dtv_smc.c quotes the addresses): the result byte that
 * SMCGetKeyFromIndex turns into -4 is 0xb8, not Malum's 0x84, and the structure is 168
 * bytes, not 80.
 *
 * The core is C11 with no kernel header: the same file is built in the kext (by DtvSMC.cpp)
 * and on the host over a fake firmware and a fake fan (tests/dtv_smc_host.c).  It allocates
 * nothing of its own, has no floating point, no recursion and no VLA, and keeps its state in
 * a struct the caller owns.  It reaches the board only through struct dtv_smc_ops.
 */

#ifndef DTV_SMC_H
#define DTV_SMC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* ---- The wire structure, as this Mac's libSMC sends it -------------------------------------- */
/*
 * Offsets in the 168-byte parameter structure, each verified in the disassembly of this Mac's
 * /usr/lib/libSMC.dylib (arm64e, dyld shared cache; libSMC __TEXT at 0x1958CB000):
 *   key           u32 @ 0   (_SMCGetKeyInfo 0x1958CCD44: str w1,[sp,#0xb0] with the input at
 *                            sp+0xb0)
 *   keyInfo       @ 28      dataSize u32 @ 28, dataType u32 @ 32, dataAttributes u8 @ 36
 *                           (_SMCGetKeyInfo 0x1958CCD7C: ldp w8,w20,[sp,#0x1c]; 0x1958CCDC8:
 *                            ldrb w10,[sp,#0x24])
 *   result        u8  @ 40  (_SMCGetKeyFromIndex 0x1958CD08C: ldrb w8,[sp,#0x28])
 *   status        u8  @ 41
 *   data8         u8  @ 42  the command (_SMCGetKeyFromIndex 0x1958CD048: strb w8,[sp,#0xda]
 *                            with the input at sp+0xb0)
 *   data32        u32 @ 44  the index (_SMCGetKeyFromIndex 0x1958CD03C: str w1,[sp,#0xdc])
 *   bytes         @ 48      the value (_SMCReadKeyWithKnownSize 0x1958CD18C: add x1,x8,#0x30)
 *
 * _SMCKextCall (0x1958CC744) passes selector 2 with inputStructSize 0xa8 and outputStructSize
 * 0xa8 (mov w8,#0xa8; mov w3,#0xa8): the structure is 168 bytes and bytes[] is 120 wide
 * (48 + 120 = 168), which is why _SMCKextCall refuses an input dataSize of 121 or more
 * (0x1958CC764: cmp w20,#0x79).  Malum's 80-byte structure is the old layout; the first 80
 * bytes keep the same offsets here.
 */
#define DTV_SMC_OFF_KEY 0u
#define DTV_SMC_OFF_KEYINFO 28u
#define DTV_SMC_OFF_RESULT 40u
#define DTV_SMC_OFF_DATA8 42u
#define DTV_SMC_OFF_DATA32 44u
#define DTV_SMC_OFF_BYTES 48u
#define DTV_SMC_WIRE_BYTES 168u /* what this libSMC sends and expects back */

/* Every field the core reads ends at offset 48, and every answer it writes ends at 48 + 4
 * (the widest value is 4 bytes): these are the sizes the core refuses to work below. */
#define DTV_SMC_REQ_MIN 48u
#define DTV_SMC_ANS_MIN (DTV_SMC_OFF_BYTES + 4u)

/* The commands, in data8 (libSMC: read 5, write 6, getKeyFromIndex 8, getKeyInfo 9). */
#define DTV_SMC_CMD_READ 5u
#define DTV_SMC_CMD_WRITE 6u
#define DTV_SMC_CMD_GET_INDEX 8u
#define DTV_SMC_CMD_GET_INFO 9u

/* ---- The result byte ------------------------------------------------------------------------ */
/*
 * What the driver answers in result@40, and what this Mac's libSMC makes of it:
 *   0x00  success, everywhere.
 *   0xb8  an index past the end.  In _SMCGetKeyFromIndex ONLY this byte
 *         becomes -4 (0x1958CD094: cmp w8,#0xb8; 0x1958CD09C: mov w8,#0xfc) -- every other
 *         nonzero byte becomes -3 (0x1958CD0B0: mov w8,#0xfd).  That -4 is what ends
 *         PowerlogLiteOperators' enumeration loop; Malum's 0x84 would be answered -3 and the
 *         loop would never end.  Everywhere else (info, read, write) any nonzero byte is -3.
 *   0x86  a write to a key that exists: refused, read-only (Malum's not-writable byte; any
 *         nonzero byte would do, libSMC maps them all to -3 on the write path).
 *   0x84  no such key: what the SMC of a Mac answers to the info of a key it does not have
 *         (asked on 2026-12-22, macOS 27; the same Mac answers 0xb8 to an index past the end).
 *         Ours also says it for a key whose value cannot be read just now (the firmware did
 *         not answer, or the fan's speed is not known).
 *   0x01  a command byte the core does not know.
 */
#define DTV_SMC_RESULT_OK 0x00u
#define DTV_SMC_RESULT_PAST_END 0xb8u
#define DTV_SMC_RESULT_NO_KEY 0x84u
#define DTV_SMC_RESULT_NOT_WRITABLE 0x86u
#define DTV_SMC_RESULT_READ_FAILED 0x84u
#define DTV_SMC_RESULT_BAD_COMMAND 0x01u

/* The data types, as fourcc u32 with the first character in the top byte (libSMC's
 * _SMCGetTypeDescriptionForNumericType compares rev(dataType) against 0x20746c66 for
 * 'flt ', 0x1958CCE18-0x1958CCE24). */
#define DTV_SMC_FOURCC(a, b, c, d)                                                                 \
	(((uint32_t)(uint8_t)(a) << 24) | ((uint32_t)(uint8_t)(b) << 16) |                         \
	 ((uint32_t)(uint8_t)(c) << 8) | (uint32_t)(uint8_t)(d))
#define DTV_SMC_TYPE_FLT DTV_SMC_FOURCC('f', 'l', 't', ' ')  /* LE binary32, 4 bytes */
#define DTV_SMC_TYPE_SP78 DTV_SMC_FOURCC('s', 'p', '7', '8') /* BE signed raw/256, 2 bytes */
#define DTV_SMC_TYPE_UI32 DTV_SMC_FOURCC('u', 'i', '3', '2') /* BE unsigned, 4 bytes */
#define DTV_SMC_TYPE_UI8 DTV_SMC_FOURCC('u', 'i', '8', ' ')  /* unsigned, 1 byte */

/* dataAttributes: 0x80 readable (Malum's kSmcAttrReadable).  Bit 2 (0x04) selects the
 * endianness of fixed-point types in libSMC's parser, so it stays clear on the sp78 keys,
 * which are big-endian; Malum sets 0x84 on F0Ac, a 'flt ' key where the bit is not
 * consulted, and this core keeps that. */
#define DTV_SMC_ATTR_READABLE 0x80u
#define DTV_SMC_ATTR_FAN_RPM 0x84u

/* ---- What the core needs of the board ---------------------------------------------------------
 */
/*
 * fw_property answers 0 or the negative of a Darwin errno; it is one firmware property call
 * (DtvPlatform.h), serialized and bounded by the kernel.  now_ms wraps: every duration is a
 * difference.  fan fills what DtvFan already knows -- present is false when dtvfan is off or
 * the fan core is not running (there is then no fan key at all), speed_known is false when
 * the tachometer has never seen a pulse, and rpm is then not a speed.  None of them is called
 * from a hard interrupt.  log's lines begin with "dtv smc: ".
 */
struct dtv_smc_ops {
	int (*fw_property)(void *ctx, uint32_t tag, void *value, uint32_t bytes);
	uint32_t (*now_ms)(void *ctx);
	void (*fan)(void *ctx, bool *present, bool *speed_known, uint32_t *rpm);
	void (*log)(void *ctx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
};

struct dtv_smc_state {
	const struct dtv_smc_ops *ops;
	void *ctx;

	/* The temperature cache: the firmware is asked at most once a second, whether the
	 * last attempt succeeded or not, so a burst of reads never waits on it twice inside
	 * the second.  temp_at_ms is the last ATTEMPT, temp_valid whether it succeeded,
	 * temp_tried whether there has been one at all (the first read always asks). */
	int32_t temp_millic;
	uint32_t temp_at_ms;
	bool temp_valid;
	bool temp_tried;
	bool temp_ever_failed;	    /* the failure was logged once */
	bool temp_recovered_logged; /* the recovery was logged once */
};

/* Sets the state up.  The caller zeroes it first (or it is a fresh instance's member). */
void dtv_smc_init(struct dtv_smc_state *s, const struct dtv_smc_ops *ops, void *ctx);

/*
 * One request, one answer.  req holds req_bytes of the wire structure (at least
 * DTV_SMC_REQ_MIN, or -22 is returned and nothing is written); ans holds ans_bytes (at
 * least DTV_SMC_ANS_MIN, or -22).  The answer is zeroed first, then filled: the result byte
 * at DTV_SMC_OFF_RESULT always says how it went.  Returns 0 for a well-formed request,
 * whatever the result byte says, and -22 (the negative of EINVAL) for a size or pointer the
 * core refuses -- the shell answers kIOReturnBadArgument then.
 */
int dtv_smc_handle(struct dtv_smc_state *s, const uint8_t *req, size_t req_bytes, uint8_t *ans,
		   size_t ans_bytes);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_SMC_H */
