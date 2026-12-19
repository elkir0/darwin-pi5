/*
 * A fake SD Host Controller and a fake SD card, for a test of bsd/dev/dtv_sdhci.c
 * on the host of the development: QEMU models neither the controller of the
 * BCM2712 nor a card.  Built and run by tests/test_dtv_sdhci.py, from the patches.
 *
 * The fake answers the registers of the specification 3.00 the driver uses,
 * with the semantics the driver relies on: a bit of the status is read only
 * when its status is enabled, a command takes polls, a block arrives polls
 * after CMD17, the interrupt of the controller calls the handler when a
 * signal is enabled.  The card is a state machine small enough to read.
 */

#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_sdhci.c"

#define FAKE_BASE_CLOCK_HZ      200000000u
/* The Capabilities register the firmware of the Pi 5 leaves in the controller. */
#define FAKE_CAPABILITIES       0x55eec832u
/* A card of 30520 x 512 KiB: 30519 is C_SIZE. */
#define FAKE_C_SIZE             30519u
#define FAKE_RCA                0x1234u

/* The card states of the card specification, Figure 4-1 and Figure 4-13. */
enum { FAKE_IDLE, FAKE_READY, FAKE_IDENT, FAKE_STBY, FAKE_TRAN, FAKE_DATA };

/* The commands and reads the fake is asked, in order. */
#define FAKE_MAX_COMMANDS       1024
#define FAKE_MAX_READS          256

struct fake {
	struct dtv_sdhci_host host;
	uint8_t         regs[DTV_SDHCI_REGISTERS_SIZE];
	uint16_t        normal, error;      /* the status before the enables */
	unsigned int    inflight;           /* polls before the command completes */
	unsigned int    busy_polls;         /* polls before the busy of an R1b ends */
	unsigned int    data_polls;         /* polls before the block is in the buffer */
	unsigned int    auto_cmd12_polls;   /* polls before Auto CMD12 finishes after the last block */
	unsigned int    buffer_words;       /* words left in the buffer */
	uint32_t        buffer[DTV_SDHCI_WORDS_PER_BLOCK];
	bool            data_active;        /* CMD17 or CMD18 accepted, the transfer not ended */
	bool            data_multi;         /* current transfer is CMD18 */
	bool            auto_cmd12;         /* Auto CMD12 enabled for the current transfer */
	bool            data_errored;       /* an error was raised during the current transfer */
	bool            cmd_inhibit_error;  /* CMD line held inhibited after an Auto CMD12 error */
	uint32_t        data_block;         /* block number of the next block to arrive */
	unsigned int    blocks_left;        /* blocks still to be read in the current transfer */
	unsigned int    block_index;        /* 0-based index of the block arriving in the current transfer */
	bool            interrupts;         /* the line of the interrupt works */
	bool            foreign;            /* interrupts that are not the controller's */
	bool            masked;             /* the interrupts of the CPU are masked */
	bool            in_handler;
	bool            present, answers_cmd8, wrong_cmd8, locked, version_2;
	unsigned int    acmd41_polls, acmd41_seen;
	unsigned int    command;            /* the command written, not yet completed */
	int             state;
	bool            app_cmd;
	/*
	 * What the test asks the fake to do wrong: `inject` is the 16 high
	 * bits of a status (an error of the data), set on block `inject_block`
	 * (0 = first) of the next transfer; `inject_auto_cmd` sets Auto CMD
	 * Error Status and raises Auto CMD Error when Auto CMD12 runs; `stuck`
	 * makes the card hold the DAT line: the reset of the DAT line does not
	 * release it, the abort command does.
	 */
	uint32_t        inject;
	unsigned int    inject_block;
	uint16_t        inject_auto_cmd;
	uint32_t        raised;              /* the last error of the data the fake raised */
	bool            inject_command_crc;  /* the response of the next ACMD41 arrives with a wrong CRC */
	bool            stuck;
	unsigned int    fail_data;           /* blocks to come that end with a data end bit error */
	bool            captured;            /* CMD2 and CMD9 answered with what the board answered */
	uint32_t        block_length;       /* set by CMD16 */
	unsigned int    aborts;             /* the abort commands received (CMD12 of the type abort) */
	/* What the driver did. */
	unsigned int    commands[FAKE_MAX_COMMANDS];
	unsigned int    command_count;
	uint32_t        cmd17_arguments[FAKE_MAX_READS];
	uint32_t        cmd17_blocks[FAKE_MAX_READS];
	unsigned int    cmd17_count;
	uint32_t        cmd18_arguments[FAKE_MAX_READS];
	uint32_t        cmd18_blocks[FAKE_MAX_READS];
	uint16_t        cmd18_counts[FAKE_MAX_READS];
	uint16_t        cmd18_modes[FAKE_MAX_READS];
	unsigned int    cmd18_count;
	unsigned int    auto_cmd12_count;
	unsigned int    clock_stops;
	uint16_t        clock_at_stop;
	unsigned int    slept, delays;
	unsigned int    handler_runs, handler_foreign;
	unsigned int    polls;
};

/* What the driver said on its console since the last reset, kept whole up to this size. */
#define FAKE_LOG_SIZE           16384

static struct fake F;
static char        fake_log_text[FAKE_LOG_SIZE];
static size_t      fake_log_used;

/* A register outside the set of the specification: a bug of the driver, said at once. */
static void
fake_check_offset(uint16_t offset, unsigned int bytes)
{
	assert(offset + bytes <= DTV_SDHCI_REGISTERS_SIZE);
}

static uint16_t
fake_get2(uint16_t offset)
{
	fake_check_offset(offset, 2);
	return (uint16_t)(F.regs[offset] | (F.regs[offset + 1] << 8));
}

static uint32_t
fake_get4(uint16_t offset)
{
	fake_check_offset(offset, 4);
	return (uint32_t)F.regs[offset] | ((uint32_t)F.regs[offset + 1] << 8) |
	       ((uint32_t)F.regs[offset + 2] << 16) | ((uint32_t)F.regs[offset + 3] << 24);
}

static void
fake_put2(uint16_t offset, uint16_t value)
{
	fake_check_offset(offset, 2);
	F.regs[offset] = (uint8_t)value;
	F.regs[offset + 1] = (uint8_t)(value >> 8);
}

static void
fake_put4(uint16_t offset, uint32_t value)
{
	fake_put2(offset, (uint16_t)value);
	fake_put2((uint16_t)(offset + 2), (uint16_t)(value >> 16));
}

/* The word i of the block b of the medium of the fake. */
static uint32_t
fake_word(uint32_t block, unsigned int i)
{
	return block * 1315423911u + (uint32_t)i * 2654435761u + 0x5a5a0000u;
}

static void fake_advance(void);

/*
 * The interrupt of the controller: raised when a bit of the status has
 * its signal enabled, and the interrupts of the CPU are not masked.
 */
static void
fake_fire(void)
{
	uint16_t normal_signal, error_signal;

	if (!F.interrupts || F.masked || F.in_handler) {
		return;
	}
	normal_signal = fake_get2(DTV_SDHCI_NORMAL_INT_SIGNAL_ENABLE);
	error_signal = fake_get2(DTV_SDHCI_ERROR_INT_SIGNAL_ENABLE);
	F.in_handler = true;
	if (((F.normal & normal_signal) != 0) || ((F.error & error_signal) != 0)) {
		if (dtv_sdhci_interrupt(&F.host)) {
			F.handler_runs++;
		}
	} else if (F.foreign && (F.polls % 7u) == 0u) {
		(void)dtv_sdhci_interrupt(&F.host);
		F.handler_foreign++;
	}
	F.in_handler = false;
}

/* The card status of the fake (Table 4-42): the state, ready, APP_CMD, the errors asked. */
static uint32_t
fake_status(void)
{
	uint32_t status = (uint32_t)F.state << DTV_SD_STATUS_CURRENT_STATE_SHIFT;

	if (!F.busy_polls) {
		status |= DTV_SD_STATUS_READY_FOR_DATA;
	}
	if (F.app_cmd) {
		status |= DTV_SD_STATUS_APP_CMD;
	}
	if (F.locked) {
		status |= DTV_SD_STATUS_CARD_IS_LOCKED;
	}
	return status;
}

/*
 * An R2 answer: the controller keeps R[127:8] in REP[119:0] (2.2.7, Table
 * 2-12): bytes 0 to 2 of the register in the low 24 bits of the fourth
 * Response register, then three bytes and four and four, and the byte of
 * the CRC7 is not kept.
 */
static void
fake_put_r2(const uint8_t bytes[16])
{
	fake_put4(DTV_SDHCI_RESPONSE_0 + 12u, ((uint32_t)bytes[0] << 16) | ((uint32_t)bytes[1] << 8) |
	    bytes[2]);
	fake_put4(DTV_SDHCI_RESPONSE_0 + 8u, ((uint32_t)bytes[3] << 24) | ((uint32_t)bytes[4] << 16) |
	    ((uint32_t)bytes[5] << 8) | bytes[6]);
	fake_put4(DTV_SDHCI_RESPONSE_0 + 4u, ((uint32_t)bytes[7] << 24) | ((uint32_t)bytes[8] << 16) |
	    ((uint32_t)bytes[9] << 8) | bytes[10]);
	fake_put4(DTV_SDHCI_RESPONSE_0, ((uint32_t)bytes[11] << 24) | ((uint32_t)bytes[12] << 16) |
	    ((uint32_t)bytes[13] << 8) | bytes[14]);
}

static void
fake_cid(uint8_t bytes[16])
{
	memset(bytes, 0, 16);
	bytes[0] = 0x1b;                                 /* MID */
	bytes[1] = 'S';                                  /* OID */
	bytes[2] = 'M';
	memcpy(bytes + 3, "00000", 5);                   /* PNM */
	/* Table 5-2: PRV is byte 8, PSN bytes 9 to 12, MDT the low nibble of byte 13 and byte 14. */
	bytes[8] = 0x10;                                 /* PRV 1.0 */
	bytes[9] = 0x01;                                 /* PSN */
	bytes[10] = 0x23;
	bytes[11] = 0x45;
	bytes[12] = 0x67;
	bytes[13] = 0x01;                                /* reserved, and the year from 2000: 0x17 */
	bytes[14] = 0x78;                                /* MDT 2023, August: 0x17, 0x8 */
	bytes[15] = 0x80;                                /* the CRC and its 1: checked by the controller, not kept */
}

