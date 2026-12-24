/*
 * DtvSerialOps: the constants of the serial family's stream protocol, which DtvBluetooth speaks
 * as a subclass of Apple's IORS232SerialStreamSync (com.apple.iokit.IOSerialFamily).
 *
 * IOSerialBSDClient, the family's class that gives a stream its /dev/cu.NAME and /dev/tty.NAME
 * (from the stream's IOTTYBaseName and IOTTYSuffix), reads and writes the port through the
 * stream's twelve virtual functions at slots 272 to 283 of the vtable the generated header
 * names (build/kexts/gen/IORS232SerialStreamSync.h): acquirePort, releasePort, setState, getState,
 * watchState, nextEvent, executeEvent, requestEvent, enqueueEvent, dequeueEvent, enqueueData and
 * dequeueData.  Their events and states are numbers the family defines.
 *
 * The family's headers are not among the kernel's exported ones and the family's source is not in
 * xnu-12377's tree, so the numbers are restated here from IOKit/serial/IOSerialTypes.h of XNU's
 * open source (APSL-2.0): interface constants, no code.  They are the ones Project Malum's
 * malum-kext/serial_stream.hpp lists (commit 8bb9bed, MIT), whose driver speaks them to the same
 * macOS's IOSerialBSDClient.  An event is a type in its two low bits (void 0, a byte 1, a long 3)
 * under a number (pd_op).
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_SERIAL_OPS_H
#define DTV_SERIAL_OPS_H

#include <stdint.h>

/* clang-format off */
#define DTV_SERIAL_PD_OP(n) (((uint32_t)(n)) << 2)

/* ---- The events ------------------------------------------------------------------------------ */
#define DTV_SERIAL_E_EOQ (0u | DTV_SERIAL_PD_OP(0))	  /* end of the queue: no byte waits */
#define DTV_SERIAL_E_ACTIVE (1u | DTV_SERIAL_PD_OP(1))	  /* 1: the port is opened */
#define DTV_SERIAL_E_TXQ_SIZE (3u | DTV_SERIAL_PD_OP(2))	  /* the transmit queue's size */
#define DTV_SERIAL_E_RXQ_SIZE (3u | DTV_SERIAL_PD_OP(3))
#define DTV_SERIAL_E_TXQ_LOW_WATER (3u | DTV_SERIAL_PD_OP(4))
#define DTV_SERIAL_E_RXQ_LOW_WATER (3u | DTV_SERIAL_PD_OP(5))
#define DTV_SERIAL_E_TXQ_HIGH_WATER (3u | DTV_SERIAL_PD_OP(6))
#define DTV_SERIAL_E_RXQ_HIGH_WATER (3u | DTV_SERIAL_PD_OP(7))
#define DTV_SERIAL_E_TXQ_AVAILABLE (3u | DTV_SERIAL_PD_OP(8))
#define DTV_SERIAL_E_RXQ_AVAILABLE (3u | DTV_SERIAL_PD_OP(9))
#define DTV_SERIAL_E_TXQ_FLUSH (0u | DTV_SERIAL_PD_OP(10))
#define DTV_SERIAL_E_RXQ_FLUSH (3u | DTV_SERIAL_PD_OP(11))
#define DTV_SERIAL_E_DATA_RATE (3u | DTV_SERIAL_PD_OP(12))  /* bits a second, shifted left once */
#define DTV_SERIAL_E_RX_DATA_RATE (3u | DTV_SERIAL_PD_OP(13))
#define DTV_SERIAL_E_DATA_SIZE (3u | DTV_SERIAL_PD_OP(14))  /* the bits of a character, in half-bits */
#define DTV_SERIAL_E_RX_DATA_SIZE (3u | DTV_SERIAL_PD_OP(15))
#define DTV_SERIAL_E_DATA_INTEGRITY (3u | DTV_SERIAL_PD_OP(16)) /* the parity */
#define DTV_SERIAL_E_RX_DATA_INTEGRITY (3u | DTV_SERIAL_PD_OP(17))
#define DTV_SERIAL_E_DELAY (3u | DTV_SERIAL_PD_OP(18))
#define DTV_SERIAL_E_DATA_LATENCY (3u | DTV_SERIAL_PD_OP(19))
#define DTV_SERIAL_E_FLOW_CONTROL (3u | DTV_SERIAL_PD_OP(20))
#define DTV_SERIAL_E_VALID_DATA_BYTE (1u | DTV_SERIAL_PD_OP(21)) /* one byte, in the data */
#define DTV_SERIAL_E_EXT_CLOCK_MODE (3u | DTV_SERIAL_PD_OP(28))
#define DTV_SERIAL_RS232_E_MIN_LATENCY (1u | DTV_SERIAL_PD_OP(57))
#define DTV_SERIAL_RS232_E_XOFF_BYTE (1u | DTV_SERIAL_PD_OP(58))
#define DTV_SERIAL_RS232_E_XON_BYTE (1u | DTV_SERIAL_PD_OP(59))
#define DTV_SERIAL_RS232_E_STOP_BITS (3u | DTV_SERIAL_PD_OP(60)) /* in half-bits */
#define DTV_SERIAL_RS232_E_RX_STOP_BITS (3u | DTV_SERIAL_PD_OP(61))
#define DTV_SERIAL_RS232_E_LINE_BREAK (1u | DTV_SERIAL_PD_OP(62))

