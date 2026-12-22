/*
 * gldrawable.m — what an OpenGL context draws into when it is attached to a window.
 *
 * See gldrawable.h for the contract and docs/research/2026-12-21-gl-drawable.md for the
 * study behind it: who sends each method, in which order, and what the window server needs.
 * In one paragraph: AppleMetalOpenGLRenderer attaches a context to a surface of the window
 * server by (1) -newGLDrawable, (2) the bind callback of libGFXShared's table, which ends in
 * SLSBindSurface, (3) -setDrawableSurface:..., (4) -lookupIOSurfaceAtIndex: for each buffer
 * the mode names, wrapped with -newTextureWithDescriptor:iosurface:plane:. A flush swaps the
 * renderer's idea of front and back and calls the flush callback with the index of the
 * buffer to show, which is the index -lookupIOSurfaceAtIndex: was asked.
 *
 * The buffers' first row is the top of the picture: the renderer turns OpenGL's upwards y
 * itself, so a frame is copied as it is.
 *
 * SPDX-License-Identifier: MIT
 */

#import "gldrawable.h"

#import <CoreGraphics/CGError.h>
#import <CoreGraphics/CGGeometry.h>
#import <mach/mach_time.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <math.h>
#include <os/lock.h>
#include <ptrauth.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#define DTV_GL_BUFFERS 2u /* index 0 is the back buffer, 1 the front one */
#define DTV_GL_IMAGES 4u  /* copies of frames on their way through AppKit's image queue */
#define DTV_GL_GFXSHARED                                                                           \
	"/System/Library/Frameworks/OpenGL.framework/Versions/A/Libraries/libGFXShared.dylib"

/* The method names and types are IOGPUMetalGLDrawable's (macOS 27.0.1, read from the
 * Objective-C runtime): AppleMetalOpenGLRenderer calls them by name. */
@interface DtvMetalGLDrawable : NSObject
- (instancetype)initWithDevice:(id<MTLDevice>)device;
- (uint32_t)width;
- (uint32_t)height;
- (uint32_t)surfaceWidth;
- (uint32_t)surfaceHeight;
- (uint64_t)windowMode;
- (int)clearDrawable;
- (int)setDrawableSurface:(uint32_t)surface
		     mode:(uint64_t)mode
	   colorDepthMode:(uint32_t)colorDepthMode
		     face:(uint32_t)face
		    level:(uint32_t)level
		 volatile:(uint32_t)isVolatile
	      fixedSource:(uint32_t)fixedSource
	     scaleOptions:(uint32_t)scaleOptions
	      scaledWidth:(uint32_t)scaledWidth
	     scaledHeight:(uint32_t)scaledHeight;
- (int)setSwapInterval:(int)interval limit:(int)limit;
- (int)setSwapRectX:(uint32_t)x y:(uint32_t)y w:(uint32_t)w h:(uint32_t)h;
- (int)signalSharedEvent:(id)event value:(uint64_t)value operation:(uint32_t)operation;
/* Returns a reference the caller releases: the renderer sends CFRelease to it. */
- (IOSurfaceRef)lookupIOSurfaceAtIndex:(uint64_t)index CF_RETURNS_RETAINED;
@end

static void (*dtv_gl_log)(const char *line);

void
dtv_gl_set_log(void (*log)(const char *line))
{
	dtv_gl_log = log;
}

static void __attribute__((format(printf, 1, 2)))
dtv_gl_say(const char *fmt, ...)
{
	char line[320];
	va_list ap;

	if (dtv_gl_log == NULL) {
		return;
	}
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	dtv_gl_log(line);
}

/* ---- the window server's and CoreAnimation's functions, by name --------------------------
 *
 * None of them is linked: the plug-in is loaded by processes that never draw with OpenGL.
 * A process that attaches a context to a window has all of these libraries. */

typedef struct dtv_gl_queue dtv_gl_queue;   /* CAImageQueue */
typedef void (*dtv_gl_queue_callback)(uint32_t what, uint64_t buffer, void *info);

static struct {
	CGError (*surface_bounds)(uint32_t cid, uint32_t wid, uint32_t sid, CGRect *bounds);
	CGError (*surface_resolution)(uint32_t cid, uint32_t wid, uint32_t sid, double *scale,
				      CGSize *pixels);
	uint64_t (*queue_register)(dtv_gl_queue *, IOSurfaceRef, uint32_t flags);
	void (*queue_delete)(dtv_gl_queue *, uint64_t buffer);
	void (*queue_size)(dtv_gl_queue *, uint32_t width, uint32_t height);
	int (*queue_insert)(dtv_gl_queue *, uint32_t type, uint64_t buffer, uint32_t flags,
			    dtv_gl_queue_callback, void *info, double time);
	uint64_t (*queue_collect)(dtv_gl_queue *);
	uint64_t (*queue_consume)(dtv_gl_queue *, uint32_t, double from, double to);
} ws;

