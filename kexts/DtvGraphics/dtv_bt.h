/*
 * The Bluetooth half of the CYW43455 of the Raspberry Pi 5, on BCM2712's UARTA: the core.
 *
 * The half talks HCI over H4 (Bluetooth Core, Vol 4, Parts A and E) on a 16550A-type UART: uarta
 * of the firmware's tree, a brcm,bcm7271-uart.  This core brings the half up and then moves its
 * bytes:
 *
 *   - the bring-up, on the caller's thread, every command polled byte by byte: the pins of the
 *     two steppings of BCM2712, BT_ON's power cycle, HCI_Reset at 115200 baud, 3 Mbaud for the
 *     download, the minidriver and the records of the firmware (a .hcd) as HCI commands, 115200
 *     again for the firmware in RAM, its version, its address, 3 Mbaud for good, the depth of the
 *     UART's FIFO measured in its internal loopback, and a headset's voice routed to HCI;
 *   - the link, from one thread of the caller's and the UART's interrupt: the FIFOs and two rings
 *     under one spin lock, the H4 framing followed as bytes arrive so that a reader is woken once
 *     a packet and not once a FIFO load, the answer to Broadcom's chip query rewritten for
 *     BlueTool, and the voice route written again behind an HCI_Reset of macOS's when the chip
 *     drops it.
 *
 * It knows nothing of the kernel it runs in: every register access, delay, timestamp, blob lookup,
 * board fact and log line goes through struct dtv_bt_ops, given by its caller, so the same file is
 * built in the kext and on the host against the fake of tests/bt_host.c.  It allocates nothing of
 * its own (the caller owns the struct it keeps its state in), has no floating point, no recursion
 * and no VLA.  Every wait is bounded twice, by the clock and by a count of polls, should the clock
 * not move.  Nothing in it may stop a boot: a chip that does not answer costs one line and the
 * thread's end.
 *
 * Sources, cited by section below:
 *   M/   Project Malum, commit 8bb9bed, malum-kext/, MIT: bluetooth_cyw43455.cpp (itself "ported
 *        from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission", MIT), with
 *        bt_uart.hpp, bt_h4.hpp, bt_hci.hpp, radio_pins.cpp, radio_policy.hpp, tested on the board
 *        and fixed there through commits f32c378 (the interrupt, the FIFO, the address), 24dd0f7 (a
 *        wait that is interrupted), 8525462 (a wake a packet, a real-time thread), 92cb449 (a port
 *        closed while it opens) and 5fd2dc0 (the voice route).  The device logic and the sequence
 *        come from there; the way into Apple's binary (the hand-made vtables of vma2_kpi.hpp, the
 *        EL2 relay of the interrupt, the per-process sysctl hook) does not.
 *   P/   Pectin (github.com/Cosmo/pectin), commits 122fbc9 and 9339450, MIT:
 *        drivers/bluetooth/bluetooth_cyw43455.cpp and h4.hpp: a packet is kept whole when the port
 *        opens, closes and is flushed, on both sides of the wire, and a reader that gives room back
 *        wakes the worker.
 *   DTS  bcm2712-rpi-5-b.dtb of the bench's firmware, read with dtc on 2026-12-23: serial@7d50c000
 *        and its bluetooth child, pinctrl@7d504100 (uarta_24_pins, bt_shutdown_pins),
 *        gpio@7d508500, the clocks clk-sw-baud and clk-uart.
 *   L/   Linux raspberrypi/linux rpi-6.18.y, GPL-2.0, read for how the hardware behaves and never
 *        copied: drivers/tty/serial/8250/8250_bcm7271.c, drivers/tty/serial/8250/8250.h (the
 *        registers of a 16550A), drivers/bluetooth/hci_bcm.c and btbcm.c (the download, the
 *        address), drivers/pinctrl/bcm/pinctrl-bcm2712.c, drivers/gpio/gpio-brcmstb.c.
 *   HCI  Bluetooth Core Vol 4 Part A (H4) and Part E §5.4 (commands) and §5.7 (events); the
 *        vendor commands are Broadcom's, as M/ and L/btbcm.c use them.
 */

#ifndef DTV_BT_H
#define DTV_BT_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* clang-format off */
/*
 * Return codes: 0, or the negative of a Darwin errno (bsd/sys/errno.h).
 */
