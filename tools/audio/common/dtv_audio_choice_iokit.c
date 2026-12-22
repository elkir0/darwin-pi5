/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Project Malum contributors
 * Ported to darwin-pi5 from Project Malum malum-audio/null/ at b576465.
 *
 * dtv_audio_choice_iokit.c: the board's struct dtv_audio_platform -- the registry read, the
 * service watch, the re-check timers and the system log, for the monitor of
 * dtv_audio_choice.c.  Linked into the BOARD bundle only: the host bundle leaves
 * dtv_audio_platform_get() undefined and the host harness defines it over a fake (see
 * tests/null_audio_host.c), so the very same monitor code is driven through every state on
 * the Mac without touching the registry.
 *
 * What the plug-in host's sandbox could refuse, and what a refusal means:
 * - IOServiceGetMatchingServices answers a kern_return_t: a refused lookup is returned as
 *   false by lookup() and the monitor fails safe to "no HDMI" -- the null device publishes.
 * - IORegistryEntryCreateCFProperty answers NULL both for an absent property and for a
 *   refused read; this API cannot tell them apart, so a refused property read is read as
 *   "property absent" (trust the boot argument).  The service lookups sit behind the same
 *   sandbox gate and already fail safe, and registry reads are known to work in the plug-in
 *   host: the HDMI plug-in has looked up DtvHdmiAudio the same way since m27-hw-101.
 * Reading the registry needs no user client, so Info.plist names none for this.
 */
#include "dtv_audio_choice.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <os/log.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* One serial queue carries the service notifications and the re-check timers, so the
 * monitor's evaluations never run concurrently on the board. */
static dispatch_queue_t g_queue;
static pthread_once_t g_queue_once = PTHREAD_ONCE_INIT;

static void make_queue(void)
{
	g_queue = dispatch_queue_create("org.darwin-pi5.audio.choice", DISPATCH_QUEUE_SERIAL);
}

static dispatch_queue_t choice_queue(void)
{
	pthread_once(&g_queue_once, make_queue);
	return g_queue;
}

/* ---- The read ---------------------------------------------------------------------------- */

/*
 * Look up one service by class name.  False when the call itself is refused (the sandbox):
 * the caller then fails safe to "no HDMI".  A service that is not there is not an error:
 * *out is IO_OBJECT_NULL.  Only registered services are found (IOKitLib.h) -- DtvEdid
 * registers in start(), DtvHdmiAudio when its audio block is up.
 */
static bool lookup(const char *name, io_service_t *out)
{
	io_iterator_t iterator;
	kern_return_t kr;

	*out = IO_OBJECT_NULL;
	kr = IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(name), &iterator);
	if (kr != KERN_SUCCESS) {
		return false;
	}
	if (iterator != IO_OBJECT_NULL) {
		*out = IOIteratorNext(iterator);
		IOObjectRelease(iterator);
	}
	return true;
}

static bool io_read(void *ctx, struct dtv_audio_choice_input *out)
{
	io_service_t service;
	CFTypeRef value;

	(void)ctx;
	memset(out, 0, sizeof *out);
	if (!lookup("DtvHdmiAudio", &service)) {
		return false; /* refused: no HDMI */
	}
	if (service != IO_OBJECT_NULL) {
		out->service_present = true;
		IOObjectRelease(service);
	}
	if (!lookup("DtvEdid", &service)) {
		return false; /* refused: no HDMI */
	}
	if (service == IO_OBJECT_NULL) {
		return true; /* no EDID read (dtvedid=0): the property is absent, trust */
	}
	value = IORegistryEntryCreateCFProperty(service, CFSTR("DtvEDIDAudio"), kCFAllocatorDefault,
						kNilOptions);
	IOObjectRelease(service);
	if (value == NULL) {
		/* Not published yet (the read runs about a second after start), or
		 * unreadable: absent, and the rule trusts the boot argument. */
		return true;
	}
	out->edid_present = true;
	if (CFGetTypeID(value) == CFBooleanGetTypeID()) {
		out->edid_audio = CFBooleanGetValue((CFBooleanRef)value);
	}
	CFRelease(value);
	return true;
}

/* ---- The watch --------------------------------------------------------------------------- */

struct watch_call {
	void (*cb)(void *cb_ctx);
	void *cb_ctx;
};

static struct watch_call g_watch;
static IONotificationPortRef g_port; /* kept for the life of the plug-in */

/* Fired on the queue when a watched service is published; draining the iterator rearms
 * the notification (IOKitLib.h). */
static void service_published(void *refcon, io_iterator_t iterator)
{
	struct watch_call *w = refcon;
	io_object_t obj;

	while ((obj = IOIteratorNext(iterator)) != IO_OBJECT_NULL) {
		IOObjectRelease(obj);
	}
	w->cb(w->cb_ctx);
}

static void io_watch(void *ctx, void (*cb)(void *cb_ctx), void *cb_ctx)
{
	static const char *kClasses[] = {"DtvHdmiAudio", "DtvEdid"};
	unsigned i;

	(void)ctx;
	g_watch.cb = cb;
	g_watch.cb_ctx = cb_ctx;
	if (g_port == NULL) {
		g_port = IONotificationPortCreate(kIOMainPortDefault);
		if (g_port == NULL) {
			return;
		}
		IONotificationPortSetDispatchQueue(g_port, choice_queue());
	}
	for (i = 0u; i < sizeof kClasses / sizeof kClasses[0]; ++i) {
		io_iterator_t iterator;
		io_object_t obj;

		if (IOServiceAddMatchingNotification(
			g_port, kIOPublishNotification, IOServiceMatching(kClasses[i]),
			service_published, &g_watch, &iterator) != KERN_SUCCESS) {
			continue;
		}
		/* The iterator holds the services that exist already; emptying it arms the
		 * notification (IOKitLib.h).  It is the notification's handle: never
		 * released, for the plug-in is never unloaded.  Evaluate once here so the
		 * answer is right at once for the services that exist already. */
		while ((obj = IOIteratorNext(iterator)) != IO_OBJECT_NULL) {
			IOObjectRelease(obj);
		}
		cb(cb_ctx);
	}
}

/* ---- The re-check timers ------------------------------------------------------------------ */

struct after_call {
	void (*cb)(void *cb_ctx);
	void *cb_ctx;
};

static void after_fire(void *p)
{
	struct after_call *a = p;
	void (*cb)(void *) = a->cb;
	void *cb_ctx = a->cb_ctx;

	free(a);
	cb(cb_ctx);
}

static void io_after(void *ctx, unsigned seconds, void (*cb)(void *cb_ctx), void *cb_ctx)
{
	struct after_call *a = malloc(sizeof *a);

	(void)ctx;
	if (a == NULL) {
		return;
	}
	a->cb = cb;
	a->cb_ctx = cb_ctx;
	dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, (int64_t)seconds * NSEC_PER_SEC),
			 choice_queue(), a, after_fire);
}

/* ---- The log ------------------------------------------------------------------------------ */

static void io_log(void *ctx, const char *line)
{
	(void)ctx;
	os_log_info(OS_LOG_DEFAULT, "%{public}s", line);
}

const struct dtv_audio_platform *dtv_audio_platform_get(void)
{
	static const struct dtv_audio_platform kPlatform = {NULL, io_read, io_watch, io_after,
							    io_log};

	return &kPlatform;
}
