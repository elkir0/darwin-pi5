/*
 * DtvMediaIcon.cpp — macOS draws its standard icon for the volumes of our disks.
 *
 * Apple's IOBlockStorageDriver names an icon on each IOMedia it makes (IOMediaIcon: a file of IOStorageFamily.kext,
 * by the kext's identifier). Finding a kext by its identifier is kernelmanagerd's, which reads it in the kernel file
 * Apple booted. Ours is another, so the answer is none, and the icon of every volume was drawn empty: "Macintosh HD"
 * without its picture (Q180; with kernelmanagerd running, m27-hw-24, the same). A medium that names no icon has the
 * standard one of CoreTypes, as /dev has. So the name that cannot be followed is taken off.
 *
 * SPDX-License-Identifier: MIT
 */

#include "DtvMediaIcon.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSDictionary.h>

/* One more IOMedia is published: if it lies on our disk, it names no icon. */
static bool
dtv_media_published(void *target, void *refCon, IOService *media, IONotifier *notifier)
{
	(void)refCon;
	(void)notifier;
	for (IOService *under = media; under != nullptr; under = under->getProvider()) {
		if (under == (IOService *)target) {
			media->removeProperty("IOMediaIcon");
			break;
		}
	}
	return true;
}

void
dtv_media_icon_standard(IOService *disk)
{
	OSDictionary *matching = IOService::serviceMatching("IOMedia");

	/* The notifier is kept for the life of the disk, which is the system's: these drivers are never unloaded. The
	 * target is only compared, never followed. */
	if (matching == nullptr ||
	    IOService::addMatchingNotification(gIOPublishNotification, matching, dtv_media_published, disk) == nullptr) {
		IOLog("dtv media-icon: no notification of the media: their icons stay as IOStorageFamily names them\n");
	}
	if (matching != nullptr) {
		matching->release();
	}
}
