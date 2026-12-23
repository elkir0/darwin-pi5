/*
 * DtvHardwareReset: the hardware watchdog of BCM2712 (pm@7d200000 at physical 0x107d200000), the
 * shell of the core dtv_wdog.c (modelled on DtvFan.cpp; hardware details after Pectin,
 * platform/bcm2712/vc_mailbox.cpp, commit b831063, MIT).
 *
 * Off by default: without dtvwatchdog=N (or with dtvwatchdog=0) start() logs nothing, touches
 * nothing and returns false.  With dtvwatchdog=N (5 to 15 seconds) it maps the PM register
 * window solely through dtv_platform_map (DtvPlatform.h; on a machine that is not the Pi 5
 * dtv_platform_map returns NULL and this driver gives up quietly), refuses to arm if RSTC
 * already shows an armed watchdog of somebody else, arms the 20-bit counter, and feeds it
 * every N/3 seconds from a thread call.
 *
 * Disarmed cleanly on systemWillShutdown() (so a slow shutdown is not cut) and stop().
 *
 * Kernel panics: NO panic hook is registered.  By default dtvwatchdog is absent so the board
 * stays on its panic screen for the author to read.  When dtvwatchdog=N is enabled, a panic,
 * a frozen kernel or a dead scheduler stops the feeding thread call, so the hardware counter
 * counts down and resets the board by itself after N seconds.
 *
 * Apple's IOService is the only parent: this class has no Apple parent to declare.  The log
 * strings keep at least one constant in __TEXT: ld -kext -segaddr asserts when __TEXT is empty
 * (ADR 0020).
 *
 * SPDX-License-Identifier: MIT
 */
#include "DtvPlatform.h"
#include "dtv_wdog.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>

class DtvHardwareReset : public IOService
{
	OSDeclareDefaultStructors(DtvHardwareReset);

	IOLock *fLock = nullptr;
	thread_call_t fTick = nullptr;
	volatile bool fStopping = false;
	volatile void *fRegs = nullptr; /* BCM2712 PM at 0x107d200000, mapped once */
	struct dtv_wdog_state fWdog = {};
	uint32_t fTimeoutSec = 0u;
	bool fClamped = false;
	bool fBroughtUp = false;