#define DTV_BT_OK 0
#define DTV_BT_EINTR (-4)	     /* dtv_bt_abort() ended a wait: the port was closed meanwhile */
#define DTV_BT_EIO (-5)		     /* the chip answered what it should not have, or a command's status is not 0 */
#define DTV_BT_ENXIO (-6)	     /* nothing answers on the line */
#define DTV_BT_EBUSY (-16)	     /* the caller's interrupt line is taken */
#define DTV_BT_ENODEV (-19)	     /* not a Pi 5, or a register window would not map */
#define DTV_BT_EINVAL (-22)	     /* an argument of the caller, or a firmware blob that is not one */
#define DTV_BT_ETIMEDOUT (-60)	     /* the chip, or its UART, did not answer in time */
#define DTV_BT_ENODATA (-96)	     /* the payload carries no firmware: the driver stops cleanly */

/* ---- The board ------------------------------------------------------------------------------
 * DTS: uarta: serial@7d50c000, compatible "brcm,bcm7271-uart", reg = <0x7d50c000 0x20>,
 * reg-shift = <2>, reg-io-width = <4>, clocks = <&clk_sw_baud>, clock-frequency = <96000000>,
 * interrupts = <0 276 4> (a shared interrupt, active at the high level), auto-flow-control,
 * uart-has-rtscts, pinctrl-0 = <&uarta_24_pins &bt_shutdown_pins>.  Its child bluetooth:
 * max-speed = <3000000>, shutdown-gpios = <&gio 29 0> (BT_ON, active high).
 * pinctrl@7d504100 reg = <0x7d504100 0x30>; gpio@7d508500 reg = <0x7d508500 0x40>: the same two
 * blocks the Wi-Fi driver changes (dtv_cyw43455.h), under one lock (ops->shared_lock).  The CPU
 * sees the SoC's peripherals at 0x10_00000000 (docs/hardware/pi5.md). */
#define DTV_BT_UART_PA 0x107d50c000ull
#define DTV_BT_UART_SIZE 0x20u
#define DTV_BT_SPI 276u
#define DTV_BT_CLOCK_HZ 96000000u /* DTS: clock-frequency of uarta, the clk_sw_baud of its clock */
#define DTV_BT_PINCTRL_PA 0x107d504100ull
#define DTV_BT_PINCTRL_SIZE 0x30u
#define DTV_BT_GPIO_PA 0x107d508500ull
#define DTV_BT_GPIO_SIZE 0x40u
#define DTV_BT_ON 29u		    /* DTS: shutdown-gpios of bluetooth: gio 29, active high */
#define DTV_BT_ON_LOW_US 50000u	    /* M/power_cycle_cyw43455: low 50 ms */
#define DTV_BT_ON_HIGH_US 150000u    /* M/: then high 150 ms */
#define DTV_BT_BAUD_INIT 115200u	    /* DTS: the speed the ROM and the RAM firmware talk at */
#define DTV_BT_BAUD_HIGH 3000000u    /* DTS: max-speed; M/: the operational link */

/* ---- The UART: a 16550A with 32-bit registers four bytes apart (DTS: reg-shift 2, reg-io-width 4;
 * L/8250_bcm7271.c) --------------------------------------------------------------------------- */
#define DTV_BT_UART_DR 0x00u  /* RBR when read, THR when written; DLL, then DLH in IER's place, with LCR bit 7 */
#define DTV_BT_UART_IER 0x04u /* the interrupt enable: receive 0x01, transmit 0x02, line status 0x04 */
#define DTV_BT_UART_FCR 0x08u /* written: the FIFO control; read: IIR, the interrupt identification */
#define DTV_BT_UART_LCR 0x0cu /* the line control: 0x03 is 8N1, 0x80 the divisor latch */
#define DTV_BT_UART_MCR 0x10u /* the modem control */
#define DTV_BT_UART_LSR 0x14u /* the line status: its error bits clear when it is read */
#define DTV_BT_UART_MSR 0x18u /* the modem status: bit 4 is CTS, 1 when the chip is ready to take */
#define DTV_BT_IER_RX 0x01u
#define DTV_BT_IER_TX 0x02u
#define DTV_BT_IER_LINE 0x04u
#define DTV_BT_IIR_PENDING 0x01u /* 0: an interrupt waits; bits 3:1 name it */
#define DTV_BT_FCR_ENABLE_CLEAR 0x87u /* FIFOs on and cleared, the receive trigger at half depth (M/bt_uart.hpp) */
#define DTV_BT_LCR_8N1 0x03u
#define DTV_BT_LCR_DLAB 0x80u
#define DTV_BT_MCR_RTS 0x02u
#define DTV_BT_MCR_OUT2 0x08u
#define DTV_BT_MCR_LOOP 0x10u /* the internal loopback: what is transmitted is received, nothing reaches the pin */
#define DTV_BT_MCR_AFE 0x20u  /* automatic flow control: RTS follows the receive trigger, CTS gates the transmitter */
#define DTV_BT_MCR_RUN (DTV_BT_MCR_RTS | DTV_BT_MCR_OUT2 | DTV_BT_MCR_AFE)
#define DTV_BT_LSR_DATA 0x01u
#define DTV_BT_LSR_OVERRUN 0x02u /* a byte was lost: the H4 stream has lost its framing */
#define DTV_BT_LSR_LINE_ERROR 0x1cu /* parity, framing, break */
#define DTV_BT_LSR_THRE 0x20u /* with FIFOs on: the whole transmit FIFO is empty */
#define DTV_BT_LSR_IDLE 0x40u /* the transmitter has nothing left to shift */
#define DTV_BT_MSR_CTS 0x10u
#define DTV_BT_FIFO_DEFAULT 16u /* what every 16550A has (M/bt_uart.hpp) */
#define DTV_BT_FIFO_MAX 64u

