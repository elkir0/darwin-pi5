/*
 * DtvScreenFramebuffer: the second screen as macOS sees it, a subclass of Apple's
 * IOMobileFramebufferLegacy with all its state in the instance.  Here: its slots, what it announces,
 * the hot plug and the power.  Its swaps, the frames and the cursor are in DtvScreenFrames.cpp, the
 * port and the thread in DtvScreen.cpp.
 *
 * What Apple's class expects of a subclass, slot by slot, was read for DtvMobileFramebuffer.cpp,
 * whose comments give the reasons and the addresses; this file is the behaviour that was kept there,
 * without its experiments and its boot arguments.  What is new is what a display that comes and goes
 * needs, after Pectin (MIT, Copyright (c) 2026 pectin contributors), read at 8faf196,
 * drivers/display/display_bcm2712.cpp: create_mobile_framebuffer(), publish_mode_properties(),
 * publish_iomfb_display_attributes().
 *
 * SPDX-License-Identifier: MIT
 */
#include "DtvScreen.h"
#include "dtv_ident.h"

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <string.h>

OSDefineMetaClassAndStructors(DtvScreenFramebuffer, IOMobileFramebufferLegacy);

/* The identity macOS keys a display's settings by, ours to choose and never to change; the first
 * display's ends in 1 (DtvMobileFramebuffer.cpp).  SkyLight takes an external display without one
 * for an unplugged one (m27-hw-215).  It is the port's, whatever the monitor, as Pectin's are. */
static const char kDtvScreenUUID[] = "D77D15B0-0002-4000-8000-000000000002";

/* Off, and on. */
static IOPMPowerState gDtvScreenPowerStates[2] = {
	{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn,
	    0, 0, 0, 0, 0, 0, 0, 0 },
};

static void setString(OSDictionary *dict, const char *key, const char *value)
{
	OSString *s = OSString::withCString(value);

	if (s != nullptr) {
		dict->setObject(key, s);
		s->release();
	}
}

static void setNumber(OSDictionary *dict, const char *key, uint64_t value, unsigned bits)
{
	OSNumber *n = OSNumber::withNumber(value, bits);

	if (n != nullptr) {
		dict->setObject(key, n);
		n->release();
	}
}

/* A dictionary put in another one, or in the service's properties, and let go. */
static void setDictionary(OSDictionary *dict, const char *key, OSDictionary *value)
{
	if (value != nullptr) {
		dict->setObject(key, value);
		value->release();
	}
}

static void publishDictionary(IORegistryEntry *entry, const char *key, OSDictionary *value)
{
	if (value != nullptr) {
		entry->setProperty(key, value);
		value->release();
	}
}

/* --- The ten slots of the IOService range ----------------------------------------------------- */

bool DtvScreenFramebuffer::init(OSDictionary *properties)
{
	fFront = -1;
	fPeriodUs = dtv_screen_period_us(0);
	fDotPitch = dtv_screen_dpi(0, 0);
	return IOMobileFramebufferLegacy::init(properties);
}

void DtvScreenFramebuffer::free()
{
	const size_t bytes = (size_t)kCursorMax * kCursorMax * sizeof(uint32_t);

	if (fCursor != nullptr) {
		IOFree(fCursor, bytes);
	}
	if (fCursorSave != nullptr) {
		IOFree(fCursorSave, bytes);
	}
	OSSafeReleaseNULL(fColours);
	OSSafeReleaseNULL(fTimings);
	IOMobileFramebufferLegacy::free();
}

IOReturn DtvScreenFramebuffer::setProperties(OSObject *properties)
{
	return IOMobileFramebufferLegacy::setProperties(properties);
}

/* The machine stops: the port first, for the monitor to see a signal that ends and not one that
 * freezes. */
void DtvScreenFramebuffer::systemWillShutdown(IOOptionBits specifier)
{
	fScreen->endSignal();
	IOMobileFramebufferLegacy::systemWillShutdown(specifier);
}

