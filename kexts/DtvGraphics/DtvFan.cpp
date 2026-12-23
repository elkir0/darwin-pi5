/*
 * DtvFan: the fan of the Raspberry Pi 5's 4-pin connector (RP1's PWM1, channel 3, on RP1's
 * GPIO 45, inverted), the shell of the core dtv_fan.c (see that file for the hardware and its
 * sources, and kexts/README.md for how a driver is made here).
 *
 * Off by default: without the boot argument dtvfan= this start() logs nothing and returns false.
 * With dtvfan=1|quiet|max (an unknown word is 1) the fan is regulated once a second on a thread
 * call; with dtvfan=off the hardware is left alone.  Nothing of this file waits in start(): the
 * first step, which asks RP1 and the firmware, runs on the thread call.
 *
 * The four blocks of RP1 the core uses are mapped for good with dtv_platform_map
 * (DtvPlatform.h: Device-nGnRE memory, uncacheable).  There is no buffer and so no cache
 * question here: the fan has registers only, and a register write reaches the device.
 *
 * Apple's IOService is the only parent: this class has no Apple parent to declare.  The log
 * strings keep at least one constant in __TEXT: ld -kext -segaddr asserts when __TEXT is empty
 * (ADR 0020).
 */
#include "DtvPlatform.h"
#include "dtv_fan.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSNumber.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>

/* The index of a block in DtvFan::fRegs, for the four the core names. */
static uint32_t dtvFanBlockIndex(uint32_t block)
{
	if (block == DTV_FAN_RP1_CLKS) {
		return 0u;
	}
	if (block == DTV_FAN_RP1_PWM1) {
		return 1u;
	}
	return block == DTV_FAN_RP1_IO ? 2u : 3u;
}

static const char *dtvFanModeName(enum dtv_fan_mode mode)
{
	switch (mode) {
	case DTV_FAN_MODE_OFF:
		return "off";
	case DTV_FAN_MODE_PIOS:
		return "1";
	case DTV_FAN_MODE_QUIET:
		return "quiet";
	case DTV_FAN_MODE_MAX:
		return "max";
	}
	return "?";
}

class DtvFan : public IOService
{
	OSDeclareDefaultStructors(DtvFan);

	thread_call_t fTick = nullptr;
	volatile bool fStopping = false;
	struct dtv_fan_state fFan = {};
	volatile void *fRegs[4] = {}; /* DTV_FAN_RP1_CLKS, PWM1, IO, PADS: mapped once */
	bool fBroughtUp = false;      /* the first tick ran: nothing more to bring up */
	uint32_t fPublishedMs = 0;    /* when the registry was last refreshed */
	uint32_t fSteps = 0;	      /* the steps since the start, for the log by decade */

	static void tickTrampoline(thread_call_param_t param0, thread_call_param_t param1);
	static uint32_t rd32(void *ctx, uint32_t block, uint32_t off);
	static void wr32(void *ctx, uint32_t block, uint32_t off, uint32_t val);
	static int fwProperty(void *ctx, uint32_t tag, void *value, uint32_t bytes);
	static uint32_t nowMs(void *ctx);
	static void logCore(void *ctx, const char *fmt, ...);
	void bringUp();
	void tick();
	void publish();

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	void systemWillShutdown(IOOptionBits specifier) APPLE_KEXT_OVERRIDE;

	/* What dtv_fan_shared_reading (dtv_fan.h) copies out for DtvSMC. */
	void sharedReading(bool *present, bool *speed_known, uint32_t *rpm);
};

OSDefineMetaClassAndStructors(DtvFan, IOService);

/*
 * The one running instance, for dtv_fan_shared_reading: set when start() succeeds, cleared
 * in stop() and free(), so a reader never finds a driver that is going away.  The sample it
 * copies out is written by the tick thread; a reader on another thread can see a value mid-
 * update, which for a sensor read is a stale sample at worst, never a wrong register.
 */
static DtvFan *gSharedFan = nullptr;