/* Byte k of the CSD is its bits 127-8k down to 120-8k (Tables 5-4 and 5-16). */
static void
fake_csd(uint8_t bytes[16], bool version_2)
{
	memset(bytes, 0, 16);
	bytes[3] = 0x32;                                 /* TRAN_SPEED: 25 MHz */
	if (version_2) {
		bytes[0] = 0x40;                         /* CSD_STRUCTURE 01b: version 2.0 */
		bytes[5] = 0x09;                         /* READ_BL_LEN [83:80]: 512 */
		bytes[7] = (uint8_t)(FAKE_C_SIZE >> 16); /* C_SIZE [69:48], its high six bits */
		bytes[8] = (uint8_t)(FAKE_C_SIZE >> 8);
		bytes[9] = (uint8_t)FAKE_C_SIZE;
	} else {
		bytes[5] = 0x0a;                         /* READ_BL_LEN [83:80]: 1024 */
		bytes[6] = 0x03;                         /* C_SIZE [73:62]: 0xfff, its two high bits here ... */
		bytes[7] = 0xff;
		bytes[8] = 0xc0;                         /* ... and its two low bits here */
		bytes[9] = 0x03;                         /* C_SIZE_MULT [49:47]: 7, two bits here ... */
		bytes[10] = 0x80;                        /* ... and the third there */
	}
}

/*
 * What the board answered to CMD2 and to CMD9 on 2026-12-07 at boot
 * +52.58 s (logs/uart_20261207-124550.log, the first boot with the
 * driver): the four Response registers, the first at the offset 010h.
 * The card of the bench is a 16 GB card of class 10.
 */
static const uint32_t fake_board_response_cid[4] = { 0x041f0169u, 0x5310aa00u, 0x43424144u, 0x006f0303u };
static const uint32_t fake_board_response_csd[4] = { 0x800a4040u, 0x0074807fu, 0x325b5900u, 0x00400e00u };
/* What they mean: bytes 0 to 14 of the CID and of the CSD (the byte of the CRC7 is not kept). */
static const uint8_t fake_board_cid_bytes[15] = {
	0x6f, 0x03, 0x03, 0x43, 0x42, 0x41, 0x44, 0x53, 0x10, 0xaa, 0x00, 0x04, 0x1f, 0x01, 0x69,
};
static const uint8_t fake_board_csd_bytes[15] = {
	0x40, 0x0e, 0x00, 0x32, 0x5b, 0x59, 0x00, 0x00, 0x74, 0x80, 0x7f, 0x80, 0x0a, 0x40, 0x40,
};
/* The medium: C_SIZE is 0x7480, and (C_SIZE + 1) x 512 KiB is 30541600 blocks of 512 bytes. */
#define FAKE_BOARD_BLOCKS      30540800u

static void
fake_board_answer(const uint32_t response[4])
{
	unsigned int i;

	for (i = 0; i < 4; i++) {
		fake_put4((uint16_t)(DTV_SDHCI_RESPONSE_0 + 4u * i), response[i]);
	}
}

static void
fake_board_cid(void)
{
	fake_board_answer(fake_board_response_cid);
}

static void
fake_board_csd(void)
{
	fake_board_answer(fake_board_response_csd);
}

/* The command the driver wrote is answered. */
static void
fake_complete(void)
{
	unsigned int index = F.command >> DTV_SDHCI_COMMAND_INDEX_SHIFT;
	unsigned int type = (F.command >> DTV_SDHCI_COMMAND_TYPE_SHIFT) & 3u;
	uint32_t status = fake_status();
	uint8_t bytes[16];

	if (F.command_count < FAKE_MAX_COMMANDS) {
		F.commands[F.command_count++] = index;
	}
	switch (index) {
	case DTV_SD_CMD_GO_IDLE_STATE:
		F.state = FAKE_IDLE;
		F.app_cmd = false;
		break;
	case DTV_SD_CMD_SEND_IF_COND:
		if (!F.answers_cmd8) {
			F.error |= DTV_SDHCI_ERROR_COMMAND_TIMEOUT >> 16;
			return;
		}
		fake_put4(DTV_SDHCI_RESPONSE_0, F.wrong_cmd8 ? 0x000001abu : 0x000001aau);
		break;
	case DTV_SD_CMD_APP_CMD:
		F.app_cmd = true;
		fake_put4(DTV_SDHCI_RESPONSE_0, status);
		break;
	case DTV_SD_ACMD_SD_SEND_OP_COND:
		if (!F.app_cmd) {
			status |= 1u << 22;                 /* ILLEGAL_COMMAND */
			fake_put4(DTV_SDHCI_RESPONSE_0, status);
		} else {
			F.app_cmd = false;
			F.acmd41_seen++;
				if (F.inject_command_crc) {
					F.inject_command_crc = false;
					F.error |= DTV_SDHCI_ERROR_COMMAND_CRC >> 16;
					return;
				}
			if (F.acmd41_seen >= F.acmd41_polls) {
				fake_put4(DTV_SDHCI_RESPONSE_0, 0xc0ff8000u);    /* powered up, CCS, 2.7-3.4 V */
				F.state = FAKE_READY;                            /* the initialisation is over (Figure 4-1) */
			} else {
				fake_put4(DTV_SDHCI_RESPONSE_0, 0x00ff8000u);    /* busy */
			}
		}
		break;
	case DTV_SD_CMD_ALL_SEND_CID:
		if (F.state != FAKE_READY) {
			status |= 1u << 22;
			fake_put4(DTV_SDHCI_RESPONSE_0, status);
		} else {
			fake_cid(bytes);
			if (F.captured) {
				fake_board_cid();
			} else {
				fake_put_r2(bytes);
			}
			F.state = FAKE_IDENT;
		}
		break;
	case DTV_SD_CMD_SEND_RELATIVE_ADDR:
		if (F.state != FAKE_IDENT) {
			status |= 1u << 22;
		} else {
			F.state = FAKE_STBY;
		}
		/* R6 (Table 4-39): the address in bits 31-16; bits 15-13 are the bits 23, 22 and 19 of the status, bits 12-00 its own. */
		fake_put4(DTV_SDHCI_RESPONSE_0, ((uint32_t)FAKE_RCA << 16) | (((status >> 23) & 1u) << 15) |
		    (((status >> 22) & 1u) << 14) | (((status >> 19) & 1u) << 13) | (status & 0x1fffu));
		break;
	case DTV_SD_CMD_SEND_CSD:
		if (F.state != FAKE_STBY) {
			status |= 1u << 22;
			fake_put4(DTV_SDHCI_RESPONSE_0, status);
		} else {
			fake_csd(bytes, F.answers_cmd8);
			if (F.captured) {
				fake_board_csd();
			} else {
				fake_put_r2(bytes);
			}
		}
		break;
	case DTV_SD_CMD_SELECT_CARD:
		if (fake_get4(DTV_SDHCI_ARGUMENT_1) != FAKE_RCA << 16) {
			status |= 1u << 22;
		} else {
			F.state = FAKE_TRAN;
			F.busy_polls = 2;
		}
		fake_put4(DTV_SDHCI_RESPONSE_0, status);
		break;
	case DTV_SD_ACMD_SET_BUS_WIDTH:
		if (!F.app_cmd || F.state != FAKE_TRAN) {
			status |= 1u << 22;
		}
		F.app_cmd = false;
		fake_put4(DTV_SDHCI_RESPONSE_0, status);
		break;
	case DTV_SD_CMD_SET_BLOCKLEN:
		if (F.state != FAKE_TRAN || fake_get4(DTV_SDHCI_ARGUMENT_1) == 0) {
			status |= 1u << 22;
		} else {
			F.block_length = fake_get4(DTV_SDHCI_ARGUMENT_1);
		}
		fake_put4(DTV_SDHCI_RESPONSE_0, status);
		break;
	case DTV_SD_CMD_SEND_STATUS:
		fake_put4(DTV_SDHCI_RESPONSE_0, status);
		break;
	case DTV_SD_CMD_READ_SINGLE_BLOCK:
		if (F.state != FAKE_TRAN) {
			status |= 1u << 31;                 /* OUT_OF_RANGE */
		}
		fake_put4(DTV_SDHCI_RESPONSE_0, status);
		if (F.state == FAKE_TRAN) {
			uint32_t arg = fake_get4(DTV_SDHCI_ARGUMENT_1);
			/* An SDHC card is asked a block, an SDSC card a byte address (the card specification, 4.7.4). */
			uint32_t block = F.answers_cmd8 ? arg : arg / F.block_length;
			if (F.cmd17_count < FAKE_MAX_READS) {
				F.cmd17_arguments[F.cmd17_count] = arg;
				F.cmd17_blocks[F.cmd17_count] = block;
			}
			F.cmd17_count++;
			F.state = FAKE_DATA;
			F.data_active = true;
			F.data_multi = false;
			F.auto_cmd12 = false;
			F.data_errored = false;
			F.data_block = block;
			F.blocks_left = 1;
			F.block_index = 0;
			F.data_polls = 3;
			F.auto_cmd12_polls = 0;
		}
		break;
	case DTV_SD_CMD_READ_MULTIPLE_BLOCK:
		if (F.state != FAKE_TRAN) {
			status |= 1u << 31;                 /* OUT_OF_RANGE */
		}
		fake_put4(DTV_SDHCI_RESPONSE_0, status);
		if (F.state == FAKE_TRAN) {
			uint32_t arg = fake_get4(DTV_SDHCI_ARGUMENT_1);
			uint32_t block = F.answers_cmd8 ? arg : arg / F.block_length;
			uint16_t mode = fake_get2(DTV_SDHCI_TRANSFER_MODE);
			uint16_t count = fake_get2(DTV_SDHCI_BLOCK_COUNT);
			if (F.cmd18_count < FAKE_MAX_READS) {
				F.cmd18_arguments[F.cmd18_count] = arg;
				F.cmd18_blocks[F.cmd18_count] = block;
				F.cmd18_counts[F.cmd18_count] = count;
				F.cmd18_modes[F.cmd18_count] = mode;
			}
			F.cmd18_count++;
			fake_put2(DTV_SDHCI_AUTO_CMD_ERROR_STATUS, 0);
			F.state = FAKE_DATA;
			F.data_active = true;
			F.data_multi = (mode & DTV_SDHCI_TRANSFER_MULTIPLE) != 0;
			F.auto_cmd12 = (mode & (DTV_SDHCI_TRANSFER_AUTO_CMD12 | 0x0008u)) ==
			    DTV_SDHCI_TRANSFER_AUTO_CMD12;
			F.data_errored = false;
			F.data_block = block;
			F.blocks_left = ((mode & DTV_SDHCI_TRANSFER_BLOCK_COUNT_ENABLE) != 0) ? count : 1u;
			F.block_index = 0;
			F.data_polls = 3;
			F.auto_cmd12_polls = 0;
		}
		break;
	case DTV_SD_CMD_STOP_TRANSMISSION:
		if (type != 3u) {
			/* A command that aborts is of the type abort in the Command register (3.8.1). */
			F.error |= DTV_SDHCI_ERROR_COMMAND_INDEX >> 16;
			return;
		}
		F.aborts++;
		F.stuck = false;
		F.data_active = false;
		F.data_multi = false;
		F.auto_cmd12 = false;
		F.data_errored = false;
		F.cmd_inhibit_error = false;
		F.data_polls = 0;
		F.auto_cmd12_polls = 0;
		F.blocks_left = 0;
		F.buffer_words = 0;
		F.busy_polls = 0;
		if (F.state == FAKE_DATA) {
			F.state = FAKE_TRAN;
		}
		fake_put4(DTV_SDHCI_RESPONSE_0, status);
		break;
	default:
		F.error |= DTV_SDHCI_ERROR_COMMAND_TIMEOUT >> 16;
		return;
	}
	F.normal |= (uint16_t)DTV_SDHCI_INT_COMMAND_COMPLETE;
}