/* The GPIO controller of BCM2712 (M/bluetooth_cyw43455.cpp kGio*, the Wi-Fi core's): bank 0, the
 * pins 0 to 31 of three registers. */
#define DTV_BT_GPIO_ODEN 0x00u /* open drain enable */
#define DTV_BT_GPIO_DATA 0x04u
#define DTV_BT_GPIO_DIR 0x08u /* 1 = input */
/* clang-format on */

/* ---- HCI: the commands of the bring-up (Core Vol 4 Part E §5.4; the vendor ones as M/ names them)
 */
#define DTV_BT_HCI_RESET 0x0c03u
#define DTV_BT_HCI_READ_LOCAL_VERSION 0x1001u
#define DTV_BT_HCI_READ_BUFFER_SIZE 0x1005u
#define DTV_BT_HCI_READ_BD_ADDR 0x1009u
#define DTV_BT_HCI_LE_READ_LOCAL_FEATURES 0x2003u
#define DTV_BT_HCI_VSC_WRITE_BD_ADDR 0xfc01u	/* takes the address least significant byte first */
#define DTV_BT_HCI_VSC_UPDATE_BAUD_RATE 0xfc18u /* six bytes: 0, 0, then the rate little-endian */
#define DTV_BT_HCI_VSC_WRITE_SCO_ROUTE                                                             \
	0xfc1cu /* five bytes, the first 0 for the PCM pins and 1 for HCI */
#define DTV_BT_HCI_VSC_READ_SCO_ROUTE 0xfc1du
#define DTV_BT_HCI_VSC_DOWNLOAD_MINIDRIVER 0xfc2eu
#define DTV_BT_HCI_VSC_WRITE_RAM 0xfc4cu    /* a record of the firmware: bytes to an address */
#define DTV_BT_HCI_VSC_LAUNCH_RAM 0xfc4eu   /* the last record of the firmware */
#define DTV_BT_HCI_VSC_READ_CHIP_ID 0xfc79u /* BlueTool's probe of the chip */
#define DTV_BT_HCI_STATUS_DISALLOWED 0x0cu  /* Core Vol 1 Part F: Command Disallowed */
#define DTV_BT_HCI_EVENT_COMPLETE 0x0eu
#define DTV_BT_HCI_EVENT_STATUS 0x0fu
#define DTV_BT_HCI_EVENT_HARDWARE_ERROR 0x10u
#define DTV_BT_HCI_EVENT_LE_META 0x3eu

/* ---- LE Create Connection Cancel and the two events around it (Core Vol 4 Part E §7.7.65 and
 * §7.8.13): the chip's answer to a cancel macOS never sent is kept from it (dtv_bt.c
 * cancel_answer_locked). */
#define DTV_BT_HCI_LE_CREATE_CONNECTION_CANCEL 0x200eu
#define DTV_BT_HCI_LE_CONNECTION_COMPLETE 0x01u /* subevents of the LE meta event */
#define DTV_BT_HCI_LE_ENHANCED_CONNECTION_COMPLETE 0x0au
/* How a cancelled attempt ends (Core Vol 1 Part F §2.2: Unknown Connection Identifier). */
#define DTV_BT_HCI_STATUS_UNKNOWN_CONNECTION 0x02u

