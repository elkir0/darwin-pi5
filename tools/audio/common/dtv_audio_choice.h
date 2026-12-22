/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Project Malum contributors
 * Ported to darwin-pi5 from Project Malum malum-audio/null/ at b576465.
 *
 * dtv_audio_choice: the one rule that decides which of the two Core Audio plug-ins of the
 * board publishes its device -- the HDMI one (tools/audio/hdmi) when the sink takes sound,
 * the null one (tools/audio/null) otherwise -- and the small monitor that keeps the answer
 * current after the plug-in started.  Shared by both plug-ins so that exactly one device
 * exists at any time and Core Audio, which picks a default among the devices that exist,
 * always has the right one.
 *
 * The rule is pure, given three inputs read from the IOKit registry:
 *   - service_present: the DtvHdmiAudio service is registered (the kernel's audio block is
 *     up, dtvhdmiaudio=3);
 *   - edid_present:    the DtvEDIDAudio property exists on the DtvEdid service;
 *   - edid_audio:      its value (true when the sink takes 2-channel LPCM at 48 kHz).
 * No DtvEdid service or no such property means the EDID was not read (dtvedid=0, or the read
 * has not finished): sound was asked for by the boot argument, so the rule trusts it.
 *
 * The registry is read through a struct dtv_audio_platform, so the same code runs on the
 * board (dtv_audio_choice_iokit.c, linked into the board bundle) and on the host over a fake
 * (the harnesses of tests/, which define dtv_audio_platform_get() themselves; the host
 * bundle leaves the symbol undefined and dlopen resolves it from the harness).
 *
 * Threads: the monitor's evaluations (the initial read, the service notifications, the
 * bounded re-checks) and the host's PerformDeviceConfigurationChange are serialised by the
 * monitor's lock; the plug-in's published flag is flipped by the hooks under the plug-in's
 * IO lock, so a hide is atomic with the StartIO/StopIO count.  No host routine is called
 * with the monitor's lock held.  Lock order: monitor lock, then the plug-in's IO lock.
 */
#ifndef DTV_AUDIO_CHOICE_H
#define DTV_AUDIO_CHOICE_H

#include <CoreAudio/AudioServerPlugIn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* The three inputs of the rule, as the registry gives them. */
struct dtv_audio_choice_input {
	bool service_present; /* the DtvHdmiAudio service is registered */
	bool edid_present;    /* the DtvEDIDAudio property exists on the DtvEdid service */
	bool edid_audio;      /* its value, when edid_present */
};

/*
 * The one rule, pure: true when the HDMI plug-in publishes its device.  The null plug-in
 * publishes on the opposite answer (it passes i_am_hdmi = false to the monitor).
 */
bool dtv_audio_choice_hdmi(struct dtv_audio_choice_input in);

/*
 * What the monitor needs of the machine.  On the board this is dtv_audio_choice_iokit.c;
 * the host harnesses provide their own.  read() answers false when the registry read was
 * refused (the plug-in host's sandbox): the monitor then fails safe to "no HDMI".
 */
struct dtv_audio_platform {
	void *ctx;
	/* Fill `out` with the three inputs; false when the read was refused. */
	bool (*read)(void *ctx, struct dtv_audio_choice_input *out);
	/* Fire `cb` (with `cb_ctx`) when a watched service is published. */
	void (*watch)(void *ctx, void (*cb)(void *cb_ctx), void *cb_ctx);
	/* Fire `cb` once, `seconds` from now (the bounded re-checks). */
	void (*after)(void *ctx, unsigned seconds, void (*cb)(void *cb_ctx), void *cb_ctx);
	/* One line in the system log. */
	void (*log)(void *ctx, const char *line);
};

/* Provided by the board bundle (dtv_audio_choice_iokit.c) or by the host harness. */
const struct dtv_audio_platform *dtv_audio_platform_get(void);

/*
 * What the monitor needs of its plug-in.  All three run under the plug-in's IO lock except
 * is_published, which is a lock-free read; the monitor's lock is always the outer one.
 */
struct dtv_audio_choice_plug_in {
	void *ctx;
	/* The device exists for the host right now. */
	bool (*is_published)(void *ctx);
	/* Flip the published flag (under the plug-in's IO lock). */
	void (*set_published)(void *ctx, bool published);
	/* Hide only when no IO runs on the device: under the IO lock, flip the flag to
	 * false and answer true when the StartIO/StopIO count is zero, else answer false. */
	bool (*try_hide)(void *ctx);
};

/*
 * The action that travels through the host's RequestDeviceConfigurationChange /
 * PerformDeviceConfigurationChange for "stop IO so the device can be hidden".  A quiet-NaN
 * bit pattern: no sample rate's Float64 bits collide with it.
 */
#define DTV_AUDIO_CHOICE_HIDE_ACTION UINT64_C(0x7ff8000000000000)

/*
 * The monitor.  One per plug-in, static, never freed (the plug-in is never unloaded).
 * The fields are private to dtv_audio_choice.c.
 */
struct dtv_audio_choice_monitor {
	pthread_mutex_t lock;
	const struct dtv_audio_platform *platform;
	const struct dtv_audio_choice_plug_in *plug_in;
	AudioServerPlugInHostRef host;
	AudioObjectID device;
	bool i_am_hdmi;
	const char *name;
	bool want;	   /* the answer the rule gives now */
	bool hide_pending; /* a configuration change is in flight to stop IO */
	struct dtv_audio_choice_input in;
};

/*
 * Start the monitor: read the inputs once and set the state the host sees at its first
 * query (no notification, no log line -- nothing has changed yet), then watch the services
 * and schedule the bounded re-checks (1, 2, 5, 10, 30 s after start, then nothing).  Called
 * from the plug-in's Initialize; a second call does nothing.
 */
void dtv_audio_choice_start(struct dtv_audio_choice_monitor *m,
			    const struct dtv_audio_choice_plug_in *plug_in,
			    AudioServerPlugInHostRef host, AudioObjectID device, bool i_am_hdmi,
			    const char *name);

/* The last StopIO brought the IO count to zero: re-check the state.  A wanted hide with no
 * configuration change in flight completes now; one in flight waits for the host's
 * PerformDeviceConfigurationChange. */
void dtv_audio_choice_io_stopped(struct dtv_audio_choice_monitor *m);

/*
 * The host's PerformDeviceConfigurationChange / AbortDeviceConfigurationChange.  True when
 * `action` is the hide action and was handled (the plug-in then does nothing more with it).
 */
bool dtv_audio_choice_perform_change(struct dtv_audio_choice_monitor *m, UInt64 action);
bool dtv_audio_choice_abort_change(struct dtv_audio_choice_monitor *m, UInt64 action);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_AUDIO_CHOICE_H */