/* A poll of time goes: the reset ends, a command completes, the busy ends, a block arrives. */
static void
fake_advance(void)
{
	F.polls++;
	if (F.regs[DTV_SDHCI_SOFTWARE_RESET] != 0) {
		F.regs[DTV_SDHCI_SOFTWARE_RESET] = 0;
	}
	if (F.inflight > 0) {
		F.inflight--;
		if (F.inflight == 0) {
			fake_complete();
		}
	} else if (F.busy_polls > 0) {
		F.busy_polls--;
		if (F.busy_polls == 0) {
			F.normal |= (uint16_t)DTV_SDHCI_INT_TRANSFER_COMPLETE;
		}
	} else if (F.data_active && F.data_polls > 0) {
		F.data_polls--;
		if (F.data_polls == 0) {
			unsigned int i;
			for (i = 0; i < DTV_SDHCI_WORDS_PER_BLOCK; i++) {
				F.buffer[i] = fake_word(F.data_block, i);
			}
			if (F.inject != 0 && F.block_index == F.inject_block) {
				F.error |= (uint16_t)(F.inject >> 16);
				F.raised = F.inject;
				F.inject = 0;
				F.inject_block = 0;
				F.data_errored = true;
				if ((F.error & (DTV_SDHCI_ERROR_DATA_CRC >> 16)) != 0) {
					/* The block is in the buffer all the same: its CRC only is wrong. */
					F.buffer_words = DTV_SDHCI_WORDS_PER_BLOCK;
				}
			} else if (F.fail_data > 0 || fake_get2(DTV_SDHCI_BLOCK_SIZE) != DTV_SDHCI_BYTES_PER_BLOCK) {
				/* What the board did at its two first boots: the driver had written the block size at
				 * the offset 512, not in the register (2.2.2), so the controller expected no data and
				 * saw the end bit at once, in every configuration of the bus. */
				F.fail_data--;
				F.error |= (uint16_t)(DTV_SDHCI_ERROR_DATA_END_BIT >> 16);
				F.raised = DTV_SDHCI_ERROR_DATA_END_BIT;
				F.data_errored = true;
			} else {
				F.buffer_words = DTV_SDHCI_WORDS_PER_BLOCK;
				F.normal |= (uint16_t)DTV_SDHCI_INT_BUFFER_READ_READY;
			}
		}
	} else if (F.data_active && F.auto_cmd12_polls > 0) {
		F.auto_cmd12_polls--;
		if (F.auto_cmd12_polls == 0) {
			if (F.inject_auto_cmd != 0) {
				fake_put2(DTV_SDHCI_AUTO_CMD_ERROR_STATUS, F.inject_auto_cmd);
				F.inject_auto_cmd = 0;
				F.error |= (uint16_t)(DTV_SDHCI_ERROR_AUTO_CMD >> 16);
				F.raised = DTV_SDHCI_ERROR_AUTO_CMD;
				F.data_errored = true;
				F.cmd_inhibit_error = true;
			} else {
				F.auto_cmd12_count++;
				F.state = FAKE_TRAN;
				F.data_active = false;
				F.data_multi = false;
				F.auto_cmd12 = false;
				F.normal |= (uint16_t)DTV_SDHCI_INT_TRANSFER_COMPLETE;
			}
		}
	}
	fake_fire();
}

static uint8_t
fake_read1(void * context, uint16_t offset)
{
	(void)context;
	fake_advance();
	fake_check_offset(offset, 1);
	return F.regs[offset];
}

static uint16_t
fake_read2(void * context, uint16_t offset)
{
	(void)context;
	fake_advance();
	switch (offset) {
	case DTV_SDHCI_NORMAL_INT_STATUS:
		return F.normal & fake_get2(DTV_SDHCI_NORMAL_INT_STATUS_ENABLE);
	case DTV_SDHCI_ERROR_INT_STATUS:
		return F.error & fake_get2(DTV_SDHCI_ERROR_INT_STATUS_ENABLE);
	case DTV_SDHCI_CLOCK_CONTROL:
		if ((F.regs[DTV_SDHCI_CLOCK_CONTROL] & DTV_SDHCI_CLOCK_INTERNAL_ENABLE) != 0) {
			F.regs[DTV_SDHCI_CLOCK_CONTROL] |= DTV_SDHCI_CLOCK_INTERNAL_STABLE;
		}
		break;
	default:
		break;
	}
	return fake_get2(offset);
}

static uint32_t
fake_read4(void * context, uint16_t offset)
{
	(void)context;
	fake_advance();
	switch (offset) {
	case DTV_SDHCI_PRESENT_STATE: {
		/* DAT[3:0] and CMD are high; a card that is there pulls the pin of detection low (2.2.9, bits 16 and 18). */
		uint32_t present = DTV_SDHCI_STATE_CARD_STATE_STABLE | 0x00f00000u | DTV_SDHCI_STATE_WRITE_PROTECT_PIN_LEVEL |
		    DTV_SDHCI_STATE_CMD_LINE_LEVEL;
		if (F.present) {
			present |= DTV_SDHCI_STATE_CARD_INSERTED;
		}
		if (F.inflight > 0 || F.auto_cmd12_polls > 0 || F.cmd_inhibit_error) {
			present |= DTV_SDHCI_STATE_CMD_INHIBIT_CMD;
		}
		if (F.busy_polls > 0 || F.data_active) {
			present |= DTV_SDHCI_STATE_CMD_INHIBIT_DAT | DTV_SDHCI_STATE_DAT_LINE_ACTIVE;
		}
		if (F.data_active && F.data_polls == 0) {
			present |= DTV_SDHCI_STATE_READ_TRANSFER_ACTIVE;
		}
		if (F.buffer_words > 0) {
			present |= DTV_SDHCI_STATE_BUFFER_READ_ENABLE;
		}
		return present;
	}
	case DTV_SDHCI_CAPABILITIES:
		return FAKE_CAPABILITIES;
	case DTV_SDHCI_BUFFER_DATA_PORT: {
		uint32_t word = 0xffffffffu;
		if (F.buffer_words > 0) {
			word = F.buffer[DTV_SDHCI_WORDS_PER_BLOCK - F.buffer_words];
			F.buffer_words--;
			if (F.buffer_words == 0) {
				if (F.data_errored) {
					/* Draining a failed block for logging does not continue the transfer. */
					if (!F.stuck) {
						F.data_active = false;
					}
				} else {
					F.blocks_left--;
					F.block_index++;
					F.data_block++;
					if (F.data_multi &&
					    (fake_get2(DTV_SDHCI_TRANSFER_MODE) &
					    DTV_SDHCI_TRANSFER_BLOCK_COUNT_ENABLE) != 0) {
						fake_put2(DTV_SDHCI_BLOCK_COUNT, (uint16_t)F.blocks_left);
					}
					if (F.blocks_left > 0) {
						F.data_polls = 3;
					} else if (F.data_multi && F.auto_cmd12) {
						F.auto_cmd12_polls = 2;
					} else {
						F.data_active = false;
						if (!F.data_multi) {
							F.state = FAKE_TRAN;
						}
						F.normal |= (uint16_t)DTV_SDHCI_INT_TRANSFER_COMPLETE;
					}
				}
			}
		}
		return word;
	}
	default:
		return fake_get4(offset);
	}
}

/*
 * A software reset (2.2.16): the CMD line, the DAT line, or all.  All
 * clears the bits of type ROC, RW, RW1C and RWAC; the card detection
 * circuit is not affected.  A card that is stuck does not let the reset
 * of the DAT line release it.
 */
static void
fake_write1(void * context, uint16_t offset, uint8_t value)
{
	(void)context;
	fake_advance();
	if (offset == DTV_SDHCI_SOFTWARE_RESET) {
		if ((value & DTV_SDHCI_RESET_CMD) != 0) {
			F.inflight = 0;
			F.cmd_inhibit_error = false;
			fake_put2(DTV_SDHCI_AUTO_CMD_ERROR_STATUS, 0);
		}
		if ((value & DTV_SDHCI_RESET_DAT) != 0 && !F.stuck) {
			F.data_active = false;
			F.data_multi = false;
			F.auto_cmd12 = false;
			F.data_errored = false;
			F.data_polls = 0;
			F.auto_cmd12_polls = 0;
			F.blocks_left = 0;
			F.buffer_words = 0;
			F.busy_polls = 0;
		}
		if ((value & DTV_SDHCI_RESET_ALL) != 0) {
			memset(F.regs, 0, sizeof(F.regs));
			fake_put2(DTV_SDHCI_HOST_VERSION, DTV_SDHCI_VERSION_SPECIFICATION_3_00);
			F.inflight = 0;
			F.cmd_inhibit_error = false;
			F.data_active = false;
			F.data_multi = false;
			F.auto_cmd12 = false;
			F.data_errored = false;
			F.data_polls = 0;
			F.auto_cmd12_polls = 0;
			F.blocks_left = 0;
			F.buffer_words = 0;
			F.busy_polls = 0;
		}
	}
	fake_check_offset(offset, 1);
	F.regs[offset] = value;
}

static void
fake_write2(void * context, uint16_t offset, uint16_t value)
{
	(void)context;
	fake_advance();
	switch (offset) {
	case DTV_SDHCI_NORMAL_INT_STATUS:
		F.normal &= (uint16_t)~value;
		break;
	case DTV_SDHCI_ERROR_INT_STATUS:
		F.error &= (uint16_t)~value;
		break;
	case DTV_SDHCI_COMMAND:
		F.command = value;
		F.inflight = 2;
		break;
	default:
		fake_put2(offset, value);
		break;
	}
	fake_fire();
}