IOService *DtvScreenFramebuffer::probe(IOService *provider, SInt32 *score)
{
	return IOMobileFramebufferLegacy::probe(provider, score);
}

bool DtvScreenFramebuffer::start(IOService *provider)
{
	return IOMobileFramebufferLegacy::start(provider);
}

void DtvScreenFramebuffer::stop(IOService *provider)
{
	IOMobileFramebufferLegacy::stop(provider);
}

IOWorkLoop *DtvScreenFramebuffer::getWorkLoop() const
{
	return IOMobileFramebufferLegacy::getWorkLoop();
}

IOReturn DtvScreenFramebuffer::newUserClient(task_t owningTask, void *securityID, UInt32 type,
					     IOUserClient **handler)
{
	return IOMobileFramebufferLegacy::newUserClient(owningTask, securityID, type, handler);
}

IOReturn DtvScreenFramebuffer::setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice)
{
	return IOMobileFramebufferLegacy::setPowerState(powerStateOrdinal, whatDevice);
}

/* --- Made, started, stopped --------------------------------------------------------------------- */

DtvScreenFramebuffer *DtvScreenFramebuffer::make(DtvScreen *screen, const struct dtv_timings *offer)
{
	DtvScreenFramebuffer *self = new DtvScreenFramebuffer;
	OSDictionary *layers;

	if (self == nullptr || !self->init(nullptr)) {
		OSSafeReleaseNULL(self);
		return nullptr;
	}
	self->fScreen = screen;
	/* What is read as the service is found, before any monitor.  Both our displays are external;
	 * a "primary" that is not 0 asks for a second built-in panel (Pectin). */
	self->setProperty("IOName", "display1");
	self->setProperty("IOMFBUUID", kDtvScreenUUID);
	self->setProperty("external", true);
	self->setProperty("primary", 0ull, 32);
	self->setProperty("NormalModeActive", true);
	/* Without it QuartzCore takes the display to apply colour profiles itself, and composes in a
	 * 64-bit format that no copy here takes (Pectin). */
	self->setProperty("IOMFBSupportsICC", false);
	/* One composited layer, beside the cursor's: a film that nothing covers stays in it
	 * (m27-hw-190). */
	layers = OSDictionary::withCapacity(2);
	if (layers != nullptr) {
		setNumber(layers, "MaxNumLayers", 1, 32);
		setNumber(layers, "FullFrameRequired", 0, 32);
		publishDictionary(self, "IOMFBNumLayers", layers);
	}
	self->announce(offer, nullptr, &offer->timing[0]);
	if (!self->attach(screen)) {
		self->release();
		return nullptr;
	}
	if (!self->start(screen)) { /* Apple's start() ends with registerService() */
		self->detach(screen);
		self->release();
		return nullptr;
	}
	return self;
}

uint64_t DtvScreenFramebuffer::__kexthdr_slot_409(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
						  uint64_t, uint64_t)
{
	/* start_hardware(): true, or Apple's start() fails. */
	const size_t bytes = (size_t)kCursorMax * kCursorMax * sizeof(uint32_t);
	uint8_t *self = (uint8_t *)this;
	IOService *provider = getProvider();

	(void)PE_parse_boot_argn("dtvfbcost", &fCostEvery, sizeof(fCostEvery));
	if (fCostEvery > 60) {
		fCostEvery = 0;
	}
	/* The cursor's layer: without its memory macOS draws the cursor itself, in the frames. */
	fCursor = (uint32_t *)IOMalloc(bytes);
	fCursorSave = (uint32_t *)IOMalloc(bytes);
	if (fCursor != nullptr && fCursorSave != nullptr) {
		setProperty("CursorPlane", 1ull, 32);
	}
	fRetire = IOTimerEventSource::timerEventSource(this, &DtvScreenFramebuffer::retireAction);
	if (fRetire == nullptr || getWorkLoop()->addEventSource(fRetire) != kIOReturnSuccess) {
		return 0;
	}
	fRetire->enable();
	*(uint32_t *)(self + kFB_DisplayWidth) = fModeW;
	*(uint32_t *)(self + kFB_DisplayHeight) = fModeH;
	/* On, and programs may turn it off: as AppleParavirtDisplay (DtvScreenApple.h). */
	*(uint32_t *)(self + kFB_PowerSystem) = 1;
	*(uint32_t *)(self + kFB_PowerAsked) = 1;
	*(uint32_t *)(self + kFB_PowerOn) = 1;
	*(uint32_t *)(self + kFB_PowerOn2) = 1;
	*(self + kFB_PowerByPrograms) = 1;
	PMinit();
	if (provider != nullptr) {
		provider->joinPMtree(this);
	}
	registerPowerDriver(this, gDtvScreenPowerStates, 2);
	return 1;
}

