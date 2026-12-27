/*
 * The USB disk of a kext and its departures, on the host: the functions of the kernel's
 * iokit/Kernel/arm/DtvXHCI.cpp that bring the disk up, see it leave and serve a kext, over
 * dtv_usb_disk_use.h.  tests/test_usb_disk_use.py cuts them out of the file, unchanged, into
 * disk_parts.inc, and the lines of the driver's loop that look after the disk into disk_turn.inc.
 *
 * What they call is faked here: two controllers with one port each, a device in a port that is
 * known by the number of its plugging, the core that attaches it, and a mutex that runs a script
 * while its caller waits for it.  A request that a kext makes is good only when it reaches the
 * plugging whose geometry that kext was given.  Each check that fails prints a line under the name
 * of its case; the last line is "N checks, F failed".
 */
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_usb_msd.h"
#include "dtv_xhci.h"
#if __has_include("dtv_usb_disk_use.h")
#include "dtv_usb_disk_use.h"
#define HAS_USE 1
#endif

#define DTV_XHCI_MAX_HC 2u
#define DTV_XHCI_RETRY_MS 500u
#define DTV_XHCI_MSD_DATA_BYTES 65536u
#define DTV_XHCI_MSD_DATA_BYTES_SS (1024u * 1024u)
#define kIOMapCopybackCache 1u
#define HOUR_US (3600ull * 1000000ull)
#define TURN_US 1000000ull /* the driver's thread looks at least once a second */

static unsigned int checks;
static unsigned int failures;
static unsigned int case_failures; /* a case prints its first ones */
static const char *case_name = "";

#define CHECK(condition)                                                                           \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(condition)) {                                                                \
			failures++;                                                                \
			if (case_failures++ < 20u) {                                               \
				printf("FAIL %s: line %d: %s\n", case_name, __LINE__, #condition); \
			}                                                                          \
		}                                                                                  \
	} while (0)

/* ---- The kernel ------------------------------------------------------------------------- */

typedef struct {
	bool held;
} lck_mtx_t;
typedef void *event_t;
typedef uint32_t IOOptionBits;

static uint64_t now_us;
static void (*while_waiting)(void); /* what happens before the next mutex is given */
static uint32_t published;
static uint32_t refusals; /* lines of the log that say it */

static void lck_mtx_lock(lck_mtx_t *mtx)
{
	void (*script)(void) = while_waiting;

	while_waiting = nullptr;
	if (script != nullptr) {
		script();
	}
	CHECK(!mtx->held);
	mtx->held = true;
}

static void lck_mtx_unlock(lck_mtx_t *mtx)
{
	CHECK(mtx->held);
	mtx->held = false;
}

static void thread_wakeup(event_t)
{
}

static uint64_t dtv_xhci_kern_now_us(void *)
{
	return now_us;
}

static void __attribute__((format(printf, 1, 2))) IOLog(const char *format, ...)
{
	char line[256];
	va_list args;

	va_start(args, format);
	vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	if (strcmp(line,
		   "dtv msd: the disk went away while in use: refused until the next start\n") ==
	    0) {
		refusals++;
	}
}

struct IOService {
	static void publishResource(const char *key)
	{
		CHECK(strcmp(key, "DtvUSBDisk") == 0);
		published++;
	}
};

/* ---- The driver's own state, as DtvXHCI.cpp declares it ----------------------------------- */

struct dtv_xhci_hc_ctx {
	uint32_t index;
};
static struct dtv_xhci dtv_xhci_states[DTV_XHCI_MAX_HC];
static struct dtv_xhci_hc_ctx dtv_xhci_ctxs[DTV_XHCI_MAX_HC];
static lck_mtx_t dtv_xhci_hc_lock0;
static lck_mtx_t dtv_xhci_hc_lock1;
static struct dtv_usb_msd dtv_msd_state;
static volatile bool dtv_msd_ready;
static uint8_t dtv_msd_failed;
static uint32_t dtv_msd_hc_idx;
static void *dtv_msd_cbw_va;
static uint64_t dtv_msd_cbw_bus;
static void *dtv_msd_data_va;
static uint32_t dtv_msd_data_bytes;
static uint64_t dtv_msd_data_bus;
static uint32_t dtv_msd_wait_event;
#if defined(HAS_USE)
static struct dtv_usb_disk_use dtv_msd_use;
#endif
static uint64_t next_msd_retry_us[DTV_XHCI_MAX_HC];
static const struct dtv_usb_msd_ops dtv_msd_kern_ops = {};

