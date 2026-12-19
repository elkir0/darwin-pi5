/*
 * DtvUSBHID: the kernel's USB HID devices (keyboard, mouse, absolute pointer) handed to Apple's
 * IOHIDFamily, so that the HID event system in WindowServer gets their events as it gets a
 * real USB keyboard's and pointer's.  Under QEMU these are usb-kbd and usb-tablet on qemu-xhci
 * (tools.qemuboot --input); on the Pi 5 the same USB HID devices would come from a keyboard or
 * a KVM's HID gadget on the RP1 xHCI.
 *
 * The kernel (DtvXHCI, the patch after 0170) binds each HID device on its interrupt IN
 * endpoint, reads its report descriptor, publishes the IOResources resource DtvUSBHID when it
 * binds the first one, and exports the five C functions declared extern "C" below.  Three
 * classes of ours sit on that:
 *
 *   DtvUSBHIDHub      matches IOResources on DtvUSBHID and polls the kernel's units every
 *                     250 ms on a thread call; for each bound unit it attaches and starts one
 *                     DtvUSBHIDDevice, and terminates it when the unit goes or changes.
 *   DtvUSBHIDDevice   an IOHIDDevice (Apple's, com.apple.iokit.IOHIDFamily): its report
 *                     descriptor, transport, vendor, product and location; the kernel's
 *                     reports go to IOHIDDevice::handleReport.  IOHIDFamily builds the
 *                     IOHIDInterface above it and the personalities of our Info.plist match an
 *                     event driver to that interface.
 *   DtvUSBHIDPointer  an IOHIDEventDriver (Apple's) for the pointer devices: it hands an
 *                     absolute pointer to IOHIDEventService::dispatchAbsolutePointerEvent.
 *
 * Why the pointer needs a class of ours (read in kc-vma2-27.2.1.bin, report of lot D2):
 * Apple's IOHIDEventDriver takes generic-desktop X/Y only when they are relative
 * (parseRelativeElement), keeps an element of a Mouse collection out of its multi-axis path
 * (checkMultiAxisElement) and takes a digitizer only under a digitizer collection; and none of
 * its handlers calls dispatchAbsolutePointerEvent (vtable slot 289), the one producer of the
 * absolute pointer event (IOHIDEvent::absolutePointerEvent, kIOHIDEventOptionIsAbsolute).  A
 * tablet's own descriptor (QEMU's usb-tablet: a Mouse with absolute X/Y in 0..32767) would
 * give IOHIDEventDriver no pointer element at all.  So for an absolute pointer this file
 * presents a synthesized descriptor -- a relative mouse (buttons, X, Y, wheel), which
 * IOHIDEventDriver parses and starts on, plus the absolute X/Y in two fields of a vendor page
 * -- and DtvUSBHIDPointer, matched on the interface, reads the absolute fields and calls
 * dispatchAbsolutePointerEvent.  The keyboard and a relative mouse keep their own descriptor.
 *
 * Boot argument dtvhid_ptr= picks how an absolute pointer is presented:
 *   1 (default)  absolute: the synthesized descriptor, DtvUSBHIDPointer dispatches the
 *                absolute position (exact, independent of pointer acceleration);
 *   2            relative: the same descriptor with X/Y deltas computed from the absolute
 *                position (the first report slams the pointer into the top-left corner), and
 *                Apple's own relative path (acceleration applies); dtvhid_screen=WxH (default
 *                1280x800) scales the deltas;
 *   3            digitizer: a synthesized stylus (tip, barrel, in range, X, Y) under a Mouse
 *                collection, Apple's digitizer path;
 *   0            raw: the device's own descriptor (proved inert above; for comparison).
 *
 * Apple's IOHIDDevice and IOHIDEventDriver are declared by the headers tools/kexthdr generates
 * into build/kexts/gen/ at build time (ADR 0020); the slot numbers below are the ones those
 * headers carry for macOS 27.2.1's collection: IOHIDDevice has 334 slots, its own from 272, one
 * pure (284, newReportDescriptor); IOHIDEventDriver 359 slots, handleInterruptReport at 326.
 *
 * The log strings keep at least one constant in __TEXT: ld -kext -segaddr asserts when __TEXT
 * is empty (ADR 0020).
 */
#include "IOHIDDevice.h"
#include "IOHIDEventDriver.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <string.h>

/* --- The kernel's USB HID devices ----------------------------------------------------------
 * Exported by the kernel (DtvXHCI.cpp, macOS kext ABI) once its xHCI core binds HID devices;
 * the kernel publishes the IOResources resource DtvUSBHID with the first.  info answers ENODEV
 * for a unit with no device; generation changes at every bind; fn is called on the kernel's
 * dtv_xhci thread with no lock held, one report at a time; unregister waits for a delivery in
 * progress (never called from fn). */
typedef void (*DtvUSBHIDReportFn)(void *refcon, uint32_t unit, const uint8_t *report, uint32_t len);
extern "C" {
int dtv_usb_hid_units(void);
int dtv_usb_hid_info(uint32_t unit, uint32_t *generation, uint16_t *vid, uint16_t *pid,
		     uint8_t *subclass, uint8_t *protocol, uint32_t *location, uint32_t *desc_len);
int dtv_usb_hid_descriptor(uint32_t unit, uint32_t generation, void *buf, uint32_t len,
			   uint32_t *actual);
int dtv_usb_hid_register(uint32_t unit, uint32_t generation, DtvUSBHIDReportFn fn, void *refcon);
int dtv_usb_hid_unregister(uint32_t unit);
}

/* Apple's types this file passes, declared minimally (IOHIDFamily's IOHIDTypes.h and
 * IOGraphicsTypes.h are not exported to kexts by our kernel). */
enum {
	kDtvHIDReportTypeInput = 0, /* IOHIDReportType kIOHIDReportTypeInput */
};
struct IOGBounds {
	short minx;
	short maxx;
	short miny;
	short maxy;
};

