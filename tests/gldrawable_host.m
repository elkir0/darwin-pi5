/*
 * gldrawable_host.m — host test program for tools/gpu/metal/gldrawable.m.
 *
 * Built by tests/test_gldrawable.py. It includes gldrawable.m itself, and it stands in for
 * everything around it: the window server's two questions about a surface (SLSGetSurface*),
 * CoreAnimation's image queue (CAImageQueue*), AppKit's off-screen surface (NSCGLSurface)
 * and OpenGL's bind and flush callbacks are small functions of this file, which gldrawable.m
 * finds by name in the main program.
 *
 * It must stay that way: no window, no OpenGL context, no connection to WindowServer. A
 * program that bound a surface in a way of our own crashed the Mac's WindowServer and ended
 * the login session (docs/research/2026-12-21-gl-drawable.md). The program links neither
 * AppKit, SkyLight, QuartzCore nor OpenGL (Metal brings SkyLight in, unused), and it runs
 * only inside a sandbox that refuses WindowServer's services: the test starts it with
 * sandbox-exec, and it stops at once anywhere else.
 *
 *   gldrawable_host cpu   without a Metal device: the processor copies the frames
 *   gldrawable_host gpu   with this Mac's: a blit copies them
 *
 * SPDX-License-Identifier: MIT
 */

#include "gldrawable.m"

#include <stdlib.h>
#include <unistd.h>

/* libsandbox: 1 when the sandbox refuses `operation` on the name; 0x40000002 is "a global
 * service name, and do not log the question" */
extern int sandbox_check(pid_t pid, const char *operation, int filter, ...);
#define GLOBAL_NAME_QUIETLY 0x40000002

static int failures;

