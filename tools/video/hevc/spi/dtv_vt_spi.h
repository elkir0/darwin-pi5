/*
 * dtv_vt_spi.h: what VideoToolbox asks of a video decoder that lives in the process, and the calls
 * it answers it with.  The SDK declares none of it.  Written from the layout the loaded frameworks
 * use, checked by tests/video/vt_spi_host.c, which registers a decoder of these structures on the
 * Mac and has VideoToolbox call it.
 *
 * An arm64e VideoToolbox authenticates these pointers with discriminators of its own, which the
 * structures below do not carry: they are good for an arm64 process of a Mac, and for every process
 * of the board, where the kernel turns the authentication into plain moves (ADR 0023).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef DTV_VT_SPI_H
#define DTV_VT_SPI_H

#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <stddef.h>

/* --- CoreMedia's objects ----------------------------------------------------------------------- */

typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef struct OpaqueCMBaseClass *CMBaseClassID;
typedef unsigned long CMBaseClassVersion;

enum { kCMBaseObject_ClassVersion_1 = 1 };

/* Every slot may be NULL but finalize, which VideoToolbox calls without a look. */
typedef struct {
	CMBaseClassVersion version;
	size_t derivedStorageSize;
	Boolean (*equal)(CMBaseObjectRef, CMBaseObjectRef);
	OSStatus (*invalidate)(CMBaseObjectRef);
	void (*finalize)(CMBaseObjectRef);
	CFStringRef (*copyDebugDescription)(CMBaseObjectRef);
	OSStatus (*copyProperty)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void *);
	OSStatus (*setProperty)(CMBaseObjectRef, CFStringRef, CFTypeRef);
	OSStatus (*notificationBarrier)(CMBaseObjectRef);
	const void *protocolTable;
} CMBaseClass;

typedef struct {
	const void *reserved;
	const CMBaseClass *baseClass;
} CMBaseVTable;

extern OSStatus CMDerivedObjectCreate(CFAllocatorRef allocator, const CMBaseVTable *vtable,
				      CMBaseClassID classID, CMBaseObjectRef *out);
extern void *CMBaseObjectGetDerivedStorage(CMBaseObjectRef object);

/* --- VideoToolbox's decoders ------------------------------------------------------------------- */

typedef struct OpaqueVTVideoDecoder *VTVideoDecoderRef;
typedef struct OpaqueVTVideoDecoderSession *VTVideoDecoderSession;
typedef struct OpaqueVTVideoDecoderFrame *VTVideoDecoderFrame;

typedef OSStatus (*VTVideoDecoderFunction_TBD)(void);

/* From version 2 on, VideoToolbox asks canAcceptFormatDescription before it makes a new session. */
enum { kVTVideoDecoder_ClassVersion_1 = 1, kVTVideoDecoder_ClassVersion_2 = 2 };

typedef struct {
	CMBaseClassVersion version;
	OSStatus (*startSession)(VTVideoDecoderRef, VTVideoDecoderSession, CMVideoFormatDescriptionRef);
	OSStatus (*decodeFrame)(VTVideoDecoderRef, VTVideoDecoderFrame, CMSampleBufferRef, VTDecodeFrameFlags,
				VTDecodeInfoFlags *);
	VTVideoDecoderFunction_TBD copySupportedPropertyDictionary;
	VTVideoDecoderFunction_TBD setProperties;
	VTVideoDecoderFunction_TBD copySerializableProperties;
	VTVideoDecoderFunction_TBD canAcceptFormatDescription;
	VTVideoDecoderFunction_TBD finishDelayedFrames;
	VTVideoDecoderFunction_TBD reserved[8]; /* read as NULL by a VideoToolbox that knows more of them */
} VTVideoDecoderClass;

typedef struct {
	CMBaseVTable base;
	const VTVideoDecoderClass *videoDecoderClass;
} VTVideoDecoderVTable;

extern CMBaseClassID VTVideoDecoderGetClassID(void);
extern CVPixelBufferPoolRef VTDecoderSessionGetPixelBufferPool(VTVideoDecoderSession session);
extern OSStatus VTDecoderSessionSetPixelBufferAttributes(VTVideoDecoderSession session, CFDictionaryRef attributes);
extern OSStatus VTDecoderSessionEmitDecodedFrame(VTVideoDecoderSession session, VTVideoDecoderFrame frame,
						 OSStatus status, VTDecodeInfoFlags info, CVImageBufferRef image);

_Static_assert(sizeof(CMBaseClassVersion) == 8 && offsetof(CMBaseClass, derivedStorageSize) == 8 &&
		   offsetof(CMBaseClass, invalidate) == 24 && offsetof(CMBaseClass, copyProperty) == 48,
	       "CoreMedia's base class");
_Static_assert(offsetof(VTVideoDecoderVTable, videoDecoderClass) == 16, "the decoder's class follows the base table");
_Static_assert(offsetof(VTVideoDecoderClass, startSession) == 8 && offsetof(VTVideoDecoderClass, decodeFrame) == 16 &&
		   offsetof(VTVideoDecoderClass, finishDelayedFrames) == 56, "the decoder's class");

#endif /* DTV_VT_SPI_H */
