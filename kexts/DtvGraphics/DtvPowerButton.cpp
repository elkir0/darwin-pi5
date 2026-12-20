/*
 * DtvPowerButton: the on-board power button of the Raspberry Pi 5 (J2: BCM2712's gio, line 20,
 * PWR_GPIO, active low) as an IOHIDDevice of ours, the shell of the core dtv_pwrbtn.c (see that
 * file for the hardware and its sources).
 *
 * The HID side is ported from Project Malum 95b707d (MIT), malum-kext/pwrbtn_bcm2712.cpp and
 * .hpp: Malum publishes an IOHIDEventService whose primary usage page is 0x0C (Consumer) and
 * usage 0x01 (Consumer Control), and dispatches IOHIDEvent::keyboardEvent(0x0C, 0x30) for a
 * press and a release -- what Apple's own AppleVirtualPlatformButtons does in its collection.
 * Its way into the kernel (a hand-made vtable over IOHIDEventService) is not ours: this file
 * publishes an IOHIDDevice instead, as DtvUSBHIDDevice does, with a report descriptor of our
 * own -- a Consumer application collection holding one button, Power (0x30) -- and hands one
 * one-byte report per edge to IOHIDDevice::handleReport.  Apple's IOHIDEventDriver, matched on
 * the IOHIDInterface IOHIDFamily builds above the device, takes every Consumer-page button as a
 * keyboard element (its parseKeyboardElement, read in kc-vma2-27.2.1.bin: page 0x0C goes to the
 * keyboard set as a whole, page 0x01 only usages 0x81..0x8D and 0x90..0x93) and dispatches
 * IOHIDEventService::dispatchKeyboardEvent(page 0x0C, usage 0x30, down): the power key, which
 * loginwindow reads with its stock policy (a hold of about 1.5 s opens the shut-down dialog).
 * A press and a release are sent as they happen; holding is macOS's business.
 *
 * The line is polled every 20 ms by an IOTimerEventSource on a work loop of ours (no GPIO
 * interrupt: gio's is its parent's, the level-2 controller main_irq at 0x10_7d508400 on GIC SPI
 * 244, behind a second register set this driver does not touch; the poll is a read of one
 * register, and a press outlasts it by far).  A press is debounced over 30 ms.  The line is
 * never reconfigured: the firmware left gpio20 an input with its pull-up (the DTS's
 * pwr_button_pins); when it did not, the log says so once and nothing is changed.  The PMIC's
 * emergency stop (a long press) is the hardware's and is not touched.
 *
 * Off by default: without the boot argument dtvbutton= this start() logs nothing and returns
 * false.  Nothing of this file waits in start().
 *
 * Apple's IOHIDDevice is declared by the header tools/kexthdr generates into
 * build/kexts/gen/IOHIDDevice.h at build time (ADR 0020); the slot numbers below are the ones
 * that header carries for macOS 27.2.1's collection (IOHIDDevice has 334 slots, its own from
 * 272, one pure: 284, newReportDescriptor).  The log strings keep at least one constant in
 * __TEXT: ld -kext -segaddr asserts when __TEXT is empty (ADR 0020).
 */
#include "DtvPlatform.h"
#include "IOHIDDevice.h"
#include "dtv_pwrbtn.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>

/* Apple's types this file passes, declared minimally (IOHIDFamily's IOHIDTypes.h is not
 * exported to kexts by our kernel). */
enum {
	kDtvHIDReportTypeInput = 0,	    /* IOHIDReportType kIOHIDReportTypeInput */
	kDtvHIDPageConsumer = 0x0c,	    /* kHIDPage_Consumer */
	kDtvHIDUsageConsumerControl = 0x01, /* kHIDUsage_Csmr_ConsumerControl */
	kDtvHIDUsagePower = 0x30,	    /* kHIDUsage_Csmr_Power */
	kDtvPollMs = DTV_PWRBTN_POLL_US / 1000,
	kDtvReportLen = 1,
};

/*
 * The report descriptor of our own (HID 1.11 §6.2.2; usage tables 1.12): a Consumer application
 * collection (Consumer Control), with one button, Power, in the first bit, and 7 bits of padding
 * so that a report is one byte.  No report ID.  Its report is 0x01 while the button is held and
 * 0x00 when it is released.
 */
