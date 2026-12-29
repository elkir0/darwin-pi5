/*
 * Which way up is a picture that Core Image draws into the texture of a CAMetalLayer?  Core Image asks the
 * texture whether it belongs to a layer (-isDrawable) and turns the picture over when it does not: Photo
 * Booth's live picture was upside down (Pectin 623e4d1 found it).
 *
 *   xcrun clang -fobjc-arc -arch arm64 -framework Metal -framework QuartzCore -framework CoreImage \
 *       -framework CoreGraphics -framework Foundation -o drawable_guest drawable_guest.m
 *
 * No window is opened.  Run it on a Mac and on the Pi: drawable_guest.expected is the answer of a Mac.
 */
#import <CoreImage/CoreImage.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

@interface NSObject (Asked)
- (BOOL)isDrawable;
@end

static const char *colour(const uint8_t *p)
{
	return p[2] > 128 && p[0] < 128 ? "red" : p[0] > 128 && p[2] < 128 ? "blue" : "neither";
}

static void drawn(const char *what, CIContext *context, id<MTLDevice> device, id<MTLTexture> texture)
{
	/* Core Image counts from below: the red half is the upper one */
	CIImage *red = [[CIImage imageWithColor:[CIColor redColor]] imageByCroppingToRect:CGRectMake(0, 32, 64, 32)];
	CIImage *blue = [[CIImage imageWithColor:[CIColor blueColor]] imageByCroppingToRect:CGRectMake(0, 0, 64, 32)];
	CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
	id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
	uint8_t pixels[64 * 64 * 4] = { 0 };

	if (texture == nil) {
		printf("drawable: %s: none was given\n", what);
		CGColorSpaceRelease(space);
		return;
	}
	[context render:[red imageByCompositingOverImage:blue]
	     toMTLTexture:texture
	    commandBuffer:commands
		   bounds:CGRectMake(0, 0, 64, 64)
	       colorSpace:space];
	[commands commit];
	[commands waitUntilCompleted];
	[texture getBytes:pixels bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
	printf("drawable: %s: of a layer %s, first line %s, last line %s\n", what,
	    [(id)texture isDrawable] ? "yes" : "no", colour(pixels + 8 * 256 + 128), colour(pixels + 56 * 256 + 128));
	CGColorSpaceRelease(space);
}

int main(void)
{
	@autoreleasepool {
		id<MTLDevice> device = MTLCreateSystemDefaultDevice();
		CIContext *context;
		CAMetalLayer *layer = [CAMetalLayer layer];
		MTLTextureDescriptor *plain;

		if (device == nil) {
			printf("drawable: no Metal device\n");
			return 2;
		}
		context = [CIContext contextWithMTLDevice:device];
		layer.device = device;
		layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
		layer.framebufferOnly = NO;
		layer.drawableSize = CGSizeMake(64, 64);
		drawn("the texture of a layer", context, device, [layer nextDrawable].texture);

		plain = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
									   width:64
									  height:64
								       mipmapped:NO];
		plain.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
		plain.storageMode = MTLStorageModeShared;
		drawn("a texture of its own", context, device, [device newTextureWithDescriptor:plain]);
		printf("drawable: end\n");
	}
	return 0;
}