enum {
	kDtvHIDMaxUnits = 8,   /* the kernel's DTV_XHCI_MAX_HC * DTV_XHCI_HID_MAX */
	kDtvHIDDescMax = 512,  /* the kernel's DTV_XHCI_HID_DESC_MAX */
	kDtvHIDReportMax = 64, /* the kernel's DTV_XHCI_HID_REPORT_MAX */
	kDtvHIDScanMs = 250,   /* the hub's poll of the kernel's units */
	kDtvHIDAbsMax = 32767, /* the absolute range of the synthesized reports */
	kDtvHIDUsagesMax = 16, /* local usages one main item keeps */
	kDtvHIDButtonsMax = 5, /* buttons the synthesized reports carry */
	kDtvHIDPtrRaw = 0,     /* dtvhid_ptr values, see the header */
	kDtvHIDPtrAbsolute = 1,
	kDtvHIDPtrRelative = 2,
	kDtvHIDPtrDigitizer = 3,
	kDtvHIDSynthReportLen = 10,    /* the absolute/relative synthesized report */
	kDtvHIDDigitizerReportLen = 6, /* the digitizer synthesized report */
	kDtvHIDNonEmptyLog = 8,	       /* non-empty reports a device logs */
	kDtvHIDStageScans = 12	       /* scans (3 s) before a missing stage is logged */
};

/*
 * The synthesized descriptor of modes 1 and 2 (HID 1.11 §6.2.2; usage tables 1.12): a Mouse
 * application collection, a Pointer physical collection with 5 buttons and 3 bits of padding,
 * X and Y relative in 16 bits, the wheel relative in 8 bits, then the absolute X and Y in a
 * vendor page (0xFFA7, not Apple's 0xFF00..0xFF0F) in 16 bits, 0..32767.  Its report is 10
 * bytes, no report ID: buttons, dX, dY, wheel, absX, absY (little-endian).
 */
static const uint8_t kDtvHIDPointerDescriptor[] = {
    0x05, 0x01,	      /* Usage Page (Generic Desktop) */
    0x09, 0x02,	      /* Usage (Mouse) */
    0xa1, 0x01,	      /* Collection (Application) */
    0x09, 0x01,	      /*   Usage (Pointer) */
    0xa1, 0x00,	      /*   Collection (Physical) */
    0x05, 0x09,	      /*     Usage Page (Button) */
    0x19, 0x01,	      /*     Usage Minimum (1) */
    0x29, 0x05,	      /*     Usage Maximum (5) */
    0x15, 0x00,	      /*     Logical Minimum (0) */
    0x25, 0x01,	      /*     Logical Maximum (1) */
    0x95, 0x05,	      /*     Report Count (5) */
    0x75, 0x01,	      /*     Report Size (1) */
    0x81, 0x02,	      /*     Input (Data, Variable, Absolute) */
    0x95, 0x01,	      /*     Report Count (1) */
    0x75, 0x03,	      /*     Report Size (3) */
    0x81, 0x01,	      /*     Input (Constant) */
    0x05, 0x01,	      /*     Usage Page (Generic Desktop) */
    0x09, 0x30,	      /*     Usage (X) */
    0x09, 0x31,	      /*     Usage (Y) */
    0x16, 0x01, 0x80, /*     Logical Minimum (-32767) */
    0x26, 0xff, 0x7f, /*     Logical Maximum (32767) */
    0x75, 0x10,	      /*     Report Size (16) */
    0x95, 0x02,	      /*     Report Count (2) */
    0x81, 0x06,	      /*     Input (Data, Variable, Relative) */
    0x09, 0x38,	      /*     Usage (Wheel) */
    0x15, 0x81,	      /*     Logical Minimum (-127) */
    0x25, 0x7f,	      /*     Logical Maximum (127) */
    0x75, 0x08,	      /*     Report Size (8) */
    0x95, 0x01,	      /*     Report Count (1) */
    0x81, 0x06,	      /*     Input (Data, Variable, Relative) */
    0x06, 0xa7, 0xff, /*     Usage Page (Vendor 0xFFA7) */
    0x09, 0x01,	      /*     Usage (1): absolute X */
    0x09, 0x02,	      /*     Usage (2): absolute Y */
    0x15, 0x00,	      /*     Logical Minimum (0) */
    0x26, 0xff, 0x7f, /*     Logical Maximum (32767) */
    0x75, 0x10,	      /*     Report Size (16) */
    0x95, 0x02,	      /*     Report Count (2) */
    0x81, 0x02,	      /*     Input (Data, Variable, Absolute) */
    0xc0,	      /*   End Collection */
    0xc0,	      /* End Collection */
};

/*
 * The synthesized descriptor of mode 3: a Mouse application collection holding a Stylus
 * physical collection (digitizer page 0x0D: tip switch, barrel switch, secondary barrel
 * switch, in range, then X and Y absolute 0..32767), and the wheel.  Its report is 6 bytes:
 * the four bits, X, Y, wheel.
 */
