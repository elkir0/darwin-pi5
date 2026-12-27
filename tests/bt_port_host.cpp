/*
 * tests/bt_port_host.cpp: the shell of the Bluetooth driver (kexts/DtvGraphics/DtvBluetooth.cpp),
 * its port and its thread's pass, over a fake of the core and of the few kernel calls it makes.
 *
 * The file is built whole and unchanged: tests/test_bt.py gives it empty files for the kernel's
 * headers, whose names are all here.  The core's own logic is bt_host.c's; here it is a chip that
 * takes the bytes the scenario gives it room for and sends what the scenario queued, so that a
 * flush, a close or a slow reader falls at the byte that is wanted.  dtv_bt_follow() and
 * dtv_bt_rest() are the core's own (dtv_bt.c is linked with its other names changed).
 *
 * One thread: where the kernel would switch to the driver's thread (a client that waits for its
 * open), the fake runs a pass.  The last line is "N checks, F failed".
 */
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>

/* ---- The kernel, as little of it as the file names ---------------------------------------------
 */

typedef int IOReturn;
typedef int kern_return_t;
typedef int wait_result_t;
typedef int IOInterruptState;
typedef uint32_t IOOptionBits;
typedef void *thread_t;
typedef void *event_t;
typedef int *thread_policy_t;
typedef void (*thread_continue_t)(void *, wait_result_t);
struct IOLock {
	int held;
};
struct IOSimpleLock {
	int held;
};
struct thread_time_constraint_policy_data_t {
	uint32_t period, computation, constraint, preemptible;
};
enum {
	kIOReturnSuccess = 0,
	kIOReturnNoMemory = 1,
	kIOReturnBadArgument,
	kIOReturnExclusiveAccess,
	kIOReturnAborted,
	kIOReturnNotReady,
	kIOReturnNotOpen
};
enum { THREAD_AWAKENED = 0, THREAD_TIMED_OUT = 1, THREAD_INTERRUPTED = 2 };
enum { THREAD_UNINT = 0, THREAD_INTERRUPTIBLE = 1 };
enum { KERN_SUCCESS = 0 };
enum { kMicrosecondScale = 1000, kMillisecondScale = 1000000 };
#define THREAD_NULL nullptr
#define THREAD_CONTINUE_NULL nullptr
#define THREAD_TIME_CONSTRAINT_POLICY 2
#define THREAD_TIME_CONSTRAINT_POLICY_COUNT 4
#define APPLE_KEXT_OVERRIDE override
#define OSDeclareDefaultStructors(name)
#define OSDefineMetaClassAndStructors(name, base)

static unsigned checks, failed;
static uint64_t clock_ns;
static std::string log_text;

#define CHECK(condition)                                                                           \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(condition)) {                                                                \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                \
			failed++;                                                                  \
		}                                                                                  \
	} while (0)

static void thread_turn(void); /* the driver's thread runs: a pass */

static void lock_take(int *held)
{
	if (*held != 0) {
		printf("FAIL strict: a lock is taken twice\n");
		abort();
	}
	*held = 1;
}

static void lock_give(int *held)
{
	if (*held != 1) {
		printf("FAIL strict: a lock is released unheld\n");
		abort();
	}
	*held = 0;
}