uint64_t DtvScreenFramebuffer::__kexthdr_slot_410(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
						  uint64_t, uint64_t)
{
	/* stop_hardware_gated() */
	if (fRetire != nullptr) {
		fRetire->cancelTimeout();
		fRetire->disable();
		getWorkLoop()->removeEventSource(fRetire);
		OSSafeReleaseNULL(fRetire);
	}
	fPresented = nullptr;
	return 0;
}

/* --- The modes ------------------------------------------------------------------------------------ */

uint64_t DtvScreenFramebuffer::__kexthdr_slot_291(uint64_t a1, uint64_t a2, uint64_t, uint64_t,
						  uint64_t, uint64_t, uint64_t)
{
	/* set_digital_out_mode(): a timing and a colour, that Pectin takes in either order.  Our one
	 * colour is 0 and no timing is, so the one that is not 0 is the timing.  Called on the
	 * program's own thread, without the gate: it may wait for the signal. */
	if ((a1 != 0 && a2 != 0) || a1 > UINT32_MAX || a2 > UINT32_MAX) {
		return 0xe00002bc;
	}
	return (uint64_t)(uint32_t)fScreen->ask((uint32_t)(a1 != 0 ? a1 : a2));
}

uint64_t DtvScreenFramebuffer::__kexthdr_slot_294(uint64_t a1, uint64_t, uint64_t, uint64_t,
						  uint64_t, uint64_t, uint64_t)
{
	/* get_dot_pitch(unsigned *) */
	if (a1 != 0) {
		*(unsigned *)a1 = fDotPitch;
	}
	return 0;
}

uint64_t DtvScreenFramebuffer::__kexthdr_slot_365(uint64_t a1, uint64_t a2, uint64_t, uint64_t,
						  uint64_t, uint64_t, uint64_t)
{
	/* get_display_size(unsigned *, unsigned *) */
	if (a1 != 0) {
		*(unsigned *)a1 = fModeW;
	}
	if (a2 != 0) {
		*(unsigned *)a2 = fModeH;
	}
	return 0;
}

uint64_t DtvScreenFramebuffer::__kexthdr_slot_272(uint64_t a1, uint64_t a2, uint64_t, uint64_t,
						  uint64_t, uint64_t, uint64_t)
{
	/* has_multiple_dcp(bool *, bool *): no. */
	if (a1 != 0) {
		*(bool *)a1 = false;
	}
	if (a2 != 0) {
		*(bool *)a2 = false;
	}
	return 0;
}

/* The signal that is lit, or will be at the wake. */
void DtvScreenFramebuffer::modeIs(const struct dtv_timing *now)
{
	fModeW = now->width;
	fModeH = now->height;
	*(uint32_t *)((uint8_t *)this + kFB_DisplayWidth) = now->width;
	*(uint32_t *)((uint8_t *)this + kFB_DisplayHeight) = now->height;
	setProperty("DisplayWidth", now->width, 32);
	setProperty("DisplayHeight", now->height, 32);
	setProperty("DPTimingModeId", now->id, 64);
	paceIs(dtv_screen_period_us(now->millihertz));
	fRefusedW = fRefusedH = 0;
	bzero(fHeld, sizeof(fHeld));
}