#define DTV_BT_CHIP_FOR_BLUETOOL                                                                   \
	0x5cu /* M/bluetooth_cyw43455.cpp: what BlueTool takes as "nothing to update" */

/* ---- The H4 packet types (Core Vol 4 Part A §3) ---------------------------------------------- */
#define DTV_BT_H4_COMMAND 1u
#define DTV_BT_H4_ACL 2u
#define DTV_BT_H4_SCO 3u
#define DTV_BT_H4_EVENT 4u
#define DTV_BT_H4_ISO 5u

/* ---- Bounds of the waits --------------------------------------------------------------------
 * The delays the board needs come from M/ (tested there); the total bounds are of ours. */
#define DTV_BT_CMD_US 350000u  /* one HCI command at the speed of the link */
#define DTV_BT_BYTE_US 200000u /* one byte out or in during the bring-up */
/* How long the transmitter has to finish what it holds before the baud changes. */
#define DTV_BT_IDLE_US 50000u
#define DTV_BT_RESET_TRIES 6u /* M/hci_reset_retry */
/* A second try covers a chip that missed the first reset (M/start_chip). */
#define DTV_BT_START_TRIES 2u
#define DTV_BT_DOWNLOAD_CMD_US 1000000u /* one record of the firmware */
#define DTV_BT_DOWNLOAD_US 20000000u	/* the whole load */
#define DTV_BT_STEP_US 10u		/* between two polls of a register */
#define DTV_BT_RX_FIRST_US 2000u	/* M/uarta_rx_byte_poll: this long a receive poll spins */
#define DTV_BT_SCO_HOLD_US 300000u	/* M/: the held answer of a reset waits that long */
/* The end of a packet that the client left on the wire: the core's ring is 3.4 ms at 3 Mbaud. */
#define DTV_BT_FINISH_US 20000u
/* What the chip still had to send when the port was closed: it does not pause inside a packet, so
 * 2 ms without a byte (six hundred of them at 3 Mbaud) is the end of one; 100 ms in all, 30,000
 * bytes. */
#define DTV_BT_SILENT_US 2000u
#define DTV_BT_DRAIN_US 100000u

/* ---- Buffers and rings: the caller owns the struct that holds them --------------------------- */
#define DTV_BT_RX_RING 16384u /* 54 ms at 3 Mbaud (M/bt_uart.hpp ByteRing) */
#define DTV_BT_TX_RING 1024u
#define DTV_BT_OWN_RING                                                                            \
	4096u /* the driver's own answers: one to each command of a full transmit ring */
#define DTV_BT_GUARD_LINES 8u	/* refusals that get a line in the log */
#define DTV_BT_OWN_ANSWER 15u	/* the longest of them */
#define DTV_BT_PACKET_MAX 258u	/* an event: its type, its code and 255 bytes */
#define DTV_BT_LONG_PACKET 512u /* a longer packet wakes the reader before its end */
#define DTV_BT_PORT_CHUNK                                                                          \
	256u /* what one pass moves between the rings of the UART and the caller's */

/* ---- The firmware: a .hcd, records of an opcode (2 bytes), a length (1) and its parameters
 * ------- */
#define DTV_BT_HCD_MAX                                                                             \
	(256u * 1024u) /* M/radio_boot_data.hpp: the one of Raspberry Pi OS is 63,806 bytes */
#define DTV_BT_HCD_RECORDS_MAX 8192u
#define DTV_BT_BLOB_NAME "cyw43455-bt"

/* ---- What the caller supplies ------------------------------------------------------------------
 */

struct dtv_bt;

/*
 * The locks the core takes, and when:
 *   - shared_lock, around each read-modify-write of a word of the GPIO controller or of the pin
 *     controller.  The Wi-Fi driver changes other bits of the same words (WL_ON, gpio30..35) on a
 *     thread of its own, so one update made without the lock can undo the other's: a mutex, never
 *     taken from an interrupt nor with hw_lock held.  NULL when no other driver is there (a test).
 *   - hw_lock, around the UART's registers, the two rings, the parsers of the stream and what
 *     counts them: a spin lock.  The core takes it through the ops on the caller's thread, which
 *     takes it with interrupts disabled (IOSimpleLockLockDisableInterrupt); the interrupt handler
 *     takes it bare around dtv_bt_interrupt_locked() (it runs with interrupts off), which is why
 *     that one does not go through the ops.  Never held across a sleep, a log line or the
 *     caller's other lock.  NULL in a test with one thread.
 */