static void
fake_write4(void * context, uint16_t offset, uint32_t value)
{
	(void)context;
	fake_advance();
	fake_put4(offset, value);
}

static void
fake_delay(void * context, unsigned int microseconds)
{
	unsigned int i;

	(void)context;
	F.delays++;
	for (i = 0; i < 2; i++) {
		fake_advance();
	}
}

static void
fake_sleep(void * context, unsigned int microseconds)
{
	unsigned int i;

	(void)context;
	F.slept++;
	for (i = 0; i < 4; i++) {
		fake_advance();
	}
}

static bool
fake_mask(void * context)
{
	bool was = !F.masked;

	(void)context;
	F.masked = true;
	return was;
}

static void
fake_unmask(void * context, bool was_enabled)
{
	(void)context;
	F.masked = !was_enabled;
	fake_fire();
}

static void
fake_clock_stopped(void * context)
{
	(void)context;
	F.clock_stops++;
	F.clock_at_stop = fake_get2(DTV_SDHCI_CLOCK_CONTROL);
}

/* The time of the fake: a microsecond a poll. */
static uint64_t
fake_now(void * context)
{
	(void)context;
	return (uint64_t)F.polls * 1000u;
}

static void
fake_log(void * context, const char * format, ...)
{
	va_list         ap, copy;
	int             written;

	(void)context;
	va_start(ap, format);
	va_copy(copy, ap);
	written = vsnprintf(fake_log_text + fake_log_used, sizeof(fake_log_text) - fake_log_used,
	    format, copy);
	va_end(copy);
	if (written > 0) {
		fake_log_used += (size_t)written;
		if (fake_log_used >= sizeof(fake_log_text)) {
			fake_log_used = sizeof(fake_log_text) - 1u;   /* full: what comes is lost */
		}
	}
	(void)vprintf(format, ap);
	va_end(ap);
}

/* Whether what the driver said since the last reset holds `text`. */
static bool
fake_log_has(const char * text)
{
	return strstr(fake_log_text, text) != NULL;
}

static const struct dtv_sdhci_bus fake_bus = {
	.context = NULL,
	.read1 = fake_read1,
	.read2 = fake_read2,
	.read4 = fake_read4,
	.write1 = fake_write1,
	.write2 = fake_write2,
	.write4 = fake_write4,
	.delay = fake_delay,
	.sleep = fake_sleep,
	.mask = fake_mask,
	.unmask = fake_unmask,
	.clock_stopped = fake_clock_stopped,
	.log = fake_log,
	.now = fake_now,
};

static unsigned int failures;
static unsigned int checks;

#define CHECK(condition) do { \
	checks++; \
	if (!(condition)) { \
		failures++; \
		printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition); \
	} \
} while (0)

/* The state the firmware of the Pi 5 leaves, as the facts of the repository give it. */
static void
fake_reset(bool card)
{
	memset(&F, 0, sizeof(F));
	F.regs[DTV_SDHCI_HOST_CONTROL_1] = 0x02;
	F.regs[DTV_SDHCI_POWER_CONTROL] = 0x0f;
	fake_put2(DTV_SDHCI_CLOCK_CONTROL, 0x0207);
	F.regs[DTV_SDHCI_TIMEOUT_CONTROL] = 0x0e;
	fake_put2(DTV_SDHCI_HOST_VERSION, DTV_SDHCI_VERSION_SPECIFICATION_3_00);
	F.present = card;
	F.block_length = 512;
	F.answers_cmd8 = true;
	F.acmd41_polls = 3;
	F.state = FAKE_TRAN;      /* the card was left selected by the firmware */
	fake_log_used = 0;
	fake_log_text[0] = '\0';
}

/* Prints the commands the fake was asked, when FAKE_DUMP is set: the one reading a failure. */
static void
fake_dump_commands(const char * what)
{
	unsigned int i;

	if (getenv("FAKE_DUMP") == NULL) {
		return;
	}
	printf("%s (%u):", what, F.command_count);
	for (i = 0; i < F.command_count; i++) {
		printf(" %u", F.commands[i]);
	}
	printf("\n");
}

/* Says whether the commands `expected` came, in that order, from the first of them. */
static bool
fake_commands_are(const unsigned int * expected, unsigned int count)
{
	unsigned int i;

	if (F.command_count < count) {
		return false;
	}
	for (i = 0; i < count; i++) {
		if (F.commands[i] != expected[i]) {
			return false;
		}
	}
	return true;
}

static bool
fake_blocks_read(uint32_t first_block, unsigned int count, const uint32_t * words)
{
	unsigned int block, i;

	for (block = 0; block < count; block++) {
		for (i = 0; i < DTV_SDHCI_WORDS_PER_BLOCK; i++) {
			if (words[block * DTV_SDHCI_WORDS_PER_BLOCK + i] != fake_word(first_block + block, i)) {
				return false;
			}
		}
	}
	return true;
}

static int
test_sdhc(bool interrupts, bool foreign)
{
	static uint32_t words[3 * DTV_SDHCI_WORDS_PER_BLOCK];
	/*
	 * The card of the fake answers ACMD41 busy twice then ready: the
	 * driver asks once before the initialisation, then as long as the
	 * card is busy.
	 */
	static const unsigned int expected[] = {
		DTV_SD_CMD_GO_IDLE_STATE, DTV_SD_CMD_SEND_IF_COND, DTV_SD_CMD_APP_CMD,
		DTV_SD_ACMD_SD_SEND_OP_COND, DTV_SD_CMD_APP_CMD, DTV_SD_ACMD_SD_SEND_OP_COND,
		DTV_SD_CMD_APP_CMD, DTV_SD_ACMD_SD_SEND_OP_COND,
		DTV_SD_CMD_ALL_SEND_CID, DTV_SD_CMD_SEND_RELATIVE_ADDR, DTV_SD_CMD_SEND_CSD,
		DTV_SD_CMD_SELECT_CARD, DTV_SD_CMD_APP_CMD, DTV_SD_ACMD_SET_BUS_WIDTH,
		DTV_SD_CMD_SET_BLOCKLEN, DTV_SD_CMD_SEND_STATUS,
	};
	static const uint8_t expected_csd[16] = { 0x40, 0x00, 0x00, 0x32, 0x00, 0x09, 0x00, 0x00, 0x77, 0x37 };
	int error;

	fake_reset(true);
	F.interrupts = interrupts;
	F.foreign = foreign;
	error = dtv_sdhci_identify(&F.host, &fake_bus, 0, 400000);
	CHECK(error == 0);
	CHECK(F.host.block_count == (FAKE_C_SIZE + 1u) * 1024u);
	CHECK(F.host.rca == FAKE_RCA << 16);
	CHECK(F.host.block_addressed == true);
	CHECK(F.host.sd_clock_hz == 25000000);
	/* Read through the bus: the bit that says the internal clock is stable is the controller's. */
	CHECK(fake_read2(NULL, DTV_SDHCI_CLOCK_CONTROL) ==
	    ((4u << DTV_SDHCI_CLOCK_DIVIDER_SHIFT) | DTV_SDHCI_CLOCK_INTERNAL_ENABLE | DTV_SDHCI_CLOCK_INTERNAL_STABLE |
	    DTV_SDHCI_CLOCK_SD_ENABLE));
	CHECK(F.clock_stops == 2);
	CHECK(F.clock_at_stop == 0);
	/* The reset of all has cleared the registers of the firmware: what they hold, the driver wrote. */
	CHECK(F.regs[DTV_SDHCI_HOST_CONTROL_1] == DTV_SDHCI_HOST_4_BIT);
	CHECK(F.regs[DTV_SDHCI_POWER_CONTROL] == 0x0f);
	CHECK(F.regs[DTV_SDHCI_TIMEOUT_CONTROL] == 0x0e);
	CHECK(fake_get2(DTV_SDHCI_NORMAL_INT_STATUS_ENABLE) == DTV_SDHCI_INT_NORMAL_ENABLED);
	CHECK(fake_get2(DTV_SDHCI_ERROR_INT_STATUS_ENABLE) == (DTV_SDHCI_ERROR_ANY >> 16));
	CHECK(fake_commands_are(expected, sizeof(expected) / sizeof(expected[0])));
	CHECK(F.command_count == sizeof(expected) / sizeof(expected[0]));
	CHECK(F.cmd17_count == 0);
	CHECK(F.acmd41_seen == 3);
	CHECK(F.host.errors == 0);
	/* The CID and the CSD, as the card sent them: REP[119:0] is bytes 0 to 14, the first first
	 * (2.2.7, Table 2-12); the byte of the CRC7 is not kept. */
	CHECK(F.host.cid[0] == 0x1b && F.host.cid[1] == 'S' && F.host.cid[2] == 'M');
	CHECK(memcmp(F.host.cid + 3, "00000", 5) == 0);
	CHECK(F.host.cid[8] == 0x10 && F.host.cid[9] == 0x01 && F.host.cid[10] == 0x23);
	CHECK(F.host.cid[11] == 0x45 && F.host.cid[12] == 0x67 && F.host.cid[13] == 0x01);
	CHECK(F.host.cid[14] == 0x78 && F.host.cid[15] == 0x00);
	CHECK(memcmp(F.host.csd, expected_csd, sizeof(expected_csd)) == 0);
	CHECK(F.host.configuration == 0);
	CHECK(F.aborts == 0);
	if (interrupts) {
		CHECK(F.handler_runs > 0);
		CHECK(F.host.interrupts == F.handler_runs);
	} else {
		CHECK(F.handler_runs == 0);
	}
	if (foreign) {
		CHECK(F.handler_foreign > 0);
	}

	error = dtv_sdhci_read(&F.host, words, 5, 3);
	CHECK(error == 0);
	CHECK(fake_blocks_read(5, 3, words));
	CHECK(F.cmd18_count == 1);
	CHECK(F.cmd18_arguments[0] == 5 && F.cmd18_counts[0] == 3);
	CHECK(F.auto_cmd12_count == 1);
	CHECK(F.cmd17_count == 0);
	CHECK(F.state == FAKE_TRAN);
	/* The registers of the block (2.2.2, 2.2.3): the first two boots of the board left the first at 0. */
	CHECK(fake_get2(DTV_SDHCI_BLOCK_SIZE) == DTV_SDHCI_BYTES_PER_BLOCK);
	CHECK(fake_get2(DTV_SDHCI_BLOCK_COUNT) == 0u);
	CHECK(fake_get2(DTV_SDHCI_NORMAL_INT_SIGNAL_ENABLE) == 0);
	CHECK(fake_get2(DTV_SDHCI_ERROR_INT_SIGNAL_ENABLE) == 0);
	CHECK(F.host.timeouts == 0);

	error = dtv_sdhci_read(&F.host, words, 0, 1);
	CHECK(error == 0);
	CHECK(fake_blocks_read(0, 1, words));
	CHECK(F.cmd17_count == 1 && F.cmd17_arguments[0] == 0);
	CHECK(fake_get2(DTV_SDHCI_BLOCK_COUNT) == 1u);
	CHECK(F.command_count == sizeof(expected) / sizeof(expected[0]) + 2);
	return failures;
}

