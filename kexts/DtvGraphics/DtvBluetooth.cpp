/*
 * DtvBluetooth: the Bluetooth half of the Raspberry Pi 5's CYW43455, on BCM2712's UARTA.  The
 * device logic is kexts/DtvGraphics/dtv_bt.c, tested on the host over the fake of
 * tests/bt_host.c; this class is its shell: the IOKit object macOS's own bluetoothd and BlueTool
 * find, as they find a Mac's controller that is on a UART -- an IORS232SerialStreamSync named
 * BLTH (Apple's family, com.apple.iokit.IOSerialFamily, declared by the header tools/kexthdr
 * generates into build/kexts/gen/), whose IOSerialBSDClient makes /dev/cu.BLTH.  bluetoothd opens
 * that device for its H4 transport and BlueTool for its firmware probe
 * (docs/research/2026-12-24-bluetooth.md).
 *
 * What the shell gives the core:
 *   - the three register windows, mapped with dtv_platform_map (Device-nGnRE: the UART, the pin
 *     controller and the GPIO controller), the last two's words changed under the lock the Wi-Fi
 *     driver shares (DtvRadioPins.h);
 *   - the interrupt of UARTA, GIC SPI 276 through dtv_platform_spi_irq, level-triggered: the kernel
 *     masks the line before the handler runs, the handler takes the UART's spin lock bare and
 *     moves the FIFOs (dtv_bt_interrupt_locked), and the thread unmasks the line once it has
 *     looked (dtv_bt_service); under it the thread's own clock is the safety net;
 *   - the firmware through dtv_platform_blob ("cyw43455-bt", the .hcd of the payload), and the
 *     board's revision and MAC through the firmware's property channel (the pins of the stepping,
 *     the address);
 *   - one thread of the core's own: start() only parses the boot argument, allocates and starts
 *     the thread (the matching thread that brings the root disk must not wait).  The thread brings
 *     the half up, then publishes the port and moves the bytes between the UART and the rings the
 *     clients see; a client that opens or closes the port asks it to, so that the core is always
 *     called from one thread.
 *
 * The port is the family's protocol (DtvSerialOps.h), after Project Malum's (MIT): the acquired
 * and active flags, a receive ring and a transmit ring for the clients, and the waits they make
 * on their own threads, each interruptible (Malum 24dd0f7: one that is not makes a killed process
 * spin).  A write that finds the ring full waits for the chip at most kDtvTxWaitMs; a client that
 * waits for its open waits for the core's own bound.  A flush or a close falls into the middle of
 * a packet of which the chip, or the client, has had the start: what is dropped then ends between
 * two packets, and a reader that gives room back wakes the thread (Pectin 9339450 and 122fbc9,
 * MIT).
 *
 * Without the boot argument dtvbt=1 the class logs nothing and does not start.  Without the
 * firmware in the payload, or with a chip that does not answer, the core says it once and the
 * thread ends: no port, and the desktop as it was without Bluetooth.
 *
 * No log line per packet, and no name, address or key in one: lengths, counts, and the vendor
 * part of the board's own address.
 *
 * The log strings keep at least one constant in __TEXT: ld -kext -segaddr asserts when __TEXT is
 * empty (ADR 0020).
 */
#include "DtvPlatform.h"
#include "DtvRadioPins.h"
#include "DtvSerialOps.h"
#include "IORS232SerialStreamSync.h"
#include "dtv_bt.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSDictionary.h>
#include <mach/thread_policy.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/proc.h>

/* How long stop() and systemWillShutdown() wait for the thread. */
static const uint32_t kDtvStopMs = 3000;
/* A write that finds the transmit ring full waits that long for the chip. */
static const uint32_t kDtvTxWaitMs = 5000;
/* A client waits that long for its open: the core's own bound (a resynchronisation, or the
 * firmware again) is under it. */
static const uint32_t kDtvOpenWaitMs = 30000;
/* The rings the clients see, as Project Malum's: 16 KiB received, 8 KiB to send. */
static const uint32_t kRxRing = 16384;
static const uint32_t kTxRing = 8192;
/* What one pass moves between the core's rings and the clients', and what the receive ring must
 * have room for: two events (dtv_bt_take_rx) and a chunk. */
static const uint32_t kChunk = 1024;
static const uint32_t kRxFloor = 2u * DTV_BT_PACKET_MAX + kChunk;
/* The most a pass takes from the core in one go: more turns than its ring of 16 KiB needs. */
static const uint32_t kRxTurns = 64;
/* How long the thread gives the core's ring to take the end of a packet of a client that left. */
static const uint32_t kDtvFinishMs = 20;
/* The counters are published that often at the most, and only when a byte moved. */
static const uint64_t kStatsUs = 2000000;

/* The board's facts through the VideoCore firmware's property channel (channel 8), as DtvWiFi
 * asks for them: the board revision (tag 0x00010002, a word) and its MAC (0x00010003, 6 bytes in
 * an 8-byte buffer). */
static const uint32_t kDtvTagBoardRevision = 0x00010002u;
static const uint32_t kDtvTagBoardMac = 0x00010003u;

/* The IOReturn of a slot, as the uint64_t the generated header gives it: the caller reads a
 * 32-bit code. */
static uint64_t result(IOReturn code)
{
	return (uint64_t)(uint32_t)code;
}

class DtvBluetooth : public IORS232SerialStreamSync
{
	OSDeclareDefaultStructors(DtvBluetooth);

	struct dtv_bt *fCore = nullptr;
	uint8_t *fRx = nullptr; /* the clients' receive ring: what the thread took from the core */
	uint8_t *fTx = nullptr; /* the clients' transmit ring: what the core has not taken yet */
	uint8_t *fChunk = nullptr;
	IOLock *fLock = nullptr;     /* the thread's end and its wake */
	IOLock *fPortLock = nullptr; /* the port: its flags, the clients' rings, their waits */
	IOSimpleLock *fHwLock =
	    nullptr; /* the UART and the core's rings: the thread, the handler bare */
	IOInterruptState fHwState = 0; /* the thread's interrupts before it took fHwLock */
	/* ---- under fPortLock ---- */
	uint32_t fRxHead = 0, fRxTail = 0, fTxHead = 0, fTxTail = 0;
	struct dtv_bt_h4 fRxEdge = {}; /* what entered the receive ring: is it inside a packet? */
	struct dtv_bt_h4 fTxEdge = {}; /* the same of what left the transmit ring for the core */
	bool fRxSkip = false;	       /* a flush cut a packet: the rest of it is dropped too */
	uint32_t fState = DTV_SERIAL_S_INITIAL;
	uint32_t fBaud =
	    DTV_BT_BAUD_HIGH;	 /* as the family reports it: the port does not change it */
	uint32_t fDataSize = 16; /* 8 bits in half-bit units */
	uint32_t fParity = 1;	 /* PD_RS232_PARITY_NONE */
	uint32_t fStopBits = 2;	 /* 1 stop bit in half-bit units */
	uint32_t fFlowControl = 0;
	uint32_t fLatency = 0;
	uint8_t fXon = 0x11;
	uint8_t fXoff = 0x13;
	bool fAcquired = false;
	bool fActive = false;
	bool fPreparing = false; /* the thread is resynchronising the chip for an open */
	volatile bool fOpenRequest = false;
	volatile bool fCloseRequest = false;
	int fOpenResult = 0;
	bool fStallAnnounced = false;
	uint64_t fStatsAtUs = 0;
	/* ---- the thread's ---- */
	bool fPublished = false;
	volatile bool fStopping = false;
	volatile bool fThreadRunning = false;
	volatile bool fWake = false; /* the thread's event: the interrupt, a client, the stop */

