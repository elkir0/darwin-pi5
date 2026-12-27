/*
 * metal_default_device.m: a library that answers for MTLCreateSystemDefaultDevice() and
 * MTLCopyAllDevices() with the device its program names, once it has named one
 * (tests/metal_coreimage_host.m). RenderBox, CoreImage and CoreUI ask Metal by those two and take
 * no device from their caller; this driver is only among Metal's own on the board.
 *
 * SPDX-License-Identifier: MIT
 */

#import <Metal/Metal.h>

static id<MTLDevice> (*given)(void);

__attribute__((visibility("default"))) void use_default_device(id<MTLDevice> (*device)(void))
{
	given = device;
}

static id<MTLDevice> default_device(void)
{
	return given != NULL ? given() : MTLCreateSystemDefaultDevice();
}

static NSArray<id<MTLDevice>> *all_devices(void)
{
	if (given == NULL) {
		return MTLCopyAllDevices();
	}
	return [[NSArray alloc] initWithObjects:[given() autorelease], nil];
}

/* dyld's own table: these in the place of those, for every image but this one */
__attribute__((used, section("__DATA,__interpose"))) static const struct {
	const void *ours, *theirs;
} in_place_of[] = {
    {(const void *)default_device, (const void *)MTLCreateSystemDefaultDevice},
    {(const void *)all_devices, (const void *)MTLCopyAllDevices},
};
