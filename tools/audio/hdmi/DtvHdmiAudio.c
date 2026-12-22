/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Project Malum contributors
 * Ported to darwin-pi5 from Project Malum malum-audio/null/ at b576465, and derived from
 * tools/audio/null/DtvNullAudio.c (same licence and provenance; see CLEANROOM.md).
 *
 * DtvHdmiAudio: a CoreAudio output device that plays to the Raspberry Pi 5's HDMI port.
 *
 * Derived from DtvNullAudio (a silent stereo device paced by mach_absolute_time): the object
 * model, the properties and the timing are the null device's; what changes is where the mixed
 * samples go.  On the first StartIO the plug-in opens the DtvHdmiAudio user client of the
 * kext's driver (boot argument dtvhdmiaudio=3), maps the shared ring (type 0,
 * kexts/DtvGraphics/dtv_hdmiaudio_ring.h) and asks the kernel to feed; on the last StopIO it
 * stops the feed and closes.  Each WriteMix converts the float frames to int16 (clamped) and
 * copies them into the ring, never overrunning it -- frames that do not fit are skipped and
 * counted.  The kernel turns the ring's frames into IEC 60958 subframes ahead of the audio DMA.
 * The volume and the mute act on the samples here, for HDMI has no volume of its own.
 *
 * If the user client cannot be opened (no dtvhdmiaudio=3, the driver not up yet, the plug-in
 * host's sandbox refusing the connection), one line is logged and the device behaves exactly
 * like the null device: silent, and StartIO never fails.
 *
 * The device is published ONLY when the DtvHdmiAudio service is registered AND the sink is
 * known to take sound (tools/audio/common/dtv_audio_choice.c: DtvEDIDAudio true, or no EDID
 * property at all -- the EDID not read, dtvedid=0 -- in which case the boot argument that
 * asked for sound is trusted).  When DtvEDIDAudio is false there is no device.  The null
 * plug-in publishes on the opposite answer, so exactly one of the two exists at any time.
 * The answer is re-read when a watched service appears and at 1, 2, 5, 10 and 30 s after
 * start; a change is told to the host with PropertiesChanged on
 * kAudioPlugInPropertyDeviceList / kAudioObjectPropertyOwnedObjects, and a hide waits for
 * the StopIO of any running IO (the host's configuration change, see dtv_audio_choice.c).
 * One line goes to the system log per change of the published state.
 *
 * Objects: the plug-in (1) owns one device (2), which owns one output stream (3), a volume control
 * (4) and a mute control (5). Nothing here allocates after Initialize() except the CFUUID in
 * QueryInterface.
 */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach_time.h>
#include <math.h>
#include <os/log.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "dtv_audio_choice.h"
#include "dtv_hdmiaudio_ring.h"

#define NA_DEVICE_NAME "Raspberry Pi HDMI"
#define NA_MAKER "darwin-pi5"
#define NA_DEVICE_UID "org.darwin-pi5.audio.hdmi:output"
#define NA_MODEL_UID "org.darwin-pi5.audio.hdmi:model"

enum {
	kObjPlugIn = kAudioObjectPlugInObject,
	kObjDevice = 2,
	kObjStream = 3,
	kObjVolume = 4,
	kObjMute = 5,
};

enum {
	kChannels = 2,
	kBytesPerFrame = kChannels * (UInt32)sizeof(Float32),
	/* Frames between two zero time stamps. The header asks for at least 10923. */
	kPeriodFrames = 16384,
};

/* 48 kHz only: the HDMI audio block runs at the rate the driver programmed (48 kHz). */
static const Float64 kRates[] = {48000.0};
#define NA_RATE_COUNT ((UInt32)(sizeof kRates / sizeof kRates[0]))

/* The volume's range; the slider's lowest point is silence (scalar_to_db). */
static const Float32 kVolumeMinDb = -64.0f;
static const Float32 kVolumeMaxDb = 0.0f;

static struct {
	_Atomic(ULONG) refs;
	AudioServerPlugInHostRef host;
	double ticks_per_second;
	pthread_mutex_t io_lock; /* serialises StartIO/StopIO */
	UInt32 io_clients;	 /* under io_lock */
	_Atomic(bool) published; /* the device exists for the host; flipped under io_lock */
	_Atomic(bool) running;
	_Atomic(double) rate;
	_Atomic(UInt64) anchor; /* host time of sample 0 of the current timeline */
	_Atomic(UInt64) seed;
	_Atomic(float) volume; /* scalar 0..1 */
	_Atomic(UInt32) muted;
	Float32 gain; /* the gain the last chunk ended on: the IO thread's own */
	/* The HDMI connection, under io_lock: opened on the first StartIO, closed on the last
	 * StopIO.  ring is the mapped shared ring; feeding says the kernel feeds it. */
	io_connect_t connection;
	struct dtv_hdmiaudio_ring_header *ring;
	mach_vm_address_t ring_address;
	mach_vm_size_t ring_size;
	_Atomic(bool) feeding;
	_Atomic(UInt32) dropped; /* frames that did not fit in the ring */
	bool warned;		 /* the one line about a failed open is logged once */
	bool choice_started;	 /* the monitor was started in Initialize */
} g = {
    .io_lock = PTHREAD_MUTEX_INITIALIZER,
    .rate = 48000.0,
    .seed = 1,
    .volume = 1.0f,
};

/* ---- The choice monitor (tools/audio/common/dtv_audio_choice.c) ---------------------------- */

static struct dtv_audio_choice_monitor g_choice;

static bool ha_choice_is_published(void *ctx)
{
	(void)ctx;
	return atomic_load(&g.published);
}

static void ha_choice_set_published(void *ctx, bool published)
{
	(void)ctx;
	pthread_mutex_lock(&g.io_lock);
	atomic_store(&g.published, published);
	pthread_mutex_unlock(&g.io_lock);
}

/* Hide only when no IO runs: under io_lock, so a racing StartIO either wins (the count is
 * not zero and the hide waits for its StopIO) or sees the device already hidden and
 * refuses. */
static bool ha_choice_try_hide(void *ctx)
{
	bool hidden = false;

	(void)ctx;
	pthread_mutex_lock(&g.io_lock);
	if (g.io_clients == 0) {
		atomic_store(&g.published, false);
		hidden = true;
	}
	pthread_mutex_unlock(&g.io_lock);
	return hidden;
}

static const struct dtv_audio_choice_plug_in ha_choice_plug_in = {
    NULL,
    ha_choice_is_published,
    ha_choice_set_published,
    ha_choice_try_hide,
};

/* ---------------------------------------------------------------------------------------------- */
/* Small helpers                                                                                  */

static bool rate_supported(Float64 rate)
{
	for (UInt32 i = 0; i < NA_RATE_COUNT; i++)
		if (rate == kRates[i])
			return true;
	return false;
}

static AudioStreamBasicDescription stream_format(Float64 rate)
{
	AudioStreamBasicDescription f;
	memset(&f, 0, sizeof f);
	f.mSampleRate = rate;
	f.mFormatID = kAudioFormatLinearPCM;
	f.mFormatFlags = kAudioFormatFlagsNativeFloatPacked;
	f.mBytesPerPacket = kBytesPerFrame;
	f.mFramesPerPacket = 1;
	f.mBytesPerFrame = kBytesPerFrame;
	f.mChannelsPerFrame = kChannels;
	f.mBitsPerChannel = 32;
	return f;
}

static bool format_acceptable(const AudioStreamBasicDescription *f)
{
	return f->mFormatID == kAudioFormatLinearPCM &&
	       f->mFormatFlags == kAudioFormatFlagsNativeFloatPacked &&
	       f->mChannelsPerFrame == kChannels && f->mBitsPerChannel == 32 &&
	       f->mBytesPerFrame == kBytesPerFrame && f->mFramesPerPacket == 1 &&
	       f->mBytesPerPacket == kBytesPerFrame && rate_supported(f->mSampleRate);
}

static Float32 clamp01(Float32 v)
{
	return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

/* The slider's position to the volume: its cube, as PulseAudio's sliders, so that half way is -18
 * dB. In a straight line over 64 dB half way was -32 dB, next to nothing (m27-hw-108). */
static Float32 scalar_to_db(Float32 s)
{
	Float32 c = clamp01(s);

	return c <= 0.0f ? kVolumeMinDb : fmaxf(kVolumeMinDb, 60.0f * log10f(c));
}

static Float32 db_to_scalar(Float32 db)
{
	return db <= kVolumeMinDb ? 0.0f : clamp01(powf(10.0f, db / 60.0f));
}

/* The current zero time stamp, computed rather than stored: the n-th period boundary at or before
 * now. Safe on the IO thread (atomics only, no locks). */
static void current_zero_stamp(Float64 *sample_time, UInt64 *host_time, UInt64 *seed)
{
	const double ticks_per_period =
	    (double)kPeriodFrames * g.ticks_per_second / atomic_load(&g.rate);
	const UInt64 anchor = atomic_load(&g.anchor);
	const UInt64 now = mach_absolute_time();
	const UInt64 periods =
	    now > anchor ? (UInt64)((double)(now - anchor) / ticks_per_period) : 0;
	*sample_time = (Float64)periods * kPeriodFrames;
	*host_time = anchor + (UInt64)((double)periods * ticks_per_period);
	*seed = atomic_load(&g.seed);
}

/* ---------------------------------------------------------------------------------------------- */
/* Property replies
 *
 * One function per object answers every property it has. It writes through a Reply, which either
 * only counts bytes (out == NULL: HasProperty and GetPropertyDataSize) or copies them into the
 * caller's buffer (GetPropertyData). That keeps "has", "size" and "data" from drifting apart.    */

typedef struct {
	void *out; /* NULL when measuring */
	UInt32 room;
	UInt32 used;
} Reply;

static OSStatus reply_bytes(Reply *r, const void *src, UInt32 len)
{
	if (r->out) {
		if (len > r->room - r->used)
			return kAudioHardwareBadPropertySizeError;
		if (len)
			memcpy((char *)r->out + r->used, src, len);
	}
	r->used += len;
	return noErr;
}

/* Arrays return as many whole items as fit. */
static OSStatus reply_items(Reply *r, const void *items, UInt32 count, UInt32 item_size)
{
	if (r->out) {
		const UInt32 fit = (r->room - r->used) / item_size;
		if (count > fit)
			count = fit;
	}
	return reply_bytes(r, items, count * item_size);
}

static OSStatus reply_u32(Reply *r, UInt32 v)
{
	return reply_bytes(r, &v, sizeof v);
}

static OSStatus reply_f32(Reply *r, Float32 v)
{
	return reply_bytes(r, &v, sizeof v);
}

static OSStatus reply_f64(Reply *r, Float64 v)
{
	return reply_bytes(r, &v, sizeof v);
}

/* CF objects are returned retained; the caller releases them. */
static OSStatus reply_cf(Reply *r, CFTypeRef obj)
{
	if (r->out && r->room - r->used < sizeof obj)
		return kAudioHardwareBadPropertySizeError;
	if (r->out)
		CFRetain(obj);
	return reply_bytes(r, &obj, sizeof obj);
}

/* In-place conversions read their input from the caller's buffer. */
static OSStatus reply_convert(Reply *r, Float32 (*convert)(Float32))
{
	if (!r->out)
		return reply_f32(r, 0.0f);
	if (r->room < sizeof(Float32))
		return kAudioHardwareBadPropertySizeError;
	Float32 v;
	memcpy(&v, r->out, sizeof v);
	return reply_f32(r, convert(v));
}

static OSStatus reply_formats(Reply *r)
{
	AudioStreamRangedDescription list[NA_RATE_COUNT];
	for (UInt32 i = 0; i < NA_RATE_COUNT; i++) {
		list[i].mFormat = stream_format(kRates[i]);
		list[i].mSampleRateRange.mMinimum = kRates[i];
		list[i].mSampleRateRange.mMaximum = kRates[i];
	}
	return reply_items(r, list, NA_RATE_COUNT, sizeof list[0]);
}

static OSStatus describe_plugin(const AudioObjectPropertyAddress *a, UInt32 qsize,
				const void *qdata, Reply *r)
{
	static const AudioObjectID devices[] = {kObjDevice};
	const bool published = atomic_load(&g.published);

	switch (a->mSelector) {
	case kAudioObjectPropertyBaseClass:
		return reply_u32(r, kAudioObjectClassID);
	case kAudioObjectPropertyClass:
		return reply_u32(r, kAudioPlugInClassID);
	case kAudioObjectPropertyOwner:
		return reply_u32(r, kAudioObjectUnknown);
	case kAudioObjectPropertyManufacturer:
		return reply_cf(r, CFSTR(NA_MAKER));
	case kAudioObjectPropertyOwnedObjects:
	case kAudioPlugInPropertyDeviceList:
		return reply_items(r, devices, published ? 1u : 0u, sizeof devices[0]);
	case kAudioPlugInPropertyBoxList:
	case kAudioPlugInPropertyClockDeviceList:
		return reply_items(r, NULL, 0, sizeof(AudioObjectID));
	case kAudioPlugInPropertyTranslateUIDToDevice: {
		AudioObjectID found = kAudioObjectUnknown;
		if (r->out && published) {
			if (!qdata || qsize < sizeof(CFStringRef))
				return kAudioHardwareBadPropertySizeError;
			CFStringRef uid;
			memcpy(&uid, qdata, sizeof uid);
			if (uid &&
			    CFStringCompare(uid, CFSTR(NA_DEVICE_UID), 0) == kCFCompareEqualTo)
				found = kObjDevice;
		}
		return reply_u32(r, found);
	}
	case kAudioPlugInPropertyResourceBundle:
		return reply_cf(r, CFSTR(""));
	default:
		return kAudioHardwareUnknownPropertyError;
	}
}

static OSStatus describe_device(const AudioObjectPropertyAddress *a, Reply *r)
{
	static const AudioObjectID children[] = {kObjStream, kObjVolume, kObjMute};
	static const AudioObjectID controls[] = {kObjVolume, kObjMute};
	static const AudioObjectID self[] = {kObjDevice};
	static const UInt32 stereo_pair[] = {1, 2};
	const bool input_scope = a->mScope == kAudioObjectPropertyScopeInput;

	switch (a->mSelector) {
	case kAudioObjectPropertyBaseClass:
		return reply_u32(r, kAudioObjectClassID);
	case kAudioObjectPropertyClass:
		return reply_u32(r, kAudioDeviceClassID);
	case kAudioObjectPropertyOwner:
		return reply_u32(r, kObjPlugIn);
	case kAudioObjectPropertyName:
		return reply_cf(r, CFSTR(NA_DEVICE_NAME));
	case kAudioObjectPropertyManufacturer:
		return reply_cf(r, CFSTR(NA_MAKER));
	case kAudioObjectPropertyOwnedObjects:
		return reply_items(r, children, input_scope ? 0 : 3, sizeof children[0]);
	case kAudioDevicePropertyConfigurationApplication:
		return reply_cf(r, CFSTR("com.apple.audio.AudioMIDISetup"));
	case kAudioDevicePropertyDeviceUID:
		return reply_cf(r, CFSTR(NA_DEVICE_UID));
	case kAudioDevicePropertyModelUID:
		return reply_cf(r, CFSTR(NA_MODEL_UID));
	case kAudioDevicePropertyTransportType:
		return reply_u32(r, kAudioDeviceTransportTypeVirtual);
	case kAudioDevicePropertyRelatedDevices:
		return reply_items(r, self, 1, sizeof self[0]);
	case kAudioDevicePropertyClockDomain:
		return reply_u32(r, 0);
	case kAudioDevicePropertyDeviceIsAlive:
		return reply_u32(r, 1);
	case kAudioDevicePropertyDeviceIsRunning:
		return reply_u32(r, atomic_load(&g.running) ? 1 : 0);
	case kAudioDevicePropertyDeviceCanBeDefaultDevice:
		return reply_u32(r, input_scope ? 0 : 1);
	case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
		return reply_u32(r, input_scope ? 0 : 1);
	case kAudioDevicePropertyLatency: /* what the kernel queues ahead of the DMA */
		return reply_u32(r, DTV_HDMIAUDIO_FEED_START);
	case kAudioDevicePropertySafetyOffset:
		return reply_u32(r, 0);
	case kAudioDevicePropertyStreams:
		return reply_items(r, children, input_scope ? 0 : 1, sizeof children[0]);
	case kAudioObjectPropertyControlList:
		return reply_items(r, controls, 2, sizeof controls[0]);
	case kAudioDevicePropertyNominalSampleRate:
		return reply_f64(r, atomic_load(&g.rate));
	case kAudioDevicePropertyAvailableNominalSampleRates: {
		AudioValueRange ranges[NA_RATE_COUNT];
		for (UInt32 i = 0; i < NA_RATE_COUNT; i++)
			ranges[i] = (AudioValueRange){kRates[i], kRates[i]};
		return reply_items(r, ranges, NA_RATE_COUNT, sizeof ranges[0]);
	}
	case kAudioDevicePropertyIsHidden:
		return reply_u32(r, 0);
	case kAudioDevicePropertyPreferredChannelsForStereo:
		return reply_bytes(r, stereo_pair, sizeof stereo_pair);
	case kAudioDevicePropertyPreferredChannelLayout: {
		/* AudioChannelLayout ends in a one-element array; room for the second description
		 * follows it. */
		struct {
			AudioChannelLayout layout;
			AudioChannelDescription right;
		} stereo;
		memset(&stereo, 0, sizeof stereo);
		stereo.layout.mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
		stereo.layout.mNumberChannelDescriptions = 2;
		stereo.layout.mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
		stereo.right.mChannelLabel = kAudioChannelLabel_Right;
		const UInt32 size = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) +
					     2 * sizeof(AudioChannelDescription));
		_Static_assert(offsetof(AudioChannelLayout, mChannelDescriptions) +
				       2 * sizeof(AudioChannelDescription) <=
				   sizeof stereo,
			       "stereo layout does not fit");
		return reply_bytes(r, &stereo, size);
	}
	case kAudioDevicePropertyZeroTimeStampPeriod:
		return reply_u32(r, kPeriodFrames);
	case kAudioDevicePropertyClockIsStable:
		return reply_u32(r, 1);
	case kAudioDevicePropertyClockAlgorithm:
		/* The stamps are exact multiples of the period, so they need no smoothing. */
		return reply_u32(r, kAudioDeviceClockAlgorithmRaw);
	default:
		return kAudioHardwareUnknownPropertyError;
	}
}

static OSStatus describe_stream(const AudioObjectPropertyAddress *a, Reply *r)
{
	switch (a->mSelector) {
	case kAudioObjectPropertyBaseClass:
		return reply_u32(r, kAudioObjectClassID);
	case kAudioObjectPropertyClass:
		return reply_u32(r, kAudioStreamClassID);
	case kAudioObjectPropertyOwner:
		return reply_u32(r, kObjDevice);
	case kAudioObjectPropertyName:
		return reply_cf(r, CFSTR(NA_DEVICE_NAME " output"));
	case kAudioObjectPropertyOwnedObjects:
		return reply_items(r, NULL, 0, sizeof(AudioObjectID));
	case kAudioStreamPropertyIsActive:
		return reply_u32(r, 1);
	case kAudioStreamPropertyDirection:
		return reply_u32(r, 0); /* output */
	case kAudioStreamPropertyTerminalType:
		return reply_u32(r, kAudioStreamTerminalTypeSpeaker);
	case kAudioStreamPropertyStartingChannel:
		return reply_u32(r, 1);
	case kAudioStreamPropertyLatency:
		return reply_u32(r, 0);
	case kAudioStreamPropertyVirtualFormat:
	case kAudioStreamPropertyPhysicalFormat: {
		const AudioStreamBasicDescription f = stream_format(atomic_load(&g.rate));
		return reply_bytes(r, &f, sizeof f);
	}
	case kAudioStreamPropertyAvailableVirtualFormats:
	case kAudioStreamPropertyAvailablePhysicalFormats:
		return reply_formats(r);
	default:
		return kAudioHardwareUnknownPropertyError;
	}
}

/* Properties every control has. */
static OSStatus describe_control_common(const AudioObjectPropertyAddress *a, AudioClassID base,
					AudioClassID cls, Reply *r)
{
	switch (a->mSelector) {
	case kAudioObjectPropertyBaseClass:
		return reply_u32(r, base);
	case kAudioObjectPropertyClass:
		return reply_u32(r, cls);
	case kAudioObjectPropertyOwner:
		return reply_u32(r, kObjDevice);
	case kAudioObjectPropertyOwnedObjects:
		return reply_items(r, NULL, 0, sizeof(AudioObjectID));
	case kAudioControlPropertyScope:
		return reply_u32(r, kAudioObjectPropertyScopeOutput);
	case kAudioControlPropertyElement:
		return reply_u32(r, kAudioObjectPropertyElementMain);
	default:
		return kAudioHardwareUnknownPropertyError;
	}
}

static OSStatus describe_volume(const AudioObjectPropertyAddress *a, Reply *r)
{
	switch (a->mSelector) {
	case kAudioLevelControlPropertyScalarValue:
		return reply_f32(r, atomic_load(&g.volume));
	case kAudioLevelControlPropertyDecibelValue:
		return reply_f32(r, scalar_to_db(atomic_load(&g.volume)));
	case kAudioLevelControlPropertyDecibelRange: {
		const AudioValueRange range = {kVolumeMinDb, kVolumeMaxDb};
		return reply_bytes(r, &range, sizeof range);
	}
	case kAudioLevelControlPropertyConvertScalarToDecibels:
		return reply_convert(r, scalar_to_db);
	case kAudioLevelControlPropertyConvertDecibelsToScalar:
		return reply_convert(r, db_to_scalar);
	default:
		return describe_control_common(a, kAudioLevelControlClassID,
					       kAudioVolumeControlClassID, r);
	}
}

static OSStatus describe_mute(const AudioObjectPropertyAddress *a, Reply *r)
{
	if (a->mSelector == kAudioBooleanControlPropertyValue)
		return reply_u32(r, atomic_load(&g.muted));
	return describe_control_common(a, kAudioBooleanControlClassID, kAudioMuteControlClassID, r);
}

static OSStatus describe(AudioObjectID obj, const AudioObjectPropertyAddress *a, UInt32 qsize,
			 const void *qdata, Reply *r)
{
	if (!a)
		return kAudioHardwareIllegalOperationError;
	/* A hidden device answers as no object at all; the host re-reads the plug-in's
	 * lists on the notification and never asks. */
	if (obj != kObjPlugIn && !atomic_load(&g.published))
		return kAudioHardwareBadObjectError;
	switch (obj) {
	case kObjPlugIn:
		return describe_plugin(a, qsize, qdata, r);
	case kObjDevice:
		return describe_device(a, r);
	case kObjStream:
		return describe_stream(a, r);
	case kObjVolume:
		return describe_volume(a, r);
	case kObjMute:
		return describe_mute(a, r);
	default:
		return kAudioHardwareBadObjectError;
	}
}

/* ---------------------------------------------------------------------------------------------- */
/* Changing things                                                                                */

static bool property_settable(AudioObjectID obj, AudioObjectPropertySelector sel)
{
	switch (obj) {
	case kObjDevice:
		return sel == kAudioDevicePropertyNominalSampleRate;
	case kObjStream:
		return sel == kAudioStreamPropertyVirtualFormat ||
		       sel == kAudioStreamPropertyPhysicalFormat;
	case kObjVolume:
		return sel == kAudioLevelControlPropertyScalarValue ||
		       sel == kAudioLevelControlPropertyDecibelValue;
	case kObjMute:
		return sel == kAudioBooleanControlPropertyValue;
	default:
		return false;
	}
}

static void notify(AudioObjectID obj, const AudioObjectPropertySelector *sels, UInt32 count)
{
	AudioObjectPropertyAddress addrs[2];
	if (!g.host || count > 2)
		return;
	for (UInt32 i = 0; i < count; i++)
		addrs[i] = (AudioObjectPropertyAddress){sels[i], kAudioObjectPropertyScopeGlobal,
							kAudioObjectPropertyElementMain};
	g.host->PropertiesChanged(g.host, obj, count, addrs);
}

/* A new rate changes IO, so the host has to stop IO and call PerformDeviceConfigurationChange()
 * first. The requested rate travels as the change action. */
static OSStatus request_rate(Float64 rate)
{
	if (!rate_supported(rate))
		return kAudioDeviceUnsupportedFormatError;
	if (rate == atomic_load(&g.rate))
		return noErr;
	if (!g.host)
		return kAudioHardwareNotRunningError;
	return g.host->RequestDeviceConfigurationChange(g.host, kObjDevice, (UInt64)rate, NULL);
}

static void set_volume(Float32 scalar)
{
	static const AudioObjectPropertySelector changed[] = {
	    kAudioLevelControlPropertyScalarValue, kAudioLevelControlPropertyDecibelValue};
	atomic_store(&g.volume, clamp01(scalar));
	notify(kObjVolume, changed, 2);
}

static OSStatus set_property(AudioObjectID obj, const AudioObjectPropertyAddress *a, UInt32 size,
			     const void *data)
{
	switch (obj) {
	case kObjDevice: {
		Float64 rate;
		if (size < sizeof rate)
			return kAudioHardwareBadPropertySizeError;
		memcpy(&rate, data, sizeof rate);
		return request_rate(rate);
	}
	case kObjStream: {
		AudioStreamBasicDescription f;
		if (size < sizeof f)
			return kAudioHardwareBadPropertySizeError;
		memcpy(&f, data, sizeof f);
		if (!format_acceptable(&f))
			return kAudioDeviceUnsupportedFormatError;
		return request_rate(f.mSampleRate);
	}
	case kObjVolume: {
		Float32 v;
		if (size < sizeof v)
			return kAudioHardwareBadPropertySizeError;
		memcpy(&v, data, sizeof v);
		set_volume(a->mSelector == kAudioLevelControlPropertyDecibelValue ? db_to_scalar(v)
										  : v);
		return noErr;
	}
	case kObjMute: {
		static const AudioObjectPropertySelector changed[] = {
		    kAudioBooleanControlPropertyValue};
		UInt32 v;
		if (size < sizeof v)
			return kAudioHardwareBadPropertySizeError;
		memcpy(&v, data, sizeof v);
		atomic_store(&g.muted, v ? 1u : 0u);
		notify(kObjMute, changed, 1);
		return noErr;
	}
	default:
		return kAudioHardwareBadObjectError;
	}
}

/* ---------------------------------------------------------------------------------------------- */
/* AudioServerPlugInDriverInterface                                                               */

/* The IO-thread entry points carry the header's real-time attribute. */
static OSStatus na_zero_time_stamp(AudioServerPlugInDriverRef driver, AudioObjectID device,
				   UInt32 client, Float64 *sample_time, UInt64 *host_time,
				   UInt64 *seed) CA_REALTIME_API;
static OSStatus na_io_phase(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
			    UInt32 op, UInt32 frames,
			    const AudioServerPlugInIOCycleInfo *cycle) CA_REALTIME_API;
static OSStatus na_do_io(AudioServerPlugInDriverRef driver, AudioObjectID device,
			 AudioObjectID stream, UInt32 client, UInt32 op, UInt32 frames,
			 const AudioServerPlugInIOCycleInfo *cycle, void *main_buffer,
			 void *secondary_buffer) CA_REALTIME_API;

static AudioServerPlugInDriverInterface g_interface;
static AudioServerPlugInDriverInterface *g_interface_ptr = &g_interface;
#define NA_DRIVER (&g_interface_ptr) /* an AudioServerPlugInDriverRef */

static ULONG na_add_ref(void *driver)
{
	if (driver != NA_DRIVER)
		return 0;
	return atomic_fetch_add(&g.refs, 1) + 1;
}

static ULONG na_release(void *driver)
{
	if (driver != NA_DRIVER)
		return 0;
	ULONG refs = atomic_load(&g.refs);
	/* The driver is static, so the count only reports; it never frees anything. */
	while (refs > 0 && !atomic_compare_exchange_weak(&g.refs, &refs, refs - 1)) {
	}
	return refs > 0 ? refs - 1 : 0;
}

static HRESULT na_query_interface(void *driver, REFIID iid, LPVOID *out)
{
	if (!out)
		return E_POINTER;
	*out = NULL;
	if (driver != NA_DRIVER)
		return E_NOINTERFACE;
	CFUUIDRef asked = CFUUIDCreateFromUUIDBytes(NULL, iid);
	if (!asked)
		return E_OUTOFMEMORY;
	const bool known =
	    CFEqual(asked, IUnknownUUID) || CFEqual(asked, kAudioServerPlugInDriverInterfaceUUID);
	CFRelease(asked);
	if (!known)
		return E_NOINTERFACE;
	na_add_ref(driver);
	*out = driver;
	return S_OK;
}

static OSStatus na_initialize(AudioServerPlugInDriverRef driver, AudioServerPlugInHostRef host)
{
	if (driver != NA_DRIVER)
		return kAudioHardwareBadObjectError;
	mach_timebase_info_data_t tb;
	if (mach_timebase_info(&tb) != KERN_SUCCESS || tb.numer == 0)
		return kAudioHardwareUnspecifiedError;
	g.ticks_per_second = 1.0e9 * (double)tb.denom / (double)tb.numer;
	g.host = host;
	if (!g.choice_started) {
		g.choice_started = true;
		/* The HDMI side of the one rule: publish when the service is up and the sink
		 * takes sound. */
		dtv_audio_choice_start(&g_choice, &ha_choice_plug_in, host, kObjDevice, true,
				       "DtvHdmiAudio");
	}
	return noErr;
}

static OSStatus na_create_device(AudioServerPlugInDriverRef driver, CFDictionaryRef description,
				 const AudioServerPlugInClientInfo *client, AudioObjectID *out)
{
	(void)driver, (void)description, (void)client, (void)out;
	return kAudioHardwareUnsupportedOperationError;
}

static OSStatus na_destroy_device(AudioServerPlugInDriverRef driver, AudioObjectID device)
{
	(void)driver, (void)device;
	return kAudioHardwareUnsupportedOperationError;
}

static OSStatus na_client_changed(AudioServerPlugInDriverRef driver, AudioObjectID device,
				  const AudioServerPlugInClientInfo *client)
{
	(void)client;
	if (driver != NA_DRIVER)
		return kAudioHardwareBadObjectError;
	return device == kObjDevice ? noErr : kAudioHardwareBadDeviceError;
}

static OSStatus na_perform_change(AudioServerPlugInDriverRef driver, AudioObjectID device,
				  UInt64 action, void *info)
{
	(void)info;
	if (driver != NA_DRIVER)
		return kAudioHardwareBadObjectError;
	if (dtv_audio_choice_perform_change(&g_choice, action))
		return noErr;
	if (device != kObjDevice)
		return kAudioHardwareBadDeviceError;
	const Float64 rate = (Float64)action;
	if (!rate_supported(rate))
		return kAudioDeviceUnsupportedFormatError;
	atomic_store(&g.rate, rate);
	return noErr;
}

static OSStatus na_abort_change(AudioServerPlugInDriverRef driver, AudioObjectID device,
				UInt64 action, void *info)
{
	(void)info;
	if (driver != NA_DRIVER)
		return kAudioHardwareBadObjectError;
	if (dtv_audio_choice_abort_change(&g_choice, action))
		return noErr;
	return device == kObjDevice ? noErr : kAudioHardwareBadDeviceError;
}

static Boolean na_has_property(AudioServerPlugInDriverRef driver, AudioObjectID obj, pid_t pid,
			       const AudioObjectPropertyAddress *a)
{
	(void)pid;
	Reply probe = {0};
	return driver == NA_DRIVER && describe(obj, a, 0, NULL, &probe) == noErr;
}

static OSStatus na_is_settable(AudioServerPlugInDriverRef driver, AudioObjectID obj, pid_t pid,
			       const AudioObjectPropertyAddress *a, Boolean *out)
{
	(void)pid;
	if (driver != NA_DRIVER)
		return kAudioHardwareBadObjectError;
	if (!a || !out)
		return kAudioHardwareIllegalOperationError;
	Reply probe = {0};
	const OSStatus st = describe(obj, a, 0, NULL, &probe);
	if (st != noErr)
		return st;
	*out = property_settable(obj, a->mSelector);
	return noErr;
}

static OSStatus na_get_size(AudioServerPlugInDriverRef driver, AudioObjectID obj, pid_t pid,
			    const AudioObjectPropertyAddress *a, UInt32 qsize, const void *qdata,
			    UInt32 *out)
{
	(void)pid;
	if (driver != NA_DRIVER)
		return kAudioHardwareBadObjectError;
	if (!out)
		return kAudioHardwareIllegalOperationError;
	Reply probe = {0};
	const OSStatus st = describe(obj, a, qsize, qdata, &probe);
	if (st == noErr)
		*out = probe.used;
	return st;
}

static OSStatus na_get_data(AudioServerPlugInDriverRef driver, AudioObjectID obj, pid_t pid,
			    const AudioObjectPropertyAddress *a, UInt32 qsize, const void *qdata,
			    UInt32 size, UInt32 *out_size, void *out)
{
	(void)pid;
	if (driver != NA_DRIVER)
		return kAudioHardwareBadObjectError;
	if (!out || !out_size)
		return kAudioHardwareIllegalOperationError;
	Reply reply = {out, size, 0};
	const OSStatus st = describe(obj, a, qsize, qdata, &reply);
	if (st == noErr)
		*out_size = reply.used;
	return st;
}

static OSStatus na_set_data(AudioServerPlugInDriverRef driver, AudioObjectID obj, pid_t pid,
			    const AudioObjectPropertyAddress *a, UInt32 qsize, const void *qdata,
			    UInt32 size, const void *data)
{
	(void)pid, (void)qsize, (void)qdata;
	if (driver != NA_DRIVER)
		return kAudioHardwareBadObjectError;
	if (!a || !data)
		return kAudioHardwareIllegalOperationError;
	Reply probe = {0};
	const OSStatus st = describe(obj, a, 0, NULL, &probe);
	if (st != noErr)
		return st;
	if (!property_settable(obj, a->mSelector))
		return kAudioHardwareUnsupportedOperationError;
	return set_property(obj, a, size, data);
}

/* ---------------------------------------------------------------------------------------------- */
/* The HDMI connection                                                                            */

/* One line, once: when the driver cannot be opened the device stays silent, exactly like the
 * null device, and StartIO still succeeds. */
static void ha_warn(const char *what, kern_return_t kr)
{
	if (!g.warned) {
		g.warned = true;
		/* The plug-in's host has no visible stderr: the system log carries it. */
		os_log_error(OS_LOG_DEFAULT,
			     "DtvHdmiAudio: %{public}s (0x%x): silent, like the null device", what,
			     kr);
	}
}

/* Stop the feed, unmap the ring and close the connection.  Called with io_lock held. */
static void ha_close(void)
{
	if (g.connection == IO_OBJECT_NULL)
		return;
	if (atomic_load_explicit(&g.feeding, memory_order_acquire)) {
		atomic_store_explicit(&g.feeding, false, memory_order_release);
		(void)IOConnectCallScalarMethod(g.connection, 1, NULL, 0, NULL, NULL);
	}
	if (g.ring != NULL) {
		(void)IOConnectUnmapMemory64(g.connection, 0, mach_task_self(), g.ring_address);
		g.ring = NULL;
	}
	(void)IOServiceClose(g.connection);
	g.connection = IO_OBJECT_NULL;
}

/* Open the driver, map the shared ring (type 0) and start the feed (method 0).  Never fails
 * the caller: on any error the device is silent, as the null device is.  Called with io_lock
 * held, on the first StartIO. */
static void ha_open(void)
{
	io_service_t service;
	kern_return_t kr;

	service =
	    IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("DtvHdmiAudio"));
	if (service == IO_OBJECT_NULL) {
		ha_warn("no DtvHdmiAudio driver (boot argument dtvhdmiaudio=3)", 0);
		return;
	}
	kr = IOServiceOpen(service, mach_task_self(), 0, &g.connection);
	IOObjectRelease(service);
	if (kr != KERN_SUCCESS) {
		ha_warn("the driver does not open", kr);
		return;
	}
	kr = IOConnectMapMemory64(g.connection, 0, mach_task_self(), &g.ring_address, &g.ring_size,
				  kIOMapAnywhere);
	if (kr != KERN_SUCCESS) {
		ha_warn("the shared ring does not map", kr);
		ha_close();
		return;
	}
	g.ring = (struct dtv_hdmiaudio_ring_header *)g.ring_address;
	if (g.ring_size < DTV_HDMIAUDIO_RING_BYTES(DTV_HDMIAUDIO_FEED_FRAMES) ||
	    !dtv_hdmiaudio_ring_ok(g.ring)) {
		ha_warn("the shared ring is not the expected one", 0);
		ha_close();
		return;
	}
	kr = IOConnectCallScalarMethod(g.connection, 0, NULL, 0, NULL, NULL);
	if (kr != KERN_SUCCESS) {
		ha_warn("the feed does not start", kr);
		ha_close();
		return;
	}
	atomic_store_explicit(&g.feeding, true, memory_order_release);
}