static IOLock *IOLockAlloc()
{
	return new IOLock();
}
static void IOLockFree(IOLock *lock)
{
	delete lock;
}
static void IOLockLock(IOLock *lock)
{
	lock_take(&lock->held);
}
static void IOLockUnlock(IOLock *lock)
{
	lock_give(&lock->held);
}
static void IOLockWakeup(IOLock *, void *, bool)
{
}
static int IOLockSleep(IOLock *lock, void *, int)
{
	IOLockUnlock(lock);
	thread_turn();
	IOLockLock(lock);
	return THREAD_AWAKENED;
}
static int IOLockSleepDeadline(IOLock *lock, void *event, uint64_t, int how)
{
	return IOLockSleep(lock, event, how);
}
static IOSimpleLock *IOSimpleLockAlloc()
{
	return new IOSimpleLock();
}
static void IOSimpleLockFree(IOSimpleLock *lock)
{
	delete lock;
}
static void IOSimpleLockLock(IOSimpleLock *lock)
{
	lock_take(&lock->held);
}
static void IOSimpleLockUnlock(IOSimpleLock *lock)
{
	lock_give(&lock->held);
}
static int IOSimpleLockLockDisableInterrupt(IOSimpleLock *lock)
{
	lock_take(&lock->held);
	return 0;
}
static void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *lock, int)
{
	lock_give(&lock->held);
}
static void *IOMalloc(size_t size)
{
	return malloc(size);
}
static void IOFree(void *bytes, size_t)
{
	free(bytes);
}
static void IOSleep(uint32_t ms);
static void IODelay(uint32_t us)
{
	clock_ns += us * 1000ull;
}
static void IOLogv(const char *format, va_list ap)
{
	char line[256];

	vsnprintf(line, sizeof(line), format, ap);
	log_text += line;
}
static void IOLog(const char *format, ...)
{
	va_list ap;

	va_start(ap, format);
	IOLogv(format, ap);
	va_end(ap);
}
static uint64_t fake_absolute_time()
{
	return clock_ns;
}
#define mach_absolute_time fake_absolute_time
static void absolutetime_to_nanoseconds(uint64_t ticks, uint64_t *ns)
{
	*ns = ticks;
}
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *ticks)
{
	*ticks = ns;
}
static void clock_interval_to_deadline(uint32_t interval, uint32_t scale, uint64_t *deadline)
{
	*deadline = clock_ns + (uint64_t)interval * scale;
}
static void assert_wait_deadline(event_t, int, uint64_t)
{
}
static void thread_wakeup(event_t)
{
}
static int thread_block(void *)
{
	return THREAD_AWAKENED;
}
static thread_t current_thread()
{
	return nullptr;
}
static int thread_policy_set(thread_t, int, thread_policy_t, int)
{
	return KERN_SUCCESS;
}
static int kernel_thread_start(thread_continue_t, void *, thread_t *)
{
	return KERN_SUCCESS;
}
static void thread_set_thread_name(thread_t, const char *)
{
}
static void thread_deallocate(thread_t)
{
}
static void proc_selfname(char *name, int size)
{
	snprintf(name, (size_t)size, "bluetoothd");
}
static bool PE_parse_boot_argn(const char *, void *value, int)
{
	*static_cast<int *>(value) = 1;
	return true;
}

struct OSDictionary {
	void release()
	{
	}
};
struct IOService {
	virtual ~IOService()
	{
	}
	virtual bool attach(IOService *)
	{
		return true;
	}
	virtual bool start(IOService *)
	{
		return true;
	}
	virtual void stop(IOService *)
	{
	}
	virtual void free()
	{
	}
	virtual void systemWillShutdown(IOOptionBits)
	{
	}
	void joinPMtree(IOService *)
	{
	}
	void registerService()
	{
	}
	void release()
	{
	}
	void setName(const char *)
	{
	}
	void setProperty(const char *, const char *)
	{
	}
	void setProperty(const char *, bool)
	{
	}
	void setProperty(const char *, unsigned long long, unsigned)
	{
	}
	void setProperty(const char *, void *, unsigned)
	{
	}
	static OSDictionary *nameMatching(const char *)
	{
		return nullptr;
	}
	static IOService *copyMatchingService(OSDictionary *)
	{
		return nullptr;
	}
};
#define SLOT(n)                                                                                    \
	virtual uint64_t __kexthdr_slot_##n(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,      \
					    uint64_t, uint64_t)                                    \
	{                                                                                          \
		return 0;                                                                          \
	}
struct IORS232SerialStreamSync : IOService {
	SLOT(272)
	SLOT(273)
	SLOT(274)
	SLOT(275) SLOT(276) SLOT(277) SLOT(278) SLOT(279) SLOT(280) SLOT(281) SLOT(282) SLOT(283)
};

