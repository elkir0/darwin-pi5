/*
 * DtvRadioPins: the one lock of the words of the GPIO controller and of the pin controller of
 * BCM2712 (0x10_7d508500 and 0x10_7d504100) that the two radio drivers change.
 *
 * WL_ON (gpio 28) and BT_ON (gpio 29) are two bits of the same three GPIO words; gpio30..35 (the
 * SDIO2 lines of the Wi-Fi chip) and gpio24..27 (the UART lines of its Bluetooth half) are two
 * fields of the pin controller's; and each driver writes its own on a thread of its own.  A
 * read-modify-write made without the lock can put back a word read before the other's change: a
 * Wi-Fi restarted while Bluetooth is brought up would switch its half of the chip off, or the
 * other way round.  The two cores take it around each such write through their ops
 * (struct dtv_cyw43455_ops and struct dtv_bt_ops, shared_lock): a mutex, never from an interrupt.
 * The power button (dtv_pwrbtn.c) reads the GPIO words and writes none.
 *
 * The lock is made once, when the kernel starts the kext (kmod_info.c), before any driver's
 * thread exists, and is never freed.  Without it (no memory at that moment) the Wi-Fi driver goes
 * on alone, as it did before, and the Bluetooth driver refuses to start: two drivers without a
 * lock are worse than one.
 *
 * After Project Malum's malum-kext/radio_pins.cpp and radio_pins.hpp (commit 08416d8, MIT): the
 * same lock, for the same two blocks, between its Wi-Fi, Bluetooth and power-button drivers.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_RADIO_PINS_H
#define DTV_RADIO_PINS_H

#include <stdbool.h>
#include <sys/errno.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* Makes the lock if it is not there yet: the kext's start routine calls it, once.  0, or ENOMEM. */
int dtv_radio_pins_boot(void);

/* Whether the lock is there: a driver that shares the blocks refuses to start without it. */
bool dtv_radio_pins_ready(void);

void dtv_radio_pins_lock(void);
void dtv_radio_pins_unlock(void);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_RADIO_PINS_H */
