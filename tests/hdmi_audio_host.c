/*
 * Host test harness for tools/audio/hdmi/DtvHdmiAudio.c.
 *
 * Loads the host-arch DtvHdmiAudio bundle Mach-O directly with dlopen() (without installing
 * anything into /Library/Audio) and drives the choice monitor of
 * tools/audio/common/dtv_audio_choice.c over a fake platform: the host bundle leaves
 * dtv_audio_platform_get() undefined and this harness defines it (dlopen resolves the symbol
 * from the main executable).  Both published states, the change between them, the trust rule
 * when no EDID property exists, a refusal of the read, and a hide while IO runs -- the device
 * must stay listed until the host's StopIO and PerformDeviceConfigurationChange -- are
 * exercised headless, with no coreaudiod and no sound.
 *
 * The fake host records PropertiesChanged and RequestDeviceConfigurationChange but does not
 * answer them: the test emulates the host's side of the configuration change itself.  On the
 * first StartIO the plug-in looks up the real DtvHdmiAudio service, which this Mac does not
 * have: one line goes to the system log and the device stays silent, exactly as on a board
 * without dtvhdmiaudio=3 -- StartIO still succeeds.
 */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_audio_choice.h"

#define DEFAULT_BUNDLE_BIN "build/audio-host/DtvHdmiAudio.driver/Contents/MacOS/DtvHdmiAudio"
#define EXPECTED_NAME "Raspberry Pi HDMI"
#define EXPECTED_UID "org.darwin-pi5.audio.hdmi:output"

/* ---- The fake platform (the seam the host bundle leaves undefined) ------------------------- */

static struct dtv_audio_choice_input fake_input;
static bool fake_read_ok = true;
static void (*fake_watch_cb)(void *);
static void *fake_watch_ctx;
static struct {
	unsigned seconds;
	void (*cb)(void *);
	void *ctx;
} fake_timers[8];
static unsigned fake_timer_count;
static char fake_log[16][160];
static unsigned fake_log_count;

static bool fake_read(void *ctx, struct dtv_audio_choice_input *out)
{
	(void)ctx;
	*out = fake_input;
	return fake_read_ok;
}

static void fake_watch(void *ctx, void (*cb)(void *), void *cb_ctx)
{
	(void)ctx;
	fake_watch_cb = cb;
	fake_watch_ctx = cb_ctx;
}

static void fake_after(void *ctx, unsigned seconds, void (*cb)(void *), void *cb_ctx)
{
	(void)ctx;
	if (fake_timer_count >= sizeof fake_timers / sizeof fake_timers[0]) {
		fprintf(stderr, "FAIL: more timers than the fake holds\n");
		exit(1);
	}
	fake_timers[fake_timer_count].seconds = seconds;
	fake_timers[fake_timer_count].cb = cb;
	fake_timers[fake_timer_count].ctx = cb_ctx;
	fake_timer_count++;
}

static void fake_log_line(void *ctx, const char *line)
{
	(void)ctx;
	if (fake_log_count >= sizeof fake_log / sizeof fake_log[0]) {
		fprintf(stderr, "FAIL: more log lines than the fake holds\n");
		exit(1);
	}
	snprintf(fake_log[fake_log_count], sizeof fake_log[0], "%s", line);
	fake_log_count++;
}

static const struct dtv_audio_platform fake_platform = {
    NULL, fake_read, fake_watch, fake_after, fake_log_line,
};

const struct dtv_audio_platform *dtv_audio_platform_get(void)
{
	return &fake_platform;
}

static void fire_watch(void)
{
	if (!fake_watch_cb) {
		fprintf(stderr, "FAIL: no watch callback registered\n");
		exit(1);
	}
	fake_watch_cb(fake_watch_ctx);
}

static void fire_timer(unsigned i)
{
	if (i >= fake_timer_count) {
		fprintf(stderr, "FAIL: no timer %u\n", i);
		exit(1);
	}
	fake_timers[i].cb(fake_timers[i].ctx);
}

/* ---- The fake host ------------------------------------------------------------------------- */