/* The gain the controls ask for: 0 when muted or at the bottom of the slider. */
static Float32 wanted_gain(void)
{
	Float32 volume = atomic_load_explicit(&g.volume, memory_order_relaxed);

	if (atomic_load_explicit(&g.muted, memory_order_relaxed) != 0 || volume <= 0.0f)
		return 0.0f;
	return volume >= 1.0f ? 1.0f : powf(10.0f, scalar_to_db(volume) / 20.0f);
}

/* The mixed float frames to the ring: convert to int16 (clamped) and copy in bounded chunks.
 * The ring is never overrun -- frames that do not fit are skipped and counted.  Runs on the IO
 * thread; the buffer is the host's interleaved stereo mix (the stream's format). */
static void ha_write_mix(const Float32 *mix, UInt32 frames)
{
	enum { kChunkFrames = 256 };
	int16_t pcm[2 * kChunkFrames];
	struct dtv_hdmiaudio_ring_header *ring = g.ring;
	Float32 target = wanted_gain();
	UInt32 done = 0;

	if (ring == NULL)
		return;
	while (done < frames) {
		UInt32 n = frames - done;
		UInt32 wrote;

		if (n > kChunkFrames)
			n = kChunkFrames;
		dtv_hdmiaudio_ring_mix(pcm, mix + 2 * done, n, g.gain, target);
		g.gain = target;
		wrote = dtv_hdmiaudio_ring_put(ring, pcm, n);
		if (wrote < n)
			atomic_fetch_add_explicit(&g.dropped, n - wrote, memory_order_relaxed);
		done += n;
	}
}

