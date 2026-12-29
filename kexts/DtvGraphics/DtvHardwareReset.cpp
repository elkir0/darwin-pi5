/*
 * DtvHardwareReset: the board starts again by itself when the kernel stops.  The IOService shell of
 * the core dtv_wdog.c (modelled on DtvFan.cpp; hardware details after Pectin,
 * platform/bcm2712/vc_mailbox.cpp, commit b831063, MIT; the feeding from an interrupt and the limit
 * on the threads after Pectin's f1f70b5 and Project Malum's e01c4d8, MIT, in our own code).
 *
 * Without dtvwatchdog=N (or with dtvwatchdog=0) start() logs nothing, touches nothing and returns
 * false.  With dtvwatchdog=N (5 to 15 seconds) it maps the PM register block by dtv_platform_map
 * (on a machine that is not a Pi 5 it gives up quietly) and arms the counter, which a heartbeat
 * from the timer's interrupt feeds (dtv_platform_heartbeat, kernel patch 0261).  It ends, and the
 * board starts again:
 *   - N seconds after a panic, which ends the heartbeat: the picture stands still meanwhile;
 *   - N seconds after the core that has the timer took its last interrupt;
 *   - DTV_WDOG_STUCK_MS (2 minutes) and N seconds after a thread call of ours last ran.
 * A desktop, a program or a drive that hangs is none of these.  A shutdown or a restart disarms it
 * first: the firmware uses the same counter to restart the board.
 *
 * For the bench only: dtvwdogtest=1, 2 or 3 stops the kernel by itself 120 seconds after the start,
 * to see the board come back: 1 panics, 2 holds the core of the timer in its interrupt, 3 lets the
 * thread call of ours run no more.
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
#include <kern/debug.h>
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
	uint32_t fTest = 0u; /* dtvwdogtest: the bench stops the kernel on purpose */
	uint32_t fStartMs = 0u;
	bool fClamped = false;
	bool fBroughtUp = false;
	bool fBeating = false;

	static void tickTrampoline(thread_call_param_t param0, thread_call_param_t param1);
	static void beatTrampoline(void *ctx);
	static uint32_t rd32(void *ctx, uint32_t off);
	static void wr32(void *ctx, uint32_t off, uint32_t val);
	static uint32_t nowMs(void *ctx);
	static void logCore(void *ctx, const char *fmt, ...);
	void bringUpLocked();
	void publishLocked();
	void tick();
	void beat();
	bool testIsDue() const;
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

/* --- The heartbeat, in a hard interrupt ----------------------------------------------------- */

void DtvHardwareReset::beatTrampoline(void *ctx)
{
	static_cast<DtvHardwareReset *>(ctx)->beat();
}

bool DtvHardwareReset::testIsDue() const
{
	return fTest != 0u && nowMs(nullptr) - fStartMs > 120000u;
}

void DtvHardwareReset::beat()
{
	if (fTest == 2u && testIsDue()) {
		for (;;) {
			__asm__ volatile("nop"); /* this core takes no interrupt any more */
		}
	}
	(void)dtv_wdog_beat(&fWdog, nowMs(this));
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
	rc = dtv_platform_heartbeat(1000u, beatTrampoline, this);
	if (rc != 0) {
		IOLog("dtv wdog: no heartbeat (%d): off\n", rc);
		dtv_wdog_disarm(&fWdog);
		return;
	}
	fBeating = true;
}

/* What ioreg shows (ioreg -r -c DtvHardwareReset -l): how far the board ever was from a reset. */
void DtvHardwareReset::publishLocked()
{
	setProperty("feeds", fWdog.feeds, 32);
	setProperty("longest-feed-gap-ms", fWdog.max_feed_gap, 32);
	setProperty("longest-thread-gap-ms", fWdog.max_alive_gap, 32);
}

void DtvHardwareReset::disarmLocked()
{
	/* first the heartbeat: a feed after the firmware set the counter would put its restart off
	 */
	if (fBeating) {
		dtv_platform_heartbeat_stop();
		fBeating = false;
	}
	dtv_wdog_disarm(&fWdog);
}

void DtvHardwareReset::tick()
{
	uint32_t nextMs = 0u;

	IOLockLock(fLock);
	if (!fStopping) {
		if (!fBroughtUp) {
			bringUpLocked();
		} else if (fWdog.armed && testIsDue() && fTest != 2u) {
			if (fTest == 1u) {
				panic("dtv wdog: dtvwdogtest=1, a panic on purpose");
			}
			IOLog("dtv wdog: dtvwdogtest=3, no thread call from here on\n");
			IOLockUnlock(fLock);
			return;
		} else if (fWdog.armed) {
			dtv_wdog_alive(&fWdog, nowMs(this));
			publishLocked();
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
	(void)PE_parse_boot_argn("dtvwdogtest", &fTest, sizeof(fTest));
	fStartMs = nowMs(this);
	if (fTest != 0u) {
		IOLog("dtv wdog: dtvwdogtest=%u: the kernel stops by itself in 120 s\n", fTest);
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
