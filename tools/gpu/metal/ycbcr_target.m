/*
 * ycbcr_target.m: the two planes of a Y'CbCr surface as one render target (ycbcr_target.h).
 *
 * It uses Metal as a program does, but for the two protocols the driver answers, so that nothing
 * here knows how a draw is recorded or a surface written back.
 *
 * SPDX-License-Identifier: MIT
 */

#import "ycbcr_target.h"
#include <math.h>
#include <objc/runtime.h>
#include <string.h>
#include <time.h>

#include "rw_ycbcr_chroma_air.h"
#include "rw_ycbcr_load_air.h"
#include "rw_ycbcr_luma_air.h"

/* seconds a picture is kept after its last use: 16 MB for a screen of 1920 by 1080 */
#define KEPT 3.0

/* After Project Malum 0928d99, MIT. */
static const struct dtv_ycbcr_format formats[] = {
    {500, '420v', '420f', 2, 2, false}, {502, '422v', '422f', 2, 1, false},
    {503, '444v', '444f', 1, 1, false}, {505, 'x420', 'xf20', 2, 2, true},
    {506, 'x422', 'xf22', 2, 1, true},	{507, 'x444', 'xf44', 1, 1, true},
};

const struct dtv_ycbcr_format *dtv_ycbcr_format(unsigned pixel_format)
{
	for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
		if (formats[i].pixel_format == pixel_format) {
			return &formats[i];
		}
	}
	return NULL;
}

void dtv_ycbcr_numbers(struct ycbcr_numbers *n, const struct dtv_ycbcr_format *f,
		       uint32_t surface_format, const char *matrix, unsigned width, unsigned height)
{
	const bool full = surface_format == f->full;
	const float unit = f->ten ? 4 : 1, most = f->ten ? 1023 : 255;
	const float low = full ? 0 : 16 * unit, range = full ? most : 219 * unit;
	const float middle = 128 * unit, spread = full ? most : 224 * unit;
	/* BT.601, for a surface that names no matrix too, or one nobody knows (an M4 does so) */
	float kr = 0.299f, kb = 0.114f;

	if (matrix != NULL &&
	    (strcmp(matrix, "ITU_R_709_2") == 0 || strcmp(matrix, "SMPTE_240M_1995") == 0)) {
		kr = 0.2126f;
		kb = 0.0722f;
	} else if (matrix != NULL && strcmp(matrix, "ITU_R_2020") == 0) {
		kr = 0.2627f;
		kb = 0.0593f;
	}
	const float kg = 1 - kr - kb;
	/* Cb is (blue - luma) of -(1 - kb) to 1 - kb, spread over the codes, and Cr the same of red
	 */
	const float b = spread / (2 * (1 - kb)), r = spread / (2 * (1 - kr));

	n->luma = (ycbcr_float4){kr * range, kg * range, kb * range, low};
	n->cb = (ycbcr_float4){-kr * b, -kg * b, (1 - kb) * b, middle};
	n->cr = (ycbcr_float4){(1 - kr) * r, -kg * r, -kb * r, middle};
	n->red = (ycbcr_float4){1 / range, 0, 1 / r, -low / range - middle / r};
	n->green = (ycbcr_float4){1 / range, -kb / (kg * b), -kr / (kg * r),
				  -low / range + middle * (kb / (kg * b) + kr / (kg * r))};
	n->blue = (ycbcr_float4){1 / range, 1 / b, 0, -low / range - middle / b};
	n->scale = (ycbcr_float4){f->ten ? 65535.0f / 64 : 255, 0.75f, 0, 0};
	n->size = (ycbcr_uint4){width, height, f->across, f->down};
}

/* ---- the shaders ----------------------------------------------------------------------------- */

enum shader { LOAD, LUMA, CHROMA };