/* ---- The ports, and what is plugged in them ------------------------------------------------ */

struct port {
	uint32_t plugging; /* 0: empty */
	uint64_t blocks;
	bool bad; /* its SCSI init fails */
};
static struct port ports[DTV_XHCI_MAX_HC];
static uint32_t attached[DTV_XHCI_MAX_HC]; /* the plugging the core has a slot for */
static uint32_t pluggings;
static uint32_t attaches, inits, transfers;
static uint32_t reached; /* the plugging of the last transfer */
static bool in_request[DTV_XHCI_MAX_HC];
static void (*during_transfer)(void);

static uint32_t index_of(const struct dtv_xhci *x)
{
	return (uint32_t)(x - dtv_xhci_states);
}

static lck_mtx_t *lock_of(uint32_t idx)
{
	return idx == 0u ? &dtv_xhci_hc_lock0 : &dtv_xhci_hc_lock1;
}

/* The core takes the port's event: at the end of a turn of the thread, or in a transfer. */
static void take_events(uint32_t idx)
{
	if (dtv_xhci_states[idx].msd_present && ports[idx].plugging != attached[idx]) {
		dtv_xhci_states[idx].msd_present = false;
	}
}

static uint32_t plug(uint32_t idx, uint64_t blocks)
{
	take_events(idx);
	ports[idx].plugging = ++pluggings;
	ports[idx].blocks = blocks;
	ports[idx].bad = false;
	return pluggings;
}

static void unplug(uint32_t idx)
{
	ports[idx].plugging = 0;
}

int dtv_xhci_attach_msd(struct dtv_xhci *x)
{
	uint32_t idx = index_of(x);

	CHECK(lock_of(idx)->held);
	attaches++;
	take_events(idx);
	if (x->msd_present) {
		return DTV_XHCI_OK;
	}
	if (ports[idx].plugging == 0u) {
		return DTV_XHCI_ENODEVICE;
	}
	attached[idx] = ports[idx].plugging;
	x->msd_present = true;
	x->msd_speed = DTV_XHCI_SPEED_SUPER;
	return DTV_XHCI_OK;
}

int dtv_usb_msd_init(struct dtv_usb_msd *m, const struct dtv_usb_msd_ops *ops, void *ctx, void *,
		     uint64_t, void *, uint64_t, uint32_t data_len)
{
	const struct port *port = &ports[index_of((struct dtv_xhci *)ctx)];

	inits++;
	memset(m, 0, sizeof(*m));
	m->ops = ops;
	m->ctx = ctx;
	m->data_len = data_len;
	if (port->bad) {
		return DTV_MSD_EIO;
	}
	m->block_size = 512;
	m->block_count = port->blocks;
	m->blocks_512 = port->blocks;
	snprintf(m->vendor, sizeof(m->vendor), "P%u", port->plugging % 1000000u);
	return DTV_MSD_OK;
}

static int transfer(struct dtv_usb_msd *m)
{
	uint32_t idx = index_of((struct dtv_xhci *)m->ctx);
	void (*script)(void) = during_transfer;

	CHECK(lock_of(idx)->held);
	CHECK(in_request[idx]);
	during_transfer = nullptr;
	if (script != nullptr) {
		script();
	}
	take_events(idx);
	if (!dtv_xhci_states[idx].msd_present) {
		return DTV_MSD_ENODEVICE;
	}
	transfers++;
	reached = attached[idx];
	return DTV_MSD_OK;
}

int dtv_usb_msd_read512(struct dtv_usb_msd *m, uint64_t, uint32_t, void *)
{
	return transfer(m);
}