#define class struct /* its fields are looked at below */
#include "DtvBluetooth.cpp"
#undef class

extern "C" {
volatile void *dtv_platform_map(uint64_t, uint32_t)
{
	return nullptr;
}
int dtv_platform_spi_irq(uint32_t, bool, void (*)(void *, uint32_t), void *)
{
	return 0;
}
void dtv_platform_spi_unmask(uint32_t)
{
}
int dtv_platform_fw_property(uint32_t, void *, uint32_t)
{
	return ENODEV;
}
int dtv_platform_blob(const char *, const void **, uint32_t *)
{
	return ENOENT;
}
bool dtv_radio_pins_ready(void)
{
	return true;
}
void dtv_radio_pins_lock(void)
{
}
void dtv_radio_pins_unlock(void)
{
}
}

/* ---- The core, as the scenario wants it
 * ----------------------------------------------------------- */

static struct {
	uint32_t room;	  /* what it takes until the scenario, or a sleep, gives more */
	uint32_t refill;  /* what a millisecond of sleep gives back */
	std::string sent; /* what it was given to send */
	std::string rx;	  /* what the chip sent and nobody took */
	size_t sent_at_close;
	unsigned opens, closes;
	void (*on_room)(void); /* a client's call between the count of a queue and its lock */
} fake;

static DtvBluetooth *port;

static void IOSleep(uint32_t ms)
{
	clock_ns += ms * 1000000ull;
	fake.room += ms * fake.refill;
}

static void thread_turn(void)
{
	port->pass(false);
}

extern "C" {
int dtv_bt_init(struct dtv_bt *, const struct dtv_bt_ops *, void *)
{
	return DTV_BT_OK;
}
int dtv_bt_start(struct dtv_bt *)
{
	return DTV_BT_OK;
}
int dtv_bt_stop(struct dtv_bt *)
{
	return DTV_BT_OK;
}
void dtv_bt_client(struct dtv_bt *, bool)
{
}
void dtv_bt_abort(struct dtv_bt *)
{
}
bool dtv_bt_interrupt_locked(struct dtv_bt *)
{
	return false;
}
bool dtv_bt_service(struct dtv_bt *, bool)
{
	return false;
}
uint32_t dtv_bt_wait_us(const struct dtv_bt *)
{
	return 1000;
}
bool dtv_bt_tx_stalled(struct dtv_bt *)
{
	return false;
}
int dtv_bt_open(struct dtv_bt *b)
{
	b->run = DTV_BT_RUNNING;
	fake.opens++;
	return DTV_BT_OK;
}
void dtv_bt_close(struct dtv_bt *b)
{
	b->run = DTV_BT_IDLE;
	fake.closes++;
	fake.sent_at_close = fake.sent.size();
}
uint32_t dtv_bt_tx_room(struct dtv_bt *)
{
	uint32_t room = fake.room;

	if (fake.on_room != nullptr) {
		void (*call)(void) = fake.on_room;

		fake.on_room = nullptr;
		call();
	}
	return room;
}
uint32_t dtv_bt_put_tx(struct dtv_bt *, const uint8_t *bytes, uint32_t n)
{
	CHECK(n <= fake.room);
	fake.sent.append(reinterpret_cast<const char *>(bytes), n);
	fake.room -= n;
	return n;
}
/* As the core: about a chunk less two events at a time, and an event whole or not at all. */
uint32_t dtv_bt_take_rx(struct dtv_bt *, uint8_t *out, uint32_t max)
{
	uint32_t n = max - 2u * DTV_BT_PACKET_MAX;

	if (n > fake.rx.size()) {
		n = (uint32_t)fake.rx.size();
	}
	memcpy(out, fake.rx.data(), n);
	fake.rx.erase(0, n);
	return n;
}
}

/* ---- The client
 * ------------------------------------------------------------------------------------ */

static uint64_t slot_event(uint32_t event, uint32_t data)
{
	return port->__kexthdr_slot_278(event, data, 0, 0, 0, 0, 0);
}