/* The pipeline of one of the three shaders into a pixel format, made once for each device. */
static id<MTLRenderPipelineState> pipeline(id<MTLDevice> device, enum shader which, unsigned format)
{
	static const struct {
		const void *air;
		const unsigned int *length;
		const char *entry;
	} made_of[] = {
	    [LOAD] = {rw_ycbcr_load_air, &rw_ycbcr_load_air_len, "rw_ycbcr_load_fragment"},
	    [LUMA] = {rw_ycbcr_luma_air, &rw_ycbcr_luma_air_len, "rw_ycbcr_luma_fragment"},
	    [CHROMA] = {rw_ycbcr_chroma_air, &rw_ycbcr_chroma_air_len, "rw_ycbcr_chroma_fragment"},
	};
	static char key;
	NSNumber *name = @(which << 16 | format);

	@synchronized([DtvYCbCrTarget class]) {
		NSMutableDictionary *kept = objc_getAssociatedObject(device, &key);
		id state = kept[name];

		if (state == nil) {
			state = [(id<DtvYCbCrDevice>)device dtvOwnPipeline:made_of[which].air
								    length:*made_of[which].length
								     entry:made_of[which].entry
								    format:format];
			if (state == nil) {
				return nil;
			}
			if (kept == nil) {
				kept = [NSMutableDictionary dictionary];
				objc_setAssociatedObject(device, &key, kept,
							 OBJC_ASSOCIATION_RETAIN);
			}
			kept[name] = state;
			[state release];
		}
		return state;
	}
}

/* ---- the target ------------------------------------------------------------------------------ */

static double now(void)
{
	return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
}

static bool inside(MTLScissorRect a, MTLScissorRect b)
{
	return a.x >= b.x && a.y >= b.y && a.x + a.width <= b.x + b.width &&
	       a.y + a.height <= b.y + b.height;
}

/* The picture, apart from its target: what looks later whether it is still used keeps this, and not
 * the surface. */
@interface DtvYCbCrPicture : NSObject {
      @public /* all of it under @synchronized (self) */
	id<MTLTexture> texture;
	double used;
	BOOL waiting; /* such a look is to come */
	/* The texture holds the surface as the command buffer of this number leaves it, in this
	 * box, after so many of its works: the next pass of the buffer need not load it. */
	uint64_t heldBy;
	MTLScissorRect held;
	NSUInteger heldAfter;
	BOOL drawn; /* and not as it would be loaded: with an alpha, and colours the surface limits
		     */
}
- (void)lookAfter:(double)seconds;
- (void)forgetAfter:(double)seconds;
@end

@implementation DtvYCbCrPicture

- (void)dealloc
{
	[texture release];
	[super dealloc];
}

- (void)lookAfter:(double)seconds
{
	waiting = YES;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(seconds * NSEC_PER_SEC)),
		       dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
			 [self forgetAfter:KEPT];
		       });
}

- (void)forgetAfter:(double)seconds
{
	@synchronized(self) {
		const double left = used + seconds - now();

		waiting = NO;
		if (texture != nil && left > 0) {
			[self lookAfter:left];
			return;
		}
		/* (the works that draw into it have it still) */
		[texture release];
		texture = nil;
		heldBy = 0;
	}
}

@end

@implementation DtvYCbCrTarget {
	id<MTLDevice> _device; /* not retained: the driver's one device, as in its textures */
	IOSurfaceRef _surface;
	const struct dtv_ycbcr_format *_format;
	struct ycbcr_numbers _numbers;
	NSUInteger _width, _height;
	id<MTLTexture> _planes[2]; /* luma and chroma */
	DtvYCbCrPicture *_picture;
}