struct dtv_bt_ops {
	/* Device memory at the CPU physical address phys, size bytes; NULL when it cannot be
	 * mapped. */
	volatile void *(*map)(void *ctx, uint64_t phys, uint32_t size);
	uint32_t (*rd32)(void *ctx, volatile void *window, uint32_t off);
	void (*wr32)(void *ctx, volatile void *window, uint32_t off, uint32_t val);
	void (*shared_lock)(void *ctx);
	void (*shared_unlock)(void *ctx);
	void (*hw_lock)(void *ctx);
	void (*hw_unlock)(void *ctx);
	/*
	 * The UART's interrupt, GIC SPI 276, level-triggered.  irq_arm enables it (the caller's
	 * handler calls dtv_bt_interrupt_locked) and answers 0 or an errno; the kernel masks the
	 * line before the handler runs and keeps it masked until irq_unmask, which the core asks
	 * for from a thread once the UART is quiet again.  NULL, or a failure: the caller's thread
	 * polls (dtv_bt_wait_us).
	 */
	int (*irq_arm)(void *ctx);
	void (*irq_unmask)(void *ctx);
	/*
	 * A blob of the payload, as dtv_platform_blob gives it: the bytes stay where they are for
	 * good.  0, or an errno; ENOENT and any other failure mean "none" and the driver stops
	 * cleanly.
	 */
	int (*blob)(void *ctx, const char *name, const uint8_t **bytes, uint32_t *size);
	/* The board's facts from the VideoCore firmware: 0, or an errno when unknown. */
	int (*board_revision)(void *ctx, uint32_t *revision);
	int (*board_mac)(void *ctx, uint8_t mac[6]);
	void (*sleep_us)(void *ctx, uint32_t us); /* sleeps; the thread is not bound */
	uint64_t (*now_us)(void *ctx);
	/*
	 * A line to log: the format, already behind the core's "dtv bt: " prefix, and the list; the
	 * caller formats it with its formatter (IOLogv, the fake's) in one call.  NULL: nothing is
	 * logged.
	 */
	void (*log)(void *ctx, const char *fmt, va_list ap);
};

/* What the core counted, for properties and one line at stop.  No address, no name, no key. */
struct dtv_bt_stats {
	/* the UART */
	uint32_t interrupts;  /* interrupts taken of the line */
	uint32_t passes;      /* passes of the thread that moved a byte */
	uint32_t late;	      /* of those passes, the ones a wake should have spared */
	uint64_t rx_bytes;    /* bytes received from the chip */
	uint64_t tx_bytes;    /* bytes sent to it */
	uint32_t overruns;    /* a byte was lost: the stream was resynchronised from there */
	uint32_t line_errors; /* framing, parity or break */
	uint32_t rx_paused;   /* times the receive ring filled and flow control held the chip off */
	uint32_t stalls;      /* times the transmitter had to wait for the chip's CTS */
	/* the H4 stream */
	uint32_t packets;  /* received whole, or as whole as the stream allowed */
	uint32_t bad_type; /* bytes that could not start a packet: dropped */
	/* the HCI events */
	uint32_t chip_queries;	  /* BlueTool's 0xfc79, answered with the chip number it takes */
	uint32_t refused;	  /* commands the controller turned down (status not 0) */
	uint32_t hardware_errors; /* its Hardware Error events */
	uint32_t sco_rewrites;	  /* the voice route written behind a reset of macOS's */
	uint32_t sco_failures;	  /* of those, unanswered or refused */
	uint8_t last_hardware_error;
	/* the guard: what never reached the chip */
	uint32_t updater_answers; /* commands of BlueTool's answered here */
	uint32_t guarded;	  /* commands that load or start code, refused here */
	uint16_t last_guarded;	  /* the opcode of the last one refused */
	/* the port opened and closed in the middle of a packet */
	uint32_t rx_stale;    /* bytes the chip had left to send to a client that was gone */
	uint32_t tx_finished; /* bytes sent after a close, to end the packet the chip had begun */
	/* LE Create Connection Cancel: the chip's reply to a cancel the client did not send, and
	 * the failed connection after it, are kept from the client (cancel_answer_locked) */
	uint32_t le_cancels;	  /* the cancels the client sent to the chip */
	uint32_t unasked_answers; /* of those replies and connections, the ones kept */
};

