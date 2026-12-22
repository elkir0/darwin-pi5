/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Project Malum contributors
 * Ported to darwin-pi5 from Project Malum malum-audio/null/ at b576465.
 *
 * dtv_audio_choice.c: the rule and the monitor of dtv_audio_choice.h -- see that header for
 * the contract.  No IOKit here: the registry, the notifications, the timers and the log all
 * go through the struct dtv_audio_platform, which lets the host tests drive every state and
 * every change over a fake.
 *
 * Hiding a device while IO runs on it goes through the host's configuration change, the
 * contract of AudioServerPlugIn.h: the plug-in asks with RequestDeviceConfigurationChange,
 * the host stops the outstanding IO (the plug-in's StopIO runs) and calls
 * PerformDeviceConfigurationChange -- only then is the device removed from the list and the
 * change notified.  When no IO runs, the hide is immediate.  Either way the device list,
 * the owned objects, the box list and the translate-UID property agree in both states, and
 * one line goes to the system log per change of the published state, no more.
 */
#include "dtv_audio_choice.h"

#include <stdio.h>
#include <string.h>

/* The re-checks after start, in seconds; then nothing (no endless timer). */
static const unsigned kRecheckSeconds[] = {1u, 2u, 5u, 10u, 30u};

bool dtv_audio_choice_hdmi(struct dtv_audio_choice_input in)
{
	if (!in.service_present) {
		return false;
	}
	/* No EDID property: the EDID was not read (dtvedid=0, or the read has not finished,
	 * or it failed).  Sound was asked for by the boot argument, so trust it. */
	if (!in.edid_present) {
		return true;
	}
	return in.edid_audio;
}

static void choice_evaluate(struct dtv_audio_choice_monitor *m);

static void choice_trampoline(void *ctx)
{
	choice_evaluate(ctx);
}

/* The host is told on the plug-in object, on both list properties at once. */
static void choice_notify(struct dtv_audio_choice_monitor *m)
{
	const AudioObjectPropertyAddress addrs[2] = {
	    {kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal,
	     kAudioObjectPropertyElementMain},
	    {kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal,
	     kAudioObjectPropertyElementMain},
	};

	if (m->host) {
		m->host->PropertiesChanged(m->host, kAudioObjectPlugInObject, 2, addrs);
	}
}

static void choice_log(struct dtv_audio_choice_monitor *m, bool published,
		       const struct dtv_audio_choice_input *in)
{
	char line[128];

	snprintf(line, sizeof line, "%s: device %s (service=%u edid=%u audio=%u)", m->name,
		 published ? "published" : "hidden", in->service_present ? 1u : 0u,
		 in->edid_present ? 1u : 0u, in->edid_audio ? 1u : 0u);
	m->platform->log(m->platform->ctx, line);
}

/*
 * Move the published state towards the wanted one.  At most one step per call; the host
 * routines are called without the monitor's lock held (the host may call back into the
 * plug-in from them).
 *
 * A hide completes in one of two situations only: no IO runs and no configuration change is
 * in flight (the common case -- the answer moved while the device was idle), or the host's
 * PerformDeviceConfigurationChange arrives (its contract: the outstanding IO has been
 * stopped by then -- the plug-in's StopIO has run).  While a change is in flight the hide
 * waits, so a device is never removed from the list while IO runs on it.
 */
static void choice_progress(struct dtv_audio_choice_monitor *m)
{
	bool notify = false;
	bool request = false;
	bool published;
	struct dtv_audio_choice_input in;

	pthread_mutex_lock(&m->lock);
	published = m->plug_in->is_published(m->plug_in->ctx);
	if (m->want == published) {
		pthread_mutex_unlock(&m->lock);
		return;
	}
	in = m->in;
	if (m->want) {
		/* Publishing needs no one's permission: no IO runs on a device that did not
		 * exist. */
		m->plug_in->set_published(m->plug_in->ctx, true);
		notify = true;
	} else if (m->hide_pending) {
		/* A configuration change is in flight: the hide completes in
		 * PerformDeviceConfigurationChange, not here. */
	} else if (m->plug_in->try_hide(m->plug_in->ctx)) {
		/* No IO runs: hidden at once. */
		notify = true;
	} else {
		/* IO runs: ask the host to stop it; the hide completes in
		 * PerformDeviceConfigurationChange. */
		m->hide_pending = true;
		request = true;
	}
	published = m->plug_in->is_published(m->plug_in->ctx);
	pthread_mutex_unlock(&m->lock);

	if (notify) {
		choice_notify(m);
		choice_log(m, published, &in);
	}
	if (request && m->host) {
		m->host->RequestDeviceConfigurationChange(m->host, m->device,
							  DTV_AUDIO_CHOICE_HIDE_ACTION, NULL);
	}
}

static void choice_evaluate(struct dtv_audio_choice_monitor *m)
{
	struct dtv_audio_choice_input in;
	bool want;

	memset(&in, 0, sizeof in);
	if (!m->platform->read(m->platform->ctx, &in)) {
		/* Refused (the plug-in host's sandbox): fail safe to "no HDMI". */
		memset(&in, 0, sizeof in);
	}
	want = m->i_am_hdmi ? dtv_audio_choice_hdmi(in) : !dtv_audio_choice_hdmi(in);

	pthread_mutex_lock(&m->lock);
	m->want = want;
	m->in = in;
	pthread_mutex_unlock(&m->lock);
	choice_progress(m);
}

void dtv_audio_choice_start(struct dtv_audio_choice_monitor *m,
			    const struct dtv_audio_choice_plug_in *plug_in,
			    AudioServerPlugInHostRef host, AudioObjectID device, bool i_am_hdmi,
			    const char *name)
{
	struct dtv_audio_choice_input in;
	bool want;
	unsigned i;

	if (m->plug_in != NULL) {
		return; /* already started */
	}
	pthread_mutex_init(&m->lock, NULL);
	m->plug_in = plug_in;
	m->host = host;
	m->device = device;
	m->i_am_hdmi = i_am_hdmi;
	m->name = name;
	m->platform = dtv_audio_platform_get();
	m->want = false;
	m->hide_pending = false;
	memset(&m->in, 0, sizeof m->in);

	/* The first read sets the state the host sees at its first query: no notification
	 * and no log line, for nothing has changed yet. */
	memset(&in, 0, sizeof in);
	if (m->platform != NULL && !m->platform->read(m->platform->ctx, &in)) {
		memset(&in, 0, sizeof in);
	}
	want = i_am_hdmi ? dtv_audio_choice_hdmi(in) : !dtv_audio_choice_hdmi(in);
	m->want = want;
	m->in = in;
	if (want) {
		plug_in->set_published(plug_in->ctx, true);
	}

	if (m->platform == NULL) {
		return;
	}
	m->platform->watch(m->platform->ctx, choice_trampoline, m);
	for (i = 0u; i < sizeof kRecheckSeconds / sizeof kRecheckSeconds[0]; ++i) {
		m->platform->after(m->platform->ctx, kRecheckSeconds[i], choice_trampoline, m);
	}
}

void dtv_audio_choice_io_stopped(struct dtv_audio_choice_monitor *m)
{
	if (m->plug_in != NULL) {
		choice_progress(m);
	}
}

bool dtv_audio_choice_perform_change(struct dtv_audio_choice_monitor *m, UInt64 action)
{
	if (m->plug_in == NULL || action != DTV_AUDIO_CHOICE_HIDE_ACTION) {
		return false;
	}
	pthread_mutex_lock(&m->lock);
	m->hide_pending = false;
	pthread_mutex_unlock(&m->lock);
	/* The host stopped the outstanding IO before this call (its contract), so the hide
	 * completes now -- unless the answer moved back in between, which progress sees. */
	choice_progress(m);
	return true;
}

bool dtv_audio_choice_abort_change(struct dtv_audio_choice_monitor *m, UInt64 action)
{
	if (m->plug_in == NULL || action != DTV_AUDIO_CHOICE_HIDE_ACTION) {
		return false;
	}
	pthread_mutex_lock(&m->lock);
	m->hide_pending = false;
	pthread_mutex_unlock(&m->lock);
	/* The device stays published; the next evaluation (a notification or a re-check)
	 * asks again. */
	return true;
}
