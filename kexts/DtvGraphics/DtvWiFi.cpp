/*
 * DtvWiFi: the CYW43455 Wi-Fi chip of the Raspberry Pi 5 on BCM2712's SDIO2 host.  The device
 * logic, the scan and the WPA2 station are the core kexts/DtvGraphics/dtv_cyw43455.c, tested on
 * the host over the fake of tests/cyw43455_host.c; this class is its shell, the IOKit object that
 * gives the core what DtvPlatform.h promises and owns its thread:
 *
 *   - the four register windows, mapped with dtv_platform_map (Device-nGnRE: the host's
 *     registers, its configuration block, the pin controller and the GPIO controller), the last
 *     two's words changed under the lock the Bluetooth driver shares (DtvRadioPins.h);
 *   - the card's interrupt, DAT1 on GIC SPI 274 through dtv_platform_spi_irq, level-triggered:
 *     the kernel masks the line before the handler runs, and the core unmasks it once it has
 *     drained the card (dtv_platform_spi_unmask), so a level never storms; under it a 100 ms
 *     poll is the safety net;
 *   - the blobs of the payload through dtv_platform_blob ("cyw43455-fw", "-nvram", "-clm"),
 *     and the board's facts through the firmware's property channel (the revision word, which
 *     decides the pin table of the two steppings, and the Ethernet port's MAC, the Wi-Fi's
 *     being that one plus one);
 *   - one thread of the core's own: it never runs in start(), which only parses the boot
 *     arguments, allocates and starts the thread (the matching thread that brings the root disk
 *     must not wait).
 *
 * Once the firmware runs, the thread makes the network interface, one of two:
 *
 *   - dtvwifi=1: DtvWiFiInterface.cpp, an Ethernet card to macOS (a BSD interface beside the
 *     Ethernet's); the thread moves its frames both ways and tells it when the link is up.
 *     Nothing is joined by itself: tools/wifi/dtv-wifi.c asks for a scan, a join or a leave through
 *     the user client (DtvWiFiUserClient.cpp, root alone), and the core's thread carries it out;
 *   - dtvwifi=2: DtvAir.cpp, a Mac's own Wi-Fi card, which macOS's Wi-Fi menu drives.  The user
 *     client still shows the state and scans; its joins and leaves are refused.
 *
 * A card that stops answering, or whose firmware halts, is started again on the same thread
 * (dtv_cyw43455_restart, after Pectin's commit 0a64020, MIT): the link is lost meanwhile, and the
 * interface stays.  One that cannot be, or that stops again and again, ends the driver.
 *
 * Without the boot argument dtvwifi=1 or 2 the class logs nothing and does not start;
 * dtvwifi_country=XX, two capital letters, sets the regulatory country (the NVRAM's otherwise);
 * dtvwifi_ddr=0 keeps the SDIO link at 50 MHz high speed, where absent it is asked for DDR50.
 *
 * No memory of this driver is read or written by a bus master: every byte moves by programmed
 * I/O through the SDHCI host's buffer data port (the core's sdio_transfer, by the shell's
 * opRdFifo and opWrFifo a whole block at a time), so the buffers are plain kernel memory and
 * need neither IOBufferMemoryDescriptor nor a cache operation: the CPU is the only one to touch
 * them, and the host's register accesses order the bytes.
 *
 * The log lines keep at least one constant in __TEXT: ld -kext -segaddr asserts when __TEXT is
 * empty (ADR 0020).
 */
#include "DtvAir.h"
#include "DtvPlatform.h"
#include "DtvRadioPins.h"
#include "DtvWiFiInterface.h"
#include "DtvWiFiUserClient.h"
#include "dtv_cyw43455.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSAtomic.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/random.h> /* read_random */

/* How long stop() and systemWillShutdown() wait for the thread to have stopped the core. */
static const uint32_t kDtvStopMs = 3000;

/* The board's facts through the VideoCore firmware's property channel (channel 8), as Malum's
 * vc_mailbox.cpp does: the board revision (tag 0x00010002, a word) and its MAC (0x00010003, 6
 * bytes in an 8-byte buffer). */
static const uint32_t kDtvTagBoardRevision = 0x00010002u;
static const uint32_t kDtvTagBoardMac = 0x00010003u;

class DtvWiFi : public IOService
{
	OSDeclareDefaultStructors(DtvWiFi);