/* What the bring-up read of the firmware, for properties (M/upload_cyw43455_firmware). */
struct dtv_bt_version {
	uint8_t hci_version, lmp_version;
	uint16_t hci_revision, manufacturer, lmp_subversion;
	uint32_t le_features;
	uint32_t hcd_bytes, hcd_records;
	uint8_t sco_route; /* 1: a headset's voice goes over HCI */
};

struct dtv_bt;

/*
 * The framing of an H4 stream, followed byte by byte (Core Vol 4 Part A §3): at a boundary
 * (type 0), or inside a packet, its header seen (`at`) and its payload counted down (`left`).
 */
struct dtv_bt_h4 {
	uint8_t type;  /* 0 at a boundary; else the type of the packet being received */
	uint8_t at;    /* the header bytes seen after the type */
	uint8_t low;   /* the first byte of a two-byte length */
	uint32_t left; /* the payload bytes still to come */
};

/* The whole state; the caller allocates it and zeroes it before dtv_bt_init(). */
struct dtv_bt {
	const struct dtv_bt_ops *ops;
	void *ctx;
	volatile void *uart;
	volatile void *pinctrl;
	volatile void *gpio;
	bool stepping_d0; /* the D0 pin tables; the bench's board is a D0 */
	/* what was saved of the board's registers, to restore at stop */
	uint32_t saved_mux, saved_pull;
	uint32_t saved_gpio_oden, saved_gpio_data, saved_gpio_dir;
	bool pins_configured;
	bool bt_on_saved; /* BT_ON's three bits were read */
	bool bt_on;	  /* BT_ON is high */
	bool started;	  /* the bring-up succeeded once: the port exists */
	bool loaded;	  /* the firmware runs and the link is at 3 Mbaud: what an open assumes */
	uint8_t run; /* DTV_BT_IDLE, DTV_BT_PREPARING or DTV_BT_RUNNING: who may touch the UART */
	bool interrupts;       /* the line carries the work; false: the caller's thread polls */
	bool line_masked;      /* the handler ran and the line waits for the thread's unmask */
	bool poll_to_announce; /* the change to polling is to be logged by the thread */
	uint32_t fifo;	       /* the transmit FIFO's depth, measured in the loopback */
	volatile uint32_t
	    aborted;		/* set by dtv_bt_abort(): the preparation ends at its next wait */
	uint8_t last_status;	/* the status byte of the last command the chip refused */
	uint8_t address[6];	/* the chip's, most significant byte first */
	uint8_t address_source; /* DTV_BT_ADDRESS_BOARD or DTV_BT_ADDRESS_LOCAL */
	struct dtv_bt_version version;
	/* ---- under ops->hw_lock: the UART's registers and all that follows ---- */
	uint8_t rx[DTV_BT_RX_RING]; /* what the FIFO gave, in the order it gave it */
	uint32_t rx_head, rx_tail;  /* head: the next to take; tail: the next to put */
	uint8_t tx[DTV_BT_TX_RING]; /* what the FIFO will take */
	uint32_t tx_head, tx_tail;
	uint64_t rx_given;  /* bytes ever put into the receive ring: a position in the stream */
	uint64_t rx_break;  /* the position an overrun was found at: 0, or one past such a byte */
	uint64_t stream_at; /* the position in the stream of the next byte the parser takes */
	uint64_t tx_progress_us; /* when the transmit FIFO was last filled */
	uint64_t
	    tx_stall_us;   /* when the transmitter's wait for CTS began: 0 when it does not wait */
	uint32_t ier;	   /* the interrupt enable as last written */
	bool rx_paused;	   /* the receive ring is full: flow control holds the chip */
	bool packet_ready; /* a packet ended since the thread last emptied the ring */
	struct dtv_bt_h4 edge;	  /* the interrupt's follower of the stream, for packet_ready */
	struct dtv_bt_h4 wire;	  /* what the chip was sent, as it left: is it inside a packet? */
	uint32_t idle_interrupts; /* in a row, without work */
	/* the caller's parser of the stream: data packets as they come, each event held whole */
	struct dtv_bt_h4 h4;
	uint8_t event[DTV_BT_PACKET_MAX];
	uint32_t event_used;
	/* the caller's commands, followed to know when its stream is between two packets */
	uint8_t sent_header, sent_remaining, sent_first;
	bool sent_fresh;
	uint16_t sent_opcode;
	struct dtv_bt_h4 sent_h4;
	/* LE Create Connection Cancel: the cancels of the client's not yet answered, and the
	 * failed connection that may follow a reply kept from it (cancel_answer_locked) */
	uint32_t open_cancels;
	bool completion_due;
	/*
	 * The guard (command_whole_locked): the head of a command waits here until its opcode is
	 * known, and goes on to the ring or is dropped with its parameters; what the driver answers
	 * itself waits in own[] for a boundary of the stream.
	 */
	bool updater;	      /* the client is BlueTool: nothing of it reaches the chip */
	bool sent_drop;	      /* the parameters under way are of a command that was not sent */
	uint8_t sent_head[4]; /* type, opcode, length */
	uint32_t sent_head_used;
	uint8_t own[DTV_BT_OWN_RING];
	uint32_t own_used;
	uint16_t guard_to_announce; /* the opcode of a refusal the thread has to log */
	/* the voice route behind a reset of macOS's (M/bt_hci.hpp ScoRoute) */
	bool sco_keep;	     /* a reset drops the route: it is written again behind each */
	bool sco_host_wrote; /* macOS wrote the route itself since the port opened */
	bool sco_reset_sent; /* macOS sent an HCI_Reset: its answer may be held */
	bool sco_waiting;    /* the route command is out: its answer is kept from macOS */
	uint8_t sco_held[DTV_BT_PACKET_MAX]; /* the answer of the reset, until the route's came */
	uint32_t sco_held_bytes;
	uint64_t sco_deadline_us;
	uint8_t sco_route[5];
	uint64_t last_io_us; /* when a byte last moved: the thread's wait grows from it */
	struct dtv_bt_stats stats;
};