static int
test_no_card(void)
{
	fake_reset(false);
	F.interrupts = true;
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 0) == ENXIO);
	CHECK(F.command_count == 0);
	return failures;
}

static int
test_sdsc(void)
{
	static uint32_t words[DTV_SDHCI_WORDS_PER_BLOCK];
	static const uint8_t expected_csd_v1[16] = { 0x00, 0x00, 0x00, 0x32, 0x00, 0x0a, 0x03, 0xff, 0xc0, 0x03,
		0x80 };

	fake_reset(true);
	F.answers_cmd8 = false;
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 0) == 0);
	CHECK(F.host.block_addressed == false);
	CHECK(F.host.block_count == 4194304u);           /* 2 GiB by the CSD version 1.0 */
	CHECK(F.host.errors == 0);                       /* the silence on CMD8 is the answer of such a card */
	CHECK(memcmp(F.host.csd, expected_csd_v1, sizeof(expected_csd_v1)) == 0);
	CHECK(dtv_sdhci_read(&F.host, words, 1000, 1) == 0);
	CHECK(F.cmd17_arguments[0] == 1000u * 512u);
	CHECK(fake_blocks_read(1000, 1, words));
	CHECK(dtv_sdhci_read(&F.host, words, F.host.block_count, 1) == EINVAL);
	CHECK(dtv_sdhci_read(&F.host, words, F.host.block_count - 1, 2) == EINVAL);
	CHECK(F.cmd17_count == 1);
	return failures;
}

static int
test_wrong_cmd8(void)
{
	fake_reset(true);
	F.wrong_cmd8 = true;
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 0) == EIO);
	CHECK(F.commands[0] == DTV_SD_CMD_GO_IDLE_STATE && F.commands[1] == DTV_SD_CMD_SEND_IF_COND);
	CHECK(F.commands[2] == DTV_SD_CMD_GO_IDLE_STATE && F.commands[3] == DTV_SD_CMD_SEND_IF_COND);
	CHECK(F.command_count == 4);
	return failures;
}

/*
 * The identifications, as the driver does them again: a card already
 * initialised answers ACMD41 ready at once, and the driver still asks
 * once before the initialisation.  In four bits ACMD6 follows CMD7; in
 * one bit nothing does: it is the width of the reset.
 */
static const unsigned int identify_four_bits[] = {
	DTV_SD_CMD_GO_IDLE_STATE, DTV_SD_CMD_SEND_IF_COND, DTV_SD_CMD_APP_CMD,
	DTV_SD_ACMD_SD_SEND_OP_COND, DTV_SD_CMD_APP_CMD, DTV_SD_ACMD_SD_SEND_OP_COND,
	DTV_SD_CMD_ALL_SEND_CID, DTV_SD_CMD_SEND_RELATIVE_ADDR, DTV_SD_CMD_SEND_CSD,
	DTV_SD_CMD_SELECT_CARD, DTV_SD_CMD_APP_CMD, DTV_SD_ACMD_SET_BUS_WIDTH,
	DTV_SD_CMD_SET_BLOCKLEN, DTV_SD_CMD_SEND_STATUS,
};
static const unsigned int identify_one_bit[] = {
	DTV_SD_CMD_GO_IDLE_STATE, DTV_SD_CMD_SEND_IF_COND, DTV_SD_CMD_APP_CMD,
	DTV_SD_ACMD_SD_SEND_OP_COND, DTV_SD_CMD_APP_CMD, DTV_SD_ACMD_SD_SEND_OP_COND,
	DTV_SD_CMD_ALL_SEND_CID, DTV_SD_CMD_SEND_RELATIVE_ADDR, DTV_SD_CMD_SEND_CSD,
	DTV_SD_CMD_SELECT_CARD, DTV_SD_CMD_SET_BLOCKLEN, DTV_SD_CMD_SEND_STATUS,
};
#define IDENTIFY_FOUR_BITS      (sizeof(identify_four_bits) / sizeof(identify_four_bits[0]))
#define IDENTIFY_ONE_BIT        (sizeof(identify_one_bit) / sizeof(identify_one_bit[0]))

/* The Clock Control register of a configuration: the divider, the clock on and stable. */
#define CLOCK_REGISTER(divider) ((uint16_t)(((divider) << DTV_SDHCI_CLOCK_DIVIDER_SHIFT) | \
    DTV_SDHCI_CLOCK_INTERNAL_ENABLE | DTV_SDHCI_CLOCK_INTERNAL_STABLE | DTV_SDHCI_CLOCK_SD_ENABLE))

/* Appends `n` commands to `expected`, at `count`. */
static void
append_commands(unsigned int * expected, unsigned int * count, const unsigned int * commands,
    unsigned int n)
{
	memcpy(expected + *count, commands, n * sizeof(expected[0]));
	*count += n;
}

/*
 * A block whose CRC is wrong in the best configuration: the driver
 * recovers, the card is identified again in the next configuration, and
 * the block is asked once more: the read succeeds there, and stays.
 */
static int
test_crc_error(void)
{
	static uint32_t words[2 * DTV_SDHCI_WORDS_PER_BLOCK];
	static unsigned int expected[64];
	unsigned int count = 0;
	int error;

	fake_reset(true);
	F.interrupts = true;
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 0) == 0);
	F.command_count = 0;
	F.inject = DTV_SDHCI_ERROR_DATA_CRC;
	error = dtv_sdhci_read(&F.host, words, 9, 2);
	CHECK(error == 0);
	CHECK(fake_blocks_read(9, 2, words));
	CHECK(F.host.errors == 1);
	CHECK(F.raised == DTV_SDHCI_ERROR_DATA_CRC);       /* the driver forgets its status at each identification */
	CHECK(F.host.configuration == 1);
	CHECK(F.host.identified == true);
	CHECK(fake_get2(DTV_SDHCI_NORMAL_INT_SIGNAL_ENABLE) == 0);
	CHECK(fake_get2(DTV_SDHCI_ERROR_INT_SIGNAL_ENABLE) == 0);
	CHECK(fake_get2(DTV_SDHCI_NORMAL_INT_STATUS) == 0);
	CHECK(fake_get2(DTV_SDHCI_ERROR_INT_STATUS) == 0);
	CHECK(F.aborts == 0);                           /* the reset of the DAT line was enough */
	CHECK(F.cmd18_count == 1 && F.cmd18_arguments[0] == 9 && F.cmd18_counts[0] == 2);
	CHECK(F.cmd17_count == 2);                      /* the failed run read block by block with CMD17 */
	CHECK(F.cmd17_arguments[0] == 9 && F.cmd17_arguments[1] == 10);
	expected[count++] = DTV_SD_CMD_READ_MULTIPLE_BLOCK;     /* refused: the CRC of the block is wrong */
	append_commands(expected, &count, identify_four_bits, IDENTIFY_FOUR_BITS);
	expected[count++] = DTV_SD_CMD_READ_SINGLE_BLOCK;
	expected[count++] = DTV_SD_CMD_READ_SINGLE_BLOCK;       /* the block once more, then the next one */
	fake_dump_commands("crc error");
	CHECK(F.command_count == count);
	CHECK(fake_commands_are(expected, count));
	CHECK(fake_read2(NULL, DTV_SDHCI_CLOCK_CONTROL) == CLOCK_REGISTER(8u));  /* four bits at 12.5 MHz */
	CHECK(F.regs[DTV_SDHCI_HOST_CONTROL_1] == DTV_SDHCI_HOST_4_BIT);
	/* The configuration is kept: the next read asks its blocks with CMD18 and nothing else. */
	F.command_count = 0;
	CHECK(dtv_sdhci_read(&F.host, words, 11, 2) == 0);
	CHECK(F.command_count == 1);
	CHECK(F.commands[0] == DTV_SD_CMD_READ_MULTIPLE_BLOCK);
	CHECK(F.host.configuration == 1);
	return failures;
}

/*
 * The same error in the last configuration: there is no next one.  The
 * read fails, and the read that follows identifies the card again, there.
 */
static int
test_crc_error_last(void)
{
	static uint32_t words[DTV_SDHCI_WORDS_PER_BLOCK];
	static unsigned int expected[16];
	unsigned int count = 0;

	fake_reset(true);
	F.host.configuration = DTV_SDHCI_CONFIGURATIONS - 1u;
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 0) == 0);
	F.command_count = 0;
	F.inject = DTV_SDHCI_ERROR_DATA_CRC;
	CHECK(dtv_sdhci_read(&F.host, words, 9, 2) == EIO);
	CHECK(F.host.identified == false);
	CHECK(F.host.errors == 1);
	CHECK(F.host.last_status == DTV_SDHCI_ERROR_DATA_CRC);
	CHECK(F.host.configuration == DTV_SDHCI_CONFIGURATIONS - 1u);
	CHECK(F.command_count == 1);                    /* nothing was identified again: no next one */
	CHECK(F.commands[0] == DTV_SD_CMD_READ_MULTIPLE_BLOCK);
	CHECK(F.cmd18_count == 1);
	CHECK(F.cmd17_count == 0);                      /* no fallback in the last configuration */
	F.command_count = 0;
	CHECK(dtv_sdhci_read(&F.host, words, 9, 1) == 0);
	append_commands(expected, &count, identify_one_bit, IDENTIFY_ONE_BIT);
	expected[count++] = DTV_SD_CMD_READ_SINGLE_BLOCK;
	CHECK(F.command_count == count);
	CHECK(fake_commands_are(expected, count));
	CHECK(fake_blocks_read(9, 1, words));
	CHECK(F.cmd17_arguments[0] == 9);
	return failures;
}

/*
 * A data timeout while the card holds the DAT line: the reset of the
 * line does not release it, the driver aborts with CMD12, of the type
 * abort in the Command register; then, as after any error, the card is
 * identified again in the next configuration and the block is asked once
 * more.
 */