static const uint8_t kDtvPowerDescriptor[] = {
    0x05, 0x0c, /* Usage Page (Consumer) */
    0x09, 0x01, /* Usage (Consumer Control) */
    0xa1, 0x01, /* Collection (Application) */
    0x15, 0x00, /*   Logical Minimum (0) */
    0x25, 0x01, /*   Logical Maximum (1) */
    0x75, 0x01, /*   Report Size (1) */
    0x95, 0x01, /*   Report Count (1) */
    0x09, 0x30, /*   Usage (Power) */
    0x81, 0x02, /*   Input (Data, Variable, Absolute) */
    0x95, 0x07, /*   Report Count (7) */
    0x81, 0x01, /*   Input (Constant) */
    0xc0,	/* End Collection */
};

/* The SoC's base for the DTS's addresses: a child of soc@107c000000 at offset X is at CPU
 * 0x10_00000000 + X (docs/hardware/pi5.md). */
static const uint64_t kDtvSocBase = 0x1000000000ull;

class DtvPowerButton : public IOHIDDevice
{
	OSDeclareDefaultStructors(DtvPowerButton);

	IOWorkLoop *fWorkLoop = nullptr;
	IOTimerEventSource *fTimer = nullptr;
	IOBufferMemoryDescriptor *fReport = nullptr; /* the report handed to handleReport */
	volatile void *fGio = nullptr;		     /* the gio block, mapped for good */
	struct dtv_pwrbtn_state fBtn = {};
	volatile bool fStopping = false;
	uint32_t fEventsSent = 0;
	bool fFirstReportLogged = false;

	static void timerAction(OSObject *owner, IOTimerEventSource *sender);
	static uint32_t rd32(void *ctx, uint32_t off);
	static uint64_t nowUs(void *ctx);
	static void logCore(void *ctx, const char *fmt, ...);
	void poll(IOTimerEventSource *sender);
	void send(bool down);

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