#define CHECK(what)                                                                                \
	do {                                                                                       \
		if (!(what)) {                                                                     \
			printf("FAIL line %d: %s\n", __LINE__, #what);                             \
			failures++;                                                                \
		}                                                                                  \
	} while (0)

/* ---- stand-ins ------------------------------------------------------------------------------ */

#define CID 11u
#define WID 22u
#define SID 33u        /* a surface of AppKit's */
#define PLAIN_SID 34u  /* one that a program put in a window itself */

static double width_points = 100, height_points = 60, scale_now = 2;

CGError SLSGetSurfaceBounds(uint32_t cid, uint32_t wid, uint32_t sid, CGRect *bounds);
CGError
SLSGetSurfaceBounds(uint32_t cid, uint32_t wid, uint32_t sid, CGRect *bounds)
{
	if (cid != CID || wid != WID || (sid != SID && sid != PLAIN_SID)) {
		return kCGErrorIllegalArgument;
	}
	bounds->size.width = width_points;
	bounds->size.height = height_points;
	return kCGErrorSuccess;
}

CGError SLSGetSurfaceResolution(uint32_t cid, uint32_t wid, uint32_t sid, double *scale,
				CGSize *pixels);
CGError
SLSGetSurfaceResolution(uint32_t cid, uint32_t wid, uint32_t sid, double *scale, CGSize *pixels)
{
	(void)cid;
	(void)wid;
	(void)sid;
	*scale = scale_now;
	pixels->width = width_points * scale_now;
	pixels->height = height_points * scale_now;
	return kCGErrorSuccess;
}

/* the queue: registered buffers, and the images inserted and not yet let go */
#define MOST 64
static struct {
	IOSurfaceRef buffer[MOST];
	int buffers, registered, deleted, deleted_while_queued;
	struct {
		uint64_t buffer;
		uint32_t flags;
		dtv_gl_queue_callback done;
		void *info;
	} image[MOST];
	int images, inserted;
	uint32_t width, height;
	BOOL refuse;
} q;

uint64_t CAImageQueueRegisterIOSurfaceBuffer(dtv_gl_queue *queue, IOSurfaceRef s, uint32_t flags);
uint64_t
CAImageQueueRegisterIOSurfaceBuffer(dtv_gl_queue *queue, IOSurfaceRef s, uint32_t flags)
{
	(void)queue;
	(void)flags;
	q.buffer[++q.buffers] = (IOSurfaceRef)CFRetain(s);
	q.registered++;
	return (uint64_t)q.buffers;
}

void CAImageQueueDeleteBuffer(dtv_gl_queue *queue, uint64_t buffer);
void
CAImageQueueDeleteBuffer(dtv_gl_queue *queue, uint64_t buffer)
{
	(void)queue;
	for (int i = 0; i < q.images; i++) {
		q.deleted_while_queued += q.image[i].buffer == buffer;
	}
	CHECK(buffer != 0 && q.buffer[buffer] != NULL);
	CFRelease(q.buffer[buffer]);
	q.buffer[buffer] = NULL;
	q.deleted++;
}

void CAImageQueueSetSize(dtv_gl_queue *queue, uint32_t width, uint32_t height);
void
CAImageQueueSetSize(dtv_gl_queue *queue, uint32_t width, uint32_t height)
{
	(void)queue;
	q.width = width;
	q.height = height;
}

int CAImageQueueInsertImage(dtv_gl_queue *queue, uint32_t type, uint64_t buffer, uint32_t flags,
			    dtv_gl_queue_callback done, void *info, double time);
int
CAImageQueueInsertImage(dtv_gl_queue *queue, uint32_t type, uint64_t buffer, uint32_t flags,
			dtv_gl_queue_callback done, void *info, double time)
{
	(void)queue;
	CHECK(type == 3 && time == 0.0 && q.buffer[buffer] != NULL);
	if (q.refuse) {
		return 0;
	}
	q.image[q.images].buffer = buffer;
	q.image[q.images].flags = flags;
	q.image[q.images].done = done;
	q.image[q.images++].info = info;
	q.inserted++;
	return 1;
}

uint64_t CAImageQueueCollect(dtv_gl_queue *queue);
uint64_t
CAImageQueueCollect(dtv_gl_queue *queue)
{
	(void)queue;
	return 1;
}

uint64_t CAImageQueueConsumeUnconsumedInRange(dtv_gl_queue *queue, uint32_t what, double from,
					      double to);
uint64_t
CAImageQueueConsumeUnconsumedInRange(dtv_gl_queue *queue, uint32_t what, double from, double to)
{
	(void)queue;
	(void)what;
	(void)from;
	(void)to;
	return 0;
}

/* the screen goes on to the newest images: the older ones are let go */
static void
let_go(int keep)
{
	while (q.images > keep) {
		uint64_t buffer = q.image[0].buffer;
		dtv_gl_queue_callback done = q.image[0].done;
		void *info = q.image[0].info;

		memmove(&q.image[0], &q.image[1], sizeof(q.image[0]) * (size_t)(q.images - 1));
		q.images--;
		done(0, buffer, info);
	}
}

/* AppKit's surface: the three variables gldrawable.m reads, of the types it expects */
struct _CAImageQueue;
@interface NSCGLSurface : NSObject {
@public
	uint32_t _connectionID, _windowID;
	struct _CAImageQueue *_imageQueue;
	os_unfair_lock _lock;
	BOOL opaque;
}
@end

static NSCGLSurface *appkit;

@implementation NSCGLSurface
+ (id)surfaceWithID:(NSUInteger)sid
{
	return sid == SID ? appkit : nil;
}
- (BOOL)isOpaque
{
	return opaque;
}
@end

static int binds, flushes, bind_answer;
static uint32_t flushed_index;

static int
fake_bind(uint32_t cid, uint32_t wid, uint32_t *sid, uint32_t mode, uint32_t display)
{
	(void)cid;
	(void)wid;
	(void)sid;
	(void)mode;
	(void)display;
	binds++;
	return bind_answer;
}

static int
fake_flush(uint32_t cid, uint32_t wid, uint32_t sid, const void *rects, uint64_t count,
	   uint32_t options, uint32_t index)
{
	(void)cid;
	(void)wid;
	(void)sid;
	(void)rects;
	(void)count;
	(void)options;
	flushes++;
	flushed_index = index;
	return 0;
}

/* ---- pixels --------------------------------------------------------------------------------- */

static uint32_t
colour(uint32_t seed, size_t x, size_t y)
{
	return 0xff000000u | (seed << 16) | (uint32_t)((y & 0xff) << 8) | (uint32_t)(x & 0xff);
}

static void
paint(IOSurfaceRef s, uint32_t seed)
{
	IOSurfaceLock(s, 0, NULL);
	for (size_t y = 0; y < IOSurfaceGetHeight(s); y++) {
		uint32_t *row = (uint32_t *)((uint8_t *)IOSurfaceGetBaseAddress(s) +
					     y * IOSurfaceGetBytesPerRow(s));

		for (size_t x = 0; x < IOSurfaceGetWidth(s); x++) {
			row[x] = colour(seed, x, y);
		}
	}
	IOSurfaceUnlock(s, 0, NULL);
}

/* every pixel, where paint() put it: a picture upside down or shifted does not pass */
static BOOL
painted(IOSurfaceRef s, uint32_t seed)
{
	size_t wrong = 0;

	IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
	for (size_t y = 0; y < IOSurfaceGetHeight(s); y++) {
		uint32_t *row = (uint32_t *)((uint8_t *)IOSurfaceGetBaseAddress(s) +
					     y * IOSurfaceGetBytesPerRow(s));

		for (size_t x = 0; x < IOSurfaceGetWidth(s); x++) {
			wrong += row[x] != colour(seed, x, y);
		}
	}
	IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
	return wrong == 0;
}

static int
set(DtvMetalGLDrawable *d, uint32_t sid, uint64_t mode, uint32_t depth, uint32_t w, uint32_t h)
{
	return [d setDrawableSurface:sid
				mode:mode
		      colorDepthMode:depth
				face:0
			       level:0
			    volatile:0
			 fixedSource:w != 0
			scaleOptions:w != 0 ? 3 : 0
			 scaledWidth:w
			scaledHeight:h];
}

/* ---- the tests ------------------------------------------------------------------------------ */

static void
test_object(id<MTLDevice> device)
{
	DtvMetalGLDrawable *d = dtv_gl_new_drawable(device);
	IOSurfaceRef a, b, c;
	uint64_t mode = 0;
	uint32_t w = 0, h = 0;

	CHECK([d width] == 0 && [d height] == 0 && [d windowMode] == 0);
	CHECK([d lookupIOSurfaceAtIndex:0] == NULL);
	CHECK(set(d, 0, 0xc00, 4, 0, 0) == DTV_GL_REFUSED);
	CHECK(set(d, SID + 100, 0xc00, 4, 0, 0) == DTV_GL_REFUSED);
	CHECK(dtv_gl_surface_mode(SID, &mode, &w, &h) == DTV_GL_REFUSED);

	/* not bound yet: AppKit's surface says which window it is; pixels, not points */
	CHECK(set(d, SID, 0xc00, 4, 0, 0) == 0);
	CHECK([d width] == 200 && [d height] == 120);
	CHECK([d surfaceWidth] == 200 && [d surfaceHeight] == 120);
	CHECK(([d windowMode] & 0xf) == DTV_GL_COLOR_BGRA8);
	a = [d lookupIOSurfaceAtIndex:0];
	b = [d lookupIOSurfaceAtIndex:1];
	c = [d lookupIOSurfaceAtIndex:0];
	CHECK(a != NULL && b != NULL && a != b && a == c);
	CHECK([d lookupIOSurfaceAtIndex:2] == NULL);
	CHECK(IOSurfaceGetWidth(a) == 200 && IOSurfaceGetHeight(a) == 120);
	CHECK(IOSurfaceGetPixelFormat(a) == 'BGRA');
	CHECK(CFGetRetainCount(a) == 3);   /* the drawable's, and one for each lookup */
	CFRelease(c);
	CFRelease(b);

	CHECK(set(d, SID, 0xc00, 4, 0, 0) == 0);   /* the same again keeps the pixels */
	c = [d lookupIOSurfaceAtIndex:0];
	CHECK(c == a);
	CFRelease(c);
	width_points = 130;
	CHECK(set(d, SID, 0xc00, 4, 0, 0) == 0);
	c = [d lookupIOSurfaceAtIndex:0];
	CHECK(c != a && IOSurfaceGetWidth(c) == 260 && IOSurfaceGetHeight(c) == 120);
	CHECK(CFGetRetainCount(a) == 1);   /* the old one is ours alone */
	CFRelease(c);
	CFRelease(a);

	/* sizes: the program's own, a fraction, nothing, nonsense */
	CHECK(set(d, SID, 0xc00, 4, 33, 17) == 0 && [d width] == 33 && [d height] == 17);
	width_points = 10.2;
	CHECK(set(d, SID, 0xc00, 4, 0, 0) == 0 && [d width] == 21);
	width_points = height_points = 0;
	CHECK(set(d, SID, 0xc00, 4, 0, 0) == 0 && [d width] == 1 && [d height] == 1);
	width_points = 1e9;
	CHECK(set(d, SID, 0xc00, 4, 0, 0) == DTV_GL_REFUSED);
	width_points = 100;
	height_points = 60;

	/* a single buffer is the front one */
	CHECK(set(d, SID, 0x800, 4, 0, 0) == 0);
	CHECK([d lookupIOSurfaceAtIndex:0] == NULL);
	a = [d lookupIOSurfaceAtIndex:1];
	CHECK(a != NULL);
	CFRelease(a);

	/* another depth is refused, and the question that follows is answered with BGRA8 */
	CHECK(set(d, SID, 0xc00, 5, 0, 0) == DTV_GL_REFUSED);
	bind_answer = 0;
	w = SID;
	CHECK(dtv_gl_bind(CID, WID, &w, 0x4c24, 0) == 0);
	CHECK(dtv_gl_surface_mode(SID, &mode, &w, &h) == 0);
	CHECK((mode & 0xf) == DTV_GL_COLOR_BGRA8 && w == 200 && h == 120);

	CHECK([d setSwapInterval:1 limit:0] == 0 && [d setSwapRectX:0 y:0 w:0 h:0] == 0);
	CHECK([d signalSharedEvent:nil value:1 operation:1] == 0);
	CHECK([d clearDrawable] == 0 && [d width] == 0 && [d windowMode] == 0);
	CHECK([d lookupIOSurfaceAtIndex:0] == NULL);
	[d release];
}

static void
test_bind(void)
{
	uint32_t sid = SID, plain = PLAIN_SID, none = SID + 100;
	int before = flushes;

	bind_answer = 0;   /* the kernel has the client: nothing of ours gets in the way */
	CHECK(dtv_gl_bind(CID, WID, &sid, 0x4c24, 0) == 0);
	CHECK(dtv_gl_flush(CID, WID, SID, NULL, 0, 1, 1) == 0);
	CHECK(flushes == before + 1 && flushed_index == 1);
	bind_answer = -536870212;   /* what OpenGL's callback answered on the Mac */
	CHECK(dtv_gl_bind(CID, WID, &sid, 0x4c24, 0) == 0);
	CHECK(dtv_gl_bind(CID, WID, &plain, 0x4c24, 0) == bind_answer);
	CHECK(dtv_gl_bind(CID, WID, &none, 0x4c24, 0) == bind_answer);
}

static void
test_frames(id<MTLDevice> device)
{
	DtvMetalGLDrawable *d = dtv_gl_new_drawable(device);
	uint32_t sid = SID;
	int before = flushes, inserted = q.inserted;

	CHECK([d setSwapInterval:0 limit:0] == 0);
	bind_answer = -536870212;
	CHECK(dtv_gl_bind(CID, WID, &sid, 0x4c24, 0) == 0);
	CHECK(set(d, SID, 0xc00, 4, 0, 0) == 0);
	for (uint32_t frame = 0; frame < 12; frame++) {
		IOSurfaceRef back;

		if (frame == 6) {
			/* a resize while an image of the old size is still on the screen */
			width_points = 131;
			height_points = 77;
			CHECK(set(d, SID, 0xc00, 4, 0, 0) == 0);
		}
		back = [d lookupIOSurfaceAtIndex:frame & 1];
		paint(back, frame + 1);
		appkit->opaque = frame & 1;
		CHECK(dtv_gl_flush(CID, WID, SID, NULL, 0, 1, frame & 1) == 0);
		CHECK(q.inserted == inserted + (int)frame + 1);
		CHECK(q.width == [d width] && q.height == [d height]);
		{
			IOSurfaceRef shown = q.buffer[q.image[q.images - 1].buffer];

			CHECK(shown != back && IOSurfaceGetWidth(shown) == [d width]);
			CHECK(IOSurfaceGetHeight(shown) == [d height] && painted(shown, frame + 1));
			CHECK((q.image[q.images - 1].flags & 1) == (frame & 1));
			/* the program draws on in its buffer: what is shown does not change */
			paint(back, 200);
			CHECK(painted(shown, frame + 1));
		}
		CFRelease(back);
		let_go(2);
	}
	CHECK(flushes == before);
	CHECK(q.deleted_while_queued == 0);

	/* a screen that lets nothing go: frames are left out, none is painted over */
	for (int i = 0; i < 8; i++) {
		(void)dtv_gl_flush(CID, WID, SID, NULL, 0, 1, 0);
	}
	CHECK(q.images <= (int)DTV_GL_IMAGES);
	for (int i = 0; i < q.images; i++) {
		for (int k = i + 1; k < q.images; k++) {
			CHECK(q.image[i].buffer != q.image[k].buffer);
		}
	}
	let_go(1);
	q.refuse = YES;
	CHECK(dtv_gl_flush(CID, WID, SID, NULL, 0, 1, 0) != 0);
	q.refuse = NO;
	CHECK(dtv_gl_flush(CID, WID, SID, NULL, 0, 1, 0) == 0);
	CHECK(dtv_gl_flush(CID, WID, SID, NULL, 0, 1, 7) != 0);

	/* gone while two images are queued: the registrations go with the last of them */
	[d release];
	CHECK(dtv_gl_drawable_of(SID) == nil);
	CHECK(q.deleted_while_queued == 0);
	let_go(0);
	CHECK(q.registered == q.deleted);
	width_points = 100;
	height_points = 60;
}

static void
test_pace(id<MTLDevice> device)
{
	DtvMetalGLDrawable *d = dtv_gl_new_drawable(device);
	mach_timebase_info_data_t tb;
	uint64_t start;
	uint32_t sid = SID;

	CHECK(dtv_gl_bind(CID, WID, &sid, 0x4c24, 0) == 0);
	CHECK(set(d, SID, 0xc00, 4, 0, 0) == 0);
	CFRelease([d lookupIOSurfaceAtIndex:0]);
	start = mach_absolute_time();
	for (int i = 0; i < 7; i++) {
		CHECK(dtv_gl_flush(CID, WID, SID, NULL, 0, 1, 0) == 0);
		let_go(1);
	}
	mach_timebase_info(&tb);
	/* seven frames, six intervals of a 60 Hz screen */
	CHECK((mach_absolute_time() - start) * tb.numer / tb.denom >= 99000000ull);
	[d release];
	let_go(0);
}

/* gfxInitializeLibrary's shape: cbz, adrp, str x3; cbz, adrp, str x4 */
static void
test_decoder(void)
{
	static uint32_t code[81];
	uintptr_t page = (uintptr_t)&code[10] & ~(uintptr_t)0xfff;

	for (int i = 0; i < 81; i++) {
		code[i] = 0xd503201fu;   /* nop */
	}
	CHECK(dtv_gl_stored_at(code, 3) == NULL);
	code[10] = 0x90000000u | (1u << 29) | (2u << 5) | 8u;   /* adrp x8, +9 pages */
	code[11] = 0xf9000000u | ((0xc20u >> 3) << 10) | (8u << 5) | 3u;   /* str x3, [x8, #0xc20] */
	code[13] = 0x90000000u | (3u << 29) | (0x7ffffu << 5) | 9u;   /* adrp x9, -1 page */
	code[14] = 0xf9000000u | ((0xc28u >> 3) << 10) | (9u << 5) | 4u;   /* str x4, [x9, #0xc28] */
	CHECK((uintptr_t)dtv_gl_stored_at(code, 3) == page + 9 * 4096 + 0xc20);
	CHECK((uintptr_t)dtv_gl_stored_at(code, 4) ==
	      ((uintptr_t)&code[13] & ~(uintptr_t)0xfff) - 4096 + 0xc28);
	code[14] = (code[14] & ~(0x1fu << 5)) | (8u << 5);   /* another register's page */
	CHECK(dtv_gl_stored_at(code, 4) == NULL);
	CHECK(!dtv_gl_callback_known(NULL) && !dtv_gl_callback_known((void *)fake_bind));
}

int
main(int argc, char **argv)
{
	static const char *const services[] = {"com.apple.windowserver.active",
					       "com.apple.windowserver", "com.apple.CARenderServer"};
	id<MTLDevice> device = nil;
	char why[256] = "";

	setvbuf(stdout, NULL, _IOLBF, 0);
	for (size_t i = 0; i < sizeof(services) / sizeof(services[0]); i++) {
		if (sandbox_check(getpid(), "mach-lookup", GLOBAL_NAME_QUIETLY, services[i]) != 1) {
			printf("%s can be reached: nothing is run\n", services[i]);
			return 4;
		}
	}
	if (argc > 1 && strcmp(argv[1], "gpu") == 0) {
		NSArray<id<MTLDevice>> *all = MTLCopyAllDevices();

		device = all.firstObject;
		if (device == nil) {
			printf("no Metal device\n");
			return 3;
		}
	}
	appkit = [[NSCGLSurface alloc] init];
	appkit->_connectionID = CID;
	appkit->_windowID = WID;
	appkit->_lock = OS_UNFAIR_LOCK_INIT;
	appkit->_imageQueue = (struct _CAImageQueue *)[[NSObject alloc] init];
	/* OpenGL is not in this process: the hooks say so and change nothing */
	CHECK(!dtv_gl_install_hooks(why, sizeof(why)) && why[0] != '\0' && apple_bind == NULL);
	apple_bind = fake_bind;
	apple_flush = fake_flush;
	@autoreleasepool {
		test_decoder();
		test_object(device);
		test_bind();
	}
	@autoreleasepool {
		test_frames(device);
	}
	@autoreleasepool {
		test_pace(device);
	}
	printf("frames %d failures %d\n", q.inserted, failures);
	return failures != 0;
}
