/*
 * Host test harness for tools/audio/null/DtvNullAudio.c.
 *
 * Loads the host-arch DtvNullAudio bundle Mach-O directly with dlopen() (without installing
 * anything into /Library/Audio), exercises the AudioServerPlugIn factory, Initialize(),
 * HasProperty/GetPropertyDataSize/GetPropertyData, and StartIO/GetZeroTimeStamp/StopIO.
 */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define DEFAULT_BUNDLE_BIN "build/audio-host/DtvNullAudio.driver/Contents/MacOS/DtvNullAudio"
#define EXPECTED_NAME "Raspberry Pi Null Audio"
#define EXPECTED_UID "org.darwin-pi5.audio.null:output"

static OSStatus fake_properties_changed(AudioServerPlugInHostRef host, AudioObjectID obj,
					UInt32 count, const AudioObjectPropertyAddress *addrs)
{
	(void)host, (void)obj, (void)count, (void)addrs;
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

static OSStatus fake_request_config_change(AudioServerPlugInHostRef host, AudioObjectID device,
					   UInt64 action, void *info)
{
	(void)host, (void)device, (void)action, (void)info;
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

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : DEFAULT_BUNDLE_BIN;

	void *handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
	if (!handle) {
		fprintf(stderr, "FAIL: dlopen(%s): %s\n", path, dlerror());
		return 1;
	}
	printf("ok dlopen\n");

	typedef void *(*factory_fn)(CFAllocatorRef, CFUUIDRef);
	factory_fn create = NULL;
	void *sym = dlsym(handle, "DtvNullAudio_Create");
	if (!sym) {
		fprintf(stderr, "FAIL: dlsym(DtvNullAudio_Create): %s\n", dlerror());
		return 1;
	}
	memcpy(&create, &sym, sizeof create);

	void *raw = create(NULL, kAudioServerPlugInTypeUUID);
	if (!raw)
		fail("DtvNullAudio_Create returned NULL");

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

	/* Plug-in device list: exactly one device. */
	AudioObjectID devices[4] = {0};
	const UInt32 dev_bytes =
	    get_prop(drv, kAudioObjectPlugInObject, kAudioPlugInPropertyDeviceList,
		     kAudioObjectPropertyScopeGlobal, devices, sizeof devices);
	if (dev_bytes != sizeof(AudioObjectID) || devices[0] == kAudioObjectUnknown)
		fail("expected exactly one device");
	const AudioObjectID dev = devices[0];
	printf("ok device_list count=1 id=%u\n", (unsigned)dev);

	/* Device name and UID. */
	check_cfstring(drv, dev, kAudioObjectPropertyName, EXPECTED_NAME, "device_name");
	check_cfstring(drv, dev, kAudioDevicePropertyDeviceUID, EXPECTED_UID, "device_uid");

	/* Device nominal sample rate. */
	Float64 rate = 0.0;
	const UInt32 rate_bytes = get_prop(drv, dev, kAudioDevicePropertyNominalSampleRate,
					   kAudioObjectPropertyScopeGlobal, &rate, sizeof rate);
	if (rate_bytes != sizeof rate || fabs(rate - 48000.0) > 1e-6)
		fail("expected 48000 Hz nominal sample rate");
	printf("ok nominal_rate=%.0f\n", rate);

	/* Output stream list and format. */
	AudioObjectID streams[4] = {0};
	const UInt32 stream_bytes =
	    get_prop(drv, dev, kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput,
		     streams, sizeof streams);
	if (stream_bytes != sizeof(AudioObjectID) || streams[0] == kAudioObjectUnknown)
		fail("expected exactly one output stream");
	const AudioObjectID stream = streams[0];

	AudioStreamBasicDescription fmt;
	memset(&fmt, 0, sizeof fmt);
	const UInt32 fmt_bytes = get_prop(drv, stream, kAudioStreamPropertyVirtualFormat,
					  kAudioObjectPropertyScopeGlobal, &fmt, sizeof fmt);
	if (fmt_bytes != sizeof fmt)
		fail("unexpected stream format size");
	if (fmt.mFormatID != kAudioFormatLinearPCM ||
	    fmt.mFormatFlags != kAudioFormatFlagsNativeFloatPacked || fmt.mChannelsPerFrame != 2 ||
	    fmt.mBitsPerChannel != 32 || fabs(fmt.mSampleRate - 48000.0) > 1e-6 ||
	    fmt.mBytesPerFrame != 8 || fmt.mFramesPerPacket != 1 || fmt.mBytesPerPacket != 8) {
		fprintf(stderr, "FAIL: stream format ch=%u bits=%u rate=%.0f flags=0x%x bpf=%u\n",
			(unsigned)fmt.mChannelsPerFrame, (unsigned)fmt.mBitsPerChannel,
			fmt.mSampleRate, (unsigned)fmt.mFormatFlags, (unsigned)fmt.mBytesPerFrame);
		return 1;
	}
	printf("ok stream_format channels=%u bits=%u rate=%.0f\n", (unsigned)fmt.mChannelsPerFrame,
	       (unsigned)fmt.mBitsPerChannel, fmt.mSampleRate);

	/* StartIO, two GetZeroTimeStamp calls >1 period apart (16384 / 48000 = 341.3 ms), StopIO.
	 */
	if ((*drv)->StartIO(drv, dev, 1) != noErr)
		fail("StartIO failed");

	Float64 st1 = -1.0, st2 = -1.0;
	UInt64 ht1 = 0, ht2 = 0;
	UInt64 seed1 = 0, seed2 = 0;
	if ((*drv)->GetZeroTimeStamp(drv, dev, 1, &st1, &ht1, &seed1) != noErr)
		fail("first GetZeroTimeStamp failed");

	const struct timespec pause = {.tv_sec = 0, .tv_nsec = 420 * 1000 * 1000};
	nanosleep(&pause, NULL);

	if ((*drv)->GetZeroTimeStamp(drv, dev, 1, &st2, &ht2, &seed2) != noErr)
		fail("second GetZeroTimeStamp failed");

	if (!(st2 > st1) || !(ht2 > ht1) || seed2 != seed1) {
		fprintf(stderr, "FAIL: zero timestamp did not advance (st1=%.0f st2=%.0f)\n", st1,
			st2);
		return 1;
	}
	printf("ok clock st1=%.0f st2=%.0f seed=%llu\n", st1, st2, (unsigned long long)seed1);

	if ((*drv)->StopIO(drv, dev, 1) != noErr)
		fail("StopIO failed");
	printf("ok io_stop\n");

	(*drv)->Release(drv);
	(*raw_drv)->Release(raw);
	dlclose(handle);
	return 0;
}