void DtvScreenFramebuffer::announceAttributes(const struct dtv_timings *offer,
					      const struct dtv_edid_info *info)
{
	const uint32_t width = offer->timing[0].width, height = offer->timing[0].height;
	OSDictionary *attrs = OSDictionary::withCapacity(12);
	OSDictionary *product = OSDictionary::withCapacity(8);
	OSDictionary *chroma = OSDictionary::withCapacity(4);
	struct dtv_display_ident ident;

	dtv_ident_choose(&ident, info, info != nullptr, false, 60, 34);
	if (!ident.from_edid) { /* no monitor to name it: not the first display's names */
		ident.product_id = 2;
		ident.serial_number = 2;
		strlcpy(ident.product_name, "DarwinTV Display 2", sizeof(ident.product_name));
	}
	fDotPitch = dtv_screen_dpi(width, ident.width_cm * 10);
	if (attrs == nullptr || product == nullptr || chroma == nullptr) {
		OSSafeReleaseNULL(attrs);
		OSSafeReleaseNULL(product);
		OSSafeReleaseNULL(chroma);
		return;
	}
	setString(product, "ManufacturerID", ident.manufacturer);
	if (ident.has_legacy_manufacturer_id) {
		setNumber(product, "LegacyManufacturerID", ident.legacy_manufacturer_id, 32);
	}
	setNumber(product, "ProductID", ident.product_id, ident.product_id_bits);
	setNumber(product, "SerialNumber", ident.serial_number, 32);
	if (ident.has_alphanumeric_serial) {
		setString(product, "AlphanumericSerialNumber", ident.alphanumeric_serial);
	}
	setString(product, "ProductName", ident.product_name);
	setNumber(product, "WeekOfManufacture", ident.week_of_manufacture, 32);
	setNumber(product, "YearOfManufacture", ident.year_of_manufacture, 32);
	setDictionary(attrs, "ProductAttributes", product);

	const struct {
		const char *key;
		const struct dtv_ident_point *at;
	} points[] = {
		{ "Red", &ident.red }, { "Green", &ident.green }, { "Blue", &ident.blue },
		{ "DefaultWhitePoint", &ident.white },
	};
	for (const auto &point : points) {
		OSDictionary *p = OSDictionary::withCapacity(3);

		if (p != nullptr) {
			setNumber(p, "X", point.at->x, 32);
			setNumber(p, "Y", point.at->y, 32);
			setNumber(p, "Gamma", point.at->gamma, 32);
			if (point.at == &ident.white && ident.publish_top_white_point) {
				attrs->setObject(point.key, p);
			}
			setDictionary(chroma, point.key, p);
		}
	}
	setDictionary(attrs, "Chromaticity", chroma);
	attrs->setObject("SupportsStandby", kOSBooleanTrue);
	attrs->setObject("DefaultColorSpaceIsSRGB",
			 ident.default_color_space_is_srgb ? kOSBooleanTrue : kOSBooleanFalse);
	setNumber(attrs, "ContinuousFrequencySupport", 0, 32); /* the rates are the list's alone */
	setNumber(attrs, "MaxHorizontalImageSize", ident.width_cm, 32);
	setNumber(attrs, "MaxVerticalImageSize", ident.height_cm, 32);
	setNumber(attrs, "NativeFormatHorizontalPixels", width, 32);
	setNumber(attrs, "NativeFormatVerticalPixels", height, 32);
	setNumber(attrs, "PreciseAspectRatio", (uint32_t)(((uint64_t)width << 16) / height), 32);
	publishDictionary(this, "DisplayAttributes", attrs);
}