static unsigned notify_count;
static AudioObjectID notify_obj;
static UInt32 notify_addr_count;
static AudioObjectPropertySelector notify_sels[4];
static unsigned request_count;
static UInt64 request_action;

static OSStatus fake_properties_changed(AudioServerPlugInHostRef host, AudioObjectID obj,
					UInt32 count, const AudioObjectPropertyAddress *addrs)
{
	UInt32 i;

	(void)host;
	notify_count++;
	notify_obj = obj;
	notify_addr_count = count;
	for (i = 0; i < count && i < 4; i++)
		notify_sels[i] = addrs[i].mSelector;
	return noErr;
}

static OSStatus fake_copy_from_storage(AudioServerPlugInHostRef host, CFStringRef key,
				       CFPropertyListRef *out_data)
{
	(void)host, (void)key;
	if (out_data)
		*out_data = NULL;
	return noErr;
}

static OSStatus fake_write_to_storage(AudioServerPlugInHostRef host, CFStringRef key,
				      CFPropertyListRef data)
{
	(void)host, (void)key, (void)data;
	return noErr;
}

static OSStatus fake_delete_from_storage(AudioServerPlugInHostRef host, CFStringRef key)
{
	(void)host, (void)key;
	return noErr;
}

/* Records the request and does NOT perform it: the test emulates the host's side. */
static OSStatus fake_request_config_change(AudioServerPlugInHostRef host, AudioObjectID device,
					   UInt64 action, void *info)
{
	(void)host, (void)device, (void)info;
	request_count++;
	request_action = action;
	return noErr;
}

static const AudioServerPlugInHostInterface fake_host = {
    .PropertiesChanged = fake_properties_changed,
    .CopyFromStorage = fake_copy_from_storage,
    .WriteToStorage = fake_write_to_storage,
    .DeleteFromStorage = fake_delete_from_storage,
    .RequestDeviceConfigurationChange = fake_request_config_change,
};

static void fail(const char *msg)
{
	fprintf(stderr, "FAIL: %s\n", msg);
	exit(1);
}

static void failf(const char *msg, unsigned a, unsigned b)
{
	fprintf(stderr, "FAIL: %s (%u, %u)\n", msg, a, b);
	exit(1);
}

static UInt32 get_prop(AudioServerPlugInDriverRef drv, AudioObjectID obj,
		       AudioObjectPropertySelector sel, AudioObjectPropertyScope scope, void *buf,
		       UInt32 buf_size)
{
	const AudioObjectPropertyAddress addr = {
	    .mSelector = sel,
	    .mScope = scope,
	    .mElement = kAudioObjectPropertyElementMain,
	};
	if (!(*drv)->HasProperty(drv, obj, 0, &addr))
		fail("HasProperty returned false");
	UInt32 size = 0;
	if ((*drv)->GetPropertyDataSize(drv, obj, 0, &addr, 0, NULL, &size) != noErr)
		fail("GetPropertyDataSize failed");
	if (size == 0 || size > buf_size)
		fail("unexpected property data size");
	UInt32 out_size = 0;
	if ((*drv)->GetPropertyData(drv, obj, 0, &addr, 0, NULL, buf_size, &out_size, buf) != noErr)
		fail("GetPropertyData failed");
	if (out_size != size)
		fail("GetPropertyData returned unexpected size");
	return out_size;
}

/* A list property, empty allowed. */
static UInt32 get_list(AudioServerPlugInDriverRef drv, AudioObjectID obj,
		       AudioObjectPropertySelector sel, AudioObjectID *out, UInt32 cap)
{
	const AudioObjectPropertyAddress addr = {
	    .mSelector = sel,
	    .mScope = kAudioObjectPropertyScopeGlobal,
	    .mElement = kAudioObjectPropertyElementMain,
	};
	UInt32 size = 0;
	UInt32 out_size = 0;

	if ((*drv)->GetPropertyDataSize(drv, obj, 0, &addr, 0, NULL, &size) != noErr)
		fail("GetPropertyDataSize failed");
	if (size > cap)
		fail("list larger than the buffer");
	if ((*drv)->GetPropertyData(drv, obj, 0, &addr, 0, NULL, cap, &out_size, out) != noErr)
		fail("GetPropertyData failed");
	if (out_size != size)
		failf("list size changed between the size query and the read", size, out_size);
	return size;
}