static OSStatus na_start_io(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client)
{
	(void)client;
	if (driver != NA_DRIVER)
		return kAudioHardwareBadObjectError;
	if (device != kObjDevice)
		return kAudioHardwareBadDeviceError;
	pthread_mutex_lock(&g.io_lock);
	if (!atomic_load(&g.published)) {
		/* Hidden since the host last looked: refuse rather than run IO on a device
		 * that no longer exists. */
		pthread_mutex_unlock(&g.io_lock);
		return kAudioHardwareBadDeviceError;
	}
	if (g.io_clients++ == 0) {
		/* First client: start a new timeline now, and open the HDMI feed. */
		atomic_store(&g.anchor, mach_absolute_time());
		atomic_fetch_add(&g.seed, 1);
		atomic_store(&g.running, true);
		ha_open();
	}
	pthread_mutex_unlock(&g.io_lock);
	return noErr;
}

static OSStatus na_stop_io(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client)
{
	bool last = false;

	(void)client;
	if (driver != NA_DRIVER)
		return kAudioHardwareBadObjectError;
	if (device != kObjDevice)
		return kAudioHardwareBadDeviceError;
	pthread_mutex_lock(&g.io_lock);
	if (g.io_clients > 0 && --g.io_clients == 0) {
		atomic_store(&g.running, false);
		ha_close();
		last = true;
	}
	pthread_mutex_unlock(&g.io_lock);
	if (last) {
		/* No IO runs now: a hide the monitor is waiting for can complete. */
		dtv_audio_choice_io_stopped(&g_choice);
	}
	return noErr;
}