static const uint8_t kDtvHIDDigitizerDescriptor[] = {
    0x05, 0x01,	      /* Usage Page (Generic Desktop) */
    0x09, 0x02,	      /* Usage (Mouse) */
    0xa1, 0x01,	      /* Collection (Application) */
    0x05, 0x0d,	      /*   Usage Page (Digitizer) */
    0x09, 0x20,	      /*   Usage (Stylus) */
    0xa1, 0x00,	      /*   Collection (Physical) */
    0x09, 0x42,	      /*     Usage (Tip Switch) */
    0x09, 0x44,	      /*     Usage (Barrel Switch) */
    0x09, 0x5a,	      /*     Usage (Secondary Barrel Switch) */
    0x09, 0x32,	      /*     Usage (In Range) */
    0x15, 0x00,	      /*     Logical Minimum (0) */
    0x25, 0x01,	      /*     Logical Maximum (1) */
    0x75, 0x01,	      /*     Report Size (1) */
    0x95, 0x04,	      /*     Report Count (4) */
    0x81, 0x02,	      /*     Input (Data, Variable, Absolute) */
    0x95, 0x04,	      /*     Report Count (4) */
    0x81, 0x01,	      /*     Input (Constant) */
    0x05, 0x01,	      /*     Usage Page (Generic Desktop) */
    0x09, 0x30,	      /*     Usage (X) */
    0x09, 0x31,	      /*     Usage (Y) */
    0x15, 0x00,	      /*     Logical Minimum (0) */
    0x26, 0xff, 0x7f, /*     Logical Maximum (32767) */
    0x35, 0x00,	      /*     Physical Minimum (0) */
    0x46, 0xff, 0x7f, /*     Physical Maximum (32767) */
    0x75, 0x10,	      /*     Report Size (16) */
    0x95, 0x02,	      /*     Report Count (2) */
    0x81, 0x02,	      /*     Input (Data, Variable, Absolute) */
    0xc0,	      /*   End Collection */
    0x09, 0x38,	      /*   Usage (Wheel) */
    0x15, 0x81,	      /*   Logical Minimum (-127) */
    0x25, 0x7f,	      /*   Logical Maximum (127) */
    0x35, 0x00,	      /*   Physical Minimum (0) */
    0x45, 0x00,	      /*   Physical Maximum (0) */
    0x75, 0x08,	      /*   Report Size (8) */
    0x95, 0x01,	      /*   Report Count (1) */
    0x81, 0x06,	      /*   Input (Data, Variable, Relative) */
    0xc0,	      /* End Collection */
};

/* Where one input field sits in a report of the device (HID 1.11 §6.2.2.4-7). */
struct DtvHIDField {
	bool present;
	bool relative;
	uint8_t reportID;
	uint16_t bitOffset; /* after the report ID byte, when the report has one */
	uint8_t bitSize;
	int32_t logicalMin;
	int32_t logicalMax;
};

/* What the device's own descriptor says of a pointer: buttons, X, Y, the wheel. */
struct DtvHIDPointerLayout {
	bool usesReportIDs;
	DtvHIDField button[kDtvHIDButtonsMax];
	DtvHIDField x;
	DtvHIDField y;
	DtvHIDField wheel;
};

static uint32_t dtvHIDGetBits(const uint8_t *report, uint32_t len, uint32_t bitOffset,
			      uint32_t bitSize)
{
	uint32_t value = 0;
	uint32_t i;

	for (i = 0; i < bitSize && i < 32; i++) {
		uint32_t bit = bitOffset + i;

		if (bit / 8 >= len) {
			break;
		}
		if ((report[bit / 8] >> (bit % 8)) & 1u) {
			value |= 1u << i;
		}
	}
	return value;
}

/* A field's value in a report, sign-extended when its logical minimum is negative. */
static int32_t dtvHIDFieldValue(const DtvHIDField &f, const uint8_t *report, uint32_t len,
				bool usesReportIDs)
{
	uint32_t raw;
	uint32_t offset = f.bitOffset;

	if (usesReportIDs) {
		if (len == 0 || report[0] != f.reportID) {
			return 0;
		}
		offset += 8;
	}
	raw = dtvHIDGetBits(report, len, offset, f.bitSize);
	if (f.logicalMin < 0 && f.bitSize > 0 && f.bitSize < 32 && (raw >> (f.bitSize - 1)) & 1u) {
		raw |= ~((1u << f.bitSize) - 1u);
	}
	return (int32_t)raw;
}

/* Scale a value of [min, max] to [0, kDtvHIDAbsMax]. */
static int32_t dtvHIDScaleAbs(int32_t v, int32_t min, int32_t max)
{
	int64_t span = (int64_t)max - min;

	if (span <= 0) {
		return 0;
	}
	if (v < min) {
		v = min;
	}
	if (v > max) {
		v = max;
	}
	return (int32_t)(((int64_t)v - min) * kDtvHIDAbsMax / span);
}

/*
 * Walk a report descriptor (HID 1.11 §6.2.2) and note the input fields of a pointer: buttons
 * 1..5 (page 9), X, Y and the wheel (page 1, usages 0x30, 0x31, 0x38).  Long items, push/pop
 * and delimiters are not taken: the walk stops at the first (none of the devices this route
 * meets has one).  Returns whether X and Y were both found.
 */