	static void threadEntry(void *argument, wait_result_t waitResult);
	static void interruptHandler(void *context, uint32_t spi);
	void run();
	void pass(bool timedOut);
	uint32_t takeTx(uint32_t waiting);
	void finishTx();
	bool stopThread();
	void wakeWorker();
	void waitWorker(uint32_t us, bool *timedOut);
	void publish();
	void publishStats();
	void publishAddress();

	/* The ops of the core. */
	static volatile void *opMap(void *ctx, uint64_t phys, uint32_t size);
	static uint32_t opRd32(void *ctx, volatile void *window, uint32_t off);
	static void opWr32(void *ctx, volatile void *window, uint32_t off, uint32_t val);
	static void opSharedLock(void *ctx);
	static void opSharedUnlock(void *ctx);
	static void opHwLock(void *ctx);
	static void opHwUnlock(void *ctx);
	static int opIrqArm(void *ctx);
	static void opIrqUnmask(void *ctx);
	static int opBlob(void *ctx, const char *name, const uint8_t **bytes, uint32_t *size);
	static int opBoardRevision(void *ctx, uint32_t *revision);
	static int opBoardMac(void *ctx, uint8_t mac[6]);
	static void opSleepUs(void *ctx, uint32_t us);
	static uint64_t opNowUs(void *ctx);
	static void opLog(void *ctx, const char *format, va_list ap);

	/* The port, under fPortLock. */
	void clearRings();
	bool rxTaken(uint32_t n);
	void rxDiscard();
	void txDiscard();
	void txUpdateState();
	void wakeState();

      public:
	bool attach(IOService *provider) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free() APPLE_KEXT_OVERRIDE;
	void systemWillShutdown(IOOptionBits specifier) APPLE_KEXT_OVERRIDE;