static OSStatus na_zero_time_stamp(AudioServerPlugInDriverRef driver, AudioObjectID device,
				   UInt32 client, Float64 *sample_time, UInt64 *host_time,
				   UInt64 *seed)
{
	(void)client;
	if (driver != NA_DRIVER)
		return kAudioHardwareBadObjectError;
	if (device != kObjDevice)
		return kAudioHardwareBadDeviceError;
	current_zero_stamp(sample_time, host_time, seed);
	return noErr;
}

static OSStatus na_will_do(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
			   UInt32 op, Boolean *will_do, Boolean *in_place)
{
	(void)client;
	if (driver != NA_DRIVER)
		return kAudioHardwareBadObjectError;
	if (device != kObjDevice)
		return kAudioHardwareBadDeviceError;
	/* Only the final write is needed; it is where the samples get dropped. */
	if (will_do)
		*will_do = op == kAudioServerPlugInIOOperationWriteMix;
	if (in_place)
		*in_place = true;
	return noErr;
}

static OSStatus na_io_phase(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
			    UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle)
{
	(void)client, (void)op, (void)frames, (void)cycle;
	if (driver != NA_DRIVER)
		return kAudioHardwareBadObjectError;
	return device == kObjDevice ? noErr : kAudioHardwareBadDeviceError;
}