static BOOL
dtv_gl_find_functions(void)
{
	static dispatch_once_t once;
	static BOOL found;

	dispatch_once(&once, ^{
		*(void **)&ws.surface_bounds = dlsym(RTLD_DEFAULT, "SLSGetSurfaceBounds");
		*(void **)&ws.surface_resolution = dlsym(RTLD_DEFAULT, "SLSGetSurfaceResolution");
		*(void **)&ws.queue_register =
		    dlsym(RTLD_DEFAULT, "CAImageQueueRegisterIOSurfaceBuffer");
		*(void **)&ws.queue_delete = dlsym(RTLD_DEFAULT, "CAImageQueueDeleteBuffer");
		*(void **)&ws.queue_size = dlsym(RTLD_DEFAULT, "CAImageQueueSetSize");
		*(void **)&ws.queue_insert = dlsym(RTLD_DEFAULT, "CAImageQueueInsertImage");
		*(void **)&ws.queue_collect = dlsym(RTLD_DEFAULT, "CAImageQueueCollect");
		*(void **)&ws.queue_consume =
		    dlsym(RTLD_DEFAULT, "CAImageQueueConsumeUnconsumedInRange");
		found = ws.surface_bounds != NULL;
	});
	return found;
}

static BOOL
dtv_gl_queue_usable(void)
{
	return ws.queue_register != NULL && ws.queue_delete != NULL && ws.queue_size != NULL &&
	       ws.queue_insert != NULL && ws.queue_collect != NULL && ws.queue_consume != NULL;
}

/* ---- the surfaces of this process that a context is attached to -------------------------- */

struct dtv_gl_entry {
	struct dtv_gl_entry *next;
	uint32_t sid, cid, wid;
	BOOL ours;        /* the bind failed: the frames are shown from here */
	uintptr_t owner;  /* the drawable that takes this entry away in its -dealloc */
	id drawable;      /* the same one, as a weak reference of the Objective-C runtime */
};

static struct dtv_gl_entry *entries;
static os_unfair_lock entries_lock = OS_UNFAIR_LOCK_INIT;

/* called with entries_lock held */
static struct dtv_gl_entry *
dtv_gl_entry_of(uint32_t sid, BOOL make)
{
	struct dtv_gl_entry *e;

	for (e = entries; e != NULL; e = e->next) {
		if (e->sid == sid) {
			return e;
		}
	}
	if (make && (e = calloc(1, sizeof(*e))) != NULL) {
		e->sid = sid;
		e->next = entries;
		entries = e;
	}
	return e;
}

/* what is known of a surface, copied out of the list */
static BOOL
dtv_gl_look(uint32_t sid, uint32_t *cid, uint32_t *wid, BOOL *ours)
{
	struct dtv_gl_entry *e;
	BOOL found = NO;

	os_unfair_lock_lock(&entries_lock);
	e = dtv_gl_entry_of(sid, NO);
	if (e != NULL && e->wid != 0) {
		*cid = e->cid;
		*wid = e->wid;
		*ours = e->ours;
		found = YES;
	}
	os_unfair_lock_unlock(&entries_lock);
	return found;
}

/* the surface's drawable, retained and autoreleased, or nil */
static DtvMetalGLDrawable *
dtv_gl_drawable_of(uint32_t sid)
{
	DtvMetalGLDrawable *drawable = nil;
	struct dtv_gl_entry *e;

	os_unfair_lock_lock(&entries_lock);
	e = dtv_gl_entry_of(sid, NO);
	if (e != NULL) {
		drawable = objc_loadWeak(&e->drawable);
	}
	os_unfair_lock_unlock(&entries_lock);
	return drawable;
}

/* AppKit's off-screen surface with this number (a layer-backed NSOpenGLView's), or nil. */
static id
dtv_gl_appkit_surface(uint32_t sid)
{
	Class c = objc_getClass("NSCGLSurface");
	SEL with_id = sel_registerName("surfaceWithID:");

	if (c == Nil || class_getClassMethod(c, with_id) == NULL) {
		return nil;
	}
	return ((id (*)(id, SEL, NSUInteger))objc_msgSend)(c, with_id, sid);
}

/* A variable of that surface, found by name and refused unless its type is the one read. */
static void *
dtv_gl_appkit_variable(id surface, const char *name, const char *type)
{
	Ivar v = class_getInstanceVariable(object_getClass(surface), name);
	const char *is = v != NULL ? ivar_getTypeEncoding(v) : NULL;

	if (is == NULL || strncmp(is, type, strlen(type)) != 0) {
		return NULL;
	}
	return (uint8_t *)surface + ivar_getOffset(v);
}