	static void tickTrampoline(thread_call_param_t param0, thread_call_param_t param1);
	static uint32_t rd32(void *ctx, uint32_t off);
	static void wr32(void *ctx, uint32_t off, uint32_t val);
	static uint32_t nowMs(void *ctx);
	static void logCore(void *ctx, const char *fmt, ...);
	void bringUpLocked();
	void tick();
	void disarmLocked();

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	void systemWillShutdown(IOOptionBits specifier) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(DtvHardwareReset, IOService);

/* --- The ops the core sees ------------------------------------------------------------------ */

uint32_t DtvHardwareReset::rd32(void *ctx, uint32_t off)
{
	DtvHardwareReset *self = static_cast<DtvHardwareReset *>(ctx);

	if (self->fRegs == nullptr || off >= DTV_WDOG_PM_SIZE) {
		return 0xffffffffu;
	}
	return *(static_cast<volatile uint32_t *>(self->fRegs) + off / 4u);
}

void DtvHardwareReset::wr32(void *ctx, uint32_t off, uint32_t val)
{
	DtvHardwareReset *self = static_cast<DtvHardwareReset *>(ctx);

	if (self->fRegs == nullptr || off >= DTV_WDOG_PM_SIZE) {
		return;
	}
	/* Order WDOG before RSTC when arming and ensure each feed reaches the PM block. */
	__asm__ volatile("dmb oshst" ::: "memory");
	*(static_cast<volatile uint32_t *>(self->fRegs) + off / 4u) = val;
	__asm__ volatile("dmb oshst" ::: "memory");
}

uint32_t DtvHardwareReset::nowMs(void *ctx)
{
	uint64_t ns = 0;

	(void)ctx;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return (uint32_t)(ns / 1000000ull);
}

/* The core's lines, each already beginning with "dtv wdog: ". */
void DtvHardwareReset::logCore(void *ctx, const char *fmt, ...)
{
	va_list ap;
	char line[256];

	(void)ctx;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	IOLog("%s", line);
}

/* --- The thread call ------------------------------------------------------------------------ */

void DtvHardwareReset::tickTrampoline(thread_call_param_t param0, thread_call_param_t param1)
{
	(void)param1;
	static_cast<DtvHardwareReset *>(param0)->tick();
}

void DtvHardwareReset::bringUpLocked()
{
	static const struct dtv_wdog_ops kOps = {rd32, wr32, nowMs, logCore};
	int rc;

	fBroughtUp = true;
	if (fStopping || fTimeoutSec == 0u) {
		return;
	}
	/* Mapping by dtv_platform_map only: returns NULL on non-Pi machines -> give up quietly. */
	fRegs = dtv_platform_map(DTV_WDOG_PM_PHYS, DTV_WDOG_PM_SIZE);
	if (fRegs == nullptr) {
		return;
	}
	if (fClamped) {
		IOLog("dtv wdog: dtvwatchdog clamped to %us (range %u..%us)\n", fTimeoutSec,
		      DTV_WDOG_MIN_SEC, DTV_WDOG_MAX_SEC);
	}
	rc = dtv_wdog_arm(&fWdog, &kOps, this, fTimeoutSec, nowMs(this));
	if (rc != DTV_WDOG_OK) {
		/* ENODEV gives up quietly; EBUSY was already logged by dtv_wdog_arm. */
		return;
	}
}

void DtvHardwareReset::disarmLocked()
{
	dtv_wdog_disarm(&fWdog);
}

void DtvHardwareReset::tick()
{
	uint32_t nextMs = 0u;

	IOLockLock(fLock);
	if (!fStopping) {
		if (!fBroughtUp) {
			bringUpLocked();
		} else if (fWdog.armed) {
			(void)dtv_wdog_feed(&fWdog, nowMs(this));
		}
		if (!fStopping && fWdog.armed) {
			nextMs = fWdog.feed_ms;
		}
	}
	IOLockUnlock(fLock);

	if (nextMs != 0u) {
		uint64_t deadline = 0;

		clock_interval_to_deadline(nextMs, kMillisecondScale, &deadline);
		thread_call_enter_delayed(fTick, deadline);
	}
}

/* --- start, stop, shutdown ------------------------------------------------------------------ */

bool DtvHardwareReset::start(IOService *provider)
{
	char arg[16] = {};
	bool invalid = false;

	/* OFF BY DEFAULT: absent or 0 does not start and touches nothing. */
	if (!PE_parse_boot_arg_str("dtvwatchdog", arg, sizeof(arg))) {
		return false;
	}
	fTimeoutSec = dtv_wdog_parse_arg(arg, &fClamped, &invalid);
	if (fTimeoutSec == 0u) {
		if (invalid) {
			IOLog("dtv wdog: dtvwatchdog=%s is invalid: off\n", arg);
		}
		return false;
	}
	if (!IOService::start(provider)) {
		return false;
	}
	fLock = IOLockAlloc();
	if (fLock == nullptr) {
		IOLog("dtv wdog: no lock: off\n");
		return false;
	}
	fTick = thread_call_allocate(tickTrampoline, this);
	if (fTick == nullptr) {
		IOLog("dtv wdog: no thread call: off\n");
		return false;
	}
	thread_call_enter(fTick);
	return true;
}

void DtvHardwareReset::stop(IOService *provider)
{
	fStopping = true;
	if (fTick != nullptr) {
		(void)thread_call_cancel_wait(fTick);
	}
	if (fLock != nullptr) {
		IOLockLock(fLock);
		disarmLocked();
		IOLockUnlock(fLock);
	}
	IOService::stop(provider);
}

void DtvHardwareReset::free(void)
{
	if (fTick != nullptr) {
		(void)thread_call_free(fTick);
		fTick = nullptr;
	}
	if (fLock != nullptr) {
		IOLockFree(fLock);
		fLock = nullptr;
	}
	IOService::free();
}

void DtvHardwareReset::systemWillShutdown(IOOptionBits specifier)
{
	/* Disarm immediately so a slow shutdown is not cut short by the hardware counter. */
	fStopping = true;
	if (fLock != nullptr) {
		IOLockLock(fLock);
		disarmLocked();
		IOLockUnlock(fLock);
	}
	IOService::systemWillShutdown(specifier);
}