static AudioObjectID translate_uid(AudioServerPlugInDriverRef drv, CFStringRef uid)
{
	const AudioObjectPropertyAddress addr = {
	    .mSelector = kAudioPlugInPropertyTranslateUIDToDevice,
	    .mScope = kAudioObjectPropertyScopeGlobal,
	    .mElement = kAudioObjectPropertyElementMain,
	};
	AudioObjectID found = kAudioObjectUnknown;
	UInt32 out_size = 0;

	if ((*drv)->GetPropertyData(drv, kAudioObjectPlugInObject, 0, &addr, sizeof uid, &uid,
				    sizeof found, &out_size, &found) != noErr)
		fail("TranslateUIDToDevice failed");
	if (out_size != sizeof found)
		fail("TranslateUIDToDevice returned an unexpected size");
	return found;
}

/*
 * The device list, the owned objects, the box list and the translate-UID property must
 * agree in both states.
 */
static void check_lists(AudioServerPlugInDriverRef drv, AudioObjectID dev, bool expect_published,
			const char *label)
{
	AudioObjectID ids[4] = {0, 0, 0, 0};
	UInt32 n;

	n = get_list(drv, kAudioObjectPlugInObject, kAudioPlugInPropertyDeviceList, ids,
		     sizeof ids);
	if (expect_published) {
		if (n != sizeof(AudioObjectID) || ids[0] != dev)
			failf("device list is not the one device", n, ids[0]);
	} else if (n != 0) {
		failf("device list is not empty", n, ids[0]);
	}
	ids[0] = 0;
	n = get_list(drv, kAudioObjectPlugInObject, kAudioObjectPropertyOwnedObjects, ids,
		     sizeof ids);
	if (expect_published) {
		if (n != sizeof(AudioObjectID) || ids[0] != dev)
			failf("owned objects is not the one device", n, ids[0]);
	} else if (n != 0) {
		failf("owned objects is not empty", n, ids[0]);
	}
	n = get_list(drv, kAudioObjectPlugInObject, kAudioPlugInPropertyBoxList, ids, sizeof ids);
	if (n != 0)
		failf("box list is not empty", n, 0);
	if (translate_uid(drv, CFSTR(EXPECTED_UID)) !=
	    (expect_published ? dev : kAudioObjectUnknown))
		fail("translate-UID does not agree with the device list");
	{
		const AudioObjectPropertyAddress addr = {
		    .mSelector = kAudioObjectPropertyName,
		    .mScope = kAudioObjectPropertyScopeGlobal,
		    .mElement = kAudioObjectPropertyElementMain,
		};
		if ((*drv)->HasProperty(drv, dev, 0, &addr) != (expect_published ? true : false))
			fail("the device object does not agree with the device list");
	}
	printf("ok lists %s %s\n", expect_published ? "published" : "hidden", label);
}

static void check_cfstring(AudioServerPlugInDriverRef drv, AudioObjectID obj,
			   AudioObjectPropertySelector sel, const char *expected, const char *label)
{
	CFStringRef s = NULL;
	const UInt32 sz = get_prop(drv, obj, sel, kAudioObjectPropertyScopeGlobal, &s, sizeof s);
	if (sz != sizeof s || !s)
		fail("missing CFString property");
	char buf[256];
	const Boolean ok = CFStringGetCString(s, buf, sizeof buf, kCFStringEncodingUTF8);
	CFRelease(s);
	if (!ok || strcmp(buf, expected) != 0)
		fail("CFString value mismatch");
	printf("ok %s=%s\n", label, buf);
}

static void check_notify(unsigned expect_count, const char *label)
{
	if (notify_count != expect_count)
		failf("unexpected notification count", notify_count, expect_count);
	if (expect_count > 0) {
		if (notify_obj != kAudioObjectPlugInObject)
			fail("the notification is not on the plug-in object");
		if (notify_addr_count != 2 || notify_sels[0] != kAudioPlugInPropertyDeviceList ||
		    notify_sels[1] != kAudioObjectPropertyOwnedObjects)
			fail("the notification does not carry DeviceList and OwnedObjects");
	}
	printf("ok notify %u %s\n", notify_count, label);
}

