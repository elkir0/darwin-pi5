/*
 * ycbcr_target.h: the two planes of a Y'CbCr surface as one render target.
 *
 * WindowServer draws the desktop into the surfaces of a screen recording. For the ones that keep
 * their colour as luma and chroma it makes a texture of a private pixel format, of both planes at
 * once, and draws RGB into it: an Apple GPU converts as it writes a tile back. V3D has no such
 * format. So such a texture is drawn here as a picture of half floats, and when the encoder that
 * drew it ends, two small draws put its luma and its chroma into ordinary textures of the planes,
 * which the driver writes back to the surface as it does any other.
 *
 * What a pass does not clear is loaded into the picture first, only as far as its draws may reach:
 * the store reads whole chroma samples, and a pixel nothing was drawn into gives its own bits
 * again.
 *
 * After Project Malum 0928d99 (ycbcr_target.h, ycbcr_target.inc), MIT: which formats SkyLight asks
 * for, their matrices and ranges, and what Apple's GPUs do with them.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_YCBCR_TARGET_H
#define DTV_YCBCR_TARGET_H

#include "ycbcr_numbers.h"
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

/* MTLPixelFormatRGBA16Float: what these targets are drawn in, and their pipelines made for. */
#define DTV_YCBCR_PICTURE 115u

/* A kind of surface: the MTLPixelFormat of both planes together, the surface's two pixel formats (a
 * luma of 16 to 235, and one of every value), the pixels a chroma sample covers, and whether
 * samples are of 10 bits, in the high ones of 16. */
struct dtv_ycbcr_format {
	unsigned pixel_format;
	uint32_t video, full;
	unsigned across, down;
	bool ten;
};

/* Whether a pixel format is one of those; the first of the kind, or NULL. */
const struct dtv_ycbcr_format *dtv_ycbcr_format(unsigned pixel_format);

/* What a surface's samples mean, by its pixel format and the matrix it names (kIOSurface's
 * "IOSurfaceYCbCrMatrix", NULL when it names none). */
void dtv_ycbcr_numbers(struct ycbcr_numbers *n, const struct dtv_ycbcr_format *f,
		       uint32_t surface_format, const char *matrix, unsigned width,
		       unsigned height);

/* What a target asks of the driver. */
@protocol DtvYCbCrDevice <NSObject>
/* a pipeline of a fragment shader of this driver's own over a whole attachment; +1, or nil */
- (id<MTLRenderPipelineState>)dtvOwnPipeline:(const void *)air
				      length:(size_t)length
				       entry:(const char *)entry
				      format:(unsigned)pixel_format;
@end

@protocol DtvYCbCrBuffer <NSObject>
/* a number no other command buffer has */
- (uint64_t)dtvNumber;
/* the works recorded so far, and the ones from `from` on put before the one at `to` */
- (NSUInteger)dtvWorkCount;
- (void)dtvMoveWorkFrom:(NSUInteger)from before:(NSUInteger)to;
/* whether one recorded since then writes this surface */
- (BOOL)dtvWritesSurface:(IOSurfaceRef)surface since:(NSUInteger)work;
/* an encoder of the driver's own, which may be open beside the program's */
- (id<MTLRenderCommandEncoder>)dtvOwnPass:(MTLRenderPassDescriptor *)descriptor;
@end

@interface DtvYCbCrTarget : NSObject
/* nil, with the reason, for a surface that is not of the format or whose planes are too small */
- (instancetype)initWithDevice:(id<MTLDevice>)device
		       surface:(IOSurfaceRef)surface
		    descriptor:(MTLTextureDescriptor *)descriptor
			   why:(char *)why
			  size:(size_t)size;
/* what to draw into in its place, for the time of a pass; nil when there is no memory for it */
- (id<MTLTexture>)picture;
/* A pass over that picture ends, whose works begin at `first`. `box` is as far as its draws reach;
 * `cleared` says that it began with all of it cleared. NO when the surface will miss the pass. */
- (BOOL)store:(id<MTLTexture>)picture
	   in:(id<DtvYCbCrBuffer>)buffer
	  box:(MTLScissorRect)box
      cleared:(BOOL)cleared
	first:(NSUInteger)first;
/* the picture with all of the surface in it, for a draw that samples it; nil when it cannot be */
- (id<MTLTexture>)pictureToSample:(id<DtvYCbCrBuffer>)buffer;
/* the picture's memory given back, if nothing has asked for it for `seconds` */
- (void)forgetAfter:(double)seconds;
@end

#endif /* DTV_YCBCR_TARGET_H */