static int
test_stuck(void)
{
	static uint32_t words[DTV_SDHCI_WORDS_PER_BLOCK];

	fake_reset(true);
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 0) == 0);
	F.inject = DTV_SDHCI_ERROR_DATA_TIMEOUT;
	F.stuck = true;
	CHECK(dtv_sdhci_read(&F.host, words, 3, 1) == 0);
	CHECK(fake_blocks_read(3, 1, words));
	CHECK(F.raised == DTV_SDHCI_ERROR_DATA_TIMEOUT);
	CHECK(F.aborts == 1);
	CHECK(F.host.errors == 1);
	CHECK(F.host.configuration == 1);
	CHECK((fake_read4(NULL, DTV_SDHCI_PRESENT_STATE) &
	    (DTV_SDHCI_STATE_CMD_INHIBIT_CMD | DTV_SDHCI_STATE_CMD_INHIBIT_DAT)) == 0);
	CHECK(fake_get2(DTV_SDHCI_ERROR_INT_STATUS) == 0);
	return failures;
}

/*
 * What the board did at its first boot with the driver, on 2026-12-07: in
 * the best configuration the data and its CRC arrive and the end bit
 * does not.  The card is identified again in each next configuration and
 * the block is asked once more: the read succeeds in the first that
 * carries the card, which is kept.
 */
static int
test_ladder(void)
{
	static uint32_t words[2 * DTV_SDHCI_WORDS_PER_BLOCK];
	static unsigned int expected[64];
	unsigned int count = 0, acmd6 = 0, i;
	int error;

	fake_reset(true);
	F.interrupts = true;
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 400000) == 0);
	F.command_count = 0;
	F.fail_data = 2;
	error = dtv_sdhci_read(&F.host, words, 9, 2);
	CHECK(error == 0);
	CHECK(fake_blocks_read(9, 2, words));
	CHECK(F.host.errors == 2);
	CHECK(F.raised == DTV_SDHCI_ERROR_DATA_END_BIT);
	CHECK(F.host.configuration == 2);
	CHECK(F.host.identified == true);
	CHECK(F.cmd18_count == 1 && F.cmd18_arguments[0] == 9 && F.cmd18_counts[0] == 2);
	CHECK(F.cmd17_count == 3);                      /* refused once in config 1, then two blocks in config 2 */
	CHECK(F.cmd17_arguments[0] == 9 && F.cmd17_arguments[1] == 9 && F.cmd17_arguments[2] == 10);
	/* Refused in the configuration 0 (CMD18); identified again in 1, four bits: refused (CMD17);
	 * identified again in 2, one bit: the block, then the next one. */
	expected[count++] = DTV_SD_CMD_READ_MULTIPLE_BLOCK;
	append_commands(expected, &count, identify_four_bits, IDENTIFY_FOUR_BITS);
	expected[count++] = DTV_SD_CMD_READ_SINGLE_BLOCK;
	append_commands(expected, &count, identify_one_bit, IDENTIFY_ONE_BIT);
	expected[count++] = DTV_SD_CMD_READ_SINGLE_BLOCK;
	expected[count++] = DTV_SD_CMD_READ_SINGLE_BLOCK;
	fake_dump_commands("ladder");
	CHECK(F.command_count == count);
	CHECK(fake_commands_are(expected, count));
	for (i = 0; i < F.command_count; i++) {
		if (F.commands[i] == DTV_SD_ACMD_SET_BUS_WIDTH) {
			acmd6++;
		}
	}
	CHECK(acmd6 == 1);                              /* the one identification in four bits */
	CHECK(fake_read2(NULL, DTV_SDHCI_CLOCK_CONTROL) == CLOCK_REGISTER(4u));   /* one bit at 25 MHz */
	CHECK(F.regs[DTV_SDHCI_HOST_CONTROL_1] == 0);
	CHECK(F.clock_stops == 2u * 3u);                /* two changes of the clock per identification */
	/* The configuration is kept: nothing is identified again. */
	F.command_count = 0;
	CHECK(dtv_sdhci_read(&F.host, words, 11, 2) == 0);
	CHECK(F.command_count == 1);
	CHECK(F.commands[0] == DTV_SD_CMD_READ_MULTIPLE_BLOCK);
	CHECK(F.host.configuration == 2);
	return failures;
}

/*
 * A card that is read in no configuration: each is tried once, and the
 * read fails in the last.  The card is identified again there before the
 * next read, which stays there.
 */
static int
test_ladder_end(void)
{
	static uint32_t words[DTV_SDHCI_WORDS_PER_BLOCK];

	fake_reset(true);
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 400000) == 0);
	F.fail_data = 1000u;
	CHECK(dtv_sdhci_read(&F.host, words, 7, 1) == EIO);
	CHECK(F.host.errors == DTV_SDHCI_CONFIGURATIONS);
	CHECK(F.host.configuration == DTV_SDHCI_CONFIGURATIONS - 1u);
	CHECK(F.host.identified == false);
	CHECK(fake_read2(NULL, DTV_SDHCI_CLOCK_CONTROL) == CLOCK_REGISTER(250u)); /* 400 kHz, one bit */
	CHECK(F.regs[DTV_SDHCI_HOST_CONTROL_1] == 0);
	F.fail_data = 0;
	CHECK(dtv_sdhci_read(&F.host, words, 7, 1) == 0);
	CHECK(fake_blocks_read(7, 1, words));
	CHECK(F.host.configuration == DTV_SDHCI_CONFIGURATIONS - 1u);
	CHECK(F.host.errors == DTV_SDHCI_CONFIGURATIONS);
	return failures;
}

/*
 * The configuration given before the identification: the card is
 * prepared there.  A number beyond the last is the best one.
 */
static int
test_start_configuration(void)
{
	static uint32_t words[DTV_SDHCI_WORDS_PER_BLOCK];

	fake_reset(true);
	F.acmd41_polls = 1;
	F.host.configuration = 2;
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 0) == 0);
	CHECK(F.command_count == IDENTIFY_ONE_BIT);
	CHECK(fake_commands_are(identify_one_bit, IDENTIFY_ONE_BIT));
	CHECK(F.host.configuration == 2);
	CHECK(F.regs[DTV_SDHCI_HOST_CONTROL_1] == 0);
	CHECK(dtv_sdhci_read(&F.host, words, 1, 1) == 0);
	CHECK(fake_blocks_read(1, 1, words));

	fake_reset(true);
	F.acmd41_polls = 1;
	F.host.configuration = DTV_SDHCI_CONFIGURATIONS - 1u;
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 400000) == 0);
	CHECK(F.command_count == IDENTIFY_ONE_BIT);
	CHECK(fake_read2(NULL, DTV_SDHCI_CLOCK_CONTROL) == CLOCK_REGISTER(250u)); /* the clock of the identification */
	CHECK(dtv_sdhci_read(&F.host, words, 0, 1) == 0);

	fake_reset(true);
	F.acmd41_polls = 1;
	F.host.configuration = DTV_SDHCI_CONFIGURATIONS;
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 0) == 0);
	CHECK(F.host.configuration == 0);
	CHECK(F.command_count == IDENTIFY_FOUR_BITS);  /* four bits: ACMD6 is asked */
	return failures;
}

/*
 * What the board answered to CMD2 and to CMD9 at its first boot with the
 * driver: read as Table 2-12 says, the CID is the card's and the CSD
 * tells the medium of 16 GB.  The driver of that boot read the bytes in
 * another order and found 509 blocks: this would have caught it.
 */
static int
test_board_capture(void)
{
	static uint32_t words[DTV_SDHCI_WORDS_PER_BLOCK];

	fake_reset(true);
	F.captured = true;
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 0) == 0);
	CHECK(memcmp(F.host.cid, fake_board_cid_bytes, 15) == 0);
	CHECK(F.host.cid[15] == 0);
	CHECK(memcmp(F.host.csd, fake_board_csd_bytes, 15) == 0);
	CHECK(F.host.csd[15] == 0);
	CHECK(F.host.block_count == FAKE_BOARD_BLOCKS);
	fake_dump_commands("board");
	CHECK(dtv_sdhci_read(&F.host, words, FAKE_BOARD_BLOCKS - 1u, 1) == 0);
	CHECK(dtv_sdhci_read(&F.host, words, FAKE_BOARD_BLOCKS, 1) == EINVAL);
	return failures;
}

/*
 * The rate of the reads: `block_count` blocks one by one, the time of the
 * bus from the first to the last, the errors and the configuration meanwhile.
 */
static int
test_measure(void)
{
	static uint32_t block[DTV_SDHCI_WORDS_PER_BLOCK];
	struct dtv_sdhci_rate rate;
	uint64_t started;

	fake_reset(true);
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 0) == 0);
	F.command_count = 0;
	started = F.polls;
	CHECK(dtv_sdhci_measure(&F.host, block, 3, 5, &rate) == 0);
	CHECK(rate.blocks == 5);
	CHECK(rate.errors == 0);
	CHECK(rate.configuration == 0);
	CHECK(rate.nanoseconds != 0);
	CHECK(rate.nanoseconds == (F.polls - started) * 1000u);   /* a microsecond a poll */
	CHECK(F.cmd17_count == 5);
	CHECK(F.command_count == 5);                              /* a block a command, nothing else */

	/* A card the best two configurations do not carry: walked as in any read, and counted. */
	fake_reset(true);
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 0) == 0);
	F.fail_data = 2;
	CHECK(dtv_sdhci_measure(&F.host, block, 3, 5, &rate) == 0);
	CHECK(rate.blocks == 5);
	CHECK(rate.errors == 2);
	CHECK(rate.configuration == 2);

	/* A card no configuration carries: the errno, and nothing read. */
	fake_reset(true);
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 0) == 0);
	F.fail_data = 1000u;
	CHECK(dtv_sdhci_measure(&F.host, block, 3, 5, &rate) == EIO);
	CHECK(rate.blocks == 0);
	CHECK(rate.errors == DTV_SDHCI_CONFIGURATIONS);
	CHECK(rate.configuration == DTV_SDHCI_CONFIGURATIONS - 1u);

	/* Past the end of the medium: the last block is read, then the errno of the range. */
	fake_reset(true);
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 0) == 0);
	CHECK(dtv_sdhci_measure(&F.host, block, F.host.block_count - 1u, 2, &rate) == EINVAL);
	CHECK(rate.blocks == 1);
	return failures;
}

/*
 * The line of the rate, with numbers by hand.  131072 blocks are 65536
 * KiB: in 15.978444444 s that is 4101 KiB/s, 4.00 MiB/s, and 121.9 us a
 * block.  2000 blocks in one second: 1000 KiB/s, 0.97 MiB/s, 500.0 us a
 * block.
 */
