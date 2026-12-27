/*
 * metal_coreimage_host.m: what CoreImage makes of a picture, and what macOS's own frameworks make
 * of a symbol icon, printed as bytes.
 *
 * Built twice by tests/test_metal_coreimage.py: over tools/gpu/metal/DtvMetalDevice.m, which it
 * includes, and with TEST_SYSTEM_DEVICE over this Mac's own GPU, whose pictures are the reference.
 *
 *   metal_coreimage_host TASK ...
 *
 *   scale:FILTER:SIZE:SCALE      a drawn picture of SIZE texels a side, through a CIFilter that has
 *                                an inputScale
 *   icon:SYMBOL:POINTS:SCALE     System Settings' kind of icon: a white SF Symbol on blue, by
 *                                IconFoundation's private classes, found at run time
 *
 * Each prints "TASK WIDTH HEIGHT HEX", in RGBA of 8 bits with the alpha multiplied in, or "TASK
 * nothing" when there is no picture. "TASK unknown" says that this macOS has no such class.
 *
 * The frameworks ask Metal for its default device. The driver is not one of this Mac's, so
 * tests/metal_default_device.m, a library put in front of Metal, gives them ours.
 *
 * It must stay without a window, a layer or a connection to WindowServer: like metal_steps_host.m
 * it runs only in a sandbox that refuses WindowServer's services, and stops at once anywhere else.
 * The test's sandbox refuses this Mac's icon service and its cache as well.
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef TEST_SYSTEM_DEVICE
#include <sys/sysctl.h>

/* the plug-in reads its switches from the boot arguments: TEST_BOOT_ARGS here, whatever this Mac
 * has */
static int test_sysctlbyname(const char *name, void *old, size_t *size, void *new, size_t new_size)
{
	const char *args = getenv("TEST_BOOT_ARGS");

	if (strcmp(name, "kern.bootargs") != 0) {
		return sysctlbyname(name, old, size, new, new_size);
	}
	*size = strlcpy(old, args != NULL ? args : "", *size) + 1;
	return 0;
}

#define sysctlbyname test_sysctlbyname
#include "DtvMetalDevice.m"
#undef sysctlbyname

/* what MTLAddDevice sends a device it has just found, and what fills its limits */
@interface _MTLDevice (Discovery)
- (void)initLimits;
- (void)initFeatureQueries;
- (void)initWorkarounds;
@end
#endif

#import <CoreGraphics/CoreGraphics.h>
#import <CoreImage/CoreImage.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include <dlfcn.h>

/* libsystem_sandbox's, which no header declares */
extern int sandbox_check(pid_t pid, const char *operation, int filter, ...);
#define GLOBAL_NAME_QUIETLY 0x40000002

#define PRIVATE "/System/Library/PrivateFrameworks/"

@interface NSObject (IconFoundation)
- (instancetype)initWithSymbolName:(NSString *)name bundleURL:(NSURL *)url;
- (instancetype)initWithCGColor:(CGColorRef)color;
- (void)setEnclosureColors:(NSArray *)colors;
- (void)setSymbolColors:(NSArray *)colors;
- (id)imageForGraphicSymbolDescriptor:(id)descriptor;
- (CGImageRef)CGImage;
@end

static CGContextRef bitmap(void *bytes, size_t width, size_t height)
{
	CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	CGContextRef context =
	    CGBitmapContextCreate(bytes, width, height, 8, width * 4, space,
				  (CGBitmapInfo)kCGImageAlphaPremultipliedLast);

	CGColorSpaceRelease(space);
	return context;
}

/* a board of opaque and half-clear bricks, no two rows or columns of them alike */
static CGImageRef picture(size_t size)
{
	unsigned char *bytes = calloc(size * size, 4);

	for (size_t at = 0; at < size * size; at++) {
		const size_t x = at % size, y = at / size;
		const size_t alpha = ((x / 5 + y / 7) & 1) != 0 ? 255 : x * 127 / size;

		bytes[4 * at] = (unsigned char)(alpha * y / size);
		bytes[4 * at + 1] = (unsigned char)(alpha * 2 / 3);
		bytes[4 * at + 2] = (unsigned char)alpha;
		bytes[4 * at + 3] = (unsigned char)alpha;
	}
	return CGBitmapContextCreateImage(bitmap(bytes, size, size));
}