int dtv_usb_msd_write512(struct dtv_usb_msd *m, uint64_t, uint32_t, const void *)
{
	return transfer(m);
}

int dtv_usb_msd_flush(struct dtv_usb_msd *m)
{
	return transfer(m);
}

static uint32_t dtv_xhci_request_begin(uint32_t idx)
{
	in_request[idx] = true;
	return 0;
}

static void dtv_xhci_request_end(uint32_t idx, uint32_t)
{
	in_request[idx] = false;
}

static uint8_t dma[64];

static void *dtv_xhci_kern_dma_alloc(void *, size_t, size_t, uint64_t *bus)
{
	*bus = 1;
	return dma;
}

static void *dtv_xhci_dma_alloc_as(void *, size_t, size_t, uint64_t *bus, IOOptionBits)
{
	*bus = 1;
	return dma;
}

static void dtv_msd_kern_dma_sync(void *, const void *, size_t)
{
}

extern "C" {
int dtv_usb_disk_count(void);
int dtv_usb_disk_geometry(uint32_t unit, uint64_t *block_count, uint32_t *block_size,
			  char *vendor_product, size_t len);
int dtv_usb_disk_rw(uint32_t unit, int is_write, uint64_t lba, uint32_t nblocks, void *kbuf);
int dtv_usb_disk_flush(uint32_t unit);
}

#include "disk_parts.inc"

/* ---- The driver's thread, and a kext ------------------------------------------------------- */

static uint32_t hid_turns; /* the controllers a turn got past the disk's lines */

static void look(void)
{
	uint64_t now = now_us;

	for (uint32_t i = 0; i < DTV_XHCI_MAX_HC; i++) {
		struct dtv_xhci *hc = &dtv_xhci_states[i];
		lck_mtx_t *mtx = lock_of(i);

		lck_mtx_lock(mtx);
#include "disk_turn.inc"
		hid_turns++;
		take_events(i);
		lck_mtx_unlock(mtx);
	}
}

static void turns(uint32_t count)
{
	while (count-- != 0u) {
		now_us += TURN_US;
		look();
	}
}

static uint32_t mine; /* the plugging whose geometry the kext was given */
static uint8_t buffer[512];

/* The geometry; a disk says which plugging it is in its vendor string. */
static int kext_geometry(uint64_t *blocks)
{
	char name[64] = "";
	uint32_t block_size = 0;
	uint32_t plugging = 0;
	int rc = dtv_usb_disk_geometry(0, blocks, &block_size, name, sizeof(name));

	if (rc == 0) {
		CHECK(block_size == 512u);
		CHECK(sscanf(name, "P%u", &plugging) == 1);
		mine = plugging;
	} else {
		CHECK(rc == ENODEV);
	}
	return rc;
}

/* One request of each kind; a good one reached the kext's own disk. */
static int kext_request(unsigned int kind)
{
	uint32_t before = transfers;
	int rc;

	reached = 0;
	if (kind == 2u) {
		rc = dtv_usb_disk_flush(0);
	} else {
		rc = dtv_usb_disk_rw(0, kind == 1u, 7, 1, buffer);
	}
	CHECK(rc == 0 || rc == ENODEV);
	CHECK(transfers == before + (rc == 0 ? 1u : 0u));
	if (rc == 0) {
		CHECK(reached == mine);
	}
	return rc;
}

static void kext_has_a_disk(bool there)
{
	for (unsigned int kind = 0; kind < 3u; kind++) {
		CHECK(kext_request(kind) == (there ? 0 : ENODEV));
	}
	CHECK(dtv_usb_disk_count() == (there ? 1 : 0));
}