static int
test_rate_line(void)
{
	struct dtv_sdhci_rate rate;

	fake_reset(true);
	F.host.bus = &fake_bus;
	rate.blocks = 131072u;
	rate.nanoseconds = 15978444444ull;
	rate.errors = 0;
	rate.configuration = 0;
	dtv_sdhci_log_rate(&F.host, 0, 131072u, &rate, 0);
	CHECK(fake_log_has("dtv_sdhci: rate: 131072 block(s) of 512 bytes asked from block 0: "
	    "131072 read in 15978 ms: 121.9 us a block; 4101 KiB/s (4.00 MiB/s); "
	    "0 error(s) of the controller; configuration 0 (four bits at 25000000 Hz); error 0\n"));

	fake_reset(true);
	F.host.bus = &fake_bus;
	rate.blocks = 2000u;
	rate.nanoseconds = 1000000000ull;
	rate.errors = 3;
	rate.configuration = 9;
	dtv_sdhci_log_rate(&F.host, 4096u, 2000u, &rate, 0);
	CHECK(fake_log_has("asked from block 4096: 2000 read in 1000 ms: 500.0 us a block; "
	    "1000 KiB/s (0.97 MiB/s); 3 error(s) of the controller; "
	    "configuration 9 (one bit at 400000 Hz); error 0\n"));

	/* Nothing read, no time counted: nothing is divided by zero. */
	fake_reset(true);
	F.host.bus = &fake_bus;
	rate.blocks = 0u;
	rate.nanoseconds = 0u;
	rate.errors = 0;
	rate.configuration = 0;
	dtv_sdhci_log_rate(&F.host, 0, 5u, &rate, EIO);
	CHECK(fake_log_has("asked from block 0: 0 read in 0 ms: 0.0 us a block; 0 KiB/s (0.00 MiB/s); "
	    "0 error(s) of the controller; configuration 0 (four bits at 25000000 Hz); error 5\n"));
	return failures;
}

/* A command whose response has a wrong CRC: the identification stops with EIO. */
static int
test_command_crc(void)
{
	fake_reset(true);
	F.inject_command_crc = true;
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 0) == EIO);
	CHECK(F.command_count == 4);                    /* CMD0, CMD8, CMD55, ACMD41 (refused), then nothing */
	CHECK(F.host.last_status == DTV_SDHCI_ERROR_COMMAND_CRC);
	CHECK(F.host.identified == false);
	return failures;
}

static int
test_locked(void)
{
	fake_reset(true);
	F.locked = true;
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 0) == EACCES);
	return failures;
}

static int
test_never_ready(void)
{
	fake_reset(true);
	F.acmd41_polls = 10000;
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 0) == ETIMEDOUT);
	CHECK(F.acmd41_seen == 1u + 110u);              /* asked once, then 110 times with the window */
	CHECK(F.host.slept >= 109u * DTV_SDHCI_ACMD41_INTERVAL_STEPS);
	CHECK(F.command_count == 2 + 2u * (1u + 110u));
	CHECK(F.commands[2] == DTV_SD_CMD_APP_CMD);
	return failures;
}

static int
test_old_controller(void)
{
	fake_reset(true);
	fake_put2(DTV_SDHCI_HOST_VERSION, 0x0001);
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 0) == ENODEV);
	CHECK(F.command_count == 0);
	return failures;
}

static int
test_min_clock(void)
{
	fake_reset(true);
	F.acmd41_polls = 1;
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 400000) == 0);
	CHECK(F.clock_stops == 2);
	return failures;
}

/*
 * Multi-block reads of 1, 2, 127, 128, 129 and 300 blocks (and 0):
 * runs of up to DTV_SDHCI_MULTI_MAX go by CMD18 with Block Count and
 * Auto CMD12; a single remaining block goes by CMD17.
 */
static int
test_multi_block(void)
{
	static uint32_t words[300 * DTV_SDHCI_WORDS_PER_BLOCK];
	static const uint16_t expected_mode = DTV_SDHCI_TRANSFER_READ | DTV_SDHCI_TRANSFER_MULTIPLE |
	    DTV_SDHCI_TRANSFER_BLOCK_COUNT_ENABLE | DTV_SDHCI_TRANSFER_AUTO_CMD12;
	static const unsigned int expected_129[] = {
		DTV_SD_CMD_READ_MULTIPLE_BLOCK, DTV_SD_CMD_READ_SINGLE_BLOCK,
	};
	static const unsigned int expected_300[] = {
		DTV_SD_CMD_READ_MULTIPLE_BLOCK, DTV_SD_CMD_READ_MULTIPLE_BLOCK,
		DTV_SD_CMD_READ_MULTIPLE_BLOCK,
	};

	fake_reset(true);
	F.interrupts = true;
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 0) == 0);

	/* 0 blocks: nothing issued. */
	F.command_count = 0;
	CHECK(dtv_sdhci_read(&F.host, words, 10, 0) == 0);
	CHECK(F.command_count == 0);

	/* 1 block: CMD17 alone. */
	F.command_count = 0;
	F.cmd17_count = 0;
	F.cmd18_count = 0;
	F.auto_cmd12_count = 0;
	CHECK(dtv_sdhci_read(&F.host, words, 10, 1) == 0);
	CHECK(fake_blocks_read(10, 1, words));
	CHECK(F.command_count == 1 && F.commands[0] == DTV_SD_CMD_READ_SINGLE_BLOCK);
	CHECK(F.cmd17_count == 1 && F.cmd17_arguments[0] == 10);
	CHECK(F.cmd18_count == 0 && F.auto_cmd12_count == 0);
	CHECK(F.state == FAKE_TRAN);

	/* 2 blocks: one CMD18 with Block Count = 2 and Auto CMD12. */
	F.command_count = 0;
	F.cmd17_count = 0;
	F.cmd18_count = 0;
	F.auto_cmd12_count = 0;
	CHECK(dtv_sdhci_read(&F.host, words, 20, 2) == 0);
	CHECK(fake_blocks_read(20, 2, words));
	CHECK(F.command_count == 1 && F.commands[0] == DTV_SD_CMD_READ_MULTIPLE_BLOCK);
	CHECK(F.cmd18_count == 1 && F.cmd18_arguments[0] == 20 && F.cmd18_counts[0] == 2);
	CHECK(F.cmd18_modes[0] == expected_mode);
	CHECK(F.cmd17_count == 0 && F.auto_cmd12_count == 1);
	CHECK(fake_get2(DTV_SDHCI_BLOCK_COUNT) == 0u);
	CHECK(F.state == FAKE_TRAN);

	/* 127 blocks: one CMD18. */
	F.command_count = 0;
	F.cmd17_count = 0;
	F.cmd18_count = 0;
	F.auto_cmd12_count = 0;
	CHECK(dtv_sdhci_read(&F.host, words, 50, 127) == 0);
	CHECK(fake_blocks_read(50, 127, words));
	CHECK(F.command_count == 1 && F.commands[0] == DTV_SD_CMD_READ_MULTIPLE_BLOCK);
	CHECK(F.cmd18_count == 1 && F.cmd18_arguments[0] == 50 && F.cmd18_counts[0] == 127);
	CHECK(F.cmd18_modes[0] == expected_mode);
	CHECK(F.cmd17_count == 0 && F.auto_cmd12_count == 1);
	CHECK(F.state == FAKE_TRAN);

	/* 128 blocks (DTV_SDHCI_MULTI_MAX): one CMD18. */
	F.command_count = 0;
	F.cmd17_count = 0;
	F.cmd18_count = 0;
	F.auto_cmd12_count = 0;
	CHECK(dtv_sdhci_read(&F.host, words, 200, 128) == 0);
	CHECK(fake_blocks_read(200, 128, words));
	CHECK(F.command_count == 1 && F.commands[0] == DTV_SD_CMD_READ_MULTIPLE_BLOCK);
	CHECK(F.cmd18_count == 1 && F.cmd18_arguments[0] == 200 && F.cmd18_counts[0] == 128);
	CHECK(F.cmd18_modes[0] == expected_mode);
	CHECK(F.cmd17_count == 0 && F.auto_cmd12_count == 1);
	CHECK(F.state == FAKE_TRAN);

	/* 129 blocks: one CMD18 of 128, then one CMD17 for the single last block. */
	F.command_count = 0;
	F.cmd17_count = 0;
	F.cmd18_count = 0;
	F.auto_cmd12_count = 0;
	CHECK(dtv_sdhci_read(&F.host, words, 400, 129) == 0);
	CHECK(fake_blocks_read(400, 129, words));
	CHECK(F.command_count == 2 && fake_commands_are(expected_129, 2));
	CHECK(F.cmd18_count == 1 && F.cmd18_arguments[0] == 400 && F.cmd18_counts[0] == 128);
	CHECK(F.cmd17_count == 1 && F.cmd17_arguments[0] == 528);
	CHECK(F.auto_cmd12_count == 1);
	CHECK(F.state == FAKE_TRAN);

	/* 300 blocks: three CMD18 runs (128, 128, 44). */
	F.command_count = 0;
	F.cmd17_count = 0;
	F.cmd18_count = 0;
	F.auto_cmd12_count = 0;
	CHECK(dtv_sdhci_read(&F.host, words, 1000, 300) == 0);
	CHECK(fake_blocks_read(1000, 300, words));
	CHECK(F.command_count == 3 && fake_commands_are(expected_300, 3));
	CHECK(F.cmd18_count == 3);
	CHECK(F.cmd18_arguments[0] == 1000 && F.cmd18_counts[0] == 128 &&
	    F.cmd18_modes[0] == expected_mode);
	CHECK(F.cmd18_arguments[1] == 1128 && F.cmd18_counts[1] == 128 &&
	    F.cmd18_modes[1] == expected_mode);
	CHECK(F.cmd18_arguments[2] == 1256 && F.cmd18_counts[2] == 44 &&
	    F.cmd18_modes[2] == expected_mode);
	CHECK(F.cmd17_count == 0 && F.auto_cmd12_count == 3);
	CHECK(F.host.errors == 0 && F.host.timeouts == 0);
	CHECK(F.state == FAKE_TRAN);
	return failures;
}

/*
 * A Data CRC Error in the middle of a CMD18 run: the driver recovers,
 * steps the configuration ladder, reads that run block by block with
 * CMD17, and resumes CMD18 for any following run.
 */