static void client_open(void)
{
	CHECK(port->__kexthdr_slot_272(1, 0, 0, 0, 0, 0, 0) == kIOReturnSuccess);
	CHECK(slot_event(DTV_SERIAL_E_ACTIVE, 1) == kIOReturnSuccess);
}

static void client_close(void)
{
	CHECK(slot_event(DTV_SERIAL_E_ACTIVE, 0) == kIOReturnSuccess);
	CHECK(port->__kexthdr_slot_273(0, 0, 0, 0, 0, 0, 0) == kIOReturnSuccess);
}

static void client_write(const std::string &bytes)
{
	uint32_t count = 0;

	CHECK(port->__kexthdr_slot_282((uint64_t)bytes.data(), bytes.size(), (uint64_t)&count, 0, 0,
				       0, 0) == kIOReturnSuccess);
	CHECK(count == bytes.size());
}

static std::string client_read(uint32_t most)
{
	std::string bytes(most, '\0');
	uint32_t count = 0;

	CHECK(port->__kexthdr_slot_283((uint64_t)&bytes[0], most, (uint64_t)&count, 0, 0, 0, 0) ==
	      kIOReturnSuccess);
	bytes.resize(count);
	return bytes;
}

static void port_make(void)
{
	fake = {};
	fake.room = 1023;
	port = new DtvBluetooth;
	CHECK(port->start(nullptr));
	port->fPublished = true;
	client_open();
	CHECK(fake.opens == 1);
}

static void port_drop(void)
{
	port->fThreadRunning = false;
	port->free();
	delete port;
}

/* An ACL packet of n bytes, all of `fill`; a command without parameters; an event. */
static std::string acl(uint32_t n, char fill)
{
	const char head[5] = {2, 0x40, 0x20, (char)(n & 0xffu), (char)(n >> 8)};

	return std::string(head, 5) + std::string(n, fill);
}

static const std::string k_reset("\x01\x03\x0c\x00", 4);
static const std::string k_version("\x01\x01\x10\x00", 4);
static const std::string k_event("\x04\x0e\x04\x01\x03\x0c\x00", 7);

/* ---- The scenarios
 * ---------------------------------------------------------------------------------- */

static void flush_of_what_is_to_send(void)
{
	const std::string packet = acl(1000, 4);

	printf("== a flush in the middle of a packet to send: its end still leaves, the rest does "
	       "not\n");
	port_make();
	fake.room = 300;
	client_write(packet + k_version);
	thread_turn();
	CHECK(fake.sent == packet.substr(0, 300));
	CHECK(slot_event(DTV_SERIAL_E_TXQ_FLUSH, 0) == kIOReturnSuccess);
	client_write(k_reset);
	fake.room = 1023;
	thread_turn();
	thread_turn();
	CHECK(fake.sent == packet + k_reset);

	/* between two packets all of it goes */
	fake.room = 0;
	client_write(k_version + packet);
	CHECK(slot_event(DTV_SERIAL_E_TXQ_FLUSH, 0) == kIOReturnSuccess);
	CHECK(port->fTxTail == port->fTxHead && (port->fState & DTV_SERIAL_S_TXQ_EMPTY) != 0);
	client_close();
	thread_turn();
	CHECK(fake.sent == packet + k_reset);
	port_drop();
}

static void flush_while_the_thread_counts(void)
{
	printf("== a flush between the count of the queue and its lock: nothing is taken twice\n");
	port_make();
	client_write(k_version + k_version);
	fake.on_room = [] { (void)slot_event(DTV_SERIAL_E_TXQ_FLUSH, 0); };
	thread_turn();
	CHECK(fake.sent.empty() && port->fTxTail == port->fTxHead);
	client_write(k_reset);
	thread_turn();
	CHECK(fake.sent == k_reset);
	client_close();
	thread_turn();
	port_drop();
}