- (instancetype)initWithDevice:(id<MTLDevice>)device
		       surface:(IOSurfaceRef)surface
		    descriptor:(MTLTextureDescriptor *)descriptor
			   why:(char *)why
			  size:(size_t)size
{
	const struct dtv_ycbcr_format *f = dtv_ycbcr_format((unsigned)descriptor.pixelFormat);
	const uint32_t kind = surface != NULL ? IOSurfaceGetPixelFormat(surface) : 0;
	const NSUInteger width = descriptor.width, height = descriptor.height;

	self = [super init];
	if (self == nil) {
		return nil;
	}
	if (surface == NULL || f == NULL || (kind != f->video && kind != f->full) ||
	    IOSurfaceGetPlaneCount(surface) != 2) {
		snprintf(why, size, "a surface '%c%c%c%c' of %zu planes is not one of format %lu",
			 (int)(kind >> 24 & 255), (int)(kind >> 16 & 255), (int)(kind >> 8 & 255),
			 (int)(kind & 255), surface != NULL ? IOSurfaceGetPlaneCount(surface) : 0,
			 (unsigned long)descriptor.pixelFormat);
		[self release];
		return nil;
	}
	const NSUInteger across = (width + f->across - 1) / f->across;
	const NSUInteger down = (height + f->down - 1) / f->down;
	const size_t element = f->ten ? 2 : 1;

	if (descriptor.textureType != MTLTextureType2D || descriptor.mipmapLevelCount > 1 ||
	    descriptor.sampleCount > 1 || width == 0 || height == 0 ||
	    IOSurfaceGetWidthOfPlane(surface, 0) < width ||
	    IOSurfaceGetHeightOfPlane(surface, 0) < height ||
	    IOSurfaceGetWidthOfPlane(surface, 1) < across ||
	    IOSurfaceGetHeightOfPlane(surface, 1) < down ||
	    IOSurfaceGetBytesPerRowOfPlane(surface, 0) < width * element ||
	    IOSurfaceGetBytesPerRowOfPlane(surface, 1) < across * 2 * element) {
		snprintf(
		    why, size,
		    "%lux%lu do not fit planes of %zux%zu and %zux%zu, %zu and %zu bytes a row",
		    (unsigned long)width, (unsigned long)height,
		    IOSurfaceGetWidthOfPlane(surface, 0), IOSurfaceGetHeightOfPlane(surface, 0),
		    IOSurfaceGetWidthOfPlane(surface, 1), IOSurfaceGetHeightOfPlane(surface, 1),
		    IOSurfaceGetBytesPerRowOfPlane(surface, 0),
		    IOSurfaceGetBytesPerRowOfPlane(surface, 1));
		[self release];
		return nil;
	}
	_device = device;
	_surface = (IOSurfaceRef)CFRetain(surface);
	_format = f;
	_width = width;
	_height = height;
	for (NSUInteger i = 0; i < 2; i++) {
		const MTLPixelFormat format =
		    i == 0 ? (f->ten ? MTLPixelFormatR16Unorm : MTLPixelFormatR8Unorm)
			   : (f->ten ? MTLPixelFormatRG16Unorm : MTLPixelFormatRG8Unorm);
		MTLTextureDescriptor *d =
		    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
								       width:i == 0 ? width : across
								      height:i == 0 ? height : down
								   mipmapped:NO];

		d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		_planes[i] = [device newTextureWithDescriptor:d iosurface:surface plane:i];
		if (_planes[i] == nil) {
			snprintf(why, size, "there is no texture for its plane %lu",
				 (unsigned long)i);
			[self release];
			return nil;
		}
	}

	/* read once, here, as an Apple GPU does */
	CFTypeRef matrix = IOSurfaceCopyValue(surface, CFSTR("IOSurfaceYCbCrMatrix"));
	char name[64] = "";

	if (matrix != NULL && CFGetTypeID(matrix) == CFStringGetTypeID()) {
		(void)CFStringGetCString(matrix, name, sizeof(name), kCFStringEncodingUTF8);
	}
	if (matrix != NULL) {
		CFRelease(matrix);
	}
	_picture = [[DtvYCbCrPicture alloc] init];
	dtv_ycbcr_numbers(&_numbers, f, kind, name, (unsigned)width, (unsigned)height);
	return self;
}

- (void)dealloc
{
	[_picture forgetAfter:0];
	[_picture release];
	[_planes[0] release];
	[_planes[1] release];
	if (_surface != NULL) {
		CFRelease(_surface);
	}
	[super dealloc];
}

- (MTLScissorRect)whole
{
	return (MTLScissorRect){0, 0, _width, _height};
}

- (id<MTLTexture>)picture
{
	@synchronized(_picture) {
		_picture->used = now();
		if (_picture->texture == nil) {
			MTLTextureDescriptor *d = [MTLTextureDescriptor
			    texture2DDescriptorWithPixelFormat:(MTLPixelFormat)DTV_YCBCR_PICTURE
							 width:_width
							height:_height
						     mipmapped:NO];

			d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
			d.storageMode = MTLStorageModePrivate;
			_picture->texture = [_device newTextureWithDescriptor:d];
			_picture->heldBy = 0;
		}
		if (_picture->texture != nil && !_picture->waiting) {
			[_picture lookAfter:KEPT];
		}
		return [[_picture->texture retain] autorelease];
	}
}

- (void)forgetAfter:(double)seconds
{
	[_picture forgetAfter:seconds];
}