/* The surface's size in pixels, as the window server has it. */
static BOOL
dtv_gl_surface_size(uint32_t cid, uint32_t wid, uint32_t sid, uint32_t *width, uint32_t *height)
{
	CGRect bounds = { { 0, 0 }, { 0, 0 } };
	CGSize pixels = { 0, 0 };
	double scale = 1.0;

	if (wid == 0 || !dtv_gl_find_functions() || ws.surface_bounds(cid, wid, sid, &bounds) != 0) {
		return NO;
	}
	if (ws.surface_resolution == NULL ||
	    ws.surface_resolution(cid, wid, sid, &scale, &pixels) != 0 || !(scale > 0.0)) {
		scale = 1.0;
	}
	if (!(bounds.size.width >= 0.0 && bounds.size.width * scale <= 16384.0) ||
	    !(bounds.size.height >= 0.0 && bounds.size.height * scale <= 16384.0)) {
		return NO;
	}
	/* a view that has no size yet still gets a buffer: a texture of no pixels does not exist */
	*width = (uint32_t)fmax(1.0, ceil(bounds.size.width * scale));
	*height = (uint32_t)fmax(1.0, ceil(bounds.size.height * scale));
	return YES;
}

static IOSurfaceRef CF_RETURNS_RETAINED
dtv_gl_make_surface(uint32_t width, uint32_t height, NSString *name)
{
	size_t row = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, (size_t)width * 4u);
	size_t size = IOSurfaceAlignProperty(kIOSurfaceAllocSize, row * height);
	NSDictionary *how = @{
		(id)kIOSurfaceWidth : @(width),
		(id)kIOSurfaceHeight : @(height),
		(id)kIOSurfaceBytesPerElement : @4,
		(id)kIOSurfaceBytesPerRow : @(row),
		(id)kIOSurfaceAllocSize : @(size),
		(id)kIOSurfacePixelFormat : @((uint32_t)'BGRA'),
		(id)kIOSurfaceName : name,
	};

	return IOSurfaceCreate((CFDictionaryRef)how);
}

static id<MTLTexture>
dtv_gl_wrap(id<MTLDevice> device, IOSurfaceRef surface, MTLTextureUsage usage)
{
	MTLTextureDescriptor *d =
	    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
							       width:IOSurfaceGetWidth(surface)
							      height:IOSurfaceGetHeight(surface)
							   mipmapped:NO];

	d.usage = usage;
	return [device newTextureWithDescriptor:d iosurface:surface plane:0];
}

/* ---- one copy of a frame, on its way through the image queue ------------------------------ */

@interface DtvMetalGLImage : NSObject {
@public
	IOSurfaceRef surface;
	id<MTLTexture> texture;
	dtv_gl_queue *queue;  /* retained */
	uint64_t buffer;      /* its number in the queue, 0 once it is taken out */
	BOOL queued;          /* in the queue, or on the screen */
	BOOL retired;         /* taken out of the queue as soon as it is neither */
}
@end

static os_unfair_lock images_lock = OS_UNFAIR_LOCK_INIT;

@implementation DtvMetalGLImage
- (void)dealloc
{
	[texture release];
	if (surface != NULL) {
		CFRelease(surface);
	}
	if (queue != NULL) {
		CFRelease(queue);
	}
	[super dealloc];
}
@end

/* Changes the image's state and takes it out of the queue when nothing needs it there any more: a
 * buffer that is still on the screen must stay registered. */
static void
dtv_gl_image_set(DtvMetalGLImage *image, BOOL queued, BOOL retire)
{
	uint64_t gone = 0;

	os_unfair_lock_lock(&images_lock);
	image->queued = queued;
	if (retire) {
		image->retired = YES;
	}
	if (image->retired && !image->queued) {
		gone = image->buffer;
		image->buffer = 0;
	}
	os_unfair_lock_unlock(&images_lock);
	if (gone != 0) {
		ws.queue_delete(image->queue, gone);
	}
}

static BOOL
dtv_gl_image_queued(DtvMetalGLImage *image)
{
	BOOL queued;

	os_unfair_lock_lock(&images_lock);
	queued = image->queued;
	os_unfair_lock_unlock(&images_lock);
	return queued;
}

/* The queue has done with an image (it was replaced on the screen, or never shown). */
static void
dtv_gl_image_done(uint32_t what, uint64_t buffer, void *info)
{
	DtvMetalGLImage *image = info;

	(void)what;
	(void)buffer;
	dtv_gl_image_set(image, NO, NO);
	[image release];
}