/* ---- The state (getState, setState, watchState) ------------------------------------------------ */
#define DTV_SERIAL_S_ACQUIRED 0x80000000u
#define DTV_SERIAL_S_ACTIVE 0x40000000u
#define DTV_SERIAL_S_TX_ENABLE 0x20000000u
#define DTV_SERIAL_S_TX_BUSY 0x10000000u
#define DTV_SERIAL_S_TX_EVENT 0x08000000u
#define DTV_SERIAL_S_TXQ_EMPTY 0x04000000u
#define DTV_SERIAL_S_TXQ_LOW_WATER 0x02000000u
#define DTV_SERIAL_S_TXQ_HIGH_WATER 0x01000000u
#define DTV_SERIAL_S_TXQ_FULL 0x00800000u
#define DTV_SERIAL_S_RX_ENABLE 0x00400000u
#define DTV_SERIAL_S_RX_EVENT 0x00100000u
#define DTV_SERIAL_S_RXQ_EMPTY 0x00080000u
#define DTV_SERIAL_S_RXQ_LOW_WATER 0x00040000u
#define DTV_SERIAL_S_RXQ_HIGH_WATER 0x00020000u
#define DTV_SERIAL_S_RXQ_FULL 0x00010000u
#define DTV_SERIAL_RS232_S_DTR 0x00000002u
#define DTV_SERIAL_RS232_S_RTS 0x00000004u
#define DTV_SERIAL_RS232_S_CTS 0x00000020u
#define DTV_SERIAL_RS232_S_CAR 0x00000040u
#define DTV_SERIAL_RS232_S_DSR 0x00000100u
/* clang-format on */

/* What a client may change of the state (M/bt_set_state): the enables, the event flags, DTR and
 * RTS. */
#define DTV_SERIAL_S_WRITABLE                                                                      \
	(DTV_SERIAL_S_TX_ENABLE | DTV_SERIAL_S_RX_ENABLE | DTV_SERIAL_S_TX_EVENT |                 \
	 DTV_SERIAL_S_RX_EVENT | DTV_SERIAL_RS232_S_DTR | DTV_SERIAL_RS232_S_RTS)

/* The state of a port nobody holds, as the family's own drivers leave it: the queues empty, the
 * lines of a null modem as made. */
#define DTV_SERIAL_S_INITIAL                                                                       \
	(DTV_SERIAL_S_TXQ_EMPTY | DTV_SERIAL_S_TXQ_LOW_WATER | DTV_SERIAL_S_RXQ_EMPTY |            \
	 DTV_SERIAL_RS232_S_DTR | DTV_SERIAL_RS232_S_RTS | DTV_SERIAL_RS232_S_CTS |                \
	 DTV_SERIAL_RS232_S_CAR | DTV_SERIAL_RS232_S_DSR)

#endif /* DTV_SERIAL_OPS_H */
