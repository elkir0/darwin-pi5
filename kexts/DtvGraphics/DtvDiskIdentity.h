/*
 * DtvDiskIdentity.h: what our disks are made of, for macOS.
 *
 * IOStorage looks for "Medium Type" in the "Device Characteristics" of the device under a disk,
 * and answers DKIOCISSOLIDSTATE with it.  Without it the kernel takes the disk for a spinning
 * one: it holds the reads and writes of background work back much longer after each one of the
 * foreground, reads ahead by smaller pieces, and `diskutil info` has no "Solid State" to show.
 *
 * Every disk of ours is said to be solid state: the USB one (the board's root), NVMe and QEMU's.
 * A USB disk that spins would say so in a page of its own (SCSI's Block Device Characteristics,
 * B1h), which some USB bridges answer badly: it is not asked for.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef DTV_DISK_IDENTITY_H
#define DTV_DISK_IDENTITY_H

#include <IOKit/IOService.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>

static inline void dtv_disk_is_solid_state(IOService *disk)
{
	OSDictionary *device = OSDictionary::withCapacity(1);
	OSString *type = OSString::withCString("Solid State");

	if (device != nullptr && type != nullptr && device->setObject("Medium Type", type))
		disk->setProperty("Device Characteristics", device);
	OSSafeReleaseNULL(type);
	OSSafeReleaseNULL(device);
}

#endif /* DTV_DISK_IDENTITY_H */