	/* The slots with a body of ours, as the generated header names them
	 * (kc-vma2-27.2.1.bin): IOSerialStreamSync's twelve functions of the port's protocol. */
	uint64_t __kexthdr_slot_272(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE; /* acquirePort(bool) */
	uint64_t __kexthdr_slot_273(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE; /* releasePort() */
	uint64_t __kexthdr_slot_274(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE; /* setState(state, mask) */
	uint64_t __kexthdr_slot_275(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE; /* getState() */
	uint64_t __kexthdr_slot_276(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE; /* watchState(state*, mask) */
	uint64_t __kexthdr_slot_277(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE; /* nextEvent() */
	uint64_t __kexthdr_slot_278(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE; /* executeEvent(event, data) */
	uint64_t __kexthdr_slot_279(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE; /* requestEvent(event, data*) */
	uint64_t
	__kexthdr_slot_280(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
			   uint64_t) APPLE_KEXT_OVERRIDE; /* enqueueEvent(event, data, sleep) */
	uint64_t
	__kexthdr_slot_281(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
			   uint64_t) APPLE_KEXT_OVERRIDE; /* dequeueEvent(event*, data*, sleep) */
	uint64_t __kexthdr_slot_282(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t)
	    APPLE_KEXT_OVERRIDE; /* enqueueData(buf, size, count*, sleep) */
	uint64_t
	__kexthdr_slot_283(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
			   uint64_t) APPLE_KEXT_OVERRIDE; /* dequeueData(buf, size, count*, min) */
};

OSDefineMetaClassAndStructors(DtvBluetooth, IORS232SerialStreamSync);

/* ---- The ops -------------------------------------------------------------------------------- */

volatile void *DtvBluetooth::opMap(void *ctx, uint64_t phys, uint32_t size)
{
	(void)ctx;
	return dtv_platform_map(phys, size);
}

uint32_t DtvBluetooth::opRd32(void *ctx, volatile void *window, uint32_t off)
{
	(void)ctx;
	return *(volatile uint32_t *)((uintptr_t)window + off);
}

void DtvBluetooth::opWr32(void *ctx, volatile void *window, uint32_t off, uint32_t val)
{
	(void)ctx;
	*(volatile uint32_t *)((uintptr_t)window + off) = val;
}

void DtvBluetooth::opSharedLock(void *ctx)
{
	(void)ctx;
	dtv_radio_pins_lock();
}

void DtvBluetooth::opSharedUnlock(void *ctx)
{
	(void)ctx;
	dtv_radio_pins_unlock();
}

/*
 * The UART's spin lock on the thread: with the interrupts of this processor disabled, so that
 * the handler cannot find it taken by the very thread it pre-empted.  The state is the thread's
 * own: the core is called from this thread alone, and the handler takes the lock bare.
 */
void DtvBluetooth::opHwLock(void *ctx)
{
	DtvBluetooth *self = static_cast<DtvBluetooth *>(ctx);

	self->fHwState = IOSimpleLockLockDisableInterrupt(self->fHwLock);
}

void DtvBluetooth::opHwUnlock(void *ctx)
{
	DtvBluetooth *self = static_cast<DtvBluetooth *>(ctx);

	IOSimpleLockUnlockEnableInterrupt(self->fHwLock, self->fHwState);
}

/*
 * The kernel's line.  dtv_platform_spi_irq masks a level-triggered line before the handler runs
 * and keeps it masked until dtv_platform_spi_unmask, which the core asks for from its thread:
 * the handler leaves the line masked whatever it found.
 */
int DtvBluetooth::opIrqArm(void *ctx)
{
	return dtv_platform_spi_irq(DTV_BT_SPI, true, interruptHandler, ctx);
}

void DtvBluetooth::opIrqUnmask(void *ctx)
{
	(void)ctx;
	dtv_platform_spi_unmask(DTV_BT_SPI);
}

int DtvBluetooth::opBlob(void *ctx, const char *name, const uint8_t **bytes, uint32_t *size)
{
	const void *blob = nullptr;
	int rc;

	(void)ctx;
	rc = dtv_platform_blob(name, &blob, size);
	*bytes = static_cast<const uint8_t *>(blob);
	return rc;
}

int DtvBluetooth::opBoardRevision(void *ctx, uint32_t *revision)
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

int DtvBluetooth::opBoardMac(void *ctx, uint8_t mac[6])
{
	uint8_t value[8] = {0, 0, 0, 0, 0, 0, 0, 0};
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

/* Delays: under a millisecond the busy wait of IODelay (the polls of the bring-up), above it a
 * sleep -- never a busy loop longer than 1 ms. */
void DtvBluetooth::opSleepUs(void *ctx, uint32_t us)
{
	(void)ctx;
	if (us < 1000u) {
		IODelay(us);
	} else {
		IOSleep((us + 999u) / 1000u);
	}
}

uint64_t DtvBluetooth::opNowUs(void *ctx)
{
	uint64_t ns = 0;

	(void)ctx;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000u;
}

void DtvBluetooth::opLog(void *ctx, const char *format, va_list ap)
{
	char line[200]; /* the core's format is at most 192 bytes, its prefix included */

	(void)ctx;
	/* One call, one line: the end of the line goes with the format, so no other thread's comes
	 * between. */
	strlcpy(line, format, sizeof(line) - 1);
	strlcat(line, "\n", sizeof(line));
	IOLogv(line, ap);
}

/* ---- The thread and the interrupt ----------------------------------------------------------- */

void DtvBluetooth::interruptHandler(void *context, uint32_t spi)
{
	DtvBluetooth *self = static_cast<DtvBluetooth *>(context);

	(void)spi;
	/* Hard interrupt context: the UART's lock bare, the FIFOs moved.  The line is masked by
	 * the kernel; the core gives it back itself when the UART is quiet, and leaves it for the
	 * thread otherwise.  No log, no other lock: the thread does the rest. */
	bool wake = true;
	if (self->fCore != nullptr) {
		IOSimpleLockLock(self->fHwLock);
		wake = dtv_bt_interrupt_locked(self->fCore);
		IOSimpleLockUnlock(self->fHwLock);
	}
	/* before the wake: a thread on its way to sleep tests it, and would wait out its poll */
	if (wake) {
		self->fWake = true;
		IOLockWakeup(self->fLock, (void *)&self->fWake, true);
	}
}

void DtvBluetooth::wakeWorker()
{
	fWake = true;
	IOLockWakeup(fLock, (void *)&fWake, true);
}

/* The thread's wait: until a wake or us pass, whichever comes first.  The wait is declared
 * BEFORE the flag is read: whoever wakes takes no lock, and a wake that ran between a test and
 * the sleep would be slept through until the deadline. */
void DtvBluetooth::waitWorker(uint32_t us, bool *timedOut)
{
	uint64_t deadline = 0;

	clock_interval_to_deadline(us, kMicrosecondScale,
				   &deadline); /* its interval is 32 bits: the most is a second */
	assert_wait_deadline((event_t)&fWake, THREAD_UNINT, deadline);
	if (fWake) {
		thread_wakeup((event_t)&fWake); /* our own wait is over */
	}
	*timedOut = thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT;
	fWake = false;
}

/*
 * As the Ethernet and Wi-Fi threads (Project Malum 8525462, MIT): the time-constraint policy,
 * every 2 ms up to 500 us of processor, so that a mouse or a headset does not wait for a time
 * slice behind a busy desktop.  XNU demotes a thread that overruns its budget: it costs nothing.
 */
static void makeRealTime()
{
	thread_time_constraint_policy_data_t policy;
	uint64_t period = 0, computation = 0;

	nanoseconds_to_absolutetime(2000ull * 1000ull * 1000ull, &period);
	nanoseconds_to_absolutetime(500ull * 1000ull * 1000ull, &computation);
	policy.period = (uint32_t)period;
	policy.computation = (uint32_t)computation;
	policy.constraint = (uint32_t)period;
	policy.preemptible = 1;
	(void)thread_policy_set(current_thread(), THREAD_TIME_CONSTRAINT_POLICY,
				(thread_policy_t)&policy, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
}

void DtvBluetooth::threadEntry(void *argument, wait_result_t waitResult)
{
	DtvBluetooth *self = static_cast<DtvBluetooth *>(argument);

	(void)waitResult;
	self->run();
	IOLockLock(self->fLock);
	self->fThreadRunning = false;
	IOLockUnlock(self->fLock);
	IOLockWakeup(self->fLock, (void *)&self->fThreadRunning, true);
}

/* The board's Bluetooth address, where BlueTool -A reads it: the device tree's node named
 * bluetooth (tools.payload pack --bluetooth; docs/research/2026-12-24-bluetooth.md).  Without
 * the node, one line: the chip has the address, BlueTool would choose another of its own. */
void DtvBluetooth::publishAddress()
{
	OSDictionary *match = IOService::nameMatching("bluetooth");
	IOService *nub;
	uint8_t address[6];

	if (match == nullptr) {
		return;
	}
	nub = IOService::copyMatchingService(match);
	match->release();
	if (nub == nullptr) {
		IOLog("dtv bt: the device tree has no node named bluetooth (tools.payload pack "
		      "--bluetooth): bluetoothd picks its transport from the port BLTH alone\n");
		return;
	}
	/* most significant byte first, as a device tree gives an address */
	for (unsigned i = 0; i < 6u; i++) {
		address[i] = fCore->address[i];
	}
	nub->setProperty("local-mac-address", address, sizeof(address));
	nub->release();
}

/* The counters of the link, for ioreg: counts and lengths, nothing of a device. */
void DtvBluetooth::publishStats()
{
	struct dtv_bt_stats stats;
	IOInterruptState state;

	state = IOSimpleLockLockDisableInterrupt(fHwLock);
	stats = fCore->stats;
	IOSimpleLockUnlockEnableInterrupt(fHwLock, state);
	setProperty("DtvBtStats", &stats, sizeof(stats));
}

void DtvBluetooth::publish()
{
	/* The stream's name and the two properties of the family that IOSerialBSDClient makes
	 * /dev/cu.BLTH and /dev/tty.BLTH of, as on a Mac whose controller is on its UART:
	 * bluetoothd looks for a service named BLTH and opens the device; BlueTool opens the
	 * device. */
	setName("BLTH");
	setProperty("IOTTYBaseName", "BLTH");
	setProperty("IOTTYSuffix", "");
	/* what the bring-up learned: versions and counts, nothing of a device */
	setProperty("DtvBtFifo", (unsigned long long)fCore->fifo, 32);
	setProperty("DtvBtInterruptDriven", fCore->interrupts);
	setProperty("DtvBtHciVersion", (unsigned long long)fCore->version.hci_version, 8);
	setProperty("DtvBtHciRevision", (unsigned long long)fCore->version.hci_revision, 16);
	setProperty("DtvBtManufacturer", (unsigned long long)fCore->version.manufacturer, 16);
	setProperty("DtvBtLmpSubversion", (unsigned long long)fCore->version.lmp_subversion, 16);
	setProperty("DtvBtFirmwareBytes", (unsigned long long)fCore->version.hcd_bytes, 32);
	setProperty("DtvBtFirmwareRecords", (unsigned long long)fCore->version.hcd_records, 32);
	setProperty("DtvBtLeFeatures", (unsigned long long)fCore->version.le_features, 32);
	setProperty("DtvBtScoRoute", (unsigned long long)fCore->version.sco_route, 8);
	setProperty("DtvBtAddressSource", fCore->address_source == DTV_BT_ADDRESS_BOARD
					      ? "the Ethernet port's, plus two"
					      : "local");
	publishAddress();
	publishStats();
}

/* ---- The port, under fPortLock --------------------------------------------------------------- */

void DtvBluetooth::clearRings()
{
	fRxHead = fRxTail = 0;
	fTxHead = fTxTail = 0;
	fRxEdge = {};
	fTxEdge = {};
	fRxSkip = false;
	fState |= DTV_SERIAL_S_TXQ_EMPTY | DTV_SERIAL_S_TXQ_LOW_WATER | DTV_SERIAL_S_RXQ_EMPTY;
	fState &= ~(DTV_SERIAL_S_RXQ_FULL | DTV_SERIAL_S_RXQ_HIGH_WATER | DTV_SERIAL_S_TXQ_FULL |
		    DTV_SERIAL_S_TXQ_HIGH_WATER | DTV_SERIAL_S_TX_BUSY);
}

/* The client read n bytes.  True when that gives the ring the room the thread stopped for: it left
 * the rest in the core, the UART's interrupts may be off for it, and only its clock would bring it
 * back (Pectin 122fbc9, MIT). */
bool DtvBluetooth::rxTaken(uint32_t n)
{
	bool stopped = kRxRing - (fRxTail - fRxHead) < kRxFloor;

	fRxHead += n;
	return stopped && kRxRing - (fRxTail - fRxHead) >= kRxFloor;
}

/* What was received and not read, dropped; with it the rest of a packet that is still arriving,
 * which the client would read as the start of one. */
void DtvBluetooth::rxDiscard()
{
	fRxHead = fRxTail;
	fRxSkip = fRxSkip || fRxEdge.type != 0u || fRxEdge.left != 0u;
	fState |= DTV_SERIAL_S_RXQ_EMPTY;
	fState &= ~(DTV_SERIAL_S_RXQ_FULL | DTV_SERIAL_S_RXQ_HIGH_WATER);
}

/* What is queued and not sent, dropped; but the end of a packet whose start the core has: the chip
 * would take the next command for it. */
void DtvBluetooth::txDiscard()
{
	fTxTail = fTxHead + dtv_bt_rest(&fTxEdge, fTx, kTxRing, fTxHead, fTxTail - fTxHead);
	txUpdateState();
}

/* The state of the transmit queue, and who waits for room or for its end. */
void DtvBluetooth::txUpdateState()
{
	uint32_t count = fTxTail - fTxHead;

	if (count == 0) {
		fState |= DTV_SERIAL_S_TXQ_EMPTY | DTV_SERIAL_S_TXQ_LOW_WATER;
		fState &=
		    ~(DTV_SERIAL_S_TXQ_FULL | DTV_SERIAL_S_TXQ_HIGH_WATER | DTV_SERIAL_S_TX_BUSY);
		IOLockWakeup(fPortLock, (void *)&fState, false);
	} else {
		fState &= ~DTV_SERIAL_S_TXQ_EMPTY;
		if (count < kTxRing / 4u) {
			fState |= DTV_SERIAL_S_TXQ_LOW_WATER;
		} else {
			fState &= ~DTV_SERIAL_S_TXQ_LOW_WATER;
		}
		if (count >= kTxRing) {
			fState |= DTV_SERIAL_S_TXQ_FULL;
		} else {
			fState &= ~DTV_SERIAL_S_TXQ_FULL;
		}
		fState |= DTV_SERIAL_S_TX_BUSY;
	}
	if (count < kTxRing) {
		IOLockWakeup(fPortLock, (void *)&fTxTail, false);
	}
}

void DtvBluetooth::wakeState()
{
	IOLockWakeup(fPortLock, (void *)&fState, false);
	IOLockWakeup(fPortLock, (void *)&fRxTail, false);
	IOLockWakeup(fPortLock, (void *)&fTxTail, false);
}

/* ---- The thread ------------------------------------------------------------------------------ */

/* Takes up to `waiting` bytes of the clients' transmit ring, gives them to the core, and answers
 * how many it took: fewer when the core's ring has little room. */
uint32_t DtvBluetooth::takeTx(uint32_t waiting)
{
	uint32_t n;

	if (fCore->run != DTV_BT_RUNNING) {
		return 0;
	}
	n = dtv_bt_tx_room(fCore);
	if (n > kChunk) {
		n = kChunk;
	}
	if (n > waiting) {
		n = waiting;
	}
	if (n == 0) {
		return 0;
	}
	IOLockLock(fPortLock);
	if (n > fTxTail - fTxHead) {
		n = fTxTail - fTxHead; /* flushed since it was counted */
	}
	for (uint32_t i = 0; i < n; i++) {
		fChunk[i] = fTx[fTxHead & (kTxRing - 1u)];
		(void)dtv_bt_follow(&fTxEdge, fChunk[i]);
		fTxHead++;
	}
	IOLockUnlock(fPortLock);
	/* Only this thread fills the core's ring and only its FIFO empties it: the room only grew
	 * since it was read, and the core takes all n. */
	return dtv_bt_put_tx(fCore, fChunk, n);
}

/* The end of a packet that a client left queued when it closed the port (txDiscard), to the core,
 * whose close then sees it out. */
void DtvBluetooth::finishTx()
{
	for (uint32_t ms = 0; fTxTail != fTxHead && ms < kDtvFinishMs; ms++) {
		if (takeTx(fTxTail - fTxHead) == 0) {
			IOSleep(1); /* the core's ring empties at 300 bytes a millisecond */
		}
	}
}

/*
 * One pass of the thread: what a client asked (the port opened or closed: the thread alone talks
 * to the chip), then, while a client holds the port, the UART's FIFOs and the core's rings (the
 * poll under the interrupt, and the unmask of the line), what the chip sent to the clients' ring,
 * and what they sent to the core.  Nothing waits in it.  `timedOut` says that the thread's last
 * wait ended by its clock and not by a wake: the core counts the work an interrupt should have
 * brought.
 */
void DtvBluetooth::pass(bool timedOut)
{
	bool moved = false, serving;
	uint32_t n, room;

	IOLockLock(fPortLock);
	if (fCloseRequest) {
		fCloseRequest = false;
		IOLockUnlock(fPortLock);
		finishTx();
		dtv_bt_close(fCore);
		IOLockLock(fPortLock);
		IOLockWakeup(fPortLock, (void *)&fCloseRequest, true);
	}
	if (fOpenRequest) {
		fOpenRequest = false;
		fPreparing = true;
		IOLockUnlock(fPortLock);
		fOpenResult = dtv_bt_open(fCore);
		IOLockLock(fPortLock);
		fPreparing = false;
		IOLockWakeup(fPortLock, (void *)&fOpenResult, true);
	}
	serving = fAcquired && fActive && !fPreparing;
	IOLockUnlock(fPortLock);
	if (!serving) {
		return;
	}

	if (dtv_bt_service(fCore, timedOut)) {
		moved = true;
	}

	/* Received: as much as the clients' ring has room for, and a whole event more.  Until the
	 * core has no more: a chunk is about 500 bytes, and what is left would wait for the next
	 * wake.  Without room, the client that reads wakes the thread. */
	for (uint32_t turn = 0; turn < kRxTurns; turn++) {
		room = kRxRing - (fRxTail - fRxHead);
		n = room >= kRxFloor ? dtv_bt_take_rx(fCore, fChunk, kChunk) : 0;
		if (n == 0) {
			break;
		}
		IOLockLock(fPortLock);
		for (uint32_t i = 0; i < n; i++) {
			bool skip = fRxSkip;

			if (dtv_bt_follow(&fRxEdge, fChunk[i])) {
				fRxSkip = false; /* the packet that a flush cut ends here */
			}
			if (!skip) {
				fRx[fRxTail & (kRxRing - 1u)] = fChunk[i];
				fRxTail++;
			}
		}
		if (fRxTail != fRxHead) {
			fState &= ~DTV_SERIAL_S_RXQ_EMPTY;
			fState |= DTV_SERIAL_S_RX_EVENT;
		}
		if (kRxRing - (fRxTail - fRxHead) < kRxFloor) {
			fState |= DTV_SERIAL_S_RXQ_HIGH_WATER;
		} else {
			fState &= ~DTV_SERIAL_S_RXQ_HIGH_WATER;
		}
		IOLockWakeup(fPortLock, (void *)&fRxTail, false);
		IOLockWakeup(fPortLock, (void *)&fState, false);
		IOLockUnlock(fPortLock);
		moved = true;
	}

	/* To send: the clients' bytes into the core's ring, which puts them in the FIFO at once
	 * (dtv_bt_put_tx), as it does for a command of its own that the look at an event queued. */
	n = takeTx(fTxTail - fTxHead);
	if (n != 0) {
		IOLockLock(fPortLock);
		txUpdateState();
		IOLockUnlock(fPortLock);
		moved = true;
	}

	/* A transmitter that has waited for the chip's CTS: said once; the core keeps the count. */
	if (!fStallAnnounced && dtv_bt_tx_stalled(fCore)) {
		fStallAnnounced = true;
		IOLog("dtv bt: the chip keeps CTS low: a write is cut short at %u ms\n",
		      kDtvTxWaitMs);
	}

	if (moved) {
		uint64_t now = opNowUs(this);

		if (now - fStatsAtUs >= kStatsUs) {
			fStatsAtUs = now;
			publishStats();
		}
	}
}

void DtvBluetooth::run()
{
	bool timedOut = false;
	int rc;

	makeRealTime();
	rc = dtv_bt_start(fCore);
	if (rc != DTV_BT_OK) {
		/* The core said it in one line; everything is put back and BT_ON is low. */
		(void)dtv_bt_stop(fCore);
		return;
	}
	publish();
	fPublished = true;
	/* Published once the chip answers: IOSerialBSDClient attaches here and makes the device of
	 * IOTTYBaseName. */
	registerService();
	IOLog("dtv bt: port BLTH published (/dev/cu.BLTH), %s, FIFO %u bytes\n",
	      fCore->interrupts ? "driven by its interrupt" : "polled", fCore->fifo);

	while (!fStopping) {
		pass(timedOut);
		waitWorker(dtv_bt_wait_us(fCore), &timedOut);
	}

	/* The last client's rings are dropped with the core's, and the chip is left in reset. */
	IOLockLock(fPortLock);
	fAcquired = false;
	fActive = false;
	fPreparing = false;
	clearRings();
	fState &= ~(DTV_SERIAL_S_ACQUIRED | DTV_SERIAL_S_ACTIVE);
	wakeState();
	IOLockUnlock(fPortLock);
	dtv_bt_close(fCore);
	(void)dtv_bt_stop(fCore);
	IOLog("dtv bt: stopped: the UART is off, BT_ON is low and the pins are as they were\n");
}

/*
 * Ends the thread: the flag, the abort of a wait the core is in, the wake, then a bounded wait
 * for the thread to have stopped the core itself -- the thread alone talks to the chip.  Answers
 * whether the thread ended.
 */
bool DtvBluetooth::stopThread()
{
	uint64_t deadline = 0;

	fStopping = true;
	if (fCore != nullptr) {
		dtv_bt_abort(fCore);
	}
	wakeWorker();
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
		IOLog("dtv bt: the thread did not stop in %u ms\n", kDtvStopMs);
	}
	return ended;
}

/* ---- IOService ------------------------------------------------------------------------------- */

/*
 * IOService's own.  IOSerialStreamSync's (slot 212) refuses the resource nub this class matches on,
 * IOKit then drops the candidate without a word, and start() is never called (m27-hw-234).
 * Project Malum puts IOService's in the same slot of its table.
 */
bool DtvBluetooth::attach(IOService *provider)
{
	return IOService::attach(provider);
}

bool DtvBluetooth::start(IOService *provider)
{
	int enabled = 0;

	if (!PE_parse_boot_argn("dtvbt", &enabled, sizeof(enabled)) || enabled != 1) {
		return false; /* off by default: nothing is logged */
	}
	if (!dtv_radio_pins_ready()) {
		IOLog("dtv bt: no lock for the GPIO words the Wi-Fi driver shares: off\n");
		return false;
	}
	if (!IOService::start(provider)) {
		IOLog("dtv bt: IOService::start failed\n");
		return false;
	}

	/* The core's state and buffers: plain kernel memory, no bus master reaches them.  The state
	 * is zeroed: the core's contract. */
	fCore = static_cast<struct dtv_bt *>(IOMalloc(sizeof(*fCore)));
	fRx = static_cast<uint8_t *>(IOMalloc(kRxRing));
	fTx = static_cast<uint8_t *>(IOMalloc(kTxRing));
	fChunk = static_cast<uint8_t *>(IOMalloc(kChunk));
	fLock = IOLockAlloc();
	fPortLock = IOLockAlloc();
	fHwLock = IOSimpleLockAlloc();
	if (fCore == nullptr || fRx == nullptr || fTx == nullptr || fChunk == nullptr ||
	    fLock == nullptr || fPortLock == nullptr || fHwLock == nullptr) {
		IOLog("dtv bt: no memory for the core\n");
		return false;
	}
	bzero(fCore, sizeof(*fCore));
	/* in the order of struct dtv_bt_ops */
	static const struct dtv_bt_ops ops = {
	    opMap,	     opRd32,	 opWr32,    opSharedLock, opSharedUnlock,
	    opHwLock,	     opHwUnlock, opIrqArm,  opIrqUnmask,  opBlob,
	    opBoardRevision, opBoardMac, opSleepUs, opNowUs,	  opLog,
	};
	if (dtv_bt_init(fCore, &ops, this) != DTV_BT_OK) {
		IOLog("dtv bt: the core was not given what it needs\n");
		return false;
	}
	/* In the power plane, so that systemWillShutdown comes at a power off. */
	joinPMtree(this);

	/* The thread: start() never waits.  The flag is set before the thread exists: the thread
	 * may end (no firmware, a chip that is not there) before start() returns. */
	thread_t thread = THREAD_NULL;
	fThreadRunning = true;
	kern_return_t kr = kernel_thread_start(threadEntry, this, &thread);
	if (kr != KERN_SUCCESS) {
		fThreadRunning = false;
		IOLog("dtv bt: the thread could not be started (%d)\n", kr);
		return false;
	}
	thread_set_thread_name(thread, "dtv_bt");
	thread_deallocate(thread);
	IOLog("dtv bt: started (dtvbt=1), the bring-up runs on its own thread\n");
	return true;
}

void DtvBluetooth::stop(IOService *provider)
{
	(void)stopThread();
	IOService::stop(provider);
}

void DtvBluetooth::systemWillShutdown(IOOptionBits specifier)
{
	/*
	 * BT_ON low before the power goes, which holds the half in reset whatever the firmware
	 * said.  The thread stops the core; if it cannot (it is past helping), nothing more is done
	 * here: the core is its thread's alone, and the acknowledgement follows.
	 */
	(void)stopThread();
	IOService::systemWillShutdown(specifier);
}

void DtvBluetooth::free()
{
	if (fCore != nullptr) {
		IOFree(fCore, sizeof(*fCore));
	}
	if (fRx != nullptr) {
		IOFree(fRx, kRxRing);
	}
	if (fTx != nullptr) {
		IOFree(fTx, kTxRing);
	}
	if (fChunk != nullptr) {
		IOFree(fChunk, kChunk);
	}
	if (fLock != nullptr) {
		IOLockFree(fLock);
	}
	if (fPortLock != nullptr) {
		IOLockFree(fPortLock);
	}
	if (fHwLock != nullptr) {
		IOSimpleLockFree(fHwLock);
	}
	IORS232SerialStreamSync::free();
}

/* ---- The port: the slots of the family's protocol ---------------------------------------------
 */

/*
 * acquirePort (slot 272).  One client at a time; with sleep, the others wait for it, and a wait
 * that is interrupted answers Aborted.  The client owns the port from the moment nobody else
 * does, and the thread resynchronises the chip for it; a client that gives up meanwhile (its
 * process ends) makes the open end at its next wait, and whoever waits for the port has waited
 * for that one: never two owners of one UART (Malum 92cb449).
 */
uint64_t DtvBluetooth::__kexthdr_slot_272(uint64_t a1, uint64_t, uint64_t, uint64_t, uint64_t,
					  uint64_t, uint64_t)
{
	const bool sleep = a1 != 0u;
	char name[32] = {};
	uint64_t deadline = 0;
	bool givenUp = false, opened = false;

	IOLockLock(fPortLock);
	while (fAcquired || fPreparing || fOpenRequest) {
		if (!sleep) {
			IOLockUnlock(fPortLock);
			return result(kIOReturnExclusiveAccess);
		}
		if (IOLockSleep(fPortLock, (void *)&fAcquired, THREAD_INTERRUPTIBLE) ==
		    THREAD_INTERRUPTED) {
			IOLockUnlock(fPortLock);
			return result(kIOReturnAborted);
		}
	}
	if (!fPublished || !fThreadRunning) {
		IOLockUnlock(fPortLock);
		return result(kIOReturnNotReady);
	}
	/* the open of /dev/cu.BLTH runs on the thread of the program that asked for it */
	proc_selfname(name, sizeof(name));
	dtv_bt_client(fCore, strncmp(name, "BlueTool", sizeof(name)) == 0);
	fAcquired = true;
	fOpenRequest = true;
	IOLockUnlock(fPortLock);
	wakeWorker();

	clock_interval_to_deadline(kDtvOpenWaitMs, kMillisecondScale, &deadline);
	IOLockLock(fPortLock);
	for (;;) {
		wait_result_t w = IOLockSleepDeadline(fPortLock, (void *)&fOpenResult, deadline,
						      THREAD_INTERRUPTIBLE);

		if (!fPreparing && !fOpenRequest) {
			opened = fOpenResult == 0;
			break;
		}
		if (w == THREAD_INTERRUPTED || w == THREAD_TIMED_OUT) {
			givenUp = true;
			break;
		}
	}
	if (givenUp) {
		IOLockUnlock(fPortLock);
		dtv_bt_abort(fCore); /* the open ends at its next wait */
		IOLockLock(fPortLock);
		while (fThreadRunning && (fPreparing || fOpenRequest)) {
			/* short: the core's waits end at once once aborted, and nobody else may
			 * start an open on the same UART until this one is over */
			IOLockSleep(fPortLock, (void *)&fOpenResult, THREAD_UNINT);
		}
	}
	if (opened) {
		clearRings();
		fStallAnnounced = false;
		fState |= DTV_SERIAL_S_ACQUIRED;
	} else {
		fAcquired = false;
	}
	IOLockWakeup(fPortLock, (void *)&fAcquired, true);
	IOLockWakeup(fPortLock, (void *)&fState, false);
	IOLockUnlock(fPortLock);
	wakeWorker();
	return result(givenUp ? kIOReturnAborted : opened ? kIOReturnSuccess : kIOReturnNotReady);
}

/* releasePort (slot 273): the client is gone; the thread ends the packet it left half sent, and
 * drops the rings for its own. */
uint64_t DtvBluetooth::__kexthdr_slot_273(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					  uint64_t, uint64_t)
{
	IOReturn rc = kIOReturnSuccess;

	IOLockLock(fPortLock);
	if (!fAcquired) {
		rc = kIOReturnNotOpen;
	} else {
		fActive = false;
		fAcquired = false;
		rxDiscard();
		txDiscard();
		fState &= ~(DTV_SERIAL_S_ACQUIRED | DTV_SERIAL_S_ACTIVE | DTV_SERIAL_S_TX_BUSY);
		fCloseRequest = true;
		wakeState();
	}
	IOLockUnlock(fPortLock);
	wakeWorker();
	return result(rc);
}

/* setState (slot 274): what a client may change, the enables, the event flags, DTR and RTS. */
uint64_t DtvBluetooth::__kexthdr_slot_274(uint64_t a1, uint64_t a2, uint64_t, uint64_t, uint64_t,
					  uint64_t, uint64_t)
{
	uint32_t state = (uint32_t)a1;
	uint32_t mask = (uint32_t)a2 & DTV_SERIAL_S_WRITABLE;
	IOReturn rc = kIOReturnSuccess;

	IOLockLock(fPortLock);
	if (!fAcquired) {
		rc = kIOReturnNotOpen;
	} else {
		fState = (fState & ~mask) | (state & mask);
		IOLockWakeup(fPortLock, (void *)&fState, false);
	}
	IOLockUnlock(fPortLock);
	return result(rc);
}

/* getState (slot 275). */
uint64_t DtvBluetooth::__kexthdr_slot_275(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					  uint64_t, uint64_t)
{
	uint32_t state;

	IOLockLock(fPortLock);
	state = fState;
	IOLockUnlock(fPortLock);
	return state;
}

/*
 * watchState (slot 276): sleeps until one of the bits of the mask is not as the client has it,
 * and gives it the state.  NotOpen when the port is closed under it, Aborted when interrupted.
 */
uint64_t DtvBluetooth::__kexthdr_slot_276(uint64_t a1, uint64_t a2, uint64_t, uint64_t, uint64_t,
					  uint64_t, uint64_t)
{
	uint32_t *state = (uint32_t *)a1;
	uint32_t mask = (uint32_t)a2;
	IOReturn rc = kIOReturnSuccess;
	uint32_t wanted;

	if (state == nullptr) {
		return result(kIOReturnBadArgument);
	}
	wanted = *state;
	IOLockLock(fPortLock);
	for (;;) {
		if (!fAcquired || !fActive) {
			*state = fState;
			rc = kIOReturnNotOpen;
			break;
		}
		if ((mask & ~(wanted ^ fState)) != 0u) {
			*state = fState;
			break;
		}
		if (IOLockSleep(fPortLock, (void *)&fState, THREAD_INTERRUPTIBLE) ==
		    THREAD_INTERRUPTED) {
			*state = fState;
			rc = kIOReturnAborted;
			break;
		}
	}
	IOLockUnlock(fPortLock);
	return result(rc);
}

/* nextEvent (slot 277): a byte waits, or the queue is at its end. */
uint64_t DtvBluetooth::__kexthdr_slot_277(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					  uint64_t, uint64_t)
{
	bool data;

	IOLockLock(fPortLock);
	data = fAcquired && fActive && fRxTail != fRxHead;
	IOLockUnlock(fPortLock);
	return data ? DTV_SERIAL_E_VALID_DATA_BYTE : DTV_SERIAL_E_EOQ;
}

/*
 * executeEvent (slot 278).  The family's client sets the port active when it is opened and
 * inactive when it is closed; the line's parameters are recorded and answered back as asked, but
 * the link stays what it is: 3 Mbaud, 8N1, flow control by RTS and CTS, which is what the chip
 * and bluetoothd's transport expect of it.
 */
uint64_t DtvBluetooth::__kexthdr_slot_278(uint64_t a1, uint64_t a2, uint64_t, uint64_t, uint64_t,
					  uint64_t, uint64_t)
{
	uint32_t event = (uint32_t)a1;
	uint32_t data = (uint32_t)a2;
	IOReturn rc = kIOReturnSuccess;
	bool wake = false;

	IOLockLock(fPortLock);
	if (!fAcquired && event != DTV_SERIAL_E_ACTIVE) {
		IOLockUnlock(fPortLock);
		return result(kIOReturnNotOpen);
	}
	switch (event) {
	case DTV_SERIAL_E_ACTIVE:
		if (data != 0u) {
			fActive = true;
			fState |= DTV_SERIAL_S_ACTIVE | DTV_SERIAL_S_TXQ_EMPTY |
				  DTV_SERIAL_S_TXQ_LOW_WATER | DTV_SERIAL_RS232_S_DTR |
				  DTV_SERIAL_RS232_S_RTS | DTV_SERIAL_RS232_S_CTS |
				  DTV_SERIAL_RS232_S_CAR | DTV_SERIAL_RS232_S_DSR;
			fState &= ~DTV_SERIAL_S_TX_BUSY;
			wake = true;
		} else {
			fActive = false;
			fState &= ~(DTV_SERIAL_S_ACTIVE | DTV_SERIAL_S_TX_BUSY);
			wakeState();
		}
		break;
	case DTV_SERIAL_E_TXQ_FLUSH:
		txDiscard();
		break;
	case DTV_SERIAL_E_RXQ_FLUSH:
		rxDiscard();
		wake = true; /* the ring has its room again */
		break;
	case DTV_SERIAL_E_DATA_RATE:
	case DTV_SERIAL_E_RX_DATA_RATE:
		if (data != 0u) {
			fBaud = data >> 1;
		}
		break;
	case DTV_SERIAL_E_DATA_SIZE:
	case DTV_SERIAL_E_RX_DATA_SIZE:
		fDataSize = data;
		break;
	case DTV_SERIAL_E_DATA_INTEGRITY:
	case DTV_SERIAL_E_RX_DATA_INTEGRITY:
		fParity = data;
		break;
	case DTV_SERIAL_RS232_E_STOP_BITS:
	case DTV_SERIAL_RS232_E_RX_STOP_BITS:
		fStopBits = data;
		break;
	case DTV_SERIAL_E_FLOW_CONTROL:
		fFlowControl = data;
		break;
	case DTV_SERIAL_E_DATA_LATENCY:
	case DTV_SERIAL_E_DELAY:
		fLatency = data;
		break;
	case DTV_SERIAL_RS232_E_XON_BYTE:
		fXon = (uint8_t)(data & 0xffu);
		break;
	case DTV_SERIAL_RS232_E_XOFF_BYTE:
		fXoff = (uint8_t)(data & 0xffu);
		break;
	default:
		/* the sizes and marks of the queues, the clock, the break, the minimum latency:
		 * nothing to do */
		break;
	}
	IOLockUnlock(fPortLock);
	if (wake) {
		wakeWorker();
	}
	return result(rc);
}

/* requestEvent (slot 279): the line's parameters as recorded, and the state of the queues. */
uint64_t DtvBluetooth::__kexthdr_slot_279(uint64_t a1, uint64_t a2, uint64_t, uint64_t, uint64_t,
					  uint64_t, uint64_t)
{
	uint32_t event = (uint32_t)a1;
	uint32_t *data = (uint32_t *)a2;

	if (data == nullptr) {
		return result(kIOReturnBadArgument);
	}
	IOLockLock(fPortLock);
	switch (event) {
	case DTV_SERIAL_E_ACTIVE:
		*data = fActive ? 1u : 0u;
		break;
	case DTV_SERIAL_E_TXQ_SIZE:
		*data = kTxRing;
		break;
	case DTV_SERIAL_E_RXQ_SIZE:
		*data = kRxRing;
		break;
	case DTV_SERIAL_E_TXQ_AVAILABLE:
		*data = kTxRing - (fTxTail - fTxHead);
		break;
	case DTV_SERIAL_E_RXQ_AVAILABLE:
		*data = fRxTail - fRxHead;
		break;
	case DTV_SERIAL_E_DATA_RATE:
	case DTV_SERIAL_E_RX_DATA_RATE:
		*data = fBaud << 1;
		break;
	case DTV_SERIAL_E_DATA_SIZE:
	case DTV_SERIAL_E_RX_DATA_SIZE:
		*data = fDataSize;
		break;
	case DTV_SERIAL_E_DATA_INTEGRITY:
	case DTV_SERIAL_E_RX_DATA_INTEGRITY:
		*data = fParity;
		break;
	case DTV_SERIAL_RS232_E_STOP_BITS:
	case DTV_SERIAL_RS232_E_RX_STOP_BITS:
		*data = fStopBits;
		break;
	case DTV_SERIAL_E_FLOW_CONTROL:
		*data = fFlowControl;
		break;
	case DTV_SERIAL_E_DATA_LATENCY:
	case DTV_SERIAL_E_DELAY:
		*data = fLatency;
		break;
	case DTV_SERIAL_RS232_E_XON_BYTE:
		*data = fXon;
		break;
	case DTV_SERIAL_RS232_E_XOFF_BYTE:
		*data = fXoff;
		break;
	default:
		*data = 0;
		break;
	}
	IOLockUnlock(fPortLock);
	return result(kIOReturnSuccess);
}

/* enqueueEvent (slot 280): as executeEvent. */
uint64_t DtvBluetooth::__kexthdr_slot_280(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
					  uint64_t a5, uint64_t a6, uint64_t a7)
{
	return __kexthdr_slot_278(a1, a2, a3, a4, a5, a6, a7);
}

/*
 * dequeueEvent (slot 281): one byte, with its event; with sleep, the client waits for one until
 * the port closes under it (NotOpen) or it is interrupted (Aborted); without, at once.
 */
uint64_t DtvBluetooth::__kexthdr_slot_281(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t, uint64_t,
					  uint64_t, uint64_t)
{
	uint32_t *event = (uint32_t *)a1;
	uint32_t *data = (uint32_t *)a2;
	bool sleep = a3 != 0u;
	bool wake = false;
	IOReturn rc = kIOReturnSuccess;

	if (event == nullptr || data == nullptr) {
		return result(kIOReturnBadArgument);
	}
	IOLockLock(fPortLock);
	while (fRxTail == fRxHead) {
		if (!fAcquired || !fActive) {
			*event = DTV_SERIAL_E_EOQ;
			*data = 0;
			rc = kIOReturnNotOpen;
			break;
		}
		if (!sleep) {
			*event = DTV_SERIAL_E_EOQ;
			*data = 0;
			break;
		}
		if (IOLockSleep(fPortLock, (void *)&fRxTail, THREAD_INTERRUPTIBLE) ==
		    THREAD_INTERRUPTED) {
			*event = DTV_SERIAL_E_EOQ;
			*data = 0;
			rc = kIOReturnAborted;
			break;
		}
	}
	if (rc == kIOReturnSuccess && fRxTail != fRxHead) {
		*event = DTV_SERIAL_E_VALID_DATA_BYTE;
		*data = fRx[fRxHead & (kRxRing - 1u)];
		wake = rxTaken(1);
		if (fRxTail == fRxHead) {
			fState |= DTV_SERIAL_S_RXQ_EMPTY;
		}
	}
	IOLockUnlock(fPortLock);
	if (wake) {
		wakeWorker();
	}
	return result(rc);
}

/*
 * enqueueData (slot 282): the client's bytes to its transmit ring, which the thread gives to the
 * core.  With sleep, the client waits for room, at most kDtvTxWaitMs: a chip that keeps CTS low
 * then gets a short write rather than a writer held for ever.  The count is what was taken.
 */
uint64_t DtvBluetooth::__kexthdr_slot_282(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
					  uint64_t, uint64_t, uint64_t)
{
	uint8_t *buffer = (uint8_t *)a1;
	uint32_t size = (uint32_t)a2;
	uint32_t *count = (uint32_t *)a3;
	bool sleep = a4 != 0u;
	uint64_t deadline = 0;
	uint32_t sent = 0;
	IOReturn rc = kIOReturnSuccess;

	if (count == nullptr || (buffer == nullptr && size != 0u)) {
		return result(kIOReturnBadArgument);
	}
	*count = 0;
	if (size == 0u) {
		return result(kIOReturnSuccess);
	}
	IOLockLock(fPortLock);
	while (sent < size) {
		if (!fAcquired || !fActive) {
			rc = kIOReturnNotOpen;
			break;
		}
		while (sent < size && fTxTail - fTxHead < kTxRing) {
			fTx[fTxTail & (kTxRing - 1u)] = buffer[sent++];
			fTxTail++;
		}
		txUpdateState();
		IOLockUnlock(fPortLock);
		wakeWorker();
		IOLockLock(fPortLock);
		if (sent >= size || !sleep) {
			break;
		}
		if (deadline == 0) {
			clock_interval_to_deadline(kDtvTxWaitMs, kMillisecondScale, &deadline);
		}
		wait_result_t w = IOLockSleepDeadline(fPortLock, (void *)&fTxTail, deadline,
						      THREAD_INTERRUPTIBLE);

		if (w == THREAD_INTERRUPTED) {
			rc = kIOReturnAborted;
			break;
		}
		if (w == THREAD_TIMED_OUT && fTxTail - fTxHead >= kTxRing) {
			break; /* the chip does not take: a short write */
		}
	}
	*count = sent;
	IOLockUnlock(fPortLock);
	return result(rc);
}

/*
 * dequeueData (slot 283): what the chip sent, up to size bytes and at least min (when min is not
 * more than size); the wait for them is interruptible, and ends when the port closes.
 */
uint64_t DtvBluetooth::__kexthdr_slot_283(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
					  uint64_t, uint64_t, uint64_t)
{
	uint8_t *buffer = (uint8_t *)a1;
	uint32_t size = (uint32_t)a2;
	uint32_t *count = (uint32_t *)a3;
	uint32_t wanted = (uint32_t)a4;
	uint32_t got = 0;
	bool wake = false;
	IOReturn rc = kIOReturnSuccess;

	if (count == nullptr || (buffer == nullptr && size != 0u)) {
		return result(kIOReturnBadArgument);
	}
	*count = 0;
	if (size == 0u) {
		return result(kIOReturnSuccess);
	}
	if (wanted > size) {
		wanted = size;
	}
	IOLockLock(fPortLock);
	while (fRxTail - fRxHead < wanted) {
		if (!fAcquired || !fActive) {
			rc = kIOReturnNotOpen;
			break;
		}
		if (IOLockSleep(fPortLock, (void *)&fRxTail, THREAD_INTERRUPTIBLE) ==
		    THREAD_INTERRUPTED) {
			rc = kIOReturnAborted;
			break;
		}
	}
	if (rc == kIOReturnSuccess) {
		while (got < size && fRxTail - fRxHead != got) {
			buffer[got] = fRx[(fRxHead + got) & (kRxRing - 1u)];
			got++;
		}
		wake = rxTaken(got);
		if (fRxTail == fRxHead) {
			fState |= DTV_SERIAL_S_RXQ_EMPTY;
			fState &= ~(DTV_SERIAL_S_RXQ_FULL | DTV_SERIAL_S_RXQ_HIGH_WATER);
		} else {
			fState &= ~DTV_SERIAL_S_RXQ_FULL;
		}
		*count = got;
	}
	IOLockUnlock(fPortLock);
	if (wake) {
		wakeWorker();
	}
	return result(rc);
}