extern "C" void dtv_fan_shared_reading(bool *present, bool *speed_known, uint32_t *rpm)
{
	DtvFan *self = gSharedFan;

	if (self == nullptr) {
		*present = false;
		*speed_known = false;
		*rpm = 0u;
		return;
	}
	self->sharedReading(present, speed_known, rpm);
}

void DtvFan::sharedReading(bool *present, bool *speed_known, uint32_t *rpm)
{
	if (!fFan.running) {
		/* dtvfan is off, or the bring-up failed: there is no fan key. */
		*present = false;
		*speed_known = false;
		*rpm = 0u;
		return;
	}
	*present = true;
	*speed_known = fFan.sample.tach_known;
	*rpm = fFan.sample.rpm;
}

/* --- The ops the core sees ------------------------------------------------------------------ */

uint32_t DtvFan::rd32(void *ctx, uint32_t block, uint32_t off)
{
	DtvFan *self = static_cast<DtvFan *>(ctx);
	volatile uint32_t *regs =
	    static_cast<volatile uint32_t *>(self->fRegs[dtvFanBlockIndex(block)]);

	if (regs == nullptr) {
		return 0xffffffffu; /* not mapped: the core reads that as an absent block */
	}
	return regs[off / 4u];
}

void DtvFan::wr32(void *ctx, uint32_t block, uint32_t off, uint32_t val)
{
	DtvFan *self = static_cast<DtvFan *>(ctx);
	volatile uint32_t *regs =
	    static_cast<volatile uint32_t *>(self->fRegs[dtvFanBlockIndex(block)]);

	if (regs == nullptr) {
		return;
	}
	regs[off / 4u] = val;
}

int DtvFan::fwProperty(void *ctx, uint32_t tag, void *value, uint32_t bytes)
{
	(void)ctx;
	return dtv_platform_fw_property(tag, value, bytes);
}

uint32_t DtvFan::nowMs(void *ctx)
{
	uint64_t ns = 0;

	(void)ctx;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return (uint32_t)(ns / 1000000ull);
}

/* The core's lines, each already beginning with "dtv fan: ". */
void DtvFan::logCore(void *ctx, const char *fmt, ...)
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

void DtvFan::tickTrampoline(thread_call_param_t param0, thread_call_param_t param1)
{
	(void)param1;
	static_cast<DtvFan *>(param0)->tick();
}

/* The first tick: bring the fan up, then step every second. */
void DtvFan::bringUp()
{
	static const struct dtv_fan_ops kOps = {rd32, wr32, fwProperty, nowMs, logCore};
	struct dtv_platform_rp1 rp1 = {};
	enum dtv_fan_mode mode;
	bool unknown = false;
	char arg[16] = {};
	int rc;

	fBroughtUp = true;
	if (fStopping || !PE_parse_boot_arg_str("dtvfan", arg, sizeof(arg))) {
		return;
	}
	mode = dtv_fan_parse_arg(arg, &unknown);
	if (dtv_platform_rp1(&rp1) != 0) {
		IOLog("dtv fan: no RP1 on this machine (dtvfan=%s): off\n", arg);
		return;
	}
	/*
	 * The four blocks, at the offsets the DTS names from RP1's peripherals (DtvPlatform.h:
	 * regs_phys is BAR1, the CPU physical address of RP1's peripherals).  Each is mapped for
	 * good; the PWM block is 0x100 bytes (rp1.dtsi: pwm@9c000).
	 */
	fRegs[0] = dtv_platform_map(rp1.regs_phys + DTV_FAN_RP1_CLKS, DTV_FAN_RP1_LEN);
	fRegs[1] = dtv_platform_map(rp1.regs_phys + DTV_FAN_RP1_PWM1, 0x100u);
	fRegs[2] = dtv_platform_map(rp1.regs_phys + DTV_FAN_RP1_IO, DTV_FAN_RP1_LEN);
	fRegs[3] = dtv_platform_map(rp1.regs_phys + DTV_FAN_RP1_PADS, DTV_FAN_RP1_LEN);
	if (unknown) {
		/* The word itself, once, before the core's mode line says what was made of it. */
		IOLog("dtv fan: dtvfan=%s is no mode\n", arg);
	}
	rc = dtv_fan_start(&fFan, &kOps, this, mode, unknown, nowMs(this));
	if (rc != 0) {
		IOLog("dtv fan: the fan could not be started (errno %d): off\n", -rc);
		return;
	}
	if (mode == DTV_FAN_MODE_OFF) {
		IOLog("dtv fan: dtvfan=off: the hardware is left alone\n");
		return;
	}
	publish();
}

