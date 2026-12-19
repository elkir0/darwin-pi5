/*
 * dtv_metal_probe.m — test Metal device discovery on tvOS 16.6 (ADR 0013, step 1).
 *
 * Adapted from oosexgang/hakios-xnu-kernel at e72c3ed:
 *   - components/metal/src/metal_props.c (IORegistryEntrySetCFProperties switch)
 *
 * Copyright © 2026 HakiOS contributors; modifications © 2026 DarwinTV contributors
 * SPDX-License-Identifier: APSL-2.0
 */

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#import <objc/runtime.h>
#include <stdio.h>
#include <string.h>
#include <TargetConditionals.h>   /* TARGET_OS_OSX: which service to ask, and who owns the names */

#if defined(__has_include) && __has_include(<IOKit/IOKitLib.h>)
#include <IOKit/IOKitLib.h>
#else
/*
 * AppleTVOS SDK omits IOKit.framework headers even though IOKit.framework is
 * present in the tvOS dyld shared cache. Declare the exact C ABI prototypes.
 */
typedef mach_port_t io_object_t;
typedef io_object_t io_registry_entry_t;
typedef io_object_t io_service_t;

#define IO_OBJECT_NULL ((io_object_t)0)

extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern io_service_t IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching);
extern kern_return_t IOObjectRelease(io_object_t object);
#endif

/*
 * WHICH SERVICE, AND WHO OWNS THE PLUG-IN NAMES. macOS 13.5's Metal matches services that
 * conform to `IOAccelerator` (docs/open-questions.md, Q119), and the kernel publishes our
 * DtvMetalAccelerator -- a subclass, so this match finds it -- with MetalPluginName and
 * MetalPluginClassName already set. There is nothing for the probe to write: setting them
 * would test a property set the boot does not rely on, and clearing them afterwards would
 * take the names away from every process that asks Metal next. The tvOS route is the other
 * way round -- its IOAcceleratorES service carries no names, and the probe sets and clears
 * them itself -- and that path is kept exactly as it was.
 */
#if TARGET_OS_OSX
#define DTV_ACCEL_SERVICE "IOAccelerator"
#define DTV_PROBE_WRITES_NAMES 0
#else
#define DTV_ACCEL_SERVICE "IOAcceleratorES"
#define DTV_PROBE_WRITES_NAMES 1
#endif

/*
 * Reach _IORegistryEntrySetCFProperties directly by asm label (as HakiOS
 * metal_props.c does) because SDK headers mark it unavailable on mobile/tvOS
 * even though IOKit exports it in the dyld shared cache.
 */
extern kern_return_t
dtv_set_cf_properties(io_registry_entry_t entry,
		      CFTypeRef properties) __asm("_IORegistryEntrySetCFProperties");

/*
 * AppleTVOS SDK headers mark MTLCopyAllDevices as API_AVAILABLE(ios(18.0)),
 * which causes -mtvos-version-min=16.0 to treat it as unguarded/unavailable.
 * Weak-import it by asm label so it runs if tvOS 16.6 Metal exports it and
 * degrades cleanly instead of failing dyld binding if it does not.
 */
extern NSArray<id<MTLDevice>> *dtv_mtl_copy_all_devices(void) __asm("_MTLCopyAllDevices")
    __attribute__((weak_import));

static void print_device(const char *label, id<MTLDevice> dev, BOOL *found_dtv)
{
	if (dev == nil) {
		printf("dtv-metal-probe: %s: nil\n", label);
		return;
	}
	const char *cls = class_getName(object_getClass(dev));
	NSString *name = [dev name];

	printf("dtv-metal-probe: %s: class=%s name=\"%s\"\n", label, cls != NULL ? cls : "(null)",
	       name != nil ? [name UTF8String] : "(nil)");
	if (cls != NULL && strcmp(cls, "DtvMetalDevice") == 0) {
		*found_dtv = YES;
	}
}

/*
 * dtv-metal-probe [--keep]: with --keep, name the bundle on IOAcceleratorES and exit, leaving the
 * names set, so that the programs dtvmetal_procs= names take the device when they next ask Metal
 * (for backboardd, at its next launch); nothing else is done. On macOS the names are the
 * kernel's and --keep has nothing to keep (DTV_PROBE_WRITES_NAMES).
 */
int main(int argc, char **argv)
{
	BOOL keep = argc > 1 && strcmp(argv[1], "--keep") == 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	setvbuf(stderr, NULL, _IONBF, 0);

	@autoreleasepool {
		CFMutableDictionaryRef match = IOServiceMatching(DTV_ACCEL_SERVICE);
		io_service_t service = IO_OBJECT_NULL;

		if (match != NULL) {
			service = IOServiceGetMatchingService(MACH_PORT_NULL, match);
		}
		if (service == IO_OBJECT_NULL) {
			printf("dtv-metal-probe: no %s service found\n", DTV_ACCEL_SERVICE);
			return 2;
		}

#if DTV_PROBE_WRITES_NAMES
		NSDictionary *enableProps = @{
			@"MetalPluginName" : @"DtvMetal",
			@"MetalPluginClassName" : @"DtvMetalDevice",
		};
		kern_return_t set_kr = dtv_set_cf_properties(service, (CFTypeRef)enableProps);
		printf("dtv-metal-probe: set MetalPluginName=DtvMetal "
		       "MetalPluginClassName=DtvMetalDevice -> kern_return_t=%#x (%d)\n",
		       (unsigned)set_kr, (int)set_kr);
		if (keep) {
			printf("dtv-metal-probe: --keep: the names stay set\n");
			IOObjectRelease(service);
			return set_kr == KERN_SUCCESS ? 0 : 1;
		}
#else
		(void)keep;
		printf("dtv-metal-probe: discovery only: the kernel publishes MetalPluginName="
		       "DtvMetal MetalPluginClassName=DtvMetalDevice on this service\n");
#endif

		BOOL found_dtv = NO;
		id<MTLDevice> defaultDev = MTLCreateSystemDefaultDevice();
		print_device("MTLCreateSystemDefaultDevice", defaultDev, &found_dtv);

		if (dtv_mtl_copy_all_devices != NULL) {
			NSArray<id<MTLDevice>> *all = dtv_mtl_copy_all_devices();
			NSUInteger count = all != nil ? [all count] : 0;

			printf("dtv-metal-probe: MTLCopyAllDevices: %lu device(s)\n",
			       (unsigned long)count);
			for (NSUInteger i = 0; i < count; i++) {
				char label[64];
				snprintf(label, sizeof(label), "MTLCopyAllDevices[%lu]",
					 (unsigned long)i);
				print_device(label, [all objectAtIndex:i], &found_dtv);
			}
			[all release];
		} else {
			printf("dtv-metal-probe: MTLCopyAllDevices: symbol not present in "
			       "Metal.framework\n");
		}

#if DTV_PROBE_WRITES_NAMES
		NSDictionary *clearProps = @{
			@"MetalPluginName" : @"",
			@"MetalPluginClassName" : @"",
		};
		kern_return_t clear_kr = dtv_set_cf_properties(service, (CFTypeRef)clearProps);
		printf("dtv-metal-probe: clear MetalPluginName=\"\" "
		       "MetalPluginClassName=\"\" -> kern_return_t=%#x (%d)\n",
		       (unsigned)clear_kr, (int)clear_kr);
#endif

		[defaultDev release];
		IOObjectRelease(service);
		return found_dtv ? 0 : 1;
	}
}