/* ---- the drawable ------------------------------------------------------------------------- */

@interface DtvMetalGLDrawable () {
	id<MTLDevice> _device;
	uint32_t _sid;
	uint64_t _mode;                         /* 0 while no surface is set */
	uint32_t _width, _height;               /* of the buffers */
	uint32_t _surfaceWidth, _surfaceHeight; /* the same, as IOGPU's drawable answers */
	uint32_t _swapRect[4];
	int _interval;
	uint64_t _shownAt;
	IOSurfaceRef _buffers[DTV_GL_BUFFERS];
	id<MTLTexture> _bufferTextures[DTV_GL_BUFFERS];

	/* showing the frames ourselves, when the kernel does not */
	id<MTLCommandQueue> _copies;
	dtv_gl_queue *_queue;                   /* retained: AppKit's, of one surface */
	DtvMetalGLImage *_images[DTV_GL_IMAGES];
}
- (int)dtvShow:(uint32_t)index;
@end

@implementation DtvMetalGLDrawable

- (instancetype)initWithDevice:(id<MTLDevice>)device
{
	self = [super init];
	if (self != nil) {
		_device = [device retain];
		_interval = 1;
	}
	return self;
}

- (void)dtvDropImage:(unsigned)i
{
	DtvMetalGLImage *image = _images[i];

	if (image != nil) {
		_images[i] = nil;
		dtv_gl_image_set(image, dtv_gl_image_queued(image), YES);
		[image release];
	}
}

/* called with self locked */
- (void)dtvDropImages
{
	for (unsigned i = 0; i < DTV_GL_IMAGES; i++) {
		[self dtvDropImage:i];
	}
}

/* called with self locked */
- (void)dtvDropBuffers
{
	for (unsigned i = 0; i < DTV_GL_BUFFERS; i++) {
		[_bufferTextures[i] release];
		_bufferTextures[i] = nil;
		if (_buffers[i] != NULL) {
			CFRelease(_buffers[i]);
			_buffers[i] = NULL;
		}
	}
}

- (void)dealloc
{
	struct dtv_gl_entry **at = &entries;

	os_unfair_lock_lock(&entries_lock);
	while (*at != NULL) {
		struct dtv_gl_entry *e = *at;

		if (e->owner != (uintptr_t)self) {
			at = &e->next;
			continue;
		}
		*at = e->next;
		objc_storeWeak(&e->drawable, nil);
		free(e);
	}
	os_unfair_lock_unlock(&entries_lock);
	[self dtvDropImages];
	[self dtvDropBuffers];
	if (_queue != NULL) {
		CFRelease(_queue);
	}
	[_copies release];
	[_device release];
	[super dealloc];
}

- (uint32_t)width
{
	return _width;
}

- (uint32_t)height
{
	return _height;
}

- (uint32_t)surfaceWidth
{
	return _surfaceWidth;
}

- (uint32_t)surfaceHeight
{
	return _surfaceHeight;
}

/* 0x24 is what IOGPU's drawable answers once set (the colour nibble, and a bit of the bind's mode
 * 0x4c24 whose meaning was not read). */
- (uint64_t)windowMode
{
	return _mode != 0 ? 0x20u | DTV_GL_COLOR_BGRA8 : 0;
}

- (int)clearDrawable
{
	@synchronized(self) {
		_mode = 0;
		_width = _height = _surfaceWidth = _surfaceHeight = 0;
		[self dtvDropBuffers];
	}
	return 0;
}