void DtvFan::tick()
{
	if (fStopping) {
		return;
	}
	if (!fBroughtUp) {
		bringUp(); /* off, or absent, or started: once, whatever came of it */
	}
	if (fFan.running) {
		uint32_t now = nowMs(this);

		dtv_fan_step(&fFan, now);
		fSteps++;
		/* The registry is refreshed every 5 s at most (the brief). */
		if (now - fPublishedMs >= 5000u) {
			publish();
			fPublishedMs = now;
		}
	}
	if (!fStopping && fFan.running) {
		uint64_t deadline = 0;

		/* Step once a second so the 1 Hz EMA and per-second slew rate match real time. */
		clock_interval_to_deadline(1u, kSecondScale, &deadline);
		thread_call_enter_delayed(fTick, deadline);
	}
}

/* --- The I/O Registry ----------------------------------------------------------------------- */

/*
 * What the registry carries: temperature-millicelsius, fan-duty (0..255), fan-rpm and throttled
 * (the firmware's get_throttled word), refreshed every 5 s at most.  A property is written only
 * when its value changed, so a reader that watches the service is not flooded.
 */
void DtvFan::publish()
{
	const struct dtv_fan_sample &s = fFan.sample;
	static const char *const kNames[4] = {"temperature-millicelsius", "fan-duty", "fan-rpm",
					      "throttled"};
	const uint32_t values[4] = {s.temp_ok ? s.temp_millic : 0u, s.duty,
				    s.tach_known ? s.rpm : 0u, s.throttled};

	for (uint32_t i = 0; i < 4u; i++) {
		OSNumber *old = OSDynamicCast(OSNumber, getProperty(kNames[i]));
		uint32_t before = old != nullptr ? old->unsigned32BitValue() : 0xffffffffu;

		if (before != values[i]) {
			setProperty(kNames[i], values[i], 32);
		}
	}
	setProperty("fan-mode", dtvFanModeName(fFan.mode));
}

/* --- start, stop, shutdown ------------------------------------------------------------------ */

bool DtvFan::start(IOService *provider)
{
	char arg[16] = {};

	/* OFF BY DEFAULT: without dtvfan= nothing is logged and start() fails, as a driver that
	 * has no device here would. */
	if (!PE_parse_boot_arg_str("dtvfan", arg, sizeof(arg))) {
		return false;
	}
	if (!IOService::start(provider)) {
		return false;
	}
	fTick = thread_call_allocate(tickTrampoline, this);
	if (fTick == nullptr) {
		IOLog("dtv fan: no thread call: off\n");
		return false;
	}
	gSharedFan = this; /* dtv_fan_shared_reading can copy the sample out from now on */
	thread_call_enter(fTick);
	return true;
}

void DtvFan::stop(IOService *provider)
{
	fStopping = true;
	gSharedFan = nullptr;
	if (fTick != nullptr) {
		(void)thread_call_cancel_wait(fTick);
	}
	dtv_fan_stop(&fFan); /* full speed, written at once */
	IOService::stop(provider);
}

void DtvFan::free(void)
{
	gSharedFan = nullptr;
	if (fTick != nullptr) {
		(void)thread_call_free(fTick);
		fTick = nullptr;
	}
	IOService::free();
}

void DtvFan::systemWillShutdown(IOOptionBits specifier)
{
	/* The system powers off: full speed, and the fan is left running (dtv_fan.c). */
	dtv_fan_shutdown(&fFan);
	IOService::systemWillShutdown(specifier);
}