	/* The slots with a body of ours (kc-vma2-27.2.1.bin); the names are the generated
	 * header's. */
	uint64_t __kexthdr_slot_275(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE; /* newTransportString() const */
	uint64_t
	__kexthdr_slot_276(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
			   uint64_t) APPLE_KEXT_OVERRIDE; /* newManufacturerString() const */
	uint64_t __kexthdr_slot_277(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE; /* newProductString() const */
	uint64_t __kexthdr_slot_278(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE; /* newVendorIDNumber() const */
	uint64_t __kexthdr_slot_279(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE; /* newProductIDNumber() const */
	uint64_t
	__kexthdr_pure_284(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
			   uint64_t) APPLE_KEXT_OVERRIDE; /* newReportDescriptor(...) const */
	uint64_t
	__kexthdr_slot_282(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
			   uint64_t) APPLE_KEXT_OVERRIDE; /* newPrimaryUsageNumber() const */
	uint64_t
	__kexthdr_slot_283(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
			   uint64_t) APPLE_KEXT_OVERRIDE; /* newPrimaryUsagePageNumber() const */
	uint64_t __kexthdr_slot_296(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE; /* newLocationIDNumber() const */
};

OSDefineMetaClassAndStructors(DtvPowerButton, IOHIDDevice);

/* --- The ops the core sees ------------------------------------------------------------------ */

uint32_t DtvPowerButton::rd32(void *ctx, uint32_t off)
{
	DtvPowerButton *self = static_cast<DtvPowerButton *>(ctx);
	volatile uint32_t *regs = static_cast<volatile uint32_t *>(self->fGio);

	if (regs == nullptr) {
		return 0xffffffffu; /* not mapped: the core reads that as an absent block */
	}
	return regs[off / 4u];
}

uint64_t DtvPowerButton::nowUs(void *ctx)
{
	uint64_t ns = 0;

	(void)ctx;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000ull;
}

/* The core's lines, each already beginning with "dtv pwrbtn: ". */
void DtvPowerButton::logCore(void *ctx, const char *fmt, ...)
{
	va_list ap;
	char line[256];

	(void)ctx;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	IOLog("%s", line);
}

/* --- The reports ---------------------------------------------------------------------------- */

/* One one-byte report to IOHIDDevice::handleReport (slot 285): bit 0 is the button. */
void DtvPowerButton::send(bool down)
{
	const uint8_t report = down ? 0x01u : 0x00u;

	if (fReport == nullptr) {
		return;
	}
	fReport->setLength(0);
	if (!fReport->appendBytes(&report, sizeof(report))) {
		return;
	}
	(void)__kexthdr_slot_285((uint64_t)fReport, kDtvHIDReportTypeInput, 0, 0, 0, 0, 0);
	fEventsSent++;
	if (fEventsSent <= 2u || fEventsSent == 10u || fEventsSent == 100u ||
	    fEventsSent == 1000u) {
		IOLog("dtv pwrbtn: %s to IOHIDFamily (event %u)\n", down ? "press" : "release",
		      fEventsSent);
	}
}

/* --- The timer ------------------------------------------------------------------------------ */

void DtvPowerButton::timerAction(OSObject *owner, IOTimerEventSource *sender)
{
	static_cast<DtvPowerButton *>(owner)->poll(sender);
}

void DtvPowerButton::poll(IOTimerEventSource *sender)
{
	enum dtv_pwrbtn_edge edge = dtv_pwrbtn_poll(&fBtn, nowUs(this));

	if (fStopping) {
		return;
	}
	if (edge == DTV_PWRBTN_PRESS) {
		send(true);
		IORegistryEntry::setProperty("ButtonDown", true);
		IORegistryEntry::setProperty("PressCount", fBtn.presses, 32);
	} else if (edge == DTV_PWRBTN_RELEASE) {
		send(false);
		IORegistryEntry::setProperty("ButtonDown", false);
		IORegistryEntry::setProperty("LastHoldMs", fBtn.last_hold_ms, 64);
	}
	sender->setTimeoutMS(kDtvPollMs);
}

/* --- start, stop, free ---------------------------------------------------------------------- */

bool DtvPowerButton::start(IOService *provider)
{
	static const struct dtv_pwrbtn_ops kOps = {rd32, nowUs, logCore};
	char arg[16] = {};

	/* OFF BY DEFAULT: without dtvbutton= nothing is logged and start() fails. */
	if (!PE_parse_boot_arg_str("dtvbutton", arg, sizeof(arg))) {
		return false;
	}
	/* dtvbutton=1 is on; anything else is off (a bad argument is off). */
	if (strcmp(arg, "1") != 0) {
		return false;
	}
	/* The gio block, mapped for good (DtvPlatform.h: Device-nGnRE).  Registers only: no
	 * buffer, no cache question. */
	fGio = dtv_platform_map(kDtvSocBase + DTV_PWRBTN_GIO, DTV_PWRBTN_GIO_LEN);
	if (fGio == nullptr) {
		IOLog("dtv pwrbtn: the gio block could not be mapped: off\n");
		return false;
	}
	/*
	 * IOHIDFamily's _MatchPropertyTable (to which IOHIDInterface::matchPropertyTable hands
	 * every personality on IOHIDInterface) refuses a personality that names HIDDefaultBehavior
	 * when the device has no such property; ours sets it, empty as Apple's, so that the event
	 * drivers' personalities that ask for it match our interface too (lot D2b, m27-mu-52).
	 */
	IORegistryEntry::setProperty("HIDDefaultBehavior", "");
	if (!IOHIDDevice::start(provider)) {
		IOLog("dtv pwrbtn: IOHIDDevice::start failed\n");
		return false;
	}
	if (dtv_pwrbtn_start(&fBtn, &kOps, this, 0u) != 0) {
		/* An unreachable block: ENODEV, nothing was logged by the core (a machine that is
		 * not the board gives up quietly). */
		return false;
	}
	fReport = IOBufferMemoryDescriptor::withCapacity(kDtvReportLen, kIODirectionOutIn);
	if (fReport == nullptr) {
		IOLog("dtv pwrbtn: no memory for the report: off\n");
		return false;
	}
	IORegistryEntry::setProperty("Built-In", true);
	IORegistryEntry::setProperty("GPIO", "gio 20 PWR_GPIO (active low, PMIC)");
	IORegistryEntry::setProperty("DebounceMs", DTV_PWRBTN_DEBOUNCE_US / 1000u, 32);
	IORegistryEntry::setProperty("PollMs", kDtvPollMs, 32);
	const unsigned long long kZero = 0; /* a number, not a null pointer: the overload is
					     * ambiguous on a bare 0 */

	IORegistryEntry::setProperty("ButtonDown", false);
	IORegistryEntry::setProperty("PressCount", kZero, 32);
	/* The line is unusable (the firmware left it an output): the device is published, so the
	 * registry says why, but no timer runs and no event comes. */
	if (fBtn.usable) {
		fWorkLoop = IOWorkLoop::workLoop();
		fTimer = IOTimerEventSource::timerEventSource(this, &DtvPowerButton::timerAction);
		if (fWorkLoop == nullptr || fTimer == nullptr ||
		    fWorkLoop->addEventSource(fTimer) != kIOReturnSuccess) {
			IOLog("dtv pwrbtn: no work loop or timer: the button is not polled\n");
			return false;
		}
		fTimer->setTimeoutMS(kDtvPollMs);
	}
	IOLog("dtv pwrbtn: IOHIDDevice published (Consumer/Consumer Control, button Power 0x30, "
	      "polled every %d ms, %s)\n",
	      kDtvPollMs, fBtn.usable ? "HID power key" : "the line is not an input: no event");
	registerService();
	return true;
}

void DtvPowerButton::stop(IOService *provider)
{
	fStopping = true;
	dtv_pwrbtn_stop(&fBtn);
	if (fTimer != nullptr) {
		fTimer->cancelTimeout();
		if (fWorkLoop != nullptr) {
			fWorkLoop->removeEventSource(fTimer);
		}
	}
	IOHIDDevice::stop(provider);
}

void DtvPowerButton::free(void)
{
	if (fTimer != nullptr) {
		fTimer->release();
		fTimer = nullptr;
	}
	if (fReport != nullptr) {
		fReport->release();
		fReport = nullptr;
	}
	IOHIDDevice::free();
}

/* --- The IOHIDDevice slots ------------------------------------------------------------------ */

/* newReportDescriptor(IOMemoryDescriptor **descriptor) const: our own. */
uint64_t DtvPowerButton::__kexthdr_pure_284(uint64_t descriptor, uint64_t, uint64_t, uint64_t,
					    uint64_t, uint64_t, uint64_t)
{
	IOMemoryDescriptor **out = (IOMemoryDescriptor **)descriptor;

	if (out == nullptr) {
		return (uint32_t)kIOReturnBadArgument;
	}
	*out = IOBufferMemoryDescriptor::withBytes(kDtvPowerDescriptor, sizeof(kDtvPowerDescriptor),
						   kIODirectionNone);
	return *out != nullptr ? (uint32_t)kIOReturnSuccess : (uint32_t)kIOReturnNoMemory;
}

/* newTransportString() const */
uint64_t DtvPowerButton::__kexthdr_slot_275(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					    uint64_t, uint64_t)
{
	return (uint64_t)OSString::withCString("GPIO");
}

uint64_t DtvPowerButton::__kexthdr_slot_276(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					    uint64_t, uint64_t) /* newManufacturerString() const */
{
	return (uint64_t)OSString::withCString("Raspberry Pi");
}

uint64_t DtvPowerButton::__kexthdr_slot_277(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					    uint64_t, uint64_t) /* newProductString() const */
{
	return (uint64_t)OSString::withCString("Power Button");
}

/* Raspberry Pi's USB vendor id, and a product id of ours for the on-board button. */
uint64_t DtvPowerButton::__kexthdr_slot_278(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					    uint64_t, uint64_t) /* newVendorIDNumber() const */
{
	return (uint64_t)OSNumber::withNumber(0x2e8au, 32);
}

uint64_t DtvPowerButton::__kexthdr_slot_279(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					    uint64_t, uint64_t) /* newProductIDNumber() const */
{
	return (uint64_t)OSNumber::withNumber(0x0001u, 32);
}

uint64_t DtvPowerButton::__kexthdr_slot_282(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					    uint64_t, uint64_t) /* newPrimaryUsageNumber() const */
{
	return kDtvHIDUsageConsumerControl;
}

uint64_t DtvPowerButton::__kexthdr_slot_283(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					    uint64_t,
					    uint64_t) /* newPrimaryUsagePageNumber() const */
{
	return kDtvHIDPageConsumer;
}

uint64_t DtvPowerButton::__kexthdr_slot_296(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					    uint64_t, uint64_t) /* newLocationIDNumber() const */
{
	return (uint64_t)OSNumber::withNumber(0x20u, 32); /* gpio 20 */
}