- (int)setDrawableSurface:(uint32_t)surface
		     mode:(uint64_t)mode
	   colorDepthMode:(uint32_t)colorDepthMode
		     face:(uint32_t)face
		    level:(uint32_t)level
		 volatile:(uint32_t)isVolatile
	      fixedSource:(uint32_t)fixedSource
	     scaleOptions:(uint32_t)scaleOptions
	      scaledWidth:(uint32_t)scaledWidth
	     scaledHeight:(uint32_t)scaledHeight
{
	uint32_t cid = 0, wid = 0, width = 0, height = 0;
	struct dtv_gl_entry *e;
	BOOL ours = NO;

	(void)face;
	(void)level;
	(void)isVolatile;
	(void)scaleOptions;
	if (surface == 0) {
		return DTV_GL_REFUSED;
	}
	if (!dtv_gl_look(surface, &cid, &wid, &ours)) {
		/* the bind was not seen (no hooks): AppKit's surface knows its own window */
		id appkit = dtv_gl_appkit_surface(surface);
		uint32_t *c, *w;

		if (appkit != nil &&
		    (c = dtv_gl_appkit_variable(appkit, "_connectionID", "I")) != NULL &&
		    (w = dtv_gl_appkit_variable(appkit, "_windowID", "I")) != NULL) {
			cid = *c;
			wid = *w;
		}
	}
	if (fixedSource != 0 && scaledWidth != 0 && scaledHeight != 0) {
		/* kCGLCPSurfaceBackingSize: the size the program chose, scaled where it is shown */
		width = scaledWidth;
		height = scaledHeight;
	} else if (!dtv_gl_surface_size(cid, wid, surface, &width, &height)) {
		dtv_gl_say("OpenGL surface %u: its size is not known (connection %u, window %u)\n",
			   surface, cid, wid);
		return DTV_GL_REFUSED;
	}
	os_unfair_lock_lock(&entries_lock);
	e = dtv_gl_entry_of(surface, YES);
	if (e != NULL && e->owner != (uintptr_t)self) {
		e->owner = (uintptr_t)self;
		objc_storeWeak(&e->drawable, self);
	}
	os_unfair_lock_unlock(&entries_lock);
	@synchronized(self) {
		if (width != _width || height != _height || surface != _sid) {
			[self dtvDropBuffers];
		}
		_sid = surface;
		_mode = mode;
		_width = _surfaceWidth = width;
		_height = _surfaceHeight = height;
	}
	/* refused, the renderer asks -getSurfaceMode:... for the depth to use and tries once more */
	if ((colorDepthMode & 0xfu) != DTV_GL_COLOR_BGRA8) {
		dtv_gl_say("OpenGL surface %u: colour depth mode %u asked, BGRA8 offered\n", surface,
			   colorDepthMode);
		return DTV_GL_REFUSED;
	}
	return 0;
}

- (int)setSwapInterval:(int)interval limit:(int)limit
{
	(void)limit;
	_interval = interval < 0 ? 0 : interval;
	return 0;
}

- (int)setSwapRectX:(uint32_t)x y:(uint32_t)y w:(uint32_t)w h:(uint32_t)h
{
	_swapRect[0] = x;
	_swapRect[1] = y;
	_swapRect[2] = w;
	_swapRect[3] = h;
	return 0;
}

/* Never seen called on the Mac. The kernel would signal the event when the surface has done what
 * `operation` names; here a flush has done its work when it returns, so there is nothing to wait
 * for and the value is set at once: a waiter must not wait for ever. */
- (int)signalSharedEvent:(id)event value:(uint64_t)value operation:(uint32_t)operation
{
	(void)operation;
	if ([event respondsToSelector:@selector(setSignaledValue:)] &&
	    [(id<MTLSharedEvent>)event signaledValue] < value) {
		[(id<MTLSharedEvent>)event setSignaledValue:value];
	}
	return 0;
}

- (IOSurfaceRef)lookupIOSurfaceAtIndex:(uint64_t)index
{
	IOSurfaceRef surface = NULL;

	@synchronized(self) {
		if (index < DTV_GL_BUFFERS && _width != 0 && _height != 0 &&
		    (_mode & (index == 0 ? DTV_GL_MODE_BACK : DTV_GL_MODE_FRONT)) != 0) {
			if (_buffers[index] == NULL) {
				_buffers[index] = dtv_gl_make_surface(_width, _height,
				    [NSString stringWithFormat:@"DtvMetal GL surface %u buffer %llu",
							       _sid, index]);
			}
			surface = _buffers[index];
			if (surface != NULL) {
				CFRetain(surface);
			}
		}
	}
	return surface;
}

/* ---- showing a frame without the kernel --------------------------------------------------- */

/* The buffer's pixels into another surface of the same size: on the GPU, after the renderer's own
 * work (it is committed when a flush gets here, and this device runs what is committed in order),
 * waited for; by the processor when that cannot be. Called with self locked. */