enum {
	DTV_BT_IDLE = 0,      /* the link does not run: the UART's interrupts are off */
	DTV_BT_PREPARING = 1, /* one thread owns the UART for polled commands */
	DTV_BT_RUNNING = 2,   /* the FIFOs and the rings move */
};

enum {
	DTV_BT_ADDRESS_NONE = 0,
	DTV_BT_ADDRESS_BOARD = 1, /* the Ethernet port's, as the Wi-Fi's is derived (DtvWiFi.cpp) */
	DTV_BT_ADDRESS_LOCAL = 2, /* a locally administered one of ours */
};

/* ---- The API ----------------------------------------------------------------------------------
 *
 * One thread of the caller's -- the driver's own -- calls everything here but dtv_bt_abort() and
 * the handler's dtv_bt_interrupt_locked(): the waits of a port's client are the caller's, made on
 * its own clock, and it asks this thread for dtv_bt_open() and dtv_bt_close().
 */

/* Keeps ops and ctx.  The caller has zeroed *b.  Returns 0, or EINVAL when an argument is missing.
 */
int dtv_bt_init(struct dtv_bt *b, const struct dtv_bt_ops *ops, void *ctx);

/*
 * The bring-up on the caller's thread: the pins, BT_ON's power cycle, the UART, the firmware of the
 * blob DTV_BT_BLOB_NAME loaded, the address written, the link at 3 Mbaud, the FIFO measured, the
 * voice routed; every step logged.  The interrupt is armed last: when it fails, or when irq_arm
 * is NULL, the caller's thread polls.  Returns 0; ENODATA when the payload carries no firmware
 * (logged in one line); ENODEV, ETIMEDOUT, EIO or EBUSY.  After a failure everything is put back
 * and BT_ON is low, whatever the step that failed.
 */
int dtv_bt_start(struct dtv_bt *b);

/*
 * Before a client is given the port, on its thread: the rings and the two parsers are dropped, what
 * the chip still had to send to the last client is read away, and the chip is answered an HCI_Reset
 * at the speed of the link, so that a packet the last client left half sent cannot be taken for the
 * head of the next command; when the chip does not answer, the firmware is loaded again.  Bounded:
 * open() fails instead of hanging.  Returns 0, EINTR when dtv_bt_abort() was called meanwhile (the
 * port was closed), or the error of the step that failed.
 */
int dtv_bt_open(struct dtv_bt *b);

/*
 * Who the next client is, before its dtv_bt_open(): true for BlueTool, the updater that macOS's
 * bluetoothd runs at each start.  On a Mac it writes the flash of the chip; it took the board's for
 * one with an old firmware, loaded its mini-driver and asked for sectors to be erased (m27-hw-236).
 * Its three questions are answered here with what makes it end with "Firmware update not needed",
 * and all else it sends is refused: nothing of it reaches the chip.  Whoever the client is, the
 * commands that load or start code (0xfc2e, 0xfc4c, 0xfc4e) are refused the same way: the driver
 * alone loads the firmware, by its own path.
 */
