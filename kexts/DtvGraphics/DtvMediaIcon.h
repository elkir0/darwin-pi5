/*
 * DtvMediaIcon.h — the picture of a disk of ours. SPDX-License-Identifier: MIT
 */
#ifndef DTV_MEDIA_ICON_H
#define DTV_MEDIA_ICON_H

class IOService;

/* Called once by a disk driver of this kext, before it registers: see DtvMediaIcon.cpp. */
void dtv_media_icon_standard(IOService *disk);

#endif /* DTV_MEDIA_ICON_H */