- (BOOL)dtvCopy:(uint32_t)index to:(IOSurfaceRef)to texture:(id<MTLTexture>)texture
{
	IOSurfaceRef from = _buffers[index];
	id<MTLCommandBuffer> commands;
	id<MTLBlitCommandEncoder> blit;
	size_t rows, bytes;

	if (_copies == nil) {
		_copies = [_device newCommandQueue];
	}
	if (_bufferTextures[index] == nil) {
		_bufferTextures[index] = dtv_gl_wrap(_device, from, MTLTextureUsageShaderRead);
	}
	commands = _bufferTextures[index] != nil && texture != nil ? [_copies commandBuffer] : nil;
	blit = [commands blitCommandEncoder];
	if (blit != nil) {
		[blit copyFromTexture:_bufferTextures[index]
			  sourceSlice:0
			  sourceLevel:0
			 sourceOrigin:MTLOriginMake(0, 0, 0)
			   sourceSize:MTLSizeMake(_width, _height, 1)
			    toTexture:texture
		     destinationSlice:0
		     destinationLevel:0
		    destinationOrigin:MTLOriginMake(0, 0, 0)];
		[blit endEncoding];
		[commands commit];
		[commands waitUntilCompleted];
		if ([commands status] != MTLCommandBufferStatusError) {
			return YES;
		}
	}
	if (blit == nil && (commands = [_copies commandBuffer]) != nil) {
		[commands commit];   /* nothing of its own: it ends after the renderer's work */
		[commands waitUntilCompleted];
	}
	if (IOSurfaceLock(from, kIOSurfaceLockReadOnly, NULL) != 0) {
		return NO;
	}
	if (IOSurfaceLock(to, 0, NULL) != 0) {
		IOSurfaceUnlock(from, kIOSurfaceLockReadOnly, NULL);
		return NO;
	}
	rows = MIN(IOSurfaceGetHeight(from), IOSurfaceGetHeight(to));
	bytes = MIN(IOSurfaceGetBytesPerRow(from), IOSurfaceGetBytesPerRow(to));
	for (size_t y = 0; y < rows; y++) {
		memcpy((uint8_t *)IOSurfaceGetBaseAddress(to) + y * IOSurfaceGetBytesPerRow(to),
		       (uint8_t *)IOSurfaceGetBaseAddress(from) + y * IOSurfaceGetBytesPerRow(from),
		       bytes);
	}
	IOSurfaceUnlock(to, 0, NULL);
	IOSurfaceUnlock(from, kIOSurfaceLockReadOnly, NULL);
	return YES;
}