void dtv_bt_client(struct dtv_bt *b, bool updater);

/*
 * Ends dtv_bt_open() from another thread (the client that was opening is gone): the open answers
 * EINTR at its next wait.  The only function of the link called from a thread other than the
 * caller's one; it sets a flag and nothing else.
 */
void dtv_bt_abort(struct dtv_bt *b);

/*
 * After a client: the packet the chip has seen the start of is finished, if the ring has its end
 * (at most DTV_BT_FINISH_US), the rings and the parsers are dropped, and the UART waits.
 * Idempotent.
 */
void dtv_bt_close(struct dtv_bt *b);

/*
 * The interrupt handler's whole work, with ops->hw_lock held by the caller: the line's state
 * acknowledged, the FIFOs moved into and out of the rings and the interrupt enable set for what
 * is left -- registers, rings and parsers only, no allocation, no log, no other lock.  The
 * caller's handler takes the spin lock bare (it runs with interrupts off).  The kernel masked
 * the line before the handler ran: the line is given back from here when the UART is quiet again
 * (irq_unmask may be called from a hard interrupt, DtvPlatform.h), and left masked otherwise,
 * for dtv_bt_service() on the caller's thread.  Answers whether that thread should be woken:
 * because the line was left masked for it, or because there is something to take.
 */
bool dtv_bt_interrupt_locked(struct dtv_bt *b);

/*
 * One pass of the caller's thread: what the FIFOs allow moved, the line unmasked when the handler
 * masked it, the clock of the waits set to now while the link is busy (a byte moved, whoever
 * moved it), and -- when `timed_out` (the thread's wait ended by its clock and not by a wake) --
 * the work the thread's own pump found counted; after DTV_BT_LATE_MAX such passes with more of
 * them than interrupts taken, the line is left alone and the thread polls (logged once).
 * Answers whether a byte moved.  In polling, and after any wake, the thread calls it again.
 */
bool dtv_bt_service(struct dtv_bt *b, bool timed_out);

/* How long the caller's thread may wait before its next pass, in microseconds: the bound of every
 * wait of the link.  It shrinks while bytes move and when the thread polls. */
uint32_t dtv_bt_wait_us(const struct dtv_bt *b);

/* Room in the transmit ring, in bytes. */
uint32_t dtv_bt_tx_room(struct dtv_bt *b);

/*
 * Queues n bytes for the chip, from the caller's thread alone; answers how many were taken: as
 * many as the ring has room for.  The commands are followed as they pass, for the voice route.
 */
uint32_t dtv_bt_put_tx(struct dtv_bt *b, const uint8_t *bytes, uint32_t n);

/*
 * Moves what the chip sent into out, at most max bytes, and answers how many: the stream's packets
 * as they came, with each event looked at whole (the chip number rewritten for BlueTool, the
 * counts kept).  `max` is what the caller can take; give it room for two events and a chunk
 * (2 * DTV_BT_PACKET_MAX + DTV_BT_PORT_CHUNK) or the answer is 0 while an event waits.
 */
uint32_t dtv_bt_take_rx(struct dtv_bt *b, uint8_t *out, uint32_t max);

/*
 * The rings between the caller and its client, which the client flushes and closes at any byte: the
 * other end does not know of it and goes on with its packet (P/9339450).
 *
 * dtv_bt_follow() steps a follower over one byte of a stream, of either side, and answers whether
 * the next byte starts a packet.  dtv_bt_rest() answers how many of the n bytes at `head` in a ring
 * of `size` bytes (a power of two) end the packet that the follower is inside: 0 between two
 * packets, n when they do not end it.
 */
bool dtv_bt_follow(struct dtv_bt_h4 *h, uint8_t byte);
uint32_t dtv_bt_rest(const struct dtv_bt_h4 *h, const uint8_t *ring, uint32_t size, uint32_t head,
		     uint32_t n);

/* Whether the transmitter has held a byte for CTS longer than DTV_BT_SCO_HOLD_US: the shell says
 * it once, and a write that finds the ring full is cut short after its own bound. */
bool dtv_bt_tx_stalled(struct dtv_bt *b);

/*
 * The UART off, the rings dropped, the pins as they were and BT_ON low, which holds the Bluetooth
 * half in reset and leaves WL_ON alone.  It tries every step whatever the previous one answered,
 * is idempotent, and answers 0 or the first error.
 */
int dtv_bt_stop(struct dtv_bt *b);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_BT_H */