/* One of the three draws, over `box` of `to`. */
- (BOOL)draw:(enum shader)which
	into:(id<MTLTexture>)to
	from:(id<MTLTexture>)first
	 and:(id<MTLTexture>)second
	 box:(MTLScissorRect)box
	  in:(id<DtvYCbCrBuffer>)buffer
{
	id<MTLRenderPipelineState> state = pipeline(_device, which, (unsigned)to.pixelFormat);
	MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];

	if (state == nil) {
		return NO;
	}
	pass.colorAttachments[0].texture = to;
	pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
	pass.colorAttachments[0].storeAction = MTLStoreActionStore;
	id<MTLRenderCommandEncoder> encoder = [buffer dtvOwnPass:pass];

	[encoder setRenderPipelineState:state];
	[encoder setScissorRect:box];
	[encoder setFragmentBytes:&_numbers length:sizeof(_numbers) atIndex:0];
	[encoder setFragmentTexture:first atIndex:0];
	if (second != nil) {
		[encoder setFragmentTexture:second atIndex:1];
	}
	[encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
	[encoder endEncoding];
	return encoder != nil;
}

/* `box` of the surface in the picture, before the work at `first`, unless it is there. */
- (BOOL)load:(id<DtvYCbCrBuffer>)buffer
	into:(id<MTLTexture>)picture
	 box:(MTLScissorRect)box
       first:(NSUInteger)first
{
	const NSUInteger recorded = [buffer dtvWorkCount];

	if (picture == _picture->texture && _picture->heldBy == [buffer dtvNumber] &&
	    inside(box, _picture->held) &&
	    ![buffer dtvWritesSurface:_surface since:_picture->heldAfter]) {
		return YES;
	}
	if (![self draw:LOAD into:picture from:_planes[0] and:_planes[1] box:box in:buffer]) {
		return NO;
	}
	[buffer dtvMoveWorkFrom:recorded before:first];
	_picture->held = box;
	return YES;
}

/* From here on, `picture` holds the surface as this buffer leaves it (in _picture->held). */
- (void)holds:(id<MTLTexture>)picture in:(id<DtvYCbCrBuffer>)buffer drawn:(BOOL)drawn
{
	_picture->drawn = drawn;
	_picture->heldBy = picture == _picture->texture ? [buffer dtvNumber] : 0;
	_picture->heldAfter = [buffer dtvWorkCount];
}

- (BOOL)store:(id<MTLTexture>)picture
	   in:(id<DtvYCbCrBuffer>)buffer
	  box:(MTLScissorRect)box
      cleared:(BOOL)cleared
	first:(NSUInteger)first
{
	const NSUInteger across = _format->across, down = _format->down;
	const NSUInteger x = box.x / across, y = box.y / down;
	const MTLScissorRect chroma = {x, y, (box.x + box.width + across - 1) / across - x,
				       (box.y + box.height + down - 1) / down - y};
	/* all the pixels of those chroma samples */
	const MTLScissorRect pixels = {x * across, y * down,
				       MIN(chroma.width * across, _width - x * across),
				       MIN(chroma.height * down, _height - y * down)};

	@synchronized(_picture) {
		_picture->used = now();
		if (cleared) {
			_picture->held = [self whole];
		}
		if ((cleared || [self load:buffer into:picture box:pixels first:first]) &&
		    [self draw:LUMA
			  into:_planes[0]
			  from:picture
			   and:_planes[1]
			   box:box
			    in:buffer] &&
		    [self draw:CHROMA into:_planes[1] from:picture and:nil box:chroma in:buffer]) {
			[self holds:picture in:buffer drawn:YES];
			return YES;
		}
		_picture->heldBy = 0;
		return NO;
	}
}

- (id<MTLTexture>)pictureToSample:(id<DtvYCbCrBuffer>)buffer
{
	id<MTLTexture> picture = [self picture];

	@synchronized(_picture) {
		if (_picture->drawn) {
			_picture->heldBy = 0;
		}
		if (picture == nil || ![self load:buffer
					     into:picture
					      box:[self whole]
					    first:[buffer dtvWorkCount]]) {
			_picture->heldBy = 0;
			return nil;
		}
		[self holds:picture in:buffer drawn:NO];
	}
	return picture;
}

@end