static OSStatus na_do_io(AudioServerPlugInDriverRef driver, AudioObjectID device,
			 AudioObjectID stream, UInt32 client, UInt32 op, UInt32 frames,
			 const AudioServerPlugInIOCycleInfo *cycle, void *main_buffer,
			 void *secondary_buffer)
{
	(void)client, (void)cycle, (void)secondary_buffer;
	if (driver != NA_DRIVER)
		return kAudioHardwareBadObjectError;
	if (device != kObjDevice)
		return kAudioHardwareBadDeviceError;
	if (stream != kObjStream)
		return kAudioHardwareBadStreamError;
	/* The mixed output goes into the HDMI ring while the feed is open; without it the
	 * samples are discarded, exactly as the null device discards them. */
	if (op == kAudioServerPlugInIOOperationWriteMix && main_buffer != NULL &&
	    atomic_load_explicit(&g.feeding, memory_order_acquire))
		ha_write_mix((const Float32 *)main_buffer, frames);
	return noErr;
}

static AudioServerPlugInDriverInterface g_interface = {
    ._reserved = NULL,
    .QueryInterface = na_query_interface,
    .AddRef = na_add_ref,
    .Release = na_release,
    .Initialize = na_initialize,
    .CreateDevice = na_create_device,
    .DestroyDevice = na_destroy_device,
    .AddDeviceClient = na_client_changed,
    .RemoveDeviceClient = na_client_changed,
    .PerformDeviceConfigurationChange = na_perform_change,
    .AbortDeviceConfigurationChange = na_abort_change,
    .HasProperty = na_has_property,
    .IsPropertySettable = na_is_settable,
    .GetPropertyDataSize = na_get_size,
    .GetPropertyData = na_get_data,
    .SetPropertyData = na_set_data,
    .StartIO = na_start_io,
    .StopIO = na_stop_io,
    .GetZeroTimeStamp = na_zero_time_stamp,
    .WillDoIOOperation = na_will_do,
    .BeginIOOperation = na_io_phase,
    .DoIOOperation = na_do_io,
    .EndIOOperation = na_io_phase,
};

/* CFPlugIn factory, named in Info.plist under CFPlugInFactories. */
__attribute__((visibility("default"))) void *DtvHdmiAudio_Create(CFAllocatorRef allocator,
								 CFUUIDRef type);

void *DtvHdmiAudio_Create(CFAllocatorRef allocator, CFUUIDRef type)
{
	(void)allocator;
	if (!type || !CFEqual(type, kAudioServerPlugInTypeUUID))
		return NULL;
	na_add_ref(NA_DRIVER);
	return NA_DRIVER;
}