static void close_in_a_packet(void)
{
	const std::string packet = acl(1000, 4);

	printf("== a close in the middle of a packet to send: the core has its end before it "
	       "closes\n");
	port_make();
	fake.room = 300;
	fake.refill = 300;
	client_write(packet + k_version);
	thread_turn();
	client_close();
	CHECK(fake.closes == 0 && fake.sent.size() == 300);
	thread_turn();
	CHECK(fake.closes == 1 && fake.sent == packet && fake.sent_at_close == packet.size());

	/* the next client begins with nothing of the last one's */
	client_open();
	fake.room = 1023;
	client_write(k_reset);
	thread_turn();
	CHECK(fake.sent == packet + k_reset);

	/* a core that takes nothing more: the close comes all the same, in bounded time */
	fake.room = 300;
	client_write(packet);
	thread_turn();
	fake.room = 0;
	fake.refill = 0;
	client_close();
	uint64_t before = clock_ns;
	thread_turn();
	CHECK(fake.closes == 2 && clock_ns - before <= 20000000ull);
	port_drop();
}

static void flush_of_what_was_received(void)
{
	const std::string packet = acl(900, 4);

	printf("== a flush in the middle of a packet received: the rest of it is not read as a new "
	       "one\n");
	port_make();
	fake.rx = packet.substr(0, 400);
	thread_turn();
	CHECK(client_read(100) == packet.substr(0, 100));
	CHECK(slot_event(DTV_SERIAL_E_RXQ_FLUSH, 0) == kIOReturnSuccess);
	fake.rx = packet.substr(400) + k_event;
	thread_turn();
	CHECK(client_read(2000) == k_event);

	/* between two packets nothing more is dropped */
	fake.rx = k_event;
	thread_turn();
	CHECK(slot_event(DTV_SERIAL_E_RXQ_FLUSH, 0) == kIOReturnSuccess);
	fake.rx = packet;
	thread_turn();
	CHECK(client_read(2000) == packet);
	client_close();
	thread_turn();
	port_drop();
}

static void a_slow_reader(void)
{
	std::string all;

	printf("== a pass takes all that the core has, and a reader that gives room back wakes the "
	       "thread\n");
	port_make();
	for (int i = 0; i < 5; i++) {
		all += acl(1000, (char)i);
	}
	fake.rx = all;
	thread_turn();
	CHECK(fake.rx.empty());
	CHECK(client_read(6000) == all);

	/* more than the ring holds: the thread stops, and does not come back by itself */
	all.clear();
	while (all.size() < 40000) {
		all += acl(1000, (char)(all.size() & 7u));
	}
	fake.rx = all;
	thread_turn();
	CHECK(!fake.rx.empty());
	port->fWake = false;
	std::string got = client_read(1);
	CHECK(!port->fWake); /* no room for a chunk yet */
	got += client_read(3000);
	CHECK(port->fWake);
	while (got.size() < all.size()) { /* the thread runs only when it is woken */
		uint32_t event = 0, data = 0;

		if (port->fWake) {
			port->fWake = false;
			thread_turn();
		}
		/* both ways to read: a byte, a buffer */
		if (port->__kexthdr_slot_281((uint64_t)&event, (uint64_t)&data, 0, 0, 0, 0, 0) !=
			kIOReturnSuccess ||
		    event != DTV_SERIAL_E_VALID_DATA_BYTE) {
			break;
		}
		got += (char)data;
		got += client_read(700);
	}
	CHECK(got == all);

	/* the byte that gives the room back can be read alone */
	fake.rx = all;
	thread_turn();
	port->fWake = false;
	for (uint32_t i = 0; i < 2000 && !port->fWake; i++) {
		uint32_t event = 0, data = 0;

		(void)port->__kexthdr_slot_281((uint64_t)&event, (uint64_t)&data, 0, 0, 0, 0, 0);
	}
	CHECK(port->fWake && kRxRing - (port->fRxTail - port->fRxHead) == kRxFloor);
	client_close();
	thread_turn();
	port_drop();
}

int main(void)
{
	flush_of_what_is_to_send();
	flush_while_the_thread_counts();
	close_in_a_packet();
	flush_of_what_was_received();
	a_slow_reader();
	printf("%u checks, %u failed\n", checks, failed);
	return failed == 0u ? 0 : 1;
}