static bool dtvHIDParsePointer(const uint8_t *d, uint32_t len, DtvHIDPointerLayout *out)
{
	uint32_t pos = 0;
	uint32_t usagePage = 0;
	int32_t logicalMin = 0;
	int32_t logicalMax = 0;
	uint32_t reportSize = 0;
	uint32_t reportCount = 0;
	uint8_t reportID = 0;
	uint32_t usages[kDtvHIDUsagesMax];
	uint32_t nUsages = 0;
	uint32_t usageMin = 0;
	uint32_t usageMax = 0;
	bool haveRange = false;
	uint32_t bitOffset[256];

	memset(out, 0, sizeof(*out));
	memset(bitOffset, 0, sizeof(bitOffset));
	while (pos < len) {
		uint8_t prefix = d[pos];
		uint32_t size = prefix & 0x3u;
		uint32_t type = (prefix >> 2) & 0x3u;
		uint32_t tag = (prefix >> 4) & 0xfu;
		uint32_t value = 0;
		int32_t svalue = 0;

		if (prefix == 0xfe) {
			break; /* a long item */
		}
		if (size == 3) {
			size = 4;
		}
		if (pos + 1 + size > len) {
			break;
		}
		for (uint32_t i = 0; i < size; i++) {
			value |= (uint32_t)d[pos + 1 + i] << (8 * i);
		}
		svalue = (int32_t)value;
		if (size == 1) {
			svalue = (int8_t)value;
		} else if (size == 2) {
			svalue = (int16_t)value;
		}
		pos += 1 + size;

		if (type == 1) { /* global */
			switch (tag) {
			case 0x0:
				usagePage = value;
				break;
			case 0x1:
				logicalMin = svalue;
				break;
			case 0x2:
				/* A maximum written unsigned in fewer bytes than its sign needs. */
				logicalMax = (logicalMin >= 0) ? (int32_t)value : svalue;
				break;
			case 0x7:
				reportSize = value;
				break;
			case 0x8:
				reportID = (uint8_t)value;
				out->usesReportIDs = true;
				break;
			case 0x9:
				reportCount = value;
				break;
			case 0xa: /* push */
			case 0xb: /* pop */
				return out->x.present && out->y.present;
			default:
				break;
			}
		} else if (type == 2) { /* local */
			uint32_t full = size == 4 ? value : ((usagePage << 16) | value);

			switch (tag) {
			case 0x0:
				if (nUsages < kDtvHIDUsagesMax) {
					usages[nUsages++] = full;
				}
				break;
			case 0x1:
				usageMin = full;
				haveRange = true;
				break;
			case 0x2:
				usageMax = full;
				haveRange = true;
				break;
			default:
				break;
			}
		} else if (type == 0) {	  /* main */
			if (tag == 0x8) { /* Input */
				bool constant = (value & 0x1u) != 0;
				bool relative = (value & 0x4u) != 0;

				for (uint32_t i = 0; i < reportCount && i < 1024; i++) {
					uint32_t usage = 0;
					DtvHIDField *f = NULL;

					if (!constant) {
						if (haveRange && usageMin + i <= usageMax) {
							usage = usageMin + i;
						} else if (i < nUsages) {
							usage = usages[i];
						} else if (nUsages != 0) {
							usage = usages[nUsages - 1];
						}
					}
					if (usage >= 0x90001u &&
					    usage < 0x90001u + kDtvHIDButtonsMax) {
						f = &out->button[usage - 0x90001u];
					} else if (usage == 0x10030u) {
						f = &out->x;
					} else if (usage == 0x10031u) {
						f = &out->y;
					} else if (usage == 0x10038u) {
						f = &out->wheel;
					}
					if (f != NULL && !f->present && reportSize <= 32) {
						f->present = true;
						f->relative = relative;
						f->reportID = reportID;
						f->bitOffset = (uint16_t)bitOffset[reportID];
						f->bitSize = (uint8_t)reportSize;
						f->logicalMin = logicalMin;
						f->logicalMax = logicalMax;
					}
					bitOffset[reportID] += reportSize;
				}
			}
			/* Every main item ends the local state (§6.2.2.8). */
			nUsages = 0;
			haveRange = false;
			usageMin = 0;
			usageMax = 0;
		}
	}
	return out->x.present && out->y.present;
}

static uint32_t dtvHIDPointerMode(void)
{
	uint32_t mode = kDtvHIDPtrAbsolute;

	if (PE_parse_boot_argn("dtvhid_ptr", &mode, sizeof(mode)) && mode > kDtvHIDPtrDigitizer) {
		mode = kDtvHIDPtrAbsolute;
	}
	return mode;
}

/* --- DtvUSBHIDDevice ------------------------------------------------------------------------ */

class DtvUSBHIDDevice : public IOHIDDevice
{
	OSDeclareDefaultStructors(DtvUSBHIDDevice);

	uint32_t fUnit = 0;
	uint32_t fGeneration = 0;
	uint16_t fVendor = 0;
	uint16_t fProduct = 0;
	uint8_t fSubclass = 0;
	uint8_t fProtocol = 0;
	uint32_t fLocation = 0;
	uint32_t fDescLen = 0;
	uint8_t fDesc[kDtvHIDDescMax] = {};
	uint32_t fMode = kDtvHIDPtrRaw; /* how this device is presented, see the header */
	bool fAbsolute = false;		/* its descriptor is an absolute pointer's */
	DtvHIDPointerLayout fLayout = {};
	IOBufferMemoryDescriptor *fReport = nullptr; /* the report handed to handleReport */
	bool fRegistered = false;
	uint32_t fDelivered = 0;
	uint32_t fNonEmptyLogged = 0; /* non-empty reports logged, up to kDtvHIDNonEmptyLog */
	/* Mode 2: the last position in screen pixels, and whether the pointer was homed. */
	bool fHomed = false;
	int32_t fLastX = 0;
	int32_t fLastY = 0;
	uint32_t fScreenW = 1280;
	uint32_t fScreenH = 800;

	static void reportTrampoline(void *refcon, uint32_t unit, const uint8_t *report,
				     uint32_t len);
	void deliver(const uint8_t *report, uint32_t len);
	void handOver(const uint8_t *report, uint32_t len);
	void translate(const uint8_t *report, uint32_t len);

      public:
	bool initWithUnit(uint32_t unit, uint32_t generation);
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	void unregisterReports();
	uint32_t unit() const
	{
		return fUnit;
	}
	uint32_t generation() const
	{
		return fGeneration;
	}
	/* Whether reports reach the event driver in the synthesized absolute layout. */
	bool absoluteSynthesized() const
	{
		return fAbsolute && fMode == kDtvHIDPtrAbsolute;
	}