static void start_again(void)
{
	memset(dtv_xhci_states, 0, sizeof(dtv_xhci_states));
	memset(ports, 0, sizeof(ports));
	memset(attached, 0, sizeof(attached));
	memset(next_msd_retry_us, 0, sizeof(next_msd_retry_us));
	memset(&dtv_msd_state, 0, sizeof(dtv_msd_state));
#if defined(HAS_USE)
	memset((void *)&dtv_msd_use, 0, sizeof(dtv_msd_use));
#endif
	dtv_msd_ready = false;
	dtv_msd_failed = 0;
	dtv_msd_hc_idx = 0;
	dtv_xhci_hc_lock0.held = dtv_xhci_hc_lock1.held = false;
	while_waiting = during_transfer = nullptr;
	published = refusals = attaches = inits = transfers = hid_turns = mine = 0;
	for (uint32_t i = 0; i < DTV_XHCI_MAX_HC; i++) {
		dtv_xhci_states[i].started = true;
	}
}

static void begin(const char *name)
{
	if (strcmp(case_name, name) != 0) {
		printf("== %s\n", name);
		case_failures = 0;
	}
	case_name = name;
	start_again();
}

/* A disk in port 0, brought up, its geometry given to the kext and one request of each kind. */
static void begin_with_a_disk(const char *name)
{
	uint64_t blocks = 0;

	begin(name);
	plug(0, 1000);
	turns(1);
	CHECK(kext_geometry(&blocks) == 0 && blocks == 1000u);
	kext_has_a_disk(true);
	CHECK(published == 1u);
}

/* Whatever is plugged from here on, in either port, the kext has no disk and one line says so. */
static void no_disk_ever_again(void)
{
	uint32_t good = transfers;
	uint32_t was = inits;
	uint64_t blocks = 4242;

	for (uint32_t i = 0; i < 6u; i++) {
		uint32_t idx = i % DTV_XHCI_MAX_HC;

		plug(idx, i < 2u ? 1000u : 5000u);
		turns(1 + i);
		CHECK(refusals == 1u);
		kext_has_a_disk(false);
		CHECK(kext_geometry(&blocks) == ENODEV && blocks == 4242u);
		unplug(idx);
		turns(1);
		kext_has_a_disk(false);
	}
	CHECK(published == 1u);
	CHECK(transfers == good && inits == was);
	CHECK(refusals == 1u);
}

/* ---- The cases ------------------------------------------------------------------------------ */

static void taken_gone_back(void)
{
	begin_with_a_disk("taken, gone, back: refused until the next start");
	unplug(0);
	turns(4);
	kext_has_a_disk(false);
	CHECK(refusals == 0u); /* nothing was plugged again yet */
	no_disk_ever_again();
}

static void gone_in_a_request(void)
{
	begin_with_a_disk("the departure is first seen by a request");
	during_transfer = [] { unplug(0); };
	CHECK(kext_request(1) == ENODEV);
	CHECK(kext_request(1) == ENODEV); /* the thread has not looked yet */
	turns(1);
	no_disk_ever_again();

	begin_with_a_disk("the departure is first seen by a request");
	during_transfer = [] { unplug(0); };
	CHECK(kext_request(2) == ENODEV);
	plug(0, 1000); /* back before the thread looked */
	CHECK(kext_request(1) == ENODEV);
	turns(1);
	no_disk_ever_again();
}

static void gone_before_taken(void)
{
	uint64_t blocks = 0;

	begin("gone before it was taken: the next one is brought up");
	for (uint32_t i = 0; i < 4u; i++) {
		plug(i % DTV_XHCI_MAX_HC, 1000u + i);
		turns(1);
		CHECK(dtv_usb_disk_count() == 1);
		CHECK(published == i + 1u);
		unplug(i % DTV_XHCI_MAX_HC);
		turns(2);
		CHECK(dtv_usb_disk_count() == 0);
		CHECK(kext_geometry(&blocks) == ENODEV);
	}
	plug(1, 77);
	turns(1);
	CHECK(kext_geometry(&blocks) == 0 && blocks == 77u);
	kext_has_a_disk(true);
	CHECK(refusals == 0u);
	/* This one was taken. */
	unplug(1);
	turns(1);
	plug(1, 77);
	turns(2);
	kext_has_a_disk(false);
	CHECK(refusals == 1u && published == 5u);
}