static CGImageRef scaled(const char *filter, double size, double scale)
{
	CIFilter *f = [CIFilter filterWithName:@(filter)];

	[f setValue:[CIImage imageWithCGImage:picture((size_t)size)] forKey:kCIInputImageKey];
	[f setValue:@(scale) forKey:kCIInputScaleKey];
	return [[CIContext context] createCGImage:f.outputImage fromRect:f.outputImage.extent];
}

static CGImageRef icon(const char *name, double points, double scale, BOOL *known)
{
	static const CGFloat blue[] = {0, 0.53, 1, 1}, white[] = {1, 1, 1, 1};
	CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	id colour, symbol, descriptor;
	Class color;

	(void)dlopen(PRIVATE "IconServices.framework/IconServices", RTLD_NOW);
	color = NSClassFromString(@"IFColor");
	symbol = [[NSClassFromString(@"IFSymbol") alloc] initWithSymbolName:@(name) bundleURL:nil];
	descriptor = [[NSClassFromString(@"IFGraphicSymbolDescriptor") alloc] init];
	*known = color != Nil && descriptor != nil &&
		 [symbol respondsToSelector:@selector(imageForGraphicSymbolDescriptor:)];
	if (!*known) {
		return NULL;
	}
	((void (*)(id, SEL, CGSize))objc_msgSend)(descriptor, sel_getUid("setSize:"),
						  CGSizeMake(points, points));
	((void (*)(id, SEL, double))objc_msgSend)(descriptor, sel_getUid("setScale:"), scale);
	colour = [[color alloc] initWithCGColor:CGColorCreate(space, blue)];
	[descriptor setEnclosureColors:@[ colour ]];
	colour = [[color alloc] initWithCGColor:CGColorCreate(space, white)];
	[descriptor setSymbolColors:@[ colour ]];
	return [[symbol imageForGraphicSymbolDescriptor:descriptor] CGImage];
}

static int run(const char *task)
{
	char kind[16], name[80];
	double size, scale;
	unsigned char *bytes;
	CGImageRef image;
	size_t width, height;
	BOOL known = YES;

	if (sscanf(task, "%15[^:]:%79[^:]:%lf:%lf", kind, name, &size, &scale) != 4) {
		return 2;
	}
	image = strcmp(kind, "icon") == 0 ? icon(name, size, scale, &known)
					  : scaled(name, size, scale);
	if (image == NULL) {
		printf("%s %s\n", task, known ? "nothing" : "unknown");
		return 0;
	}
	width = CGImageGetWidth(image);
	height = CGImageGetHeight(image);
	bytes = calloc(width * height, 4);
	CGContextDrawImage(bitmap(bytes, width, height), CGRectMake(0, 0, width, height), image);
	printf("%s %zu %zu ", task, width, height);
	for (size_t i = 0; i < width * height * 4; i++) {
		printf("%02x", bytes[i]);
	}
	printf("\n");
	free(bytes);
	return 0;
}

#ifndef TEST_SYSTEM_DEVICE
static id<MTLDevice> driver;

static id<MTLDevice> give_driver(void)
{
	return [driver retain];
}
#endif

int main(int argc, char **argv)
{
	static const char *const services[] = {
	    "com.apple.windowserver.active", "com.apple.windowserver", "com.apple.CARenderServer"};

	setvbuf(stdout, NULL, _IOLBF, 0);
	for (size_t i = 0; i < sizeof(services) / sizeof(services[0]); i++) {
		if (sandbox_check(getpid(), "mach-lookup", GLOBAL_NAME_QUIETLY, services[i]) != 1) {
			printf("%s can be reached: nothing is run\n", services[i]);
			return 4;
		}
	}
	@autoreleasepool {
#ifdef TEST_SYSTEM_DEVICE
		if (MTLCreateSystemDefaultDevice() == nil) {
			return 3;
		}
#else
		void (*use)(id<MTLDevice> (*)(void)) =
		    (void (*)(id<MTLDevice> (*)(void)))dlsym(RTLD_DEFAULT, "use_default_device");
		DtvMetalDevice *made =
		    [[DtvMetalDevice alloc] initWithAcceleratorPort:IO_OBJECT_NULL];

		if (use == NULL || [made mesaDevice] == NULL) {
			printf("no device\n");
			return 3;
		}
		[made initLimits];
		[made initFeatureQueries];
		[made initWorkarounds];
		driver = (id<MTLDevice>)made;
		use(give_driver);
#endif
		for (int i = 1; i < argc; i++) {
			@autoreleasepool {
				int status = run(argv[i]);

				if (status != 0) {
					return status;
				}
			}
		}
	}
	printf("end\n");
	return 0;
}