	/* The slots with a body of ours (kc-vma2-27.2.1.bin); the names are the generated
	 * header's. */
	uint64_t __kexthdr_slot_275(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE; /* newTransportString() const */
	uint64_t
	__kexthdr_slot_276(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
			   uint64_t) APPLE_KEXT_OVERRIDE; /* newManufacturerString() const */
	uint64_t __kexthdr_slot_277(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE; /* newProductString() const */
	uint64_t __kexthdr_slot_278(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE; /* newVendorIDNumber() const */
	uint64_t __kexthdr_slot_279(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE; /* newProductIDNumber() const */
	uint64_t __kexthdr_pure_284(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t)
	    APPLE_KEXT_OVERRIDE; /* newReportDescriptor(IOMemoryDescriptor**) const */
	uint64_t __kexthdr_slot_296(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE; /* newLocationIDNumber() const */
};

OSDefineMetaClassAndStructors(DtvUSBHIDDevice, IOHIDDevice);

bool DtvUSBHIDDevice::initWithUnit(uint32_t unit, uint32_t generation)
{
	uint32_t descLen = 0;
	uint32_t actual = 0;
	char screen[32] = {};

	if (!IOHIDDevice::init(nullptr)) {
		return false;
	}
	fUnit = unit;
	fGeneration = generation;
	if (dtv_usb_hid_info(unit, &fGeneration, &fVendor, &fProduct, &fSubclass, &fProtocol,
			     &fLocation, &descLen) != 0 ||
	    fGeneration != generation || descLen == 0 || descLen > kDtvHIDDescMax) {
		return false;
	}
	if (dtv_usb_hid_descriptor(unit, generation, fDesc, sizeof(fDesc), &actual) != 0 ||
	    actual != descLen) {
		return false;
	}
	fDescLen = actual;
	fReport = IOBufferMemoryDescriptor::withCapacity(kDtvHIDReportMax, kIODirectionOutIn);
	if (fReport == nullptr) {
		return false;
	}
	if (dtvHIDParsePointer(fDesc, fDescLen, &fLayout) && !fLayout.x.relative &&
	    !fLayout.y.relative && fLayout.x.logicalMax > fLayout.x.logicalMin &&
	    fLayout.y.logicalMax > fLayout.y.logicalMin) {
		fAbsolute = true;
		fMode = dtvHIDPointerMode();
	}
	if (PE_parse_boot_argn("dtvhid_screen", screen, sizeof(screen))) {
		uint32_t w = 0;
		uint32_t h = 0;
		const char *p = screen;

		while (*p >= '0' && *p <= '9') {
			w = w * 10 + (uint32_t)(*p++ - '0');
		}
		if (*p == 'x' || *p == 'X') {
			p++;
			while (*p >= '0' && *p <= '9') {
				h = h * 10 + (uint32_t)(*p++ - '0');
			}
		}
		if (w >= 64 && w <= 16384 && h >= 64 && h <= 16384) {
			fScreenW = w;
			fScreenH = h;
		}
	}
	/*
	 * IOHIDFamily's _MatchPropertyTable (to which IOHIDInterface::matchPropertyTable hands
	 * every personality on IOHIDInterface) refuses a personality that names
	 * HIDDefaultBehavior when the device has no such property; Apple's USB HID device gets it
	 * from its own personality.  Ours sets it, empty as Apple's, so that the event drivers'
	 * personalities that ask for it match our interfaces too (lot D2b, m27-mu-52).
	 */
	IORegistryEntry::setProperty("HIDDefaultBehavior", "");
	return true;
}

bool DtvUSBHIDDevice::start(IOService *provider)
{
	int rc;

	if (!IOHIDDevice::start(provider)) {
		IOLog("dtv usb-hid: unit %u: IOHIDDevice::start failed\n", fUnit);
		return false;
	}
	rc = dtv_usb_hid_register(fUnit, fGeneration, &DtvUSBHIDDevice::reportTrampoline, this);
	if (rc != 0) {
		IOLog("dtv usb-hid: unit %u: the kernel refused the report callback (errno %d)\n",
		      fUnit, rc);
		return false;
	}
	fRegistered = true;
	IOLog("dtv usb-hid: unit %u: IOHIDDevice %04x:%04x registered, class 3/%u/%u, report "
	      "descriptor %u bytes%s (dtvhid_ptr=%u)\n",
	      fUnit, fVendor, fProduct, fSubclass, fProtocol, fDescLen,
	      fAbsolute ? ", absolute pointer" : "", fAbsolute ? fMode : 0u);
	return true;
}

void DtvUSBHIDDevice::unregisterReports()
{
	if (fRegistered) {
		(void)dtv_usb_hid_unregister(fUnit);
		fRegistered = false;
	}
}

void DtvUSBHIDDevice::stop(IOService *provider)
{
	unregisterReports();
	IOHIDDevice::stop(provider);
}

void DtvUSBHIDDevice::free(void)
{
	unregisterReports();
	if (fReport != nullptr) {
		fReport->release();
		fReport = nullptr;
	}
	IOHIDDevice::free();
}

void DtvUSBHIDDevice::reportTrampoline(void *refcon, uint32_t unit, const uint8_t *report,
				       uint32_t len)
{
	DtvUSBHIDDevice *self = (DtvUSBHIDDevice *)refcon;

	if (self != nullptr && unit == self->fUnit) {
		self->deliver(report, len);
	}
}

/* One report to IOHIDDevice::handleReport (slot 285), through the one buffer of the device:
 * the kernel delivers one report at a time. */
void DtvUSBHIDDevice::handOver(const uint8_t *report, uint32_t len)
{
	if (len > kDtvHIDReportMax) {
		len = kDtvHIDReportMax;
	}
	fReport->setLength(0);
	if (!fReport->appendBytes(report, len)) {
		return;
	}
	uint32_t rc =
	    (uint32_t)__kexthdr_slot_285((uint64_t)fReport, kDtvHIDReportTypeInput, 0, 0, 0, 0, 0);
	bool empty = true;

	for (uint32_t i = 0; i < len; i++) {
		if (report[i] != 0) {
			empty = false;
			break;
		}
	}
	if (!empty && fNonEmptyLogged < kDtvHIDNonEmptyLog) {
		fNonEmptyLogged++;
		IOLog(
		    "dtv usb-hid: unit %u: report to handleReport (0x%x): %02x %02x %02x %02x %02x "
		    "%02x %02x %02x (%u bytes)\n",
		    fUnit, rc, report[0], len > 1 ? report[1] : 0, len > 2 ? report[2] : 0,
		    len > 3 ? report[3] : 0, len > 4 ? report[4] : 0, len > 5 ? report[5] : 0,
		    len > 6 ? report[6] : 0, len > 7 ? report[7] : 0, len);
	}
}

static void dtvHIDPutLE16(uint8_t *p, int32_t v)
{
	p[0] = (uint8_t)(v & 0xff);
	p[1] = (uint8_t)((v >> 8) & 0xff);
}

static int32_t dtvHIDClamp(int32_t v, int32_t lo, int32_t hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

/* An absolute pointer's report, rewritten into the synthesized layout of fMode. */
void DtvUSBHIDDevice::translate(const uint8_t *report, uint32_t len)
{
	const DtvHIDPointerLayout &l = fLayout;
	uint32_t buttons = 0;
	int32_t ax;
	int32_t ay;
	int32_t wheel = 0;
	uint8_t out[kDtvHIDSynthReportLen] = {};

	if (l.usesReportIDs && (len == 0 || report[0] != l.x.reportID)) {
		return; /* another report of the device: not the pointer's */
	}
	for (uint32_t b = 0; b < kDtvHIDButtonsMax; b++) {
		if (l.button[b].present &&
		    dtvHIDFieldValue(l.button[b], report, len, l.usesReportIDs) != 0) {
			buttons |= 1u << b;
		}
	}
	ax = dtvHIDScaleAbs(dtvHIDFieldValue(l.x, report, len, l.usesReportIDs), l.x.logicalMin,
			    l.x.logicalMax);
	ay = dtvHIDScaleAbs(dtvHIDFieldValue(l.y, report, len, l.usesReportIDs), l.y.logicalMin,
			    l.y.logicalMax);
	if (l.wheel.present) {
		wheel =
		    dtvHIDClamp(dtvHIDFieldValue(l.wheel, report, len, l.usesReportIDs), -127, 127);
	}

	if (fMode == kDtvHIDPtrDigitizer) {
		out[0] = (uint8_t)((buttons & 0x7u) | 0x8u); /* tip, barrel, secondary; in range */
		dtvHIDPutLE16(&out[1], ax);
		dtvHIDPutLE16(&out[3], ay);
		out[5] = (uint8_t)(int8_t)wheel;
		handOver(out, kDtvHIDDigitizerReportLen);
		return;
	}

	out[0] = (uint8_t)(buttons & 0x1fu);
	out[5] = (uint8_t)(int8_t)wheel;
	dtvHIDPutLE16(&out[6], ax);
	dtvHIDPutLE16(&out[8], ay);
	if (fMode == kDtvHIDPtrRelative) {
		int32_t px = (int32_t)((int64_t)ax * (int64_t)(fScreenW - 1) / kDtvHIDAbsMax);
		int32_t py = (int32_t)((int64_t)ay * (int64_t)(fScreenH - 1) / kDtvHIDAbsMax);

		if (!fHomed) {
			/* Into the top-left corner first: the event system clamps the pointer
			 * there, so the deltas that follow start from a known place. */
			uint8_t home[kDtvHIDSynthReportLen] = {};

			home[0] = out[0];
			dtvHIDPutLE16(&home[1], -32767);
			dtvHIDPutLE16(&home[3], -32767);
			handOver(home, kDtvHIDSynthReportLen);
			fHomed = true;
			fLastX = 0;
			fLastY = 0;
		}
		dtvHIDPutLE16(&out[1], dtvHIDClamp(px - fLastX, -32767, 32767));
		dtvHIDPutLE16(&out[3], dtvHIDClamp(py - fLastY, -32767, 32767));
		fLastX = px;
		fLastY = py;
	}
	handOver(out, kDtvHIDSynthReportLen);
}

void DtvUSBHIDDevice::deliver(const uint8_t *report, uint32_t len)
{
	fDelivered++;
	if (fDelivered == 1) {
		IOLog("dtv usb-hid: unit %u: first report to IOHIDFamily (%u bytes)\n", fUnit, len);
	}
	if (fAbsolute && fMode != kDtvHIDPtrRaw) {
		translate(report, len);
	} else {
		handOver(report, len);
	}
}

/* newReportDescriptor(IOMemoryDescriptor **descriptor) const: the device's own descriptor,
 * or the synthesized one of an absolute pointer. */
uint64_t DtvUSBHIDDevice::__kexthdr_pure_284(uint64_t descriptor, uint64_t, uint64_t, uint64_t,
					     uint64_t, uint64_t, uint64_t)
{
	IOMemoryDescriptor **out = (IOMemoryDescriptor **)descriptor;
	const void *bytes = fDesc;
	vm_size_t len = fDescLen;

	if (out == nullptr) {
		return (uint32_t)kIOReturnBadArgument;
	}
	if (fAbsolute && (fMode == kDtvHIDPtrAbsolute || fMode == kDtvHIDPtrRelative)) {
		bytes = kDtvHIDPointerDescriptor;
		len = sizeof(kDtvHIDPointerDescriptor);
	} else if (fAbsolute && fMode == kDtvHIDPtrDigitizer) {
		bytes = kDtvHIDDigitizerDescriptor;
		len = sizeof(kDtvHIDDigitizerDescriptor);
	}
	*out = IOBufferMemoryDescriptor::withBytes(bytes, len, kIODirectionNone);
	return *out != nullptr ? (uint32_t)kIOReturnSuccess : (uint32_t)kIOReturnNoMemory;
}

/* newTransportString() const */
uint64_t DtvUSBHIDDevice::__kexthdr_slot_275(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					     uint64_t, uint64_t)
{
	return (uint64_t)OSString::withCString("USB");
}

/* newManufacturerString() const: the string descriptors are not read; a fixed name. */
uint64_t DtvUSBHIDDevice::__kexthdr_slot_276(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					     uint64_t, uint64_t)
{
	return (uint64_t)OSString::withCString("DarwinTV USB");
}

/* newProductString() const */
uint64_t DtvUSBHIDDevice::__kexthdr_slot_277(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					     uint64_t, uint64_t)
{
	const char *name = "USB HID device";

	if (fProtocol == 1) {
		name = "USB Keyboard";
	} else if (fAbsolute) {
		name = "USB Absolute Pointer";
	} else if (fProtocol == 2) {
		name = "USB Mouse";
	}
	return (uint64_t)OSString::withCString(name);
}

/* newVendorIDNumber() const */
uint64_t DtvUSBHIDDevice::__kexthdr_slot_278(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					     uint64_t, uint64_t)
{
	return (uint64_t)OSNumber::withNumber(fVendor, 32);
}

/* newProductIDNumber() const */
uint64_t DtvUSBHIDDevice::__kexthdr_slot_279(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					     uint64_t, uint64_t)
{
	return (uint64_t)OSNumber::withNumber(fProduct, 32);
}

/* newLocationIDNumber() const */
uint64_t DtvUSBHIDDevice::__kexthdr_slot_296(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					     uint64_t, uint64_t)
{
	return (uint64_t)OSNumber::withNumber(fLocation, 32);
}

/* --- DtvUSBHIDPointer ----------------------------------------------------------------------- */

class DtvUSBHIDPointer : public IOHIDEventDriver
{
	OSDeclareDefaultStructors(DtvUSBHIDPointer);

	DtvUSBHIDDevice *fDevice = nullptr; /* not retained: our provider's provider */
	uint32_t fAbsoluteEvents = 0;

	/* IOHIDEventService::dispatchAbsolutePointerEvent (slot 289), called non-virtually:
	 * IOHIDEventDriver does not override it.  Declared here with its real types, as the
	 * placeholder's seven integer arguments cannot carry the three on the stack. */
	// clang-format off
	void dtvDispatchAbsolute(uint64_t timeStamp, int32_t x, int32_t y, IOGBounds *bounds,
				 uint32_t buttonState, bool inRange, int32_t tipPressure,
				 int32_t tipPressureMin, int32_t tipPressureMax, uint32_t options)
	    __asm__("__ZN17IOHIDEventService28dispatchAbsolutePointerEventEyiiP9IOGBoundsjbiiij");
	// clang-format on

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;

	/* handleInterruptReport(unsigned long long, IOMemoryDescriptor*, IOHIDReportType,
	 * unsigned int), slot 326 */
	uint64_t __kexthdr_slot_326(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(DtvUSBHIDPointer, IOHIDEventDriver);

bool DtvUSBHIDPointer::start(IOService *provider)
{
	IOService *device = provider != nullptr ? provider->getProvider() : nullptr;

	fDevice = OSDynamicCast(DtvUSBHIDDevice, device);
	if (!IOHIDEventDriver::start(provider)) {
		IOLog("dtv usb-hid: DtvUSBHIDPointer: IOHIDEventDriver start failed\n");
		return false;
	}
	IOLog("dtv usb-hid: DtvUSBHIDPointer started on unit %d (%s)\n",
	      fDevice != nullptr ? (int)fDevice->unit() : -1,
	      fDevice != nullptr && fDevice->absoluteSynthesized()
		  ? "absolute: dispatchAbsolutePointerEvent"
		  : "Apple's IOHIDEventDriver paths");
	return true;
}

uint64_t DtvUSBHIDPointer::__kexthdr_slot_326(uint64_t timeStamp, uint64_t report,
					      uint64_t reportType, uint64_t reportID, uint64_t a5,
					      uint64_t a6, uint64_t a7)
{
	IOMemoryDescriptor *md = (IOMemoryDescriptor *)report;
	uint8_t r[kDtvHIDSynthReportLen] = {};
	IOGBounds bounds = {0, kDtvHIDAbsMax, 0, kDtvHIDAbsMax};

	if (fDevice == nullptr || !fDevice->absoluteSynthesized() || md == nullptr ||
	    reportType != kDtvHIDReportTypeInput || md->getLength() < kDtvHIDSynthReportLen ||
	    md->readBytes(0, r, sizeof(r)) != sizeof(r)) {
		return IOHIDEventDriver::__kexthdr_slot_326(timeStamp, report, reportType, reportID,
							    a5, a6, a7);
	}
	int32_t ax = (int32_t)(r[6] | ((uint32_t)r[7] << 8));
	int32_t ay = (int32_t)(r[8] | ((uint32_t)r[9] << 8));
	int32_t wheel = (int8_t)r[5];

	dtvDispatchAbsolute(timeStamp, ax, ay, &bounds, r[0] & 0x1fu, true, 0, 0, 255, 0);
	if (wheel != 0) {
		/* dispatchScrollWheelEvent(timeStamp, deltaAxis1, deltaAxis2, deltaAxis3,
		 * options), slot 290: axis 1 is vertical. */
		(void)__kexthdr_slot_290(timeStamp, (uint64_t)(int64_t)wheel, 0, 0, 0, 0, 0);
	}
	fAbsoluteEvents++;
	if (fAbsoluteEvents == 1 || fAbsoluteEvents == 100 || fAbsoluteEvents == 10000) {
		IOLog("dtv usb-hid: DtvUSBHIDPointer: absolute pointer event %u (x %d, y %d, "
		      "buttons 0x%x)\n",
		      fAbsoluteEvents, ax, ay, r[0] & 0x1fu);
	}
	return (uint32_t)kIOReturnSuccess;
}

/* --- DtvUSBHIDHub --------------------------------------------------------------------------- */

class DtvUSBHIDHub : public IOService
{
	OSDeclareDefaultStructors(DtvUSBHIDHub);

	thread_call_t fScan = nullptr;
	volatile bool fStopping = false;
	DtvUSBHIDDevice *fDevices[kDtvHIDMaxUnits] = {};
	uint32_t fAge[kDtvHIDMaxUnits] = {};   /* scans since the device started */
	uint8_t fStages[kDtvHIDMaxUnits] = {}; /* bit 0 interface, 1 driver, 2 missing logged */

	void checkStages(uint32_t unit);

	static void scanTrampoline(thread_call_param_t param0, thread_call_param_t param1);
	void scan();
	void dropUnit(uint32_t unit);

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(DtvUSBHIDHub, IOService);

bool DtvUSBHIDHub::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	fScan = thread_call_allocate(scanTrampoline, this);
	if (fScan == nullptr) {
		IOLog("dtv usb-hid: DtvUSBHIDHub: no thread call\n");
		return false;
	}
	setName("DtvUSBHIDHub");
	registerService();
	IOLog("dtv usb-hid: DtvUSBHIDHub started (%d unit numbers, dtvhid_ptr=%u)\n",
	      dtv_usb_hid_units(), dtvHIDPointerMode());
	thread_call_enter(fScan);
	return true;
}

void DtvUSBHIDHub::stop(IOService *provider)
{
	fStopping = true;
	if (fScan != nullptr) {
		(void)thread_call_cancel_wait(fScan);
	}
	for (uint32_t u = 0; u < kDtvHIDMaxUnits; u++) {
		dropUnit(u);
	}
	IOService::stop(provider);
}

void DtvUSBHIDHub::free(void)
{
	if (fScan != nullptr) {
		(void)thread_call_free(fScan);
		fScan = nullptr;
	}
	IOService::free();
}

void DtvUSBHIDHub::scanTrampoline(thread_call_param_t param0, thread_call_param_t param1)
{
	(void)param1;
	((DtvUSBHIDHub *)param0)->scan();
}

void DtvUSBHIDHub::dropUnit(uint32_t unit)
{
	DtvUSBHIDDevice *d = fDevices[unit];

	if (d == nullptr) {
		return;
	}
	fDevices[unit] = nullptr;
	fAge[unit] = 0;
	fStages[unit] = 0;
	d->unregisterReports();
	d->terminate();
	d->release();
	IOLog("dtv usb-hid: unit %u: IOHIDDevice terminated\n", unit);
}

/*
 * The IOKit stages above one device, each logged once: the IOHIDInterface IOHIDFamily attaches
 * above it (createInterface, from the device's publish notification), then the event driver
 * matched on that interface (Apple's IOHIDEventDriver for the keyboard, DtvUSBHIDPointer for a
 * pointer).  A stage still missing after kDtvHIDStageScans scans is logged once too.
 */
void DtvUSBHIDHub::checkStages(uint32_t unit)
{
	DtvUSBHIDDevice *d = fDevices[unit];
	OSIterator *ifaces;
	OSObject *o;

	if (d == nullptr || (fStages[unit] & 0x3u) == 0x3u) {
		return;
	}
	fAge[unit]++;
	ifaces = d->getChildIterator(gIOServicePlane);
	if (ifaces == nullptr) {
		return;
	}
	while ((o = ifaces->getNextObject()) != nullptr) {
		IOService *iface = OSDynamicCast(IOService, o);
		OSIterator *drivers;
		OSObject *p;

		if (iface == nullptr) {
			continue;
		}
		if ((fStages[unit] & 0x1u) == 0) {
			fStages[unit] |= 0x1u;
			IOLog(
			    "dtv usb-hid: unit %u: %s attached above the IOHIDDevice (registry id "
			    "0x%llx)\n",
			    unit, iface->getMetaClass()->getClassName(),
			    iface->getRegistryEntryID());
		}
		drivers = iface->getChildIterator(gIOServicePlane);
		if (drivers == nullptr) {
			continue;
		}
		while ((p = drivers->getNextObject()) != nullptr) {
			IOService *driver = OSDynamicCast(IOService, p);

			if (driver != nullptr && (fStages[unit] & 0x2u) == 0) {
				fStages[unit] |= 0x2u;
				IOLog("dtv usb-hid: unit %u: event driver %s attached on the %s "
				      "(registry "
				      "id 0x%llx)\n",
				      unit, driver->getMetaClass()->getClassName(),
				      iface->getMetaClass()->getClassName(),
				      driver->getRegistryEntryID());
			}
		}
		drivers->release();
	}
	ifaces->release();
	if ((fStages[unit] & 0x3u) != 0x3u && fAge[unit] >= kDtvHIDStageScans &&
	    (fStages[unit] & 0x4u) == 0) {
		fStages[unit] |= 0x4u;
		IOLog("dtv usb-hid: unit %u: after %u ms still no %s\n", unit,
		      fAge[unit] * kDtvHIDScanMs,
		      (fStages[unit] & 0x1u) == 0 ? "IOHIDInterface above the IOHIDDevice"
						  : "event driver on its IOHIDInterface");
	}
}

/* On the thread call: bring the devices in line with the kernel's units, then poll again. */
void DtvUSBHIDHub::scan()
{
	int units = dtv_usb_hid_units();

	if (units > kDtvHIDMaxUnits) {
		units = kDtvHIDMaxUnits;
	}
	for (uint32_t u = 0; !fStopping && u < (uint32_t)units; u++) {
		uint32_t generation = 0;
		bool present = dtv_usb_hid_info(u, &generation, nullptr, nullptr, nullptr, nullptr,
						nullptr, nullptr) == 0;

		if (fDevices[u] != nullptr &&
		    (!present || fDevices[u]->generation() != generation)) {
			dropUnit(u);
		}
		if (fDevices[u] != nullptr) {
			checkStages(u);
			continue;
		}
		if (!present) {
			continue;
		}
		DtvUSBHIDDevice *d = OSTypeAlloc(DtvUSBHIDDevice);

		if (d == nullptr) {
			continue;
		}
		if (!d->initWithUnit(u, generation)) {
			IOLog("dtv usb-hid: unit %u: the device could not be read\n", u);
			d->release();
			continue;
		}
		if (!d->attach(this)) {
			d->release();
			continue;
		}
		if (!d->start(this)) {
			d->unregisterReports();
			d->detach(this);
			d->release();
			continue;
		}
		fDevices[u] = d;
	}
	if (!fStopping) {
		uint64_t deadline = 0;

		clock_interval_to_deadline(kDtvHIDScanMs, kMillisecondScale, &deadline);
		thread_call_enter_delayed(fScan, deadline);
	}
}
