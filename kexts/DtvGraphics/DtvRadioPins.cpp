/*
 * DtvRadioPins: the lock of the GPIO and pin-controller words the Wi-Fi and Bluetooth drivers
 * share.  See DtvRadioPins.h.
 *
 * SPDX-License-Identifier: MIT
 */
#include "DtvRadioPins.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>

extern "C" {

static IOLock *gRadioPinsLock = nullptr;

int dtv_radio_pins_boot(void)
{
	if (gRadioPinsLock == nullptr) {
		gRadioPinsLock = IOLockAlloc();
		if (gRadioPinsLock == nullptr) {
			IOLog("dtv radio pins: no lock for the GPIO words the Wi-Fi and Bluetooth "
			      "drivers share: Bluetooth stays off\n");
			return ENOMEM;
		}
	}
	return 0;
}

bool dtv_radio_pins_ready(void)
{
	return gRadioPinsLock != nullptr;
}

void dtv_radio_pins_lock(void)
{
	if (gRadioPinsLock != nullptr) {
		IOLockLock(gRadioPinsLock);
	}
}

void dtv_radio_pins_unlock(void)
{
	if (gRadioPinsLock != nullptr) {
		IOLockUnlock(gRadioPinsLock);
	}
}

} /* extern "C" */