/* A geometry asked between the departure and the thread's next look takes nothing. */
static void gone_before_the_thread_looked(void)
{
	uint64_t blocks = 0;

	begin("the geometry of a disk that has just left is not given");
	plug(0, 1000);
	turns(1);
	during_transfer = [] { unplug(0); };
	CHECK(kext_request(2) == ENODEV);
	CHECK(kext_geometry(&blocks) == ENODEV);
	plug(0, 2000);
	turns(2);
	CHECK(kext_geometry(&blocks) == 0 && blocks == 2000u);
	kext_has_a_disk(true);
	CHECK(refusals == 0u && published == 2u);
}

static void leave_and_come_back(void)
{
	unplug(0);
	turns(2);
	plug(0, 1000);
	turns(2);
}

static void leave_and_come_elsewhere(void)
{
	unplug(0);
	turns(2);
	plug(1, 1000);
	turns(2);
}

static void two_waiters(void)
{
	static unsigned int second;
	static void (*meanwhile)(void);
	uint64_t blocks = 0;

	for (unsigned int first = 0; first < 3u; first++) {
		for (second = 0; second < 4u; second++) {
			for (unsigned int where = 0; where < 2u; where++) {
				meanwhile =
				    where == 0u ? leave_and_come_back : leave_and_come_elsewhere;
				begin_with_a_disk("two requests wait while the disk leaves and "
						  "comes back");
				while_waiting = [] {
					uint64_t given = 0;

					while_waiting = meanwhile;
					if (second == 3u) {
						CHECK(kext_geometry(&given) == ENODEV);
					} else {
						CHECK(kext_request(second) == ENODEV);
					}
				};
				CHECK(kext_request(first) == ENODEV);
				kext_has_a_disk(false);
				CHECK(kext_geometry(&blocks) == ENODEV);
				CHECK(refusals == 1u && published == 1u);
			}
		}
	}
}

static void waiter_before_taken(void)
{
	uint64_t blocks = 0;

	for (unsigned int where = 0; where < 2u; where++) {
		begin("a request that waits is for the disk of when it came");
		plug(0, 1000);
		turns(1);
		while_waiting = where == 0u ? leave_and_come_back : leave_and_come_elsewhere;
		CHECK(kext_request(1) == ENODEV);
		while_waiting = [] {
			unplug(0);
			unplug(1);
			turns(2);
			plug(0, 2000);
			turns(2);
		};
		CHECK(kext_geometry(&blocks) == ENODEV);
		/* Nothing was given: the disk that is there now may be. */
		CHECK(kext_geometry(&blocks) == 0 && blocks == 2000u);
		kext_has_a_disk(true);
		CHECK(refusals == 0u);
	}
}

static void sleeps(void)
{
	begin_with_a_disk("a sleep is no departure");
	/* The wait of a transfer sleeps until its interrupt, the mutex held: the thread waits. */
	during_transfer = [] { now_us += 30ull * 1000000ull; };
	CHECK(kext_request(1) == 0);
	kext_has_a_disk(true);
	/* A machine that did nothing for a night: the port kept its device. */
	turns(3);
	now_us += 8u * HOUR_US;
	kext_has_a_disk(true);
	turns(3);
	while_waiting = [] {
		now_us += 8u * HOUR_US;
		turns(1);
	};
	CHECK(kext_request(1) == 0);
	kext_has_a_disk(true);
	CHECK(inits == 1u && published == 1u && refusals == 0u);
}

static void no_spin(void)
{
	uint32_t before;

	begin_with_a_disk("a refused disk is left alone, and the loop goes on");
	leave_and_come_back();
	CHECK(refusals == 1u && dtv_xhci_states[0].msd_present);
	before = attaches;
	hid_turns = 0;
	for (uint32_t i = 0; i < 1000u; i++) {
		now_us += 8000u;
		look();
	}
	/* Port 0 is not asked again; port 1, empty, at most every 500 ms as on any machine. */
	CHECK(attaches - before <= 17u);
	CHECK(hid_turns == 2000u);
	CHECK(refusals == 1u && inits == 1u && published == 1u);
}