static int
test_multi_crc_mid(void)
{
	static uint32_t words[135 * DTV_SDHCI_WORDS_PER_BLOCK];
	static unsigned int expected[64];
	unsigned int count = 0, i;

	fake_reset(true);
	F.interrupts = true;
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 0) == 0);
	F.command_count = 0;
	F.cmd17_count = 0;
	F.cmd18_count = 0;
	F.auto_cmd12_count = 0;
	fake_log_used = 0;
	fake_log_text[0] = '\0';
	F.inject = DTV_SDHCI_ERROR_DATA_CRC;
	F.inject_block = 5;
	F.stuck = true;
	CHECK(dtv_sdhci_read(&F.host, words, 20, 10) == 0);
	CHECK(fake_blocks_read(20, 10, words));
	CHECK(F.host.errors == 1);
	CHECK(F.raised == DTV_SDHCI_ERROR_DATA_CRC);
	CHECK(F.host.configuration == 1);
	CHECK(F.aborts == 1);
	CHECK(F.cmd18_count == 1 && F.cmd18_arguments[0] == 20 && F.cmd18_counts[0] == 10);
	CHECK(F.cmd17_count == 10);
	for (i = 0; i < 10; i++) {
		CHECK(F.cmd17_arguments[i] == 20u + i);
	}
	CHECK(F.auto_cmd12_count == 0);
	CHECK(F.state == FAKE_TRAN);
	expected[count++] = DTV_SD_CMD_READ_MULTIPLE_BLOCK;
	expected[count++] = DTV_SD_CMD_STOP_TRANSMISSION;
	append_commands(expected, &count, identify_four_bits, IDENTIFY_FOUR_BITS);
	for (i = 0; i < 10; i++) {
		expected[count++] = DTV_SD_CMD_READ_SINGLE_BLOCK;
	}
	CHECK(F.command_count == count);
	CHECK(fake_commands_are(expected, count));
	CHECK(fake_log_has("dtv_sdhci: CMD18 data: error"));
	CHECK(fake_log_has("dtv_sdhci: CMD18: present state"));

	/* A 135-block read failing in the first 128-block run: that run goes by CMD17, the remaining
	 * 7 blocks resume with CMD18 in the new configuration. */
	fake_reset(true);
	F.interrupts = true;
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 0) == 0);
	F.command_count = 0;
	F.cmd17_count = 0;
	F.cmd18_count = 0;
	F.auto_cmd12_count = 0;
	F.inject = DTV_SDHCI_ERROR_DATA_CRC;
	F.inject_block = 3;
	CHECK(dtv_sdhci_read(&F.host, words, 100, 135) == 0);
	CHECK(fake_blocks_read(100, 135, words));
	CHECK(F.host.errors == 1 && F.host.configuration == 1);
	CHECK(F.cmd18_count == 2);
	CHECK(F.cmd18_arguments[0] == 100 && F.cmd18_counts[0] == 128);
	CHECK(F.cmd18_arguments[1] == 228 && F.cmd18_counts[1] == 7);
	CHECK(F.cmd17_count == 128);
	CHECK(F.cmd17_arguments[0] == 100 && F.cmd17_arguments[127] == 227);
	CHECK(F.auto_cmd12_count == 1);
	CHECK(F.state == FAKE_TRAN);
	return failures;
}

/*
 * An error of Auto CMD12 at the end of a CMD18: the driver reads Auto
 * CMD Error Status, resets the CMD line and aborts with CMD12, then
 * reads that run block by block with CMD17 in the next configuration.
 */
static int
test_multi_auto_cmd12_error(void)
{
	static uint32_t words[4 * DTV_SDHCI_WORDS_PER_BLOCK];
	static unsigned int expected[64];
	unsigned int count = 0, i;

	fake_reset(true);
	F.interrupts = true;
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 0) == 0);
	F.command_count = 0;
	F.cmd17_count = 0;
	F.cmd18_count = 0;
	F.auto_cmd12_count = 0;
	fake_log_used = 0;
	fake_log_text[0] = '\0';
	F.inject_auto_cmd = DTV_SDHCI_AUTO_CMD_TIMEOUT;
	CHECK(dtv_sdhci_read(&F.host, words, 40, 4) == 0);
	CHECK(fake_blocks_read(40, 4, words));
	CHECK(F.host.errors == 1);
	CHECK(F.raised == DTV_SDHCI_ERROR_AUTO_CMD);
	CHECK(F.host.configuration == 1);
	CHECK(F.aborts == 1);
	CHECK(F.auto_cmd12_count == 0);
	CHECK(F.cmd18_count == 1 && F.cmd18_arguments[0] == 40 && F.cmd18_counts[0] == 4);
	CHECK(F.cmd17_count == 4);
	for (i = 0; i < 4; i++) {
		CHECK(F.cmd17_arguments[i] == 40u + i);
	}
	CHECK(F.state == FAKE_TRAN);
	expected[count++] = DTV_SD_CMD_READ_MULTIPLE_BLOCK;
	expected[count++] = DTV_SD_CMD_STOP_TRANSMISSION;
	append_commands(expected, &count, identify_four_bits, IDENTIFY_FOUR_BITS);
	for (i = 0; i < 4; i++) {
		expected[count++] = DTV_SD_CMD_READ_SINGLE_BLOCK;
	}
	CHECK(F.command_count == count);
	CHECK(fake_commands_are(expected, count));
	CHECK(fake_log_has("dtv_sdhci: CMD18 end: error"));
	CHECK(fake_log_has("auto CMD"));
	CHECK(fake_log_has("auto CMD error status 0x0002"));

	/* The next read uses CMD18 again in configuration 1. */
	F.command_count = 0;
	CHECK(dtv_sdhci_read(&F.host, words, 44, 4) == 0);
	CHECK(fake_blocks_read(44, 4, words));
	CHECK(F.command_count == 1 && F.commands[0] == DTV_SD_CMD_READ_MULTIPLE_BLOCK);
	CHECK(F.auto_cmd12_count == 1);
	CHECK(F.state == FAKE_TRAN);
	return failures;
}

/* SDSC (byte addressing): CMD18 and fallback CMD17 pass byte addresses. */
static int
test_sdsc_multi(void)
{
	static uint32_t words[130 * DTV_SDHCI_WORDS_PER_BLOCK];

	fake_reset(true);
	F.answers_cmd8 = false;
	CHECK(dtv_sdhci_identify(&F.host, &fake_bus, 0, 0) == 0);
	CHECK(F.host.block_addressed == false);

	/* 130 blocks: CMD18 (128) + CMD18 (2) with byte arguments. */
	F.command_count = 0;
	F.cmd17_count = 0;
	F.cmd18_count = 0;
	F.auto_cmd12_count = 0;
	CHECK(dtv_sdhci_read(&F.host, words, 1000, 130) == 0);
	CHECK(fake_blocks_read(1000, 130, words));
	CHECK(F.cmd18_count == 2 && F.cmd17_count == 0 && F.auto_cmd12_count == 2);
	CHECK(F.cmd18_arguments[0] == 1000u * 512u && F.cmd18_counts[0] == 128);
	CHECK(F.cmd18_arguments[1] == 1128u * 512u && F.cmd18_counts[1] == 2);

	/* 129 blocks: CMD18 (128) + CMD17 (1) with byte arguments. */
	F.command_count = 0;
	F.cmd17_count = 0;
	F.cmd18_count = 0;
	F.auto_cmd12_count = 0;
	CHECK(dtv_sdhci_read(&F.host, words, 2000, 129) == 0);
	CHECK(fake_blocks_read(2000, 129, words));
	CHECK(F.cmd18_count == 1 && F.cmd18_arguments[0] == 2000u * 512u && F.cmd18_counts[0] == 128);
	CHECK(F.cmd17_count == 1 && F.cmd17_arguments[0] == 2128u * 512u);

	/* CRC error mid-CMD18 on SDSC: fallback CMD17s also carry byte arguments. */
	F.command_count = 0;
	F.cmd17_count = 0;
	F.cmd18_count = 0;
	F.inject = DTV_SDHCI_ERROR_DATA_CRC;
	F.inject_block = 2;
	CHECK(dtv_sdhci_read(&F.host, words, 500, 4) == 0);
	CHECK(fake_blocks_read(500, 4, words));
	CHECK(F.cmd18_count == 1 && F.cmd18_arguments[0] == 500u * 512u && F.cmd18_counts[0] == 4);
	CHECK(F.cmd17_count == 4);
	CHECK(F.cmd17_arguments[0] == 500u * 512u && F.cmd17_arguments[1] == 501u * 512u &&
	    F.cmd17_arguments[2] == 502u * 512u && F.cmd17_arguments[3] == 503u * 512u);
	return failures;
}

int
main(void)
{
	printf("== a card SDHC, with the interrupt of the controller\n");
	test_sdhc(true, false);
	printf("== the same, without any interrupt\n");
	test_sdhc(false, false);
	printf("== the same, with interrupts that are not those of the controller\n");
	test_sdhc(true, true);
	printf("== no card\n");
	test_no_card();
	printf("== a card SDSC that does not know CMD8\n");
	test_sdsc();
	printf("== the card of the bench as its board answered\n");
	test_board_capture();
	printf("== a card that answers CMD8 wrong\n");
	test_wrong_cmd8();
	printf("== a block with a CRC error: the next configuration, and the block once more\n");
	test_crc_error();
	printf("== the same in the last configuration: the read fails, the next read identifies again\n");
	test_crc_error_last();
	printf("== a data timeout with the line held: the abort command\n");
	test_stuck();
	printf("== a card the best configurations do not carry: the ladder\n");
	test_ladder();
	printf("== a card no configuration carries\n");
	test_ladder_end();
	printf("== the configuration to start from\n");
	test_start_configuration();
	printf("== the rate of the reads\n");
	test_measure();
	printf("== the line of the rate\n");
	test_rate_line();
	printf("== a command whose response has a wrong CRC\n");
	test_command_crc();
	printf("== a locked card\n");
	test_locked();
	printf("== a card never ready\n");
	test_never_ready();
	printf("== a controller of the specification 2.00\n");
	test_old_controller();
	printf("== the lowest clock given\n");
	test_min_clock();
	printf("== multi-block reads (1, 2, 127, 128, 129, 300 blocks)\n");
	test_multi_block();
	printf("== a CRC error in the middle of a CMD18 run\n");
	test_multi_crc_mid();
	printf("== an Auto CMD12 error at the end of a CMD18 run\n");
	test_multi_auto_cmd12_error();
	printf("== SDSC multi-block reads (byte addressing)\n");
	test_sdsc_multi();
	printf("\n%u checks, %u failed\n", checks, failures);
	return failures != 0;
}