static void check_log(unsigned expect_count, const char *label)
{
	if (fake_log_count != expect_count)
		failf("unexpected log line count", fake_log_count, expect_count);
	printf("ok log %u %s\n", fake_log_count, label);
	if (expect_count > 0)
		printf("ok log line: %s\n", fake_log[fake_log_count - 1]);
}

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : DEFAULT_BUNDLE_BIN;
	AudioObjectID dev = 2;

	/* No service yet: the HDMI side does not publish -- the plug-in starts before the
	 * driver, as coreaudiod may. */
	memset(&fake_input, 0, sizeof fake_input);

	void *handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
	if (!handle) {
		fprintf(stderr, "FAIL: dlopen(%s): %s\n", path, dlerror());
		return 1;
	}
	printf("ok dlopen\n");

	typedef void *(*factory_fn)(CFAllocatorRef, CFUUIDRef);
	factory_fn create = NULL;
	void *sym = dlsym(handle, "DtvHdmiAudio_Create");
	if (!sym) {
		fprintf(stderr, "FAIL: dlsym(DtvHdmiAudio_Create): %s\n", dlerror());
		return 1;
	}
	memcpy(&create, &sym, sizeof create);

	void *raw = create(NULL, kAudioServerPlugInTypeUUID);
	if (!raw)
		fail("DtvHdmiAudio_Create returned NULL");

	AudioServerPlugInDriverRef drv = NULL;
	AudioServerPlugInDriverRef raw_drv = (AudioServerPlugInDriverRef)raw;
	const CFUUIDBytes iid = CFUUIDGetUUIDBytes(kAudioServerPlugInDriverInterfaceUUID);
	void *queried = NULL;
	if ((*raw_drv)->QueryInterface(raw, iid, &queried) != S_OK || !queried)
		fail("QueryInterface failed");
	drv = (AudioServerPlugInDriverRef)queried;
	printf("ok factory\n");

	if ((*drv)->Initialize(drv, &fake_host) != noErr)
		fail("Initialize failed");
	printf("ok initialize\n");

	/* The monitor armed the watch and exactly the five bounded re-checks. */
	if (!fake_watch_cb)
		fail("no watch callback registered");
	{
		static const unsigned want[5] = {1, 2, 5, 10, 30};
		unsigned i;

		if (fake_timer_count != 5)
			failf("unexpected timer count", fake_timer_count, 5);
		for (i = 0; i < 5; i++)
			if (fake_timers[i].seconds != want[i])
				failf("unexpected re-check delay", fake_timers[i].seconds, want[i]);
	}
	printf("ok timers 1,2,5,10,30\n");
	check_notify(0, "at start");
	check_log(0, "at start");

	/* Initial state: hidden (no service). */
	check_lists(drv, dev, false, "at start, no service");

	/* ---- The service appears after the plug-in started ------------------------------- */

	fake_input.service_present = true;
	fake_input.edid_present = true;
	fake_input.edid_audio = true;
	fire_watch();
	{
		AudioObjectID ids[4] = {0};
		const UInt32 n = get_list(drv, kAudioObjectPlugInObject,
					  kAudioPlugInPropertyDeviceList, ids, sizeof ids);
		if (n != sizeof(AudioObjectID) || ids[0] == kAudioObjectUnknown)
			fail("expected exactly one device once the service is up");
		dev = ids[0];
	}
	check_lists(drv, dev, true, "service appeared");
	check_notify(1, "service appeared");
	check_log(1, "service appeared");
	printf("ok published when the service appears\n");
	check_cfstring(drv, dev, kAudioObjectPropertyName, EXPECTED_NAME, "device_name");
	check_cfstring(drv, dev, kAudioDevicePropertyDeviceUID, EXPECTED_UID, "device_uid");
	{
		Float64 rate = 0.0;
		const UInt32 rate_bytes =
		    get_prop(drv, dev, kAudioDevicePropertyNominalSampleRate,
			     kAudioObjectPropertyScopeGlobal, &rate, sizeof rate);
		if (rate_bytes != sizeof rate || fabs(rate - 48000.0) > 1e-6)
			fail("expected 48000 Hz nominal sample rate");
		printf("ok nominal_rate=%.0f\n", rate);
	}

	/* ---- The sink stops taking sound (DtvEDIDAudio false): hidden at once, no IO ----- */

	fake_input.edid_audio = false;
	fire_watch();
	if (request_count != 0)
		failf("an idle hide asked the host to stop IO", request_count, 0);
	check_lists(drv, dev, false, "sink without sound");
	check_notify(2, "sink without sound");
	check_log(2, "sink without sound");
	printf("ok hidden when the sink takes no sound\n");

	/* ---- The change back, through a re-check timer ----------------------------------- */

	fake_input.edid_audio = true;
	fire_timer(0);
	check_lists(drv, dev, true, "after re-check");
	check_notify(3, "after re-check");
	check_log(3, "after re-check");
	printf("ok published on re-check\n");

	/* The remaining re-checks change nothing and schedule nothing more. */
	{
		unsigned i;

		for (i = 1; i < fake_timer_count; i++)
			fire_timer(i);
	}
	if (fake_timer_count != 5)
		failf("the re-checks scheduled more timers", fake_timer_count, 5);
	check_notify(3, "after all re-checks");
	check_log(3, "after all re-checks");
	printf("ok bounded re-checks\n");

	/* ---- A hide while IO runs: the device must not be removed before the StopIO ----- */

	/* This Mac has no DtvHdmiAudio service: the open fails once, logged, and the device
	 * stays silent -- StartIO still succeeds, as on a board without dtvhdmiaudio=3. */
	if ((*drv)->StartIO(drv, dev, 1) != noErr)
		fail("StartIO failed");
	fake_input.service_present = false;
	fire_watch();
	if (request_count != 1 || request_action != DTV_AUDIO_CHOICE_HIDE_ACTION)
		fail("the hide did not ask the host to stop IO");
	check_lists(drv, dev, true, "while IO runs");
	check_notify(3, "while IO runs");
	check_log(3, "while IO runs");
	printf("ok hide requested while IO runs\n");

	/* The host stops IO (its side of the configuration change). */
	if ((*drv)->StopIO(drv, dev, 1) != noErr)
		fail("StopIO failed");
	/* The change is in flight: the device is still listed until the host performs it. */
	check_lists(drv, dev, true, "after StopIO, before perform");
	check_notify(3, "after StopIO");
	printf("ok still published after StopIO\n");

	/* The host performs the change: only now may the device leave the list. */
	if ((*drv)->PerformDeviceConfigurationChange(drv, dev, DTV_AUDIO_CHOICE_HIDE_ACTION,
						     NULL) != noErr)
		fail("PerformDeviceConfigurationChange failed");
	check_lists(drv, dev, false, "after perform");
	check_notify(4, "after perform");
	check_log(4, "after perform");
	printf("ok hidden after perform\n");

	/* A hidden device refuses IO. */
	if ((*drv)->StartIO(drv, dev, 1) == noErr)
		fail("StartIO succeeded on a hidden device");
	printf("ok start_io refused when hidden\n");

	/* ---- No EDID property at all (dtvedid=0): the boot argument is trusted ------------- */

	fake_input.service_present = true;
	fake_input.edid_present = false;
	fake_input.edid_audio = false;
	fire_watch();
	check_lists(drv, dev, true, "no EDID property");
	check_notify(5, "no EDID property");
	check_log(5, "no EDID property");
	printf("ok published on trust when no EDID property\n");

	/* ---- A refused read fails safe: no HDMI ------------------------------------------- */

	fake_read_ok = false;
	fire_watch();
	fake_read_ok = true;
	check_lists(drv, dev, false, "after refusal");
	check_notify(6, "after refusal");
	check_log(6, "after refusal");
	printf("ok refusal fails safe\n");

	(*drv)->Release(drv);
	(*raw_drv)->Release(raw);
	dlclose(handle);
	return 0;
}