	struct dtv_cyw43455 *fCore = nullptr;
	struct dtv_cyw43455_ops fOps = {};
	DtvWiFiInterface *fInterface = nullptr; /* the network interface, once the firmware is up */
	struct DtvAir *fAir = nullptr;		/* macOS's own Wi-Fi instead of it (dtvwifi=2) */
	uint8_t *fRx = nullptr;
	uint8_t *fTx = nullptr;
	uint8_t *fGlom = nullptr;
	uint8_t *fChunk = nullptr;
	uint8_t *fData = nullptr;
	IOLock *fLock = nullptr;      /* the thread's end */
	IOLock *fCoreLock = nullptr;  /* the core's (ops->lock): the requests, the table, the state */
	volatile bool fStopping = false;
	volatile bool fThreadRunning = false;
	bool fWake = false; /* the thread's event: the interrupt, work or the stop; atomic */
	bool fLineMasked = true; /* the interrupt line, as the shell last left it */
	char fCountry[3] = { 0, 0, 0 };

	static void threadEntry(void *argument, wait_result_t waitResult);
	static void interruptHandler(void *context, uint32_t spi);
	static void interfaceWake(void *ctx);
	void wake();
	void run();
	void runInterface();
	void runAir();
	bool restartCard(int why);
	bool stopThread();