static void bad_disk(void)
{
	uint64_t blocks = 0;

	begin("a disk whose SCSI init fails, as before");
	plug(0, 1000);
	ports[0].bad = true;
	turns(5);
	CHECK(inits == 1u && dtv_usb_disk_count() == 0 && published == 0u);
	unplug(0);
	turns(1);
	plug(0, 1000);
	turns(1);
	CHECK(inits == 2u && kext_geometry(&blocks) == 0);
	kext_has_a_disk(true);
	CHECK(refusals == 0u);
}

static void bad_arguments(void)
{
	uint64_t blocks = 0;

	begin_with_a_disk("arguments, as before");
	CHECK(dtv_usb_disk_geometry(1, &blocks, nullptr, nullptr, 0) == ENODEV);
	CHECK(dtv_usb_disk_rw(1, 1, 0, 1, buffer) == ENODEV);
	CHECK(dtv_usb_disk_flush(1) == ENODEV);
	CHECK(dtv_usb_disk_rw(0, 1, 0, 0, buffer) == 0);
	CHECK(dtv_usb_disk_rw(0, 1, 0, 1, nullptr) == EINVAL);
	CHECK(dtv_usb_disk_rw(0, 1, 1000, 1, buffer) == EINVAL);
	CHECK(dtv_usb_disk_rw(0, 1, 999, 1, buffer) == 0);
	CHECK(!dtv_xhci_hc_lock0.held && !dtv_xhci_hc_lock1.held);
}

/* ---- Random lives --------------------------------------------------------------------------- */

static uint32_t seed;

static uint32_t roll(uint32_t sides)
{
	seed = seed * 1664525u + 1013904223u;
	return (seed >> 8) % sides;
}

static void something_happens(void)
{
	uint32_t idx = roll(DTV_XHCI_MAX_HC);

	switch (roll(3)) {
	case 0:
		unplug(idx);
		break;
	case 1:
		if (ports[idx].plugging == 0u) {
			plug(idx, 1000);
			ports[idx].bad = roll(8) == 0u;
		}
		break;
	default:
		turns(1 + roll(2));
		break;
	}
}

static void some_things_happen(void)
{
	for (uint32_t n = roll(8); n != 0u; n--) {
		something_happens();
	}
}

static void random_lives(void)
{
	uint32_t good = 0;
	uint32_t dead = 0;

	begin("random lives");
	for (uint32_t life = 0; life < 4000u; life++) {
		uint64_t blocks = 0;
		uint32_t steps;

		seed = life;
		start_again();
		for (steps = 0; steps < 60u; steps++) {
			bool gone =
			    mine != 0u && ports[0].plugging != mine && ports[1].plugging != mine;

			if (roll(3) == 0u) {
				while_waiting = some_things_happen;
			}
			if (mine == 0u) {
				if (roll(4) == 0u) {
					(void)kext_geometry(&blocks);
				}
			} else {
				int rc = kext_request(roll(3));

				CHECK(!gone || rc == ENODEV);
				good += rc == 0 ? 1u : 0u;
			}
			while_waiting = nullptr;
			something_happens();
			CHECK(refusals <= 1u);
		}
		if (mine != 0u && ports[0].plugging != mine && ports[1].plugging != mine) {
			uint32_t was = published;

			turns(2);
			CHECK(dtv_usb_disk_count() == 0);
			CHECK(kext_geometry(&blocks) == ENODEV);
			CHECK(published == was);
			if (dtv_xhci_states[0].msd_present || dtv_xhci_states[1].msd_present) {
				CHECK(refusals == 1u); /* what is plugged was refused */
			}
			dead++;
		}
	}
	printf("   %u good requests, %u lives that lost their disk\n", good, dead);
	CHECK(good > 1000u && dead > 1000u);
}

int main(void)
{
	taken_gone_back();
	gone_in_a_request();
	gone_before_taken();
	gone_before_the_thread_looked();
	two_waiters();
	waiter_before_taken();
	sleeps();
	no_spin();
	bad_disk();
	bad_arguments();
	random_lives();
	printf("%u checks, %u failed\n", checks, failures);
	return failures == 0u ? 0 : 1;
}