/* The colour, 8 bits RGB (DtvMobileFramebuffer.cpp says why these numbers), and one element a signal,
 * the first with the highest score. */
bool DtvScreenFramebuffer::announceTimings(const struct dtv_timings *offer)
{
	OSArray *colours = OSArray::withCapacity(1), *timings = OSArray::withCapacity(offer->count);
	OSArray *colourProps = OSArray::withCapacity(1);
	OSArray *timingProps = OSArray::withCapacity(offer->count);
	IOAVVideoColorElement *colour = IOAVVideoColorElement::withCapabilities(
	    (IOAVStandardType)2, 8, (IOAVVideoPixelEncoding)0, (IOAVVideoColorDynamicRange)0,
	    (IOAVVideoColorEOTF)0, (IOAVVideoColorimetry)0xa, false, nullptr, nullptr, nullptr,
	    nullptr);
	bool ok = colours != nullptr && timings != nullptr && colourProps != nullptr &&
	    timingProps != nullptr && colour != nullptr;

	if (ok) {
		*(uint64_t *)((uint8_t *)colour + kAV_ElementID) = 0;
		*(uint32_t *)((uint8_t *)colour + kAV_ElementScore) = 1;
		colours->setObject(colour);
		OSDictionary *props = colour->copyProperties();
		if (props != nullptr) {
			colourProps->setObject(props);
			props->release();
		}
	}
	for (uint32_t i = 0; ok && i < offer->count; i++) {
		const struct dtv_timing *t = &offer->timing[i];
		uint32_t words[24] = {}; /* 0x60 bytes, of which Apple's class reads 0x50 */

		dtv_screen_av_words(t, words);
		IOAVVideoTimingElement *e = IOAVVideoTimingElement::withData(
		    (const IOAVVideoTimingData *)words, (IOAVStandardType)2, (IOAVVideoTimingStandard)4);
		if (e == nullptr) {
			continue;
		}
		*(uint64_t *)((uint8_t *)e + kAV_ElementID) = t->id;
		*(uint32_t *)((uint8_t *)e + kAV_ElementScore) = 1000 - i;
		if (i == 0) {
			e->setIsPreferred(true);
		}
		e->setColorElements(colours); /* before copyProperties() */
		timings->setObject(e);
		OSDictionary *props = e->copyProperties();
		if (props != nullptr) {
			timingProps->setObject(props);
			props->release();
		}
		e->release();
	}
	ok = ok && timingProps->getCount() != 0;
	if (ok) {
		setProperty("ColorElements", colourProps);
		setProperty("TimingElements", timingProps);
		OSArray *oldColours = fColours, *oldTimings = fTimings;
		fColours = colours;
		fTimings = timings;
		colours = oldColours;
		timings = oldTimings;
	}
	OSSafeReleaseNULL(colour);
	OSSafeReleaseNULL(colours);
	OSSafeReleaseNULL(timings);
	OSSafeReleaseNULL(colourProps);
	OSSafeReleaseNULL(timingProps);
	return ok;
}

/* What macOS may draw for the display, so that System Settings offers its scaled sizes, the sharp ones
 * (HiDPI) too, where the picture fits.  The keys are Pectin's.  Its numbers let macOS draw up to twice
 * the signal, that its HVS planes shrink; dtv_kms_start only enlarges, so ours stop at the largest
 * signal, and at 1. */