	/* The ops of the core. */
	static volatile void *opMap(void *ctx, uint64_t phys, uint32_t size);
	static uint32_t opRd32(void *ctx, volatile void *window, uint32_t off);
	static void opWr32(void *ctx, volatile void *window, uint32_t off, uint32_t val);
	static uint16_t opRd16(void *ctx, volatile void *window, uint32_t off);
	static void opWr16(void *ctx, volatile void *window, uint32_t off, uint16_t val);
	static void opRdFifo(void *ctx, volatile void *window, uint32_t off, uint32_t *words,
	    uint32_t count);
	static void opWrFifo(void *ctx, volatile void *window, uint32_t off, const uint32_t *words,
	    uint32_t count);
	static int opIrqArm(void *ctx);
	static void opIrqMask(void *ctx);
	static void opIrqUnmask(void *ctx);
	static void opIrqDisarm(void *ctx);
	static void opSleepUs(void *ctx, uint32_t us);
	static uint64_t opNowUs(void *ctx);
	static int opBlob(void *ctx, const char *name, const uint8_t **bytes, uint32_t *size);
	static int opBoardRevision(void *ctx, uint32_t *revision);
	static int opBoardMac(void *ctx, uint8_t mac[6]);
	static void opLog(void *ctx, const char *format, va_list ap);
	static bool opWaitIrq(void *ctx, uint32_t us);
	static void opLock(void *ctx);
	static void opUnlock(void *ctx);
	static int opRandomBytes(void *ctx, uint8_t *out, uint32_t n);
	static void opSharedLock(void *ctx);
	static void opSharedUnlock(void *ctx);
	static void opHeard(void *ctx, const struct dtv_cyw43455_heard *heard);

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	void systemWillShutdown(IOOptionBits specifier) APPLE_KEXT_OVERRIDE;
	IOReturn newUserClient(task_t owningTask, void *securityToken, UInt32 type,
	    OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(DtvWiFi, IOService);

/* ---- The ops -------------------------------------------------------------------------------- */

volatile void *
DtvWiFi::opMap(void *ctx, uint64_t phys, uint32_t size)
{
	return dtv_platform_map(phys, size);
}

uint32_t
DtvWiFi::opRd32(void *ctx, volatile void *window, uint32_t off)
{
	(void)ctx;
	return *(volatile uint32_t *)((uintptr_t)window + off);
}

void
DtvWiFi::opWr32(void *ctx, volatile void *window, uint32_t off, uint32_t val)
{
	(void)ctx;
	*(volatile uint32_t *)((uintptr_t)window + off) = val;
}

uint16_t
DtvWiFi::opRd16(void *ctx, volatile void *window, uint32_t off)
{
	(void)ctx;
	return *(volatile uint16_t *)((uintptr_t)window + off);
}

void
DtvWiFi::opWr16(void *ctx, volatile void *window, uint32_t off, uint16_t val)
{
	(void)ctx;
	*(volatile uint16_t *)((uintptr_t)window + off) = val;
}

/*
 * The buffer data port, many words in one call, where the core went through opRd32 and opWr32
 * for each: one word at a time was the limit of the link, not the wire (docs/research/
 * 2026-12-28-pectin-and-malum.md, "The Wi-Fi link in detail"; Project Malum's FIFO copies
 * without a barrier per word, MIT).  Every access stays volatile, as opRd32's and opWr32's
 * are: the port is Device-nGnRE memory, and the processor keeps its accesses in program
 * order, so the words of a block need nothing between them.  ONE barrier ends the group, as
 * DtvEthernet.cpp's register ops have theirs: a read group by a load barrier, a written one
 * by a store barrier, so that the host register the core touches next (the status it waits
 * for) is not asked before the last word of the block is behind it.  The byte order is the
 * port's own, a word at a time, little-endian as before: nothing is swapped.
 */
void
DtvWiFi::opRdFifo(void *ctx, volatile void *window, uint32_t off, uint32_t *words, uint32_t count)
{
	volatile uint32_t *port = reinterpret_cast<volatile uint32_t *>((uintptr_t)window + off);

	(void)ctx;
	for (uint32_t i = 0; i < count; i++) {
		words[i] = port[0]; /* the same register, every time */
	}
	__asm__ volatile("dmb oshld" ::: "memory");
}

void
DtvWiFi::opWrFifo(void *ctx, volatile void *window, uint32_t off, const uint32_t *words,
    uint32_t count)
{
	volatile uint32_t *port = reinterpret_cast<volatile uint32_t *>((uintptr_t)window + off);

	(void)ctx;
	for (uint32_t i = 0; i < count; i++) {
		port[0] = words[i];
	}
	__asm__ volatile("dmb oshst" ::: "memory");
}

/*
 * The kernel's line.  dtv_platform_spi_irq masks a level-triggered line before the handler runs
 * and keeps it masked until dtv_platform_spi_unmask: so the shell's mask is a bookkeeping flag
 * (the line is masked whenever the handler is not running), and its unmask is the kernel's.
 */
int
DtvWiFi::opIrqArm(void *ctx)
{
	DtvWiFi *self = static_cast<DtvWiFi *>(ctx);
	int rc = dtv_platform_spi_irq(DTV_CYW_DAT1_SPI, true, interruptHandler, self);

	if (rc != 0) {
		return rc;
	}
	/* The kernel arms the line unmasked; the card does not assert DAT1 until the firmware is
	 * up and the core enables it, so nothing comes before the core asks. */
	self->fLineMasked = false;
	return 0;
}

void
DtvWiFi::opIrqMask(void *ctx)
{
	/* The line is masked by the kernel before the handler, and the core unmasks it through
	 * opIrqUnmask once the card is drained: nothing to ask the kernel here (DtvPlatform.h has
	 * no mask of its own), and the core has the host stop signalling first.  The flag says the
	 * core wants the line masked. */
	static_cast<DtvWiFi *>(ctx)->fLineMasked = true;
}

void
DtvWiFi::opIrqUnmask(void *ctx)
{
	DtvWiFi *self = static_cast<DtvWiFi *>(ctx);

	self->fLineMasked = false;
	dtv_platform_spi_unmask(DTV_CYW_DAT1_SPI);
}

void
DtvWiFi::opIrqDisarm(void *ctx)
{
	/*
	 * DtvPlatform.h has no way to disable a line for good; a level-triggered one stays masked
	 * until it is unmasked, so "disarmed" is "left masked": the core asks for no unmask after
	 * its stop (the firmware is down, its service answers ENODEV), and the card no longer
	 * asserts DAT1 once WL_REG_ON is low.  A spurious interrupt would only set the core's flag.
	 */
	static_cast<DtvWiFi *>(ctx)->fLineMasked = true;
}

/*
 * Delays: under a millisecond the busy wait of IODelay (the host's polls, 2 µs), above it a
 * sleep -- never a busy loop longer than 1 ms outside start-up.
 */
void
DtvWiFi::opSleepUs(void *ctx, uint32_t us)
{
	(void)ctx;
	if (us < 1000u) {
		IODelay(us);
	} else {
		IOSleep((us + 999u) / 1000u);
	}
}

uint64_t
DtvWiFi::opNowUs(void *ctx)
{
	uint64_t ns = 0;

	(void)ctx;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000u;
}

int
DtvWiFi::opBlob(void *ctx, const char *name, const uint8_t **bytes, uint32_t *size)
{
	const void *blob = nullptr;
	int rc;

	(void)ctx;
	rc = dtv_platform_blob(name, &blob, size);
	*bytes = static_cast<const uint8_t *>(blob);
	return rc;
}

int
DtvWiFi::opBoardRevision(void *ctx, uint32_t *revision)
{
	uint32_t value = 0;
	int rc;

	(void)ctx;
	rc = dtv_platform_fw_property(kDtvTagBoardRevision, &value, sizeof(value));
	if (rc == 0) {
		*revision = value;
	}
	return rc;
}

int
DtvWiFi::opBoardMac(void *ctx, uint8_t mac[6])
{
	uint8_t value[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
	int rc;

	(void)ctx;
	rc = dtv_platform_fw_property(kDtvTagBoardMac, value, sizeof(value));
	if (rc != 0) {
		return rc;
	}
	for (unsigned i = 0; i < 6; i++) {
		mac[i] = value[i];
	}
	return (mac[0] & 1u) == 0u && (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) != 0u
	    ? 0
	    : ENXIO;
}

void
DtvWiFi::opLog(void *ctx, const char *format, va_list ap)
{
	char line[200]; /* the core's format is at most 192 bytes, its prefix included */

	(void)ctx;
	/* One call, one line: the end of the line goes with the format, so no other thread's comes between. */
	strlcpy(line, format, sizeof(line) - 1);
	strlcat(line, "\n", sizeof(line));
	IOLogv(line, ap);
}

/* The thread's wait: until the card interrupts, work comes or us pass, whichever comes first;
 * false when the time alone ended it.  The core shortens us to its pending deadline (such as the
 * 150 ms key-install delay of Project Malum, commit 0f63300, MIT) so the timer lives here in the
 * shell and the core never sleeps. */
bool
DtvWiFi::opWaitIrq(void *ctx, uint32_t us)
{
	DtvWiFi *self = static_cast<DtvWiFi *>(ctx);
	uint64_t deadline = 0;

	clock_interval_to_deadline((uint64_t)us * 1000ull, kNanosecondScale, &deadline);
	/* The wait is declared BEFORE the flag is read: the handler takes no lock, and one that ran
	 * between a test and a sleep would be slept through until the deadline. */
	assert_wait_deadline((event_t)&self->fWake, THREAD_UNINT, deadline);
	if (__atomic_load_n(&self->fWake, __ATOMIC_ACQUIRE)) {
		thread_wakeup((event_t)&self->fWake); /* our own wait is over */
	}
	(void)thread_block(THREAD_CONTINUE_NULL);
	/* Taken in one step: a wake that comes now is either this one, and the pass that follows
	 * sees what it was for, or it stays for the next wait. */
	return __atomic_exchange_n(&self->fWake, false, __ATOMIC_ACQ_REL);
}

void
DtvWiFi::opLock(void *ctx)
{
	IOLockLock(static_cast<DtvWiFi *>(ctx)->fCoreLock);
}

void
DtvWiFi::opUnlock(void *ctx)
{
	IOLockUnlock(static_cast<DtvWiFi *>(ctx)->fCoreLock);
}

int
DtvWiFi::opRandomBytes(void *ctx, uint8_t *out, uint32_t n)
{
	(void)ctx;
	read_random(out, n); /* the kernel's generator, seeded long before a join */
	return 0;
}

/*
 * The lock of the GPIO and pin-controller words, shared with the Bluetooth driver
 * (DtvRadioPins.h).  The core takes it around each read-modify-write of the two blocks, where
 * BT_ON and WL_ON are two bits of a word; when the kext's lock could not be made the ops are
 * no-ops, and the Wi-Fi driver is then as alone as it was.
 */
void DtvWiFi::opSharedLock(void *ctx)
{
	(void)ctx;
	dtv_radio_pins_lock();
}

void DtvWiFi::opSharedUnlock(void *ctx)
{
	(void)ctx;
	dtv_radio_pins_unlock();
}

/* A network that a scan heard, for macOS (dtvwifi=2 alone): copied, nothing else. */
void DtvWiFi::opHeard(void *ctx, const struct dtv_cyw43455_heard *heard)
{
	dtv_air_heard(static_cast<DtvWiFi *>(ctx)->fAir, heard);
}

/* ---- The thread and the interrupt ----------------------------------------------------------- */

void
DtvWiFi::interruptHandler(void *context, uint32_t spi)
{
	DtvWiFi *self = static_cast<DtvWiFi *>(context);

	(void)spi;
	/* Hard interrupt context: a flag for the core, a wake for the thread, the registers
	 * untouched.  The line is masked by the kernel before this runs. */
	self->fLineMasked = true;
	dtv_cyw43455_interrupt(self->fCore);
	self->wake();
}

/* The flag before the wake: a thread on its way to sleep tests it, and would wait out the poll's
 * 100 ms.  From any thread, and from the interrupt: no lock is taken. */
void
DtvWiFi::wake()
{
	__atomic_store_n(&fWake, true, __ATOMIC_RELEASE);
	IOLockWakeup(fLock, (void *)&fWake, true);
}

/* The thread's event, for who gives it work: the interface (a frame to send), a user client (a
 * request). */
void
DtvWiFi::interfaceWake(void *ctx)
{
	static_cast<DtvWiFi *>(ctx)->wake();
}

void
DtvWiFi::threadEntry(void *argument, wait_result_t waitResult)
{
	DtvWiFi *self = static_cast<DtvWiFi *>(argument);

	(void)waitResult;
	self->run();
	IOLockLock(self->fLock);
	self->fThreadRunning = false;
	IOLockUnlock(self->fLock);
	IOLockWakeup(self->fLock, (void *)&self->fThreadRunning, true);
}

void
DtvWiFi::run()
{
	int rc = dtv_cyw43455_identify(fCore);

	if (rc != DTV_CYW43455_OK) {
		IOLog("dtv cyw43455: the chip could not be identified (%d): the driver stops\n", rc);
		(void)dtv_cyw43455_stop(fCore);
		return;
	}
	rc = dtv_cyw43455_download(fCore, fCountry[0] != 0 ? fCountry : nullptr);
	if (rc == DTV_CYW43455_ENODATA) {
		/* The core said it in one line: the payload carries no firmware. */
		(void)dtv_cyw43455_stop(fCore);
		return;
	}
	if (rc != DTV_CYW43455_OK) {
		IOLog("dtv cyw43455: the firmware could not be started (%d): the driver stops\n", rc);
		(void)dtv_cyw43455_stop(fCore);
		return;
	}
	if (fAir != nullptr) {
		runAir();
	} else {
		runInterface();
	}
}

/* After an error of dtv_cyw43455_service(): whether the card runs again.  The core says each step;
 * how often it is tried is its choice. */
bool
DtvWiFi::restartCard(int why)
{
	int rc;

	IOLog("dtv cyw43455: the card stopped answering (%d)\n", why);
	if (fStopping) {
		return false;
	}
	rc = dtv_cyw43455_restart(fCore, fCountry[0] != 0 ? fCountry : nullptr);
	if (rc != DTV_CYW43455_OK) {
		IOLog("dtv cyw43455: the card is not started again (%d): the driver stops\n", rc);
		return false;
	}
	return true;
}

/* dtvwifi=2: macOS drives the card. */
void
DtvWiFi::runAir()
{
	uint8_t *in = static_cast<uint8_t *>(IOMalloc(DTV_CYW_DATA_MAX));
	uint32_t got = 0;

	retain(); /* for good: macOS may hold objects that point to fAir and wake this one */
	if (in == nullptr || !dtv_air_start(fAir, fCore)) {
		IOLog("dtv cyw43455: macOS's Wi-Fi does not start: the driver stops\n");
		if (in != nullptr) {
			IOFree(in, DTV_CYW_DATA_MAX);
		}
		(void)dtv_cyw43455_stop(fCore);
		return;
	}
	while (!fStopping) {
		struct dtv_cyw43455_link link;
		/* It sleeps first, as below. */
		int rc = dtv_cyw43455_service(fCore);

		if (rc != DTV_CYW43455_OK) {
			/* macOS hears of the lost link before the second that a restart takes */
			(void)dtv_cyw43455_link_state(fCore, &link);
			dtv_air_lost(fAir, &link);
			if (!restartCard(rc)) {
				break;
			}
			dtv_air_back(fAir);
			continue;
		}
		while (dtv_cyw43455_receive_data(fCore, in, DTV_CYW_DATA_MAX, &got) == DTV_CYW43455_OK) {
			dtv_air_receive(fAir, in, got);
		}
		if (dtv_cyw43455_link_state(fCore, &link) == DTV_CYW43455_OK) {
			dtv_air_service(fAir, &link);
		}
	}
	/* The interface stays, as below: macOS holds it, and knows that its driver is gone. */
	dtv_air_stop(fAir);
	IOFree(in, DTV_CYW_DATA_MAX);
	(void)dtv_cyw43455_stop(fCore);
}

/* dtvwifi=1: an Ethernet card, and dtv-wifi drives. */
void
DtvWiFi::runInterface()
{
	int rc;

	/* The firmware is up and the MAC is known: the network interface, made on this thread (start()
	 * must not wait). */
	fInterface = new DtvWiFiInterface;
	if (fInterface == nullptr || !fInterface->attachWifi(fCore->mac, interfaceWake, this) ||
	    !fInterface->attach(this)) {
		IOLog("dtv cyw43455: no memory for the network interface\n");
		OSSafeReleaseNULL(fInterface);
		(void)dtv_cyw43455_stop(fCore);
		return;
	}
	if (!fInterface->start(this)) {
		IOLog("dtv cyw43455: the network interface does not start\n");
		fInterface->detach(this);
		OSSafeReleaseNULL(fInterface);
		(void)dtv_cyw43455_stop(fCore);
		return;
	}

	/* one frame to send, one received: sending may wait, receiving may not */
	uint8_t *frame = static_cast<uint8_t *>(IOMalloc(2 * DTV_CYW_DATA_MAX));
	uint8_t *in = frame + DTV_CYW_DATA_MAX;
	uint32_t len = 0, got = 0;
	bool held = false; /* frame waits for a credit of the firmware */

	while (!fStopping && frame != nullptr) {
		struct dtv_cyw43455_link link;

		/* It sleeps first, then drains the card: what it brought is passed on below, before
		 * the next sleep. */
		rc = dtv_cyw43455_service(fCore);
		if (rc != DTV_CYW43455_OK) {
			fInterface->setLinkUp(false);
			held = false;
			if (!restartCard(rc)) {
				break;
			}
			continue;
		}
		/* The frames to send.  One that finds no credit is kept for the next pass: the
		 * frame that brings the credit wakes this thread, and is drained before we are back
		 * here; one that finds the port closed is lost. */
		while (held || fInterface->dequeueTx(frame, &len)) {
			held = dtv_cyw43455_send_data(fCore, frame, len) == DTV_CYW43455_EBUSY &&
			    fCore->associated;
			if (held) {
				break;
			}
		}
		while (dtv_cyw43455_receive_data(fCore, in, DTV_CYW_DATA_MAX, &got) == DTV_CYW43455_OK) {
			fInterface->deliverRx(in, got);
		}
		if (dtv_cyw43455_link_state(fCore, &link) == DTV_CYW43455_OK) {
			fInterface->setLinkUp(link.state == DTV_CYW_LINK_UP);
		}
	}
	if (frame != nullptr) {
		IOFree(frame, 2 * DTV_CYW_DATA_MAX);
	}
	/* The interface stays, its link down: the BSD stack holds it, and a frame it still gives is
	 * dropped in the queue, which touches neither the core nor the card. */
	fInterface->setLinkUp(false);
	(void)dtv_cyw43455_stop(fCore);
}

/* ---- IOService ------------------------------------------------------------------------------- */

bool
DtvWiFi::start(IOService *provider)
{
	int enabled = 0;
	int quiet = 0;

	if (!PE_parse_boot_argn("dtvwifi", &enabled, sizeof(enabled)) ||
	    (enabled != 1 && enabled != 2)) {
		return false; /* off by default: nothing is logged */
	}
	if (!IOService::start(provider)) {
		IOLog("dtv cyw43455: IOService::start failed\n");
		return false;
	}
	char country[4] = {};
	if (PE_parse_boot_arg_str("dtvwifi_country", country, sizeof(country))) {
		if (strlen(country) == 2 && country[0] >= 'A' && country[0] <= 'Z' && country[1] >= 'A' &&
		    country[1] <= 'Z') {
			fCountry[0] = country[0];
			fCountry[1] = country[1];
			IOLog("dtv cyw43455: country %c%c (dtvwifi_country)\n", country[0], country[1]);
		} else {
			IOLog("dtv cyw43455: dtvwifi_country %s is not two capital letters: the NVRAM's "
			    "country is kept\n",
			    country);
		}
	}
	/* dtvquiet=1, off by default: read here in the shell and given to the core as config
	 * (the core never calls the kernel); the kernel's own lines are osfmk/kern/dtv_quiet.c's.
	 * A scan then logs one line with the count and no bss line. */
	if (PE_parse_boot_argn("dtvquiet", &quiet, sizeof(quiet)) && quiet != 0) {
		IOLog("dtv cyw43455: dtvquiet=1: one line per scan with the count, no bss line\n");
	}
	/*
	 * dtvwifi_ddr=0 keeps the link at 50 MHz high speed (SDR25).  Absent, or any other
	 * value, asks for DDR50: 400 Mbit/s before overhead, the one faster mode the board
	 * allows (DTS bcm2712-rpi-5-b.dts: sd-uhs-ddr50).  The core uses it only when the card
	 * and the host offer it, and after it has moved 64 KiB of patterns each way through the
	 * chip's RAM and compared every byte; at the first fault the link is back to high speed,
	 * and a chip that failed once is not asked again until the machine restarts.  One line of
	 * the core's says the mode in use.  On the board: m27-ssd-24.
	 */
	int ddr = 1;
	if (PE_parse_boot_argn("dtvwifi_ddr", &ddr, sizeof(ddr)) && ddr == 0) {
		IOLog("dtv cyw43455: dtvwifi_ddr=0: the link is not asked for DDR50\n");
	}

	/* The core's state and buffers: plain kernel memory, no bus master reaches them (the
	 * header).  The state is zeroed: the core's contract. */
	fCore = static_cast<struct dtv_cyw43455 *>(IOMalloc(sizeof(*fCore)));
	fRx = static_cast<uint8_t *>(IOMalloc(DTV_CYW_BUF_RX));
	fTx = static_cast<uint8_t *>(IOMalloc(DTV_CYW_BUF_TX));
	fGlom = static_cast<uint8_t *>(IOMalloc(DTV_CYW_BUF_GLOM));
	fChunk = static_cast<uint8_t *>(IOMalloc(DTV_CYW_BUF_CHUNK));
	fData = static_cast<uint8_t *>(IOMalloc(DTV_CYW_BUF_DATA));
	fLock = IOLockAlloc();
	fCoreLock = IOLockAlloc();
	if (fCore == nullptr || fRx == nullptr || fTx == nullptr || fGlom == nullptr ||
	    fChunk == nullptr || fData == nullptr || fLock == nullptr || fCoreLock == nullptr) {
		IOLog("dtv cyw43455: no memory for the core\n");
		return false;
	}
	bzero(fCore, sizeof(*fCore));
	if (enabled == 2) {
		fAir = dtv_air_create(interfaceWake, this);
		if (fAir == nullptr) {
			IOLog("dtv cyw43455: no memory for macOS's Wi-Fi\n");
			return false;
		}
	}
	static const struct dtv_cyw43455_ops ops = {
		opMap,   opRd32, opWr32,      opRd16,     opWr16,     opRdFifo, opWrFifo, opIrqArm,
		opIrqMask, opIrqUnmask, opIrqDisarm, opSleepUs, opNowUs, opBlob, opBoardRevision,
		opBoardMac, opLog,   opWaitIrq,   opLock,     opUnlock,   opRandomBytes,
		opSharedLock, opSharedUnlock, nullptr,
	};
	fOps = ops;
	if (fAir != nullptr) {
		fOps.heard = opHeard;
	}
	if (dtv_cyw43455_init(fCore, &fOps, this, fRx, fTx, fGlom, fChunk, fData) != DTV_CYW43455_OK) {
		IOLog("dtv cyw43455: the core's buffers were refused\n");
		return false;
	}
	fCore->quiet = quiet != 0; /* the config the shell read above, before the thread runs */
	fCore->managed = fAir != nullptr;
	fCore->ddr50_asked = ddr != 0; /* dtvwifi_ddr=0 alone keeps high speed; absent asks */
	/* In the power plane, so that systemWillShutdown comes at a power off. */
	joinPMtree(this);
	setName("DtvWiFi");
	registerService();

	/* The thread: start() never waits.  The flag is set before the thread exists: the thread
	 * may end (a chip that is not there) before start() returns. */
	thread_t thread = THREAD_NULL;
	fThreadRunning = true;
	kern_return_t kr = kernel_thread_start(threadEntry, this, &thread);
	if (kr != KERN_SUCCESS) {
		fThreadRunning = false;
		IOLog("dtv cyw43455: the thread could not be started (%d)\n", kr);
		return false;
	}
	thread_set_thread_name(thread, "dtv_cyw43455");
	thread_deallocate(thread);
	IOLog("dtv cyw43455: started (dtvwifi=%d), the bring-up runs on its own thread\n", enabled);
	return true;
}

/*
 * Ends the thread: the flag, the wake, then a bounded wait for the thread to have stopped the
 * core itself -- the core's stop talks to the card, and only the thread may: a stop from
 * another thread would race the service pass in progress.  Answers whether the thread ended.
 */
bool
DtvWiFi::stopThread()
{
	uint64_t deadline = 0;

	fStopping = true;
	wake();
	if (!fThreadRunning) {
		return true;
	}
	clock_interval_to_deadline(kDtvStopMs, kMillisecondScale, &deadline);
	IOLockLock(fLock);
	while (fThreadRunning) {
		if (IOLockSleepDeadline(fLock, (void *)&fThreadRunning, deadline, THREAD_UNINT) ==
		    THREAD_TIMED_OUT) {
			break;
		}
	}
	bool ended = !fThreadRunning;
	IOLockUnlock(fLock);
	if (!ended) {
		IOLog("dtv cyw43455: the thread did not stop in %u ms\n", kDtvStopMs);
	}
	return ended;
}

void
DtvWiFi::stop(IOService *provider)
{
	(void)stopThread();
	IOService::stop(provider);
}

void
DtvWiFi::systemWillShutdown(IOOptionBits specifier)
{
	/*
	 * The radio off and the chip held in reset before the power goes (step 6).  The thread
	 * stops the core: the radio off through the firmware, WL_REG_ON low.  If it cannot (the
	 * card is gone), the stop still drops WL_REG_ON, which holds the chip in reset whatever the
	 * firmware said.  The acknowledgement follows, never before.
	 */
	if (fCore != nullptr) {
		if (!stopThread()) {
			(void)dtv_cyw43455_stop(fCore); /* the thread is past helping: the reset alone */
		}
	}
	IOLog("dtv cyw43455: system will shut down: the radio is off and the chip in reset\n");
	IOService::systemWillShutdown(specifier);
}

IOReturn
DtvWiFi::newUserClient(task_t owningTask, void *securityToken, UInt32 type,
    OSDictionary *properties, IOUserClient **handler)
{
	DtvWiFiUserClient *client;

	if (fCore == nullptr || !fCore->firmware_up) {
		return kIOReturnNotReady;
	}
	client = new DtvWiFiUserClient;
	if (client == nullptr) {
		return kIOReturnNoMemory;
	}
	if (!client->initWithTask(owningTask, securityToken, type, properties)) {
		client->release();
		return kIOReturnNotPrivileged;
	}
	client->setOwner(this, fCore, interfaceWake);
	if (!client->attach(this)) {
		client->release();
		return kIOReturnError;
	}
	if (!client->start(this)) {
		client->detach(this);
		client->release();
		return kIOReturnError;
	}
	*handler = client;
	return kIOReturnSuccess;
}

void
DtvWiFi::free()
{
	OSSafeReleaseNULL(fInterface);
	dtv_air_free(fAir);
	if (fLock != nullptr) {
		IOLockFree(fLock);
	}
	if (fCoreLock != nullptr) {
		IOLockFree(fCoreLock);
	}
	if (fCore != nullptr) {
		IOFree(fCore, sizeof(*fCore));
	}
	if (fRx != nullptr) {
		IOFree(fRx, DTV_CYW_BUF_RX);
	}
	if (fTx != nullptr) {
		IOFree(fTx, DTV_CYW_BUF_TX);
	}
	if (fGlom != nullptr) {
		IOFree(fGlom, DTV_CYW_BUF_GLOM);
	}
	if (fChunk != nullptr) {
		IOFree(fChunk, DTV_CYW_BUF_CHUNK);
	}
	if (fData != nullptr) {
		IOFree(fData, DTV_CYW_BUF_DATA);
	}
	IOService::free();
}