/* An image nobody is looking at, of the buffers' size, registered with the queue; or nil. */
- (DtvMetalGLImage *)dtvFreeImage
{
	for (unsigned i = 0; i < DTV_GL_IMAGES; i++) {
		DtvMetalGLImage *image = _images[i];

		if (image != nil && (IOSurfaceGetWidth(image->surface) != _width ||
				     IOSurfaceGetHeight(image->surface) != _height)) {
			[self dtvDropImage:i];
			image = nil;
		}
		if (image == nil) {
			image = [[DtvMetalGLImage alloc] init];
			image->surface = dtv_gl_make_surface(_width, _height,
			    [NSString stringWithFormat:@"DtvMetal GL surface %u frame %u", _sid, i]);
			if (image->surface != NULL) {
				image->texture = dtv_gl_wrap(_device, image->surface,
				    MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
				image->queue = (dtv_gl_queue *)CFRetain(_queue);
				image->buffer = ws.queue_register(_queue, image->surface, 0);
			}
			if (image->buffer == 0) {
				[image release];
				return nil;
			}
			_images[i] = image;
			return image;
		}
		if (!dtv_gl_image_queued(image) && !IOSurfaceIsInUse(image->surface)) {
			return image;
		}
	}
	return nil;
}

/* Into the image queue of AppKit's off-screen surface: what -[NSCGLSurface flushRect:] does with
 * the picture it gets back from the kernel's surface. It runs right after this and, for a surface
 * the window server does not have as an accelerated one, adds nothing. */
- (BOOL)dtvQueue:(uint32_t)index surface:(id)appkit
{
	dtv_gl_queue **queue = dtv_gl_appkit_variable(appkit, "_imageQueue", "^{_CAImageQueue");
	os_unfair_lock *lock = dtv_gl_appkit_variable(appkit, "_lock", "{os_unfair_lock_s");
	SEL opaque = sel_registerName("isOpaque");
	DtvMetalGLImage *image;
	BOOL shown = NO;

	if (queue == NULL || *queue == NULL || lock == NULL || !dtv_gl_queue_usable()) {
		return NO;
	}
	if (*queue != _queue) {
		[self dtvDropImages];
		if (_queue != NULL) {
			CFRelease(_queue);
		}
		_queue = (dtv_gl_queue *)CFRetain(*queue);
	}
	os_unfair_lock_lock(lock);
	if (ws.queue_collect(_queue) == 0) {
		(void)ws.queue_consume(_queue, 1, -INFINITY, INFINITY);
		(void)ws.queue_collect(_queue);
	}
	image = [self dtvFreeImage];
	os_unfair_lock_unlock(lock);
	if (image == nil) {
		return YES;   /* every image still waits for the screen: this frame is left out */
	}
	if ([self dtvCopy:index to:image->surface texture:image->texture]) {
		uint32_t flags = 2u;   /* as AppKit outside a synchronized transaction */

		if ([appkit respondsToSelector:opaque] &&
		    ((BOOL (*)(id, SEL))objc_msgSend)(appkit, opaque)) {
			flags |= 1u;
		}
		os_unfair_lock_lock(lock);
		ws.queue_size(_queue, _width, _height);
		dtv_gl_image_set(image, YES, NO);
		shown = ws.queue_insert(_queue, 3u, image->buffer, flags, dtv_gl_image_done,
					[image retain], 0.0) != 0;
		os_unfair_lock_unlock(lock);
		if (!shown) {
			dtv_gl_image_set(image, NO, NO);
			[image release];
		}
	}
	return shown;
}

/* A frame every `interval` refreshes at most, of a 60 Hz screen (assumed): the kernel's swap would
 * hold a program that flushes in a loop, and nothing else does here. */
- (void)dtvPace
{
	static mach_timebase_info_data_t tb;
	uint64_t frame, now = mach_absolute_time();

	if (_interval == 0) {
		return;
	}
	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	frame = 16666667ull * (uint64_t)MIN(_interval, 60) * tb.denom / tb.numer;
	if (_shownAt != 0 && now < _shownAt + frame) {
		mach_wait_until(_shownAt + frame);
		now = _shownAt + frame;
	}
	_shownAt = now;
}

- (int)dtvShow:(uint32_t)index
{
	static _Atomic int said[2];
	id appkit = dtv_gl_appkit_surface(_sid);
	BOOL shown = NO;

	@autoreleasepool {
		@synchronized(self) {
			if (index < DTV_GL_BUFFERS && _buffers[index] != NULL && appkit != nil) {
				shown = [self dtvQueue:index surface:appkit];
			}
		}
		[self dtvPace];
		if (atomic_exchange(&said[shown ? 1 : 0], 1) == 0) {
			dtv_gl_say("OpenGL surface %u (%ux%u): buffer %u %s AppKit's image queue\n", _sid,
				   _width, _height, index, shown ? "shown through" : "NOT shown through");
		}
	}
	return shown ? 0 : (int)kCGErrorFailure;
}

@end

/* ---- in front of libGFXShared's callbacks -------------------------------------------------- */

typedef int (*dtv_gl_bind_fn)(uint32_t cid, uint32_t wid, uint32_t *sid, uint32_t mode,
			      uint32_t display);
typedef int (*dtv_gl_flush_fn)(uint32_t cid, uint32_t wid, uint32_t sid, const void *rects,
			       uint64_t count, uint32_t options, uint32_t index);

static dtv_gl_bind_fn apple_bind;
static dtv_gl_flush_fn apple_flush;

static int
dtv_gl_bind(uint32_t cid, uint32_t wid, uint32_t *sid, uint32_t mode, uint32_t display)
{
	uint32_t width, height;
	int error = apple_bind(cid, wid, sid, mode, display);
	struct dtv_gl_entry *e;
	BOOL ours = NO;

	if (error != 0) {
		static _Atomic int said;

		/* Only a surface of AppKit's (a layer-backed view) can be shown from here. One that a
		 * program put in a window itself (CGLSetSurface) stays refused, and so does a surface
		 * that is not there. Do not bind it to a CoreAnimation context instead: WindowServer
		 * crashed on such a surface (docs/research/2026-12-21-gl-drawable.md). */
		if (dtv_gl_appkit_surface(*sid) == nil ||
		    !dtv_gl_surface_size(cid, wid, *sid, &width, &height)) {
			return error;
		}
		ours = YES;
		if (atomic_fetch_add(&said, 1) == 0) {
			dtv_gl_say("OpenGL surface %u: the accelerator has no surface client (bind: %d); "
				   "its frames are shown without the kernel\n", *sid, error);
		}
	}
	os_unfair_lock_lock(&entries_lock);
	e = dtv_gl_entry_of(*sid, YES);
	if (e != NULL) {
		e->cid = cid;
		e->wid = wid;
		e->ours = ours;
	}
	os_unfair_lock_unlock(&entries_lock);
	return e != NULL ? 0 : error;
}

static int
dtv_gl_flush(uint32_t cid, uint32_t wid, uint32_t sid, const void *rects, uint64_t count,
	     uint32_t options, uint32_t index)
{
	uint32_t c, w;
	BOOL ours = NO;
	DtvMetalGLDrawable *drawable;

	@autoreleasepool {
		if (dtv_gl_look(sid, &c, &w, &ours) && ours &&
		    (drawable = dtv_gl_drawable_of(sid)) != nil) {
			return [drawable dtvShow:index];
		}
	}
	return apple_flush(cid, wid, sid, rects, count, options, index);
}

/* The place `adrp xN, page; str xR, [xN, #offset]` writes register `reg` to, in the first
 * instructions of `code`; NULL when they are not there. */
static void **
dtv_gl_stored_at(const uint32_t *code, unsigned reg)
{
	for (unsigned i = 0; i < 80; i++) {
		uint32_t page = code[i], store = code[i + 1];
		int64_t imm;

		if ((page & 0x9f000000u) != 0x90000000u || (store & 0xffc00000u) != 0xf9000000u ||
		    (store & 0x1fu) != reg || ((store >> 5) & 0x1fu) != (page & 0x1fu)) {
			continue;
		}
		imm = (int64_t)((((uint64_t)(page >> 5) & 0x7ffffu) << 2 | ((page >> 29) & 3u)) << 43) >> 31;
		return (void **)(((uintptr_t)(code + i) & ~(uintptr_t)0xfff) + (uintptr_t)imm +
				 (((store >> 10) & 0xfffu) << 3));
	}
	return NULL;
}

/* whether a callback is one of OpenGL's own functions */
static BOOL
dtv_gl_callback_known(void *function)
{
	Dl_info info;

	return function != NULL &&
	       dladdr(ptrauth_strip(function, ptrauth_key_function_pointer), &info) != 0 &&
	       info.dli_fname != NULL && strstr(info.dli_fname, "/OpenGL.framework/") != NULL;
}

id
dtv_gl_new_drawable(id<MTLDevice> device)
{
	return [[DtvMetalGLDrawable alloc] initWithDevice:device];
}

BOOL
dtv_gl_install_hooks(char *why, size_t why_size)
{
	static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
	void *library = dlopen(DTV_GL_GFXSHARED, RTLD_LAZY | RTLD_NOLOAD);
	void **flush_at = NULL, **bind_at = NULL;
	const uint32_t *code;
	void *initialize;
	BOOL done = NO;

	os_unfair_lock_lock(&lock);
	if (apple_bind != NULL) {
		done = YES;
	} else if (library == NULL) {
		snprintf(why, why_size, "libGFXShared is not loaded");
	} else if ((initialize = dlsym(library, "gfxInitializeLibrary")) == NULL) {
		snprintf(why, why_size, "libGFXShared has no gfxInitializeLibrary");
	} else {
		/* gfxInitializeLibrary(..., flush, bind, ...) keeps its fourth and fifth arguments */
		code = (const uint32_t *)ptrauth_strip(initialize, ptrauth_key_function_pointer);
		flush_at = dtv_gl_stored_at(code, 3);
		bind_at = dtv_gl_stored_at(code, 4);
		if (flush_at == NULL || bind_at != flush_at + 1) {
			snprintf(why, why_size, "gfxInitializeLibrary does not keep its callbacks where "
						"they were read (%p, %p)", (void *)flush_at, (void *)bind_at);
		} else if (!dtv_gl_callback_known(*flush_at) || !dtv_gl_callback_known(*bind_at)) {
			snprintf(why, why_size, "libGFXShared's callbacks are not OpenGL's (%p, %p)",
				 *flush_at, *bind_at);
		} else {
			(void)dtv_gl_find_functions();
			apple_flush = *(dtv_gl_flush_fn *)flush_at;
			apple_bind = *(dtv_gl_bind_fn *)bind_at;
			*(dtv_gl_flush_fn *)flush_at = dtv_gl_flush;
			*(dtv_gl_bind_fn *)bind_at = dtv_gl_bind;
			done = YES;
		}
	}
	os_unfair_lock_unlock(&lock);
	if (library != NULL) {
		dlclose(library);
	}
	return done;
}

/* ---- the device's two questions about a surface -------------------------------------------- */

int
dtv_gl_surface_mode(uint32_t surface, uint64_t *mode, uint32_t *width, uint32_t *height)
{
	DtvMetalGLDrawable *drawable = dtv_gl_drawable_of(surface);
	uint32_t cid, wid, w, h;
	BOOL ours;

	if (drawable == nil || !dtv_gl_look(surface, &cid, &wid, &ours) ||
	    !dtv_gl_surface_size(cid, wid, surface, &w, &h)) {
		return DTV_GL_REFUSED;
	}
	*mode = 0x20u | DTV_GL_COLOR_BGRA8;
	*width = w;
	*height = h;
	return 0;
}

id<MTLTexture>
dtv_gl_new_texture(id<MTLDevice> device, uint32_t surface, uint64_t buffer)
{
	IOSurfaceRef pixels = [dtv_gl_drawable_of(surface) lookupIOSurfaceAtIndex:buffer];
	id<MTLTexture> texture;

	if (pixels == NULL) {
		return nil;
	}
	texture = dtv_gl_wrap(device, pixels, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
	CFRelease(pixels);
	return texture;
}