void DtvScreenFramebuffer::announceLimits(const struct dtv_timings *offer)
{
	OSDictionary *source = OSDictionary::withCapacity(6);
	OSDictionary *scale = OSDictionary::withCapacity(4);
	uint32_t width = 0, height = 0;

	for (uint32_t i = 0; i < offer->count; i++) {
		width = offer->timing[i].width > width ? offer->timing[i].width : width;
		height = offer->timing[i].height > height ? offer->timing[i].height : height;
	}
	if (source != nullptr) {
		setNumber(source, "MaxSrcBufferWidth", width, 32);
		setNumber(source, "MaxSrcBufferHeight", height, 32);
		setNumber(source, "MaxSrcRectWidth", width, 32);
		setNumber(source, "MaxSrcRectTotal", (uint64_t)width * height, 32);
		setNumber(source, "IOMFBMaxCompressedSizeInBytes", 0, 32);
		setNumber(source, "IOMFBCompressionSupport", 0, 32);
		publishDictionary(this, "IOMFBMaxSrcPixels", source);
	}
	if (scale != nullptr) {
		setNumber(scale, "RGBLayer_MinScaleFraction", 1, 32);
		setNumber(scale, "RGBLayer_MaxScale", 4, 32);
		setNumber(scale, "YUVLayer_MinScaleFraction", 1, 32);
		setNumber(scale, "YUVLayer_MaxScale", 4, 32);
		publishDictionary(this, "IOMFBScalingLimits", scale);
	}
}

/* All that macOS reads again when it is told of a display. */
void DtvScreenFramebuffer::announce(const struct dtv_timings *offer,
				    const struct dtv_edid_info *info, const struct dtv_timing *now)
{
	OSDictionary *transport = OSDictionary::withCapacity(2);

	if (transport != nullptr) {
		setString(transport, "Upstream", "HDMI");
		setString(transport, "Downstream", "HDMI");
		publishDictionary(this, "Transport", transport);
	}
	if (offer->count != 0) {
		announceAttributes(offer, info);
		announceLimits(offer);
	}
	if (!announceTimings(offer)) {
		dtvScreenLog("the timing elements could not be made: macOS has no mode to choose");
	}
	if (now != nullptr) {
		modeIs(now);
	}
}

/* --- The hot plug ------------------------------------------------------------------------------------ */

/* Apple's hotPlug_notify() keeps the state, which get_digital_out_state() returns, and tells the
 * programs that listen; QuartzCore then reads the display again. */
void DtvScreenFramebuffer::tellPresence(bool present)
{
	fPresent = present;
	fWasPresent = fWasPresent || present;
	dtv_screen_hotplug(this, present ? 1 : 0);
}

uint64_t DtvScreenFramebuffer::__kexthdr_slot_315(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t,
						  uint64_t, uint64_t, uint64_t)
{
	/* add_notification(): Apple's does not repeat the hot-plug state (type 0) to one who comes
	 * late, who would stay on what it read before.  A state that never changed needs no word. */
	uint64_t result = dtv_screen_add_notification(this, a1, a2, a3);

	if (a1 == 0 && result == 0 && fWasPresent) {
		dtv_screen_hotplug(this, fPresent ? 1 : 0);
	}
	return result;
}

/* --- The power ---------------------------------------------------------------------------------------- */

uint64_t DtvScreenFramebuffer::__kexthdr_slot_419(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
						  uint64_t, uint64_t)
{
	/* do_power_state_change_gated(), the gate held: off when the system's state or the programs'
	 * is 0, as AppleParavirtDisplay, which tells the listeners at each change and leaves the
	 * hardware to follow (0xfffffe00086ab004).  The second flag of the notification is "off". */
	const uint8_t *self = (const uint8_t *)this;
	bool off = *(const uint32_t *)(self + kFB_PowerSystem) == 0 ||
	    *(const uint32_t *)(self + kFB_PowerAsked) == 0;

	if (off != fOff) {
		fOff = off;
		fScreen->power(!off);
		/* powerstate_notify(bool, bool) */
		IOMobileFramebufferLegacy::__kexthdr_slot_322(1, off ? 1 : 0, 0, 0, 0, 0, 0);
	}
	return 0;
}

/* --- The nine pure slots, as DtvMobileFramebuffer's ------------------------------------------------ */

uint64_t DtvScreenFramebuffer::__kexthdr_pure_318_set_notify_tag_mask_gated(uint64_t a1, uint64_t a2,
    uint64_t a3, uint64_t, uint64_t, uint64_t, uint64_t)
{
	if ((uint32_t)a1 != 3) {
		return 0xe00002c2; /* kIOReturnBadArgument */
	}
	if (a2 != 0) {
		*(uint32_t *)((uint8_t *)a2 + kNotify_TagMask) = (uint32_t)a3;
	}
	return 0;
}

uint64_t DtvScreenFramebuffer::__kexthdr_pure_320_supported_frame_info(uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t, uint64_t)
{
	return DTV_SCREEN_UNSUPPORTED;
}

uint64_t DtvScreenFramebuffer::__kexthdr_pure_361_factory_portal(uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t)
{
	return DTV_SCREEN_UNSUPPORTED;
}

uint64_t DtvScreenFramebuffer::__kexthdr_pure_362_executeFactoryConfigurations_gated(uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t, uint64_t, uint64_t)
{
	return DTV_SCREEN_UNSUPPORTED;
}

uint64_t DtvScreenFramebuffer::__kexthdr_pure_428_set_frame_info_notification_state_gated(uint64_t,
    uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t)
{
	return 0;
}

uint64_t DtvScreenFramebuffer::__kexthdr_pure_429_do_swap_info_notify_gated(uint64_t a1, uint64_t a2,
    uint64_t, uint64_t, uint64_t, uint64_t, uint64_t)
{
	/* The arguments a frame-info listener asked for: its mask, the swap's ID, then one for each
	 * of the bits 0 to 4 of the mask, or two of 32 bits when bit 31 is set. */
	uint8_t *request = (uint8_t *)a1;
	const DtvScreenSwapInfo *info = (const DtvScreenSwapInfo *)a2;
	io_user_reference_t args[12];
	uint32_t n = 0;

	if (request == nullptr || info == nullptr) {
		return 0;
	}
	uint32_t mask = *(uint32_t *)(request + kNotify_TagMask);
	args[n++] = mask;
	args[n++] = info->id;
	for (uint32_t i = 0; i < 5 && n < 12; i++) {
		uint64_t value = info->fields[i];

		if (((mask >> i) & 1) == 0) {
			continue;
		}
		if (i == 1) {
			value = info->fields[0] - *(uint64_t *)(request + kNotify_LastPresent);
		}
		if ((mask & 0x80000000u) == 0) {
			args[n++] = value;
			continue;
		}
		args[n++] = (uint32_t)value;
		if (n < 12) {
			args[n++] = (uint32_t)(value >> 32);
		}
	}
	*(uint64_t *)(request + kNotify_LastPresent) = info->fields[0];
	dtv_screen_send_async(request + kNotify_AsyncReference, 0, args, n, 1 /* CanDrop */);
	return 0;
}

uint64_t DtvScreenFramebuffer::__kexthdr_pure_462_notify_swap_done_gated(uint64_t a1, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t, uint64_t)
{
	const uint8_t *cur = *(uint8_t *const *)((const uint8_t *)this + kFB_CurrentSwap);
	DtvScreenSwapInfo info = {};

	if (cur != nullptr && *(const uint32_t *)(cur + kSwap_Intent) != 0) {
		return DTV_SCREEN_UNSUPPORTED;
	}
	info.id = (uint32_t)a1;
	info.fields[0] = mach_absolute_time(); /* the presentation's time */
	if (cur != nullptr) {
		info.fields[2] = *(const uint64_t *)(cur + kSwap_RequestedTime);
		info.fields[3] = *(const uint32_t *)(cur + kSwap_Flags);
	}
	dtv_screen_swap_info(this, &info);
	return 0;
}

uint64_t DtvScreenFramebuffer::__kexthdr_pure_463_notify_crc_ready_gated(uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t, uint64_t)
{
	return 0;
}

uint64_t DtvScreenFramebuffer::__kexthdr_pure_470_are_timings_enabled(uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t, uint64_t)
{
	return 0;
}
